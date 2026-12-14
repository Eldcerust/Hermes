// SPDX-License-Identifier: GPL-3.0-only
// Generate a constant gray Vulkan Video input with GPU commands and encode it.
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include "probe_rgb.h"
#include "../../src/platform/linux/vulkan_encode_queue.h"

static int positive_int(const char *arg) {
    char *end;
    const long value = strtol(arg, &end, 10);
    return end != arg && *end == '\0' && value > 0 && value <= INT_MAX ? (int) value : 0;
}

static uint32_t transfer_queue_family(const AVVulkanDeviceContext *vk, const AVVkFrame *frame, bool compute) {
    const VkQueueFlags compatible = compute ? VK_QUEUE_COMPUTE_BIT :
        VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    for (int i = 0; i < vk->nb_qf; ++i) {
        const AVVulkanDeviceQueueFamily *family = &vk->qf[i];
        const uint32_t index = (uint32_t) family->idx;
        if (family->num > 0 &&
            (family->flags & compatible) &&
            (frame->queue_family[0] == VK_QUEUE_FAMILY_IGNORED || frame->queue_family[0] == index)) {
            return index;
        }
    }
    return VK_QUEUE_FAMILY_IGNORED;
}

static uint32_t local_memory_type(const AVVulkanDeviceContext *vk, uint32_t memory_bits) {
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((memory_bits & (1u << i)) &&
            (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            return i;
        }
    }
    return UINT32_MAX;
}

static VkResult fill_picture(AVFrame *picture, bool hdr, const char *shader_directory) {
    AVHWFramesContext *frames = (AVHWFramesContext *) picture->hw_frames_ctx->data;
    AVVulkanFramesContext *format = frames->hwctx;
    const AVVulkanDeviceContext *vk = frames->device_ctx->hwctx;
    const VkDevice device = vk->act_dev;
    AVVkFrame *frame = (AVVkFrame *) picture->data[0];
    const VkFormat expected_format = hdr ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                         : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkImageUsageFlags required_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    if (format->format[0] != expected_format || frame->img[1] ||
        (format->usage & required_usage) != required_usage) {
        fprintf(stderr, "The encoder pool did not allocate one writable multi-planar video image\n");
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    const uint32_t queue_family = transfer_queue_family(vk, frame, shader_directory != NULL);
    if (queue_family == VK_QUEUE_FAMILY_IGNORED) {
        fprintf(stderr, "No enabled transfer queue can use the encoder image\n");
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    VkQueue queue;
    vkGetDeviceQueue(device, queue_family, 0, &queue);
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    struct probe_rgb rgb = {0};

    const uint32_t width = (uint32_t) picture->width;
    const uint32_t height = (uint32_t) picture->height;
    const uint32_t row_width = hdr ? width : (width + 3u) & ~UINT32_C(3);
    const VkDeviceSize luma_size = (VkDeviceSize) row_width * height * (hdr ? 2 : 1);
    const VkDeviceSize chroma_fill_size = (luma_size / 2 + 3) & ~UINT64_C(3);
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = luma_size + chroma_fill_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 (shader_directory ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult result = vkCreateBuffer(device, &buffer_info, vk->alloc, &buffer);
    if (result != VK_SUCCESS) {
        goto done;
    }
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    const uint32_t type = local_memory_type(vk, requirements.memoryTypeBits);
    if (type == UINT32_MAX) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
        goto done;
    }
    const VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = type,
    };
    result = vkAllocateMemory(device, &alloc, vk->alloc, &memory);
    if (result != VK_SUCCESS) {
        goto done;
    }
    result = vkBindBufferMemory(device, buffer, memory, 0);
    if (result != VK_SUCCESS) {
        goto done;
    }
    if (shader_directory) {
        result = probe_rgb_create(&rgb, vk, width, height, hdr, buffer, buffer_info.size, shader_directory);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Initialize GPU RGB conversion failed (%d)\n", result);
            goto done;
        }
    }

    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queue_family,
    };
    result = vkCreateCommandPool(device, &pool_info, vk->alloc, &pool);
    if (result != VK_SUCCESS) {
        goto done;
    }
    const VkCommandBufferAllocateInfo command_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer commands;
    result = vkAllocateCommandBuffers(device, &command_info, &commands);
    if (result != VK_SUCCESS) {
        goto done;
    }
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    result = vkBeginCommandBuffer(commands, &begin);
    if (result != VK_SUCCESS) {
        goto done;
    }

    if (shader_directory) {
        probe_rgb_record(&rgb, commands, width, height, hdr);
    } else {
        // Each P010 word contains a 10-bit sample in its most significant bits.
        vkCmdFillBuffer(commands, buffer, 0, luma_size, hdr ? 0x40004000 : 0x40404040);
        vkCmdFillBuffer(commands, buffer, luma_size, chroma_fill_size, hdr ? 0x80008000 : 0x80808080);
    }
    const VkBufferMemoryBarrier filled = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = shader_directory ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer,
        .size = VK_WHOLE_SIZE,
    };
    const VkPipelineStageFlags writer = shader_directory ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT :
                                                           VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(commands, writer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &filled, 0, NULL);

    format->lock_frame(frames, frame);
    const VkImageMemoryBarrier writable = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = frame->layout[0],
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = frame->img[0],
        .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1 },
    };
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &writable);
    const VkBufferImageCopy planes[] = {
        {
            .bufferRowLength = row_width,
            .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT, .layerCount = 1 },
            .imageExtent = { width, height, 1 },
        },
        {
            .bufferOffset = luma_size,
            .bufferRowLength = row_width / 2,
            .imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT, .layerCount = 1 },
            .imageExtent = { width / 2, height / 2, 1 },
        },
    };
    vkCmdCopyBufferToImage(commands, buffer, frame->img[0], writable.newLayout, 2, planes);
    result = vkEndCommandBuffer(commands);
    if (result == VK_SUCCESS) {
        const uint64_t after = frame->sem_value[0] + 1;
        const VkTimelineSemaphoreSubmitInfo values = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &frame->sem_value[0],
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &after,
        };
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        const VkSubmitInfo submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &values,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &frame->sem[0],
            .pWaitDstStageMask = &stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &commands,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &frame->sem[0],
        };
        result = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
        if (result == VK_SUCCESS) {
            frame->sem_value[0] = after;
            frame->layout[0] = writable.newLayout;
            frame->access[0] = VK_ACCESS_TRANSFER_WRITE_BIT;
        }
    }
    format->unlock_frame(frames, frame);
    if (result == VK_SUCCESS) {
        // The probe owns the only submission using this temporary buffer.
        result = vkQueueWaitIdle(queue);
    }

done:
    if (pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device, pool, vk->alloc);
    }
    probe_rgb_destroy(&rgb, vk);
    if (buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, buffer, vk->alloc);
    }
    if (memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, memory, vk->alloc);
    }
    return result;
}

struct encode_stats {
    uint64_t packets;
    uint64_t bytes;
    int64_t started_us;
    int64_t first_packet_us;
    FILE *bitstream;
};

static int collect_packets(AVCodecContext *context, AVPacket *packet, bool flushing,
                           struct encode_stats *stats) {
    int error;
    while ((error = avcodec_receive_packet(context, packet)) >= 0) {
        if (!packet->size) {
            av_packet_unref(packet);
            return AVERROR_INVALIDDATA;
        }
        if (!stats->packets) {
            stats->first_packet_us = av_gettime_relative() - stats->started_us;
        }
        if (stats->bitstream) {
            // The low-overhead AV1 demuxer requires a temporal delimiter.
            // The probe disables B pictures, so each packet is one temporal unit.
            static const uint8_t temporal_delimiter[] = {0x12, 0x00};
            const unsigned av1_temporal_delimiter_type = 2;
            const bool needs_delimiter = context->codec_id == AV_CODEC_ID_AV1 &&
                                         ((packet->data[0] >> 3) & 0x0f) != av1_temporal_delimiter_type;
            if ((needs_delimiter && fwrite(temporal_delimiter, 1, sizeof(temporal_delimiter), stats->bitstream) !=
                                    sizeof(temporal_delimiter)) ||
                fwrite(packet->data, 1, (size_t) packet->size, stats->bitstream) != (size_t) packet->size) {
                av_packet_unref(packet);
                return AVERROR(EIO);
            }
        }
        stats->packets++;
        stats->bytes += (uint64_t) packet->size;
        av_packet_unref(packet);
    }
    if ((flushing && error == AVERROR_EOF) || (!flushing && error == AVERROR(EAGAIN))) {
        return 0;
    }
    return error;
}

static int add_hdr10_metadata(AVFrame *picture) {
    AVMasteringDisplayMetadata *mastering = av_mastering_display_metadata_create_side_data(picture);
    AVContentLightMetadata *light = av_content_light_metadata_create_side_data(picture);
    if (!mastering || !light) {
        return AVERROR(ENOMEM);
    }
    const AVRational primaries[3][2] = {
        {{35400, 50000}, {14600, 50000}},
        {{8500, 50000}, {39850, 50000}},
        {{6550, 50000}, {2300, 50000}},
    };
    memcpy(mastering->display_primaries, primaries, sizeof(primaries));
    mastering->white_point[0] = (AVRational) {15635, 50000};
    mastering->white_point[1] = (AVRational) {16450, 50000};
    mastering->min_luminance = (AVRational) {1, 10000};
    mastering->max_luminance = (AVRational) {1000, 1};
    mastering->has_primaries = 1;
    mastering->has_luminance = 1;
    light->MaxCLL = 1000;
    light->MaxFALL = 400;
    return 0;
}

int main(int argc, char **argv) {
    const char *program = argv[0];
    const char *tune = "ull";
    int bitrate_kbps = 20000;
    while (argc > 1) {
        if (strncmp(argv[1], "--tune=", 7) == 0) {
            tune = argv[1] + 7;
        } else if (strncmp(argv[1], "--bitrate-kbps=", 15) == 0) {
            bitrate_kbps = positive_int(argv[1] + 15);
        } else {
            break;
        }
        --argc;
        ++argv;
    }
    const bool driver_defaults = strcmp(tune, "default") == 0;
    if (argc < 7 || argc > 10 || strncmp(argv[1], "/dev/dri/renderD", 16) != 0 ||
        bitrate_kbps <= 0 || bitrate_kbps > INT_MAX / 1000 ||
        !(driver_defaults || strcmp(tune, "ll") == 0 || strcmp(tune, "ull") == 0)) {
        fprintf(stderr, "Usage: %s [--tune=ull|ll|default] [--bitrate-kbps=N] /dev/dri/renderDNNN av1_vulkan|hevc_vulkan|h264_vulkan pq|sdr width height fps [frames [shader-directory [elementary-output]]]\n",
                program);
        return EXIT_FAILURE;
    }
    const bool hdr = strcmp(argv[3], "pq") == 0;
    const bool sdr = strcmp(argv[3], "sdr") == 0;
    const bool h264 = strcmp(argv[2], "h264_vulkan") == 0;
    const bool codec_supported = h264 || strcmp(argv[2], "hevc_vulkan") == 0 || strcmp(argv[2], "av1_vulkan") == 0;
    const int width = positive_int(argv[4]);
    const int height = positive_int(argv[5]);
    const int fps = positive_int(argv[6]);
    const int frames_to_encode = argc >= 8 ? positive_int(argv[7]) : 1;
    const char *shader_directory = argc >= 9 ? argv[8] : NULL;
    const char *bitstream_path = argc == 10 ? argv[9] : NULL;
    if (!codec_supported || !(hdr || sdr) || (hdr && h264) || width <= 0 || height <= 0 ||
        (width % 2 != 0) || (height % 2 != 0) || fps <= 0 || frames_to_encode <= 0) {
        fprintf(stderr, "Select a supported codec and range, even dimensions, and positive fps and frame count\n");
        return EXIT_FAILURE;
    }
    AVBufferRef *drm = NULL;
    AVBufferRef *device = NULL;
    AVCodecContext *context = NULL;
    AVFrame *picture = NULL;
    AVPacket *packet = NULL;
    struct encode_stats stats = {0};
    bool bitstream_created = false;
    const char *stage = "Open DRM render device";
    int error = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, argv[1], NULL, 0);
    if (error < 0) {
        goto done;
    }
    stage = "Derive Vulkan device from the DRM adapter";
    error = av_hwdevice_ctx_create_derived(&device, AV_HWDEVICE_TYPE_VULKAN, drm, 0);
    if (error < 0) {
        goto done;
    }
    stage = "Find Vulkan Video encoder";
    const AVCodec *codec = avcodec_find_encoder_by_name(argv[2]);
    if (!codec) {
        error = AVERROR_ENCODER_NOT_FOUND;
        goto done;
    }
    const AVHWDeviceContext *hw = (const AVHWDeviceContext *) device->data;
    const AVVulkanDeviceContext *vk = hw->hwctx;
    if (!hermes_vulkan_has_encode_queue(vk, codec->id)) {
        stage = "Find an enabled Vulkan Video queue for the requested codec";
        error = AVERROR(ENOSYS);
        goto done;
    }
    stage = "Allocate encoder";
    context = avcodec_alloc_context3(codec);
    picture = av_frame_alloc();
    packet = av_packet_alloc();
    if (!context || !picture || !packet) {
        error = AVERROR(ENOMEM);
        goto done;
    }
    context->width = width;
    context->height = height;
    context->framerate = (AVRational) { fps, 1 };
    context->time_base = (AVRational) { 1, fps };
    context->pix_fmt = AV_PIX_FMT_VULKAN;
    context->sw_pix_fmt = hdr ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
    context->profile = h264 ? AV_PROFILE_H264_HIGH
                            : strcmp(argv[2], "hevc_vulkan") == 0 ? (hdr ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN)
                                                                  : AV_PROFILE_AV1_MAIN;
    context->color_range = AVCOL_RANGE_MPEG;
    context->color_primaries = hdr ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
    context->color_trc = hdr ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_BT709;
    context->colorspace = hdr ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_BT709;
    context->bit_rate = bitrate_kbps * INT64_C(1000);
    context->rc_max_rate = context->bit_rate;
    context->rc_buffer_size = (int) (context->bit_rate / fps);
    context->gop_size = INT16_MAX;
    context->max_b_frames = 0;
    context->refs = 1;

    const struct { const char *name, *value; } options[] = {
        { "async_depth", "1" }, { "idr_interval", "0" },
        { "tune", tune }, { "usage", driver_defaults ? "default" : "stream" },
        { "content", driver_defaults ? "default" : "rendered" },
    };
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); ++i) {
        stage = options[i].name;
        error = av_opt_set(context->priv_data, options[i].name, options[i].value, 0);
        if (error < 0) {
            goto done;
        }
    }

    stage = "Allocate Vulkan frame pool";
    context->hw_frames_ctx = av_hwframe_ctx_alloc(device);
    if (!context->hw_frames_ctx) {
        error = AVERROR(ENOMEM);
        goto done;
    }
    AVHWFramesContext *frames = (AVHWFramesContext *) context->hw_frames_ctx->data;
    frames->format = context->pix_fmt;
    frames->sw_format = context->sw_pix_fmt;
    frames->width = width;
    frames->height = height;
    error = av_hwframe_ctx_init(context->hw_frames_ctx);
    if (error < 0) {
        goto done;
    }

    stage = "Allocate encoder input image";
    error = av_hwframe_get_buffer(context->hw_frames_ctx, picture, 0);
    if (error < 0) {
        goto done;
    }
    picture->color_range = context->color_range;
    picture->color_primaries = context->color_primaries;
    picture->color_trc = context->color_trc;
    picture->colorspace = context->colorspace;
    if (hdr && bitstream_path) {
        stage = "Set synthetic HDR10 mastering metadata";
        error = add_hdr10_metadata(picture);
        if (error < 0) {
            goto done;
        }
    }
    // Complete the GPU transfer before opening the codec, so no encoder
    // worker can be using this standalone probe's Vulkan queues.
    stage = "Populate encoder input using GPU transfer";
    const VkResult transfer = fill_picture(picture, hdr, shader_directory);
    if (transfer != VK_SUCCESS) {
        fprintf(stderr, "Vulkan transfer failed (%d)\n", transfer);
        error = AVERROR_EXTERNAL;
        goto done;
    }

    stage = "Open Vulkan Video encoder";
    error = avcodec_open2(context, codec, NULL);
    if (error < 0) {
        goto done;
    }
    if (bitstream_path) {
        stage = "Create probe bitstream";
        stats.bitstream = fopen(bitstream_path, "wbx");
        if (!stats.bitstream) {
            error = AVERROR(errno);
            goto done;
        }
        bitstream_created = true;
    }
    // Reuse immutable GPU pixel data. Each submission has a distinct PTS and
    // FFmpeg tracks GPU access to the image through its timeline semaphore.
    stats.started_us = av_gettime_relative();
    for (int i = 0; i < frames_to_encode; ++i) {
        picture->pts = i;
        picture->pict_type = i == 0 ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        stage = "Send GPU-generated picture to encoder";
        error = avcodec_send_frame(context, picture);
        if (error < 0) {
            goto done;
        }
        stage = "Read encoded packets";
        error = collect_packets(context, packet, false, &stats);
        if (error < 0) {
            goto done;
        }
    }
    stage = "Drain Vulkan Video encoder";
    error = avcodec_send_frame(context, NULL);
    if (error < 0) {
        goto done;
    }
    error = collect_packets(context, packet, true, &stats);
    if (error < 0) {
        goto done;
    }
    if (!stats.packets) {
        stage = "Check that the encoder emitted a bitstream";
        error = AVERROR_INVALIDDATA;
        goto done;
    }

    const int64_t elapsed_us = av_gettime_relative() - stats.started_us;
    if (stats.bitstream) {
        stage = "Close probe bitstream";
        const int result = fclose(stats.bitstream);
        stats.bitstream = NULL;
        if (result != 0) {
            error = AVERROR(errno);
            goto done;
        }
    }
    VkPhysicalDeviceDriverProperties driver = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &driver,
    };
    vkGetPhysicalDeviceProperties2(vk->phys_dev, &properties);
    printf("%s: %dx%d %s, configured at %d fps on %s\n",
           argv[2], width, height, argv[3], fps, properties.properties.deviceName);
    printf("Vulkan driver: %s (%s); FFmpeg: %s\n", driver.driverName, driver.driverInfo, av_version_info());
    printf("Requested bitrate: %d kbit/s\n", bitrate_kbps);
    printf("Tuning: %s, first packet: %.3f ms from first submission\n", tune, stats.first_packet_us / 1000.0);
    printf("Synthetic GPU input (%s): %d submissions, %" PRIu64 " packets, %" PRIu64
           " bytes, %.1f submissions/s including drain\n",
           shader_directory ? "RGB compute conversion" : "YUV fill",
           frames_to_encode, stats.packets, stats.bytes,
           frames_to_encode * 1000000.0 / (elapsed_us > 0 ? elapsed_us : 1));

done:
    if (stats.bitstream) {
        fclose(stats.bitstream);
    }
    if (error < 0) {
        fprintf(stderr, "%s: %s\n", stage, av_err2str(error));
        if (bitstream_created) {
            remove(bitstream_path);
        }
    }
    av_packet_free(&packet);
    av_frame_free(&picture);
    avcodec_free_context(&context);
    av_buffer_unref(&device);
    av_buffer_unref(&drm);
    return error < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
