/**
 * @file tests/unit/test_service_host.cpp
 * @brief The control thread's wait: ENet traffic, a timeout or a wake-up ends it.
 */
#include "../tests_common.h"

#include <chrono>
#include <src/network.h>
#include <src/thread_safe.h>
#include <src/wakeup.h>
#include <thread>

using namespace std::literals;

namespace {
  using clock_type = std::chrono::steady_clock;

  template<class F>
  std::chrono::milliseconds time_of(F &&f) {
    const auto start = clock_type::now();
    f();
    return std::chrono::duration_cast<std::chrono::milliseconds>(clock_type::now() - start);
  }

  /** A server and one connected client, both on this machine. */
  struct connected_pair_t {
    ENetAddress address {};
    net::host_t server = net::host_create(net::IPV4, address, 0);
    net::host_t client {enet_host_create(AF_INET, nullptr, 1, 0, 0, 0)};
    ENetPeer *client_peer {};
    ENetPeer *server_peer {};
    util::wakeup_t wakeup;

    bool connect() {
      if (!server || !client) {
        return false;
      }
      ENetAddress target {};
      auto *sin = reinterpret_cast<sockaddr_in *>(&target.address);
      sin->sin_family = AF_INET;
      sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      sin->sin_port = reinterpret_cast<sockaddr_in *>(&server->address.address)->sin_port;
      target.addressLength = sizeof(sockaddr_in);
      client_peer = enet_host_connect(client.get(), &target, 1, 0);
      bool client_ready = false;
      for (int i = 0; i < 200 && !(server_peer && client_ready); ++i) {
        ENetEvent event {};
        if (enet_host_service(client.get(), &event, 5) > 0) {
          client_ready = client_ready || event.type == ENET_EVENT_TYPE_CONNECT;
        }
        if (net::service_host(server.get(), &event, 5ms, wakeup) > 0 && event.type == ENET_EVENT_TYPE_CONNECT) {
          server_peer = event.peer;
        }
      }
      return server_peer && client_ready;
    }
  };
}  // namespace

TEST(ServiceHost, AQueuedMessageEndsTheWait) {
  connected_pair_t pair;
  ASSERT_TRUE(pair.connect());
  safe::queue_t<int> feedback;
  feedback.on_raise([&pair]() {
    pair.wakeup.signal();
  });

  std::jthread game {[&feedback]() {
    std::this_thread::sleep_for(50ms);
    feedback.raise(7);
  }};
  ENetEvent event {};
  const auto waited = time_of([&]() {
    EXPECT_EQ(net::service_host(pair.server.get(), &event, 2s, pair.wakeup), 0);
  });
  EXPECT_GE(waited, 40ms);
  EXPECT_LT(waited, 1s);
  ASSERT_TRUE(feedback.peek());
  EXPECT_EQ(*feedback.pop(), 7);
}

TEST(ServiceHost, AMessageQueuedBeforeTheWaitIsNotLost) {
  connected_pair_t pair;
  ASSERT_TRUE(pair.connect());
  safe::event_t<int> hdr;
  hdr.on_raise([&pair]() {
    pair.wakeup.signal();
  });
  hdr.raise(1);
  hdr.raise(2);

  ENetEvent event {};
  EXPECT_LT(time_of([&]() {
              EXPECT_EQ(net::service_host(pair.server.get(), &event, 2s, pair.wakeup), 0);
            }),
            1s);
  // Both ended that one wait; the next one lasts.
  EXPECT_GE(time_of([&]() {
              EXPECT_EQ(net::service_host(pair.server.get(), &event, 100ms, pair.wakeup), 0);
            }),
            95ms);
}

TEST(ServiceHost, AClientMessageStillArrivesAtOnce) {
  connected_pair_t pair;
  ASSERT_TRUE(pair.connect());
  std::jthread sender {[&pair]() {
    std::this_thread::sleep_for(50ms);
    enet_peer_send(pair.client_peer, 0, enet_packet_create("hi", 2, ENET_PACKET_FLAG_RELIABLE));
    enet_host_flush(pair.client.get());
  }};
  ENetEvent event {};
  const auto waited = time_of([&]() {
    ASSERT_EQ(net::service_host(pair.server.get(), &event, 2s, pair.wakeup), 1);
  });
  ASSERT_EQ(event.type, ENET_EVENT_TYPE_RECEIVE);
  EXPECT_EQ(event.packet->dataLength, 2u);
  enet_packet_destroy(event.packet);
  EXPECT_LT(waited, 1s);
}

TEST(ServiceHost, AnUnansweredMessageIsSentAgainDuringTheWait) {
  connected_pair_t pair;
  ASSERT_TRUE(pair.connect());
  // The client does not answer meanwhile, so the server has to resend on its own timer.
  enet_peer_send(pair.server_peer, 0, enet_packet_create("hi", 2, ENET_PACKET_FLAG_RELIABLE));
  const auto sent_before = pair.server->totalSentPackets;
  ENetEvent event {};
  EXPECT_EQ(net::service_host(pair.server.get(), &event, 2500ms, pair.wakeup), 0);
  EXPECT_GE(pair.server->totalSentPackets - sent_before, 2u);
}
