// SPDX-License-Identifier: GPL-3.0-only
/** @file linux_session_broker_test_logging.cpp
 *  @brief Real Boost.Log globals for the broker-only CI test executable.
 *
 * The full Hermes test target gets these from logging.cpp. This small target
 * exercises the production RPC client without linking the entire streaming host.
 */
#include "src/logging.h"

boost::log::sources::severity_logger<int> verbose, debug, info, warning, error, fatal;

#ifdef HERMES_SESSION_AUDIO_STANDALONE
  #include "src/globals.h"
  #include "src/platform/common.h"

// The audio-only executable uses production capture/server code without the
// host's config loader. These are the defaults a stream has.
namespace config {
  audio_t audio {.stream = true, .auto_capture = true};
}

safe::mail_t mail::man = std::make_shared<safe::mail_raw_t>();

namespace platf {
  void adjust_thread_priority(thread_priority_e) {}
}  // namespace platf
#endif
