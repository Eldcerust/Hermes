/**
 * @file src/paired_client_registry.h
 * @brief Re-resolving a verified client against the current paired-client registry.
 */
#pragma once

// standard includes
#include <memory>
#include <vector>

// local includes
#include "crypto.h"

namespace nvhttp {

  /**
   * @brief Find the registry record that still authorizes a client verified earlier.
   * @details A TLS connection verifies its client certificate once, at the handshake,
   * but HTTP keep-alive serves every later request on that connection with the record
   * found then. Since then the device may have been unpaired, or the registry reloaded
   * with fresh records that carry its current permissions. Callers authorize each
   * request with the record returned here instead.
   *
   * A record matches on both its uuid and its certificate, so a device that was
   * unpaired and paired again with another certificate does not inherit connections
   * opened with the old one.
   * @param devices The current paired-client registry.
   * @param verified The record the connection was verified with.
   * @return The current record, or nullptr when the client is no longer paired.
   */
  inline crypto::p_named_cert_t find_current_paired_client(
    const std::vector<crypto::p_named_cert_t> &devices,
    const crypto::named_cert_t &verified
  ) {
    if (verified.uuid.empty() || verified.cert.empty()) {
      return nullptr;
    }
    for (const auto &device : devices) {
      if (device && device->uuid == verified.uuid && device->cert == verified.cert) {
        return device;
      }
    }
    return nullptr;
  }

  /**
   * @brief The paired-client record a request was authorized with, if any.
   * @details Requests carry it in their untyped `userp` slot.
   */
  inline crypto::p_named_cert_t request_client(const std::shared_ptr<void> &userp) {
    return std::static_pointer_cast<const crypto::named_cert_t>(userp);
  }

  /**
   * @brief Attach a paired-client record to a request.
   * @details `userp` is a `std::shared_ptr<void>`, which can't hold a pointer to
   * const. The record stays immutable: it is only read back through request_client().
   */
  inline void set_request_client(std::shared_ptr<void> &userp, crypto::p_named_cert_t client) {
    userp = std::const_pointer_cast<crypto::named_cert_t>(std::move(client));
  }

}  // namespace nvhttp
