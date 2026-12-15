/**
 * @file tests/unit/test_paired_client_registry.cpp
 * @brief Test re-resolving a verified client against the current paired-client registry.
 */
#include "../tests_common.h"

#include <src/paired_client_registry.h>

namespace {
  crypto::p_named_cert_t make_device(const std::string &uuid, const std::string &cert, crypto::PERM perm = crypto::PERM::_all) {
    auto device = std::make_shared<crypto::named_cert_t>();
    device->uuid = uuid;
    device->cert = cert;
    device->perm = perm;
    return device;
  }
}  // namespace

TEST(PairedClientRegistryTest, FindsTheVerifiedRecordWhileStillPaired) {
  const auto phone = make_device("phone", "phone-cert");
  const auto laptop = make_device("laptop", "laptop-cert");
  const std::vector<crypto::p_named_cert_t> devices {phone, laptop};

  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *laptop), laptop);
}

TEST(PairedClientRegistryTest, RejectsAClientUnpairedAfterItsHandshake) {
  const auto phone = make_device("phone", "phone-cert");
  const auto laptop = make_device("laptop", "laptop-cert");
  std::vector<crypto::p_named_cert_t> devices {phone, laptop};

  // An open connection still holds the record it was verified with.
  const auto verified_on_connection = phone;
  devices.erase(devices.begin());

  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *verified_on_connection), nullptr);
  EXPECT_EQ(nvhttp::find_current_paired_client({}, *verified_on_connection), nullptr);
}

TEST(PairedClientRegistryTest, FollowsTheRecordAcrossARegistryReload) {
  // A reload replaces every record; the connection's copy no longer receives edits.
  const auto verified_on_connection = make_device("phone", "phone-cert", crypto::PERM::_all);
  const auto reloaded = make_device("phone", "phone-cert", crypto::PERM::_allow_view);
  const std::vector<crypto::p_named_cert_t> devices {make_device("laptop", "laptop-cert"), reloaded};

  const auto current = nvhttp::find_current_paired_client(devices, *verified_on_connection);
  ASSERT_EQ(current, reloaded);
  EXPECT_EQ(current->perm, crypto::PERM::_allow_view);
}

TEST(PairedClientRegistryTest, ADevicePairedAgainDoesNotInheritOldConnections) {
  const auto verified_on_connection = make_device("phone", "old-cert");
  const std::vector<crypto::p_named_cert_t> devices {make_device("phone", "new-cert")};

  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *verified_on_connection), nullptr);
}

TEST(PairedClientRegistryTest, ACertificateUnderAnotherUuidDoesNotMatch) {
  const auto verified_on_connection = make_device("phone", "shared-cert");
  const std::vector<crypto::p_named_cert_t> devices {make_device("tablet", "shared-cert")};

  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *verified_on_connection), nullptr);
}

TEST(PairedClientRegistryTest, IncompleteRecordsNeverMatch) {
  const std::vector<crypto::p_named_cert_t> devices {nullptr, make_device("", ""), make_device("phone", "")};

  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *make_device("", "")), nullptr);
  EXPECT_EQ(nvhttp::find_current_paired_client(devices, *make_device("phone", "")), nullptr);
}
