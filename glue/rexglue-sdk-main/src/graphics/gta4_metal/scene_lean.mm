#include "scene_lean.h"
#include "renderer_state.h"
#include "pass_contracts.h"
#include "scene_gpu_timing.h"
#include "scene_native_pass.h"
#include "scene_pass_store.h"
#include "../gta4_native/native_fixed_function_policy.h"
#include "temporal/live.h"
#include <rex/cvar.h>
#include <rex/logging.h>
#include <xxhash.h>
#include <chrono>
#include <cstring>

namespace rex::graphics::gta4_metal {
namespace {
uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace

LeanStatistics& GlobalLeanStatistics() {
  static LeanStatistics statistics;
  return statistics;
}

bool LeanBatch::Append(LeanDraw&& draw, const std::shared_ptr<ScenePipeline>& pipeline,
                       const std::shared_ptr<SceneDepthState>& depth) {
  if (!pipeline || !depth) return false;
  // Consecutive draws overwhelmingly share programs; keep one owner per run.
  if (pipelines_.empty() || pipelines_.back() != pipeline) pipelines_.push_back(pipeline);
  if (depth_states_.empty() || depth_states_.back() != depth) depth_states_.push_back(depth);
  draw.pipeline = uint32_t(pipelines_.size() - 1);
  draw.depth_state = uint32_t(depth_states_.size() - 1);
  draws_.push_back(std::move(draw));
  return true;
}

bool LeanBatch::References(id<MTLTexture> image) const noexcept {
  if (!image) return false;
  for (const auto& draw : draws_) {
    if (draw.depth == image) return true;
    for (const auto& color : draw.colors) if (color == image) return true;
    for (const auto& auxiliary : draw.auxiliary) if (auxiliary == image) return true;
    for (uint32_t i = 0; i < draw.read_count; ++i) if (draw.reads[i] == image) return true;
  }
  return false;
}

bool LeanBatch::Accesses(std::vector<FrameTextureAccess>& out) const {
  for (const auto& draw : draws_) {
    // Liveness keys by object identity; buffers among the reads never match an
    // attachment and cost nothing to record (no runtime protocol check).
    for (uint32_t i = 0; i < draw.read_count; ++i) out.push_back({(id<MTLTexture>)draw.reads[i], false});
    for (const auto& auxiliary : draw.auxiliary) if (auxiliary) out.push_back({auxiliary, false});
    for (size_t i = 0; i < draw.colors.size(); ++i)
      if (draw.colors[i]) out.push_back({draw.colors[i], draw.actions.colors[i] == MTLLoadActionClear});
    if (draw.depth) out.push_back({draw.depth, draw.actions.depth == MTLLoadActionClear &&
                                                draw.actions.stencil == MTLLoadActionClear});
  }
  return true;
}

bool LeanBatch::Prewarm(std::string& error) const {
  for (const auto& pipeline : pipelines_) if (!pipeline->Start(error)) return false;
  return true;
}

bool LeanBatch::Encode(const SceneFrameExecution& execution, std::string& error) const {
  const std::array<const LeanBatch*, 1> group{this};
  return EncodeGroup(group, execution, error);
}

size_t LeanBatch::EncodeFollowing(std::span<const SceneFrameEntry> following,
    const SceneFrameExecution& execution, std::string& error) const {
  // Adjacent lean batches share render-pass continuity; any other operation
  // keeps its position and ends the group.
  std::array<const LeanBatch*, 64> group{};
  size_t count = 0;
  for (const auto& entry : following) {
    const auto* next = dynamic_cast<const LeanBatch*>(entry.operation.get());
    if (!next || count == group.size() || next->cache_state_ != cache_state_) break;
    group[count++] = next;
  }
  if (!count) { error = "Lean scene group is empty"; return 0; }
  // A full-surface MSAA resolve right after the group may be performed by the
  // group's last render pass; it then consumes no encoder of its own.
  const auto* fold = count < following.size()
      ? dynamic_cast<const NativeMsaaResolve*>(following[count].operation.get()) : nullptr;
  bool folded = false;
  if (!EncodeGroup(std::span(group.data(), count), execution, error, fold, &folded)) return 0;
  return count + (folded ? 1 : 0);
}

bool LeanBatch::EncodeGroup(std::span<const LeanBatch* const> group,
                            const SceneFrameExecution& execution, std::string& error,
                            const NativeMsaaResolve* fold, bool* folded) {
  auto& statistics = GlobalLeanStatistics();
  const auto start = Now();
  id<MTLCommandBuffer> commands = execution.commands;
  if (!commands || commands.status >= MTLCommandBufferStatusCommitted) {
    error = "Lean scene batch has no recordable submission"; return false;
  }
  id<MTLRenderCommandEncoder> encoder = nil;
  const LeanDraw* active = nullptr;
  EncoderBindings bindings;
  uint64_t passes = 0, encoded = 0;
  // MSAA resolve hook: refused when any draw samples or attaches the destination.
  if (fold && std::ranges::any_of(group, [&](const LeanBatch* batch) {
        return batch->References(fold->destination);
      })) fold = nullptr;
  bool resolved = false;
  PassStores stores;
  const size_t group_entry = execution.entry + group.size() - 1;
  // Position of the draw being encoded; End() looks ahead from it.
  size_t at_batch = 0, at_draw = 0;
  const auto next_use = [&](id<MTLTexture> texture) {
    using Next = PassStores::Next;
    for (size_t b = at_batch, d = at_draw; b < group.size(); ++b, d = 0) {
      const auto& draws = group[b]->draws_;
      for (; d < draws.size(); ++d) {
        const auto& x = draws[d];
        for (uint32_t r = 0; r < x.read_count; ++r) if (x.reads[r] == texture) return Next::kUses;
        for (const auto& auxiliary : x.auxiliary) if (auxiliary == texture) return Next::kUses;
        for (size_t i = 0; i < x.colors.size(); ++i) if (x.colors[i] == texture)
          return x.actions.colors[i] == MTLLoadActionClear ? Next::kReplaces : Next::kUses;
        if (x.depth == texture)
          return x.actions.depth == MTLLoadActionClear && x.actions.stencil == MTLLoadActionClear
              ? Next::kReplaces : Next::kUses;
      }
    }
    return Next::kNone;
  };
  const auto end = [&](bool last = false) {
    if (encoder) {
      if (last) { at_batch = group.size(); at_draw = 0; }
      resolved |= stores.End(encoder, next_use, execution, group_entry, last);
      [encoder endEncoding];
    }
    encoder = nil; active = nullptr;
  };
  for (size_t batch_index = 0; batch_index < group.size(); ++batch_index) {
    const auto* batch = group[batch_index];
    if (batch->commands_ != execution.Identity()) { end(); error = "Lean scene batch belongs to another submission"; return false; }
    // Resolve every program before the first load action of this batch.
    std::array<id<MTLRenderPipelineState>, kMaximumDraws> programs;
    std::array<id<MTLDepthStencilState>, kMaximumDraws> depths;
    if (batch->pipelines_.size() > programs.size() || batch->depth_states_.size() > depths.size()) {
      end(); error = "Lean scene batch exceeds its program bound"; return false;
    }
    for (size_t i = 0; i < batch->pipelines_.size(); ++i) {
      programs[i] = batch->pipelines_[i]->Resolve(error);
      if (!programs[i] || programs[i].device != commands.device) {
        end(); if (error.empty()) error = "Lean scene pipeline realization failed"; return false;
      }
    }
    for (size_t i = 0; i < batch->depth_states_.size(); ++i) {
      depths[i] = batch->depth_states_[i]->Resolve(error);
      if (!depths[i]) { end(); if (error.empty()) error = "Lean scene depth state failed"; return false; }
    }
    for (size_t draw_index = 0; draw_index < batch->draws_.size(); ++draw_index) {
      const auto& draw = batch->draws_[draw_index];
      at_batch = batch_index; at_draw = draw_index;
      bool same = encoder && active && active->width == draw.width && active->height == draw.height &&
          active->samples == draw.samples && active->depth == draw.depth &&
          active->auxiliary == draw.auxiliary;
      if (same) {
        for (size_t i = 0; i < draw.colors.size(); ++i)
          same &= active->colors[i] == draw.colors[i] &&
              (!draw.colors[i] || draw.actions.colors[i] == MTLLoadActionLoad);
        same &= !draw.depth || (draw.actions.depth == MTLLoadActionLoad &&
                                draw.actions.stencil == MTLLoadActionLoad);
      }
      if (!same) {
        end();
        auto descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        for (size_t i = 0; i < draw.colors.size(); ++i) if (draw.colors[i]) {
          auto attachment = descriptor.colorAttachments[i];
          attachment.texture = draw.colors[i]; attachment.loadAction = draw.actions.colors[i];
          attachment.clearColor = draw.actions.clear_colors[i];
        }
        for (size_t i = 0; i < draw.auxiliary.size(); ++i) if (draw.auxiliary[i]) {
          auto attachment = descriptor.colorAttachments[draw.colors.size() + i];
          attachment.texture = draw.auxiliary[i]; attachment.loadAction = MTLLoadActionLoad;
        }
        if (draw.depth) {
          descriptor.depthAttachment.texture = descriptor.stencilAttachment.texture = draw.depth;
          descriptor.depthAttachment.loadAction = draw.actions.depth;
          descriptor.stencilAttachment.loadAction = draw.actions.stencil;
          descriptor.depthAttachment.clearDepth = draw.actions.clear_depth;
          descriptor.stencilAttachment.clearStencil = draw.actions.clear_stencil;
        }
        stores.Begin(descriptor, fold);
        descriptor.renderTargetWidth = draw.width; descriptor.renderTargetHeight = draw.height;
        descriptor.defaultRasterSampleCount = draw.samples;
        if (auto* timing = CurrentSceneGpuTiming()) timing->Render(descriptor,
            [NSString stringWithFormat:@"Lean scene %ux%u samples=%u", draw.width, draw.height, draw.samples]);
        encoder = [commands renderCommandEncoderWithDescriptor:descriptor];
        if (!encoder) { error = "Lean scene render pass creation failed"; return false; }
        encoder.label = @"Liberty lean scene";
        bindings.Reset(batch->cache_state_);
        active = &draw; ++passes;
      }
      bindings.Pipeline(encoder, programs[draw.pipeline]);
      bindings.Depth(encoder, depths[draw.depth_state]);
      bindings.Vertex(encoder, draw.defaults, 0, 30);
      for (size_t i = 0; i < draw.vertices.size(); ++i)
        if (draw.vertices[i]) bindings.Vertex(encoder, draw.vertices[i], draw.offsets[i], 9 + i);
      std::array<NSUInteger, 5> argument_offsets{};
      for (size_t i = 0; i < argument_offsets.size(); ++i)
        argument_offsets[i] = draw.heaps.offset + i * sizeof(SceneArgumentTable::value_type);
      bindings.Arguments(encoder, draw.heaps.buffer, argument_offsets);
      bindings.Push(encoder, {draw.vertex.gpu_address, draw.pixel.gpu_address, draw.shared.gpu_address});
      if (draw.temporal_variant) {
        const auto& parameters = draw.temporal_parameters;
        [encoder setVertexBytes:parameters.data() length:parameters.size() atIndex:6];
        [encoder setFragmentBytes:parameters.data() length:parameters.size() atIndex:6];
        const std::array<uint64_t, 3> prior{draw.previous_vertex.gpu_address, draw.pixel.gpu_address,
                                            draw.previous_shared.gpu_address};
        [encoder setVertexBytes:prior.data() length:sizeof(prior) atIndex:7];
      }
      std::array<id<MTLResource> __unsafe_unretained, LeanDraw::kMaximumReads> reads;
      for (uint32_t i = 0; i < draw.read_count; ++i) reads[i] = draw.reads[i];
      bindings.ReadResources(encoder, reads.data(), draw.read_count);
      bindings.Cull(encoder, draw.cull);
      bindings.Winding(encoder, draw.winding);
      bindings.Fill(encoder, draw.fill);
      bindings.Clip(encoder, draw.clip);
      bindings.Stencil(encoder, draw.stencil_front, draw.stencil_back);
      bindings.Blend(encoder, draw.blend[0], draw.blend[1], draw.blend[2], draw.blend[3]);
      bindings.Viewport(encoder, draw.viewport);
      bindings.Scissor(encoder, draw.scissor);
      bindings.Bias(encoder, draw.bias[0], draw.bias[1], draw.bias[2]);
      if (draw.indexed)
        [encoder drawIndexedPrimitives:draw.primitive indexCount:draw.count
            indexType:draw.index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:draw.indices
            indexBufferOffset:draw.index_offset instanceCount:1 baseVertex:draw.base_vertex baseInstance:0];
      else
        [encoder drawPrimitives:draw.primitive vertexStart:draw.first vertexCount:draw.count];
      ++encoded;
    }
  }
  end(true);
  if (folded) *folded = fold && resolved;
  statistics.encoded.fetch_add(encoded, std::memory_order_relaxed);
  statistics.passes.fetch_add(passes, std::memory_order_relaxed);
  statistics.encode_ns.fetch_add(Now() - start, std::memory_order_relaxed);
  return true;
}

// Producer of lean records on the scene worker. Everything above the owned
// snapshot (targets, textures, pipeline, constants, temporal policy) has been
// evaluated by CaptureSceneInput exactly as for the owned path. Only the
// snapshot/publication/graph/consumer chain is replaced.
Renderer::State::LeanResult Renderer::State::RecordLeanDraw(const scene::Input& input,
    const SceneDraw& draw, uint32_t requested_colors, uint32_t draw_depth, const Targets& targets,
    std::string& error) {
  auto& statistics = GlobalLeanStatistics();
  const auto start = Now();
  const auto refuse = [&] {
    statistics.refused.fetch_add(1, std::memory_order_relaxed);
    return LeanResult::kIneligible;
  };
  using namespace gta4_native;
  // Scope: every draw meeting the record contract below, in any phase,
  // including temporal variants. Draws needing owned history (probes, storage
  // buffers, visibility) keep the owned path; the two interleave in title order.
  const bool gbuffer = input.origin.attributed() && input.origin.retail_phase == 31;
  if (!commands || !frame || !draw.declaration ||
      draw.profile || !draw.debug_label.empty() || draw.visibility || draw.external_shader_address ||
      !draw.default_vertex ||
      !draw.pipeline_request || !draw.depth_request ||
      draw.pipeline_request->device() != context->device || draw.depth_request->device() != context->device)
    return refuse();
  for (const auto& buffer : draw.storage_buffers) if (buffer.buffer) return refuse();
  if (draw.vertex_constants.size() != 0x1000 || draw.shared_constants.size() != sizeof(core::SharedConstants) ||
      (draw.pixel_shader && draw.pixel_constants.size() != 0xE00))
    return refuse();

  LeanDraw lean;
  lean.width = draw.width; lean.height = draw.height; lean.samples = draw.samples;
  if (!lean.width || !lean.height || !lean.samples) return refuse();
  const auto attachment_valid = [&](id<MTLTexture> image) {
    return !image || (image.width == lean.width && image.height == lean.height &&
                      image.sampleCount == lean.samples && (image.usage & MTLTextureUsageRenderTarget));
  };
  // Load intent mirrors SceneCapture::Capture (pending clear or first use).
  for (size_t i = 0; i < draw.colors.size(); ++i) if (const auto& color = draw.colors[i]) {
    lean.colors[i] = color->image;
    if (!attachment_valid(color->image)) return refuse();
    lean.actions.colors[i] = color->pending_clear.aspects || !color->initialized
        ? MTLLoadActionClear : MTLLoadActionLoad;
    const auto& clear = color->pending_clear.color;
    lean.actions.clear_colors[i] = color->pending_clear.aspects
        ? MTLClearColorMake(clear[0], clear[1], clear[2], clear[3]) : MTLClearColorMake(0, 0, 0, 0);
  }
  for (size_t i = 0; i < draw.auxiliary_colors.size(); ++i) if (const auto image = draw.auxiliary_colors[i]) {
    if (!attachment_valid(image)) return refuse();
    lean.auxiliary[i] = image;
  }
  if (draw.temporal_variant) {
    if (draw.temporal_parameters.size() != sizeof(temporal::DrawParameters) ||
        sizeof(temporal::DrawParameters) != lean.temporal_parameters.size() ||
        draw.previous_vertex.size() != 0x1000 || draw.previous_shared.size() != sizeof(core::SharedConstants))
      return refuse();
    lean.temporal_variant = true;
    std::memcpy(lean.temporal_parameters.data(), draw.temporal_parameters.data(), lean.temporal_parameters.size());
  }
  if (const auto& depth = draw.depth) {
    lean.depth = depth->image;
    if (!attachment_valid(depth->image)) return refuse();
    const auto& clear = depth->pending_clear;
    lean.actions.depth = (clear.aspects & kContentDepth) || !depth->initialized ? MTLLoadActionClear : MTLLoadActionLoad;
    lean.actions.stencil = (clear.aspects & kContentStencil) || !depth->initialized ? MTLLoadActionClear : MTLLoadActionLoad;
    lean.actions.clear_depth = clear.depth;
    lean.actions.clear_stencil = clear.stencil;
  }
  const auto& s = draw.scissor_bounds;
  if (s[2] <= s[0] || s[3] <= s[1] || s[2] > lean.width || s[3] > lean.height) return refuse();
  const auto cull = DecodeNativeCullRasterState(draw.fixed.cull_mode);
  if (!cull.valid()) return refuse();
  lean.cull = cull.cull_face == NativeCullFace::kFront ? MTLCullModeFront :
      cull.cull_face == NativeCullFace::kBack ? MTLCullModeBack : MTLCullModeNone;
  lean.winding = cull.front_face_clockwise ? MTLWindingClockwise : MTLWindingCounterClockwise;
  lean.fill = draw.fixed.polygon_mode == uint32_t(NativePolygonMode::kLine) ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
  lean.clip = draw.depth_clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip;
  lean.stencil_front = draw.fixed.stencil_reference;
  lean.stencil_back = draw.fixed.two_sided_stencil ? draw.fixed.back_stencil_reference : draw.fixed.stencil_reference;
  lean.blend = draw.fixed.blend_constants;
  const auto& v = draw.viewport;
  lean.viewport = {v[0], v[1], v[2], v[3], v[4], v[5]};
  lean.scissor = {s[0], s[1], s[2] - s[0], s[3] - s[1]};
  lean.bias = draw.depth_bias;

  for (size_t i = 0; i < draw.vertices.size(); ++i) if (draw.vertices[i]) {
    if (draw.offsets[i] >= draw.vertices[i].length) return refuse();
    lean.vertices[i] = draw.vertices[i]; lean.offsets[i] = draw.offsets[i];
  }
  lean.defaults = draw.default_vertex;
  lean.indexed = draw.indexed; lean.index32 = draw.index32;
  lean.first = draw.first; lean.count = draw.count; lean.base_vertex = draw.base_vertex;
  if (!lean.count) return refuse();
  // Owned CPU geometry (converted UP/rectangle vertices, fan/quad/restart
  // indices) is copied once into this submission's upload arena, the same
  // bytes SceneCapture's OwnedBuffer would publish at offset 0.
  const auto owned = [&](std::span<const uint8_t> bytes) {
    auto slice = frame->uploads.Allocate(context->device, bytes.size(), 16);
    if (slice) {
      std::memcpy(slice.data, bytes.data(), bytes.size());
      statistics.upload_bytes.fetch_add(bytes.size(), std::memory_order_relaxed);
    }
    return slice;
  };
  ui::metal::UploadSlice owned_vertices, owned_indices;
  if (!draw.owned_vertex_bytes.empty()) {
    if (draw.vertices[0] || !(owned_vertices = owned(draw.owned_vertex_bytes))) return refuse();
    lean.vertices[0] = owned_vertices.buffer; lean.offsets[0] = owned_vertices.offset;
  }
  if (draw.indexed) {
    const uint64_t element = draw.index32 ? 4 : 2;
    if (!draw.owned_index_bytes.empty()) {
      if (!draw.index32 || uint64_t(draw.count) > draw.owned_index_bytes.size() / element ||
          !(owned_indices = owned(draw.owned_index_bytes))) return refuse();
      lean.indices = owned_indices.buffer; lean.index_offset = owned_indices.offset;
    } else {
      if (!draw.indices) return refuse();
      if (draw.index_offset > draw.indices.length ||
          uint64_t(draw.count) > (draw.indices.length - draw.index_offset) / element) return refuse();
      lean.indices = draw.indices; lean.index_offset = draw.index_offset;
    }
  } else if (!draw.owned_index_bytes.empty()) return refuse();
  switch (draw.topology) {
    case scene::Topology::kPoint: lean.primitive = MTLPrimitiveTypePoint; break;
    case scene::Topology::kLine: lean.primitive = MTLPrimitiveTypeLine; break;
    case scene::Topology::kLineStrip: lean.primitive = MTLPrimitiveTypeLineStrip; break;
    case scene::Topology::kTriangle: lean.primitive = MTLPrimitiveTypeTriangle; break;
    case scene::Topology::kTriangleStrip: lean.primitive = MTLPrimitiveTypeTriangleStrip; break;
  }

  // Argument table exactly as SceneCapture::Capture finalizes it.
  auto heaps = draw.heaps;
  const auto read = [&](id<MTLResource> resource) {
    if (!resource) return true;
    if (resource.device != context->device || lean.read_count == lean.reads.size()) return false;
    lean.reads[lean.read_count++] = resource;
    return true;
  };
  for (size_t i = 0; i < draw.textures.size(); ++i) {
    const auto& texture = draw.textures[i];
    if (!texture.image) continue;
    if (texture.heap >= 4 || !read(texture.image)) return refuse();
    heaps[texture.heap][i] = texture.image.gpuResourceID._impl;
  }
  for (const auto& fallback : draw.fallbacks) if (!read(fallback)) return refuse();
  if (!read(draw.tone_lut)) return refuse();

  // Uploads into this submission's frame arena. Immutable producer banks are
  // reused by owner; other banks by content (the per-submission upload cache).
  auto& cache = scene_renderer.UploadCache(commands);
  const auto upload = [&](std::span<const uint8_t> bytes, const std::shared_ptr<const scene::Bytes>& owner) {
    if (owner && owner->values.data() == bytes.data() && owner->values.size() == bytes.size())
      if (const auto* existing = cache.FindOwner(owner.get())) {
        statistics.upload_reuses.fetch_add(1, std::memory_order_relaxed); return *existing;
      }
    const uint64_t hash = XXH3_64bits(bytes.data(), bytes.size());
    if (const auto* existing = cache.Find(hash, bytes, false)) {
      statistics.upload_reuses.fetch_add(1, std::memory_order_relaxed);
      if (owner && owner->values.data() == bytes.data()) cache.RememberOwner(owner, *existing);
      return *existing;
    }
    auto slice = frame->uploads.Allocate(context->device, bytes.size(), 16);
    if (slice) {
      std::memcpy(slice.data, bytes.data(), bytes.size());
      statistics.upload_bytes.fetch_add(bytes.size(), std::memory_order_relaxed);
      cache.Insert(hash, bytes, false, slice, false);
      if (owner && owner->values.data() == bytes.data()) cache.RememberOwner(owner, slice);
    }
    return slice;
  };
  lean.vertex = upload(draw.vertex_constants, input.material.vertex_version);
  lean.pixel = draw.pixel_shader ? upload(draw.pixel_constants, input.material.pixel_version) : lean.vertex;
  lean.shared = upload(draw.shared_constants, {});
  lean.heaps = upload({reinterpret_cast<const uint8_t*>(heaps.data()), sizeof(heaps)}, {});
  if (!lean.vertex || !lean.pixel || !lean.shared || !lean.heaps) return refuse();
  for (const auto& slice : {lean.vertex, lean.pixel, lean.shared, lean.heaps})
    if (!read(slice.buffer)) return refuse();
  for (const auto& slice : {owned_vertices, owned_indices})
    if (slice && !read(slice.buffer)) return refuse();
  if (lean.temporal_variant) {
    lean.previous_vertex = upload(draw.previous_vertex, {});
    lean.previous_shared = upload(draw.previous_shared, {});
    if (!lean.previous_vertex || !lean.previous_shared ||
        !read(lean.previous_vertex.buffer) || !read(lean.previous_shared.buffer)) return refuse();
  }

  // Output versions (scene::PlanOutputVersions for attachments only).
  uint32_t written_colors = requested_colors, written_depth = draw_depth;
  for (size_t i = 0; i < draw.colors.size(); ++i)
    if (draw.colors[i] && lean.actions.colors[i] == MTLLoadActionClear) written_colors |= uint32_t{1} << i;
  if (draw.depth) {
    if (lean.actions.depth == MTLLoadActionClear) written_depth |= kContentDepth;
    if (lean.actions.stencil == MTLLoadActionClear) written_depth |= kContentStencil;
  }
  uint64_t next = content_serial;
  std::array<uint64_t, kRenderTargetCount> color_after{};
  uint64_t depth_after = 0;
  for (size_t i = 0; i < draw.colors.size(); ++i) if (const auto& color = draw.colors[i]) {
    if (color->content_serial > content_serial) return refuse();
    color_after[i] = (written_colors & (uint32_t{1} << i)) ? ++next : color->content_serial;
  }
  if (draw.depth) {
    if (draw.depth->content_serial > content_serial) return refuse();
    depth_after = written_depth ? ++next : draw.depth->content_serial;
  }
  // Auxiliary temporal outputs are always written (draw.mm auxiliary_mask).
  std::array<AuxiliaryVersion*, 4> auxiliary_versions{};
  std::array<uint64_t, 4> auxiliary_after{};
  for (size_t i = 0; i < lean.auxiliary.size(); ++i) if (lean.auxiliary[i]) {
    auxiliary_versions[i] = SceneAuxiliary(lean.auxiliary[i]);
    if (!auxiliary_versions[i] || auxiliary_versions[i]->serial > content_serial) return refuse();
    auxiliary_after[i] = ++next;
  }

  const auto admission = scene_renderer.QueueLean(std::move(lean), draw.pipeline_request, draw.depth_request,
                                                  commands, draw.cache_state, error);
  if (admission == SceneAdmission::kFailed) return LeanResult::kFailed;
  if (admission != SceneAdmission::kAccepted) { error.clear(); return refuse(); }
  for (size_t i = 0; i < draw.colors.size(); ++i) if (const auto& color = draw.colors[i]) {
    if (written_colors & (uint32_t{1} << i)) color->content_mask |= kContentColor;
    color->content_serial = color_after[i];
    color->initialized = true; ConsumePendingClear(color);
  }
  if (draw.depth) {
    draw.depth->content_mask |= written_depth;
    draw.depth->content_serial = depth_after;
    draw.depth->initialized = true; ConsumePendingClear(draw.depth);
  }
  for (size_t i = 0; i < auxiliary_versions.size(); ++i)
    if (auxiliary_versions[i]) auxiliary_versions[i]->serial = auxiliary_after[i];
  content_serial = next; active_targets = targets;
  statistics.recorded.fetch_add(1, std::memory_order_relaxed);
  if (!input.level1) (gbuffer ? statistics.gbuffer : statistics.untagged).fetch_add(1, std::memory_order_relaxed);
  statistics.record_ns.fetch_add(Now() - start, std::memory_order_relaxed);
  return LeanResult::kRecorded;
}
}  // namespace rex::graphics::gta4_metal
