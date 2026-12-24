#pragma once

#include "frame_packet.hpp"

namespace aurora::gfx {

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass);
void bind_pipeline(const wgpu::RenderPipeline& pipeline, const wgpu::RenderPassEncoder& pass);
void bind_pipeline(WGPURenderPipeline pipeline, const wgpu::RenderPassEncoder& pass);
void bind_texture_bind_group(BindGroupRef ref, const wgpu::RenderPassEncoder& pass);
void set_dst_alpha_blend_constant(uint32_t dstAlpha, const wgpu::RenderPassEncoder& pass);
void invalidate_pass_draw_state() noexcept;

namespace detail {
void encode_op(wgpu::CommandEncoder& encoder, FramePacket& frame, const FrameOp& op);
void encode_full_staging_copy(wgpu::CommandEncoder& cmd, FramePacket& frame);
void encode_replay_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op);
}

} // namespace aurora::gfx
