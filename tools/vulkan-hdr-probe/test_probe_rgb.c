// SPDX-License-Identifier: GPL-3.0-only
// A synthetic shader test. Only this test maps the output for comparison.
#include "probe_rgb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void check(VkResult result, const char *operation) {
    if (result != VK_SUCCESS) {
        fprintf(stderr, "%s: Vulkan result %d\n", operation, result);
        exit(EXIT_FAILURE);
    }
}

static unsigned sample_at(const unsigned char *bytes, bool p010) {
    if (!p010) {
        return bytes[0];
    }
    const unsigned word = bytes[0] | ((unsigned) bytes[1] << 8);
    require(!(word & 63u), "P010 sample has nonzero padding bits");
    return word >> 6;
}

static void verify(const unsigned char *bytes, uint32_t width, uint32_t height,
                   uint32_t stride, bool p010) {
    const double maximum = p010 ? 1023.0 : 255.0;
    const double red = round(0.68 * maximum) / maximum;
    const double green = round(0.42 * maximum) / maximum;
    const double blue = round(0.21 * maximum) / maximum;
    const double kr = p010 ? 0.2627 : 0.2126;
    const double kb = p010 ? 0.0593 : 0.0722;
    const double luma = kr * red + (1 - kr - kb) * green + kb * blue;
    const double chroma = p010 ? 896.0 : 224.0;
    const double center = p010 ? 512.0 : 128.0;
    const unsigned expected[] = {
        (unsigned) round((p010 ? 64.0 : 16.0) + (p010 ? 876.0 : 219.0) * luma),
        (unsigned) round(center + chroma * (blue - luma) / (2 * (1 - kb))),
        (unsigned) round(center + chroma * (red - luma) / (2 * (1 - kr))),
    };
    const size_t rows = height + height / 2;
    const unsigned sample_size = p010 ? 2u : 1u;
    bool low_bits_used = false;
    for (size_t y = 0; y < rows; ++y) {
        const unsigned char *row = bytes + y * stride;
        for (uint32_t x = 0; x < width; ++x) {
            const unsigned actual = sample_at(row + x * sample_size, p010);
            const unsigned reference = expected[y < height ? 0 : 1 + x % 2];
            if (abs((int) actual - (int) reference) > 1) {
                fprintf(stderr, "%s %ux%u at (%u,%zu): expected %u, got %u\n",
                        p010 ? "P010" : "NV12", width, height, x, y, reference, actual);
                exit(EXIT_FAILURE);
            }
            low_bits_used |= (actual & 3u) != 0;
        }
        for (uint32_t offset = width * sample_size; offset < stride; ++offset) {
            require(row[offset] == 0, "nonzero row alignment padding");
        }
    }
    require(!p010 || low_bits_used, "P010 lost both low bits of every 10-bit sample");
    for (size_t i = 0; i < 16; ++i) {
        require(bytes[rows * stride + i] == 0xa5, "write past output plane boundary");
    }
    printf("%s %ux%u stride %u: RGB conversion and layout passed\n",
           p010 ? "P010" : "NV12", width, height, stride);
}

static void run_case(const AVVulkanDeviceContext *vk, uint32_t family, VkQueue queue,
                     const char *shader_directory, uint32_t width, uint32_t height, bool p010) {
    const uint32_t stride = p010 ? width * 2 : (width + 3u) & ~UINT32_C(3);
    const VkDeviceSize size = (VkDeviceSize) stride * (height + height / 2) + 16;
    const VkDevice device = vk->act_dev;
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer buffer;
    check(vkCreateBuffer(device, &buffer_info, NULL, &buffer), "create output buffer");
    VkMemoryRequirements required;
    VkPhysicalDeviceMemoryProperties types;
    vkGetBufferMemoryRequirements(device, buffer, &required);
    vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &types);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < types.memoryTypeCount &&
           (!(required.memoryTypeBits & (1u << type)) ||
            (types.memoryTypes[type].propertyFlags & flags) != flags)) {
        ++type;
    }
    require(type < types.memoryTypeCount, "no coherent memory for test output");
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = required.size,
        .memoryTypeIndex = type,
    };
    VkDeviceMemory memory;
    check(vkAllocateMemory(device, &allocation, NULL, &memory), "allocate test output");
    check(vkBindBufferMemory(device, buffer, memory, 0), "bind test output");
    void *mapped;
    check(vkMapMemory(device, memory, 0, size, 0, &mapped), "map test output");
    memset(mapped, 0xa5, (size_t) size);

    struct probe_rgb rgb = {0};
    check(probe_rgb_create(&rgb, vk, width, height, p010, buffer, size, shader_directory), "create RGB probe");
    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    VkCommandPool pool;
    check(vkCreateCommandPool(device, &pool_info, NULL, &pool), "create test command pool");
    const VkCommandBufferAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer commands;
    check(vkAllocateCommandBuffers(device, &allocate, &commands), "allocate test command buffer");
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    check(vkBeginCommandBuffer(commands, &begin), "begin commands");
    probe_rgb_record(&rgb, commands, width, height, p010);
    const VkMemoryBarrier read = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &read, 0, NULL, 0, NULL);
    check(vkEndCommandBuffer(commands), "end commands");
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &commands,
    };
    const VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    check(vkCreateFence(device, &fence_info, NULL, &fence), "create test fence");
    check(vkQueueSubmit(queue, 1, &submit, fence), "submit conversion");
    check(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(30000000000)), "wait for conversion");
    verify(mapped, width, height, stride, p010);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    probe_rgb_destroy(&rgb, vk);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
}

int main(int argc, char **argv) {
    require(argc == 2, "Usage: test_probe_rgb shader-directory");
    const VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .apiVersion = VK_API_VERSION_1_2,
    };
    const VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
    };
    AVVulkanDeviceContext vk = {0};
    check(vkCreateInstance(&instance_info, NULL, &vk.inst), "create instance");
    uint32_t devices = 1;
    VkResult result = vkEnumeratePhysicalDevices(vk.inst, &devices, &vk.phys_dev);
    require((result == VK_SUCCESS || result == VK_INCOMPLETE) && devices, "no Vulkan test device");
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk.phys_dev, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    require(families != NULL, "allocate queue family information");
    vkGetPhysicalDeviceQueueFamilyProperties(vk.phys_dev, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        ++family;
    }
    free(families);
    require(family < count, "no compute queue on the Vulkan test device");
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const VkDeviceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
    };
    check(vkCreateDevice(vk.phys_dev, &info, NULL, &vk.act_dev), "create test device");
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(vk.phys_dev, &properties);
    printf("Vulkan shader test device: %s\n", properties.deviceName);
    VkQueue queue;
    vkGetDeviceQueue(vk.act_dev, family, 0, &queue);
    run_case(&vk, family, queue, argv[1], 6, 4, false);
    run_case(&vk, family, queue, argv[1], 6, 4, true);
    run_case(&vk, family, queue, argv[1], 2560, 1440, false);
    run_case(&vk, family, queue, argv[1], 2560, 1440, true);
    run_case(&vk, family, queue, argv[1], 3840, 2160, false);
    run_case(&vk, family, queue, argv[1], 3840, 2160, true);
    vkDestroyDevice(vk.act_dev, NULL);
    vkDestroyInstance(vk.inst, NULL);
    return EXIT_SUCCESS;
}
