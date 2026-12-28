/**
 * @file src/capture_clients.h
 * @brief The clients one capture serves.
 */
#pragma once

// standard includes
#include <utility>
#include <vector>

namespace video {
  /**
   * @brief Bring the list of clients up to date before the display is opened for them.
   *
   * The display is opened with the settings of the first client in the list.
   * Clients come and go while capture waits for a display, so this drops the ones
   * that left and takes in the ones that wait. With nobody left it waits for the
   * next client.
   *
   * @param clients The clients being served, in the order they came.
   * @param waiting The queue new clients arrive in. It stops when the last stream is over.
   * @return False when the queue stopped; the list can be empty then.
   */
  template<class Client, class Queue>
  bool update_capture_clients(std::vector<Client> &clients, Queue &waiting) {
    while (waiting.running()) {
      while (waiting.peek()) {
        if (auto client = waiting.pop()) {
          clients.emplace_back(std::move(*client));
        }
      }
      std::erase_if(clients, [](const Client &client) {
        return !client.images->running();
      });
      if (!clients.empty()) {
        return true;
      }
      if (auto client = waiting.pop()) {
        clients.emplace_back(std::move(*client));
      }
    }
    return false;
  }
}  // namespace video
