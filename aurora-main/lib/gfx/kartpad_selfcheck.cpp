#include "kartpad_selfcheck.hpp"

#include "common.hpp"
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace aurora::gx {
bool kartpad_matrix_rows() noexcept; // shader.cpp
} // namespace aurora::gx
namespace aurora::gfx::kartpad_selfcheck {
namespace {
Module Log("aurora::gfx::selfcheck");

using Clock = std::chrono::steady_clock;
constexpr auto SettleTime = std::chrono::seconds(20); // past boot, menus and first shader compiles
constexpr auto RetryDelay = std::chrono::seconds(10);
constexpr auto StaleTime = std::chrono::seconds(10);  // a recorded check whose frame never rendered
constexpr auto MappingStaleTime = std::chrono::seconds(20); // a readback callback that never fired
constexpr unsigned MaxAttempts = 10;
// Fewer covered pixels than this cannot tell a broken draw from a working one (a missing or
// white model still differs in every covered pixel, well past the 16-pixel mismatch floor).
constexpr uint64_t MinDrawnPixels = 32;
constexpr int MaxDraws = 6;
constexpr uint8_t SentinelR = 17;
constexpr uint8_t SentinelG = 34;
constexpr uint8_t SentinelB = 51;

enum class State { Waiting, Recorded, Captured, Encoded, Mapping, Done };

struct Shared {
  std::mutex mutex;
  State state = State::Waiting;
  Clock::time_point readyAt{};
  Clock::time_point stateSince{};
  unsigned attempts = 0;
  uint32_t generation = 0;
  bool wantGeometryDiag = false;
  // [0] as the game drew it, [1] the other vertex layout, [2] optional constant (switch) matrix
  // lookup, followed by up to 3 optional geometry-isolation passes when a prior attempt drew 0 px.
  gx::DrawData draws[MaxDraws]{};
  bool sentinelClear[MaxDraws]{};
  int count = 2;
  int constantSlot = -1;
  int diagNoCullSlot = -1;
  int diagFirstBoneSlot = -1;
  int diagSmallUboSlot = -1;
  CpuBounds cpuBounds{};
  bool hasCpuBounds = false;
  bool mainRepacked = false;
  uint32_t vertices = 0;
  Viewport viewport{};
  bool hasViewport = false;
  ClipRect scissor{};
  bool hasScissor = false;
  wgpu::Extent3D size{};
  uint32_t samples = 1;
  uint32_t bytesPerRow = 0;
  wgpu::Buffer readback[MaxDraws];
  int mapped = 0;
  bool mapFailed = false;
};

Shared& shared() {
  static Shared s;
  return s;
}

// Set once the check is finished, so the per-draw question costs one load afterwards.
std::atomic<bool> g_finished{false};

bool env_is(const char* name, const char* value) {
  const char* v = std::getenv(name);
  return v != nullptr && std::strcmp(v, value) == 0;
}

void set_state(Shared& s, State state) {
  s.state = state;
  s.stateSince = Clock::now();
  if (state == State::Done) g_finished.store(true, std::memory_order_relaxed);
}

// Back to waiting for another draw, unless the attempts are used up. One short line per attempt,
// so a log shows where the check stopped.
void retry(Shared& s, const char* reason) {
  Log.info("KartPad draw self-check: attempt={} retry reason={}{}", s.attempts, reason,
           s.attempts >= MaxAttempts ? " result=inconclusive" : "");
  set_state(s, s.attempts >= MaxAttempts ? State::Done : State::Waiting);
  s.readyAt = Clock::now() + RetryDelay;
}

void compare(Shared& s) {
  const uint32_t w = s.size.width;
  const uint32_t h = s.size.height;
  const uint64_t bytes = uint64_t(s.bytesPerRow) * h;
  const uint8_t* image[MaxDraws]{};
  for (int k = 0; k < s.count; ++k) {
    image[k] = static_cast<const uint8_t*>(s.readback[k].GetConstMappedRange(0, bytes));
  }
  const auto colorFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  const bool bgra = colorFormat == wgpu::TextureFormat::BGRA8Unorm ||
                    colorFormat == wgpu::TextureFormat::BGRA8UnormSrgb;
  const bool srgb = colorFormat == wgpu::TextureFormat::RGBA8UnormSrgb ||
                    colorFormat == wgpu::TextureFormat::BGRA8UnormSrgb;
  const auto encodeChannel = [srgb](uint8_t linearByte) -> uint8_t {
    if (!srgb) return linearByte;
    const double l = linearByte / 255.0;
    const double s = l <= 0.0031308 ? (12.92 * l) : (1.055 * std::pow(l, 1.0 / 2.4) - 0.055);
    return static_cast<uint8_t>(std::clamp(std::lround(s * 255.0), 0L, 255L));
  };
  const uint8_t sentR = encodeChannel(SentinelR);
  const uint8_t sentG = encodeChannel(SentinelG);
  const uint8_t sentB = encodeChannel(SentinelB);
  const uint8_t sent0 = bgra ? sentB : sentR;
  const uint8_t sent1 = sentG;
  const uint8_t sent2 = bgra ? sentR : sentB;
  // Covered pixels per image, and how many pixels of image k differ from the game's image [0].
  uint64_t drawn[MaxDraws]{}, differing[MaxDraws]{}, strong[MaxDraws]{};
  bool readable = true;
  for (int k = 0; k < s.count; ++k) readable = readable && image[k] != nullptr;
  if (readable) {
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        const uint64_t at = uint64_t(y) * s.bytesPerRow + x * 4;
        const uint8_t* game = image[0] + at;
        for (int k = 0; k < s.count; ++k) {
          const uint8_t* p = image[k] + at;
          if (s.sentinelClear[k]) {
            const bool changed = std::abs(int(p[0]) - int(sent0)) > 1 ||
                                 std::abs(int(p[1]) - int(sent1)) > 1 ||
                                 std::abs(int(p[2]) - int(sent2)) > 1;
            drawn[k] += changed;
            continue;
          }
          drawn[k] += (p[0] | p[1] | p[2] | p[3]) != 0;
          if (k == 0) continue;
          int maxDiff = 0;
          for (int c = 0; c < 4; ++c) maxDiff = std::max(maxDiff, std::abs(int(game[c]) - int(p[c])));
          differing[k] += maxDiff != 0;
          strong[k] += maxDiff > 16;
        }
      }
    }
  }
  for (int k = 0; k < s.count; ++k) s.readback[k].Unmap();
  const auto differs = [&](int k) {
    return k >= 0 && strong[k] > std::max<uint64_t>(16, std::max(drawn[0], drawn[k]) / 100);
  };
  const uint64_t drawnConstant = s.constantSlot >= 0 ? drawn[s.constantSlot] : 0;
  const uint64_t most = std::max({drawn[0], drawn[1], drawnConstant});
  const bool tooSmall = most < MinDrawnPixels;
  // mismatch: the vertex layout changes the picture. indexing: the layouts agree, but the constant
  // matrix lookup draws something different (e.g. a body that the indexed lookup leaves out).
  const char* result = tooSmall                                          ? "inconclusive"
                       : differs(1)                                      ? "mismatch"
                       : (s.constantSlot >= 0 && differs(s.constantSlot)) ? "indexing"
                                                                         : "match";
  const std::string constant = s.constantSlot >= 0
                                   ? fmt::format("drawn_constant={} constant_differing={}", drawn[s.constantSlot],
                                                 strong[s.constantSlot])
                                   : "drawn_constant=n/a";
  std::string diagExtra;
  if (most == 0 || s.diagNoCullSlot >= 0 || s.diagFirstBoneSlot >= 0 || s.diagSmallUboSlot >= 0) {
    if (s.diagNoCullSlot >= 0) diagExtra += fmt::format(" diag_nocull={}", drawn[s.diagNoCullSlot]);
    if (s.diagFirstBoneSlot >= 0) diagExtra += fmt::format(" diag_firstbone={}", drawn[s.diagFirstBoneSlot]);
    if (s.diagSmallUboSlot >= 0) diagExtra += fmt::format(" diag_smallubo={}", drawn[s.diagSmallUboSlot]);
    if (s.hasCpuBounds) {
      const auto& b = s.cpuBounds;
      diagExtra += fmt::format(" cpu_bounds=(sampled={} valid={} infrustum={} bone0={} x=[{:.2f},{:.2f}] y=[{:.2f},{:.2f}] z=[{:.2f},{:.2f}])",
                               b.sampled, b.valid, b.inFrustum, b.firstPnMtx, b.minX, b.maxX, b.minY, b.maxY, b.minZ,
                               b.maxZ);
    }
  }
  Log.info("KartPad draw self-check: adapter_qualcomm={} adreno={} native_uniforms={} matrix_rows={} game_layout={} vertices={} "
           "target={}x{}x{} "
           "drawn_game={} drawn_other={} differing={} strongly_differing={} {}{} attempt={} result={}",
           webgpu::g_adapterIsQualcomm, webgpu::g_adapterAdrenoModel, webgpu::g_nativeUniformBuffers,
           gx::kartpad_matrix_rows(),
           s.mainRepacked ? "cpu_repack" : "shader_fetch", s.vertices, w, h, s.samples, drawn[0], drawn[1],
           differing[1], strong[1], constant, diagExtra, s.attempts, result);
  for (auto& buffer : s.readback) buffer = {};
  if (most == 0) {
    s.wantGeometryDiag = true;
  }
  if (tooSmall) {
    retry(s, most == 0 ? "nothing_drawn" : "too_small"); // off screen, culled or tiny; try another draw
  } else {
    set_state(s, State::Done);
  }
}
} // namespace

bool wanted() noexcept {
  static const bool disabled = env_is("KARTPAD_DRAW_SELFCHECK", "0");
  if (disabled || g_finished.load(std::memory_order_relaxed)) return false;
  // Release readback buffers AFTER dropping s.mutex: destroying a buffer with a pending
  // AllowSpontaneous MapAsync synchronously fires the cancellation callback, which locks s.mutex.
  wgpu::Buffer buffersToRelease[MaxDraws];
  auto& s = shared();
  std::lock_guard lock(s.mutex);
  const auto now = Clock::now();
  if ((s.state == State::Recorded || s.state == State::Captured || s.state == State::Encoded) &&
      now - s.stateSince > StaleTime) {
    for (int k = 0; k < MaxDraws; ++k) {
      buffersToRelease[k] = std::move(s.readback[k]);
      s.readback[k] = {};
    }
    ++s.generation;
    retry(s, s.state == State::Recorded   ? "not_rendered"
             : s.state == State::Captured ? "not_encoded"
                                          : "not_submitted");
  } else if (s.state == State::Mapping && now - s.stateSince > MappingStaleTime) {
    for (int k = 0; k < MaxDraws; ++k) {
      buffersToRelease[k] = std::move(s.readback[k]);
      s.readback[k] = {};
    }
    ++s.generation;
    retry(s, "mapping_timeout");
  }
  if (s.state != State::Waiting || s.attempts >= MaxAttempts) return false;
  if (s.readyAt == Clock::time_point{}) {
    s.readyAt = now + SettleTime;
    Log.info("KartPad draw self-check: armed, first character draw seen");
    return false;
  }
  return now >= s.readyAt;
}

bool need_geometry_diag() noexcept {
  auto& s = shared();
  std::lock_guard lock(s.mutex);
  return s.wantGeometryDiag;
}

void skipped(const char* reason) noexcept {
  static bool logged = false;
  if (logged) return;
  logged = true;
  Log.info("KartPad draw self-check: skipped a draw reason={}", reason);
}

namespace {
// Test hook only: `adb shell setprop debug.kartpad.selfcheck_break 1` (or 2) before launch.
// 1 corrupts the other-layout copy; 2 leaves both layout copies empty, as on the S24 Ultra (#104),
// so only the constant-lookup copy draws.
int break_mode() noexcept {
  static const int value = [] {
#if defined(__ANDROID__)
    char prop[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kartpad.selfcheck_break", prop) > 0) {
      if (std::strcmp(prop, "1") == 0) return 1;
      if (std::strcmp(prop, "2") == 0) return 2;
    }
#endif
    return env_is("KARTPAD_DRAW_SELFCHECK_BREAK", "1") ? 1 : env_is("KARTPAD_DRAW_SELFCHECK_BREAK", "2") ? 2 : 0;
  }();
  return value;
}
} // namespace

bool break_twin() noexcept { return break_mode() == 1; }

void record(const gx::DrawData& main, const gx::DrawData& twin, const gx::DrawData* constant, bool mainRepacked,
            uint32_t vertices, const gx::DrawData* diagNoCull, const gx::DrawData* diagFirstBone,
            const gx::DrawData* diagSmallUbo, const CpuBounds* cpuBounds) {
  auto& s = shared();
  {
    std::lock_guard lock(s.mutex);
    if (s.state != State::Waiting) return;
    for (int i = 0; i < MaxDraws; ++i) s.sentinelClear[i] = false;
    s.draws[0] = main;
    s.draws[1] = twin;
    s.count = 2;
    s.constantSlot = -1;
    s.diagNoCullSlot = -1;
    s.diagFirstBoneSlot = -1;
    s.diagSmallUboSlot = -1;
    if (constant != nullptr && s.count < MaxDraws) {
      s.constantSlot = s.count;
      s.draws[s.count++] = *constant;
    }
    if (diagNoCull != nullptr && s.count < MaxDraws) {
      s.diagNoCullSlot = s.count;
      s.sentinelClear[s.count] = true;
      s.draws[s.count++] = *diagNoCull;
    }
    if (diagFirstBone != nullptr && s.count < MaxDraws) {
      s.diagFirstBoneSlot = s.count;
      s.sentinelClear[s.count] = true;
      s.draws[s.count++] = *diagFirstBone;
    }
    if (diagSmallUbo != nullptr && s.count < MaxDraws) {
      s.diagSmallUboSlot = s.count;
      s.sentinelClear[s.count] = true;
      s.draws[s.count++] = *diagSmallUbo;
    }
    s.hasCpuBounds = cpuBounds != nullptr;
    if (cpuBounds != nullptr) s.cpuBounds = *cpuBounds;
    s.mainRepacked = mainRepacked;
    s.vertices = vertices;
    ++s.attempts;
    ++s.generation;
    set_state(s, State::Recorded);
  }
  push_selfcheck_marker();
}

void capture(const Viewport* viewport, const ClipRect* scissor, wgpu::Extent3D targetSize, uint32_t samples) {
  auto& s = shared();
  std::lock_guard lock(s.mutex);
  if (s.state != State::Recorded) return;
  s.hasViewport = viewport != nullptr;
  if (viewport != nullptr) s.viewport = *viewport;
  s.hasScissor = scissor != nullptr;
  if (scissor != nullptr) s.scissor = *scissor;
  s.size = targetSize;
  s.samples = samples;
  set_state(s, State::Captured);
}

void encode(const wgpu::CommandEncoder& cmd, const wgpu::BindGroup& staticBindGroup) {
  auto& s = shared();
  std::lock_guard lock(s.mutex);
  if (s.state != State::Captured) return;
  const uint32_t w = s.size.width;
  const uint32_t h = s.size.height;
  if (w == 0 || h == 0) {
    retry(s, "empty_target");
    return;
  }
  s.bytesPerRow = (w * 4 + 255) & ~255u;
  const auto colorFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  bool pipelinesReady = true;
  const auto make = [&](uint32_t samples, wgpu::TextureFormat format, wgpu::TextureUsage usage) {
    const wgpu::TextureDescriptor desc{
        .label = "KartPad self-check target",
        .usage = usage,
        .dimension = wgpu::TextureDimension::e2D,
        .size = {w, h, 1},
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = samples,
    };
    return webgpu::g_device.CreateTexture(&desc);
  };
  for (int k = 0; k < s.count; ++k) {
    const bool msaa = s.samples > 1;
    const auto color = make(s.samples, colorFormat,
                            wgpu::TextureUsage::RenderAttachment | (msaa ? wgpu::TextureUsage::None : wgpu::TextureUsage::CopySrc));
    const auto resolved = msaa ? make(1, colorFormat, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc) : color;
    const auto depth = make(s.samples, webgpu::g_graphicsConfig.depthFormat, wgpu::TextureUsage::RenderAttachment);
    const auto colorView = color.CreateView();
    const auto resolveView = msaa ? resolved.CreateView() : wgpu::TextureView{};
    const auto depthView = depth.CreateView();
    const wgpu::Color clearColor =
        s.sentinelClear[k]
            ? wgpu::Color{SentinelR / 255.0, SentinelG / 255.0, SentinelB / 255.0, 1.0}
            : wgpu::Color{0.0, 0.0, 0.0, 0.0};
    const std::array attachments{wgpu::RenderPassColorAttachment{
        .view = colorView,
        .resolveTarget = resolveView,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Store,
        .clearValue = clearColor,
    }};
    const wgpu::RenderPassDepthStencilAttachment depthAttachment{
        .view = depthView,
        .depthLoadOp = wgpu::LoadOp::Clear,
        .depthStoreOp = wgpu::StoreOp::Discard,
        .depthClearValue = gx::UseReversedZ ? 0.f : 1.f,
    };
    const wgpu::RenderPassDescriptor passDesc{
        .label = "KartPad self-check pass",
        .colorAttachmentCount = attachments.size(),
        .colorAttachments = attachments.data(),
        .depthStencilAttachment = &depthAttachment,
    };
    auto pass = cmd.BeginRenderPass(&passDesc);
    pass.SetBindGroup(0, staticBindGroup);
    pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
    if (s.hasViewport) {
      const auto& vp = s.viewport;
      // Same reversed-Z mapping as the main pass's SetViewport.
      float minDepth = std::clamp(gx::UseReversedZ ? 1.0f - vp.zfar : vp.znear, 0.0f, 1.0f);
      float maxDepth = std::clamp(gx::UseReversedZ ? 1.0f - vp.znear : vp.zfar, 0.0f, 1.0f);
      if (minDepth > maxDepth) minDepth = maxDepth;
      pass.SetViewport(vp.left, vp.top, vp.width, vp.height, minDepth, maxDepth);
    }
    if (s.hasScissor) {
      const auto& sc = s.scissor;
      const auto left = std::clamp(sc.x, 0, static_cast<int32_t>(w));
      const auto top = std::clamp(sc.y, 0, static_cast<int32_t>(h));
      const auto right = std::clamp(sc.x + sc.width, left, static_cast<int32_t>(w));
      const auto bottom = std::clamp(sc.y + sc.height, top, static_cast<int32_t>(h));
      pass.SetScissorRect(static_cast<uint32_t>(left), static_cast<uint32_t>(top),
                          static_cast<uint32_t>(right - left), static_cast<uint32_t>(bottom - top));
    }
    gx::DrawEncodeState state{};
    state.boundTextureBindGroup = gx::g_emptyTextureBindGroup.Get();
    // A pipeline that is not ready would leave one image empty and read as a mismatch, so the
    // binding is checked here and the attempt retried instead. Not waiting for it keeps the
    // check from stalling a frame while the other layout's shader compiles.
    if (break_mode() == 2 && k < 2) {
      // Test hook: leave this copy empty.
    } else if (bind_pipeline(s.draws[k].pipeline, pass, state.currentPipeline, false)) {
      gx::render(s.draws[k], pass, state, false);
    } else {
      pipelinesReady = false;
    }
    pass.End();

    const wgpu::BufferDescriptor bufferDesc{
        .label = "KartPad self-check readback",
        .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead,
        .size = uint64_t(s.bytesPerRow) * h,
    };
    s.readback[k] = webgpu::g_device.CreateBuffer(&bufferDesc);
    const wgpu::TexelCopyTextureInfo source{.texture = resolved};
    const wgpu::TexelCopyBufferInfo destination{
        .layout = {.offset = 0, .bytesPerRow = s.bytesPerRow, .rowsPerImage = h},
        .buffer = s.readback[k],
    };
    const wgpu::Extent3D extent{w, h, 1};
    cmd.CopyTextureToBuffer(&source, &destination, &extent);
  }
  if (pipelinesReady) {
    set_state(s, State::Encoded);
  } else {
    for (auto& buffer : s.readback) buffer = {};
    retry(s, "pipeline_not_ready");
  }
}

void after_submit() noexcept {
  auto& s = shared();
  wgpu::Buffer buffers[MaxDraws];
  int count = 0;
  uint64_t size = 0;
  uint32_t generation = 0;
  {
    std::lock_guard lock(s.mutex);
    if (s.state != State::Encoded) return;
    set_state(s, State::Mapping);
    s.mapped = 0;
    s.mapFailed = false;
    size = uint64_t(s.bytesPerRow) * s.size.height;
    count = s.count;
    generation = s.generation;
    for (int k = 0; k < count; ++k) buffers[k] = s.readback[k];
  }
  // Outside the lock: a spontaneous callback may run inside MapAsync and takes the lock itself.
  for (int k = 0; k < count; ++k) {
    buffers[k].MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::AllowSpontaneous,
                           [generation](wgpu::MapAsyncStatus status, wgpu::StringView) {
                             auto& sh = shared();
                             std::lock_guard inner(sh.mutex);
                             if (sh.state != State::Mapping || sh.generation != generation) return;
                             if (status != wgpu::MapAsyncStatus::Success) sh.mapFailed = true;
                             if (++sh.mapped < sh.count) return;
                             if (sh.mapFailed) {
                               Log.warn("KartPad draw self-check: readback failed");
                               for (auto& buffer : sh.readback) buffer = {};
                               set_state(sh, State::Done);
                               return;
                             }
                             compare(sh);
                           });
  }
}

} // namespace aurora::gfx::kartpad_selfcheck
