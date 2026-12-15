/**
 * @file src/log_redaction.h
 * @brief Redaction of credentials and key material in request debug logs.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <string_view>

namespace http {
  /**
   * @brief Placeholder logged instead of a sensitive value.
   */
  inline constexpr std::string_view redacted_log_value {"<redacted>"};

  /**
   * @brief Whether a request header or query parameter carries credentials or key material.
   * @param name Header or parameter name, compared case-insensitively.
   * @return `true` if its value must not be written to the log.
   */
  inline bool is_sensitive_log_field(std::string_view name) {
    static constexpr std::array<std::string_view, 13> sensitive_fields {
      // Headers
      "authorization",
      "proxy-authorization",
      "cookie",
      "set-cookie",
      // GameStream launch: AES key and IV seed for the stream
      "rikey",
      "rikeyid",
      // GameStream pairing handshake
      "salt",
      "clientchallenge",
      "serverchallengeresp",
      "clientpairingsecret",
      "otpauth",
      // Generic
      "password",
      "token",
    };

    return std::any_of(sensitive_fields.begin(), sensitive_fields.end(), [name](std::string_view field) {
      return std::equal(name.begin(), name.end(), field.begin(), field.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == b;
      });
    });
  }

  /**
   * @brief Value to write to the log for a request header or query parameter.
   * @param name Header or parameter name.
   * @param value Its value.
   * @return `value`, or a placeholder if the field is sensitive.
   */
  inline std::string_view log_value(std::string_view name, std::string_view value) {
    return is_sensitive_log_field(name) ? redacted_log_value : value;
  }
}  // namespace http
