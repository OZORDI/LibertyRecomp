#include "scene_capture.h"
#include "scene_source_memory.h"
#include "pass_contracts.h"
#include <rex/logging.h>
#include <algorithm>
#include <cstring>
#include <new>
#include <xxhash.h>

namespace rex::graphics::gta4_metal {
size_t SceneCapture::VersionHash::operator()(const VersionKey& key) const noexcept {
  return size_t(XXH3_64bits(key.words.data(),sizeof(key.words)));
}
void SceneCapture::CollectVersions() {
  versions_.CollectExpired();
}
SceneCapture::~SceneCapture() {
  if (!stats_.attempted) return;
  REXLOG_INFO("gta4-scene: totals attempted={} captured={} main-opaque={} replay={} "
      "snapshot-cpu-ns={} copied={} retained={} peak={}",
      stats_.attempted, stats_.captured, stats_.primary_opaque, stats_.cached_replays,
      stats_.capture_ns, stats_.copied_bytes, budget_->live(), budget_->peak());
  for (size_t i = 1; i < stats_.rejected.size(); ++i) if (stats_.rejected[i])
    REXLOG_INFO("gta4-scene: total-rejected reason={} count={}",
        scene::RejectionName(scene::Rejection(i)), stats_.rejected[i]);
}
bool SceneCapture::Configure(size_t bytes, size_t packets) {
  // Reconfiguration must not create a fresh budget while published consumers
  // still hold an old one. Production configuration is fixed before drawing.
  if (stats_.attempted || budget_->live()) return false;
  budget_ = std::make_shared<scene::Budget>(bytes);
  maximum_packets_ = packets;
  return true;
}
std::shared_ptr<const SceneStorage> SceneCapture::Storage(id<MTLResource> resource) {
  if (!resource) return {};
  const auto key = reinterpret_cast<uintptr_t>((__bridge void*)resource);
  if (auto it = storage_.find(key); it != storage_.end())
    if (auto value = it->second.lock()) return value;
  if (storage_.size() >= 16384) {
    std::erase_if(storage_, [](const auto& pair) { return pair.second.expired(); });
    if (storage_.size() >= 16384) return {};
  }
  // The resource store/effect owner already admitted this allocation. Charging
  // its full bytes to the smaller CPU capture quota forced GPU waits even when
  // a draw only added a shared reference and allocated no new Metal storage.
  auto charge = budget_->Acquire(sizeof(SceneStorage));
  if (!charge) {
    if (stats_.rejected[size_t(scene::Rejection::kBudget)] < 4)
      REXLOG_WARN("gta4-scene-storage: refused allocated={} retained={} peak={} label={} storage-keys={} versions={}",
          resource.allocatedSize, budget_->live(), budget_->peak(),
          resource.label.UTF8String ? resource.label.UTF8String : "unnamed", storage_.size(), versions_.size());
    return {};
  }
  auto result = std::make_shared<SceneStorage>();
  result->charge = std::move(charge); result->resource = resource;
  result->referenced_gpu = gpu_references_->Acquire(resource.allocatedSize);
  if (!result->referenced_gpu) return {};
  storage_.insert_or_assign(key, result);
  return result;
}
std::shared_ptr<const SceneBuffer> SceneCapture::OwnedBuffer(std::span<const uint8_t> bytes,
    scene::ResourceKind kind) {
  if (bytes.empty() || next_version_ == UINT64_MAX) return {};
  auto charge = budget_->Acquire(sizeof(SceneBuffer));
  if (!charge) return {};
  auto source = scene::CopyBytes(budget_, bytes);
  if (!source) return {};
  auto result = std::make_shared<SceneBuffer>();
  result->charge = std::move(charge); result->bytes = std::move(source);
  result->identity.kind = kind; result->identity.owned_version = next_version_++;
  stats_.copied_bytes += bytes.size();
  return result;
}
std::shared_ptr<const SceneBuffer> SceneCapture::Buffer(id<MTLDevice> device, id<MTLBuffer> buffer,
    scene::ResourceKind kind, uint32_t handle, uint64_t generation, size_t& offset, size_t transient_size,
    const scene::AllocationStamp& allocation) {
  if (!buffer || offset > buffer.length) return {};
  const VersionKey key{{uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)buffer)),0,0,
      uint64_t(kind),handle,generation,0,allocation.generation}};
  if (!transient_size) {
    if (auto resource=versions_.Find(key)) {
      ++stats_.resource_reuses;
      return Retain(std::static_pointer_cast<const SceneBuffer>(resource));
    }
  }
  if (transient_size) {
    if (transient_size > buffer.length - offset || !buffer.contents) return {};
    auto result = OwnedBuffer({static_cast<const uint8_t*>(buffer.contents) + offset, transient_size}, kind);
    if (result) offset = 0;
    return result;
  }
  if (next_version_==UINT64_MAX) return {};
  auto allocation_owner = Storage(buffer);
  auto charge = budget_->Acquire(sizeof(SceneBuffer));
  if (!allocation_owner || !charge) return {};
  auto result = std::make_shared<SceneBuffer>();
  result->identity = {kind, generation, 0, 0, next_version_++, handle};
  result->identity.allocation_generation = allocation.generation;
  result->charge = std::move(charge);
  result->buffer = buffer; result->allocation = std::move(allocation_owner);
  versions_.Remember(key,result);
  return Retain<SceneBuffer>(std::move(result));
}

std::shared_ptr<const SceneTexture> SceneCapture::Texture(id<MTLTexture> image, id<MTLTexture> storage,
    id<MTLSamplerState> sampler, scene::ResourceKind kind, uint32_t handle, uint64_t generation,
    uint64_t serial, const scene::AllocationStamp& allocation) {
  if (!image || !storage) return {};
  const VersionKey key{{uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)image)),
      uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)storage)),
      uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)sampler)),
      uint64_t(kind),handle,generation,serial,allocation.generation}};
  if (auto value=versions_.Find(key)) {
    ++stats_.resource_reuses;
    return Retain(std::static_pointer_cast<const SceneTexture>(value));
  }
  if (next_version_==UINT64_MAX) return {};
  auto root = storage;
  for (size_t level = 0; root.parentTexture && level < 8; ++level) root = root.parentTexture;
  if (root.parentTexture) return {};
  auto allocation_owner = Storage(root);
  auto charge = budget_->Acquire(sizeof(SceneTexture));
  if (!charge || !allocation_owner) return {};
  auto result = std::make_shared<SceneTexture>();
  result->identity = {kind, generation, serial, 0, next_version_++, handle};
  result->identity.allocation_generation = allocation.generation;
  result->charge = std::move(charge);
  result->image = image; result->storage = storage; result->sampler = sampler;
  result->allocation = std::move(allocation_owner);
  versions_.Remember(key,result);
  return Retain<SceneTexture>(std::move(result));
}

std::shared_ptr<const scene::Bytes> SceneCapture::Constants(size_t bank, std::span<const uint8_t> bytes) {
  if(const auto owned=ShareSourceBytes(bytes);owned.owner() && owned.offset()==0 && owned.size()==owned.owner()->values.size()) {
    constants_[bank]=owned.owner();return constants_[bank];
  }
  auto copy = scene::CopyBytes(budget_, bytes, constants_[bank]);
  if (copy && copy != constants_[bank]) stats_.copied_bytes += bytes.size();
  if (copy) constants_[bank] = copy;
  return copy;
}

std::shared_ptr<const scene::Submission> SceneCapture::Dependency(const SceneDraw& draw) {
  if (!draw.commands) return {};
  if (dependency_ && dependency_commands_ == draw.commands) return dependency_;
  auto charge = budget_->Acquire(sizeof(scene::Submission));
  if (!charge) return {};
  auto dependency = std::make_shared<scene::Submission>();
  dependency->charge = std::move(charge); dependency->serial = draw.submission_serial;
  // Retain only the small token, not the whole command buffer and its unrelated
  // resources. The existing queue/ring owns submission and completion ordering.
  [draw.commands addCompletedHandler:^(id<MTLCommandBuffer> commands) {
    dependency->completion.store(commands.status == MTLCommandBufferStatusCompleted
        ? scene::Completion::kCompleted : scene::Completion::kFailed, std::memory_order_release);
  }];
  dependency_commands_ = draw.commands; dependency_ = dependency;
  return dependency;
}

void SceneCapture::Reject(scene::Rejection reason, const SceneDraw& draw) {
  last_failure_ = reason;
  auto& count = stats_.rejected[size_t(reason)];
  ++count;
  // Bounded per reason; full totals remain available without log-volume growth.
  if (count <= 4) REXLOG_INFO("gta4-scene: rejected reason={} occurrence={} scope={} phase={} model={:X} "
      "instance={} kind={} world={} camera={} view={:X} sequence={} context-device={:X} device={:X}",
      scene::RejectionName(reason), draw.occurrence, draw.origin.scope, draw.origin.retail_phase,
      draw.context.model, draw.context.instance_occurrence, uint32_t(draw.context.kind),
      draw.context.world_valid, draw.context.camera_valid, draw.context.view,
      draw.context.submitted_sequence,draw.context.device,draw.device);
}

std::shared_ptr<ScenePacket> SceneCapture::Capture(id<MTLDevice> device, const SceneDraw& draw,
    SceneCaptureMode mode) {
  last_failure_ = scene::Rejection::kNone;
  const auto started = std::chrono::steady_clock::now();
  struct Timer {
    uint64_t& destination;
    std::chrono::steady_clock::time_point start;
    ~Timer() { destination += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count()); }
  } timer{stats_.capture_ns, started};
  ++stats_.attempted;
  auto reject = [&](scene::Rejection reason) -> std::shared_ptr<ScenePacket> {
    Reject(reason, draw);
    if (reason == scene::Rejection::kBudget) {
      // Do not permanently pin a first-frame prefix when it fills the budget
      // before the packet-count limit. The caller may retire completed work
      // before retrying this unowned occurrence. External consumers stay charged.
      RetireObservations();
    }
    return {};
  };
  if (!device || !draw.declaration) return reject(scene::Rejection::kContext);
  if (draw.external_shader_address) return reject(scene::Rejection::kExternalAddress);
  bool ordered_inputs = false;
  for (const auto& texture : draw.textures) if (texture.image && !texture.immutable) {
    if (mode != SceneCaptureMode::kOrderedSubmission) return reject(scene::Rejection::kMutableTexture);
    ordered_inputs = true;
  }
  for (const auto& buffer : draw.storage_buffers) if (buffer.buffer) {
    if (mode != SceneCaptureMode::kOrderedSubmission) return reject(scene::Rejection::kExternalAddress);
    ordered_inputs = true;
  }
  if (ordered_inputs && (!draw.commands || draw.commands.status >= MTLCommandBufferStatusCommitted))
    return reject(scene::Rejection::kContext);
  // Optional observations are not another executable owner.
  if (maximum_packets_ && packets_.size() >= maximum_packets_) {
    packets_.pop_front(); ++stats_.retired_observations;
  }
  try {
    auto charge = budget_->Acquire(sizeof(ScenePacket));
    if (!charge) return reject(scene::Rejection::kBudget);
    auto packet = std::make_shared<ScenePacket>();
    packet->program = draw.program; packet->depth_state = draw.depth_state;
    packet->pipeline_request = draw.pipeline_request; packet->depth_request = draw.depth_request;
    packet->pass_kind = draw.pass_kind;
    packet->ordered_inputs = ordered_inputs;
    if (ordered_inputs) packet->ordered_commands = draw.commands;
    packet->visibility = draw.visibility; packet->debug_label = draw.debug_label;
    packet->profile = draw.profile; packet->profile_key = draw.profile_key;
    packet->cache_state = draw.cache_state;
    packet->recording = draw.submission_serial;
    for (size_t i = 0; i < draw.colors.size(); ++i) if (const auto& color = draw.colors[i]) {
      packet->pass_actions.colors[i] = color->pending_clear.aspects || !color->initialized
          ? MTLLoadActionClear : MTLLoadActionLoad;
      const auto& clear = color->pending_clear.color;
      packet->pass_actions.clear_colors[i] = color->pending_clear.aspects
          ? MTLClearColorMake(clear[0],clear[1],clear[2],clear[3]) : MTLClearColorMake(0,0,0,0);
    }
    if (const auto& depth = draw.depth) {
      const auto& clear = depth->pending_clear;
      packet->pass_actions.depth = (clear.aspects & kContentDepth) || !depth->initialized
          ? MTLLoadActionClear : MTLLoadActionLoad;
      packet->pass_actions.stencil = (clear.aspects & kContentStencil) || !depth->initialized
          ? MTLLoadActionClear : MTLLoadActionLoad;
      packet->pass_actions.clear_depth = clear.depth;
      packet->pass_actions.clear_stencil = clear.stencil;
    }
    packet->charge = std::move(charge);
    packet->context = draw.context; packet->origin = draw.origin;
    packet->occurrence = draw.occurrence;
    packet->vertex_shader = draw.vertex_shader; packet->pixel_shader = draw.pixel_shader;
    packet->shader_variant = draw.shader_variant;
    packet->declaration = draw.declaration->identity;
    if (draw.declaration->elements.size() > packet->elements.size()) return reject(scene::Rejection::kContext);
    packet->element_count = uint32_t(draw.declaration->elements.size());
    std::copy(draw.declaration->elements.begin(), draw.declaration->elements.end(), packet->elements.begin());
    packet->guest_primitive = draw.guest_primitive; packet->topology = draw.topology;
    packet->first = draw.first; packet->count = draw.count;
    packet->base_vertex = draw.base_vertex; packet->indexed = draw.indexed; packet->index32 = draw.index32;
    auto argument_table = draw.heaps;
    packet->index_offset = draw.index_offset;
    for (size_t i = 0; i < draw.vertices.size(); ++i) if (draw.vertices[i] || (i == 0 && !draw.owned_vertex_bytes.empty())) {
      auto& stream = packet->streams[i]; stream.offset = draw.offsets[i]; stream.stride = draw.strides[i];
      if (i == 0 && !draw.owned_vertex_bytes.empty()) {
        stream.offset = 0;
        stream.resource = OwnedBuffer(draw.owned_vertex_bytes, scene::ResourceKind::kVertex);
      } else stream.resource = Buffer(device, draw.vertices[i], scene::ResourceKind::kVertex,
          draw.vertex_handles[i], draw.vertex_generations[i], stream.offset, i == 0 ? draw.transient_vertex_size : 0,
          draw.context.allocations.vertices[i].payload);
      if (!stream.resource) return reject(scene::Rejection::kBudget);
    }
    if (draw.indexed) {
      if (!draw.owned_index_bytes.empty()) {
        packet->index_offset = 0;
        packet->indices = OwnedBuffer(draw.owned_index_bytes, scene::ResourceKind::kIndex);
      } else packet->indices = Buffer(device, draw.indices, scene::ResourceKind::kIndex, draw.index_handle,
          draw.index_generation, packet->index_offset, draw.transient_index_size,draw.context.allocations.indices.payload);
      if (!packet->indices) return reject(scene::Rejection::kBudget);
    }
    for (size_t i = 0; i < draw.storage_buffers.size(); ++i) if (draw.storage_buffers[i].buffer) {
      const auto& input = draw.storage_buffers[i]; auto& output = packet->storage_buffers[i];
      size_t offset = 0;
      output.storage = Buffer(device, input.buffer, scene::ResourceKind::kShaderBuffer, 0, 0, offset, 0);
      if (!output.storage) return reject(scene::Rejection::kBudget);
      output.before_serial = output.after_serial = input.before; output.write = input.write;
    }
    if (draw.tone_lut) {
      size_t offset = 0;
      packet->tone_lut = Buffer(device, draw.tone_lut, scene::ResourceKind::kShaderBuffer, 0, 0, offset, 0);
      if (!packet->tone_lut) return reject(scene::Rejection::kBudget);
    }
    {
      size_t offset = 0;
      packet->default_vertex = Buffer(device, draw.default_vertex, scene::ResourceKind::kVertex, 0, 0, offset, 0);
      if (!packet->default_vertex) return reject(scene::Rejection::kBudget);
    }
    for (size_t i = 0; i < draw.textures.size(); ++i) {
      const auto& input = draw.textures[i];
      packet->textures[i].fetch = input.fetch;
      if (!input.image) continue;
      if (input.owned_input) {
        auto charge = budget_->Acquire(sizeof(SceneTexture));
        if (!charge) return reject(scene::Rejection::kBudget);
        auto version = std::make_shared<SceneTexture>();
        version->charge = std::move(charge); version->identity = input.owned_input->identity;
        version->identity.owned_version = next_version_++;
        version->identity.allocation_generation = draw.context.allocations.textures[i].header.generation;
        version->owned_input = input.owned_input;
        version->image = input.image; version->storage = input.storage; version->sampler = input.sampler;
        packet->textures[i].resource = std::move(version);
      } else {
        packet->textures[i].resource = Texture(input.image, input.storage, input.sampler,
            scene::ResourceKind::kTexture, input.handle, input.generation, input.serial,draw.context.allocations.textures[i].base);
      }
      if (!packet->textures[i].resource) return reject(scene::Rejection::kBudget);
      if (input.heap >= 4) return reject(scene::Rejection::kContext);
      argument_table[input.heap][i] = input.image.gpuResourceID._impl;
    }
    for (size_t i = 0; i < draw.fallbacks.size(); ++i) {
      packet->fallbacks[i] = Texture(draw.fallbacks[i], draw.fallbacks[i], draw.fallback_sampler,
          scene::ResourceKind::kTexture, 0, 0, 0);
      if (!packet->fallbacks[i]) return reject(scene::Rejection::kBudget);
    }
    const auto attachment = [&](const std::shared_ptr<SurfaceResource>& input, scene::Attachment& output) {
      if (!input) return true;
      output.descriptor = input->descriptor; output.generation = input->generation;
      output.before_serial = input->content_serial;
      output.format = uint32_t(input->image.pixelFormat); output.width = uint32_t(input->image.width);
      output.height = uint32_t(input->image.height); output.samples = uint32_t(input->image.sampleCount);
      output.storage = Texture(input->image, input->image, nil, scene::ResourceKind::kAttachment,
          input->descriptor.handle, input->generation, 0);
      return bool(output.storage);
    };
    for (size_t i = 0; i < draw.colors.size(); ++i)
      if (!attachment(draw.colors[i], packet->colors[i])) return reject(scene::Rejection::kBudget);
    if (!attachment(draw.depth, packet->depth)) return reject(scene::Rejection::kBudget);
    for (size_t i = 0; i < draw.auxiliary_colors.size(); ++i) if (auto image = draw.auxiliary_colors[i]) {
      auto& output = packet->auxiliary_colors[i];
      output.format = uint32_t(image.pixelFormat); output.width = uint32_t(image.width);
      output.height = uint32_t(image.height); output.samples = uint32_t(image.sampleCount);
      output.storage = Texture(image, image, nil, scene::ResourceKind::kAttachment, 0, 0, 0);
      if (!output.storage) return reject(scene::Rejection::kBudget);
    }
    const auto argument_stats = arguments_.statistics();
    packet->argument_table = arguments_.Capture(argument_table, budget_);
    if (!packet->argument_table) return reject(scene::Rejection::kBudget);
    if (arguments_.statistics().created != argument_stats.created)
      stats_.copied_bytes += sizeof(argument_table);
    packet->vertex_constants = Constants(0, draw.vertex_constants);
    packet->pixel_constants = Constants(1, draw.pixel_constants);
    packet->shared_constants = Constants(2, draw.shared_constants);
    packet->previous_vertex = Constants(3, draw.previous_vertex);
    packet->previous_shared = Constants(4, draw.previous_shared);
    packet->temporal_parameters = Constants(5, draw.temporal_parameters);
    if (!packet->vertex_constants || !packet->pixel_constants || !packet->shared_constants ||
        !packet->previous_vertex || !packet->previous_shared || !packet->temporal_parameters)
      return reject(scene::Rejection::kBudget);
    packet->fixed = draw.fixed; packet->color_mask = draw.color_mask;
    packet->viewport = draw.viewport; packet->scissor_bounds = draw.scissor_bounds;
    packet->depth_bias = draw.depth_bias; packet->depth_clamp = draw.depth_clamp;
    packet->width = draw.width; packet->height = draw.height;
    packet->logical_width = draw.logical_width; packet->logical_height = draw.logical_height;
    packet->samples = draw.samples; packet->primary_gbuffer = draw.primary_gbuffer;
    packet->opaque = draw.opaque; packet->temporal_variant = draw.temporal_variant;
    packet->temporal_motion = draw.temporal_motion; packet->temporal_reactive = draw.temporal_reactive;
    packet->temporal_ui = draw.temporal_ui; packet->temporal_jitter = draw.temporal_jitter;
    packet->submission = Dependency(draw);
    if (!packet->submission) return reject(scene::Rejection::kBudget);
    return packet;
  } catch (const std::bad_alloc&) { return reject(scene::Rejection::kAllocation); }
}

void SceneCapture::Publish(std::shared_ptr<ScenePacket> packet) {
  if (!packet) return;
  packet->segment = next_segment_++;
  if (maximum_packets_) {
    try { packets_.push_back(packet); }
    catch (const std::bad_alloc&) { ++stats_.rejected[size_t(scene::Rejection::kAllocation)]; }
  }
  ++stats_.captured;
  stats_.model_items += packet->context.model != 0;
  stats_.procedural_items += packet->context.model == 0;
  stats_.unattributed_items += !packet->origin.attributed();
  stats_.unverified_pose_items += packet->context.kind == scene::GeometryKind::kPosed && !packet->context.pose_valid;
  stats_.primary_opaque += packet->primary_gbuffer && packet->opaque;
  stats_.cached_replays += packet->context.cached_replay != 0;
  if (stats_.captured <= 4 || stats_.captured % 4096 == 0)
    REXLOG_INFO("gta4-scene: captured={} occurrence={} segment={} scope={} phase={} main={} opaque={} replay={} "
        "vs={:016X} ps={:016X} retained={} peak={} snapshot-cpu-ns={} copied={} native={}",
        stats_.captured, packet->occurrence, packet->segment, packet->origin.scope, packet->origin.retail_phase,
        packet->primary_gbuffer, packet->opaque, packet->context.cached_replay, packet->vertex_shader,
        packet->pixel_shader, budget_->live(), budget_->peak(), stats_.capture_ns, stats_.copied_bytes,packet->native_owned);
}
std::vector<std::shared_ptr<const scene::Packet>> SceneCapture::Snapshot() const {
  return {packets_.begin(), packets_.end()};
}
scene::Statistics SceneCapture::statistics() const {
  auto result = stats_;
  result.retained_bytes = budget_->live(); result.peak_retained_bytes = budget_->peak();
  result.queued_packets = packets_.size();
  result.referenced_gpu_bytes = gpu_references_->live();
  result.peak_referenced_gpu_bytes = gpu_references_->peak();
  return result;
}
void SceneCapture::BeginFrame() {
  ++frame_;
  previous_.swap(retained_);
  retained_.clear();
}
void SceneCapture::RetireObservations() {
  stats_.retired_observations += packets_.size(); packets_.clear(); constants_ = {};
  // Reuse holds from the current title frame are expendable under pressure.
  // Queued meshes and GPU completion receipts keep their own shared owners.
  retained_.clear(); previous_.clear();
  CollectVersions();
  std::erase_if(storage_, [](const auto& pair) { return pair.second.expired(); });
}
void SceneCapture::Clear() {
  packets_.clear(); constants_ = {}; arguments_.Clear(); versions_.Clear(); storage_.clear();
  retained_.clear(); previous_.clear();
  dependency_.reset(); dependency_commands_ = nil;
}
}  // namespace rex::graphics::gta4_metal
