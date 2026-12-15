// SPDX-License-Identifier: GPL-3.0-only
#include "vulkan_rgb_input.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <amdgpu_drm.h>
#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <xf86drm.h>

#include "hermes_vulkan_nv12.h"
#include "hermes_vulkan_p010.h"
#include "src/logging.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/version.h>
}

using namespace std::literals;

namespace platf::vulkan {
  namespace {
    // The legacy ownership acquire requires a wait covering all commands.
    constexpr VkPipelineStageFlags scanout_acquire_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    // A conversion takes well under a frame. A GPU that has not finished one in
    // this time is hung; report it instead of blocking capture forever.
    constexpr std::uint64_t conversion_timeout_ns = std::chrono::nanoseconds {std::chrono::seconds {2}}.count();

    VkFormat rgb_format(std::uint32_t fourcc, bool ten_bit) {
      switch (fourcc) {
        case DRM_FORMAT_XRGB8888:
        case DRM_FORMAT_ARGB8888:
          return ten_bit ? VK_FORMAT_UNDEFINED : VK_FORMAT_B8G8R8A8_UNORM;
        case DRM_FORMAT_XBGR8888:
        case DRM_FORMAT_ABGR8888:
          return ten_bit ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8B8A8_UNORM;
        case DRM_FORMAT_XRGB2101010:
        case DRM_FORMAT_ARGB2101010:
          return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        case DRM_FORMAT_XBGR2101010:
        case DRM_FORMAT_ABGR2101010:
          return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default:
          return VK_FORMAT_UNDEFINED;
      }
    }

    template<class Function>
    Function device_function(const AVVulkanDeviceContext &vk, const char *name) {
      return reinterpret_cast<Function>(vkGetDeviceProcAddr(vk.act_dev, name));
    }

    bool extension_enabled(const AVVulkanDeviceContext &vk, std::string_view name) {
      for (int i = 0; i < vk.nb_enabled_dev_extensions; ++i) {
        if (name == vk.enabled_dev_extensions[i]) {
          return true;
        }
      }
      return false;
    }

    struct imported_image_t {
      const AVVulkanDeviceContext &vk;
      VkImage image {};
      VkDeviceMemory memory {};
      VkImageView view {};
      VkSemaphore producer {};
      VkSemaphore completion {};
      // A reference to the encoder frame the conversion writes. FFmpeg waits on the
      // frame's timeline semaphore without a timeout when its pool is freed, so the
      // frame must not return to the pool while the conversion may still run.
      AVFrame *target {};
      // The capture source's buffer lease. The producer may reuse the buffer once it
      // is released, so it lives as long as the submission that reads it.
      std::shared_ptr<void> source_lease;

      ~imported_image_t() {
        vkDestroySemaphore(vk.act_dev, completion, vk.alloc);
        vkDestroySemaphore(vk.act_dev, producer, vk.alloc);
        vkDestroyImageView(vk.act_dev, view, vk.alloc);
        vkDestroyImage(vk.act_dev, image, vk.alloc);
        vkFreeMemory(vk.act_dev, memory, vk.alloc);
        av_frame_free(&target);
      }
    };

    constexpr VkImageSubresourceRange color_range {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    struct frame_lock_t {
      AVHWFramesContext &frames;
      AVVulkanFramesContext &format;
      AVVkFrame &frame;

      frame_lock_t(AVHWFramesContext &frames, AVVulkanFramesContext &format, AVVkFrame &frame):
          frames {frames}, format {format}, frame {frame} {
        format.lock_frame(&frames, &frame);
      }

      ~frame_lock_t() {
        format.unlock_frame(&frames, &frame);
      }
    };

    bool publish_consumer_fence(int dma_buf, int sync_file) {
      if (sync_file == -1) {
        return true;  // A Vulkan SYNC_FD of -1 is already signalled.
      }
      dma_buf_import_sync_file read {DMA_BUF_SYNC_READ, sync_file};
      int status;
      do {
        status = ioctl(dma_buf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &read);
      } while (status == -1 && errno == EINTR);
      close(sync_file);
      return status == 0;
    }
  }

  struct rgb_input_t::state_t {
    explicit state_t(AVFrame &frame, capture_sync_t sync):
        frames {*reinterpret_cast<AVHWFramesContext *>(frame.hw_frames_ctx->data)},
        format {*static_cast<AVVulkanFramesContext *>(frames.hwctx)},
        vk {*static_cast<AVVulkanDeviceContext *>(frames.device_ctx->hwctx)},
        width {static_cast<std::uint32_t>(frame.width)}, height {static_cast<std::uint32_t>(frame.height)},
        target_family {reinterpret_cast<const AVVkFrame *>(frame.data[0])->queue_family[0]},
        use_reservation {sync == capture_sync_t::amdgpu_reservation},
        source_family {sync == capture_sync_t::leased_external ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_FOREIGN_EXT},
        ten_bit {frames.sw_format == AV_PIX_FMT_P010},
        row_width {ten_bit ? width : (width + 3u) & ~3u},
        luma_bytes {VkDeviceSize {row_width} * height * (ten_bit ? 2u : 1u)} {
    }

    ~state_t() {
      if (settle(conversion_timeout_ns) != VK_SUCCESS) {
        // The GPU may still use these objects. Leaking them is safe; destroying them is not.
        // The leaked conversion keeps its encoder frame, so FFmpeg never waits on it.
        BOOST_LOG(error) << "Vulkan conversion still running at shutdown; leaving its resources allocated"sv;
        (void) in_flight.release();
        return;
      }
      vkDestroyFence(vk.act_dev, fence, vk.alloc);
      vkDestroyCommandPool(vk.act_dev, command_pool, vk.alloc);
      vkDestroyPipeline(vk.act_dev, pipeline, vk.alloc);
      vkDestroyPipelineLayout(vk.act_dev, pipeline_layout, vk.alloc);
      vkDestroyDescriptorPool(vk.act_dev, descriptor_pool, vk.alloc);
      vkDestroyDescriptorSetLayout(vk.act_dev, set_layout, vk.alloc);
      vkDestroySampler(vk.act_dev, sampler, vk.alloc);
      if (render_fd >= 0) close(render_fd);
      vkDestroyBuffer(vk.act_dev, planes, vk.alloc);
      vkFreeMemory(vk.act_dev, memory, vk.alloc);
    }

    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
      VkPhysicalDeviceMemoryProperties properties {};
      vkGetPhysicalDeviceMemoryProperties(vk.phys_dev, &properties);
      for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((bits & (1u << index)) && (properties.memoryTypes[index].propertyFlags & flags) == flags) {
          return index;
        }
      }
      return UINT32_MAX;
    }

    VkResult make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                         VkBuffer &buffer, VkDeviceMemory &allocation) const {
      VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      info.size = size;
      info.usage = usage;
      auto result = vkCreateBuffer(vk.act_dev, &info, vk.alloc, &buffer);
      if (result != VK_SUCCESS) return result;

      VkMemoryRequirements requirements {};
      vkGetBufferMemoryRequirements(vk.act_dev, buffer, &requirements);
      VkMemoryAllocateInfo allocate {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocate.allocationSize = requirements.size;
      allocate.memoryTypeIndex = memory_type(requirements.memoryTypeBits, properties);
      if (allocate.memoryTypeIndex == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
      result = vkAllocateMemory(vk.act_dev, &allocate, vk.alloc, &allocation);
      if (result != VK_SUCCESS) return result;
      return vkBindBufferMemory(vk.act_dev, buffer, allocation, 0);
    }

    VkResult init_pipeline() {
      VkSamplerCreateInfo sampler_info {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sampler_info.magFilter = VK_FILTER_NEAREST;
      sampler_info.minFilter = VK_FILTER_NEAREST;
      auto result = vkCreateSampler(vk.act_dev, &sampler_info, vk.alloc, &sampler);
      if (result != VK_SUCCESS) return result;

      const VkDescriptorSetLayoutBinding bindings[] {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &sampler},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo set_info {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      set_info.bindingCount = 2;
      set_info.pBindings = bindings;
      result = vkCreateDescriptorSetLayout(vk.act_dev, &set_info, vk.alloc, &set_layout);
      if (result != VK_SUCCESS) return result;

      const VkDescriptorPoolSize pool_sizes[] {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
      };
      VkDescriptorPoolCreateInfo pool_info {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pool_info.maxSets = 1;
      pool_info.poolSizeCount = 2;
      pool_info.pPoolSizes = pool_sizes;
      result = vkCreateDescriptorPool(vk.act_dev, &pool_info, vk.alloc, &descriptor_pool);
      if (result != VK_SUCCESS) return result;

      VkDescriptorSetAllocateInfo set_allocate {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      set_allocate.descriptorPool = descriptor_pool;
      set_allocate.descriptorSetCount = 1;
      set_allocate.pSetLayouts = &set_layout;
      result = vkAllocateDescriptorSets(vk.act_dev, &set_allocate, &descriptors);
      if (result != VK_SUCCESS) return result;

      const VkPushConstantRange range {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(float) * 12};
      VkPipelineLayoutCreateInfo layout_info {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layout_info.setLayoutCount = 1;
      layout_info.pSetLayouts = &set_layout;
      layout_info.pushConstantRangeCount = 1;
      layout_info.pPushConstantRanges = &range;
      result = vkCreatePipelineLayout(vk.act_dev, &layout_info, vk.alloc, &pipeline_layout);
      if (result != VK_SUCCESS) return result;

      VkShaderModuleCreateInfo shader_info {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      shader_info.codeSize = ten_bit ? sizeof(hermes_p010_shader) : sizeof(hermes_nv12_shader);
      shader_info.pCode = ten_bit ? hermes_p010_shader : hermes_nv12_shader;
      VkShaderModule shader {};
      result = vkCreateShaderModule(vk.act_dev, &shader_info, vk.alloc, &shader);
      if (result != VK_SUCCESS) return result;

      VkComputePipelineCreateInfo pipeline_info {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      pipeline_info.stage.module = shader;
      pipeline_info.stage.pName = "main";
      pipeline_info.layout = pipeline_layout;
      result = vkCreateComputePipelines(vk.act_dev, VK_NULL_HANDLE, 1, &pipeline_info, vk.alloc, &pipeline);
      vkDestroyShaderModule(vk.act_dev, shader, vk.alloc);
      return result;
    }

    VkResult init() {
      if (!width || !height || ((width | height) & 1u) ||
          (!ten_bit && frames.sw_format != AV_PIX_FMT_NV12) ||
          !format.lock_frame || !format.unlock_frame) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
      }

      for (auto name : {VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME}) {
        if (!extension_enabled(vk, name)) {
          return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
      }
      if ((source_family == VK_QUEUE_FAMILY_FOREIGN_EXT && !extension_enabled(vk, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) ||
          (use_reservation && !extension_enabled(vk, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME))) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
      }
      for (int i = 0; i < vk.nb_qf; ++i) {
        const auto family = static_cast<std::uint32_t>(vk.qf[i].idx);
        if (vk.qf[i].num > 0 && (vk.qf[i].flags & VK_QUEUE_COMPUTE_BIT) &&
            (target_family == VK_QUEUE_FAMILY_IGNORED || target_family == family)) {
          queue_family = family;
          break;
        }
      }
      if (queue_family == VK_QUEUE_FAMILY_IGNORED) return VK_ERROR_FEATURE_NOT_PRESENT;
      const auto queue_result = init_queue();
      if (queue_result != VK_SUCCESS) return queue_result;

      VkPhysicalDeviceProperties properties {};
      vkGetPhysicalDeviceProperties(vk.phys_dev, &properties);
      const auto output_size = luma_bytes + ((luma_bytes / 2 + 3) & ~VkDeviceSize {3});
      if (output_size > properties.limits.maxStorageBufferRange) return VK_ERROR_FORMAT_NOT_SUPPORTED;
      auto result = make_buffer(output_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, planes, memory);
      if (result != VK_SUCCESS) return result;

      VkCommandPoolCreateInfo pool_info {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pool_info.queueFamilyIndex = queue_family;
      result = vkCreateCommandPool(vk.act_dev, &pool_info, vk.alloc, &command_pool);
      if (result != VK_SUCCESS) return result;
      VkCommandBufferAllocateInfo command_info {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      command_info.commandPool = command_pool;
      command_info.commandBufferCount = 1;
      result = vkAllocateCommandBuffers(vk.act_dev, &command_info, &commands);
      if (result != VK_SUCCESS) return result;
      VkFenceCreateInfo fence_info {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      result = vkCreateFence(vk.act_dev, &fence_info, vk.alloc, &fence);
      if (result != VK_SUCCESS) return result;

      return init_pipeline();
    }

    VkResult init_queue() {
      VkDeviceQueueInfo2 info {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
      info.queueFamilyIndex = queue_family;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 32, 100)
      info.flags = vk.queue_flags;
#endif
#ifdef VK_KHR_internally_synchronized_queues
      if (info.flags & VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR) {
        vkGetDeviceQueue2(vk.act_dev, &info, &queue);
        return queue ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
      }
#endif

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 29, 100) || (defined(FF_API_VULKAN_SYNC_QUEUES) && FF_API_VULKAN_SYNC_QUEUES)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
      lock_queue = vk.lock_queue;
      unlock_queue = vk.unlock_queue;
#pragma GCC diagnostic pop
      if (!lock_queue || !unlock_queue) return VK_ERROR_FEATURE_NOT_PRESENT;
      vkGetDeviceQueue2(vk.act_dev, &info, &queue);
      return queue ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
#else
      return VK_ERROR_FEATURE_NOT_PRESENT;
#endif
    }

    bool open_implicit_sync_device() {
      VkPhysicalDeviceDriverProperties driver {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceProperties2 properties {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      properties.pNext = &driver;
      vkGetPhysicalDeviceProperties2(vk.phys_dev, &properties);
      if (driver.driverID != VK_DRIVER_ID_MESA_RADV) return false;

      VkPhysicalDeviceDrmPropertiesEXT drm {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
      properties.pNext = &drm;
      vkGetPhysicalDeviceProperties2(vk.phys_dev, &properties);
      if (!drm.hasRender) return false;

      const auto path = "/dev/dri/renderD" + std::to_string(drm.renderMinor);
      const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) return false;
      struct stat info {};
      if (fstat(fd, &info) != 0 || !S_ISCHR(info.st_mode) ||
          major(info.st_rdev) != drm.renderMajor || minor(info.st_rdev) != drm.renderMinor) {
        close(fd);
        return false;
      }
      render_fd = fd;
      return true;
    }

    bool uses_implicit_sync(int dma_buf) {
      if (render_fd < 0 && !open_implicit_sync_device()) return false;

      // Use a separate DRM file from RADV so closing the query handle cannot
      // release a handle owned by the Vulkan device.
      std::uint32_t handle {};
      if (drmPrimeFDToHandle(render_fd, dma_buf, &handle) != 0) return false;
      drm_amdgpu_gem_create_in info {};
      drm_amdgpu_gem_op query {handle, AMDGPU_GEM_OP_GET_GEM_CREATE_INFO, reinterpret_cast<std::uintptr_t>(&info)};
      const auto status = drmIoctl(render_fd, DRM_IOCTL_AMDGPU_GEM_OP, &query);
      drmCloseBufferHandle(render_fd, handle);
      return status == 0 && !(info.domain_flags & AMDGPU_GEM_CREATE_EXPLICIT_SYNC);
    }

    VkResult import(const scanout_t &source, imported_image_t &input) {
      const auto image_format = rgb_format(source.fourcc, ten_bit);
      struct stat first {};
      if (image_format == VK_FORMAT_UNDEFINED || source.producer_fence < 0 || source.fds[0] < 0 ||
          source.modifier == DRM_FORMAT_MOD_INVALID || fstat(source.fds[0], &first) < 0) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      }
      std::array<VkSubresourceLayout, 4> layouts {};
      std::uint32_t count = 0;
      for (; count < source.fds.size() && source.fds[count] >= 0; ++count) {
        struct stat allocation {};
        if (source.pitches[count] == 0 || fstat(source.fds[count], &allocation) < 0 ||
            first.st_dev != allocation.st_dev || first.st_ino != allocation.st_ino) {
          return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        layouts[count].offset = source.offsets[count];
        layouts[count].rowPitch = source.pitches[count];
      }

      // amdgpu takes the buffer reservation lock during submit. It waits on
      // implicit dependencies and attaches the job fence before execution.
      // The separate sync-file export alone cannot provide this atomicity.
      if (use_reservation && !uses_implicit_sync(source.fds[0])) return VK_ERROR_INCOMPATIBLE_DRIVER;

      VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_query {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
      modifier_query.drmFormatModifier = source.modifier;
      VkPhysicalDeviceExternalImageFormatInfo external_query {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
      external_query.pNext = &modifier_query;
      external_query.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      VkPhysicalDeviceImageFormatInfo2 image_query {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
      image_query.pNext = &external_query;
      image_query.format = image_format;
      image_query.type = VK_IMAGE_TYPE_2D;
      image_query.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
      image_query.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
      VkExternalImageFormatProperties external_properties {VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
      VkImageFormatProperties2 properties {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
      properties.pNext = &external_properties;
      auto result = vkGetPhysicalDeviceImageFormatProperties2(vk.phys_dev, &image_query, &properties);
      if (result != VK_SUCCESS) return result;
      if (!(external_properties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
          width > properties.imageFormatProperties.maxExtent.width || height > properties.imageFormatProperties.maxExtent.height) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
      }

      VkImageDrmFormatModifierExplicitCreateInfoEXT modifier {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
      modifier.drmFormatModifier = source.modifier;
      modifier.drmFormatModifierPlaneCount = count;
      modifier.pPlaneLayouts = layouts.data();
      VkExternalMemoryImageCreateInfo external {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
      external.pNext = &modifier;
      external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      VkImageCreateInfo image {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      image.pNext = &external;
      image.imageType = VK_IMAGE_TYPE_2D;
      image.format = image_format;
      image.extent = {width, height, 1};
      image.mipLevels = 1;
      image.arrayLayers = 1;
      image.samples = VK_SAMPLE_COUNT_1_BIT;
      image.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
      image.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
      result = vkCreateImage(vk.act_dev, &image, vk.alloc, &input.image);
      if (result != VK_SUCCESS) return result;

      const auto get_fd_properties = device_function<PFN_vkGetMemoryFdPropertiesKHR>(vk, "vkGetMemoryFdPropertiesKHR");
      if (!get_fd_properties) return VK_ERROR_EXTENSION_NOT_PRESENT;
      VkMemoryFdPropertiesKHR fd_properties {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
      result = get_fd_properties(vk.act_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, source.fds[0], &fd_properties);
      if (result != VK_SUCCESS) return result;
      VkMemoryRequirements requirements {};
      vkGetImageMemoryRequirements(vk.act_dev, input.image, &requirements);
      VkMemoryAllocateInfo allocate {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocate.allocationSize = requirements.size;
      allocate.memoryTypeIndex = memory_type(requirements.memoryTypeBits & fd_properties.memoryTypeBits, 0);
      if (allocate.memoryTypeIndex == UINT32_MAX) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      VkMemoryDedicatedAllocateInfo dedicated {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
      dedicated.image = input.image;
      VkImportMemoryFdInfoKHR memory_fd {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
      memory_fd.pNext = &dedicated;
      memory_fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      memory_fd.fd = fcntl(source.fds[0], F_DUPFD_CLOEXEC, 0);
      if (memory_fd.fd < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      allocate.pNext = &memory_fd;
      result = vkAllocateMemory(vk.act_dev, &allocate, vk.alloc, &input.memory);
      if (result != VK_SUCCESS) {
        close(memory_fd.fd);
        return result;
      }
      result = vkBindImageMemory(vk.act_dev, input.image, input.memory, 0);
      if (result != VK_SUCCESS) return result;

      VkImageViewCreateInfo view {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.image = input.image;
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = image_format;
      view.subresourceRange = color_range;
      result = vkCreateImageView(vk.act_dev, &view, vk.alloc, &input.view);
      if (result != VK_SUCCESS) return result;

      if (!use_reservation) {
        // The compositor retains the buffer until the consumer signals
        // release. Wait on its acquire fence even on drivers without SYNC_FD
        // semaphore support, without mapping or copying the raw pixels.
        pollfd producer {source.producer_fence, POLLIN, 0};
        const int status = poll(&producer, 1, 500);
        if (status == 0) return VK_TIMEOUT;
        if (status < 0 || !(producer.revents & POLLIN) || (producer.revents & (POLLERR | POLLNVAL))) {
          return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        // Readiness also covers fences signalled with a producer error.
        sync_file_info fence_info {};
        int info_status;
        do {
          info_status = ioctl(producer.fd, SYNC_IOC_FILE_INFO, &fence_info);
        } while (info_status == -1 && errno == EINTR);
        if (info_status == -1 || fence_info.status != 1) {
          return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        return VK_SUCCESS;
      }

      VkSemaphoreCreateInfo sem {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      result = vkCreateSemaphore(vk.act_dev, &sem, vk.alloc, &input.producer);
      if (result != VK_SUCCESS) return result;
      VkExportSemaphoreCreateInfo export_info {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
      export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
      sem.pNext = &export_info;
      result = vkCreateSemaphore(vk.act_dev, &sem, vk.alloc, &input.completion);
      if (result != VK_SUCCESS) return result;

      const auto import_fd = device_function<PFN_vkImportSemaphoreFdKHR>(vk, "vkImportSemaphoreFdKHR");
      if (!import_fd) return VK_ERROR_EXTENSION_NOT_PRESENT;
      VkImportSemaphoreFdInfoKHR wait {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
      wait.semaphore = input.producer;
      wait.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
      wait.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
      wait.fd = fcntl(source.producer_fence, F_DUPFD_CLOEXEC, 0);
      if (wait.fd < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      result = import_fd(vk.act_dev, &wait);
      if (result != VK_SUCCESS) close(wait.fd);
      return result;
    }

    void record_conversion(const imported_image_t &input, const std::array<float, 12> &matrix) const {
      const VkDescriptorImageInfo sample {sampler, input.view, VK_IMAGE_LAYOUT_GENERAL};
      const VkDescriptorBufferInfo storage {planes, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet writes[2] {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      writes[0].dstSet = writes[1].dstSet = descriptors;
      writes[0].descriptorCount = writes[1].descriptorCount = 1;
      writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[0].pImageInfo = &sample;
      writes[1].dstBinding = 1;
      writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      writes[1].pBufferInfo = &storage;
      vkUpdateDescriptorSets(vk.act_dev, 2, writes, 0, nullptr);

      // A foreign producer hands over GENERAL. UNDEFINED may discard the scanout on RADV.
      VkImageMemoryBarrier acquire {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      acquire.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      acquire.oldLayout = acquire.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      acquire.srcQueueFamilyIndex = source_family;
      acquire.dstQueueFamilyIndex = queue_family;
      acquire.image = input.image;
      acquire.subresourceRange = color_range;
      vkCmdPipelineBarrier(commands, scanout_acquire_stage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &acquire);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &descriptors, 0, nullptr);
      vkCmdPushConstants(commands, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(matrix), matrix.data());
      const auto block_width = ten_bit ? 16u : 32u;
      vkCmdDispatch(commands, (width + block_width - 1) / block_width, (height + 15) / 16, 1);

      VkImageMemoryBarrier release = acquire;
      release.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      release.dstAccessMask = 0;
      std::swap(release.srcQueueFamilyIndex, release.dstQueueFamilyIndex);
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &release);
    }

    void record_copy(const AVVkFrame &target, bool converted) const {
      VkBufferMemoryBarrier ready {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
      ready.srcAccessMask = converted ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
      ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      ready.srcQueueFamilyIndex = ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      ready.buffer = planes;
      ready.size = VK_WHOLE_SIZE;
      const auto writer = converted ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
      vkCmdPipelineBarrier(commands, writer, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &ready, 0, nullptr);

      VkImageMemoryBarrier writable {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      writable.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      writable.oldLayout = target.layout[0];
      writable.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      writable.srcQueueFamilyIndex = writable.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      writable.image = target.img[0];
      writable.subresourceRange = color_range;
      // The encoder image's timeline wait starts at TRANSFER. Order the
      // layout transition after that wait without delaying source sampling.
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &writable);
      const VkBufferImageCopy regions[] {
        {0, row_width, 0, {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1}, {}, {width, height, 1}},
        {luma_bytes, row_width / 2, 0, {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1}, {}, {width / 2, height / 2, 1}},
      };
      vkCmdCopyBufferToImage(commands, planes, target.img[0], writable.newLayout, 2, regions);
    }

    // Waits for the last submitted conversion, then releases the scanout and frame it used.
    VkResult settle(std::uint64_t timeout_ns) {
      if (!fence_pending) {
        return VK_SUCCESS;
      }
      const auto result = vkWaitForFences(vk.act_dev, 1, &fence, VK_TRUE, timeout_ns);
      if (result == VK_SUCCESS) {
        fence_pending = false;
        in_flight.reset();
      }
      return result;
    }

    VkResult write(AVFrame &frame, const scanout_t *source, const std::array<float, 12> &matrix, bool full_range) {
      auto &target = *reinterpret_cast<AVVkFrame *>(frame.data[0]);
      const VkFormat expected = ten_bit ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 :
                                          VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
      const auto input_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
      if (format.format[0] != expected || target.img[1] || (format.usage & input_usage) != input_usage ||
          (target.queue_family[0] != VK_QUEUE_FAMILY_IGNORED && target.queue_family[0] != queue_family)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
      }

      // A conversion that timed out may still own the command buffer and fence.
      auto result = settle(0);
      if (result != VK_SUCCESS) {
        return result;
      }

      auto imported = std::make_unique<imported_image_t>(vk);
      auto &input = *imported;
      input.target = av_frame_alloc();
      if (!input.target || av_frame_ref(input.target, &frame) < 0) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      if (source) {
        input.source_lease = source->keep_alive;
        result = import(*source, input);
        if (result != VK_SUCCESS) return result;
      }
      result = vkResetCommandPool(vk.act_dev, command_pool, 0);
      if (result != VK_SUCCESS) return result;
      result = vkResetFences(vk.act_dev, 1, &fence);
      if (result != VK_SUCCESS) return result;
      VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      result = vkBeginCommandBuffer(commands, &begin);
      if (result != VK_SUCCESS) return result;

      if (source) {
        record_conversion(input, matrix);
      } else {
        const std::uint32_t black = full_range ? 0 : (ten_bit ? 0x10001000u : 0x10101010u);
        const std::uint32_t neutral = ten_bit ? 0x80008000u : 0x80808080u;
        vkCmdFillBuffer(commands, planes, 0, luma_bytes, black);
        vkCmdFillBuffer(commands, planes, luma_bytes, VK_WHOLE_SIZE, neutral);
      }

      {
        frame_lock_t lock {frames, format, target};
        record_copy(target, source != nullptr);
        result = vkEndCommandBuffer(commands);
        if (result != VK_SUCCESS) return result;
        const std::uint64_t wait_values[] {target.sem_value[0], 0};
        const std::uint64_t signal_values[] {target.sem_value[0] + 1, 0};
        const VkSemaphore waits[] {target.sem[0], input.producer};
        const VkSemaphore signals[] {target.sem[0], input.completion};
        const VkPipelineStageFlags stages[] {VK_PIPELINE_STAGE_TRANSFER_BIT, scanout_acquire_stage};
        VkTimelineSemaphoreSubmitInfo values {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        values.waitSemaphoreValueCount = source && use_reservation ? 2 : 1;
        values.signalSemaphoreValueCount = source && use_reservation ? 2 : 1;
        values.pWaitSemaphoreValues = wait_values;
        values.pSignalSemaphoreValues = signal_values;
        VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.pNext = &values;
        submit.waitSemaphoreCount = values.waitSemaphoreValueCount;
        submit.signalSemaphoreCount = values.signalSemaphoreValueCount;
        submit.pWaitSemaphores = waits;
        submit.pWaitDstStageMask = stages;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        submit.pSignalSemaphores = signals;
        if (lock_queue) lock_queue(frames.device_ctx, queue_family, 0);
        result = vkQueueSubmit(queue, 1, &submit, fence);
        if (unlock_queue) unlock_queue(frames.device_ctx, queue_family, 0);
        if (result != VK_SUCCESS) return result;
        fence_pending = true;
        in_flight = std::move(imported);
        target.sem_value[0] = signal_values[0];
        target.layout[0] = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        target.access[0] = VK_ACCESS_TRANSFER_WRITE_BIT;
      }

      bool published = true;
      if (source && use_reservation) {
        const auto get_sync_fd = device_function<PFN_vkGetSemaphoreFdKHR>(vk, "vkGetSemaphoreFdKHR");
        VkSemaphoreGetFdInfoKHR done {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
        done.semaphore = input.completion;
        done.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int fd = -1;
        published = get_sync_fd && get_sync_fd(vk.act_dev, &done, &fd) == VK_SUCCESS &&
                    publish_consumer_fence(source->fds[0], fd);
      }
      // Wait only for this conversion. The imported source, the encoder frame and the
      // command resources are kept alive through completion, independently of the FFmpeg encode.
      result = settle(conversion_timeout_ns);
      return result == VK_SUCCESS && !published ? VK_ERROR_INVALID_EXTERNAL_HANDLE : result;
    }

    AVHWFramesContext &frames;
    AVVulkanFramesContext &format;
    const AVVulkanDeviceContext &vk;
    const std::uint32_t width, height, target_family;
    const bool use_reservation;
    const std::uint32_t source_family;
    const bool ten_bit;
    const std::uint32_t row_width;
    const VkDeviceSize luma_bytes;
    std::uint32_t queue_family {VK_QUEUE_FAMILY_IGNORED};
    VkQueue queue {};
    void (*lock_queue)(AVHWDeviceContext *, std::uint32_t, std::uint32_t) {};
    void (*unlock_queue)(AVHWDeviceContext *, std::uint32_t, std::uint32_t) {};
    VkCommandPool command_pool {};
    VkCommandBuffer commands {};
    VkFence fence {};
    bool fence_pending {false};
    std::unique_ptr<imported_image_t> in_flight;  // The scanout and encoder frame of the pending conversion.
    VkBuffer planes {};
    VkDeviceMemory memory {};
    int render_fd {-1};
    VkSampler sampler {};
    VkDescriptorSetLayout set_layout {};
    VkDescriptorPool descriptor_pool {};
    VkDescriptorSet descriptors {};
    VkPipelineLayout pipeline_layout {};
    VkPipeline pipeline {};
  };

  rgb_input_t::rgb_input_t(AVFrame &frame, capture_sync_t sync): state {std::make_unique<state_t>(frame, sync)} {}
  rgb_input_t::~rgb_input_t() = default;

  VkResult rgb_input_t::init() {
    return state->init();
  }

  VkResult rgb_input_t::write(AVFrame &frame, const scanout_t *source, const std::array<float, 12> &matrix, bool full_range) {
    return state->write(frame, source, matrix, full_range);
  }

  bool rgb_input_t::supports_format(std::uint32_t fourcc, bool ten_bit) {
    return rgb_format(fourcc, ten_bit) != VK_FORMAT_UNDEFINED;
  }
}
