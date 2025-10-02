/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include <array>
#include <cassert>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <tuple>

#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "argparse/argparse.hpp"

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
#include "perfetto.h"
#endif

#ifdef VKPREEMPT_USE_NATIVE_WINDOW
#ifndef VKPREEMPT_ENABLE_SURFACE
#error                                                                         \
    "VKPREEMPT_USE_NATIVE_WINDOW enabled but VKPREEMPT_ENABLE_SURFACE is not set"
#endif
#define GLFW_INCLUDE_VULKAN
#include "GLFW/glfw3.h"
#endif

#include "run.hpp"
#include "vulkan-utils.hpp"

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
PERFETTO_DEFINE_CATEGORIES(
    perfetto::Category("rendering").SetDescription("Rendering events"));
PERFETTO_TRACK_EVENT_STATIC_STORAGE();
#endif

// vertex shader code - compiled from ./shaders/workload.vert
const uint32_t vertex_spirv[] = {
#include "workload.vert.inl"
};

// fragment shader code - compiled from ./shaders/workload.frag
const uint32_t fragment_spirv[] = {
#include "workload.frag.inl"
};

// compute shader code - compiled from ./shaders/workload.comp
const uint32_t compute_spirv[] = {
#include "workload.comp.inl"
};

class PreemptionSample {
public:
  explicit PreemptionSample(const std::string &name) : label(name) {}
  virtual bool run([[maybe_unused]] std::chrono::duration<double> delta) {
    std::cout << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::system_clock::now().time_since_epoch())
                     .count()
              << std::endl;
    return false;
  }

  virtual ~PreemptionSample() {
    if (frame_duration_samples.size() > 100) {
      std::cout << std::fixed << std::setprecision(4)
                << "Average frame duration (" << label << "): "
                << std::accumulate(frame_duration_samples.cbegin() + 25,
                                   frame_duration_samples.cend() - 10, 1.0f) /
                       static_cast<float>(frame_duration_samples.size())
                << " ms\n";
    }
  }

protected:
  // device timestamps are in ticks and need to be converted to nanoseconds
  // first
  uint64_t device_ticks_to_nanoseconds(uint64_t timestamp) {
    return static_cast<uint64_t>(static_cast<double>(timestamp) *
                                 static_cast<double>(timestamp_period));
  }

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
  void emit_gpu_execution_perfetto_events(const std::string &event_label,
                                          uint64_t begin, uint64_t end) {
    //  emit timestamps as Perfetto trace events
    perfetto::NamedTrack track{"Command buffer (GPU)"};

    // compute the offset between the device and the system's monotonic clock
    // from two calibrated timestamps
    const auto idle_timestamps = context->device().getCalibratedTimestampsKHR({
        {vk::TimeDomainKHR::eDevice},
        {vk::TimeDomainKHR::eClockMonotonic},
    });
    const auto clock_offset =
        idle_timestamps.first[1] -
        device_ticks_to_nanoseconds(idle_timestamps.first[0]);

    // convert the GPU timestamps from the device domain to the system's
    // monotonic clock
    const auto begin_timestamp =
        device_ticks_to_nanoseconds(begin) + clock_offset;
    const auto end_timestamp = device_ticks_to_nanoseconds(end) + clock_offset;

    // emit Perfetto events using the converted timestamps to align them with
    // other events in the trace
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{event_label + " (" + label + ")"},
                      track, begin_timestamp);
    TRACE_EVENT_END("rendering", track, end_timestamp);
  }
#endif

  void read_gpu_timestamps() {
    // read back timestamp query pool results
    const auto timestamp_result = timestamp_pool.getResults<uint64_t>(
        0, 2, 2 * sizeof(uint64_t), sizeof(uint64_t),
        vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);

    switch (timestamp_result.first) {
    case vk::Result::eSuccess: {
      frame_duration_samples.push_back(
          std::chrono::duration_cast<std::chrono::duration<float, std::milli>>(
              std::chrono::nanoseconds(device_ticks_to_nanoseconds(
                  timestamp_result.second[1] - timestamp_result.second[0])))
              .count());

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
      emit_gpu_execution_perfetto_events("command buffer",
                                         timestamp_result.second[0],
                                         timestamp_result.second[1]);
#endif
      break;
    }
    case vk::Result::eNotReady:
      std::cout << "query results not ready\n";
      break;
    default:
      assert(false);
    }
  }

  std::shared_ptr<vkutils::Context> context;
  const vkutils::Context::PhysicalDevicePreferenceSorter
      physical_device_preference_sorter{
          [](const vk::raii::PhysicalDevices &devices) -> std::vector<size_t> {
            std::vector<size_t> preferences{devices.size()};
            std::iota(preferences.begin(), preferences.end(), 0);

            // sort the available devices based on their support for timestamp
            // queries
            std::sort(preferences.begin(), preferences.end(),
                      [&devices](size_t a, size_t b) {
                        const auto limits_a = devices[a].getProperties().limits;
                        const auto limits_b = devices[b].getProperties().limits;
                        if (limits_a.timestampPeriod <= 0.0f ||
                            !limits_a.timestampComputeAndGraphics) {
                          return false;
                        } else if (limits_b.timestampPeriod <= 0.0f ||
                                   !limits_b.timestampComputeAndGraphics) {
                          return true;
                        } else {
                          return a < b;
                        }
                      });

            return preferences;
          }};
  std::string label{"sample"};
  vk::raii::PipelineLayout pipeline_layout{VK_NULL_HANDLE};
  vk::raii::Pipeline pipeline{VK_NULL_HANDLE};

  vk::raii::QueryPool timestamp_pool{VK_NULL_HANDLE};
  float timestamp_period;
  std::vector<float> frame_duration_samples{};
};

/**
 * A sample to run graphics work.
 *
 * The graphics work can be scaled on three orthogonal dimensions:
 *  1) Vertex shader invocations
 *     The sample renders a full-screen grid of n x n cells. The number of
 *     vertex shader invocations is increased by increasing the number of cells
 *     per row n.
 *  2) Fragment shader invocations
 *     The number of fragment shader invocations is controlled by the output
 *     resolution.
 *  3) Fragment shader load
 *     Each fragment shader invocation computes m octaves of noise. To increase
 *     the workload, increase the number of octaves.
 */
class GraphicsSample : public PreemptionSample {
public:
  GraphicsSample(const std::string &name = "graphics",
                 vk::Extent2D window_size = {800, 600},
                 uint32_t vertex_grid_cell_count = 16,
                 uint32_t fragment_loop_count = 1,
                 bool high_priority_queue = false)
      : PreemptionSample(name), cell_count(vertex_grid_cell_count),
        loop_count(fragment_loop_count) {
    // context setup
    {
      // enable features necessary for dynamic rendering
      vk::PhysicalDeviceDynamicRenderingFeatures dynamic_rendering_features{
          true};

      // collect device extensions
      std::vector<const char *> device_extensions = {
          // to enable dynamic rendering (no longer required from Vulkan 1.3)
          vk::KHRDynamicRenderingExtensionName};
      if (high_priority_queue) {
        device_extensions.push_back(
            // to set a system-wide scope queue priority
            vk::KHRGlobalPriorityExtensionName);
      }

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
      device_extensions.push_back(
          // to get calibrated timestamps from different time domains
          // (we'll use that to align command buffer execution times with other
          // events in Perfetto traces)
          vk::KHRCalibratedTimestampsExtensionName);
#endif

#ifdef VKPREEMPT_ENABLE_SURFACE
      device_extensions.push_back(
          // to create a swapchain
          vk::KHRSwapchainExtensionName);
      device_extensions.push_back(
          // to transition swapchain images during rendering
          vk::KHRSynchronization2ExtensionName);

      // collect instance extensions
      std::vector<const char *> instance_extensions = {
          // to render into a surface
          vk::KHRSurfaceExtensionName};

#ifdef VKPREEMPT_USE_NATIVE_WINDOW
      // initialize glfw
      if (!glfwInit()) {
        throw std::runtime_error("failed to initialize glfw");
      }

      if (!glfwVulkanSupported()) {
        throw std::runtime_error("glfw reports missing Vulkan support");
      }

      // we just need a window and we want it to have a static size
      glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
      glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);

      window = glfwCreateWindow(window_size.width, window_size.height,
                                "vkpreempt - graphics", NULL, NULL);
      if (!window) {
        throw std::runtime_error("failed to create window");
      }

      // glfw needs some instance extensions to be enabled - collect them
      // and submit them with the context creation
      uint32_t glfw_extensions_count;
      const char **glfw_extensions =
          glfwGetRequiredInstanceExtensions(&glfw_extensions_count);
      for (size_t i = 0; i < glfw_extensions_count; ++i) {
        // add whatever instance extensions are requierd by glfw
        instance_extensions.push_back(glfw_extensions[i]);
      }

      // if rendering into a window is enabled, we construct a surface from a
      // window
      const std::optional<vkutils::Context::SurfaceConstructor>
          surface_constructor =
              [&](const vk::raii::Instance &instance) -> vk::raii::SurfaceKHR {
        VkSurfaceKHR surface;
        if (glfwCreateWindowSurface(*instance, window, nullptr, &surface) !=
            VK_SUCCESS) {
          throw std::runtime_error("failed to create surface");
        }
        return vk::raii::SurfaceKHR{instance, surface};
      };
#else
      instance_extensions.push_back(
          // to create headless surface
          vk::EXTHeadlessSurfaceExtensionName);

      // by default, we render into a headless surface provided by the headless
      // surface extension
      const std::optional<vkutils::Context::SurfaceConstructor>
          surface_constructor =
              [](const vk::raii::Instance &instance) -> vk::raii::SurfaceKHR {
        return vk::raii::SurfaceKHR{instance,
                                    vk::HeadlessSurfaceCreateInfoEXT {}};
      };
#endif // VKPREEMPT_USE_NATIVE_WINDOW

      // enable features required for dynamic rendering using swapchains
      vk::PhysicalDeviceSynchronization2Features synchronization_2_features{
          true, &dynamic_rendering_features};
      vk::PhysicalDeviceFeatures2 physical_device_features2{
          {}, &synchronization_2_features};

      context = std::make_shared<vkutils::Context>(
          label, vk::ApiVersion12, std::vector<const char *>{},
          instance_extensions, device_extensions,
          physical_device_preference_sorter, surface_constructor,
          static_cast<void *>(&physical_device_features2));
#else
      // enable features required for dynamic rendering
      vk::PhysicalDeviceFeatures2 physical_device_features2{
          {}, &dynamic_rendering_features};

      context = std::make_shared<vkutils::Context>(
          label, vk::ApiVersion12, std::vector<const char *>{},
          std::vector<const char *>{}, device_extensions,
          physical_device_preference_sorter,
          static_cast<void *>(&physical_device_features2));
#endif // VKPREEMPT_ENABLE_SURFACE
    }

    // we only create a single pool here because we only have a single
    // submission at a time anyway
    // with multiple frames in flight, we would need one per frame
    timestamp_pool = {context->device(), {{}, vk::QueryType::eTimestamp, 2}};
    timestamp_period =
        context->physical_device().getProperties().limits.timestampPeriod;

#ifdef VKPREEMPT_ENABLE_SURFACE
    swapchain = std::make_unique<vkutils::Swapchain>(context, window_size);
#else
    // without a swapchain, we need to create our own render target
    // we only create a single one because we always wait for the queue to
    // be idle between submits anyway

    // command pool setup
    command_pool = {context->device(),
                    {vk::CommandPoolCreateFlagBits::eTransient,
                     context->queue_family_index()}};

    // render target setup
    {
      render_target.image = std::make_unique<vkutils::Image>(
          context, vk::Format::eR8G8B8A8Unorm, window_size,
          vk::ImageUsageFlagBits::eColorAttachment);
      render_target.view = vk::raii::ImageView{
          context->device(),
          vk::ImageViewCreateInfo{
              {},
              render_target.image->image(),
              vk::ImageViewType::e2D,
              render_target.image->format(),
              {},
              {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}};

      // transition render target to color attachment optimal

      // allocate new command buffer
      vk::raii::CommandBuffer command_buffer =
          std::move(vk::raii::CommandBuffers{
              context->device(),
              {command_pool, vk::CommandBufferLevel::ePrimary, 1}}[0]);

      command_buffer.begin({});

      // record layout transition
      vk::ImageMemoryBarrier barrier{
          {},
          vk::AccessFlagBits::eColorAttachmentWrite,
          vk::ImageLayout::eUndefined,
          vk::ImageLayout::eColorAttachmentOptimal,
          context->queue_family_index(),
          context->queue_family_index(),
          render_target.image->image(),
          {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
      command_buffer.pipelineBarrier(
          vk::PipelineStageFlagBits::eTopOfPipe,
          vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, nullptr,
          nullptr, barrier);

      command_buffer.end();

      // submit layout transition
      context->queue().submit(vk::SubmitInfo{{}, {}, *command_buffer, {}});

      // wait for the queue to be idle before letting the command buffer go out
      // of scope
      context->queue().waitIdle();
    }
#endif // VKPREEMPT_ENABLE_SURFACE

    // pipeline setup
    {
      // we use push constants instead of uniform buffers to avoid the need for
      // descriptor sets, set layouts and pools
      const vk::PushConstantRange pc_ranges{
          vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
          0, sizeof(PushConstants)};
      pipeline_layout = vk::raii::PipelineLayout(
          context->device(), vk::PipelineLayoutCreateInfo{{}, {}, pc_ranges});

      // set up shader modules
      const vk::raii::ShaderModule vertex_shader{context->device(),
                                                 {{}, vertex_spirv}};
      const vk::raii::ShaderModule fragment_shader{context->device(),
                                                   {{}, fragment_spirv}};
      const std::array<vk::PipelineShaderStageCreateInfo, 2> shader_stages = {
          vk::PipelineShaderStageCreateInfo{
              {}, vk::ShaderStageFlagBits::eVertex, *vertex_shader, "main"},
          vk::PipelineShaderStageCreateInfo{{},
                                            vk::ShaderStageFlagBits::eFragment,
                                            *fragment_shader,
                                            "main"}};

      // we'll render a triangle strip
      const vk::PipelineInputAssemblyStateCreateInfo assembly{
          {}, vk::PrimitiveTopology::eTriangleStrip};

      // we'll set the viewport and scissor states dynamically during rendering
      const vk::PipelineViewportStateCreateInfo viewport{{}, 1, {}, 1, {}};

      const auto rasterization = vk::PipelineRasterizationStateCreateInfo{}
                                     .setPolygonMode(vk::PolygonMode::eFill)
                                     // we don't care about culling since our
                                     // geometry is screen-aligned
                                     .setCullMode(vk::CullModeFlagBits::eNone)
                                     .setLineWidth(1);

      const vk::PipelineMultisampleStateCreateInfo multisample{
          {}, vk::SampleCountFlagBits::e1};

      const vk::PipelineDepthStencilStateCreateInfo depth_stencil{};

      // we don't require any blending
      const vk::PipelineColorBlendAttachmentState color_blend_attachment{
          false,
          vk::BlendFactor::eZero,
          vk::BlendFactor::eZero,
          vk::BlendOp::eAdd,
          vk::BlendFactor::eZero,
          vk::BlendFactor::eZero,
          vk::BlendOp::eAdd,
          {vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
           vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA}};
      const vk::PipelineColorBlendStateCreateInfo color_blend{
          {},
          false,
          vk::LogicOp::eNoOp,
          color_blend_attachment,
          {{1.0f, 1.0f, 1.0f, 1.0f}}};

      // we'll set the viewport and scissor state dynamically
      const std::array<vk::DynamicState, 2> dynamic = {
          vk::DynamicState::eViewport, vk::DynamicState::eScissor};
      const vk::PipelineDynamicStateCreateInfo dynamic_info{{}, dynamic};

      // we'll compute vertex data from the vertex index in the shader so this
      // can be empty
      const vk::PipelineVertexInputStateCreateInfo vertex_input{};

#ifdef VKPREEMPT_ENABLE_SURFACE
      const auto format = swapchain->format();
#else
      const auto format = render_target.image->format();
#endif
      const auto rendering = vk::PipelineRenderingCreateInfo{{}, 1, &format};
      const auto create_info = vk::GraphicsPipelineCreateInfo{{},
                                                              shader_stages,
                                                              &vertex_input,
                                                              &assembly,
                                                              {},
                                                              &viewport,
                                                              &rasterization,
                                                              &multisample,
                                                              &depth_stencil,
                                                              &color_blend,
                                                              &dynamic_info,
                                                              *pipeline_layout}
                                   .setPNext(&rendering);
      pipeline = vk::raii::Pipeline(context->device(), nullptr, create_info);
    }
  }

#ifdef VKPREEMPT_USE_NATIVE_WINDOW
  ~GraphicsSample() {
    if (window) {
      glfwDestroyWindow(window);
    }
    glfwTerminate();
  }
#endif

  [[nodiscard]] bool run(std::chrono::duration<double> delta) final {
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    // we'll emit host command recording + submission and execution events on
    // separate Perfetto tracks
    perfetto::NamedTrack track{"Command buffer (host)"};
#endif

    static float time = 0.0f;
    time += static_cast<float>(delta.count());

    static const auto render = [&](const vk::raii::ImageView &view,
                                   const vk::raii::CommandBuffer
                                       &command_buffer) {
      // query pools need to be reset before use
      command_buffer.resetQueryPool(*timestamp_pool, 0, 2);

      // record a timestamp at the beginning of the command buffer
      command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe,
                                    *timestamp_pool, 0);

#ifdef VKPREEMPT_ENABLE_SURFACE
      const auto extent = swapchain->extent();
#else
      const auto extent = render_target.image->extent();
#endif

      // begin rendering into the current swapchain image / render target
      vk::RenderingAttachmentInfo attachment_info{
          *view, vk::ImageLayout::eColorAttachmentOptimal};
      attachment_info.clearValue.color = {0.0f, 0.0f, 0.0f, 1.0f};
      attachment_info.loadOp = vk::AttachmentLoadOp::eClear;
      attachment_info.storeOp = vk::AttachmentStoreOp::eStore;
      command_buffer.beginRendering(
          {{}, {{}, extent}, 1, 0, 1, &attachment_info});

      command_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);

      command_buffer.setViewport(0, {{0, 0, static_cast<float>(extent.width),
                                      static_cast<float>(extent.height)}});
      command_buffer.setScissor(0, {{{0, 0}, extent}});

      // update push constants
      PushConstants push_constants{
          cell_count,
          loop_count,
          time,
          static_cast<float>(extent.width),
          static_cast<float>(extent.height),
      };
      command_buffer.pushConstants<PushConstants>(
          *pipeline_layout,
          vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
          0, push_constants);

      // we draw a single triangle strip forming a full-screen square grid by
      // stitching toghether rows of (#cells + 1) * 2 vertices in a zig-zag
      // pattern:
      //
      //      +---+---+---+
      //      |\  |\  |\  |
      //      | \ | \ | \ |
      //      |  \|  \|  \|
      //      +---+---+---+
      //      |  /|  /|  /|
      //      | / | / | / |
      //      |/  |/  |/  |
      //      1---3---5--7/8 <- the last vertex of each row is repeated to emit
      //      |\  |\  |\  |     degenerate triangles in a continuous strip
      //      | \ | \ | \ |
      //      |  \|  \|  \|
      //      0---2---4---6
      //
      // this allows us to scale the number of vertex shader invocations and
      // tiler work independently of the number of fragment shader invocations
      // which depends only on the output resolution
      const uint32_t column_count = cell_count + 1;
      const uint32_t vertices_per_row = column_count * 2;
      command_buffer.draw(vertices_per_row * column_count, 1, 0, 0);

      command_buffer.endRendering();

      // record a timestamp at the end of the command buffer
      command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                    *timestamp_pool, 1);
    };

#ifdef VKPREEMPT_ENABLE_SURFACE
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{"record+submit (" + label + ")"},
                      track);
#endif

    const bool rebuild_swapchain = swapchain->render_next_frame(render);

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_END("rendering", track);
#endif

    // if the swapchain is in suboptimal state, rebuild it
    if (rebuild_swapchain) {
      context->queue().waitIdle();
      swapchain->rebuild(swapchain->extent());
    }

#else // VKPREEMPT_ENABLE_SURFACE
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{"record (" + label + ")"}, track);
#endif
    // allocate new command buffer
    // since we just wait for the queue to be idle, we can safely let the buffer
    // go out of scope at the end of the function
    vk::raii::CommandBuffer command_buffer = std::move(vk::raii::CommandBuffers{
        context->device(),
        {command_pool, vk::CommandBufferLevel::ePrimary, 1}}[0]);

    command_buffer.begin({});

    render(render_target.view, command_buffer);

    command_buffer.end();

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_END("rendering", track);
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{"submit (" + label + ")"}, track);
#endif

    context->queue().submit(vk::SubmitInfo{{}, {}, *command_buffer, {}});

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_END("rendering", track);
#endif
#endif // VKPREEMPT_ENABLE_SURFACE

    // we only want overlapping workloads of different processes, so we make
    // sure each process only has one pending GPU workload at a time
    context->queue().waitIdle();

    // read back timestamps and emit as Perfetto trace events
    read_gpu_timestamps();

#ifdef VKPREEMPT_USE_NATIVE_WINDOW
    glfwPollEvents();
    return glfwWindowShouldClose(window);
#else
    return false;
#endif
  }

private:
  struct PushConstants {
    uint32_t cell_count;
    uint32_t loop_count;
    float time;
    float width;
    float height;
  };

  const uint32_t cell_count;
  const uint32_t loop_count;

#ifdef VKPREEMPT_ENABLE_SURFACE
  std::unique_ptr<vkutils::Swapchain> swapchain;
#ifdef VKPREEMPT_USE_NATIVE_WINDOW
  GLFWwindow *window;
#endif
#else
  struct {
    std::unique_ptr<vkutils::Image> image;
    vk::raii::ImageView view{VK_NULL_HANDLE};
  } render_target;
  vk::raii::CommandPool command_pool{VK_NULL_HANDLE};
#endif // VKPREEMPT_ENABLE_SURFACE
};

/**
 * A sample to run compute work.
 *
 * The compute work can be scaled on two orthogonal dimensions:
 *  1) Compute shader load
 *     Each compute shader invocation computes m octaves of noise. To increase
 *     the workload, increase the number of octaves.
 *  2) Compute shader invocations
 *     The number of compute shader invocations is controlled by the element
 * count and the workgroup size.
 */
class ComputeSample : public PreemptionSample {
public:
  ComputeSample(const std::string &name = "compute",
                size_t element_count = 1024, size_t workgroup_size = 256,
                uint32_t iterations = 1, bool high_priority_queue = false)
      : PreemptionSample(name), workgroup_count{static_cast<uint32_t>(std::ceil(
                                    static_cast<double>(element_count) /
                                    static_cast<double>(workgroup_size)))},
        loop_count{iterations} {
    // context setup
    {
      std::vector<const char *> device_extensions{
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
          // to get timestamps within a shader invocations using
          // clockRealtime*EXT()
          vk::KHRShaderClockExtensionName,
          // to enable (un-)map memory2
          vk::KHRMapMemory2ExtensionName,
#endif
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
          // to get calibrated timestamps from different time domains
          // (we'll use that to align command buffer execution times with other
          // events in Perfetto traces)
          vk::KHRCalibratedTimestampsExtensionName
#endif
      };

      if (high_priority_queue) {
        device_extensions.push_back(
            // to set a system-wide scope queue priority
            vk::KHRGlobalPriorityExtensionName);
      }

      // enable features required for buffer pointers
      auto vulkan_11_features = vk::PhysicalDeviceVulkan11Features{}
                                    .setVariablePointers(true)
                                    .setVariablePointersStorageBuffer(true);
      auto vulkan_12_features = vk::PhysicalDeviceVulkan12Features{}
                                    .setBufferDeviceAddress(true)
                                    .setPNext(&vulkan_11_features);
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
      // to access the shader clock functions, we also need to enable the
      // respective feature
      auto shader_clock_features = vk::PhysicalDeviceShaderClockFeaturesKHR{}
                                       .setPNext(&vulkan_12_features)
                                       .setShaderDeviceClock(true);
      vk::PhysicalDeviceFeatures2 physical_device_features2{
          {}, &shader_clock_features};
#else
      vk::PhysicalDeviceFeatures2 physical_device_features2{
          {}, &vulkan_12_features};
#endif
      // both device addresses and shader clock timestamps are 64-bit integers
      physical_device_features2.features.shaderInt64 = true;

      context = std::make_shared<vkutils::Context>(
          label, vk::ApiVersion12, std::vector<const char *>{},
          std::vector<const char *>{}, device_extensions,
          physical_device_preference_sorter, &physical_device_features2);
    }

    // we only create a single pool here because we only have a single
    // submission at a time anyway
    timestamp_pool = {context->device(), {{}, vk::QueryType::eTimestamp, 2}};
    timestamp_period =
        context->physical_device().getProperties().limits.timestampPeriod;

    // pipeline setup
    {
      // we use push constants to avoid the need for descriptor sets, set
      // layouts and pools
      const std::vector<vk::PushConstantRange> pc_ranges = {
          vk::PushConstantRange{vk::ShaderStageFlagBits::eCompute, 0,
                                sizeof(PushConstants)}};
      pipeline_layout =
          vk::raii::PipelineLayout(context->device(), {{}, {}, pc_ranges});

      // we pass the workgroup size as a specialization constant so we can have
      // it configurable
      const std::vector<vk::SpecializationMapEntry> entries{
          {0, 0, sizeof(int)}};
      const std::vector<int> data = {static_cast<int>(workgroup_size)};
      const vk::SpecializationInfo specialization_info{
          entries, vk::ArrayProxyNoTemporaries<const int>{data}};

      const vk::raii::ShaderModule shader{context->device(),
                                          {{}, compute_spirv}};
      const vk::PipelineShaderStageCreateInfo shader_stage{
          {},
          vk::ShaderStageFlagBits::eCompute,
          *shader,
          "main",
          &specialization_info};

      const vk::ComputePipelineCreateInfo create_info{
          {}, shader_stage, *pipeline_layout};
      pipeline = vk::raii::Pipeline(context->device(), nullptr, create_info);
    }

    // command pool setup
    command_pool = {context->device(),
                    {vk::CommandPoolCreateFlagBits::eTransient,
                     context->queue_family_index()}};

    // buffer setup
    // we'll use that buffer to store the compute shader's results
    buffer = std::make_unique<vkutils::Buffer>(
        context, element_count * sizeof(float),
        vk::BufferUsageFlagBits::eStorageBuffer |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        vk::MemoryPropertyFlagBits::eDeviceLocal);

#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
    // timestamps buffer setup
    // we'll use that buffer to store the compute shader's timestamps
    timestamps_buffer = std::make_unique<vkutils::Buffer>(
        context, sizeof(TimestampPair) * workgroup_count,
        vk::BufferUsageFlagBits::eStorageBuffer |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        vk::MemoryPropertyFlagBits::eDeviceLocal |
            // to be able to read back results from the buffer
            vk::MemoryPropertyFlagBits::eHostVisible |
            // to not have to flush device writes before reading
            vk::MemoryPropertyFlagBits::eHostCoherent |
            // to have faster read accesses
            vk::MemoryPropertyFlagBits::eHostCached);
#endif
  }

  [[nodiscard]] bool run(std::chrono::duration<double> delta) final {
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    // we'll emit command recording+submission and execution events on separate
    // Perfetto tracks
    perfetto::NamedTrack track{"Command buffer (host)"};
#endif

    static float time = 0.0f;
    time += static_cast<float>(delta.count());

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{"record (" + label + ")"}, track);
#endif

    // allocate new command buffer
    vk::raii::CommandBuffer command_buffer = std::move(vk::raii::CommandBuffers{
        context->device(),
        {command_pool, vk::CommandBufferLevel::ePrimary, 1}}[0]);

    command_buffer.begin({});

    // query pools need to be reset before use
    command_buffer.resetQueryPool(*timestamp_pool, 0, 2);
    command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe,
                                  *timestamp_pool, 0);

    command_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);

    PushConstants push_constants{
        buffer->address(),
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
        timestamps_buffer->address(),
#endif
        static_cast<uint32_t>(buffer->size() / sizeof(float)),
        loop_count,
        time,
    };
    command_buffer.pushConstants<PushConstants>(
        *pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, push_constants);

    command_buffer.dispatch(workgroup_count, 1, 1);

    command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                  *timestamp_pool, 1);

    command_buffer.end();

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_END("rendering", track);
    TRACE_EVENT_BEGIN("rendering",
                      perfetto::DynamicString{"submit (" + label + ")"}, track);
#endif

    context->queue().submit(vk::SubmitInfo{{}, {}, *command_buffer, {}});

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    TRACE_EVENT_END("rendering", track);
#endif

    context->queue().waitIdle();

    read_gpu_timestamps();

#if defined(VKPREEMPT_ENABLE_SHADER_CLOCK) &&                                  \
    defined(VKPREEMPT_ENABLE_PERFETTO_TRACES)
    // read back timestamps we got from the shader
    const auto shader_timestamps =
        timestamps_buffer->read<TimestampPair>(workgroup_count);

    uint64_t first_workgroup_begin = UINT64_MAX;
    uint64_t last_workgroup_end = 0;

    // find the first and last timstamps of all workgroups...
    for (const auto &timestamps : shader_timestamps) {
      first_workgroup_begin = std::min(first_workgroup_begin, timestamps.start);
      last_workgroup_end = std::max(last_workgroup_end, timestamps.end);
    }

    if (first_workgroup_begin == last_workgroup_end) {
      // panvk's shader clock is not completely reliable at this point
      std::cout << "got invalid shader timestamps (" << first_workgroup_begin
                << ", " << last_workgroup_end << ")\n";
    } else {
      // ... and emit them as perfetto event
      emit_gpu_execution_perfetto_events("shader work", first_workgroup_begin,
                                         last_workgroup_end);
    }
#endif

    return false;
  }

private:
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
  struct TimestampPair {
    uint64_t start;
    uint64_t end;
  };
#endif

  struct PushConstants {
    uint64_t buffer_address;
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
    uint64_t timestamps_address;
#endif
    uint32_t element_count;
    uint32_t loop_count;
    float time;
  };

  vk::raii::CommandPool command_pool{VK_NULL_HANDLE};
  std::unique_ptr<vkutils::Buffer> buffer;
#ifdef VKPREEMPT_ENABLE_SHADER_CLOCK
  std::unique_ptr<vkutils::Buffer> timestamps_buffer;
#endif
  uint32_t workgroup_count;
  uint32_t loop_count;
};

int main(int argc, char *argv[]) {
  argparse::ArgumentParser program("vkpreempt");
  program.add_description(
      R"(Runs non-overlapping graphics or compute GPU tasks at regular intervals.

Each iteration is aligned to multiples of the interval since the system clock's
epoch such that two concurrent executions with the same arguments schedule
their workloads to run at the same time.)");

  argparse::ArgumentParser graphics_command("graphics");
  graphics_command.add_description(
      R"(Runs a graphics task rendering multiple octaves of noise in a full-screen 2D grid with n cells.

The graphics work can be scaled on three orthogonal dimensions:
  1) Vertex shader invocations
     The sample renders a full-screen grid of n x n cells. The number of
     vertex shader invocations is increased by increasing the number of cells
     per row n.
  2) Fragment shader invocations
     The number of fragment shader invocations is controlled by the output
     resolution.
  3) Fragment shader load
     Each fragment shader invocation computes m octaves of noise. To increase
     the workload, increase the number of octaves.

Frames are scheduled to be rendered at regular intervals. Each frame is
aligned to multiples of the interval since the system clock's epoch such
that two concurrent executions with the same arguments schedule frames to
be rendered at the same time.)");
  graphics_command.add_argument("-w", "--width")
      .help("the width of the window")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(800);
  graphics_command.add_argument("-H", "--height")
      .help("the height of the window")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(600);
  graphics_command.add_argument("-c", "--cells")
      .help("the number of grid cells per row and column (cells x cells) - "
            "increase to scale up the number of vertex shader invocations")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(16);
  graphics_command.add_argument("-l", "--loops")
      .help("the number of loop iterations to execute in the fragment shader - "
            "increase to scale up the fragment workload")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(1);
  graphics_command.add_argument("-i", "--interval")
      .help(
          "the interval in milliseconds to schedule and align each frame with")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(16);
  graphics_command.add_argument("-o", "--offset")
      .help("the offset in nanoseconds from the scheduling inverval")
      .scan<'i', int64_t>()
      .default_value<int64_t>(0);
  graphics_command.add_argument("-g", "--global-priority")
      .help("if this flag is set, sample's GPU queue is created with the "
            "maximum system-wide global priority")
      .flag();
  graphics_command.add_argument("--cpu")
      .help("the index of the CPU core to pin this sample to (ignored if not "
            "supported)")
      .scan<'i', int>();

  argparse::ArgumentParser compute_command("compute");
  compute_command.add_description(
      R"(Runs a compute task operating on n elements.

The compute work can be scaled on two orthogonal dimensions:
  1) Compute shader load
     Each compute shader invocation computes m octaves of noise. To increase
     the workload, increase the number of octaves.
  2) Compute shader invocations
     The number of compute shader invocations is controlled by the element count
     and the workgroup size.

Compute tasks are scheduled to be executed at regular intervals. Each compute
job is aligned to multiples of the interval since the system clock's epoch such
that two concurrent executions with the same arguments schedule their jobs to
be run at the same time.)");
  compute_command.add_argument("-n", "--num-elements")
      .help("the number of elements to operate on - increase to scale up the "
            "number of compute shader invocations")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(480000);
  compute_command.add_argument("-w", "--workgroup-size")
      .help("the size of each workgroup")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(256);
  compute_command.add_argument("-l", "--loops")
      .help("the number of loop iterations to execute in the compute shader - "
            "increase to scale up the compute workload")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(1);
  compute_command.add_argument("-i", "--interval")
      .help(
          "the interval in milliseconds to schedule and align each frame with")
      .scan<'i', uint32_t>()
      .default_value<uint32_t>(16);
  compute_command.add_argument("-o", "--offset")
      .help("the offset in nanoseconds from the scheduling inverval")
      .scan<'i', int64_t>()
      .default_value<int64_t>(0);
  compute_command.add_argument("-g", "--global-priority")
      .help("if this flag is set, sample's GPU queue is created with the "
            "maximum system-wide global priority")
      .flag();
  compute_command.add_argument("--cpu")
      .help("the index of the CPU core to pin this sample to (ignored if not "
            "supported)")
      .scan<'i', int>();

  program.add_subparser(graphics_command);
  program.add_subparser(compute_command);

  argparse::ArgumentParser *common_arguments = nullptr;

  try {
    program.parse_args(argc, argv);
    if (program.is_subcommand_used("graphics")) {
      common_arguments = &graphics_command;
    } else if (program.is_subcommand_used("compute")) {
      common_arguments = &compute_command;
    } else {
      throw std::invalid_argument(
          "Either graphics or compute command must be used.");
    }
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    std::cerr << program;
    std::exit(EXIT_FAILURE);
  }

  const auto interval_ms = common_arguments->get<uint32_t>("--interval");
  const auto offset_ns = common_arguments->get<int64_t>("--offset");
  const auto high_priority_queue =
      common_arguments->get<bool>("--global-priority");

  try {
    set_thread_priority_high();
    std::cout << "Set thread priority high\n";
  } catch (std::exception &e) {
    std::cout << e.what() << "\nContinuing with current thread priority.\n";
  }
  if (auto cpu_core_index = common_arguments->present<int>("--cpu")) {
    try {
      pin_thread_to_cpu_core(*cpu_core_index);
      std::cout << "Pinned thread to CPU " << *cpu_core_index << "\n";
    } catch (std::exception &e) {
      std::cout << e.what() << "\nContinuing without pinned core.\n";
    }
  }

  try {
    std::unique_ptr<PreemptionSample> sample{nullptr};
    if (program.is_subcommand_used("graphics")) {
      sample = std::make_unique<GraphicsSample>(
          "graphics",
          vk::Extent2D{graphics_command.get<uint32_t>("--width"),
                       graphics_command.get<uint32_t>("--height")},
          graphics_command.get<uint32_t>("--cells"),
          graphics_command.get<uint32_t>("--loops"), high_priority_queue);
    } else {
      sample = std::make_unique<ComputeSample>(
          "compute", compute_command.get<uint32_t>("--num-elements"),
          compute_command.get<uint32_t>("--workgroup-size"),
          compute_command.get<uint32_t>("--loops"), high_priority_queue);
    }

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    perfetto::TracingInitArgs args;
    args.backends = perfetto::kSystemBackend;
    perfetto::Tracing::Initialize(args);
    perfetto::TrackEvent::Register();
#endif

    run([&sample](
            std::chrono::duration<double> delta) { return sample->run(delta); },
        interval_ms, offset_ns);

#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    perfetto::TrackEvent::Flush();
#endif
  } catch (std::exception &e) {
    std::cerr << e.what() << "\n";
#ifdef VKPREEMPT_ENABLE_PERFETTO_TRACES
    perfetto::TrackEvent::Flush();
#endif
    std::exit(EXIT_FAILURE);
  }

  return EXIT_SUCCESS;
}
