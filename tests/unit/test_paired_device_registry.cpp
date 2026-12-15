/**
 * @file tests/unit/test_paired_device_registry.cpp
 * @brief Test pairing, unpairing and editing devices against a real state file.
 */
#include "../tests_common.h"

#include <atomic>
#include <functional>
#include <filesystem>
#include <fstream>
#include <set>
#include <thread>

#include <nlohmann/json.hpp>
#include <src/config.h>
#include <src/file_handler.h>
#include <src/nvhttp.h>
#include <src/rtsp.h>

namespace fs = std::filesystem;

namespace {
  std::shared_ptr<crypto::named_cert_t> make_device(const std::string &uuid, bool allow_direct_internet = false) {
    auto device = std::make_shared<crypto::named_cert_t>();
    device->name = uuid;
    device->uuid = uuid;
    device->cert = uuid + "-cert";
    device->perm = crypto::PERM::_all;
    device->enable_legacy_ordering = true;
    device->allow_client_commands = true;
    device->always_use_virtual_display = false;
    device->allow_direct_internet = allow_direct_internet;
    return device;
  }

  bool edit_device(const std::string &uuid, const std::string &name, crypto::PERM perm, std::optional<bool> allow_direct_internet = std::nullopt) {
    return nvhttp::update_device_info(uuid, name, "", {}, {}, perm, true, true, false, allow_direct_internet);
  }

  crypto::p_named_cert_t current(const std::string &uuid) {
    crypto::named_cert_t verified;
    verified.uuid = uuid;
    verified.cert = uuid + "-cert";
    return nvhttp::current_paired_client(&verified);
  }

  std::set<std::string> uuids_in_memory() {
    std::set<std::string> uuids;
    for (const auto &device : nvhttp::get_all_clients()) {
      uuids.insert(device.at("uuid").get<std::string>());
    }
    return uuids;
  }

  std::set<std::string> uuids_in_file() {
    std::ifstream in(config::nvhttp.file_state);
    nlohmann::json tree;
    in >> tree;
    std::set<std::string> uuids;
    for (const auto &device : tree["root"]["named_devices"]) {
      uuids.insert(device.at("uuid").get<std::string>());
    }
    return uuids;
  }

  /**
   * Points the host at a state file in a fresh directory, with persistence on,
   * and starts from an empty registry. The anchor device keeps the registry from
   * emptying, which would stop running apps.
   */
  class PairedDeviceRegistryTest: public testing::Test {
  protected:
    void SetUp() override {
      saved_file_state = config::nvhttp.file_state;
      saved_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];

      dir = fs::temp_directory_path() / ("hermes-registry-" + std::to_string(::getpid()) + "-" + testing::UnitTest::GetInstance()->current_test_info()->name());
      fs::remove_all(dir);
      fs::create_directories(dir);
      config::nvhttp.file_state = (dir / "state.json").string();
      config::sunshine.flags[config::flag::FRESH_STATE] = false;

      nvhttp::load_state();
      nvhttp::erase_all_clients();
      ASSERT_TRUE(nvhttp::add_authorized_client(make_device("anchor")));
    }

    void TearDown() override {
      // Leave an empty registry and no pending revocations for the next test.
      std::error_code ec;
      fs::remove_all(config::nvhttp.file_state, ec);
      nvhttp::erase_all_clients();
      fs::remove_all(dir, ec);
      config::nvhttp.file_state = saved_file_state;
      config::sunshine.flags[config::flag::FRESH_STATE] = saved_fresh_state;
    }

    /** Make the next saves fail: the state file's path becomes a directory. */
    std::string break_state_file() {
      const auto contents = file_handler::read_file(config::nvhttp.file_state.c_str());
      fs::remove(config::nvhttp.file_state);
      fs::create_directory(config::nvhttp.file_state);
      return contents;
    }

    void restore_state_file(const std::string &contents) {
      fs::remove_all(config::nvhttp.file_state);
      std::ofstream(config::nvhttp.file_state) << contents;
    }

    std::string journal_path() const {
      return config::nvhttp.file_state + ".revocations";
    }

    fs::path dir;
    std::string saved_file_state;
    bool saved_fresh_state {};
  };
}  // namespace

TEST_F(PairedDeviceRegistryTest, ConcurrentPairAndUnpairKeepMemoryAndFileInStep) {
  constexpr int threads = 4;
  constexpr int devices_per_thread = 12;

  std::vector<std::thread> workers;
  for (int t = 0; t < threads; ++t) {
    workers.emplace_back([t] {
      for (int i = 0; i < devices_per_thread; ++i) {
        const auto uuid = "device-" + std::to_string(t) + "-" + std::to_string(i);
        EXPECT_TRUE(nvhttp::add_authorized_client(make_device(uuid)));
        if (i % 2 == 1) {
          EXPECT_TRUE(nvhttp::unpair_client(uuid));
        }
      }
    });
  }
  for (auto &worker : workers) {
    worker.join();
  }

  std::set<std::string> expected {"anchor"};
  for (int t = 0; t < threads; ++t) {
    for (int i = 0; i < devices_per_thread; i += 2) {
      expected.insert("device-" + std::to_string(t) + "-" + std::to_string(i));
    }
  }
  EXPECT_EQ(uuids_in_memory(), expected);
  EXPECT_EQ(uuids_in_file(), expected);

  nvhttp::load_state();
  EXPECT_EQ(uuids_in_memory(), expected);
}

TEST_F(PairedDeviceRegistryTest, ConcurrentPairingsGiveFullPermissionToOneDevice) {
  nvhttp::erase_all_clients();

  constexpr int pairings = 8;
  std::vector<std::thread> workers;
  for (int i = 0; i < pairings; ++i) {
    workers.emplace_back([i] {
      auto device = make_device("first-" + std::to_string(i));
      device->perm = crypto::PERM::_default;
      EXPECT_TRUE(nvhttp::add_authorized_client(device));
    });
  }
  for (auto &worker : workers) {
    worker.join();
  }

  int full = 0;
  for (int i = 0; i < pairings; ++i) {
    const auto device = current("first-" + std::to_string(i));
    ASSERT_NE(device, nullptr);
    full += device->perm == crypto::PERM::_all;
  }
  EXPECT_EQ(full, 1);
}

TEST_F(PairedDeviceRegistryTest, ReadersAlwaysSeeOneWholeVersionOfARecord) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  ASSERT_TRUE(edit_device("phone", "v0", crypto::PERM::_all));

  // Even versions grant everything, odd ones only viewing. A reader that sees
  // one version's name with another's permissions caught a record mid-edit.
  std::atomic<bool> done {false};
  std::atomic<int> torn {0};
  std::atomic<int> reads {0};
  std::thread reader([&] {
    while (!done.load()) {
      const auto device = current("phone");
      ASSERT_NE(device, nullptr);
      const int version = std::stoi(device->name.substr(1));
      const auto expected = version % 2 == 0 ? crypto::PERM::_all : crypto::PERM::_allow_view;
      torn += device->perm != expected;
      ++reads;
    }
  });

  for (int version = 0; version < 200; ++version) {
    const auto perm = version % 2 == 0 ? crypto::PERM::_all : crypto::PERM::_allow_view;
    EXPECT_TRUE(edit_device("phone", "v" + std::to_string(version), perm));
  }
  done = true;
  reader.join();

  EXPECT_GT(reads.load(), 0);
  EXPECT_EQ(torn.load(), 0);
}

TEST_F(PairedDeviceRegistryTest, PendingLaunchTakesTheCurrentRecord) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));

  rtsp_stream::launch_session_t launch;
  launch.paired_client = current("phone");
  launch.perm = crypto::PERM::_all;

  // Permissions narrowed after /launch reach the stream.
  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_allow_view));
  EXPECT_TRUE(rtsp_stream::refresh_launch_authorization(launch));
  EXPECT_EQ(launch.perm, crypto::PERM::_allow_view);
  EXPECT_EQ(launch.paired_client, current("phone"));

  // Losing view permission refuses the launch.
  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::list));
  EXPECT_FALSE(rtsp_stream::refresh_launch_authorization(launch));
}

TEST_F(PairedDeviceRegistryTest, PendingInternetLaunchNeedsCurrentInternetApproval) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone", true)));

  rtsp_stream::launch_session_t launch;
  launch.paired_client = current("phone");
  launch.perm = crypto::PERM::_all;
  launch.internet_route = true;
  EXPECT_TRUE(rtsp_stream::refresh_launch_authorization(launch));

  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_all, false));
  EXPECT_FALSE(rtsp_stream::refresh_launch_authorization(launch));

  // The same launch from the local network is still allowed.
  launch.internet_route = false;
  EXPECT_TRUE(rtsp_stream::refresh_launch_authorization(launch));
}

TEST_F(PairedDeviceRegistryTest, PendingLaunchOfAnUnpairedDeviceIsRefused) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));

  rtsp_stream::launch_session_t launch;
  launch.paired_client = current("phone");
  launch.perm = crypto::PERM::_all;

  ASSERT_TRUE(nvhttp::unpair_client("phone"));
  EXPECT_FALSE(rtsp_stream::refresh_launch_authorization(launch));
}

TEST_F(PairedDeviceRegistryTest, RevocationsSurviveARestartAfterAFailedSave) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("tablet", true)));
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("laptop")));

  const auto old_contents = break_state_file();

  EXPECT_THROW(nvhttp::unpair_client("phone"), nvhttp::state_save_error);
  EXPECT_THROW(edit_device("tablet", "tablet", crypto::PERM::_all, false), nvhttp::state_save_error);
  EXPECT_THROW(edit_device("laptop", "laptop", crypto::PERM::_default), nvhttp::state_save_error);

  // In effect at once.
  EXPECT_EQ(current("phone"), nullptr);
  EXPECT_FALSE(current("tablet")->allow_direct_internet);
  EXPECT_EQ(current("laptop")->perm, crypto::PERM::_default);
  EXPECT_TRUE(fs::exists(journal_path()));

  // Restart with the state file the failed saves left behind.
  restore_state_file(old_contents);
  nvhttp::load_state();
  EXPECT_EQ(current("phone"), nullptr);
  ASSERT_NE(current("tablet"), nullptr);
  EXPECT_FALSE(current("tablet")->allow_direct_internet);
  ASSERT_NE(current("laptop"), nullptr);
  EXPECT_EQ(current("laptop")->perm, crypto::PERM::_default);

  // Once a save works, the state file holds them and the journal goes.
  EXPECT_TRUE(nvhttp::retry_pending_state_save());
  EXPECT_FALSE(fs::exists(journal_path()));
  EXPECT_EQ(uuids_in_file(), (std::set<std::string> {"anchor", "tablet", "laptop"}));
  nvhttp::load_state();
  EXPECT_EQ(current("phone"), nullptr);
  EXPECT_FALSE(current("tablet")->allow_direct_internet);
  EXPECT_EQ(current("laptop")->perm, crypto::PERM::_default);
}

TEST_F(PairedDeviceRegistryTest, AFailedPairingIsRefusedAndLeavesNoRecord) {
  const auto old_contents = break_state_file();

  EXPECT_FALSE(nvhttp::add_authorized_client(make_device("phone")));
  EXPECT_EQ(current("phone"), nullptr);

  restore_state_file(old_contents);
}

TEST_F(PairedDeviceRegistryTest, GrantingAccessDoesNotWriteAJournal) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_default));
  const auto old_contents = break_state_file();

  EXPECT_THROW(edit_device("phone", "renamed", crypto::PERM::_all, true), nvhttp::state_save_error);
  EXPECT_FALSE(fs::exists(journal_path()));

  restore_state_file(old_contents);
}

TEST_F(PairedDeviceRegistryTest, AnUnreadableJournalFailsClosed) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone", true)));
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("tablet")));
  std::ofstream(journal_path()) << "{ not json";

  nvhttp::load_state();
  for (const auto *uuid : {"phone", "tablet"}) {
    const auto device = current(uuid);
    ASSERT_NE(device, nullptr) << uuid;
    EXPECT_EQ(device->perm, crypto::PERM::_no) << uuid;
    EXPECT_FALSE(device->allow_direct_internet) << uuid;
  }
  // Kept for inspection, out of the way of the next save.
  EXPECT_FALSE(fs::exists(journal_path()));
  EXPECT_TRUE(fs::exists(journal_path() + ".unreadable"));

  // The save stores the lockout; permissions come back only when granted again.
  EXPECT_TRUE(nvhttp::retry_pending_state_save());
  nvhttp::load_state();
  EXPECT_EQ(current("phone")->perm, crypto::PERM::_no);
  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_default));
  EXPECT_EQ(current("phone")->perm, crypto::PERM::_default);
}

TEST_F(PairedDeviceRegistryTest, AJournalWithAnUnknownEntryFailsClosed) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  std::ofstream(journal_path()) << R"({"revocations": [{"type": "something-new", "uuid": "phone", "cert": "phone-cert"}]})";

  nvhttp::load_state();
  EXPECT_EQ(current("phone")->perm, crypto::PERM::_no);
}

TEST_F(PairedDeviceRegistryTest, AnAllDevicesEntryWrittenAfterAFailedSaveSurvivesARestart) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  std::ofstream(journal_path()) << "{ not json";
  // Startup can't read the journal...
  nvhttp::load_state();
  ASSERT_EQ(current("phone")->perm, crypto::PERM::_no);
  // ...and then can't save either.
  const auto old_contents = break_state_file();
  EXPECT_FALSE(nvhttp::retry_pending_state_save());
  // A later revocation rewrites the journal; the lockout must stay in it.
  EXPECT_THROW(nvhttp::unpair_client("anchor"), nvhttp::state_save_error);

  restore_state_file(old_contents);
  nvhttp::load_state();
  ASSERT_NE(current("phone"), nullptr);
  EXPECT_EQ(current("phone")->perm, crypto::PERM::_no);
  EXPECT_EQ(current("anchor"), nullptr);
}

namespace {
  std::string save_error_message(const std::function<void()> &change) {
    try {
      change();
    } catch (const nvhttp::state_save_error &e) {
      return e.what();
    }
    return {};
  }
}  // namespace

TEST_F(PairedDeviceRegistryTest, SaveErrorsSayWhetherTheChangeSurvivesARestart) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("tablet")));
  ASSERT_TRUE(edit_device("tablet", "tablet", crypto::PERM::_default));
  const auto old_contents = break_state_file();

  // A revocation the journal holds.
  EXPECT_NE(save_error_message([] { nvhttp::unpair_client("phone"); }).find("stays in effect after a restart"), std::string::npos);

  // A grant isn't journaled.
  EXPECT_NE(save_error_message([] { edit_device("tablet", "tablet", crypto::PERM::_all); }).find("will be lost on restart"), std::string::npos);

  // A revocation the journal couldn't hold either.
  fs::remove(journal_path());
  fs::create_directory(journal_path());
  EXPECT_NE(save_error_message([] { edit_device("tablet", "tablet", crypto::PERM::_default); }).find("or record the change for a restart"), std::string::npos);

  fs::remove_all(journal_path());
  restore_state_file(old_contents);
}

TEST_F(PairedDeviceRegistryTest, EveryPublishedRecordHasANewerRevision) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));
  const auto first = current("phone")->revision;
  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_default));
  const auto second = current("phone")->revision;
  EXPECT_GT(second, first);
  nvhttp::load_state();
  EXPECT_GT(current("phone")->revision, second);
}

TEST_F(PairedDeviceRegistryTest, PendingLaunchCarriesTheRevisionOfTheRecordItRead) {
  ASSERT_TRUE(nvhttp::add_authorized_client(make_device("phone")));

  rtsp_stream::launch_session_t launch;
  launch.paired_client = current("phone");
  launch.perm = crypto::PERM::_all;
  const auto at_launch = launch.paired_client->revision;

  ASSERT_TRUE(edit_device("phone", "phone", crypto::PERM::_default));
  ASSERT_TRUE(rtsp_stream::refresh_launch_authorization(launch));
  EXPECT_GT(launch.paired_client->revision, at_launch);
  EXPECT_EQ(launch.paired_client->revision, current("phone")->revision);
}
