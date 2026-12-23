/**
 * @file src/platform/linux/gpu_kind.h
 * @brief Telling a graphics card from a GPU built into the processor.
 */
#pragma once

// standard includes
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace platf {

  /** In the order they are preferred. */
  enum class gpu_kind_e {
    card,  ///< Has memory of its own.
    built_in,  ///< Part of the processor.
    unknown,  ///< The driver does not say.
  };

  struct gpu_node_t {
    std::string path;  ///< For example "/dev/dri/renderD128".
    gpu_kind_e kind = gpu_kind_e::unknown;
  };

  /**
   * @brief Put graphics cards first, for work any GPU can take.
   * @param nodes GPUs in the order of their render nodes, which those of one
   * kind keep.
   */
  inline std::vector<gpu_node_t> cards_first(std::vector<gpu_node_t> nodes) {
    std::ranges::stable_sort(nodes, {}, &gpu_node_t::kind);
    return nodes;
  }

  /**
   * @brief The kind of GPU an open render node belongs to, asked of its driver.
   */
  gpu_kind_e gpu_kind(int fd);

  /**
   * @brief Every GPU that can be opened, graphics cards first.
   * @details Virtual display devices, such as Hermes-KMS, are left out.
   */
  std::vector<gpu_node_t> gpus_cards_first();

}  // namespace platf
