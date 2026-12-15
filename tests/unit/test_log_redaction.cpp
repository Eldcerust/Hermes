/**
 * @file tests/unit/test_log_redaction.cpp
 * @brief Test src/log_redaction.h.
 */
#include <gtest/gtest.h>

#include <src/log_redaction.h>
#include <string>

struct SensitiveLogFieldTest: testing::TestWithParam<std::string> {};

TEST_P(SensitiveLogFieldTest, IsRedacted) {
  EXPECT_TRUE(http::is_sensitive_log_field(GetParam()));
  EXPECT_EQ(http::log_value(GetParam(), "secret-value"), http::redacted_log_value);
}

INSTANTIATE_TEST_SUITE_P(
  LogRedactionTests,
  SensitiveLogFieldTest,
  testing::Values(
    "Authorization",
    "authorization",
    "AUTHORIZATION",
    "Proxy-Authorization",
    "Cookie",
    "cookie",
    "Set-Cookie",
    "rikey",
    "rikeyid",
    "salt",
    "clientchallenge",
    "serverchallengeresp",
    "clientpairingsecret",
    "otpauth",
    "password",
    "token"
  )
);

struct PlainLogFieldTest: testing::TestWithParam<std::string> {};

TEST_P(PlainLogFieldTest, IsKept) {
  EXPECT_FALSE(http::is_sensitive_log_field(GetParam()));
  EXPECT_EQ(http::log_value(GetParam(), "1920x1080x60"), "1920x1080x60");
}

INSTANTIATE_TEST_SUITE_P(
  LogRedactionTests,
  PlainLogFieldTest,
  testing::Values(
    "",
    "mode",
    "appid",
    "uniqueid",
    "devicename",
    "Content-Type",
    "Host",
    "rikeyidx",
    "salty",
    "cookies"
  )
);
