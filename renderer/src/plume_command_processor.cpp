// Hajinmon native renderer - command processor.

#include "plume_command_processor.h"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/graphics/util/draw.h>
#include <rex/logging/api.h>
#include <rex/logging/macros.h>
#include <rex/string/buffer.h>
#include <rex/system/xmemory.h>
#include <xxhash.h>

#include "plume_graphics_system.h"

REXCVAR_DEFINE_BOOL(plume_precompile_shaders, false, "GPU/Plume",
                    "Compile the shaders of the executable and those recorded in previous sessions "
                    "to the shader cache with all the cores, then exit (used by the launcher)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(plume_full_float_constants, false, "GPU/Plume",
                    "Debugging: upload all 256 float constants of each shader instead of those it reads");
REXCVAR_DEFINE_BOOL(plume_async_shaders, false, "GPU/Plume",
                    "Skip draws whose shaders are still compiling instead of waiting for them");

REXCVAR_DEFINE_BOOL(plume_capture_draws, false, "GPU/Plume",
                    "Debugging: with plume_capture_path, also list the draws of the saved frames");
REXCVAR_DECLARE(std::string, plume_capture_path);
REXCVAR_DECLARE(int32_t, plume_capture_interval);

namespace hajinmon::renderer {

using rex::graphics::PrimitiveProcessor;
using rex::graphics::Shader;
namespace draw_util = rex::graphics::draw_util;
namespace reg = rex::graphics::reg;
namespace xenos = rex::graphics::xenos;

namespace {

// Converts the movies (YUV planes) to RGB, drawn on the whole screen.
constexpr uint64_t kVideoPixelShader = 0x9AEE77D9CB8640DEull;

constexpr float kScreenWidth = 1280.0f;

// Whether the draw is to a part of the screen, not to an offscreen texture:
// the screen is a 1280 pixel wide surface, or two multisampled tiles of 640.
bool IsPartialScreenViewport(const rex::graphics::RegisterFile& regs) {
  auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  float half_width = regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_XSCALE);
  return vte.vport_x_scale_ena && half_width > 0.0f && half_width < kScreenWidth * 0.5f &&
         (surface.surface_pitch == 1280 ||
          (surface.surface_pitch == 640 && surface.msaa_samples != xenos::MsaaSamples::k1X));
}

// Read by xe_load_system_constants in the translated shaders.
struct SystemConstants {
  uint32_t flags;
  int32_t vertex_index_offset;
  uint32_t ps_param_gen;
  uint32_t alpha_test;
  // w: horizontal scale of the 2D elements with ultrawide, negative for
  // backgrounds (that keep their edges), 0 for none.
  float ndc_scale[4];
  float ndc_offset[4];
  float alpha_ref;
  uint32_t vertex_index_endian;
  // Host pixels per guest pixel (plume_resolution_scale).
  float resolution_scale;
  uint32_t padding;
  // Texture index | sampler index << 20, and swizzle, per texture slot.
  uint32_t vertex_textures[HlslShaderTranslator::kMaxTextureSlots][2];
  uint32_t pixel_textures[HlslShaderTranslator::kMaxTextureSlots][2];
  // RB_BLENDCONTROL of each color target, for min/max blending.
  uint32_t blend_control[4];
};
static_assert(sizeof(SystemConstants) == 336);

}  // namespace

PlumeCommandProcessor::PlumeCommandProcessor(PlumeGraphicsSystem* graphics_system,
                                             rex::system::KernelState* kernel_state)
    : CommandProcessor(graphics_system, kernel_state), plume_graphics_system_(graphics_system) {}

PlumeCommandProcessor::~PlumeCommandProcessor() = default;

bool PlumeCommandProcessor::SetupContext() {
  stats_start_ = std::chrono::steady_clock::now();
  PlumeRenderer& renderer = plume_graphics_system_->renderer();
  if (!renderer.Initialize()) {
    return false;
  }
  shader_cache_ = std::make_unique<ShaderCache>(renderer.shader_target());
  shared_memory_ = std::make_unique<PlumeSharedMemory>(*memory_, renderer);
  if (!shared_memory_->Initialize()) {
    return false;
  }
  primitive_processor_ =
      std::make_unique<PlumePrimitiveProcessor>(*register_file_, *memory_, *shared_memory_, renderer);
  if (!primitive_processor_->Initialize()) {
    REXLOG_ERROR("Plume: could not initialize the primitive processor");
    return false;
  }
  render_target_cache_ = std::make_unique<RenderTargetCache>(renderer);
  if (!render_target_cache_->Initialize()) {
    REXLOG_ERROR("Plume: could not create the depth resolve pipeline");
    return false;
  }
  texture_cache_ =
      std::make_unique<TextureCache>(renderer, *shared_memory_, *memory_, *render_target_cache_);
  if (!texture_cache_->Initialize()) {
    REXLOG_ERROR("Plume: could not initialize the texture cache");
    return false;
  }
  pipeline_cache_ = std::make_unique<PipelineCache>(renderer);
  if (!pipeline_cache_->Initialize()) {
    REXLOG_ERROR("Plume: could not create the pipeline layout");
    return false;
  }
  for (uint32_t i = 0; i < PlumeRenderer::kFramesInFlight; ++i) {
    frame_sets_[i] = renderer.device()->createDescriptorSet(PipelineCache::GetFrameSetDesc());
    frame_sets_[i]->setBuffer(0, shared_memory_->buffer(), PlumeSharedMemory::kBufferSize);
    frame_sets_[i]->setBuffer(1, renderer.constant_buffer(i), PlumeRenderer::kConstantMemorySize);
  }
  return true;
}

void PlumeCommandProcessor::ShutdownContext() {
  shader_cache_.reset();
  for (auto& set : frame_sets_) {
    set.reset();
  }
  pipeline_cache_.reset();
  texture_cache_.reset();
  render_target_cache_.reset();
  primitive_processor_.reset();
  shared_memory_.reset();
  shaders_.clear();
  plume_graphics_system_->renderer().Shutdown();
}

void PlumeCommandProcessor::EnsureCatalog() {
  if (catalog_.built()) {
    return;
  }
  // Called once the executable is loaded.
  constexpr uint32_t kImageBase = 0x82000000, kImageSize = 0x01600000;
  const auto* image = plume_graphics_system_->memory()->TranslateVirtual<const uint8_t*>(kImageBase);
  catalog_.Build(image, kImageBase, kImageSize);
  size_t vertex = 0;
  for (const CatalogShader& entry : catalog_.shaders()) {
    vertex += entry.is_vertex_shader;
  }
  REXLOG_INFO("Plume: {} shaders in the executable ({} vertex, {} pixel)", catalog_.shaders().size(),
              vertex, catalog_.shaders().size() - vertex);
}

void PlumeCommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                    uint32_t title_id, bool blocking) {
  (void)blocking;
  if (!shader_cache_) {
    return;
  }
  EnsureCatalog();
  std::filesystem::path directory = cache_root / "plume" / fmt::format("{:08X}", title_id) / "shaders";
  shader_cache_->SetStorageDirectory(directory);
  REXLOG_INFO("Plume: shader cache in {}", directory.string());
  // Shaders loaded in previous sessions first (the most likely to be needed),
  // then the executable's.
  std::vector<ShaderCache::PrewarmShader> prewarm = shader_cache_->LoadRecordedShaders();
  REXLOG_INFO("Plume: {} shaders recorded in previous sessions", prewarm.size());
  auto* memory = plume_graphics_system_->memory();
  for (const CatalogShader& entry : catalog_.shaders()) {
    const auto* ucode = memory->TranslateVirtual<const uint32_t*>(entry.ucode_address);
    prewarm.push_back({std::vector<uint32_t>(ucode, ucode + entry.ucode_dword_count),
                       entry.is_vertex_shader, true});
  }
  if (!REXCVAR_GET(plume_precompile_shaders)) {
    shader_cache_->StartPrewarm(std::move(prewarm));
    pipeline_cache_->StartPrewarm(directory, *shader_cache_);
    return;
  }
  // Precompilation only: before the game starts, so it can use every core.
  shader_cache_->StartPrewarm(std::move(prewarm), std::max(std::thread::hardware_concurrency(), 1u));
  shader_cache_->WaitForPrewarm();
  const ShaderCache::Stats& stats = shader_cache_->stats();
  bool ok = stats.compiled + stats.loaded > 0 || !stats.failed;
  REXLOG_INFO("Plume: shader precompilation {}, exiting", ok ? "done" : "failed");
  rex::FlushLogging();
#ifdef _WIN32
  // Without unloading the DLLs (DXC does not support being unloaded with its
  // threads around).
  TerminateProcess(GetCurrentProcess(), ok ? 0 : 1);
#endif
  std::_Exit(ok ? 0 : 1);
}

Shader* PlumeCommandProcessor::LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                                          const uint32_t* host_address, uint32_t dword_count) {
  EnsureCatalog();
  uint64_t hash = XXH3_64bits(host_address, dword_count * sizeof(uint32_t));
  auto it = shaders_.find(hash);
  if (it != shaders_.end()) {
    return it->second.get();
  }
  REXLOG_DEBUG("Plume: new {} shader {:016X} at 0x{:08X} ({} dwords)",
               shader_type == xenos::ShaderType::kVertex ? "vertex" : "pixel", hash, guest_address,
               dword_count);
  auto shader = std::make_unique<Shader>(shader_type, hash, host_address, dword_count);
  // Draws need what the analysis finds (vertex buffers, outputs...).
  rex::string::StringBuffer disassembly;
  shader->AnalyzeUcode(disassembly);
  if (shader_cache_) {
    shader_cache_->RequestBuild(hash, shader_type, host_address, dword_count);
  }
  Shader* result = shader.get();
  shaders_.emplace(hash, std::move(shader));
  return result;
}

uint32_t PlumeCommandProcessor::WriteBlock(Block block, const void* data, uint32_t size) {
  BlockState& state = blocks_[block];
  if (state.offset != UINT32_MAX && state.data.size() == size &&
      !std::memcmp(state.data.data(), data, size)) {
    return state.offset;
  }
  PlumeRenderer::Allocation allocation = plume_graphics_system_->renderer().AllocateConstants(size);
  if (!allocation.data) {
    return UINT32_MAX;
  }
  std::memcpy(allocation.data, data, size);
  state.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
  state.offset = uint32_t(allocation.offset);
  return state.offset;
}

bool PlumeCommandProcessor::IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                                      IndexBufferInfo* index_buffer_info,
                                      bool major_mode_explicit) {
  (void)prim_type;
  (void)index_count;
  (void)index_buffer_info;
  (void)major_mode_explicit;
  if (register_file_->Get<reg::RB_MODECONTROL>().edram_mode == xenos::EdramMode::kCopy) {
    return IssueCopy();
  }
  ++draws_;
  // Opens the frame first, so waiting for the GPU is not counted as draw time.
  plume_graphics_system_->renderer().command_list();
  auto start = std::chrono::steady_clock::now();
  bool done = Draw();
  if (done) {
    ++draws_done_;
  }
  if (REXCVAR_GET(plume_capture_draws)) {
    CaptureDraw(done);
  }
  draw_time_ += std::chrono::steady_clock::now() - start;
  // Draws that can't be done yet are skipped, not treated as errors.
  return true;
}

bool PlumeCommandProcessor::IsUserInterfaceBackground(const Shader& vertex_shader) {
  const rex::graphics::RegisterFile& regs = *register_file_;
  auto initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  if (initiator.source_select != xenos::SourceSelect::kAutoIndex || vertex_shader.vertex_bindings().empty()) {
    return true;
  }
  // The horizontal position is the first element of the vertices.
  const Shader::VertexBinding& binding = vertex_shader.vertex_bindings()[0];
  xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(binding.fetch_constant);
  const auto* data = memory_->TranslatePhysical<const uint32_t*>(fetch.address << 2);
  uint32_t first = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  uint32_t count = initiator.num_indices;
  if (!data || !binding.stride_words || uint64_t(first + count) * binding.stride_words > fetch.size) {
    return true;
  }
  // Backgrounds span the screen, or are pieces that start exactly at an edge.
  // Moving elements cross the edges at any position.
  constexpr float kTolerance = 0.01f;
  uint32_t primitive = initiator.prim_type == xenos::PrimitiveType::kQuadList ? 4 : count;
  for (uint32_t i = 0; primitive && i + primitive <= count; i += primitive) {
    float left = FLT_MAX, right = -FLT_MAX;
    for (uint32_t j = 0; j < primitive; ++j) {
      float x = std::bit_cast<float>(
          xenos::GpuSwap(data[size_t(first + i + j) * binding.stride_words], fetch.endian));
      left = std::min(left, x);
      right = std::max(right, x);
    }
    if (right - left < 1.0f) {
      continue;  // Unused part of the batch.
    }
    if ((left <= kTolerance && right >= kScreenWidth - kTolerance) || std::abs(left) <= kTolerance ||
        std::abs(right - kScreenWidth) <= kTolerance) {
      return true;
    }
  }
  return false;
}

void PlumeCommandProcessor::CaptureDraw(bool done) {
  uint64_t frame = plume_graphics_system_->renderer().frame_number();
  std::string directory = REXCVAR_GET(plume_capture_path);
  if (directory.empty() || frame % uint64_t(std::max(REXCVAR_GET(plume_capture_interval), 1))) {
    return;
  }
  const rex::graphics::RegisterFile& regs = *register_file_;
  Shader* vertex_shader = active_vertex_shader();
  Shader* pixel_shader = active_pixel_shader();
  auto initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  std::string line = fmt::format(
      "{} {} vs={:016X} ps={:016X} prim={} n={} rt={:08X} surf={:08X} depth={:08X} mask={:04X} blend={:08X} "
      "vte={:03X} vp={:g},{:g},{:g},{:g} sc={},{},{},{}",
      draws_, done ? "ok" : "--", vertex_shader ? vertex_shader->ucode_data_hash() : 0,
      pixel_shader ? pixel_shader->ucode_data_hash() : 0, uint32_t(initiator.prim_type),
      uint32_t(initiator.num_indices), regs.Get<reg::RB_COLOR_INFO>().value,
      regs.Get<reg::RB_SURFACE_INFO>().value, regs.Get<reg::RB_DEPTHCONTROL>().value,
      regs.values[rex::graphics::XE_GPU_REG_RB_COLOR_MASK] & 0xFFFF,
      regs.values[reg::RB_BLENDCONTROL::rt_register_indices[0]], regs.Get<reg::PA_CL_VTE_CNTL>().value,
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_XSCALE),
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_XOFFSET),
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_YSCALE),
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_YOFFSET), scissor.offset[0], scissor.offset[1],
      scissor.extent[0], scissor.extent[1]);
  auto texture = regs.GetTextureFetch(0);
  line += fmt::format(" tex={:08X} {}x{}", uint32_t(texture.base_address) << 12, texture.size_2d.width + 1,
                      texture.size_2d.height + 1);
  if (vertex_shader && IsUserInterfaceShader(vertex_shader->ucode_data_hash())) {
    line += IsUserInterfaceBackground(*vertex_shader) ? " background" : " element";
  }
  uint32_t base = regs.Get<reg::SQ_VS_CONST>().base;
  for (uint32_t i = 0; i < 8; ++i) {
    line += i ? "," : " c=";
    for (uint32_t j = 0; j < 4; ++j) {
      line += fmt::format("{}{:.4g}", j ? " " : "",
                          regs.Get<float>(rex::graphics::XE_GPU_REG_SHADER_CONSTANT_000_X + (base + i) * 4 + j));
    }
  }
  if (vertex_shader) {
    for (const Shader::VertexBinding& binding : vertex_shader->vertex_bindings()) {
      xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(binding.fetch_constant);
      line += fmt::format(" vb{}(stride={})=", binding.fetch_constant, binding.stride_words * 4);
      const auto* data = memory_->TranslatePhysical<const uint32_t*>(fetch.address << 2);
      uint32_t count = std::min<uint32_t>(fetch.size, std::min<uint32_t>(binding.stride_words * 4, 32));
      for (uint32_t i = 0; data && i < count; ++i) {
        line += fmt::format("{:.4g} ", std::bit_cast<float>(xenos::GpuSwap(data[i], fetch.endian)));
      }
    }
  }
  std::ofstream file(std::filesystem::path(directory) / fmt::format("draws_{:06}.txt", frame), std::ios::app);
  file << line << "\n";
}

bool PlumeCommandProcessor::Draw() {
  const rex::graphics::RegisterFile& regs = *register_file_;
  PlumeRenderer& renderer = plume_graphics_system_->renderer();
  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  Shader* vertex_shader = active_vertex_shader();
  if (!vertex_shader) {
    return Skip(kSkipNoVertexShader);
  }
  bool polygonal = draw_util::IsPrimitivePolygonal(regs);
  if (!draw_util::IsRasterizationPotentiallyDone(regs, polygonal)) {
    // Memory export only, not supported yet.
    return Skip(kSkipNoRasterization);
  }
  Shader* pixel_shader = nullptr;
  if (edram_mode == xenos::EdramMode::kColorDepth) {
    pixel_shader = active_pixel_shader();
    if (pixel_shader && !draw_util::IsPixelShaderNeededWithRasterization(*pixel_shader, regs)) {
      pixel_shader = nullptr;
    }
  }
  // New shaders are compiled in the background; by default the draw waits for
  // them (a short stall the first time a shader is seen) rather than being
  // skipped (missing objects for a moment).
  auto get_compiled = [&](const Shader* shader) {
    return REXCVAR_GET(plume_async_shaders)
               ? shader_cache_->Find(shader->ucode_data_hash())
               : shader_cache_->Wait(shader->ucode_data_hash(), std::chrono::seconds(5));
  };
  const CompiledShader* vertex_compiled = get_compiled(vertex_shader);
  const CompiledShader* pixel_compiled = pixel_shader ? get_compiled(pixel_shader) : nullptr;
  if (!vertex_compiled || !vertex_compiled->is_valid ||
      (pixel_shader && (!pixel_compiled || !pixel_compiled->is_valid))) {
    // Still compiling (or failed).
    return Skip(kSkipShaderNotReady);
  }

  renderer.command_list();
  PrimitiveProcessor::ProcessingResult primitive;
  if (!primitive_processor_->Process(primitive) || !primitive.host_draw_vertex_count ||
      primitive.host_vertex_shader_type != Shader::HostVertexShaderType::kVertex) {
    return Skip(kSkipPrimitive);
  }
  if (primitive.index_buffer_type == PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA) {
    shared_memory_->MarkRead(primitive.guest_index_base,
                             primitive.host_draw_vertex_count *
                                 (primitive.host_index_format == xenos::IndexFormat::kInt32 ? 4 : 2));
  }

  // Render targets.
  reg::RB_DEPTHCONTROL depth_control = draw_util::GetNormalizedDepthControl(regs);
  uint32_t color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(regs, pixel_shader->writes_color_targets()) : 0;
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  RenderTargetCache::Binding targets;
  if (!render_target_cache_->Update(regs, color_mask,
                                    depth_control.z_enable || depth_control.stencil_enable,
                                    scissor.offset[1] + scissor.extent[1], targets)) {
    return Skip(kSkipRenderTargets);
  }
  color_mask &= (1u << (targets.color_count * 4)) - 1;

  // Vertex buffers, requested at once (several bindings often share one).
  std::pair<uint32_t, uint32_t> vertex_ranges[32];
  size_t vertex_range_count = 0;
  for (const Shader::VertexBinding& binding : vertex_shader->vertex_bindings()) {
    xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(binding.fetch_constant);
    if (fetch.type != xenos::FetchConstantType::kVertex || !fetch.size) {
      continue;
    }
    std::pair<uint32_t, uint32_t> range(fetch.address << 2, fetch.size << 2);
    if (std::find(vertex_ranges, vertex_ranges + vertex_range_count, range) ==
            vertex_ranges + vertex_range_count &&
        vertex_range_count < std::size(vertex_ranges)) {
      vertex_ranges[vertex_range_count++] = range;
    }
  }
  shared_memory_->RequestRanges(vertex_ranges, vertex_range_count);
  for (size_t i = 0; i < vertex_range_count; ++i) {
    shared_memory_->MarkRead(vertex_ranges[i].first, vertex_ranges[i].second);
  }

  // System constants and textures.
  SystemConstants system = {};
  auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  system.flags = (vte.vtx_xy_fmt ? 1u : 0u) | (vte.vtx_z_fmt ? 2u : 0u) | (vte.vtx_w0_fmt ? 0u : 4u);
  system.vertex_index_offset = int32_t(regs.Get<reg::VGT_INDX_OFFSET>().indx_offset << 8) >> 8;
  if (pixel_shader) {
    uint32_t param_gen = UINT32_MAX;
    pixel_shader->GetInterpolatorInputMask(regs.Get<reg::SQ_PROGRAM_CNTL>(),
                                           regs.Get<reg::SQ_CONTEXT_MISC>(), param_gen);
    system.ps_param_gen = param_gen == UINT32_MAX ? 0 : param_gen + 1;
  }
  auto color_control = regs.Get<reg::RB_COLORCONTROL>();
  system.alpha_test = color_control.alpha_test_enable ? uint32_t(color_control.alpha_func) : 7;
  std::memcpy(&system.alpha_ref, &regs.values[rex::graphics::XE_GPU_REG_RB_ALPHA_REF], sizeof(float));
  system.vertex_index_endian = uint32_t(primitive.host_shader_index_endian);
  system.resolution_scale = float(render_target_cache_->scale());
  for (uint32_t i = 0; i < 4; ++i) {
    system.blend_control[i] = regs.values[reg::RB_BLENDCONTROL::rt_register_indices[i]];
  }
  draw_util::ViewportInfo viewport;
  uint32_t scale = render_target_cache_->scale();
  draw_util::GetHostViewportInfo(regs, scale, scale, true, 16384, 16384, false, depth_control, false, true,
                                 pixel_shader && pixel_shader->writes_depth(), viewport);
  for (uint32_t i = 0; i < 3; ++i) {
    system.ndc_scale[i] = viewport.ndc_scale[i];
    system.ndc_offset[i] = viewport.ndc_offset[i];
  }
  // Ultrawide: the picture is stretched at presentation, so what the game draws
  // in 2D for 16:9 is narrowed. Only on the screen, not on offscreen textures.
  float narrowing = (16.0f / 9.0f) / PictureAspectRatio();
  float viewport_shift = 0.0f;  // In host pixels.
  if (narrowing != 1.0f && IsPartialScreenViewport(regs)) {
    // A 3D view inside a 2D frame (character select): moved with the frame. Its
    // projection is already wider, so its contents keep their size.
    float center = kScreenWidth * 0.5f;
    float shift = (1.0f - narrowing) *
                  (center - regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_XOFFSET));
    viewport_shift = std::round(shift * float(scale));
    // The edges at the sides of the surface (screen or tile, the tiles meet at
    // the center) are not edges of the view.
    int32_t window = regs.Get<reg::PA_SC_WINDOW_OFFSET>().window_x_offset;
    int32_t surface = int32_t(regs.Get<reg::RB_SURFACE_INFO>().surface_pitch);
    int32_t left = int32_t(scissor.offset[0]);
    int32_t right = left + int32_t(scissor.extent[0]);
    auto narrow = [&](int32_t x) {
      float narrowed = center + (float(x - window) - center) * narrowing;
      return std::clamp(int32_t(std::lround(narrowed)) + window, 0, surface);
    };
    if (right > left) {
      left = left > 0 ? narrow(left) : left;
      right = right < surface ? narrow(right) : right;
      scissor.offset[0] = uint32_t(left);
      scissor.extent[0] = uint32_t(std::max(right - left, 0));
    }
  }
  if (narrowing != 1.0f &&
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_XSCALE) == 640.0f &&
      regs.Get<float>(rex::graphics::XE_GPU_REG_PA_CL_VPORT_YSCALE) == -360.0f) {
    if (IsUserInterfaceShader(vertex_shader->ucode_data_hash())) {
      system.ndc_scale[3] = IsUserInterfaceBackground(*vertex_shader) ? -narrowing : narrowing;
    } else if (pixel_shader && pixel_shader->ucode_data_hash() == kVideoPixelShader) {
      system.ndc_scale[0] *= narrowing;  // Movies: black bars at the sides.
    }
  }
  auto bind_textures = [&](const CompiledShader& compiled, uint32_t (*out)[2]) {
    for (size_t i = 0; i < compiled.texture_slots.size(); ++i) {
      const auto& slot = compiled.texture_slots[i];
      texture_cache_->Bind(regs.GetTextureFetch(slot.fetch_constant), slot.dimension, out[i][0],
                           out[i][1]);
    }
  };
  bind_textures(*vertex_compiled, system.vertex_textures);
  if (pixel_compiled) {
    bind_textures(*pixel_compiled, system.pixel_textures);
  }

  // Constant blocks.
  // Float constants: from the shader's base up to the last register it reads
  // (all 256 with relative addressing), straight from the registers.
  auto write_floats = [&](Block block, const Shader& shader, uint32_t base) -> uint32_t {
    const Shader::ConstantRegisterMap& map = shader.constant_register_map();
    uint32_t count = 0;
    if (map.float_dynamic_addressing || REXCVAR_GET(plume_full_float_constants)) {
      count = 256;
    } else {
      for (uint32_t i = 4; i-- > 0;) {
        if (map.float_bitmap[i]) {
          count = i * 64 + 64 - uint32_t(std::countl_zero(map.float_bitmap[i]));
          break;
        }
      }
    }
    base = std::min(base, 511u);
    count = std::min(count, 512u - base);
    if (!count) {
      return 0;
    }
    return WriteBlock(block, &regs.values[rex::graphics::XE_GPU_REG_SHADER_CONSTANT_000_X + base * 4],
                      count * 16);
  };
  uint32_t bool_loop[40];
  std::memcpy(bool_loop, &regs.values[rex::graphics::XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031], 8 * 4);
  std::memcpy(bool_loop + 8, &regs.values[rex::graphics::XE_GPU_REG_SHADER_CONSTANT_LOOP_00], 32 * 4);
  uint32_t push[8] = {
      WriteBlock(kBlockSystem, &system, sizeof(system)),
      write_floats(kBlockVertexFloat, *vertex_shader, regs.Get<reg::SQ_VS_CONST>().base),
      pixel_compiled ? write_floats(kBlockPixelFloat, *pixel_shader, regs.Get<reg::SQ_PS_CONST>().base)
                     : 0,
      WriteBlock(kBlockBoolLoop, bool_loop, sizeof(bool_loop)),
      WriteBlock(kBlockFetch, &regs.values[rex::graphics::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], 192 * 4),
  };
  for (uint32_t i = 0; i < 5; ++i) {
    if (push[i] == UINT32_MAX) {
      return Skip(kSkipConstantsFull);
    }
  }

  // Pipeline.
  PipelineCache::Description description = {};
  description.vertex_shader = vertex_shader->ucode_data_hash();
  description.pixel_shader = pixel_shader ? pixel_shader->ucode_data_hash() : 0;
  description.primitive_type = primitive.host_primitive_type;
  description.color_count = targets.color_count;
  for (uint32_t i = 0; i < targets.color_count; ++i) {
    description.color_formats[i] = targets.color[i]->format;
    description.blend_control[i] = regs.values[reg::RB_BLENDCONTROL::rt_register_indices[i]];
  }
  description.has_depth = targets.depth != nullptr;
  description.sample_count = targets.samples;
  // Alpha to coverage (alpha to mask), with MSAA only.
  description.alpha_to_coverage = targets.samples > 1 && color_control.alpha_to_mask_enable;
  description.color_mask = color_mask;
  description.depth_control = depth_control.value;
  description.stencil_ref_mask = regs.values[rex::graphics::XE_GPU_REG_RB_STENCILREFMASK];
  description.stencil_ref_mask_bf = regs.values[rex::graphics::XE_GPU_REG_RB_STENCILREFMASK_BF];
  if (polygonal && primitive.host_primitive_type != xenos::PrimitiveType::kRectangleList) {
    auto mode = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    if (mode.cull_front && mode.cull_back) {
      return Skip(kSkipCulled);
    }
    description.cull_mode = mode.cull_front | (mode.cull_back << 1) | (mode.face << 2);
  }
  // Polygon offset (coplanar geometry such as decals and layered scenery), as
  // in the SDK: the face that is drawn, in Direct3D integer units for the
  // guest depth format, and the slope for host pixels.
  if (targets.depth) {
    float polygon_offset_scale, polygon_offset;
    draw_util::GetPreferredFacePolygonOffset(regs, polygonal, polygon_offset_scale, polygon_offset);
    description.depth_bias = draw_util::GetD3D10IntegerPolygonOffset(
        regs.Get<reg::RB_DEPTH_INFO>().depth_format, polygon_offset);
    description.depth_bias_slope_scaled = polygon_offset_scale *
                                          xenos::kPolygonOffsetScaleSubpixelUnit *
                                          float(render_target_cache_->scale());
  }
  plume::RenderPipeline* pipeline =
      pipeline_cache_->GetPipeline(description, *vertex_compiled, pixel_compiled);
  if (!pipeline) {
    return Skip(kSkipPipeline);
  }

  // Draw, setting only the state that changed.
  shared_memory_->FinishUploads();
  plume::RenderCommandList* list = renderer.command_list();
  if (bound_.frame != renderer.frame_number()) {
    bound_ = BoundState();
    bound_.frame = renderer.frame_number();
  }
  if (bound_.framebuffer != targets.framebuffer) {
    if (renderer.profiling()) {
      // A segment per render target set (a render pass on Vulkan).
      std::string label = "draws";
      for (uint32_t i = 0; i < targets.color_count; ++i) {
        label += fmt::format(" rt{} fmt{}", i, uint32_t(targets.color[i]->format));
      }
      if (targets.depth) {
        label += " depth";
      }
      label += fmt::format(" {}x{} {}x", targets.width, targets.height, targets.samples);
      renderer.ProfileMark(label);
    }
    list->setFramebuffer(targets.framebuffer);
    bound_.framebuffer = targets.framebuffer;
  }
  if (!bound_.layout) {
    // Binding the layout unbinds the descriptor sets (Direct3D 12 root signature).
    list->setGraphicsPipelineLayout(pipeline_cache_->layout());
    list->setGraphicsDescriptorSet(frame_sets_[renderer.frame_slot()].get(), 0);
    for (uint32_t i = 0; i < TextureCache::kSetCount; ++i) {
      list->setGraphicsDescriptorSet(texture_cache_->descriptor_set(TextureCache::DescriptorSet(i)),
                                     1 + i);
    }
    bound_.layout = true;
    bound_.push_valid = false;
  }
  if (bound_.pipeline != pipeline) {
    list->setPipeline(pipeline);
    bound_.pipeline = pipeline;
  }
  if (!bound_.push_valid || std::memcmp(bound_.push, push, sizeof(push))) {
    list->setGraphicsPushConstants(0, push);
    std::memcpy(bound_.push, push, sizeof(push));
    bound_.push_valid = true;
  }
  plume::RenderViewport host_viewport(float(viewport.xy_offset[0]) + viewport_shift, float(viewport.xy_offset[1]),
                                      float(viewport.xy_extent[0]), float(viewport.xy_extent[1]),
                                      viewport.z_min, viewport.z_max);
  if (!bound_.viewport_valid || std::memcmp(&bound_.viewport, &host_viewport, sizeof(host_viewport))) {
    list->setViewports(host_viewport);
    bound_.viewport = host_viewport;
    bound_.viewport_valid = true;
  }
  int32_t scissor_right =
      int32_t(std::min((scissor.offset[0] + scissor.extent[0]) * scale, targets.width));
  int32_t scissor_bottom =
      int32_t(std::min((scissor.offset[1] + scissor.extent[1]) * scale, targets.height));
  plume::RenderRect host_scissor(int32_t(scissor.offset[0] * scale), int32_t(scissor.offset[1] * scale),
                                 scissor_right, scissor_bottom);
  if (!bound_.scissor_valid || std::memcmp(&bound_.scissor, &host_scissor, sizeof(host_scissor))) {
    list->setScissors(host_scissor);
    bound_.scissor = host_scissor;
    bound_.scissor_valid = true;
  }
  uint32_t count = primitive.host_draw_vertex_count;
  if (primitive.index_buffer_type == PrimitiveProcessor::ProcessedIndexBufferType::kNone) {
    list->drawInstanced(count, 1, 0, 0);
    return true;
  }
  bool is_32bit = primitive.host_index_format == xenos::IndexFormat::kInt32;
  uint32_t index_size = is_32bit ? 4 : 2;
  plume::RenderFormat index_format = is_32bit ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT;
  plume::RenderIndexBufferView view;
  uint32_t first_index = 0;
  if (primitive.index_buffer_type == PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA &&
      !(primitive.guest_index_base & (index_size - 1))) {
    // Indices from guest memory: the whole shared memory as one view, which
    // stays bound across draws, with the guest address as the first index.
    view = plume::RenderIndexBufferView(plume::RenderBufferReference(shared_memory_->buffer(), 0),
                                        PlumeSharedMemory::kBufferSize, index_format);
    first_index = primitive.guest_index_base / index_size;
  } else {
    plume::RenderBufferReference index_buffer =
        primitive.index_buffer_type == PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA
            ? plume::RenderBufferReference(shared_memory_->buffer(), primitive.guest_index_base)
            : primitive_processor_->GetIndexBuffer(primitive);
    if (!index_buffer.ref) {
      return Skip(kSkipIndexBuffer);
    }
    view = plume::RenderIndexBufferView(index_buffer, count * index_size, index_format);
  }
  if (!bound_.index_valid || bound_.index.buffer.ref != view.buffer.ref ||
      bound_.index.buffer.offset != view.buffer.offset || bound_.index.size != view.size ||
      bound_.index.format != view.format) {
    list->setIndexBuffer(&view);
    bound_.index = view;
    bound_.index_valid = true;
  }
  list->drawIndexedInstanced(count, 1, first_index, 0, 0);
  return true;
}

bool PlumeCommandProcessor::IssueCopy() {
  ++copies_;
  plume_graphics_system_->renderer().command_list();
  auto start = std::chrono::steady_clock::now();
  plume_graphics_system_->renderer().ProfileMark("resolves and clears");
  uint32_t gpu_begin = plume_graphics_system_->renderer().WriteTimestamp();
  draw_util::ResolveInfo info;
  if (draw_util::GetResolveInfo(*register_file_, *memory_, 1, 1, false, false, info)) {
    render_target_cache_->Resolve(*register_file_, info);
  }
  plume_graphics_system_->renderer().AddResolveTime(gpu_begin,
                                                    plume_graphics_system_->renderer().WriteTimestamp());
  copy_time_ += std::chrono::steady_clock::now() - start;
  // Resolves set their own framebuffer, pipeline and layout.
  bound_ = BoundState();
  return true;
}

void PlumeCommandProcessor::IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                                      uint32_t frontbuffer_height) {
  ++frames_;
  auto start = std::chrono::steady_clock::now();
  shared_memory_->EndFrame();
  RenderTargetCache::Resolved* frontbuffer = render_target_cache_->FindResolved(frontbuffer_ptr);
  if (plume_graphics_system_->renderer().EndFrame(frontbuffer ? &frontbuffer->texture : nullptr,
                                                  frontbuffer_width * render_target_cache_->scale(),
                                                  frontbuffer_height * render_target_cache_->scale(),
                                                  // The display reads memory with red and
                                                  // blue swapped, as resolves write it.
                                                  false)) {
    ++presented_;
  }
  swap_time_ += std::chrono::steady_clock::now() - start;
  bound_ = BoundState();
  primitive_processor_->EndFrame();
  texture_cache_->EndFrame();
  for (BlockState& block : blocks_) {
    block.offset = UINT32_MAX;
  }
  LogStats();
}

void PlumeCommandProcessor::LogStats() {
  auto now = std::chrono::steady_clock::now();
  double seconds = std::chrono::duration<double>(now - stats_start_).count();
  if (seconds < 5.0) {
    return;
  }
  double frames = frames_ ? double(frames_) : 1.0;
  REXLOG_INFO(
      "Plume ({}): {:.1f} guest FPS, {:.0f}/{:.0f} draws done and {:.1f} resolves per frame, {} "
      "presented; {} shaders ({} compiled, {} from disk, {} failed, {} pending), {} pipelines",
      plume_graphics_system_->renderer().backend_name(), double(frames_) / seconds,
      double(draws_done_) / frames, double(draws_) / frames, double(copies_) / frames, presented_,
      shaders_.size(), shader_cache_->stats().compiled.load(), shader_cache_->stats().loaded.load(),
      shader_cache_->stats().failed.load(), shader_cache_->pending_builds(),
      pipeline_cache_->pipeline_count());
  REXLOG_INFO("Plume: {} textures, {} of {} texture indices in use", texture_cache_->texture_count(),
              texture_cache_->indices_in_use(), TextureCache::kMaxTextures);
  auto per_frame_ms = [&](std::chrono::nanoseconds time) {
    return std::chrono::duration<double, std::milli>(time).count() / frames;
  };
  REXLOG_INFO(
      "Plume: per frame {:.2f} ms draws, {:.2f} ms resolves, {:.2f} ms submit and present, {:.2f} "
      "ms waiting for the GPU",
      per_frame_ms(draw_time_), per_frame_ms(copy_time_), per_frame_ms(swap_time_),
      per_frame_ms(plume_graphics_system_->renderer().TakeGpuWaitTime()));
  draw_time_ = copy_time_ = swap_time_ = std::chrono::nanoseconds(0);
  PlumeRenderer::GpuTimes gpu = plume_graphics_system_->renderer().TakeGpuTimes();
  if (gpu.frames) {
    double gpu_frames = double(gpu.frames);
    REXLOG_INFO("Plume: GPU per frame {:.2f} ms, of which {:.2f} ms resolves and {:.2f} ms presentation; "
                "submission to completion {:.2f} ms ({} frames waited for)",
                double(gpu.frame_ns) / 1e6 / gpu_frames, double(gpu.resolve_ns) / 1e6 / gpu_frames,
                double(gpu.present_ns) / 1e6 / gpu_frames,
                gpu.latency_frames ? double(gpu.latency_ns) / 1e6 / double(gpu.latency_frames) : 0.0,
                gpu.latency_frames);
  }
  std::string profile = plume_graphics_system_->renderer().TakeProfile();
  if (!profile.empty()) {
    REXLOG_INFO("Plume: GPU profile per frame (time, segments, what):{}", profile);
  }
  static const char* const kSkipNames[kSkipCount] = {
      "no vertex shader", "no rasterization", "shader not ready", "primitive", "render targets",
      "constants full", "culled", "pipeline", "index buffer"};
  std::string skipped;
  for (uint32_t i = 0; i < kSkipCount; ++i) {
    if (skipped_[i]) {
      skipped += fmt::format(" {} {},", kSkipNames[i], skipped_[i]);
    }
    skipped_[i] = 0;
  }
  if (!skipped.empty()) {
    skipped.pop_back();
    uint64_t* reasons = render_target_cache_->skip_reasons;
    if (reasons[0] + reasons[1] + reasons[2] + reasons[3]) {
      skipped += fmt::format(" (render targets: {} no pitch, {} color target, {} depth target, {} nothing to write)",
                             reasons[0], reasons[1], reasons[2], reasons[3]);
    }
    std::fill(reasons, reasons + RenderTargetCache::kSkipReasonCount, 0);
    REXLOG_INFO("Plume: skipped draws:{}", skipped);
  }
  std::string placeholders = texture_cache_->TakePlaceholderStats();
  if (!placeholders.empty()) {
    REXLOG_INFO("Plume: placeholder textures:{}", placeholders);
  }
  frames_ = draws_ = draws_done_ = copies_ = presented_ = 0;
  stats_start_ = now;
}

}  // namespace hajinmon::renderer
