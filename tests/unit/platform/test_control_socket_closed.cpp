/**
 * @file tests/unit/platform/test_control_socket_closed.cpp
 * @brief A compositor or broker that hangs up on a request must not end Hermes.
 */
#include "../../helpers/posix_fixture.h"
#include "../../tests_common.h"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <src/config.h>
#include <src/platform/linux/card_broker.h>
#include <src/platform/linux/virtual_display.h>
#include <string>
#include <thread>

namespace {
  volatile std::sig_atomic_t sigpipes;

  void count_sigpipe(int) {
    sigpipes = sigpipes + 1;
  }

  /** Counts SIGPIPE instead of dying from it, and hangs up on everyone who connects. */
  class ControlSocketClosed: public testing::Test {
  protected:
    void SetUp() override {
      std::string pattern = (std::filesystem::temp_directory_path() / "hermes-hup-XXXXXX").string();
      ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
      root = pattern;

      sigpipes = 0;

      struct sigaction action {};

      action.sa_handler = count_sigpipe;
      ASSERT_EQ(::sigaction(SIGPIPE, &action, &previous_action), 0);

      if (const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); probe >= 0) {
        ::close(probe);
      } else if (errno == EPERM && !std::getenv("HERMES_TEST_REQUIRE_UNIX_SOCKETS")) {
        GTEST_SKIP() << "This namespace denies Unix sockets; IPC tests run in the broker CI job";
      }
    }

    void TearDown() override {
      stop = true;
      if (server.joinable()) {
        server.join();
      }
      ::sigaction(SIGPIPE, &previous_action, nullptr);
      for (const auto &[name, value] : previous_environment) {
        if (value) {
          ::setenv(name.c_str(), value->c_str(), 1);
        } else {
          ::unsetenv(name.c_str());
        }
      }
      std::filesystem::remove_all(root);
    }

    void set_environment(const std::string &name, const std::string &value) {
      const char *previous = std::getenv(name.c_str());
      previous_environment.emplace(name, previous ? std::optional<std::string> {previous} : std::nullopt);
      ::setenv(name.c_str(), value.c_str(), 1);
    }

    void hang_up_on_everyone(const std::filesystem::path &path) {
      server = std::thread {[this, listener = fixture::unix_listener(path, 8)]() {
        while (!stop) {
          pollfd ready {listener.get(), POLLIN, 0};
          if (::poll(&ready, 1, 50) == 1) {
            ::close(::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
          }
        }
      }};
    }

    /**
     * The peer has to win a race for the write to fail, which it does within a
     * few connections; enough are made that it cannot lose all of them.
     */
    static void many_times(const std::function<void()> &request) {
      for (int attempt = 0; attempt < 500 && sigpipes == 0; ++attempt) {
        request();
      }
    }

    std::filesystem::path root;
    std::atomic_bool stop {false};
    std::thread server;

    struct sigaction previous_action {};

    std::map<std::string, std::optional<std::string>> previous_environment;
  };
}  // namespace

TEST_F(ControlSocketClosed, HyprlandHangingUpFailsTheRequestOnly) {
  std::filesystem::create_directories(root / "hypr" / "test");
  set_environment("XDG_CURRENT_DESKTOP", "Hyprland");
  set_environment("XDG_RUNTIME_DIR", root.string());
  set_environment("HYPRLAND_INSTANCE_SIGNATURE", "test");
  hang_up_on_everyone(root / "hypr" / "test" / ".socket.sock");

  const auto previous_backend = config::video.virtual_display_backend;
  config::video.virtual_display_backend = "evdi";
  VDISPLAY::closeVDisplayDevice();
  EXPECT_EQ(VDISPLAY::openVDisplayDevice(), VDISPLAY::DRIVER_STATUS::OK);
  many_times([]() {
    EXPECT_EQ(VDISPLAY::createVirtualDisplay("uid", "client", 1280, 720, 60000, uuid_util::uuid_t::generate()), "");
  });
  VDISPLAY::closeVDisplayDevice();
  config::video.virtual_display_backend = previous_backend;

  EXPECT_EQ(sigpipes, 0);
}

TEST_F(ControlSocketClosed, CardBrokerHangingUpFailsTheRequestOnly) {
  set_environment("HERMES_CARD_BROKER_SOCKET", (root / "broker").string());
  hang_up_on_everyone(root / "broker");

  many_times([]() {
    EXPECT_FALSE(VDISPLAY::card_broker::create());
  });

  EXPECT_EQ(sigpipes, 0);
}
