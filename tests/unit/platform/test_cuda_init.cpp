/**
 * @file tests/unit/platform/test_cuda_init.cpp
 * @brief Tests that the shared CUDA function table is loaded only once.
 */
#include "../../tests_common.h"

#ifdef HERMES_BUILD_CUDA
  #include <atomic>
  #include <cstdlib>
  #include <ffnvcodec/dynlink_loader.h>
  #include <src/platform/linux/cuda.h>
  #include <src/utility.h>
  #include <thread>
  #include <vector>

namespace {
  // The entries of a CUDA function table are plain function pointers, so the
  // fakes share this state.
  struct fake_driver_t {
    std::atomic<int> table_loads;
    std::atomic<int> cu_inits;
    std::atomic<int> failing_cu_inits;
    std::atomic<int> error_lookups;
  };

  fake_driver_t &driver() {
    static fake_driver_t state;
    return state;
  }

  void reset_driver() {
    driver().table_loads = 0;
    driver().cu_inits = 0;
    driver().failing_cu_inits = 0;
    driver().error_lookups = 0;
  }

  // Loads a table the way cuda_load_functions does, including freeing the
  // one it is given first, without needing the CUDA driver.
  int load_fake_table(CudaFunctions **table) {
    ++driver().table_loads;
    cuda_free_functions(table);
    *table = static_cast<CudaFunctions *>(std::calloc(1, sizeof(CudaFunctions)));
    (*table)->cuInit = [](unsigned int) {
      ++driver().cu_inits;
      if (driver().failing_cu_inits > 0) {
        --driver().failing_cu_inits;
        return CUDA_ERROR_UNKNOWN;
      }
      return CUDA_SUCCESS;
    };
    (*table)->cuGetErrorName = [](CUresult, const char **text) {
      ++driver().error_lookups;
      *text = "fake";
      return CUDA_SUCCESS;
    };
    (*table)->cuGetErrorString = [](CUresult, const char **text) {
      *text = "failure";
      return CUDA_SUCCESS;
    };
    return 0;
  }

  int failing_load_table(CudaFunctions **) {
    ++driver().table_loads;
    return -1;
  }
}  // namespace

TEST(CudaInitTest, LoadsTheTableOnlyOnce) {
  CudaFunctions *table = nullptr;
  auto free_table = util::fail_guard([&table] {
    cuda_free_functions(&table);
  });
  reset_driver();

  ASSERT_EQ(cuda::init(&table, load_fake_table), 0);
  const auto *loaded = table;
  // Every new stream and every NvFBC display listing calls init() again while
  // running streams keep calling through the table.
  ASSERT_EQ(cuda::init(&table, load_fake_table), 0);

  EXPECT_EQ(driver().table_loads.load(), 1);
  EXPECT_EQ(driver().cu_inits.load(), 2);
  EXPECT_EQ(table, loaded);
}

TEST(CudaInitTest, ConcurrentCallersLoadTheTableOnce) {
  CudaFunctions *table = nullptr;
  auto free_table = util::fail_guard([&table] {
    cuda_free_functions(&table);
  });
  reset_driver();

  std::vector<std::thread> threads;
  std::atomic<int> failures {0};
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&] {
      if (cuda::init(&table, load_fake_table)) {
        ++failures;
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(driver().table_loads.load(), 1);
  EXPECT_EQ(driver().cu_inits.load(), 8);
}

TEST(CudaInitTest, RetriesLoadingAfterAFailure) {
  CudaFunctions *table = nullptr;
  auto free_table = util::fail_guard([&table] {
    cuda_free_functions(&table);
  });
  reset_driver();

  EXPECT_NE(cuda::init(&table, failing_load_table), 0);
  EXPECT_EQ(cuda::init(&table, load_fake_table), 0);

  EXPECT_EQ(driver().table_loads.load(), 2);
}

TEST(CudaInitTest, RetriesCuInitWithTheSameTable) {
  CudaFunctions *table = nullptr;
  auto free_table = util::fail_guard([&table] {
    cuda_free_functions(&table);
  });
  reset_driver();
  driver().failing_cu_inits = 1;

  EXPECT_NE(cuda::init(&table, load_fake_table), 0);
  EXPECT_EQ(driver().error_lookups.load(), 1);

  const auto *loaded = table;
  EXPECT_EQ(cuda::init(&table, load_fake_table), 0);
  EXPECT_EQ(table, loaded);
  EXPECT_EQ(driver().table_loads.load(), 1);
}
#endif
