// Hajinmon native renderer - Plume device, swap chain and frames.

#include "plume_renderer.h"

#include "png_writer.h"

#include "fsr_sources.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging/macros.h>

#if defined(__linux__)
#include <SDL3/SDL.h>
#endif
#if defined(_WIN32)
#include <timeapi.h>
#endif

REXCVAR_DEFINE_STRING(plume_backend, "auto", "GPU/Plume",
                      "Graphics API of the native renderer: auto, d3d12, vulkan")
    .allowed({"auto", "d3d12", "vulkan"})
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(plume_vsync, true, "GPU/Plume",
                    "Native renderer: present on vertical blank (no tearing)");
REXCVAR_DEFINE_BOOL(plume_letterbox, true, "GPU/Plume",
                    "Native renderer: keep the aspect ratio of the picture (black bars), else stretch");
REXCVAR_DEFINE_STRING(plume_aspect_ratio, "16:9", "GPU/Plume",
                      "Experimental: aspect ratio of the picture, 16:9 or 21:9 (wider view in the fights)")
    .allowed({"16:9", "21:9"})
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(plume_resolution_scale, 2, "GPU/Plume",
                     "Native renderer resolution scale (1 = 1280x720, 2 = 2560x1440...)")
    .range(1, 4)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(plume_present_effect, "bilinear", "GPU/Plume",
                      "Scaling of the image to the window: bilinear, cas (bilinear and sharpened) or fsr "
                      "(AMD FidelityFX FSR 1 upscaling and sharpening, best with a low resolution scale)")
    .allowed({"bilinear", "cas", "fsr"});
REXCVAR_DEFINE_DOUBLE(plume_fsr_sharpness, 0.2, "GPU/Plume",
                      "Sharpening of cas and fsr, in stops: 0 is the sharpest, 2 the softest")
    .range(0.0, 2.0);
REXCVAR_DEFINE_BOOL(plume_skip_present, false, "GPU/Plume",
                    "Debugging: render every frame but never present it (the window stays black)");
REXCVAR_DEFINE_BOOL(plume_gpu_profile, false, "GPU/Plume",
                    "Debugging: log the GPU time per render target, resolve and presentation "
                    "(exact, but serializes the GPU)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(plume_capture_path, "", "GPU/Plume",
                      "Debugging: directory to save presented frames to as PNG (empty: off)");
REXCVAR_DEFINE_INT32(plume_capture_interval, 300, "GPU/Plume",
                     "Debugging: save every this many frames to plume_capture_path");

namespace plume {
#if defined(_WIN32)
extern std::unique_ptr<RenderInterface> CreateD3D12Interface();
#endif
extern std::unique_ptr<RenderInterface> CreateVulkanInterface();
}  // namespace plume

namespace hajinmon::renderer {

namespace {

// Resizes RGBA pixels horizontally, with linear filtering.
std::vector<uint8_t> StretchRows(const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height,
                                 uint32_t new_width) {
  std::vector<uint8_t> stretched(size_t(new_width) * height * 4);
  for (uint32_t x = 0; x < new_width; ++x) {
    float position = std::clamp((float(x) + 0.5f) * float(width) / float(new_width) - 0.5f, 0.0f,
                                float(width - 1));
    uint32_t left = uint32_t(position);
    uint32_t right = std::min(left + 1, width - 1);
    float weight = position - float(left);
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* row = pixels.data() + size_t(y) * width * 4;
      uint8_t* out = stretched.data() + (size_t(y) * new_width + x) * 4;
      for (uint32_t i = 0; i < 4; ++i) {
        out[i] = uint8_t(float(row[left * 4 + i]) * (1.0f - weight) + float(row[right * 4 + i]) * weight +
                         0.5f);
      }
    }
  }
  return stretched;
}

constexpr plume::RenderFormat kSwapChainFormat = plume::RenderFormat::B8G8R8A8_UNORM;
constexpr uint32_t kSwapChainImages = 3;
constexpr uint64_t kUploadChunkSize = 16 << 20;
constexpr uint32_t kMaxQueries = 1024;

const char kPresentShaders[] = R"(
struct PresentConstants {
  float2 uv_scale;
  // 1 to swap red and blue.
  float swap_red_blue;
  float padding;
};
[[vk::push_constant]] ConstantBuffer<PresentConstants> present_constants : register(b0, space1);
Texture2D present_texture : register(t0, space0);
SamplerState present_sampler : register(s1, space0);

struct VertexOutput {
  float2 uv : TEXCOORD0;
  float4 position : SV_Position;
};

#ifdef VERTEX
VertexOutput main(uint vertex_id : SV_VertexID) {
  VertexOutput output;
  float2 uv = float2((vertex_id << 1u) & 2u, vertex_id & 2u);
  output.uv = uv;
  output.position = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
  return output;
}
#else
float4 main(VertexOutput input) : SV_Target0 {
  float3 color =
      present_texture.SampleLevel(present_sampler, input.uv * present_constants.uv_scale, 0.0f).rgb;
  return float4(present_constants.swap_red_blue != 0.0f ? color.bgr : color, 1.0f);
}
#endif
)";

#if defined(_WIN32)
bool ToRenderWindow(void* window, plume::RenderWindow& render_window) {
  render_window = static_cast<HWND>(window);
  return true;
}
#else
// Plume presents to an X11 window: the game's SDL window under X11 (or XWayland).
bool ToRenderWindow(void* window, plume::RenderWindow& render_window) {
  SDL_PropertiesID properties = SDL_GetWindowProperties(static_cast<SDL_Window*>(window));
  render_window.display = static_cast<Display*>(
      SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
  render_window.window =
      static_cast<Window>(SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
  if (!render_window.display || !render_window.window) {
    const char* driver = SDL_GetCurrentVideoDriver();
    REXLOG_ERROR("Plume: the window is not an X11 window (SDL video driver: {}), set SDL_VIDEO_DRIVER=x11",
                 driver ? driver : "none");
    return false;
  }
  return true;
}
#endif

// The FSR passes: drawn over the output with the present vertex shader.
const char kFsrPrefix[] = R"(
struct FsrConstants {
  // The used size of the input, the size of its texture.
  float4 input;
  // The output size, its position in the render target.
  float4 output;
  // 1 to swap red and blue, sharpness in stops.
  float4 params;
};
[[vk::push_constant]] ConstantBuffer<FsrConstants> fsr_constants : register(b0, space1);
Texture2D fsr_input : register(t0, space0);
SamplerState fsr_sampler : register(s1, space0);

struct VertexOutput {
  float2 uv : TEXCOORD0;
  float4 position : SV_Position;
};

#define A_GPU 1
#define A_HLSL 1
)";

const char kFsrEasuCallbacks[] = R"(
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return fsr_input.GatherRed(fsr_sampler, p); }
AF4 FsrEasuGF(AF2 p) { return fsr_input.GatherGreen(fsr_sampler, p); }
AF4 FsrEasuBF(AF2 p) { return fsr_input.GatherBlue(fsr_sampler, p); }
)";

const char kFsrEasuMain[] = R"(
float4 main(VertexOutput input) : SV_Target0 {
  AU4 con0, con1, con2, con3;
  FsrEasuCon(con0, con1, con2, con3, fsr_constants.input.x, fsr_constants.input.y,
             fsr_constants.input.z, fsr_constants.input.w, fsr_constants.output.x,
             fsr_constants.output.y);
  AF3 color;
  FsrEasuF(color, AU2(input.position.xy), con0, con1, con2, con3);
  return float4(color, 1.0f);
}
)";

const char kFsrBilinearMain[] = R"(
float4 main(VertexOutput input) : SV_Target0 {
  float2 uv = input.uv * fsr_constants.input.xy / fsr_constants.input.zw;
  return float4(fsr_input.SampleLevel(fsr_sampler, uv, 0.0f).rgb, 1.0f);
}
)";

const char kFsrRcasCallbacks[] = R"(
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return fsr_input.Load(int3(p, 0)); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
)";

const char kFsrRcasMain[] = R"(
float4 main(VertexOutput input) : SV_Target0 {
  AU4 con;
  FsrRcasCon(con, fsr_constants.params.y);
  AF1 r, g, b;
  FsrRcasF(r, g, b, AU2(input.position.xy - fsr_constants.output.zw), con);
  float3 color = float3(r, g, b);
  return float4(fsr_constants.params.x != 0.0f ? color.bgr : color, 1.0f);
}
)";

constexpr plume::RenderFormat kFsrImageFormat = plume::RenderFormat::R8G8B8A8_UNORM;

}  // namespace

PlumeRenderer::PlumeRenderer() = default;

PlumeRenderer::~PlumeRenderer() { Shutdown(); }

bool PlumeRenderer::Initialize() {
#if defined(_WIN32)
  // 1 ms timer resolution: some drivers (AMD Vulkan) wait for fences by
  // sleeping, which with the default 15.6 ms resolution turns a short wait for
  // the previous frame into a missed frame.
  timer_period_set_ = timeBeginPeriod(1) == TIMERR_NOERROR;
  REXLOG_INFO("Plume: 1 ms timer resolution {}", timer_period_set_ ? "set" : "not available");
#endif
  std::string backend = REXCVAR_GET(plume_backend);
#if defined(_WIN32)
  if (backend == "auto" || backend == "d3d12") {
    interface_ = plume::CreateD3D12Interface();
    backend_name_ = "Direct3D 12";
  }
#endif
  if (!interface_ && (backend == "auto" || backend == "vulkan")) {
    interface_ = plume::CreateVulkanInterface();
    backend_name_ = "Vulkan";
  }
  if (!interface_) {
    REXLOG_ERROR("Plume: could not create the {} render interface", backend);
    return false;
  }
  device_ = interface_->createDevice();
  if (!device_) {
    REXLOG_ERROR("Plume: could not create a {} device", backend_name_);
    return false;
  }
  resolution_scale_ = uint32_t(std::clamp(REXCVAR_GET(plume_resolution_scale), 1, 4));
  queue_ = device_->createCommandQueue(plume::RenderCommandListType::DIRECT);
  for (Frame& frame : frames_) {
    frame.command_list = queue_->createCommandList();
    frame.upload_list = queue_->createCommandList();
    frame.fence = device_->createCommandFence();
    frame.queries = device_->createQueryPool(kMaxQueries);
    frame.constants = device_->createBuffer(
        plume::RenderBufferDesc::UploadBuffer(kConstantMemorySize, plume::RenderBufferFlag::STORAGE));
    frame.constants_data = static_cast<uint8_t*>(frame.constants->map());
  }
  for (auto& semaphore : acquire_semaphores_) {
    semaphore = device_->createCommandSemaphore();
  }
  if (!CreatePresentPipeline()) {
    REXLOG_ERROR("Plume: could not create the present pipeline");
    return false;
  }
  if (!CreateFsrPipelines()) {
    REXLOG_WARN("Plume: FidelityFX FSR is not available, presenting with bilinear filtering");
    fsr_rcas_pipeline_.reset();
  }
  profiling_ = REXCVAR_GET(plume_gpu_profile);
  if (profiling_) {
    profile_buffer_ = device_->createBuffer(plume::RenderBufferDesc::DefaultBuffer(256));
  }
  REXLOG_INFO("Plume: {} device created", backend_name_);
  return true;
}

void PlumeRenderer::WaitForIdle() {
  for (Frame& frame : frames_) {
    if (frame.submitted) {
      queue_->waitForCommandFence(frame.fence.get());
      frame.submitted = false;
    }
  }
}

void PlumeRenderer::Shutdown() {
#if defined(_WIN32)
  if (timer_period_set_) {
    timeEndPeriod(1);
    timer_period_set_ = false;
  }
#endif
  if (!device_) {
    return;
  }
  // Nothing must be in flight when the objects below are destroyed.
  WaitForIdle();
  DestroySwapChain();
  for (auto& set : present_sets_) {
    set.reset();
  }
  for (auto& set : fsr_input_sets_) {
    set.reset();
  }
  for (auto& set : fsr_rcas_sets_) {
    set.reset();
  }
  fsr_framebuffer_.reset();
  fsr_image_ = TrackedTexture();
  fsr_easu_pipeline_.reset();
  fsr_bilinear_pipeline_.reset();
  fsr_rcas_pipeline_.reset();
  fsr_layout_.reset();
  profile_buffer_.reset();
  capture_buffer_.reset();
  present_pipeline_.reset();
  present_layout_.reset();
  present_sampler_.reset();
  for (Frame& frame : frames_) {
    if (frame.constants) {
      frame.constants->unmap();
    }
    for (UploadChunk& chunk : frame.upload_chunks) {
      chunk.buffer->unmap();
    }
    frame = Frame();
  }
  for (auto& semaphore : acquire_semaphores_) {
    semaphore.reset();
  }
  queue_.reset();
  device_.reset();
  interface_.reset();
}

void PlumeRenderer::AttachWindow(void* native_window) { pending_window_.store(native_window); }

std::unique_ptr<plume::RenderShader> PlumeRenderer::CompileBuiltinShader(
    const char* hlsl, ShaderCompiler::Stage stage) {
  thread_local ShaderCompiler compiler;
  std::vector<uint8_t> binary;
  std::string errors;
  std::string source = std::string(stage == ShaderCompiler::Stage::kVertex   ? "#define VERTEX 1\n"
                                   : stage == ShaderCompiler::Stage::kPixel  ? "#define PIXEL 1\n"
                                                                             : "#define GEOMETRY 1\n") +
                       hlsl;
  if (!compiler.Initialize() || !compiler.Compile(source, stage, shader_target(), binary, errors)) {
    REXLOG_ERROR("Plume: built-in shader failed to compile: {}", errors);
    return nullptr;
  }
  return device_->createShader(binary.data(), binary.size(), "main", shader_format());
}

bool PlumeRenderer::CreatePresentPipeline() {
  plume::RenderSamplerDesc sampler_desc;
  sampler_desc.addressU = plume::RenderTextureAddressMode::CLAMP;
  sampler_desc.addressV = plume::RenderTextureAddressMode::CLAMP;
  sampler_desc.addressW = plume::RenderTextureAddressMode::CLAMP;
  present_sampler_ = device_->createSampler(sampler_desc);

  plume::RenderDescriptorRange ranges[] = {
      plume::RenderDescriptorRange(plume::RenderDescriptorRangeType::TEXTURE, 0, 1),
      plume::RenderDescriptorRange(plume::RenderDescriptorRangeType::SAMPLER, 1, 1),
  };
  plume::RenderDescriptorSetDesc set_desc(ranges, 2);
  plume::RenderPushConstantRange push_constants(0, 1, 0, 16, plume::RenderShaderStageFlag::PIXEL);
  plume::RenderPipelineLayoutDesc layout_desc(&push_constants, 1, &set_desc, 1);
  present_layout_ = device_->createPipelineLayout(layout_desc);
  for (auto& set : present_sets_) {
    set = device_->createDescriptorSet(set_desc);
    set->setSampler(1, present_sampler_.get());
  }

  auto vertex_shader = CompileBuiltinShader(kPresentShaders, ShaderCompiler::Stage::kVertex);
  auto pixel_shader = CompileBuiltinShader(kPresentShaders, ShaderCompiler::Stage::kPixel);
  if (!present_layout_ || !vertex_shader || !pixel_shader) {
    return false;
  }
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = present_layout_.get();
  desc.vertexShader = vertex_shader.get();
  desc.pixelShader = pixel_shader.get();
  desc.renderTargetFormat[0] = kSwapChainFormat;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.renderTargetCount = 1;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  present_pipeline_ = device_->createGraphicsPipeline(desc);
  return present_pipeline_ != nullptr;
}

bool PlumeRenderer::CreateFsrPipelines() {
  plume::RenderDescriptorRange ranges[] = {
      plume::RenderDescriptorRange(plume::RenderDescriptorRangeType::TEXTURE, 0, 1),
      plume::RenderDescriptorRange(plume::RenderDescriptorRangeType::SAMPLER, 1, 1),
  };
  plume::RenderDescriptorSetDesc set_desc(ranges, 2);
  plume::RenderPushConstantRange push_constants(0, 1, 0, 48, plume::RenderShaderStageFlag::PIXEL);
  plume::RenderPipelineLayoutDesc layout_desc(&push_constants, 1, &set_desc, 1);
  fsr_layout_ = device_->createPipelineLayout(layout_desc);
  for (uint32_t i = 0; i < kFramesInFlight; ++i) {
    fsr_input_sets_[i] = device_->createDescriptorSet(set_desc);
    fsr_input_sets_[i]->setSampler(1, present_sampler_.get());
    fsr_rcas_sets_[i] = device_->createDescriptorSet(set_desc);
    fsr_rcas_sets_[i]->setSampler(1, present_sampler_.get());
  }
  auto vertex_shader = CompileBuiltinShader(kPresentShaders, ShaderCompiler::Stage::kVertex);
  std::string prefix = std::string(kFsrPrefix) + kFfxA;
  auto easu = CompileBuiltinShader((prefix + kFsrEasuCallbacks + kFfxFsr1 + kFsrEasuMain).c_str(),
                                   ShaderCompiler::Stage::kPixel);
  auto bilinear = CompileBuiltinShader((std::string(kFsrPrefix) + kFsrBilinearMain).c_str(),
                                       ShaderCompiler::Stage::kPixel);
  auto rcas = CompileBuiltinShader((prefix + kFsrRcasCallbacks + kFfxFsr1 + kFsrRcasMain).c_str(),
                                   ShaderCompiler::Stage::kPixel);
  if (!fsr_layout_ || !vertex_shader || !easu || !bilinear || !rcas) {
    return false;
  }
  auto create = [&](plume::RenderShader* pixel_shader, plume::RenderFormat format) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = fsr_layout_.get();
    desc.vertexShader = vertex_shader.get();
    desc.pixelShader = pixel_shader;
    desc.renderTargetFormat[0] = format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.renderTargetCount = 1;
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    return device_->createGraphicsPipeline(desc);
  };
  fsr_easu_pipeline_ = create(easu.get(), kFsrImageFormat);
  fsr_bilinear_pipeline_ = create(bilinear.get(), kFsrImageFormat);
  fsr_rcas_pipeline_ = create(rcas.get(), kSwapChainFormat);
  return fsr_easu_pipeline_ && fsr_bilinear_pipeline_ && fsr_rcas_pipeline_;
}

bool PlumeRenderer::EnsureFsrImage(uint32_t width, uint32_t height) {
  if (fsr_image_.texture && fsr_image_.width == width && fsr_image_.height == height) {
    return true;
  }
  if (fsr_framebuffer_) {
    Retire(std::move(fsr_framebuffer_));
  }
  if (fsr_image_.texture) {
    Retire(std::move(fsr_image_.texture));
  }
  fsr_image_ = TrackedTexture();
  fsr_image_.format = kFsrImageFormat;
  fsr_image_.width = width;
  fsr_image_.height = height;
  fsr_image_.texture = device_->createTexture(plume::RenderTextureDesc::ColorTarget(width, height, kFsrImageFormat));
  if (!fsr_image_.texture) {
    return false;
  }
  fsr_image_.texture->setName("FSR");
  const plume::RenderTexture* color = fsr_image_.texture.get();
  plume::RenderFramebufferDesc desc;
  desc.colorAttachments = &color;
  desc.colorAttachmentsCount = 1;
  fsr_framebuffer_ = device_->createFramebuffer(desc);
  return fsr_framebuffer_ != nullptr;
}

void PlumeRenderer::DestroySwapChain() {
  framebuffers_.clear();
  release_semaphores_.clear();
  swap_chain_.reset();
}

bool PlumeRenderer::EnsureSwapChain() {
  void* window = pending_window_.load();
  if (!window) {
    return false;
  }
  if (window != window_) {
    WaitForIdle();
    DestroySwapChain();
    window_ = window;
  }
  if (!swap_chain_) {
    plume::RenderWindow render_window{};
    if (!ToRenderWindow(window_, render_window)) {
      pending_window_.store(nullptr);
      return false;
    }
    swap_chain_ = queue_->createSwapChain(
        plume::RenderSwapChainDesc(render_window, kSwapChainFormat, kSwapChainImages));
    if (!swap_chain_) {
      REXLOG_ERROR("Plume: could not create the swap chain");
      return false;
    }
    swap_chain_->setVsyncEnabled(REXCVAR_GET(plume_vsync));
    swap_chain_->resize();
    REXLOG_INFO("Plume: swap chain {}x{}, {}", swap_chain_->getWidth(), swap_chain_->getHeight(),
                swap_chain_->isVsyncEnabled() ? "waiting for the vertical blank" : "presenting immediately");
  } else if (swap_chain_->needsResize()) {
    WaitForIdle();
    framebuffers_.clear();
    swap_chain_->resize();
  }
  if (swap_chain_->isEmpty()) {
    return false;  // Minimized.
  }
  if (framebuffers_.size() != swap_chain_->getTextureCount()) {
    framebuffers_.clear();
    for (uint32_t i = 0; i < swap_chain_->getTextureCount(); ++i) {
      const plume::RenderTexture* color = swap_chain_->getTexture(i);
      plume::RenderFramebufferDesc desc;
      desc.colorAttachments = &color;
      desc.colorAttachmentsCount = 1;
      framebuffers_.push_back(device_->createFramebuffer(desc));
    }
  }
  while (release_semaphores_.size() < swap_chain_->getTextureCount()) {
    release_semaphores_.push_back(device_->createCommandSemaphore());
  }
  return true;
}

plume::RenderCommandList* PlumeRenderer::command_list() {
  Frame& frame = frames_[frame_slot_];
  if (!frame_open_) {
    if (frame.submitted) {
      auto wait_start = std::chrono::steady_clock::now();
      queue_->waitForCommandFence(frame.fence.get());
      auto wait_end = std::chrono::steady_clock::now();
      gpu_wait_time_ += wait_end - wait_start;
      if (wait_end - wait_start > std::chrono::microseconds(100)) {
        ++gpu_times_.latency_frames;
        gpu_times_.latency_ns += uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(wait_end - frame.submit_time).count());
      }
      frame.submitted = false;
    }
    CollectGpuTimes(frame);
    frame.retired_textures.clear();
    frame.retired_framebuffers.clear();
    frame.upload_chunk = 0;
    frame.upload_offset = 0;
    frame.constants_offset = 0;
    frame.command_list->begin();
    frame_open_ = true;
    if (frame.queries) {
      frame.command_list->resetQueryPool(frame.queries.get(), 0, kMaxQueries);
      frame.command_list->writeTimestamp(frame.queries.get(), 0);
      frame.query_count = 1;
    }
  }
  return frame.command_list.get();
}

uint32_t PlumeRenderer::WriteTimestamp() {
  plume::RenderCommandList* list = command_list();
  Frame& frame = frames_[frame_slot_];
  // Two left for the presentation.
  if (!frame.queries || frame.query_count + 2 >= kMaxQueries) {
    return UINT32_MAX;
  }
  list->writeTimestamp(frame.queries.get(), frame.query_count);
  return frame.query_count++;
}

void PlumeRenderer::ProfileBarrier(plume::RenderCommandList* list) {
  // Ends the render pass and waits for everything before (on Vulkan, a
  // timestamp inside a render pass may be written before the earlier passes
  // finish).
  list->barriers(plume::RenderBarrierStage::ALL,
                 plume::RenderBufferBarrier(profile_buffer_.get(), plume::RenderBufferAccess::READ));
}

void PlumeRenderer::ProfileMark(std::string_view label) {
  if (!profiling_) {
    return;
  }
  plume::RenderCommandList* list = command_list();
  Frame& frame = frames_[frame_slot_];
  if (!frame.queries || frame.query_count + 2 >= kMaxQueries) {
    return;
  }
  auto it = profile_label_ids_.find(std::string(label));
  uint32_t id;
  if (it == profile_label_ids_.end()) {
    id = uint32_t(profile_labels_.size());
    profile_label_ids_.emplace(std::string(label), id);
    profile_labels_.emplace_back(label);
    profile_ns_.push_back(0);
    profile_counts_.push_back(0);
  } else {
    id = it->second;
  }
  ProfileBarrier(list);
  list->writeTimestamp(frame.queries.get(), frame.query_count);
  frame.profile_marks.emplace_back(frame.query_count++, id);
}

std::string PlumeRenderer::TakeProfile() {
  std::string text;
  if (!profile_frames_) {
    return text;
  }
  std::vector<uint32_t> order(profile_labels_.size());
  for (uint32_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return profile_ns_[a] > profile_ns_[b]; });
  double frames = double(profile_frames_);
  for (size_t i = 0; i < order.size() && i < 12; ++i) {
    uint32_t id = order[i];
    if (!profile_ns_[id]) {
      break;
    }
    text += fmt::format("\n  {:.2f} ms  {:.1f}x  {}", double(profile_ns_[id]) / 1e6 / frames,
                        double(profile_counts_[id]) / frames, profile_labels_[id]);
  }
  std::fill(profile_ns_.begin(), profile_ns_.end(), 0);
  std::fill(profile_counts_.begin(), profile_counts_.end(), 0);
  profile_frames_ = 0;
  return text;
}

void PlumeRenderer::AddResolveTime(uint32_t begin, uint32_t end) {
  if (begin != UINT32_MAX && end != UINT32_MAX) {
    frames_[frame_slot_].resolve_queries.emplace_back(begin, end);
  }
}

void PlumeRenderer::CollectGpuTimes(Frame& frame) {
  if (!frame.queries_pending) {
    return;
  }
  frame.queries_pending = false;
  frame.queries->queryResults();
  const uint64_t* results = frame.queries->getResults();
  auto span = [&](uint32_t begin, uint32_t end) -> uint64_t {
    return results[end] > results[begin] ? results[end] - results[begin] : 0;
  };
  uint32_t last = frame.query_count - 1;
  ++gpu_times_.frames;
  gpu_times_.frame_ns += span(0, last);
  for (const auto& [begin, end] : frame.resolve_queries) {
    gpu_times_.resolve_ns += span(begin, end);
  }
  if (frame.present_query != UINT32_MAX) {
    gpu_times_.present_ns += span(frame.present_query, last);
  }
  if (!frame.profile_marks.empty()) {
    ++profile_frames_;
    for (size_t i = 0; i < frame.profile_marks.size(); ++i) {
      uint32_t end = i + 1 < frame.profile_marks.size() ? frame.profile_marks[i + 1].first
                                                        : (frame.present_query != UINT32_MAX ? frame.present_query : last);
      uint32_t id = frame.profile_marks[i].second;
      profile_ns_[id] += span(frame.profile_marks[i].first, end);
      ++profile_counts_[id];
    }
    frame.profile_marks.clear();
  }
  frame.resolve_queries.clear();
  frame.present_query = UINT32_MAX;
}

plume::RenderCommandList* PlumeRenderer::upload_command_list() {
  command_list();
  Frame& frame = frames_[frame_slot_];
  if (!frame.upload_list_open) {
    frame.upload_list->begin();
    frame.upload_list_open = true;
  }
  return frame.upload_list.get();
}

void PlumeRenderer::Retire(std::unique_ptr<plume::RenderTexture> texture) {
  frames_[frame_slot_].retired_textures.push_back(std::move(texture));
}

void PlumeRenderer::Retire(std::unique_ptr<plume::RenderFramebuffer> framebuffer) {
  frames_[frame_slot_].retired_framebuffers.push_back(std::move(framebuffer));
}

std::filesystem::path PlumeRenderer::ScreenshotDirectory() {
#ifdef _WIN32
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  return std::filesystem::path(home ? home : ".") / "Pictures" / "Hajinmon";
}

float PictureAspectRatio() {
  // 21:9 displays are 64:27 (2560x1080) or slightly wider (3440x1440).
  static const float ratio = REXCVAR_GET(plume_aspect_ratio) == "21:9" ? 64.0f / 27.0f : 16.0f / 9.0f;
  return ratio;
}

void PlumeRenderer::RequestScreenshot() { screenshot_requested_ = true; }

PlumeRenderer::Allocation PlumeRenderer::Upload(uint64_t size, uint64_t alignment) {
  command_list();
  Frame& frame = frames_[frame_slot_];
  while (true) {
    if (frame.upload_chunk >= frame.upload_chunks.size()) {
      UploadChunk chunk;
      chunk.size = std::max(kUploadChunkSize, size);
      chunk.buffer = device_->createBuffer(plume::RenderBufferDesc::UploadBuffer(
          chunk.size, plume::RenderBufferFlag::INDEX | plume::RenderBufferFlag::STORAGE));
      chunk.data = static_cast<uint8_t*>(chunk.buffer->map());
      frame.upload_chunks.push_back(std::move(chunk));
    }
    UploadChunk& chunk = frame.upload_chunks[frame.upload_chunk];
    uint64_t offset = (frame.upload_offset + alignment - 1) / alignment * alignment;
    if (offset + size <= chunk.size) {
      frame.upload_offset = offset + size;
      return {chunk.buffer.get(), offset, chunk.data + offset};
    }
    ++frame.upload_chunk;
    frame.upload_offset = 0;
  }
}

PlumeRenderer::Allocation PlumeRenderer::AllocateConstants(uint32_t size) {
  command_list();
  Frame& frame = frames_[frame_slot_];
  uint32_t offset = (frame.constants_offset + 255) & ~uint32_t(255);
  if (uint64_t(offset) + size > kConstantMemorySize) {
    return {};
  }
  frame.constants_offset = offset + size;
  return {frame.constants.get(), offset, frame.constants_data + offset};
}

bool PlumeRenderer::EndFrame(TrackedTexture* source, uint32_t width, uint32_t height,
                             bool swap_red_blue) {
  plume::RenderCommandList* list = command_list();
  Frame& frame = frames_[frame_slot_];
  if (frame.queries) {
    if (profiling_) {
      ProfileBarrier(list);
    }
    frame.present_query = frame.query_count;
    list->writeTimestamp(frame.queries.get(), frame.query_count++);
  }
  bool presenting = !REXCVAR_GET(plume_skip_present) && EnsureSwapChain();
  uint32_t image = 0;
  if (presenting && !swap_chain_->acquireTexture(acquire_semaphores_[frame_slot_].get(), &image)) {
    presenting = false;
  }
  if (presenting) {
    plume::RenderTexture* target = swap_chain_->getTexture(image);
    list->barriers(plume::RenderBarrierStage::GRAPHICS,
                   plume::RenderTextureBarrier(target, plume::RenderTextureLayout::COLOR_WRITE));
    if (source) {
      source->Transition(list, plume::RenderTextureLayout::SHADER_READ);
    }
    uint32_t target_width = swap_chain_->getWidth(), target_height = swap_chain_->getHeight();
    // Letterboxed to the aspect ratio of the source, or stretched.
    float view_width = float(target_width), view_height = float(target_height);
    if (source && width && height && REXCVAR_GET(plume_letterbox)) {
      // Ultrawide: the game still renders 1280x720, with a wider view squeezed into it.
      float picture_width = float(width) * PictureAspectRatio() / (16.0f / 9.0f);
      float scale = std::min(float(target_width) / picture_width, float(target_height) / float(height));
      view_width = picture_width * scale;
      view_height = float(height) * scale;
    }
    float view_x = (float(target_width) - view_width) * 0.5f;
    float view_y = (float(target_height) - view_height) * 0.5f;
    // FSR: the first pass to the intermediate image, the second (RCAS) below.
    std::string effect = REXCVAR_GET(plume_present_effect);
    uint32_t fsr_width = uint32_t(view_width + 0.5f), fsr_height = uint32_t(view_height + 0.5f);
    bool fsr = source && width && height && effect != "bilinear" && fsr_rcas_pipeline_ && fsr_width &&
               fsr_height && EnsureFsrImage(fsr_width, fsr_height);
    float fsr_constants[12] = {float(width), float(height), 0.0f, 0.0f,
                               float(fsr_width), float(fsr_height), std::floor(view_x), std::floor(view_y),
                               swap_red_blue ? 1.0f : 0.0f, float(REXCVAR_GET(plume_fsr_sharpness)), 0.0f, 0.0f};
    if (fsr) {
      fsr_constants[2] = float(source->width);
      fsr_constants[3] = float(source->height);
      // EASU only upscales: bilinear when the output is not larger.
      bool upscale = effect == "fsr" && (fsr_width > width || fsr_height > height);
      fsr_image_.Transition(list, plume::RenderTextureLayout::COLOR_WRITE);
      list->setFramebuffer(fsr_framebuffer_.get());
      list->setViewports(plume::RenderViewport(0.0f, 0.0f, float(fsr_width), float(fsr_height)));
      list->setScissors(plume::RenderRect(0, 0, int32_t(fsr_width), int32_t(fsr_height)));
      plume::RenderDescriptorSet* set = fsr_input_sets_[frame_slot_].get();
      set->setTexture(0, source->texture.get(), plume::RenderTextureLayout::SHADER_READ);
      list->setPipeline(upscale ? fsr_easu_pipeline_.get() : fsr_bilinear_pipeline_.get());
      list->setGraphicsPipelineLayout(fsr_layout_.get());
      list->setGraphicsDescriptorSet(set, 0);
      list->setGraphicsPushConstants(0, fsr_constants);
      list->drawInstanced(3, 1, 0, 0);
      fsr_image_.Transition(list, plume::RenderTextureLayout::SHADER_READ);
    }
    list->setFramebuffer(framebuffers_[image].get());
    list->setScissors(plume::RenderRect(0, 0, int32_t(target_width), int32_t(target_height)));
    list->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
    if (fsr) {
      list->setViewports(plume::RenderViewport(std::floor(view_x), std::floor(view_y), float(fsr_width),
                                               float(fsr_height)));
      plume::RenderDescriptorSet* set = fsr_rcas_sets_[frame_slot_].get();
      set->setTexture(0, fsr_image_.texture.get(), plume::RenderTextureLayout::SHADER_READ);
      list->setPipeline(fsr_rcas_pipeline_.get());
      list->setGraphicsPipelineLayout(fsr_layout_.get());
      list->setGraphicsDescriptorSet(set, 0);
      list->setGraphicsPushConstants(0, fsr_constants);
      list->drawInstanced(3, 1, 0, 0);
    } else if (source && width && height) {
      list->setViewports(plume::RenderViewport(view_x, view_y, view_width, view_height));
      plume::RenderDescriptorSet* set = present_sets_[frame_slot_].get();
      set->setTexture(0, source->texture.get(), plume::RenderTextureLayout::SHADER_READ);
      list->setPipeline(present_pipeline_.get());
      list->setGraphicsPipelineLayout(present_layout_.get());
      list->setGraphicsDescriptorSet(set, 0);
      float constants[4] = {float(width) / float(source->width),
                            float(height) / float(source->height), swap_red_blue ? 1.0f : 0.0f, 0.0f};
      list->setGraphicsPushConstants(0, constants);
      list->drawInstanced(3, 1, 0, 0);
    }
    list->barriers(plume::RenderBarrierStage::NONE,
                   plume::RenderTextureBarrier(target, plume::RenderTextureLayout::PRESENT));
  }
  // Screenshots (F3), and the periodic debugging capture of the presented image.
  std::string capture_path = REXCVAR_GET(plume_capture_path);
  int32_t capture_interval = std::max(REXCVAR_GET(plume_capture_interval), 1);
  bool capturable = source && width && height && source->format == plume::RenderFormat::R8G8B8A8_UNORM;
  bool screenshot = capturable && screenshot_requested_.exchange(false);
  bool capture = capturable && (screenshot || (!capture_path.empty() &&
                                               frame_number_ % uint64_t(capture_interval) == 0));
  uint32_t capture_row = (width * 4 + 255) & ~255u;
  if (capture) {
    uint64_t size = uint64_t(capture_row) * height;
    if (!capture_buffer_ || capture_buffer_size_ < size) {
      capture_buffer_ = device_->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(size));
      capture_buffer_size_ = size;
    }
    source->Transition(list, plume::RenderTextureLayout::COPY_SOURCE);
    plume::RenderBox box(0, 0, int32_t(width), int32_t(height));
    list->copyTextureRegion(
        plume::RenderTextureCopyLocation::PlacedFootprint(capture_buffer_.get(), source->format, width,
                                                          height, 1, capture_row / 4),
        plume::RenderTextureCopyLocation::Subresource(source->texture.get()), 0, 0, 0, &box);
  }
  if (frame.queries) {
    if (profiling_) {
      ProfileBarrier(list);
    }
    list->writeTimestamp(frame.queries.get(), frame.query_count++);
    frame.queries_pending = true;
  }
  list->end();

  const plume::RenderCommandList* lists[2];
  uint32_t list_count = 0;
  if (frame.upload_list_open) {
    frame.upload_list->end();
    frame.upload_list_open = false;
    lists[list_count++] = frame.upload_list.get();
  }
  lists[list_count++] = list;
  if (presenting) {
    plume::RenderCommandSemaphore* wait = acquire_semaphores_[frame_slot_].get();
    plume::RenderCommandSemaphore* signal = release_semaphores_[image].get();
    queue_->executeCommandLists(lists, list_count, &wait, 1, &signal, 1, frame.fence.get());
    swap_chain_->present(image, &signal, 1);
  } else {
    queue_->executeCommandLists(lists, list_count, nullptr, 0, nullptr, 0, frame.fence.get());
  }
  frame.submitted = true;
  frame.submit_time = std::chrono::steady_clock::now();
  if (capture) {
    queue_->waitForCommandFence(frame.fence.get());
    frame.submitted = false;
    const auto* data = static_cast<const uint8_t*>(capture_buffer_->map());
    std::vector<uint8_t> pixels(size_t(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
      uint8_t* row = pixels.data() + size_t(y) * width * 4;
      std::memcpy(row, data + size_t(y) * capture_row, size_t(width) * 4);
      for (uint32_t x = 0; x < width; ++x) {
        if (swap_red_blue) {
          std::swap(row[x * 4], row[x * 4 + 2]);
        }
        row[x * 4 + 3] = 255;
      }
    }
    capture_buffer_->unmap();
    std::filesystem::path path;
    if (screenshot) {
      std::time_t now = std::time(nullptr);
      char name[64];
      std::strftime(name, sizeof(name), "Hajinmon %Y-%m-%d %H-%M-%S.png", std::localtime(&now));
      std::error_code error;
      std::filesystem::create_directories(ScreenshotDirectory(), error);
      path = ScreenshotDirectory() / name;
    } else {
      path = std::filesystem::path(capture_path) / fmt::format("plume_frame_{:06}.png", frame_number_);
    }
    // Ultrawide: stretched like on the screen.
    uint32_t picture_width =
        uint32_t(std::lround(float(width) * PictureAspectRatio() / (16.0f / 9.0f)));
    // Compressing takes a moment: not on the GPU thread.
    std::thread([path, width, height, picture_width, pixels = std::move(pixels)]() mutable {
      if (picture_width != width) {
        pixels = StretchRows(pixels, width, height, picture_width);
      }
      if (WritePng(path, picture_width, height, pixels.data())) {
        REXLOG_INFO("Plume: saved {}", path.string());
      } else {
        REXLOG_ERROR("Plume: could not write {}", path.string());
      }
    }).detach();
  }
  frame_open_ = false;
  frame_slot_ = (frame_slot_ + 1) % kFramesInFlight;
  ++frame_number_;
  return presenting;
}

}  // namespace hajinmon::renderer
