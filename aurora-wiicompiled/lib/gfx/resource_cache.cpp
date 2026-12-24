#include "resource_cache.hpp"

#include "frame.hpp"
#include "hash.hpp"
#include "../webgpu/gpu.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include <absl/container/flat_hash_map.h>
#include <tracy/Tracy.hpp>

namespace aurora {
// These specializations are coupled to Dawn's descriptor layouts. Hash only
// the value-bearing fields and referenced entries, skipping chains and labels.
template <>
inline HashType xxh3_hash(const WGPUBindGroupDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(WGPUBindGroupDescriptor, layout);
  const auto hash = xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                                sizeof(WGPUBindGroupDescriptor) - offset - sizeof(void*), seed);
  return xxh3_hash_s(input.entries, sizeof(WGPUBindGroupEntry) * input.entryCount, hash);
}

template <>
inline HashType xxh3_hash(const wgpu::SamplerDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(wgpu::SamplerDescriptor, addressModeU);
  return xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset, sizeof(wgpu::SamplerDescriptor) - offset - 2, seed);
}
} // namespace aurora

namespace aurora::gfx {
namespace {

constexpr Module Log{"aurora::gfx"};

struct CachedBindGroup {
  wgpu::BindGroup bindGroup;
  uint32_t lastUsedFrame = 0;
};

constexpr uint32_t BindGroupCacheRetainFrames = 32;
constexpr uint32_t BindGroupCacheSweepPeriod = 16;

absl::flat_hash_map<BindGroupRef, CachedBindGroup> g_cachedBindGroups;
absl::flat_hash_map<SamplerRef, wgpu::Sampler> g_cachedSamplers;
std::mutex g_bindGroupCacheMutex;
std::mutex g_samplerCacheMutex;
std::atomic<uint64_t> g_bindGroupCacheGeneration{1};
std::atomic<uint64_t> g_samplerCacheGeneration{1};

struct TlsBindGroupEntry {
  BindGroupRef id{};
  WGPUBindGroup raw = nullptr;
  uint64_t generation = 0;
};

struct TlsSamplerEntry {
  SamplerRef id{};
  WGPUSampler raw = nullptr;
  uint64_t generation = 0;
};

} // namespace

namespace detail {

void clear_bind_group_cache() {
  std::lock_guard lock{g_bindGroupCacheMutex};
  g_cachedBindGroups.clear();
  g_bindGroupCacheGeneration.fetch_add(1, std::memory_order_release);
}

void expire_cached_bind_groups() {
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto frameIndex = current_frame();
  if (g_cachedBindGroups.empty() || frameIndex == UINT32_MAX || frameIndex % BindGroupCacheSweepPeriod != 0) {
    return;
  }

  ZoneScoped;
  bool erased = false;
  for (auto it = g_cachedBindGroups.begin(); it != g_cachedBindGroups.end();) {
    if (frameIndex > it->second.lastUsedFrame &&
        frameIndex - it->second.lastUsedFrame > BindGroupCacheRetainFrames) {
      g_cachedBindGroups.erase(it++);
      erased = true;
    } else {
      ++it;
    }
  }
  if (erased) {
    g_bindGroupCacheGeneration.fetch_add(1, std::memory_order_release);
  }
}

void shutdown_resource_cache() {
  clear_bind_group_cache();
  std::lock_guard lock{g_samplerCacheMutex};
  g_cachedSamplers.clear();
  g_samplerCacheGeneration.fetch_add(1, std::memory_order_release);
}

} // namespace detail

uint64_t bind_group_cache_generation() noexcept {
  return g_bindGroupCacheGeneration.load(std::memory_order_acquire);
}

bool touch_bind_group(BindGroupRef id) {
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto it = g_cachedBindGroups.find(id);
  if (it == g_cachedBindGroups.end()) {
    return false;
  }
  it->second.lastUsedFrame = current_frame();
  return true;
}

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto it = g_cachedBindGroups.find(id);
  if (it == g_cachedBindGroups.end()) {
    auto bindGroup = wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(webgpu::g_device.Get(), &descriptor));
    g_cachedBindGroups.emplace(id, CachedBindGroup{
                                       .bindGroup = std::move(bindGroup),
                                       .lastUsedFrame = current_frame(),
                                   });
  } else {
    it->second.lastUsedFrame = current_frame();
  }
  return id;
}

wgpu::BindGroup find_bind_group(BindGroupRef id) {
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto it = g_cachedBindGroups.find(id);
  CHECK(it != g_cachedBindGroups.end(), "get_bind_group: failed to locate {:x}", id);
  return it->second.bindGroup;
}

WGPUBindGroup find_bind_group_raw(BindGroupRef id) {
  static thread_local std::array<TlsBindGroupEntry, 1024> tlsCache{};
  const uint64_t gen = g_bindGroupCacheGeneration.load(std::memory_order_acquire);
  auto& slot = tlsCache[id & (tlsCache.size() - 1)];
  if (slot.raw != nullptr && slot.id == id && slot.generation == gen) {
    return slot.raw;
  }
  WGPUBindGroup raw = nullptr;
  {
    std::lock_guard lock{g_bindGroupCacheMutex};
    const auto it = g_cachedBindGroups.find(id);
    CHECK(it != g_cachedBindGroups.end(), "get_bind_group: failed to locate {:x}", id);
    raw = it->second.bindGroup.Get();
  }
  slot = {.id = id, .raw = raw, .generation = gen};
  return raw;
}

wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  std::lock_guard lock{g_samplerCacheMutex};
  auto it = g_cachedSamplers.find(id);
  if (it == g_cachedSamplers.end()) {
    it = g_cachedSamplers.try_emplace(id, webgpu::g_device.CreateSampler(&descriptor)).first;
  }
  return it->second;
}

WGPUSampler sampler_ref_raw(const wgpu::SamplerDescriptor& descriptor) {
  static thread_local std::array<TlsSamplerEntry, 128> tlsCache{};
  const auto id = xxh3_hash(descriptor);
  const uint64_t gen = g_samplerCacheGeneration.load(std::memory_order_acquire);
  auto& slot = tlsCache[id & (tlsCache.size() - 1)];
  if (slot.raw != nullptr && slot.id == id && slot.generation == gen) {
    return slot.raw;
  }
  WGPUSampler raw = nullptr;
  {
    std::lock_guard lock{g_samplerCacheMutex};
    auto it = g_cachedSamplers.find(id);
    if (it == g_cachedSamplers.end()) {
      it = g_cachedSamplers.try_emplace(id, webgpu::g_device.CreateSampler(&descriptor)).first;
    }
    raw = it->second.Get();
  }
  slot = {.id = id, .raw = raw, .generation = gen};
  return raw;
}

} // namespace aurora::gfx
