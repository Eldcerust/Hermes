#include "browser_webtransport_listener.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <hestia_webtransport.h>
#include <openssl/ec.h>
#include <openssl/x509v3.h>

#include "crypto.h"
#include "utility.h"
#include "webtransport_listener.h"

namespace webtransport {
  namespace {
    using namespace std::chrono_literals;
    using browser_key_t = std::array<std::uint8_t, 65>;

    struct browser_policy_t {
      std::vector<browser_key_t> keys;
      net::net_e max_route;
    };

    std::atomic<std::shared_ptr<const browser_policy_t>> browser_policy;
    std::mutex browser_endpoint_mutex;
    std::optional<browser_endpoint_t> active_browser_endpoint;
    hestia_webtransport_browser_handle *active_browser_handle {};
    std::uint64_t browser_listener_generation {};

    void cancel_browser_offer(std::uint64_t generation, const std::array<std::uint8_t, 16> &bytes) noexcept {
      const std::lock_guard lock {browser_endpoint_mutex};
      if (active_browser_handle && generation == browser_listener_generation) {
        hestia_webtransport_media_ticket ticket {};
        std::copy(bytes.begin(), bytes.end(), ticket.bytes);
        hestia_webtransport_browser_cancel_media(active_browser_handle, &ticket);
      }
    }

    std::optional<browser_key_t> parse_key(std::string_view text) {
      const auto first_nonspace = text.find_first_not_of(" \t\r\n");
      if (first_nonspace == std::string_view::npos) {
        return std::nullopt;
      }
      text = text.substr(first_nonspace, text.find_last_not_of(" \t\r\n") - first_nonspace + 1);
      browser_key_t key {};
      if (text.size() != 2 * key.size()) {
        return std::nullopt;
      }
      for (std::size_t i = 0; i < key.size(); ++i) {
        const auto first = text.data() + 2 * i;
        const auto result = std::from_chars(first, first + 2, key[i], 16);
        if (result.ec != std::errc {} || result.ptr != first + 2) {
          return std::nullopt;
        }
      }
      return key.front() == 0x04 ? std::optional {key} : std::nullopt;
    }

    std::uint8_t authorize_browser(const std::uint8_t *key, std::size_t len, const char *peer, std::size_t peer_len) noexcept {
      try {
        const auto policy = browser_policy.load();
        if (!key || len != browser_key_t {}.size() || !peer || !policy) {
          return 0;
        }
        if (std::none_of(policy->keys.begin(), policy->keys.end(), [key](const auto &approved) {
          return std::equal(approved.begin(), approved.end(), key);
        })) {
          return 0;
        }
        const std::string_view remote {peer, peer_len};
        const auto split = remote.rfind(':');
        if (split == std::string_view::npos) {
          return 0;
        }
        auto host = remote.substr(0, split);
        if (host.starts_with('[') && host.ends_with(']')) {
          host = host.substr(1, host.size() - 2);
        }
        boost::system::error_code ec;
        const auto address = boost::asio::ip::make_address(host, ec);
        return !ec && net::from_address(net::addr_to_normalized_string(address)) <= policy->max_route;
      } catch (...) {
        return 0;
      }
    }

    std::string read_websocket_pem(const std::string &path) {
      constexpr std::uintmax_t max_pem = 1024 * 1024;
      std::error_code error;
      if (!std::filesystem::is_regular_file(path, error)) {
        return {};
      }
      const auto size = std::filesystem::file_size(path, error);
      if (error || size == 0 || size > max_pem) {
        return {};
      }
      std::string contents(size, '\0');
      std::ifstream input(path, std::ios::binary);
      if (!input.read(contents.data(), static_cast<std::streamsize>(size)) || input.peek() != std::char_traits<char>::eof()) {
        return {};
      }
      return contents;
    }

    crypto::creds_t create_browser_identity() {
      crypto::pkey_ctx_t ctx {EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr)};
      if (!ctx || EVP_PKEY_keygen_init(ctx.get()) != 1 ||
          EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) != 1) {
        return {};
      }
      EVP_PKEY *raw_key = nullptr;
      const auto generated = EVP_PKEY_keygen(ctx.get(), &raw_key);
      crypto::pkey_t key {raw_key};
      crypto::x509_t certificate {X509_new()};
      crypto::bignum_t serial {BN_new()};
      if (generated != 1 || !key || !certificate || !serial ||
          X509_set_version(certificate.get(), 2) != 1 ||
          BN_rand(serial.get(), 159, BN_RAND_TOP_ONE, BN_RAND_BOTTOM_ANY) != 1 ||
          !BN_to_ASN1_INTEGER(serial.get(), X509_get_serialNumber(certificate.get())) ||
          !X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) ||
          !X509_gmtime_adj(X509_getm_notAfter(certificate.get()), std::chrono::seconds(24h).count()) ||
          X509_set_pubkey(certificate.get(), key.get()) != 1) {
        return {};
      }
      constexpr unsigned char name[] = "Hermes Browser WebTransport";
      util::safe_ptr<X509_NAME, X509_NAME_free> subject {X509_NAME_new()};
      if (!subject || X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC, name, sizeof(name) - 1, -1, 0) != 1 ||
          X509_set_subject_name(certificate.get(), subject.get()) != 1 ||
          X509_set_issuer_name(certificate.get(), subject.get()) != 1) {
        return {};
      }
      util::safe_ptr<X509_EXTENSION, X509_EXTENSION_free> san {
        X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, "DNS:hermes")
      };
      if (!san || X509_add_ext(certificate.get(), san.get(), -1) != 1 ||
          X509_sign(certificate.get(), key.get(), EVP_sha256()) <= 0) {
        return {};
      }
      return {crypto::pem(certificate), crypto::pem(key)};
    }
  }

  browser_listener_t::browser_listener_t(std::string_view bind_ip, std::uint16_t port, std::string_view origin,
                                         std::span<const std::string> approved_keys, net::net_e max_route,
                                         browser_websocket_config_t websocket):
      bind_ip_ {bind_ip}, origin_ {origin}, websocket_ {std::move(websocket)}, requested_port_ {port} {
    if (!port) {
      return;
    }
    status_ = HESTIA_WEBTRANSPORT_INVALID_ARGUMENT;
    if (origin.empty() || approved_keys.empty()) {
      return;
    }
    auto policy = std::make_shared<browser_policy_t>();
    policy->max_route = max_route;
    for (const auto &text : approved_keys) {
      const auto key = parse_key(text);
      if (!key) {
        return;
      }
      policy->keys.push_back(*key);
    }
    std::shared_ptr<const browser_policy_t> empty;
    owns_policy_ = browser_policy.compare_exchange_strong(empty, std::move(policy));
  }

  browser_listener_t::~browser_listener_t() {
    stop();
    if (owns_policy_) {
      browser_policy.store(nullptr);
    }
  }

  void browser_listener_t::refresh(std::chrono::system_clock::time_point now) {
    if (!owns_policy_ || now < renew_at_) {
      return;
    }
    if (handle_ && now >= expires_at_) {
      stop();
    }
    const auto credentials = create_browser_identity();
    if (credentials.x509.empty() || credentials.pkey.empty()) {
      status_ = HESTIA_WEBTRANSPORT_INVALID_IDENTITY;
      return;
    }
    stop();
    const hestia_webtransport_browser_options options {
      bind_ip_.c_str(), requested_port_,
      reinterpret_cast<const std::uint8_t *>(credentials.x509.data()), credentials.x509.size(),
      reinterpret_cast<const std::uint8_t *>(credentials.pkey.data()), credentials.pkey.size(),
      origin_.c_str(), authorize_browser,
    };
    hestia_webtransport_browser_endpoint endpoint {};
    websocket_status_ = HESTIA_WEBTRANSPORT_WEBSOCKET_UNAVAILABLE;
    if (websocket_.url.empty()) {
      status_ = hestia_webtransport_browser_start(&options, &handle_, &endpoint);
    } else {
      const auto websocket_certificate = read_websocket_pem(websocket_.certificate);
      const auto websocket_key = read_websocket_pem(websocket_.private_key);
      if (websocket_certificate.empty() || websocket_key.empty()) {
        websocket_status_ = HESTIA_WEBTRANSPORT_INVALID_IDENTITY;
        status_ = hestia_webtransport_browser_start(&options, &handle_, &endpoint);
      } else {
        const hestia_webtransport_browser_websocket_options websocket_options {
          websocket_.url.c_str(),
          reinterpret_cast<const std::uint8_t *>(websocket_certificate.data()), websocket_certificate.size(),
          reinterpret_cast<const std::uint8_t *>(websocket_key.data()), websocket_key.size(),
        };
        status_ = hestia_webtransport_browser_start_with_websocket(&options, &websocket_options, &handle_, &endpoint, &websocket_status_);
      }
    }
    if (status_ == HESTIA_WEBTRANSPORT_OK) {
      port_ = endpoint.port;
      renew_at_ = now + 12h;
      expires_at_ = now + 24h;
      const std::lock_guard lock {browser_endpoint_mutex};
      active_browser_endpoint = browser_endpoint_t {
        port_,
        util::hex_vec(endpoint.certificate_hash, true),
        websocket_status_ == HESTIA_WEBTRANSPORT_OK ? websocket_.url : std::string {},
      };
      active_browser_handle = handle_;
      ++browser_listener_generation;
    }
  }

  void browser_listener_t::stop() noexcept {
    if (!handle_) {
      return;
    }
    {
      const std::lock_guard lock {browser_endpoint_mutex};
      active_browser_endpoint.reset();
      active_browser_handle = nullptr;
    }
    hestia_webtransport_browser_stop(std::exchange(handle_, nullptr));
    port_ = 0;
    renew_at_ = {};
    expires_at_ = {};
  }

  std::shared_ptr<media_offer_t> prepare_browser_media(std::string_view public_key_hex) {
    const auto key = parse_key(public_key_hex);
    const auto policy = browser_policy.load();
    if (!key || !policy || std::find(policy->keys.begin(), policy->keys.end(), *key) == policy->keys.end()) {
      return {};
    }
    auto offer = std::shared_ptr<media_offer_t>(new media_offer_t);
    hestia_webtransport_media_ticket ticket {};
    static_assert(HESTIA_WEBTRANSPORT_MEDIA_TICKET_BYTES == std::tuple_size_v<decltype(offer->ticket_)>);
    {
      const std::lock_guard lock {browser_endpoint_mutex};
      if (!active_browser_handle || !active_browser_endpoint) {
        return {};
      }
      offer->browser_certificate_sha256_ = active_browser_endpoint->certificate_sha256;
      offer->browser_websocket_url_ = active_browser_endpoint->websocket_url;
      if (hestia_webtransport_browser_prepare_media(active_browser_handle, key->data(), key->size(), &ticket, &offer->source_) != HESTIA_WEBTRANSPORT_OK) {
        return {};
      }
      offer->port_ = active_browser_endpoint->port;
      offer->listener_generation_ = browser_listener_generation;
      offer->cancel_ = cancel_browser_offer;
    }
    std::copy_n(ticket.bytes, offer->ticket_.size(), offer->ticket_.begin());
    return offer;
  }

  std::optional<browser_endpoint_t> advertised_browser_endpoint() {
    const std::lock_guard lock {browser_endpoint_mutex};
    return active_browser_endpoint;
  }
}
