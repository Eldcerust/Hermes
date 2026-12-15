// SPDX-License-Identifier: GPL-3.0-only
// Check a GBM scratch buffer or a live Hermes-KMS scanout without reading pixels.
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <amdgpu_drm.h>
#include <drm/hermes_kms_drm.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext_vulkan.h>
#include <xf86drm.h>

#include "../../src/platform/linux/vulkan_encode_queue.h"

static const struct {
    const char *name;
    uint32_t fourcc;
    VkFormat format;
} layouts[] = {
    { "XR24", DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM },
    { "XB24", DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM },
    { "XR30", DRM_FORMAT_XRGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32 },
    { "XB30", DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32 },
};

static bool enabled(const AVVulkanDeviceContext *vk, const char *extension) {
    for (int i = 0; i < vk->nb_enabled_dev_extensions; ++i) {
        if (strcmp(vk->enabled_dev_extensions[i], extension) == 0) {
            return true;
        }
    }
    return false;
}

static bool check_sync_round_trip(const AVVulkanDeviceContext *vk, PFN_vkGetDeviceProcAddr get_proc, int dma_buf) {
    const VkDevice device = vk->act_dev;
    if (!enabled(vk, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        fprintf(stderr, "Vulkan device lacks external semaphore FD support\n");
        return false;
    }

    const VkPhysicalDeviceExternalSemaphoreInfo query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkExternalSemaphoreProperties properties = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties get_properties =
        (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties) vk->get_proc_addr(
            vk->inst, "vkGetPhysicalDeviceExternalSemaphoreProperties");
    get_properties(vk->phys_dev, &query, &properties);

    PFN_vkImportSemaphoreFdKHR import_fd = (PFN_vkImportSemaphoreFdKHR) get_proc(device, "vkImportSemaphoreFdKHR");
    PFN_vkGetSemaphoreFdKHR export_fd = (PFN_vkGetSemaphoreFdKHR) get_proc(device, "vkGetSemaphoreFdKHR");
    const VkExternalSemaphoreFeatureFlags required =
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    if (!import_fd || !export_fd || (properties.externalSemaphoreFeatures & required) != required) {
        fprintf(stderr, "Vulkan device cannot both import and export Linux sync_files\n");
        return false;
    }

    VkQueue queue = VK_NULL_HANDLE;
    for (int i = 0; i < vk->nb_qf; ++i) {
        if (vk->qf[i].num > 0 && (vk->qf[i].flags & VK_QUEUE_COMPUTE_BIT)) {
            vkGetDeviceQueue(device, vk->qf[i].idx, 0, &queue);
            break;
        }
    }
    if (queue == VK_NULL_HANDLE) {
        fprintf(stderr, "The selected Vulkan device has no enabled compute queue\n");
        return false;
    }

    // Snapshot the producer writes as ACQUIRE_FRAME does on live Hermes-KMS.
    struct dma_buf_export_sync_file producer = { .flags = DMA_BUF_SYNC_READ, .fd = -1 };
    int ret;
    do {
        ret = ioctl(dma_buf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &producer);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0) {
        perror("Export scratch DMA-BUF producer fence");
        return false;
    }

    VkSemaphore ready = VK_NULL_HANDLE;
    VkSemaphore done = VK_NULL_HANDLE;
    int completion_fd = -1;
    bool submitted = false;
    bool ok = false;

    const VkSemaphoreCreateInfo create = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    const char *stage = "Create producer semaphore";
    VkResult result = vkCreateSemaphore(device, &create, vk->alloc, &ready);
    if (result != VK_SUCCESS) {
        goto cleanup;
    }

    const VkImportSemaphoreFdInfoKHR import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = ready,
        .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        .fd = producer.fd,
    };
    stage = "Import producer sync_file";
    result = import_fd(device, &import);
    if (result != VK_SUCCESS) {
        goto cleanup;
    }
    producer.fd = -1; // Vulkan took ownership.

    const VkExportSemaphoreCreateInfo export_type = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    const VkSemaphoreCreateInfo create_done = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &export_type,
    };
    stage = "Create completion semaphore";
    result = vkCreateSemaphore(device, &create_done, vk->alloc, &done);
    if (result != VK_SUCCESS) {
        goto cleanup;
    }

    // A queue submission without command buffers tests the semaphore chain
    // while leaving scratch image contents and ownership untouched.
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ready,
        .pWaitDstStageMask = &wait_stage,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &done,
    };
    stage = "Queue producer wait and completion signal";
    result = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) {
        goto cleanup;
    }
    submitted = true;

    const VkSemaphoreGetFdInfoKHR export_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = done,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    stage = "Export Vulkan completion sync_file";
    result = export_fd(device, &export_info, &completion_fd);
    if (result != VK_SUCCESS) {
        goto cleanup;
    }

    // A successful export may report -1 when the device is already done.
    // Otherwise install the reader's fence in the scratch DMA-BUF reservation
    // so later implicit writers have to wait for it.
    if (completion_fd >= 0) {
        struct dma_buf_import_sync_file consumer = { .flags = DMA_BUF_SYNC_READ, .fd = completion_fd };
        do {
            ret = ioctl(dma_buf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &consumer);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            perror("Attach Vulkan completion fence to scratch DMA-BUF");
            goto cleanup;
        }
    }
    ok = true;

cleanup:
    if (result != VK_SUCCESS) {
        fprintf(stderr, "%s failed (%d)\n", stage, result);
    }
    if (submitted) {
        result = vkQueueWaitIdle(queue);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Wait for scratch Vulkan submission failed (%d)\n", result);
            ok = false;
        }
    }
    if (done != VK_NULL_HANDLE) {
        vkDestroySemaphore(device, done, vk->alloc);
    }
    if (ready != VK_NULL_HANDLE) {
        vkDestroySemaphore(device, ready, vk->alloc);
    }
    if (producer.fd >= 0) {
        close(producer.fd);
    }
    if (completion_fd >= 0) {
        close(completion_fd);
    }
    if (ok) {
        puts(completion_fd >= 0 ? "Vulkan queue imported the producer fence and returned a reader fence"
                               : "Vulkan queue imported the producer fence and completed before export");
    }
    return ok;
}

static bool modifier_has_planes(const AVVulkanDeviceContext *vk, VkFormat format,
                                uint64_t modifier, uint32_t planes) {
    PFN_vkGetPhysicalDeviceFormatProperties2 get_properties =
        (PFN_vkGetPhysicalDeviceFormatProperties2) vk->get_proc_addr(
            vk->inst, "vkGetPhysicalDeviceFormatProperties2");
    if (!get_properties) {
        return false;
    }
    VkDrmFormatModifierPropertiesListEXT modifiers = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &modifiers,
    };
    get_properties(vk->phys_dev, format, &properties);
    const uint32_t capacity = modifiers.drmFormatModifierCount;
    if (!capacity) {
        return false;
    }
    modifiers.pDrmFormatModifierProperties = calloc(capacity, sizeof(*modifiers.pDrmFormatModifierProperties));
    if (!modifiers.pDrmFormatModifierProperties) {
        return false;
    }
    get_properties(vk->phys_dev, format, &properties);
    bool found = false;
    for (uint32_t i = 0; i < modifiers.drmFormatModifierCount && i < capacity; ++i) {
        const VkDrmFormatModifierPropertiesEXT *entry = &modifiers.pDrmFormatModifierProperties[i];
        if (entry->drmFormatModifier == modifier && entry->drmFormatModifierPlaneCount == planes) {
            found = true;
            break;
        }
    }
    free(modifiers.pDrmFormatModifierProperties);
    return found;
}

static int check_import(const AVVulkanDeviceContext *vk, VkFormat format,
                        uint32_t width, uint32_t height, uint64_t modifier,
                        uint32_t planes, const VkSubresourceLayout *plane_layouts,
                        int dmabuf) {
    const VkDevice device = vk->act_dev;
    if (modifier == DRM_FORMAT_MOD_INVALID || !width || !height || !planes || planes > 4) {
        fprintf(stderr, "Capture did not provide an explicit DRM modifier and plane layout\n");
        return EXIT_FAILURE;
    }

    if (!enabled(vk, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) ||
        !enabled(vk, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
        fprintf(stderr, "Vulkan device cannot import DRM-modifier DMA-BUF images\n");
        return EXIT_FAILURE;
    }
    if (!modifier_has_planes(vk, format, modifier, planes)) {
        fprintf(stderr, "DRM modifier 0x%016llx cannot be imported with %u memory plane(s)\n",
                (unsigned long long) modifier, planes);
        return EXIT_FAILURE;
    }

    const VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = modifier,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VkPhysicalDeviceExternalImageFormatInfo external_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = &modifier_info,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    const VkPhysicalDeviceImageFormatInfo2 image_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &external_query,
        .format = format,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    VkExternalImageFormatProperties external_properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
    };
    VkImageFormatProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        .pNext = &external_properties,
    };
    PFN_vkGetPhysicalDeviceImageFormatProperties2 get_format =
        (PFN_vkGetPhysicalDeviceImageFormatProperties2) vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceImageFormatProperties2");
    VkResult result = get_format(vk->phys_dev, &image_query, &properties);
    if (result != VK_SUCCESS ||
        !(external_properties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        fprintf(stderr, "GPU cannot sample imported Vulkan format %d with DRM modifier 0x%016llx (%d)\n",
                format, (unsigned long long) modifier, result);
        return EXIT_FAILURE;
    }

    const VkImageDrmFormatModifierExplicitCreateInfoEXT explicit_layout = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = modifier,
        .drmFormatModifierPlaneCount = planes,
        .pPlaneLayouts = plane_layouts,
    };
    const VkExternalMemoryImageCreateInfo external_image = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &explicit_layout,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &external_image,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    PFN_vkGetDeviceProcAddr get_device_proc =
        (PFN_vkGetDeviceProcAddr) vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr");
    PFN_vkGetMemoryFdPropertiesKHR get_fd_properties =
        (PFN_vkGetMemoryFdPropertiesKHR) get_device_proc(device, "vkGetMemoryFdPropertiesKHR");
    if (!get_fd_properties) {
        fprintf(stderr, "vkGetMemoryFdPropertiesKHR is unavailable\n");
        return EXIT_FAILURE;
    }

    int fd = fcntl(dmabuf, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        perror("Duplicate capture DMA-BUF");
        return EXIT_FAILURE;
    }

    int status = EXIT_FAILURE;
    const char *stage = "Create imported image";
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = vkCreateImage(device, &image_info, vk->alloc, &image);
    if (result != VK_SUCCESS) {
        goto done;
    }

    stage = "Read DMA-BUF memory properties";
    VkMemoryFdPropertiesKHR fd_properties = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    result = get_fd_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_properties);
    if (result != VK_SUCCESS) {
        goto done;
    }

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device, image, &requirements);
    const uint32_t memory_types = requirements.memoryTypeBits & fd_properties.memoryTypeBits;
    if (memory_types == 0) {
        stage = "Find compatible DMA-BUF memory type";
        result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
        goto done;
    }
    uint32_t type = 0;
    while (!(memory_types & (1u << type))) {
        ++type;
    }

    const VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = image,
    };
    const VkImportMemoryFdInfoKHR import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = fd,
    };
    const VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import,
        .allocationSize = requirements.size,
        .memoryTypeIndex = type,
    };
    stage = "Import DMA-BUF memory";
    result = vkAllocateMemory(device, &allocate, vk->alloc, &memory);
    if (result != VK_SUCCESS) {
        goto done;
    }
    fd = -1; // Vulkan took ownership.

    stage = "Bind DMA-BUF memory";
    result = vkBindImageMemory(device, image, memory, 0);
    if (result != VK_SUCCESS) {
        goto done;
    }

    printf("Imported %ux%u, VkFormat %d, modifier 0x%016llx, %u plane(s)\n",
           image_info.extent.width, image_info.extent.height, format,
           (unsigned long long) modifier, planes);
    printf("Vulkan foreign queue ownership enabled: %s\n",
           enabled(vk, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) ? "yes" : "no");
    status = EXIT_SUCCESS;

done:
    if (status != EXIT_SUCCESS) {
        fprintf(stderr, "%s failed (%d)\n", stage, result);
    }
    if (image != VK_NULL_HANDLE) {
        vkDestroyImage(device, image, vk->alloc);
    }
    if (memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, memory, vk->alloc);
    }
    if (fd >= 0) {
        close(fd);
    }
    return status;
}

static int check_scratch(const AVVulkanDeviceContext *vk, int render_fd, unsigned layout) {
    struct gbm_device *gbm = gbm_create_device(render_fd);
    if (!gbm) {
        fprintf(stderr, "Create GBM device failed\n");
        return EXIT_FAILURE;
    }
    struct gbm_bo *buffer = gbm_bo_create(gbm, 128, 128, layouts[layout].fourcc, GBM_BO_USE_RENDERING);
    const int planes = buffer ? gbm_bo_get_plane_count(buffer) : 0;
    VkSubresourceLayout plane_layouts[4] = {0};
    int status = EXIT_FAILURE;
    if (!buffer || planes < 1 || planes > 4) {
        fprintf(stderr, "Unable to allocate a %s scratch buffer with a supported plane layout\n",
                layouts[layout].name);
        goto done;
    }
    const uint32_t allocation = gbm_bo_get_handle_for_plane(buffer, 0).u32;
    for (int i = 0; i < planes; ++i) {
        if (gbm_bo_get_handle_for_plane(buffer, i).u32 != allocation) {
            fprintf(stderr, "GBM planes use separate allocations\n");
            goto done;
        }
        plane_layouts[i].offset = gbm_bo_get_offset(buffer, i);
        plane_layouts[i].rowPitch = gbm_bo_get_stride_for_plane(buffer, i);
    }
    const int fd = gbm_bo_get_fd(buffer);
    if (fd < 0) {
        perror("Export scratch DMA-BUF");
        goto done;
    }
    PFN_vkGetDeviceProcAddr get_proc =
        (PFN_vkGetDeviceProcAddr) vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr");
    if (check_sync_round_trip(vk, get_proc, fd)) {
        status = check_import(vk, layouts[layout].format,
                              gbm_bo_get_width(buffer), gbm_bo_get_height(buffer),
                              gbm_bo_get_modifier(buffer), (uint32_t) planes, plane_layouts, fd);
    }
    close(fd);
done:
    if (buffer) {
        gbm_bo_destroy(buffer);
    }
    gbm_device_destroy(gbm);
    return status;
}

static VkFormat scanout_vk_format(uint32_t fourcc) {
    switch (fourcc) {
    case DRM_FORMAT_ARGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_ABGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_ARGB2101010:
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case DRM_FORMAT_ABGR2101010:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
        for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); ++i) {
            if (layouts[i].fourcc == fourcc) {
                return layouts[i].format;
            }
        }
        return VK_FORMAT_UNDEFINED;
    }
}

// Probe the producer semaphore without submitting work against the live image.
static bool check_live_producer(const AVVulkanDeviceContext *vk, int sync_fd) {
    PFN_vkGetDeviceProcAddr get_proc =
        (PFN_vkGetDeviceProcAddr) vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr");
    PFN_vkImportSemaphoreFdKHR import_fd =
        (PFN_vkImportSemaphoreFdKHR) get_proc(vk->act_dev, "vkImportSemaphoreFdKHR");
    if (!enabled(vk, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) || !import_fd) {
        fprintf(stderr, "Vulkan device lacks sync_file semaphore import\n");
        return false;
    }
    int fd = fcntl(sync_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        perror("Duplicate producer sync_file");
        return false;
    }
    const VkSemaphoreCreateInfo create = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VkResult result = vkCreateSemaphore(vk->act_dev, &create, vk->alloc, &semaphore);
    if (result == VK_SUCCESS) {
        const VkImportSemaphoreFdInfoKHR import = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
            .semaphore = semaphore,
            .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            .fd = fd,
        };
        result = import_fd(vk->act_dev, &import);
        if (result == VK_SUCCESS) {
            fd = -1;
        }
        vkDestroySemaphore(vk->act_dev, semaphore, vk->alloc);
    }
    if (fd >= 0) {
        close(fd);
    }
    if (result != VK_SUCCESS) {
        fprintf(stderr, "Import live producer sync_file failed (%d)\n", result);
    }
    return result == VK_SUCCESS;
}

static int check_live(const AVVulkanDeviceContext *vk, int capture_fd) {
    drmVersionPtr version = drmGetVersion(capture_fd);
    const bool is_hermes = version && version->name && strcmp(version->name, "hermes-kms") == 0;
    if (version) {
        drmFreeVersion(version);
    }
    if (!is_hermes) {
        fprintf(stderr, "Capture node does not use the hermes-kms DRM driver\n");
        return EXIT_FAILURE;
    }

    struct drm_hermes_kms_acquire_frame2 snapshot = {0};
    int ret = -1;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        snapshot = (struct drm_hermes_kms_acquire_frame2) {0};
        snapshot.frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF | HERMES_KMS_FRAME_REQUEST_SYNC_FILE;
        for (size_t i = 0; i < sizeof(snapshot.frame.dma_buf_fd) / sizeof(snapshot.frame.dma_buf_fd[0]); ++i) {
            snapshot.frame.dma_buf_fd[i] = -1;
        }
        snapshot.frame.sync_file_fd = -1;
        ret = ioctl(capture_fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2, &snapshot);
        if (ret == 0 || (errno != ESTALE && errno != EINTR)) {
            break;
        }
    }
    if (ret < 0) {
        perror("Acquire live Hermes-KMS frame");
        return EXIT_FAILURE;
    }

    const struct drm_hermes_kms_acquire_frame *frame = &snapshot.frame;
    const uint64_t required = HERMES_KMS_FRAME_DMABUF_VALID | HERMES_KMS_FRAME_SYNC_FILE_VALID;
    const VkFormat format = scanout_vk_format(frame->format);
    int status = EXIT_FAILURE;
    if ((frame->flags & required) != required ||
        (frame->flags & HERMES_KMS_FRAME_COPY_FALLBACK_REQUIRED) ||
        frame->plane_count != 1 || frame->sync_file_fd < 0 || frame->dma_buf_fd[0] < 0 ||
        !frame->pitch[0] || format == VK_FORMAT_UNDEFINED) {
        fprintf(stderr, "Live scanout lacks a supported packed RGB DMA-BUF or producer fence\n");
        goto done;
    }
    const VkSubresourceLayout plane = { .offset = frame->offset[0], .rowPitch = frame->pitch[0] };
    if (check_live_producer(vk, frame->sync_file_fd)) {
        status = check_import(vk, format, frame->width, frame->height,
                              frame->modifier, 1, &plane, frame->dma_buf_fd[0]);
    }
    if (status == EXIT_SUCCESS) {
        printf("Live Hermes-KMS import and producer semaphore passed for sequence %llu. No pixels read.\n",
               (unsigned long long) frame->sequence);
    }
done:
    for (size_t i = 0; i < sizeof(frame->dma_buf_fd) / sizeof(frame->dma_buf_fd[0]); ++i) {
        if (frame->dma_buf_fd[i] >= 0) {
            close(frame->dma_buf_fd[i]);
        }
    }
    if (frame->sync_file_fd >= 0) {
        close(frame->sync_file_fd);
    }
    return status;
}

static int check_capabilities(const AVVulkanDeviceContext *vk, int fd) {
    static const char *const names[] = {
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        "VK_KHR_video_encode_intra_refresh",
        "VK_VALVE_video_encode_rgb_conversion",
    };
    VkPhysicalDeviceDriverProperties driver = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &driver,
    };
    vkGetPhysicalDeviceProperties2(vk->phys_dev, &properties);
    printf("capability.device=%s\ncapability.driver_name=%s\ncapability.driver_info=%s\n"
           "capability.driver_version=%u\ncapability.ffmpeg=%s\n",
           properties.properties.deviceName, driver.driverName, driver.driverInfo,
           properties.properties.driverVersion, av_version_info());
    printf("capability.queue_h264=%d\ncapability.queue_hevc=%d\ncapability.queue_av1=%d\n",
           hermes_vulkan_has_encode_queue(vk, AV_CODEC_ID_H264),
           hermes_vulkan_has_encode_queue(vk, AV_CODEC_ID_HEVC),
           hermes_vulkan_has_encode_queue(vk, AV_CODEC_ID_AV1));
    const VkPhysicalDeviceExternalSemaphoreInfo semaphore = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkExternalSemaphoreProperties sync_file = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
    };
    vkGetPhysicalDeviceExternalSemaphoreProperties(vk->phys_dev, &semaphore, &sync_file);
    printf("capability.sync_fd_import=%d\ncapability.sync_fd_export=%d\n",
           (sync_file.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0,
           (sync_file.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0);

    if (properties.properties.vendorID == 0x1002) {
        struct drm_amdgpu_info_firmware firmware = {0};
        struct drm_amdgpu_info query = {
            .query = AMDGPU_INFO_FW_VERSION,
            .return_pointer = (uintptr_t) &firmware,
            .return_size = sizeof(firmware),
            .query_fw = { .fw_type = AMDGPU_INFO_FW_VCN },
        };
        if (drmIoctl(fd, DRM_IOCTL_AMDGPU_INFO, &query) == 0) {
            printf("capability.vcn_firmware_version=%u\ncapability.vcn_firmware_feature=%u\n",
                   firmware.ver, firmware.feature);
        } else {
            perror("Query AMD VCN firmware version");
        }
    }

    uint32_t count = 0;
    VkResult result = vkEnumerateDeviceExtensionProperties(vk->phys_dev, NULL, &count, NULL);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "Count Vulkan device extensions: %d\n", result);
        return EXIT_FAILURE;
    }
    VkExtensionProperties *extensions = count ? calloc(count, sizeof(*extensions)) : NULL;
    if (count && !extensions) {
        return EXIT_FAILURE;
    }
    if (extensions) {
        result = vkEnumerateDeviceExtensionProperties(vk->phys_dev, NULL, &count, extensions);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Read Vulkan device extensions: %d\n", result);
            free(extensions);
            return EXIT_FAILURE;
        }
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        bool found = false;
        for (uint32_t j = 0; j < count && !found; ++j) {
            found = strcmp(names[i], extensions[j].extensionName) == 0;
        }
        printf("capability.%s=%d\n", names[i], found);
    }
    free(extensions);
    return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
    const bool live = argc == 4 && strcmp(argv[2], "--hermes-kms") == 0;
    const bool capabilities = argc == 3 && strcmp(argv[2], "--capabilities") == 0;
    unsigned layout = 0;
    if (argc == 3) {
        for (; layout < sizeof(layouts) / sizeof(layouts[0]); ++layout) {
            if (strcmp(argv[2], layouts[layout].name) == 0) {
                break;
            }
        }
    }
    if ((!live && !capabilities && (argc != 3 || layout == sizeof(layouts) / sizeof(layouts[0]))) ||
        strncmp(argv[1], "/dev/dri/renderD", sizeof("/dev/dri/renderD") - 1) != 0) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDNNN XR24|XB24|XR30|XB30\n"
                        "       %s /dev/dri/renderDNNN --hermes-kms /dev/dri/renderDMMM\n"
                        "       %s /dev/dri/renderDNNN --capabilities\n",
                argv[0], argv[0], argv[0]);
        return EXIT_FAILURE;
    }

    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("Open render node");
        return EXIT_FAILURE;
    }

    AVBufferRef *drm = NULL;
    AVBufferRef *device = NULL;
    int status = EXIT_FAILURE;
    int error = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, argv[1], NULL, 0);
    if (error >= 0) {
        error = av_hwdevice_ctx_create_derived(&device, AV_HWDEVICE_TYPE_VULKAN, drm, 0);
    }
    if (error < 0) {
        fprintf(stderr, "Select the Vulkan device for %s: %s\n", argv[1], av_err2str(error));
        goto done;
    }

    const AVHWDeviceContext *hw_device = (const AVHWDeviceContext *) device->data;
    if (capabilities) {
        status = check_capabilities(hw_device->hwctx, fd);
    } else if (live) {
        const int capture_fd = open(argv[3], O_RDWR | O_CLOEXEC);
        if (capture_fd < 0) {
            perror("Open Hermes-KMS capture node");
            goto done;
        }
        status = check_live(hw_device->hwctx, capture_fd);
        close(capture_fd);
    } else {
        status = check_scratch(hw_device->hwctx, fd, layout);
    }

done:
    av_buffer_unref(&device);
    av_buffer_unref(&drm);
    close(fd);
    return status;
}
