/**
 * @file tests/unit/platform/test_gpu_kind.cpp
 * @brief Tests for preferring graphics cards over built-in GPUs.
 */
#include "../../tests_common.h"

#ifdef __linux__

  #include "src/platform/linux/gpu_kind.h"

  #include <fcntl.h>
  #include <unistd.h>

using platf::gpu_kind_e;

namespace {
  std::vector<std::string> order(std::vector<platf::gpu_node_t> nodes) {
    std::vector<std::string> paths;
    for (auto &node : platf::cards_first(std::move(nodes))) {
      paths.push_back(std::move(node.path));
    }
    return paths;
  }
}  // namespace

TEST(GpuKind, CardGoesBeforeBuiltIn) {
  const std::vector<std::string> expected {"card", "built-in", "other"};
  EXPECT_EQ(order({{"other", gpu_kind_e::unknown}, {"built-in", gpu_kind_e::built_in}, {"card", gpu_kind_e::card}}), expected);
  EXPECT_EQ(order({{"card", gpu_kind_e::card}, {"built-in", gpu_kind_e::built_in}, {"other", gpu_kind_e::unknown}}), expected);
}

TEST(GpuKind, EqualGpusKeepTheirOrder) {
  for (const auto kind : {gpu_kind_e::card, gpu_kind_e::built_in, gpu_kind_e::unknown}) {
    EXPECT_EQ(order({{"first", kind}, {"second", kind}}), (std::vector<std::string> {"first", "second"}));
  }
}

TEST(GpuKind, OnlyGpuIsKept) {
  EXPECT_EQ(order({{"only", gpu_kind_e::built_in}}), std::vector<std::string> {"only"});
  EXPECT_TRUE(order({}).empty());
}

TEST(GpuKind, NotAGpuIsUnknown) {
  const int fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(platf::gpu_kind(fd), gpu_kind_e::unknown);
  ::close(fd);
}

#endif
