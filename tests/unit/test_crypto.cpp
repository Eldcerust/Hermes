/**
 * @file tests/unit/test_crypto.cpp
 * @brief Test src/crypto.* certificate chain verification.
 */
#include <gtest/gtest.h>

#include <atomic>
#include <src/crypto.h>
#include <thread>
#include <vector>

namespace {
  crypto::p_named_cert_t make_named_cert(const std::string &name, const std::string &pem) {
    auto named_cert = std::make_shared<crypto::named_cert_t>();
    named_cert->name = name;
    named_cert->uuid = name;
    named_cert->cert = pem;
    return named_cert;
  }

  struct CertChainTest: testing::Test {
    static void SetUpTestSuite() {
      paired_a = crypto::gen_creds("Hermes Test A", 2048);
      paired_b = crypto::gen_creds("Hermes Test B", 2048);
      unpaired = crypto::gen_creds("Hermes Test C", 2048);
    }

    inline static crypto::creds_t paired_a;
    inline static crypto::creds_t paired_b;
    inline static crypto::creds_t unpaired;
  };
}  // namespace

TEST_F(CertChainTest, VerifiesOnlyPairedCertificates) {
  crypto::cert_chain_t chain;
  auto a = make_named_cert("a", paired_a.x509);
  auto b = make_named_cert("b", paired_b.x509);
  chain.add(a);
  chain.add(b);

  auto x509_a = crypto::x509(paired_a.x509);
  auto x509_b = crypto::x509(paired_b.x509);
  auto x509_c = crypto::x509(unpaired.x509);

  crypto::p_named_cert_t out;
  EXPECT_EQ(chain.verify(x509_a.get(), out), nullptr);
  ASSERT_TRUE(out);
  EXPECT_EQ(out->name, "a");

  out.reset();
  EXPECT_EQ(chain.verify(x509_b.get(), out), nullptr);
  ASSERT_TRUE(out);
  EXPECT_EQ(out->name, "b");

  out.reset();
  EXPECT_NE(chain.verify(x509_c.get(), out), nullptr);
  EXPECT_FALSE(out);

  chain.replace({a});
  EXPECT_NE(chain.verify(x509_b.get(), out), nullptr);

  chain.clear();
  EXPECT_NE(chain.verify(x509_a.get(), out), nullptr);
  EXPECT_FALSE(out);
}

TEST_F(CertChainTest, ConcurrentVerifyWhileListIsReplaced) {
  crypto::cert_chain_t chain;
  auto a = make_named_cert("a", paired_a.x509);
  auto b = make_named_cert("b", paired_b.x509);
  chain.replace({a});

  std::atomic_bool stop {false};
  std::atomic_int bad_results {0};
  std::atomic_int verifications {0};

  auto x509_a = crypto::x509(paired_a.x509);
  auto x509_c = crypto::x509(unpaired.x509);

  std::vector<std::thread> verifiers;
  for (int i = 0; i < 6; ++i) {
    verifiers.emplace_back([&, i]() {
      while (!stop.load(std::memory_order_relaxed)) {
        crypto::p_named_cert_t out;
        if (i % 2 == 0) {
          // "a" is present in every published list, so it must always verify.
          if (chain.verify(x509_a.get(), out) != nullptr || !out || out->name != "a") {
            ++bad_results;
          }
        } else {
          // The unpaired certificate must never verify, whatever the list holds.
          if (chain.verify(x509_c.get(), out) == nullptr || out) {
            ++bad_results;
          }
        }
        ++verifications;
      }
    });
  }

  std::thread writer([&]() {
    for (int round = 0; round < 300; ++round) {
      chain.replace({a});
      chain.add(b);
      chain.replace({b, a});
      chain.replace({a, b});
    }
  });

  writer.join();
  stop = true;
  for (auto &thread : verifiers) {
    thread.join();
  }

  EXPECT_EQ(bad_results.load(), 0);
  EXPECT_GT(verifications.load(), 0);
}
