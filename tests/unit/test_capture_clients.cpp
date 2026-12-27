/**
 * @file tests/unit/test_capture_clients.cpp
 * @brief Whose settings a capture opens the display with.
 */
#include "../tests_common.h"

#include <chrono>
#include <memory>
#include <src/capture_clients.h>
#include <src/thread_safe.h>
#include <thread>
#include <vector>

using namespace std::literals;

namespace {
  struct client_t {
    std::shared_ptr<safe::event_t<bool>> images = std::make_shared<safe::event_t<bool>>();
    int framerate = 0;
  };

  using clients_t = std::vector<client_t>;
  using queue_t = safe::queue_t<client_t>;

  client_t client(int framerate) {
    client_t made;
    made.framerate = framerate;
    return made;
  }

  std::vector<int> framerates(const clients_t &clients) {
    std::vector<int> result;
    for (const auto &each : clients) {
      result.push_back(each.framerate);
    }
    return result;
  }
}  // namespace

TEST(CaptureClients, AClientThatLeftNoLongerDecides) {
  queue_t waiting;
  clients_t clients {client(60), client(120)};
  clients.front().images->stop();

  EXPECT_TRUE(video::update_capture_clients(clients, waiting));
  EXPECT_EQ(framerates(clients), std::vector {120});
}

TEST(CaptureClients, TheFirstClientStillHereDecides) {
  queue_t waiting;
  clients_t clients {client(60), client(120)};
  waiting.raise(client(90));

  EXPECT_TRUE(video::update_capture_clients(clients, waiting));
  EXPECT_EQ(framerates(clients), (std::vector {60, 120, 90}));
}

TEST(CaptureClients, AClientThatWaitsTakesOverFromTheLastOne) {
  queue_t waiting;
  clients_t clients {client(60)};
  clients.front().images->stop();
  waiting.raise(client(120));

  EXPECT_TRUE(video::update_capture_clients(clients, waiting));
  EXPECT_EQ(framerates(clients), std::vector {120});
}

TEST(CaptureClients, WithNobodyLeftItWaitsForTheNextClient) {
  queue_t waiting;
  clients_t clients {client(60)};
  clients.front().images->stop();

  std::jthread next {[&]() {
    std::this_thread::sleep_for(50ms);
    waiting.raise(client(120));
  }};
  EXPECT_TRUE(video::update_capture_clients(clients, waiting));
  EXPECT_EQ(framerates(clients), std::vector {120});
}

TEST(CaptureClients, TheEndOfTheLastStreamEndsTheWait) {
  queue_t waiting;
  clients_t clients {client(60)};
  clients.front().images->stop();

  std::jthread last {[&]() {
    std::this_thread::sleep_for(50ms);
    waiting.stop();
  }};
  EXPECT_FALSE(video::update_capture_clients(clients, waiting));
  EXPECT_TRUE(clients.empty());
}
