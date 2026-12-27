/**
 * @file tests/unit/platform/test_restart.cpp
 * @brief Test what a restart runs after an update, and how it ends when it cannot.
 */
#include "../../tests_common.h"

#include <src/platform/linux/misc.h>

#include <cstdlib>
#include <string>

TEST(Restart, RunsTheFileHermesWasStartedFrom) {
  EXPECT_EQ(platf::restart_executable("/usr/bin/hermes"), "/usr/bin/hermes");
}

TEST(Restart, RunsTheNewFileAfterAPackageUpdate) {
  EXPECT_EQ(platf::restart_executable("/usr/bin/hermes (deleted)"), "/usr/bin/hermes");
}

TEST(Restart, KeepsAPathThatOnlyContainsTheMarker) {
  EXPECT_EQ(platf::restart_executable("/opt/old (deleted)/hermes"), "/opt/old (deleted)/hermes");
}

// As in platf::restart(): the exec happens while a process that main() ended
// with 0 exits. systemd only starts the service again if that is a failure.
TEST(Restart, AFailedRestartIsNotASuccessfulExit) {
  const auto restart_into_nothing = [] {
    std::atexit([] {
      platf::exec_or_fail("/nonexistent/hermes");
    });
    std::exit(EXIT_SUCCESS);
  };
  // Hermes's tests leave threads behind, so the child must not be a bare fork.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(restart_into_nothing(), testing::ExitedWithCode(EXIT_FAILURE), "");
}
