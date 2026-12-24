#include "pipeline.hpp"
#include "frame_interpolation.hpp"

#include "../gfx/encoding.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/resources.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/resource_cache.hpp"

#include "gx_fmt.hpp"
#include "shader_info.hpp"

#include <tracy/Tracy.hpp>

namespace aurora::gfx {
bool get_pipeline_raw(PipelineRef ref, WGPURenderPipeline& main, WGPURenderPipeline& prepass);
void bind_uniform_bind_group(uint32_t offset, const wgpu::RenderPassEncoder& pass);
void bind_index_buffer_u16(const wgpu::RenderPassEncoder& pass);
}

namespace aurora::gx {

gfx::CompiledPipeline create_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout) {
  ZoneScoped;
  const auto hash = xxh3_hash(layout.key, xxh3_hash(config, static_cast<HashType>(gfx::ShaderType::GX)));
  const auto create = [&](const PipelineOptions& options, const char* passName) {
    const auto shader = build_shader(config.shaderConfig, layout, options.dstAlphaMode);
    const auto label = fmt::format("GX Pipeline {:x} {}", hash, passName);
    return build_pipeline(config, layout, options, {}, shader, label.c_str());
  };

  PipelineOptions options{
      .colorUpdate = config.colorUpdate,
      .alphaUpdate = config.alphaUpdate,
      .depthUpdate = config.depthUpdate,
  };
  gfx::CompiledPipeline pipeline;
  if (config.alphaUpdate && config.dstAlpha != UINT32_MAX && config.dstAlpha != 0) {
    const auto usesSourceAlpha = [](GXBlendFactor factor) {
      return factor == GX_BL_SRCALPHA || factor == GX_BL_INVSRCALPHA;
    };
    const bool needsSourceAlpha = config.colorUpdate && config.blendMode == GX_BM_BLEND &&
                                  (usesSourceAlpha(config.blendFacSrc) || usesSourceAlpha(config.blendFacDst));
    if (!needsSourceAlpha) {
      options.dstAlphaMode = DstAlphaMode::Replace;
    } else if (webgpu::g_dualSourceBlendingSupported && layout.colorAttachmentCount == 1) {
      options.dstAlphaMode = DstAlphaMode::DualSource;
    } else {
      // Write alpha before RGB, no depth write
      auto alpha = options;
      alpha.dstAlphaMode = DstAlphaMode::Replace;
      alpha.colorUpdate = false;
      alpha.depthUpdate = false;
      pipeline.prepass = create(alpha, "alpha");
      if (!pipeline.prepass) {
        return {};
      }
      options.alphaUpdate = false;
    }
  }
  pipeline.main = create(options, "main");
  if (!pipeline.main) {
    return {};
  }
  return pipeline;
}

void render(const DrawData& data, const wgpu::RenderPassEncoder& pass) {
  WGPURenderPipeline mainPipeline = nullptr;
  WGPURenderPipeline prepassPipeline = nullptr;
  if (!gfx::get_pipeline_raw(data.pipeline, mainPipeline, prepassPipeline)) {
    return;
  }
  pass.SetImmediates(0, &data.immediateData, sizeof(data.immediateData));
  uint32_t uniformOffset = data.uniformRange.offset;
  if (const int slot = g_interpolationEncodeSlot; slot >= 0 && data.interpUniformBase != UINT32_MAX) {
    uniformOffset = data.interpUniformBase + static_cast<uint32_t>(slot) * gfx::align_uniform(data.uniformRange.size);
  }
  gfx::bind_uniform_bind_group(uniformOffset, pass);
  if (data.bindGroups.textureBindGroup) {
    gfx::bind_texture_bind_group(data.bindGroups.textureBindGroup, pass);
  }
  uint32_t firstIndex = 0;
  if (data.indexCount != 0) {
    gfx::bind_index_buffer_u16(pass);
    firstIndex = static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t));
  }
  if (data.dstAlpha != UINT32_MAX) {
    gfx::set_dst_alpha_blend_constant(data.dstAlpha, pass);
  }
  const auto draw = [&] {
    if (data.indexCount == 0) {
      pass.Draw(data.vtxCount, data.instanceCount);
    } else {
      pass.DrawIndexed(data.indexCount, data.instanceCount, firstIndex);
    }
  };
  if (prepassPipeline != nullptr) {
    gfx::bind_pipeline(prepassPipeline, pass);
    draw();
  }
  gfx::bind_pipeline(mainPipeline, pass);
  draw();
}

} // namespace aurora::gx
