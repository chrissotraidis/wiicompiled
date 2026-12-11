#pragma once

#include <aurora/aurora.h>
#include <aurora/math.hpp>

#include "wgpu.hpp"

#include <array>
#include <cstdint>
#include <string_view>

struct SDL_Window;

namespace aurora::webgpu {
struct GraphicsConfig {
  wgpu::SurfaceConfiguration surfaceConfiguration;
  wgpu::TextureFormat depthFormat;
  uint32_t msaaSamples;
  uint16_t textureAnisotropy;
  uint32_t maxTextureDimension2D;
};
struct TextureWithSampler {
  wgpu::Texture texture;
  wgpu::TextureView view;
  wgpu::Extent3D size;
  wgpu::TextureFormat format;
  wgpu::Sampler sampler;
};
struct PresentSource {
  wgpu::BindGroup bindGroup;
  wgpu::Texture texture;
  wgpu::Extent3D size;
  wgpu::TextureFormat format;
};
struct Viewport {
  float left;
  float top;
  float width;
  float height;
  float znear;
  float zfar;

  bool operator==(const Viewport& rhs) const {
    return left == rhs.left && top == rhs.top && width == rhs.width && height == rhs.height && znear == rhs.znear &&
           zfar == rhs.zfar;
  }
  bool operator!=(const Viewport& rhs) const { return !(*this == rhs); }
};

extern wgpu::Device g_device;
extern wgpu::Queue g_queue;
extern wgpu::Surface g_surface;
extern wgpu::BackendType g_backendType;
extern GraphicsConfig g_graphicsConfig;
extern TextureWithSampler g_frameBuffer;
extern TextureWithSampler g_frameBufferResolved;
extern TextureWithSampler g_depthBuffer;
extern wgpu::RenderPipeline g_CopyPipeline;
extern wgpu::BindGroup g_CopyBindGroup;
extern wgpu::Instance g_instance;
extern bool g_bcTexturesSupported;
// Adreno running Qualcomm's own driver; selects the KartPad vertex repack workaround by default.
// False under a custom driver such as Turnip: the workarounds are for Qualcomm's shader compiler.
extern bool g_adapterIsQualcomm;
extern int g_adapterAdrenoModel;
// True when Dawn reads uniform buffers natively instead of decomposing them (#104/#301).
extern bool g_nativeUniformBuffers;
// Adapter-reported limit; PowerVR reports 14 (#304). 0 until the adapter is chosen.
extern uint32_t g_adapterMaxInterStageVariables;

// "Adreno (TM) 840" -> 840; 0 when the name has no Adreno model number.
inline int adreno_model_from_name(std::string_view name) noexcept {
  const auto at = name.find("Adreno");
  if (at == std::string_view::npos) return 0;
  size_t i = at + 6;
  while (i < name.size() && (name[i] < '0' || name[i] > '9')) ++i;
  int model = 0;
  while (i < name.size() && name[i] >= '0' && name[i] <= '9' && model < 100000) model = model * 10 + (name[i++] - '0');
  return model;
}

// Dawn's Vulkan adapter description starts with the driver's own name. Qualcomm's is "Qualcomm
// Technologies Inc. Adreno Vulkan Driver" on every Adreno 6xx-8xx log so far; Turnip and its forks
// name themselves ("Turnip: Mesa 26.3.0-devel", "PurpleVK public driver: ..."). A driver that
// doesn't report its name gets "Vulkan driver version ..." and still counts as Qualcomm's: that
// is an old phone driver, not a custom one.
inline bool is_non_qualcomm_vulkan_driver(std::string_view description) noexcept {
  return !description.empty() && !description.starts_with("Vulkan driver version") &&
         description.find("Qualcomm") == std::string_view::npos;
}

bool initialize(AuroraBackend backend);
void shutdown();
// Device-loss callbacks may run on a Dawn-managed thread and only publish loss state; frame
// threads call this at ordered boundaries to turn it into the one user-visible fatal error.
void fail_if_device_lost() noexcept;
// Called before worker threads start sharing g_device/g_queue so boot-time SURFACE_LOST recovery
// never swaps handles underneath another thread (adapted from dorPXP/driftdroid 63d48fa, GPL-3.0).
void mark_device_shared() noexcept;
void release_surface() noexcept;
bool refresh_surface(bool recreate = true);
void resize_swapchain(uint32_t width, uint32_t height, uint32_t native_width, uint32_t native_height,
                      bool force = false);
TextureWithSampler create_render_texture(uint32_t width, uint32_t height, bool multisampled);
const TextureWithSampler& present_source() noexcept;
PresentSource current_present_source() noexcept;
void set_present_source_override(wgpu::BindGroup bindGroup, wgpu::Texture texture, wgpu::Extent3D size,
                                 wgpu::TextureFormat format) noexcept;
void clear_present_source_override() noexcept;
wgpu::BindGroup create_copy_bind_group(const TextureWithSampler& source);
wgpu::BindGroup create_copy_bind_group(wgpu::TextureView sourceView, wgpu::Sampler sampler);
Viewport calculate_present_viewport(uint32_t surface_width, uint32_t surface_height, uint32_t content_width,
                                    uint32_t content_height) noexcept;
Viewport calculate_present_viewport_for_aspect(uint32_t surface_width, uint32_t surface_height,
                                               float content_aspect) noexcept;
void draw_clear(const wgpu::RenderPassEncoder& pass, bool clearColor, bool clearAlpha, bool clearDepth,
                const Vec4<float>& clearColorValue, float clearDepthValue);

size_t load_from_cache(void const* key, size_t keySize, void* value, size_t valueSize, void* userdata);
void store_to_cache(void const* key, size_t keySize, void const* value, size_t valueSize, void* userdata);
void cache_shutdown();

struct BlobCacheStats {
  uint64_t lookups;
  uint64_t hits;
  uint64_t stores;
  uint64_t hitBytes;
};
BlobCacheStats blob_cache_stats() noexcept;
// Persists the monolithic Vulkan pipeline cache into the blob cache (no-op elsewhere).
void serialize_pipeline_caches() noexcept;

} // namespace aurora::webgpu
