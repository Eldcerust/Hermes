// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif
#include <libavcodec/codec_id.h>
#include <libavutil/hwcontext_vulkan.h>
#ifdef __cplusplus
}
#endif

// A driver can advertise a codec extension without exposing a usable queue
// for that codec on the device selected by FFmpeg.
static inline bool hermes_vulkan_has_encode_queue(const AVVulkanDeviceContext *device, enum AVCodecID codec) {
  VkVideoCodecOperationFlagBitsKHR operation;
  switch (codec) {
    case AV_CODEC_ID_H264:
      operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
      break;
    case AV_CODEC_ID_HEVC:
      operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
      break;
    case AV_CODEC_ID_AV1:
#ifdef VK_KHR_video_encode_av1
      operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
      break;
#else
      return false;
#endif
    default:
      return false;
  }
  for (int i = 0; i < device->nb_qf; ++i) {
    const AVVulkanDeviceQueueFamily *queue = &device->qf[i];
    if (queue->num > 0 && (queue->flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) && (queue->video_caps & operation)) {
      return true;
    }
  }
  return false;
}
