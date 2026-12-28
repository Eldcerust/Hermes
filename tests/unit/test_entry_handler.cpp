/**
 * @file tests/unit/test_entry_handler.cpp
 * @brief Test src/entry_handler.*.
 */
#include "../tests_environment.h"
#include "../tests_log_checker.h"

#include <filesystem>
#include <src/config.h>
#include <src/entry_handler.h>
#include <utility>

namespace {
  class LifetimeTest: public ::testing::Test {
  protected:
    void SetUp() override {
      saved_exit_code = lifetime::desired_exit_code.exchange(0);
    }

    void TearDown() override {
      lifetime::desired_exit_code = saved_exit_code;
    }

    int saved_exit_code = 0;
  };
}  // namespace

TEST(EntryHandlerTests, LogPublisherDataTest) {
  // call log_publisher_data
  log_publisher_data();

  const auto log_file = SunshineEnvironment::log_path();
  ASSERT_TRUE(log_checker::line_starts_with(log_file, "Info: Package Publisher: "));
  ASSERT_TRUE(log_checker::line_starts_with(log_file, "Info: Publisher Website: "));
  ASSERT_TRUE(log_checker::line_starts_with(log_file, "Info: Get support: "));
}

TEST_F(LifetimeTest, FailureIsNotReportedAsACleanExit) {
  lifetime::mark_failed();
  EXPECT_EQ(lifetime::desired_exit_code.load(), 1);
}

TEST_F(LifetimeTest, FailureKeepsAnExitCodeThatWasAlreadyChosen) {
  lifetime::desired_exit_code = 7;
  lifetime::mark_failed();
  EXPECT_EQ(lifetime::desired_exit_code.load(), 7);
}

TEST_F(LifetimeTest, HelpIsACleanExit) {
  char program[] = "hermes";
  char argument[] = "--help";
  char *argv[] = {program, argument, nullptr};

  EXPECT_NE(config::parse(2, argv), 0);
  EXPECT_EQ(lifetime::desired_exit_code.load(), 0);
}

TEST_F(LifetimeTest, BadCommandLineIsNotReportedAsACleanExit) {
  char program[] = "hermes";
  char argument[] = "-x";
  char *argv[] = {program, argument, nullptr};

  EXPECT_NE(config::parse(2, argv), 0);
  EXPECT_EQ(lifetime::desired_exit_code.load(), 1);
}

TEST_F(LifetimeTest, UnusableConfigurationIsNotReportedAsACleanExit) {
  // A folder that does not exist: the default apps.json cannot be copied there
  const auto folder = std::filesystem::path {::testing::TempDir()} / "hermes-no-such-folder";
  std::filesystem::remove_all(folder);
  const auto saved_config_file = std::exchange(config::sunshine.config_file, (folder / "hermes.conf").string());
  const auto saved_file_apps = std::exchange(config::stream.file_apps, (folder / "apps.json").string());

  char program[] = "hermes";
  char *argv[] = {program, nullptr};
  const int result = config::parse(1, argv);

  config::sunshine.config_file = saved_config_file;
  config::stream.file_apps = saved_file_apps;

  EXPECT_NE(result, 0);
  EXPECT_EQ(lifetime::desired_exit_code.load(), 1);
}
