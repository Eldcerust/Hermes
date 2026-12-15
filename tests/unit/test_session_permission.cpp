/**
 * @file tests/unit/test_session_permission.cpp
 * @brief Test that a stream keeps the newest record's permissions, whatever order updates arrive in.
 */
#include "../tests_common.h"

#include <thread>
#include <vector>

#include <src/session_permission.h>

using crypto::PERM;

TEST(SessionPermissionTest, StartsWithTheLaunchRecord) {
  stream::session_permission_t permission;
  permission.reset(PERM::_default, 4);
  EXPECT_EQ(permission.get(), PERM::_default);
  EXPECT_EQ(permission.revision(), 4u);
}

TEST(SessionPermissionTest, ANewerRecordReplacesAnOlderOne) {
  stream::session_permission_t permission;
  permission.reset(PERM::_all, 4);
  EXPECT_TRUE(permission.apply(PERM::_default, 7));
  EXPECT_EQ(permission.get(), PERM::_default);
}

TEST(SessionPermissionTest, AnOlderRecordArrivingLateIsIgnored) {
  // The Web UI applied revision 9 while a starting stream still held revision 7.
  stream::session_permission_t permission;
  permission.reset(PERM::_all, 4);
  ASSERT_TRUE(permission.apply(PERM::list, 9));
  EXPECT_FALSE(permission.apply(PERM::_all, 7));
  EXPECT_EQ(permission.get(), PERM::list);
  EXPECT_EQ(permission.revision(), 9u);
}

TEST(SessionPermissionTest, TheSameRecordAppliedTwiceIsHarmless) {
  stream::session_permission_t permission;
  permission.reset(PERM::_all, 4);
  EXPECT_TRUE(permission.apply(PERM::_default, 5));
  EXPECT_TRUE(permission.apply(PERM::_default, 5));
  EXPECT_EQ(permission.get(), PERM::_default);
}

TEST(SessionPermissionTest, ConcurrentUpdatesEndOnTheNewestRecord) {
  stream::session_permission_t permission;
  permission.reset(PERM::_all, 0);

  // Each revision carries its own permission, so the end state names the winner.
  auto perm_for = [](std::uint32_t revision) {
    return revision % 2 == 0 ? PERM::_default : PERM::list;
  };
  constexpr std::uint32_t last = 4000;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (std::uint32_t revision = 1 + t; revision <= last; revision += 4) {
        permission.apply(perm_for(revision), revision);
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  EXPECT_EQ(permission.revision(), last);
  EXPECT_EQ(permission.get(), perm_for(last));
}
