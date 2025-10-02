/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "vulkan-utils.hpp"

#include <algorithm>
#include <iostream>
#include <numeric>
#include <sstream>
#include <string_view>
#include <tuple>

template <typename T> constexpr auto get_name(const T &e) -> std::string_view;

template <>
constexpr auto get_name<vk::LayerProperties>(const vk::LayerProperties &e)
    -> std::string_view {
  return e.layerName.data();
}
template <>
constexpr auto
get_name<vk::ExtensionProperties>(const vk::ExtensionProperties &e)
    -> std::string_view {
  return e.extensionName.data();
}

template <typename T>
std::vector<const char *>
find_missing(const std::vector<T> &available,
             const std::vector<const char *> &requested) {
  static_assert(std::is_same_v<T, vk::LayerProperties> ||
                std::is_same_v<T, vk::ExtensionProperties>);
  std::vector<const char *> missing{};
  std::copy_if(requested.cbegin(), requested.cend(),
               std::back_inserter(missing), [&available](const char *req) {
                 return std::none_of(
                     available.cbegin(), available.cend(),
                     [req](const T &avail) { return get_name(avail) == req; });
               });
  return missing;
}

template <typename T>
bool has_all(const std::vector<T> &available,
             const std::vector<const char *> &requested) {
  return find_missing(available, requested).empty();
}

static std::optional<uint32_t> find_queue_family_index(
    const vk::raii::PhysicalDevice &physical_device, const vk::QueueFlags flags,
    const vk::raii::SurfaceKHR &surface, bool max_global_priority) {
  std::optional<uint32_t> best_family;

  const auto queue_family_properties =
      physical_device.getQueueFamilyProperties();

  using Chain = vk::StructureChain<vk::QueueFamilyProperties2,
                                   vk::QueueFamilyGlobalPriorityPropertiesKHR>;
  const auto global_priorities =
      max_global_priority ? physical_device.getQueueFamilyProperties2<Chain>()
                          : std::vector<Chain>{};

  uint32_t max_timestamp_valid_bits = 0;
  vk::QueueGlobalPriorityKHR max_priority{vk::QueueGlobalPriorityKHR::eLow};

  for (uint32_t i = 0; i < queue_family_properties.size(); ++i) {
    const bool requested_usages_supported =
        static_cast<uint32_t>(queue_family_properties[i].queueFlags & flags) ==
            static_cast<uint32_t>(flags) &&
        (!*surface || physical_device.getSurfaceSupportKHR(i, *surface));

    if (requested_usages_supported) {
      const uint32_t timestamp_valid_bits =
          queue_family_properties[i].timestampValidBits;

      vk::QueueGlobalPriorityKHR max_family_priority{
          vk::QueueGlobalPriorityKHR::eLow};
      if (max_global_priority) {
        const auto global_priority_properties =
            global_priorities[i]
                .get<vk::QueueFamilyGlobalPriorityPropertiesKHR>();
        max_family_priority =
            global_priority_properties
                .priorities[global_priority_properties.priorityCount - 1];
      }

      const bool same_or_higher_priority =
          !max_global_priority || static_cast<uint64_t>(max_family_priority) >=
                                      static_cast<uint64_t>(max_priority);

      if (!best_family.has_value() ||
          (same_or_higher_priority &&
           timestamp_valid_bits >= max_timestamp_valid_bits)) {
        best_family = i;
        max_timestamp_valid_bits = timestamp_valid_bits;
        max_priority = max_global_priority ? max_family_priority : max_priority;
      }
    }
  }
  return best_family;
}

static std::pair<size_t, uint32_t> select_physical_device_and_queue_family(
    const vk::raii::PhysicalDevices &devices,
    const std::vector<size_t> &preferences,
    const std::vector<const char *> &device_extensions,
    const vk::QueueFlags queue_flags, const vk::raii::SurfaceKHR &surface,
    bool requested_global_priority_extension) {
  for (const auto &i : preferences) {
    if (!find_missing(devices[i].enumerateDeviceExtensionProperties(),
                      device_extensions)
             .empty()) {
      continue;
    }
    const auto family_index = find_queue_family_index(
        devices[i], queue_flags, surface, requested_global_priority_extension);
    if (family_index.has_value()) {
      return {i, family_index.value()};
    }
  }
  throw std::runtime_error("Failed to find suitable physical device");
}

static std::string
make_missing_error_message(const std::string &base_message,
                           const std::vector<const char *> &missing) {
  std::stringstream stream;
  stream << base_message;
  for (const auto &requested : missing) {
    stream << "\n\t" << requested;
  }
  return stream.str();
}

vkutils::Context::Context(
    const std::string &label, uint32_t api_version,
    std::vector<const char *> layers,
    std::vector<const char *> instance_extensions,
    std::vector<const char *> device_extensions,
    const PhysicalDevicePreferenceSorter &physical_device_preference_sorter,
    const std::optional<SurfaceConstructor> &surface_constructor,
    const void *device_next)
    : context_({}) {
  // create instance
  {
#ifndef NDEBUG
    constexpr const char *validation_layer_name = "VK_LAYER_KHRONOS_validation";
    if (has_all(context_.enumerateInstanceLayerProperties(),
                {validation_layer_name})) {
      layers.emplace_back(validation_layer_name);
    }
#endif

    const auto missing_layers =
        find_missing(context_.enumerateInstanceLayerProperties(), layers);
    if (!missing_layers.empty()) {
      throw std::runtime_error(
          make_missing_error_message("Missing layers:", missing_layers));
    }

    const auto missing_extensions = find_missing(
        context_.enumerateInstanceExtensionProperties(), instance_extensions);
    if (!missing_extensions.empty()) {
      throw std::runtime_error(make_missing_error_message(
          "Missing instance extensions:", missing_extensions));
    }

    if (vk::apiVersionMinor(api_version) < 2) {
      throw std::runtime_error(
          "Incompatible Vulkan API version. Required >= 1.2. Got: 1." +
          std::to_string(vk::apiVersionMinor(api_version)));
    }

    const vk::ApplicationInfo application_info{label.c_str(), 0, nullptr, 0,
                                               api_version};
    vk::InstanceCreateInfo instance_create_info{
        {}, &application_info, layers, instance_extensions};
    this->instance_ = {context_, instance_create_info};

    for (const auto ext : instance_extensions) {
      enabled_instance_extensions.insert(std::string(ext));
    }
  }

  // create surface
  if (surface_constructor.has_value()) {
    this->surface_ = surface_constructor.value()(instance());
  }

  // to make our lives easier, we just look for a queue that can do both
  // graphics and compute work, and, if we have a surface, can present on
  // that surface
  const vk::QueueFlags queue_flags =
      vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
  const bool requested_global_priority_extension =
      std::find(device_extensions.cbegin(), device_extensions.cend(),
                vk::KHRGlobalPriorityExtensionName) != device_extensions.cend();

  // choose physical device && queue family
  {
    const vk::raii::PhysicalDevices physical_devices{instance()};
    const auto preferences =
        physical_device_preference_sorter(physical_devices);
    const auto selected_indices = select_physical_device_and_queue_family(
        physical_devices, preferences, device_extensions, queue_flags,
        this->surface_, requested_global_priority_extension);

    this->physical_device_ = {physical_devices[selected_indices.first]};
    this->queue_family_index_ = selected_indices.second;
  }

  // create device
  {
    const std::vector<float> priority{1.0f};
    vk::DeviceQueueCreateInfo queue_create_info{
        vk::DeviceQueueCreateFlags{}, this->queue_family_index_, priority};
    vk::DeviceQueueGlobalPriorityCreateInfoKHR global_priority{
        vk::QueueGlobalPriorityKHR::eRealtime};

    // we a higher global priority was requested, set the queue's global
    // priority to the maximum priority available
    if (requested_global_priority_extension) {
      // VkPhysicalDeviceGlobalPriorityQueryFeatures is one of the odder parts
      // of Vulkan because VK_KHR_global_priority is a device extension but
      // querying the available priorities must be done before creating the
      // device (and thus before enabling the extension) because we need to
      // specify the queue's global priority on device creation but that's life
      // and sometimes you just have to roll with it
      const auto global_priority_properties =
          physical_device()
              .getQueueFamilyProperties2<vk::StructureChain<
                  vk::QueueFamilyProperties2,
                  vk::QueueFamilyGlobalPriorityPropertiesKHR>>()
                  [this->queue_family_index_]
              .get<vk::QueueFamilyGlobalPriorityPropertiesKHR>();
      global_priority.globalPriority =
          global_priority_properties
              .priorities[global_priority_properties.priorityCount - 1];
      queue_create_info.setPNext(&global_priority);
    }

    // device_next will contain the features, the app wants to enable
    // we don't check if they are available here, the app can check in the
    // physical device selection lambda itself
    this->device_ = {
        physical_device(),
        {{}, queue_create_info, {}, device_extensions, {}, device_next}};

    this->queue_ = device().getQueue(this->queue_family_index_, 0);

    for (const auto ext : device_extensions) {
      enabled_device_extensions.insert(std::string(ext));
    }

    std::cout << "vkutils::Context: Created context\n";
    std::cout << "\tenabled instance layers:\n";
    for (const auto &layer : layers) {
      std::cout << "\t\t" << layer << "\n";
    }
    std::cout << "\tenabled instance extensions:\n";
    for (const auto &extension : instance_extensions) {
      std::cout << "\t\t" << extension << "\n";
    }
    std::cout << "\n\tselected physical device: "
              << physical_device().getProperties().deviceName << "\n";
    std::cout << "\n\tenabled device extensions:\n";
    for (const auto &extension : device_extensions) {
      std::cout << "\t\t" << extension << "\n";
    }
    std::cout << "\n\tglobal queue priority: ";
    if (requested_global_priority_extension) {
      switch (global_priority.globalPriority) {
      case vk::QueueGlobalPriorityKHR::eLow: {
        std::cout << "VK_QUEUE_GLOBAL_PRIORITY_LOW";
        break;
      }
      case vk::QueueGlobalPriorityKHR::eMedium: {
        std::cout << "VK_QUEUE_GLOBAL_PRIORITY_MEDIUM";
        break;
      }
      case vk::QueueGlobalPriorityKHR::eHigh: {
        std::cout << "VK_QUEUE_GLOBAL_PRIORITY_HIGH";
        break;
      }
      case vk::QueueGlobalPriorityKHR::eRealtime: {
        std::cout << "VK_QUEUE_GLOBAL_PRIORITY_REALTIME";
        break;
      }
      default: {
        std::cout << static_cast<uint64_t>(global_priority.globalPriority);
        break;
      }
      }
    } else {
      std::cout << "default";
    }
    std::cout << "\n";
  }
}

std::optional<uint32_t> vkutils::Context::find_memory_type_index(
    const vk::MemoryRequirements &requirements,
    const vk::MemoryPropertyFlags properties) const {
  const auto memory_properties = physical_device().getMemoryProperties();
  for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
    const bool supported = requirements.memoryTypeBits & (1u << i);
    const bool matches = (memory_properties.memoryTypes[i].propertyFlags &
                          properties) == properties;
    if (supported && matches) {
      return i;
    }
  }
  return std::nullopt;
}

template <typename T>
static vkutils::DeviceMemory
allocate_memory(const vkutils::Context &context, const T &resource,
                const vk::MemoryPropertyFlags memory_properties,
                [[maybe_unused]] bool request_device_address = false) {
  static_assert(std::is_same_v<vk::raii::Buffer, T> ||
                std::is_same_v<vk::raii::Image, T>);
  const auto requirements = resource.getMemoryRequirements();
  vk::MemoryPropertyFlags actual_memory_properties = memory_properties;
  auto memory_type_index =
      context.find_memory_type_index(requirements, actual_memory_properties);

  // if host-cached and/or host-coherent properties were requested, try to find
  // another suitable memory type without them
  if (!memory_type_index &&
      (memory_properties & vk::MemoryPropertyFlagBits::eHostCoherent)) {
    actual_memory_properties &= ~vk::MemoryPropertyFlagBits::eHostCoherent;
    memory_type_index =
        context.find_memory_type_index(requirements, actual_memory_properties);
  }
  if (!memory_type_index &&
      (memory_properties & vk::MemoryPropertyFlagBits::eHostCached)) {
    actual_memory_properties &= ~vk::MemoryPropertyFlagBits::eHostCached;
    memory_type_index =
        context.find_memory_type_index(requirements, actual_memory_properties);
  }

  if (!memory_type_index.has_value()) {
    throw std::runtime_error("Failed to find memory type index for resource");
  }
  if constexpr (std::is_same_v<vk::raii::Buffer, T>) {
    constexpr vk::MemoryAllocateFlagsInfo allocate_flags{
        vk::MemoryAllocateFlagBits::eDeviceAddress};
    return {vk::raii::DeviceMemory{
                context.device(),
                vk::MemoryAllocateInfo{
                    requirements.size, memory_type_index.value(),
                    request_device_address ? &allocate_flags : nullptr}},
            actual_memory_properties};
  } else {
    return {vk::raii::DeviceMemory{
                context.device(),
                vk::MemoryAllocateInfo{
                    requirements.size, memory_type_index.value(), {}}},
            actual_memory_properties};
  }
}

vkutils::Buffer::Buffer(std::shared_ptr<Context> context,
                        const vk::DeviceSize size,
                        const vk::BufferUsageFlags usage,
                        const vk::MemoryPropertyFlags memory_properties)
    : DeviceResource{context},
      buffer_{context_->device(), vk::BufferCreateInfo{{}, size, usage}},
      usage_{usage}, size_{size} {
  device_memory = allocate_memory(
      *context, buffer_, memory_properties,
      static_cast<bool>(usage_ &
                        vk::BufferUsageFlagBits::eShaderDeviceAddress));
  buffer_.bindMemory(*device_memory.device_memory, 0);
  if (usage_ & vk::BufferUsageFlagBits::eShaderDeviceAddress) {
    device_address = context_->device().getBufferAddress({*buffer_});
  }
}

void *vkutils::Buffer::map(vk::DeviceSize size) const {
  if (size > size_) {
    throw std::runtime_error(
        "failed to map buffer: map size exceeds buffer size");
  }

  if (!context_->has_device_extension(vk::KHRMapMemory2ExtensionName)) {
    throw std::runtime_error(
        "failed to read buffer: VK_KHR_map_memory_2 not enabled");
  }

  const auto map_info = vk::MemoryMapInfoKHR{}
                            .setMemory(*device_memory.device_memory)
                            .setOffset(0)
                            .setSize(size);
  return context_->device().mapMemory2KHR(map_info);
}

void vkutils::Buffer::unmap() const {
  const auto unmap_info =
      vk::MemoryUnmapInfoKHR{}.setMemory(*device_memory.device_memory);
  context_->device().unmapMemory2KHR(unmap_info);
}

vkutils::Image::Image(std::shared_ptr<Context> context, vk::Format format,
                      const vk::Extent2D &extent, vk::ImageUsageFlags usage,
                      vk::SampleCountFlagBits sample_count)
    : DeviceResource{context}, image_{context_->device(),
                                      vk::ImageCreateInfo{
                                          {},
                                          vk::ImageType::e2D,
                                          format,
                                          vk::Extent3D{extent, 1},
                                          1,
                                          1,
                                          sample_count,
                                          vk::ImageTiling::eOptimal,
                                          usage,
                                          vk::SharingMode::eExclusive,
                                          {},
                                          vk::ImageLayout::eUndefined,
                                      }},
      format_{format}, extent_{extent} {
  device_memory = allocate_memory(*context, image_, {});
  image_.bindMemory(*device_memory.device_memory, 0);
}

vkutils::Swapchain::Swapchain(std::shared_ptr<Context> context,
                              const vk::Extent2D &extent, size_t length,
                              vk::PresentModeKHR mode)
    : DeviceResource{context}, semaphore_pool{context}, fence_pool{context},
      command_pool{context_->device(),
                   {vk::CommandPoolCreateFlagBits::eTransient,
                    context_->queue_family_index()}},
      swapchain{VK_NULL_HANDLE} {
  if (!*context_->surface()) {
    throw std::runtime_error("Context has no surface");
  }

  // check if all extensions the swapchain implementation requires are enabled
  // technically, we should also check for all necessary features to be enabled
  // but we don't store them in the context at the moment
  std::vector<const char *> required_extensions{
      vk::KHRSwapchainExtensionName, vk::KHRDynamicRenderingExtensionName,
      vk::KHRSynchronization2ExtensionName};
  std::vector<const char *> missing_extensions;
  std::copy_if(required_extensions.cbegin(), required_extensions.cend(),
               std::back_inserter(missing_extensions),
               [&context](const char *req) {
                 return !context->has_device_extension(req);
               });
  if (!missing_extensions.empty()) {
    throw std::runtime_error(make_missing_error_message(
        "Required device extensions not enabled:", missing_extensions));
  }

  // set up base create info - the rest is set on (re-)build of the swapchain
  // from surface capabilities
  create_info = vk::SwapchainCreateInfoKHR{}
                    .setSurface(context_->surface())
                    .setMinImageCount(static_cast<uint32_t>(length))
                    .setImageArrayLayers(1u)
                    .setImageUsage(vk::ImageUsageFlagBits::eColorAttachment)
                    .setPresentMode(mode);

  rebuild(extent);
}

void vkutils::Swapchain::rebuild(const vk::Extent2D &extent) {
  const auto capabilities =
      context_->physical_device().getSurfaceCapabilitiesKHR(
          context_->surface());
  const auto formats =
      context_->physical_device().getSurfaceFormatsKHR(context_->surface());

  uint32_t min_image_count =
      std::max(create_info.minImageCount, capabilities.minImageCount);
  if (capabilities.maxImageCount) {
    min_image_count = std::min(min_image_count, capabilities.maxImageCount);
  }

  create_info.minImageCount = min_image_count;
  create_info.imageFormat = formats[0].format;
  create_info.imageColorSpace = formats[0].colorSpace;
  create_info.imageExtent = extent;
  create_info.oldSwapchain = *swapchain;

  swapchain = vk::raii::SwapchainKHR{context_->device(), create_info};

  // (re-)create swapchain images
  images.clear();
  for (const auto &image : swapchain.getImages()) {
    images.emplace_back(
        image,
        vk::raii::ImageView{
            context_->device(),
            vk::ImageViewCreateInfo{
                {},
                image,
                vk::ImageViewType::e2D,
                create_info.imageFormat,
                {},
                {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        },
        vk::raii::Semaphore{context_->device(), vk::SemaphoreCreateInfo{}});
  }

  frames.clear();
}

std::pair<bool, vkutils::Swapchain::Frame> vkutils::Swapchain::acquire() {
  // try to acquire the next swapchain image
  auto image_available = semaphore_pool.acquire();

  vk::Result result;
  uint32_t image_index;
  std::tie(result, image_index) =
      swapchain.acquireNextImage(UINT64_MAX, *image_available);

  // allocate a new command buffer
  vk::raii::CommandBuffer command_buffer = std::move(vk::raii::CommandBuffers{
      context_->device(),
      {command_pool, vk::CommandBufferLevel::ePrimary, 1}}[0]);

  command_buffer.begin({});

  // transition swapchain image to color attachment optimal
  vk::ImageMemoryBarrier2 barrier{
      vk::PipelineStageFlagBits2::eAllCommands,
      {},
      vk::PipelineStageFlagBits2::eColorAttachmentOutput,
      vk::AccessFlagBits2::eColorAttachmentWrite,
      vk::ImageLayout::eUndefined,
      vk::ImageLayout::eColorAttachmentOptimal,
      VK_QUEUE_FAMILY_IGNORED,
      VK_QUEUE_FAMILY_IGNORED,
      images[image_index].image,
      {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
  vk::DependencyInfo dependency =
      vk::DependencyInfo{}.setImageMemoryBarriers(barrier);
  command_buffer.pipelineBarrier2(dependency);

  // create a new frame
  return std::make_pair<bool, Frame>(
      // return whether the swapchain is in suboptimal state for the surface
      result != vk::Result::eSuccess, {
                                          image_index,
                                          std::move(command_buffer),
                                          std::move(image_available),
                                          fence_pool.acquire(),
                                      });
}

bool vkutils::Swapchain::submit(Frame frame) {
  // transition the frame's swapchain image from color attachment optimal to
  // present src
  vk::ImageMemoryBarrier2 barrier{
      vk::PipelineStageFlagBits2::eColorAttachmentOutput,
      vk::AccessFlagBits2::eColorAttachmentWrite,
      vk::PipelineStageFlagBits2::eNone,
      vk::AccessFlagBits2::eNone,
      vk::ImageLayout::eColorAttachmentOptimal,
      vk::ImageLayout::ePresentSrcKHR,
      VK_QUEUE_FAMILY_IGNORED,
      VK_QUEUE_FAMILY_IGNORED,
      images[frame.image_index].image,
      {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
  vk::DependencyInfo dependency =
      vk::DependencyInfo{}.setImageMemoryBarriers(barrier);
  frame.command_buffer.pipelineBarrier2(dependency);

  frame.command_buffer.end();

  // submit the frame's command buffer
  constexpr vk::PipelineStageFlags wait_stage =
      vk::PipelineStageFlagBits::eColorAttachmentOutput;
  context_->queue().submit(
      vk::SubmitInfo{*frame.image_available, wait_stage, *frame.command_buffer,
                     *images[frame.image_index].render_finished},
      *frame.commands_finished);

  // present the frame's swapchain image to the surface
  const vk::Result result =
      context_->queue().presentKHR({*images[frame.image_index].render_finished,
                                    *swapchain,
                                    frame.image_index,
                                    {}});

  // keep the frame's resources alive until the frame's commands are done
  frames.emplace_back(std::move(frame));

  // return whether the swapchain is in suboptimal state for the surface
  return result != vk::Result::eSuccess;
}

void vkutils::Swapchain::handle_finished_frames() {
  // check previously submitted frames and recycle their resources if they are
  // no longer needed
  while (!frames.empty() &&
         frames.front().commands_finished.getStatus() == vk::Result::eSuccess) {
    semaphore_pool.release(std::move(frames.front().image_available));
    context_->device().resetFences(*frames.front().commands_finished);
    fence_pool.release(std::move(frames.front().commands_finished));
    frames.pop_front();
  }
}

bool vkutils::Swapchain::render_next_frame(
    const CommandRecorder &command_recorder) {
  try {
    auto acquire_result = acquire();
    command_recorder(images[acquire_result.second.image_index].view,
                     acquire_result.second.command_buffer);
    const bool is_suboptimal =
        submit(std::move(acquire_result.second)) || acquire_result.first;
    handle_finished_frames();
    return is_suboptimal;
  } catch (vk::OutOfDateKHRError &e) {
    // we only handle the case where the swapchain is no longer compatible with
    // the surface and the caller needs to recreate the swapchain
    return true;
  }
}
