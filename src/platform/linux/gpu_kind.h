/**
 * @file src/platform/linux/gpu_kind.h
 * @brief Telling a graphics card from a GPU built into the processor.
 */
#pragma once

// standard includes
#include <algorithm>
#include <optional>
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
   * @brief Whether a GPU can take the work, asking no more of them than needed.
   * @param gpus GPUs in the order they are preferred.
   * @param chosen Whether the user picked the GPU, so that its "no" is final.
   * @param gpu_can Asks one GPU; nothing when it cannot be used at all.
   * @param default_can Asks the default device, which takes over from GPUs that
   * cannot be used.
   */
  template<class Gpu, class Default>
  bool any_gpu_can(const std::vector<gpu_node_t> &gpus, bool chosen, Gpu &&gpu_can, Default &&default_can) {
    for (const auto &gpu : gpus) {
      const std::optional<bool> can = gpu_can(gpu);
      if (can && (*can || chosen)) {
        return *can;
      }
    }
    return default_can();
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
