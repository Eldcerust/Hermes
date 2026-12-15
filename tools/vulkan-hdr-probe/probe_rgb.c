// SPDX-License-Identifier: GPL-3.0-only
#include "probe_rgb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VkResult create_sample_image(struct probe_rgb *rgb, const AVVulkanDeviceContext *vk,
                                    uint32_t width, uint32_t height, bool p010) {
    const VkFormat format = p010 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkResult result = vkCreateImage(vk->act_dev, &info, vk->alloc, &rgb->image);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkMemoryRequirements memory;
    VkPhysicalDeviceMemoryProperties properties;
    vkGetImageMemoryRequirements(vk->act_dev, rgb->image, &memory);
    vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &properties);
    uint32_t type = 0;
    while (type < properties.memoryTypeCount &&
           (!(memory.memoryTypeBits & (1u << type)) ||
            !(properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) {
        ++type;
    }
    if (type == properties.memoryTypeCount) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memory.size,
        .memoryTypeIndex = type,
    };
    result = vkAllocateMemory(vk->act_dev, &allocate, vk->alloc, &rgb->memory);
    if (result != VK_SUCCESS) {
        return result;
    }
    result = vkBindImageMemory(vk->act_dev, rgb->image, rgb->memory, 0);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = rgb->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    return vkCreateImageView(vk->act_dev, &view, vk->alloc, &rgb->view);
}

static VkResult load_shader(const AVVulkanDeviceContext *vk, const char *directory,
                            bool p010, VkShaderModule *module) {
    const char *name = p010 ? "/p010-buffer.spv" : "/nv12-buffer.spv";
    const size_t length = strlen(directory) + strlen(name) + 1;
    char *path = malloc(length);
    if (!path) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    snprintf(path, length, "%s%s", directory, name);
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        free(path);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    free(path);
    uint32_t *words = NULL;
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (fseek(file, 0, SEEK_END) != 0) {
        goto done;
    }
    const long bytes = ftell(file);
    if (bytes < 20 || bytes > 1024 * 1024 || bytes % 4 != 0 || fseek(file, 0, SEEK_SET) != 0) {
        goto done;
    }
    words = malloc((size_t) bytes);
    if (!words) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    if (fread(words, 1, (size_t) bytes, file) != (size_t) bytes || words[0] != UINT32_C(0x07230203)) {
        goto done;
    }
    const VkShaderModuleCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = (size_t) bytes,
        .pCode = words,
    };
    result = vkCreateShaderModule(vk->act_dev, &info, vk->alloc, module);
done:
    free(words);
    fclose(file);
    return result;
}

VkResult probe_rgb_create(struct probe_rgb *rgb, const AVVulkanDeviceContext *vk,
                          uint32_t width, uint32_t height, bool p010,
                          VkBuffer output, VkDeviceSize output_size, const char *shader_directory) {
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(vk->phys_dev, &properties);
    if (!width || !height || (width & 1u) || (height & 1u) ||
        output_size > properties.limits.maxStorageBufferRange) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkResult result = create_sample_image(rgb, vk, width, height, p010);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkSamplerCreateInfo sampler = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    result = vkCreateSampler(vk->act_dev, &sampler, vk->alloc, &rgb->sampler);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    const VkDescriptorSetLayoutCreateInfo set = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    result = vkCreateDescriptorSetLayout(vk->act_dev, &set, vk->alloc, &rgb->set_layout);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 2,
        .pPoolSizes = sizes,
    };
    result = vkCreateDescriptorPool(vk->act_dev, &pool, vk->alloc, &rgb->descriptor_pool);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkDescriptorSetAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = rgb->descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &rgb->set_layout,
    };
    result = vkAllocateDescriptorSets(vk->act_dev, &allocate, &rgb->descriptors);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkDescriptorImageInfo sample = {rgb->sampler, rgb->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo target = {output, 0, output_size};
    const VkWriteDescriptorSet writes[] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = rgb->descriptors,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &sample,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = rgb->descriptors,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &target,
        },
    };
    vkUpdateDescriptorSets(vk->act_dev, 2, writes, 0, NULL);
    const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12 * sizeof(float)};
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &rgb->set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    result = vkCreatePipelineLayout(vk->act_dev, &layout, vk->alloc, &rgb->layout);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkShaderModule module;
    result = load_shader(vk, shader_directory, p010, &module);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkComputePipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main",
        },
        .layout = rgb->layout,
    };
    result = vkCreateComputePipelines(vk->act_dev, VK_NULL_HANDLE, 1, &pipeline, vk->alloc, &rgb->pipeline);
    vkDestroyShaderModule(vk->act_dev, module, vk->alloc);
    return result;
}

static void color_matrix(bool p010, float matrix[12]) {
    const float kr = p010 ? 0.2627f : 0.2126f;
    const float kb = p010 ? 0.0593f : 0.0722f;
    const float kg = 1.0f - kr - kb;
    const float luma = p010 ? 876.0f : 219.0f;
    const float chroma = p010 ? 896.0f : 224.0f;
    const float u = chroma / (2.0f * (1.0f - kb));
    const float v = chroma / (2.0f * (1.0f - kr));
    const float center = p010 ? 512.5f : 128.5f;
    const float rows[] = {
        kr * luma, kg * luma, kb * luma, p010 ? 64.5f : 16.5f,
        -kr * u, -kg * u, chroma / 2.0f, center,
        chroma / 2.0f, -kg * v, -kb * v, center,
    };
    memcpy(matrix, rows, sizeof(rows));
}

void probe_rgb_record(const struct probe_rgb *rgb, VkCommandBuffer commands,
                      uint32_t width, uint32_t height, bool p010) {
    VkImageMemoryBarrier image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = rgb->image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &image);
    const VkClearColorValue sample = { .float32 = {0.68f, 0.42f, 0.21f, 1.0f} };
    vkCmdClearColorImage(commands, rgb->image, image.newLayout, &sample, 1, &image.subresourceRange);
    image.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    image.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    image.oldLayout = image.newLayout;
    image.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, NULL, 0, NULL, 1, &image);

    float matrix[12];
    color_matrix(p010, matrix);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, rgb->pipeline);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, rgb->layout, 0, 1, &rgb->descriptors, 0, NULL);
    vkCmdPushConstants(commands, rgb->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(matrix), matrix);
    const uint32_t block_width = p010 ? 2 : 4;
    vkCmdDispatch(commands, (width + block_width * 8 - 1) / (block_width * 8), (height + 15) / 16, 1);
}

void probe_rgb_destroy(const struct probe_rgb *rgb, const AVVulkanDeviceContext *vk) {
    vkDestroyPipeline(vk->act_dev, rgb->pipeline, vk->alloc);
    vkDestroyPipelineLayout(vk->act_dev, rgb->layout, vk->alloc);
    vkDestroyDescriptorPool(vk->act_dev, rgb->descriptor_pool, vk->alloc);
    vkDestroyDescriptorSetLayout(vk->act_dev, rgb->set_layout, vk->alloc);
    vkDestroySampler(vk->act_dev, rgb->sampler, vk->alloc);
    vkDestroyImageView(vk->act_dev, rgb->view, vk->alloc);
    vkDestroyImage(vk->act_dev, rgb->image, vk->alloc);
    vkFreeMemory(vk->act_dev, rgb->memory, vk->alloc);
}
