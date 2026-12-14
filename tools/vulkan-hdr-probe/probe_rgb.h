// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdbool.h>
#include <libavutil/hwcontext_vulkan.h>

struct probe_rgb {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
};

// The caller owns the output buffer and keeps this state alive until the
// submission finishes. A partially initialized object can be destroyed.
VkResult probe_rgb_create(struct probe_rgb *rgb, const AVVulkanDeviceContext *vk,
                          uint32_t width, uint32_t height, bool p010,
                          VkBuffer output, VkDeviceSize output_size, const char *shader_directory);
void probe_rgb_record(const struct probe_rgb *rgb, VkCommandBuffer commands,
                      uint32_t width, uint32_t height, bool p010);
void probe_rgb_destroy(const struct probe_rgb *rgb, const AVVulkanDeviceContext *vk);
