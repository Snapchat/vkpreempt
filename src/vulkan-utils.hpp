/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <vulkan/vulkan_raii.hpp>

namespace vkutils {
/**
 * A Vulkan context.
 */
class Context {
public:
  /**
   * A function that takes a list of physical devices and returns a vector of
   * indices into the list of physical devices sorted by preference.
   * To rule out devices simply don't include their indices in he returned
   * vector.
   */
  using PhysicalDevicePreferenceSorter =
      std::function<std::vector<size_t>(const vk::raii::PhysicalDevices &)>;

  /**
   * The default PhysicalDevicePreferenceSorter.
   * Keeps the order of physical devices as reported by the implementation.
   */
  const PhysicalDevicePreferenceSorter default_preference{
      [](const vk::raii::PhysicalDevices &devices) -> std::vector<size_t> {
        std::vector<size_t> preference{devices.size()};
        std::iota(preference.begin(), preference.end(), 0);
        return preference;
      }};

  /**
   * A function to construct a surface given a Vulkan instance.
   */
  using SurfaceConstructor =
      std::function<vk::raii::SurfaceKHR(const vk::raii::Instance &)>;

  Context(const std::string &label, uint32_t api_version,
          std::vector<const char *> layers,
          std::vector<const char *> instance_extensions,
          std::vector<const char *> device_extensions,
          const void *device_next = nullptr)
      : Context(label, api_version, layers, instance_extensions,
                device_extensions, default_preference, std::nullopt,
                device_next) {}
  Context(
      const std::string &label, uint32_t api_version,
      std::vector<const char *> layers,
      std::vector<const char *> instance_extensions,
      std::vector<const char *> device_extensions,
      const PhysicalDevicePreferenceSorter &physical_device_preference_sorter,
      const void *device_next = nullptr)
      : Context(label, api_version, layers, instance_extensions,
                device_extensions, physical_device_preference_sorter,
                std::nullopt, device_next) {}
  Context(const std::string &label, uint32_t api_version,
          std::vector<const char *> layers,
          std::vector<const char *> instance_extensions,
          std::vector<const char *> device_extensions,
          const std::optional<SurfaceConstructor> &surface_constructor,
          const void *device_next = nullptr)
      : Context(label, api_version, layers, instance_extensions,
                device_extensions, default_preference, surface_constructor,
                device_next) {}

  /**
   * @brief Constructs a Context
   *
   * A physical device is chosen by checking for each physical device reported
   * by the Vulkan implementation in the order given by
   * `physical_device_preference_sorter` if it supports all `device_extensions`
   * and if any of its queue families supports both graphics and compute
   * operations, and, if given a `surface_constructor`, presenting to the
   * surface created by `surface_constructor`.
   * To exclude physical devices, simply exclude their indices in the vector
   * returned by `physical_device_preference_sorter`.
   *
   * Each context creates a single queue that supports both graphics and compute
   * operations. If the device extension "VK_KHR_global_priority" is enabled,
   * the queue is created with the highest system-wide priority possible on the
   * chosen queue family.
   *
   * @param label an application-defined label.
   * @param api_version the Vulkan API version to use. Must be >= 1.2.
   * @param layers the instance layers to enable. In debug builds the validation
   * layer is automatically added if available.
   * @param instance_extensions the instance extensions to enable.
   * @param device_extensions the device extensions to enable.
   * @param physical_device_preference_sorter a function to sort indices into
   * the list of physical devices as reported by the Vulkan implementation.
   * @param surface_constructor an optional surface constructor
   * @param device_next a pNext-chain to use as the `pNext` member of a
   * `vk::DeviceCreateInfo`. Use this to enable features.
   */
  Context(
      const std::string &label, uint32_t api_version,
      std::vector<const char *> layers,
      std::vector<const char *> instance_extensions,
      std::vector<const char *> device_extensions,
      const PhysicalDevicePreferenceSorter &physical_device_preference_sorter,
      const std::optional<SurfaceConstructor> &surface_constructor =
          std::nullopt,
      const void *device_next = nullptr);

  /**
   * @brief Finds a suitable memory type index that supports a given set of
   * requirements and properties.
   *
   * @param requirements the memory requirements the memory type must support
   * @param properties the memory properties the memory type must support
   *
   * @returns An optional memory type index.
   */
  [[nodiscard]] std::optional<uint32_t>
  find_memory_type_index(const vk::MemoryRequirements &requirements,
                         const vk::MemoryPropertyFlags properties) const;

  /**
   * @brief Checks if an instance extension is enabled on the context.
   *
   * @param name the name of the instance extension to check
   *
   * @returns True if the instance extension is enabled, false otherwise.
   */
  [[nodiscard]] bool has_instance_extension(const char *name) const {
    return enabled_instance_extensions.contains(std::string(name));
  }

  /**
   * @brief Checks if an device extension is enabled on the context.
   *
   * @param name the name of the device extension to check
   *
   * @returns True if the device extension is enabled, false otherwise.
   */
  [[nodiscard]] bool has_device_extension(const char *name) const {
    return enabled_device_extensions.contains(std::string(name));
  }

  /**
   * @brief Gets the instance of this context.
   */
  [[nodiscard]] const vk::raii::Instance &instance() const { return instance_; }

  /**
   * @brief Gets the surface of this context.
   * If the Context has no surface, the underlying surface is a VK_NULL_HANDLE.
   */
  [[nodiscard]] const vk::raii::SurfaceKHR &surface() const { return surface_; }

  /**
   * @brief Gets the physical device of this context.
   */
  [[nodiscard]] const vk::raii::PhysicalDevice &physical_device() const {
    return physical_device_;
  }

  /**
   * @brief Gets the logical device of this context.
   */
  [[nodiscard]] const vk::raii::Device &device() const { return device_; }

  /**
   * @brief Gets the queue of this context.
   * The queue is guaranteed to support graphics and compute operations, as well
   * as presenting to the context's surface if it has one. If
   * "VK_KHR_global_priority" is enabled on the device, the queue's system-wide
   * priority is the highest priority possible for the queue family.
   */
  [[nodiscard]] const vk::raii::Queue &queue() const { return queue_; }

  /**
   * @brief Gets the queue family index of this context's queue.
   */
  [[nodiscard]] const uint32_t &queue_family_index() const {
    return queue_family_index_;
  }

private:
  vk::raii::Context context_;
  vk::raii::Instance instance_{VK_NULL_HANDLE};
  vk::raii::SurfaceKHR surface_{VK_NULL_HANDLE};
  vk::raii::PhysicalDevice physical_device_{VK_NULL_HANDLE};
  vk::raii::Device device_{VK_NULL_HANDLE};
  vk::raii::Queue queue_{VK_NULL_HANDLE};
  uint32_t queue_family_index_;
  std::unordered_set<std::string> enabled_instance_extensions{};
  std::unordered_set<std::string> enabled_device_extensions{};
};

/**
 * A helper struct for device resources.
 */
struct DeviceResource {
  std::shared_ptr<Context> context_;
};

/**
 * A helper struct for device memory.
 */
struct DeviceMemory {
  vk::raii::DeviceMemory device_memory{VK_NULL_HANDLE};
  vk::MemoryPropertyFlags memory_properties;
};

class Buffer : DeviceResource {
public:
  /**
   * @brief Creates a new buffer.
   *
   * @param context the Context to use for creating the buffer
   * @param size the size of the buffer in bytes
   * @param usage the usage of the buffer
   * @param memory_properties the memory properties for the buffer
   */
  Buffer(std::shared_ptr<Context> context, const vk::DeviceSize size,
         const vk::BufferUsageFlags usage,
         const vk::MemoryPropertyFlags memory_properties);

  /**
   * @brief Gets the buffer handle.
   */
  [[nodiscard]] const vk::raii::Buffer &buffer() const { return buffer_; }

  /**
   * @brief Gets the buffer's usage flags.
   */
  [[nodiscard]] const vk::BufferUsageFlags usage() const { return usage_; }

  /**
   * @brief Gets the buffer's size in bytes.
   */
  [[nodiscard]] vk::DeviceSize size() const { return size_; }

  /**
   * @brief Gets the buffer's address.
   * This is only valid if the buffer's usage includes eShaderDeviceAddress.
   */
  [[nodiscard]] vk::DeviceAddress address() const { return device_address; }

  /**
   * @brief Reads a vector of type T from the buffer.
   *
   * @param count the number of elements of type T to read from the buffer
   */
  template <typename T>
  [[nodiscard]] std::vector<T> read(size_t count = 1) const {
    const size_t size = sizeof(T) * count;

    // map device memory
    void *mapped_memory = map(size);

    // if the buffer's memory is not host coherent, we must first flush device
    // writes
    if (!(device_memory.memory_properties &
          vk::MemoryPropertyFlagBits::eHostCoherent)) {
      const auto mapped_range = vk::MappedMemoryRange{}
                                    .setMemory(*device_memory.device_memory)
                                    .setOffset(0)
                                    .setSize(size);
      context_->device().invalidateMappedMemoryRanges(mapped_range);
    }

    // read the data into a vector
    std::vector<T> out(count);
    memcpy(out.data(), mapped_memory, size);

    // unmap the memory
    unmap();

    return out;
  }

private:
  /**
   * @brief Maps the buffer's memory and returns the pointer to the mapped
   * memory.
   */
  void *map(vk::DeviceSize size = VK_WHOLE_SIZE) const;

  /**
   * @brief Unmaps the buffer's memory.
   */
  void unmap() const;

  vk::raii::Buffer buffer_{VK_NULL_HANDLE};
  const vk::BufferUsageFlags usage_;
  const vk::DeviceSize size_;
  DeviceMemory device_memory{};
  vk::DeviceAddress device_address{0};
};

class Image : DeviceResource {
public:
  /**
   * @brief Creates a new image.
   *
   * @param context the Context to use for creating the image
   * @param format the format of the image
   * @param extent the extent of the image
   * @param usage the usage of the image
   * @param sample_count the sample count of the image
   */
  Image(std::shared_ptr<Context> context, vk::Format format,
        const vk::Extent2D &extent, vk::ImageUsageFlags usage,
        vk::SampleCountFlagBits sample_count = vk::SampleCountFlagBits::e1);

  /**
   * @brief Gets the image handle.
   */
  [[nodiscard]] const vk::raii::Image &image() const { return image_; }

  /**
   * @brief Gets the image's format.
   */
  [[nodiscard]] vk::Format format() const { return format_; }

  /**
   * @brief Gets the image's extent.
   */
  [[nodiscard]] const vk::Extent2D &extent() const { return extent_; }

private:
  vk::raii::Image image_{VK_NULL_HANDLE};
  const vk::Format format_;
  const vk::Extent2D extent_;
  DeviceMemory device_memory;
};

class Swapchain : DeviceResource {
public:
  /**
   * A function to record commands rendering into a swapchain image view.
   */
  using CommandRecorder = std::function<void(const vk::raii::ImageView &,
                                             const vk::raii::CommandBuffer &)>;

  Swapchain(std::shared_ptr<Context> context, const vk::Extent2D &extent,
            size_t length = 3,
            vk::PresentModeKHR mode = vk::PresentModeKHR::eFifo);

  /**
   * @brief Rebuilds the swapchain.
   *
   * @param extent the new extent of the swapchain.
   */
  void rebuild(const vk::Extent2D &extent);

  /**
   * @brief Renders and presents the next frame.
   *
   * @returns True if the swapchain is suboptimal and should be recreated.
   */
  [[nodiscard]] bool render_next_frame(const CommandRecorder &command_recorder);

  /**
   * @brief Gets the swapchain's image format.
   */
  [[nodiscard]] vk::Format format() const { return create_info.imageFormat; }

  /**
   * @brief Gets the swapchain's extent.
   */
  [[nodiscard]] const vk::Extent2D &extent() const {
    return create_info.imageExtent;
  }

private:
  /**
   * A swapchain image.
   */
  struct SwapchainImage {
    /**
     * The image.
     */
    vk::Image image;

    /**
     * A view into the image.
     */
    vk::raii::ImageView view;

    /**
     * A semaphore to signal once commands populating the swapchain image are
     * done. Wait on this before presenting to a surface.
     */
    vk::raii::Semaphore render_finished;
  };

  /**
   * Frame-specific data.
   */
  struct Frame {
    /**
     * The corresponding swapchain image index.
     */
    const uint32_t image_index;

    /**
     * A command buffer to record frame-specific commands.
     */
    vk::raii::CommandBuffer command_buffer;

    /**
     * A semaphore that is signaled once the corresponding swapchain image is
     * ready. Wait on this before executing commands recorded into
     * `command_buffer`.
     */
    vk::raii::Semaphore image_available;

    /**
     * A fence to signal once commands in `command_buffer` have completed.
     * If the frame is submitted to the queue, it must be kept alive until this
     * fence is signaled.
     */
    vk::raii::Fence commands_finished;
  };

  /**
   * A utililty class to recycle trivially-constructible device resources.
   */
  template <typename Resource, typename ResourceCreateInfo>
  class DeviceResourcePool : DeviceResource {
  public:
    DeviceResourcePool(std::shared_ptr<Context> vk_context)
        : DeviceResource{vk_context}, pool{} {}

    /**
     * Acquires a `Resource` instance.
     * If the pool has an unused instance, it is returned to the caller
     * otherwise a new instance is constructed.
     */
    [[nodiscard]] Resource acquire() {
      if (pool.empty()) {
        return Resource{context_->device(), ResourceCreateInfo{}};
      }
      Resource resource = std::move(pool.back());
      pool.pop_back();
      return std::move(resource);
    }

    /**
     * Gives an acquired resoruce back to the pool.
     * Technically this does not need to be a resource acquired by the pool.
     */
    void release(Resource resource) { pool.emplace_back(std::move(resource)); }

  private:
    std::deque<Resource> pool;
  };

  /**
   * @brief Acquires a new frame.
   *
   * The acquired image is in the color attachment optimal layout.
   * The frame's command buffer is in recording state.
   */
  [[nodiscard]] std::pair<bool, Frame> acquire();

  /**
   * @brief Submits a frame.
   *
   * The frame's image is expected to be in the color attachment optimal layout.
   * The frame's command buffer is expected to be in recording state.
   *
   * @returns True if the swapchain is suboptimal and should be recreated.
   */
  [[nodiscard]] bool submit(Frame frame);

  /**
   * @brief Goes through submitted frames and recycles resources of frames that
   * finished processing.
   */
  void handle_finished_frames();

  /**
   * A cached create info to recreate the swapchain or report swapchain
   * properties.
   */
  vk::SwapchainCreateInfoKHR create_info;

  DeviceResourcePool<vk::raii::Semaphore, vk::SemaphoreCreateInfo>
      semaphore_pool;
  DeviceResourcePool<vk::raii::Fence, vk::FenceCreateInfo> fence_pool;
  vk::raii::CommandPool command_pool;

  vk::raii::SwapchainKHR swapchain;

  std::vector<SwapchainImage> images;
  std::deque<Frame> frames;
};

} // namespace vkutils
