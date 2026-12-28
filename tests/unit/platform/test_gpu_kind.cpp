/**
 * @file tests/unit/platform/test_gpu_kind.cpp
 * @brief Tests for preferring graphics cards over built-in GPUs.
 */
#include "../../tests_common.h"

#ifdef __linux__

  #include "src/platform/linux/gpu_kind.h"

  #include <fcntl.h>
  #include <map>
  #include <optional>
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

namespace {
  /// Runs any_gpu_can() over fake GPUs and records which were asked.
  struct fake_gpus_t {
    std::map<std::string, std::optional<bool>> answers;
    bool default_answer = false;
    std::vector<std::string> asked {};

    bool probe(const std::vector<platf::gpu_node_t> &gpus, bool chosen) {
      asked.clear();
      return platf::any_gpu_can(
        gpus,
        chosen,
        [this](const platf::gpu_node_t &gpu) {
          asked.push_back(gpu.path);
          return answers.at(gpu.path);
        },
        [this]() {
          asked.push_back("default");
          return default_answer;
        }
      );
    }
  };

  using asked_t = std::vector<std::string>;
}  // namespace

TEST(GpuProbe, StopsAtTheFirstGpuThatWorks) {
  fake_gpus_t fake {{{"card", true}, {"built-in", true}}};
  EXPECT_TRUE(fake.probe(platf::cards_first({{"built-in", gpu_kind_e::built_in}, {"card", gpu_kind_e::card}}), false));
  EXPECT_EQ(fake.asked, asked_t {"card"});
}

TEST(GpuProbe, AnotherGpuStandsInForOneThatCannotEncode) {
  fake_gpus_t fake {{{"old", false}, {"broken", std::nullopt}, {"new", true}}};
  EXPECT_TRUE(fake.probe({{"old"}, {"broken"}, {"new"}}, false));
  EXPECT_EQ(fake.asked, (asked_t {"old", "broken", "new"}));
}

TEST(GpuProbe, OnlyBuiltInGpuIsEnough) {
  fake_gpus_t fake {{{"built-in", true}}};
  EXPECT_TRUE(fake.probe({{"built-in", gpu_kind_e::built_in}}, false));
  EXPECT_EQ(fake.asked, asked_t {"built-in"});
}

TEST(GpuProbe, ChosenGpuDecides) {
  fake_gpus_t fake {{{"chosen", false}}, true};
  EXPECT_FALSE(fake.probe({{"chosen"}}, true));
  EXPECT_EQ(fake.asked, asked_t {"chosen"});
}

TEST(GpuProbe, DefaultDeviceIsTheLastResort) {
  // A stream then converts on the CPU and encodes on the default device.
  fake_gpus_t fake {{{"gpu", std::nullopt}}, true};
  EXPECT_TRUE(fake.probe({{"gpu"}}, false));
  EXPECT_TRUE(fake.probe({{"gpu"}}, true));
  EXPECT_EQ(fake.asked, (asked_t {"gpu", "default"}));
  EXPECT_TRUE(fake.probe({}, false));
  fake.default_answer = false;
  EXPECT_FALSE(fake.probe({{"gpu"}}, false));
}

TEST(GpuKind, NotAGpuIsUnknown) {
  const int fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(platf::gpu_kind(fd), gpu_kind_e::unknown);
  ::close(fd);
}

#endif
