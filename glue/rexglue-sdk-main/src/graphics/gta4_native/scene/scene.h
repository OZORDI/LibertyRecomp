#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <functional>
#include <unordered_map>

#include "packet.h"
#include "pass_graph.h"

namespace rex::graphics::gta4_native::scene {

enum class ViewRole { kUnknown, kMain, kShadow, kReflection, kOffscreen, kUi };
enum class ViewFamily {
  kUnknown, kGBuffer, kDrawScene, kWarpShadow, kWaterReflection,
  kEnvironmentReflection, kInteriorReflection, kMirrorReflection,
  kRadar, kScript2D, kHtml, kFrontendOrPhone, kWaterSurface,
  kCloudGeneration, kRainUpdate
};
enum class ViewEvidence { kUnattributed, kExecutedPhase, kPrimaryComposite, kExplicitOutput,
                          kConflict };
struct ViewClassification {
  ViewRole role = ViewRole::kUnknown;
  ViewFamily family = ViewFamily::kUnknown;
  ViewEvidence evidence = ViewEvidence::kUnattributed;
  bool operator==(const ViewClassification&) const = default;
};
struct ViewHints {
  // A current, unambiguous temporal composite association plus executed-camera
  // agreement. A screen-shaped projection or a GBuffer phase alone is not this.
  bool primary_composite = false;
  // Explicit host target registration/isolation evidence, never inferred from
  // the presence of a render target (ordinary world rendering has one too).
  bool isolated_ui = false;
  bool registered_offscreen = false;
};

inline ViewClassification ClassifyView(const GpuPassOrigin& origin, ViewHints hints) {
  ViewClassification value;
  if (!origin.attributed() || !origin.scope) return value;
  value.evidence = ViewEvidence::kExecutedPhase;
  switch (origin.retail_phase) {
    case 31: value.family = ViewFamily::kGBuffer; break;
    case 15: value.family = ViewFamily::kDrawScene; break;
    case 21: value = {ViewRole::kShadow, ViewFamily::kWarpShadow, value.evidence}; break;
    case 17: value = {ViewRole::kReflection, ViewFamily::kWaterReflection, value.evidence}; break;
    case 19: value = {ViewRole::kReflection, ViewFamily::kEnvironmentReflection, value.evidence}; break;
    case 20: value = {ViewRole::kReflection, ViewFamily::kInteriorReflection, value.evidence}; break;
    case 36: value = {ViewRole::kReflection, ViewFamily::kMirrorReflection, value.evidence}; break;
    case 2: value = {ViewRole::kUi, ViewFamily::kRadar, value.evidence}; break;
    case 13: value = {ViewRole::kUi, ViewFamily::kScript2D, value.evidence}; break;
    case 24: value = {ViewRole::kUi, ViewFamily::kHtml, value.evidence}; break;
    case 23: value.family = ViewFamily::kFrontendOrPhone; break;
    case 16: value.family = ViewFamily::kWaterSurface; break;
    case 32: value.family = ViewFamily::kCloudGeneration; break;
    case 35: value.family = ViewFamily::kRainUpdate; break;
    default: break;
  }
  const bool conflicting_main = hints.primary_composite &&
      (value.role != ViewRole::kUnknown || hints.isolated_ui || hints.registered_offscreen);
  const bool conflicting_ui = hints.isolated_ui &&
      (value.role == ViewRole::kShadow || value.role == ViewRole::kReflection);
  if (conflicting_main || conflicting_ui)
    return {ViewRole::kUnknown, value.family, ViewEvidence::kConflict};
  if (hints.primary_composite) {
    value.role = ViewRole::kMain;
    value.evidence = ViewEvidence::kPrimaryComposite;
  } else if (hints.isolated_ui) {
    value.role = ViewRole::kUi;
    value.evidence = ViewEvidence::kExplicitOutput;
  } else if (hints.registered_offscreen && value.role == ViewRole::kUnknown) {
    value.role = ViewRole::kOffscreen;
    value.evidence = ViewEvidence::kExplicitOutput;
  }
  return value;
}

struct SceneEpoch {
  uint64_t producer_generation = 0, arena_generation = 0, command_execution = 0;
  bool operator==(const SceneEpoch&) const = default;
};
struct InstanceData {
  uint64_t owner_identity = 0, owner_generation = 0;
  uint64_t occurrence = 0, producer_occurrence = 0;
  uint64_t history_identity = 0;
  uint32_t drawable = 0, model = 0, lod = 0, bucket = 0;
  uint32_t scene_id = UINT32_MAX, visibility_bucket = UINT32_MAX, render_category = UINT32_MAX;
  uint32_t pass_mask = 0, filter = 0, fade = 0;
  GeometryKind kind = GeometryKind::kUnknown;
  bool world_valid = false;
  std::array<float, 16> world{};
  bool operator==(const InstanceData&) const = default;
};
struct StreamData {
  std::shared_ptr<const ResourceVersion> resource;
  size_t offset = 0;
  uint32_t stride = 0;
  bool operator==(const StreamData&) const = default;
};
struct TextureData {
  std::shared_ptr<const ResourceVersion> resource;
  std::array<uint32_t, 6> fetch{};
  bool operator==(const TextureData&) const = default;
};
struct GeometryData {
  uint64_t declaration = 0;
  uint32_t element_count = 0;
  std::array<VertexElement, kMaximumVertexElementCount> elements{};
  std::array<StreamData, kVertexStreamCount> streams;
  std::shared_ptr<const ResourceVersion> indices, default_vertex;
  bool index32 = false;
  bool operator==(const GeometryData& other) const {
    if (declaration != other.declaration || element_count != other.element_count ||
        streams != other.streams || indices != other.indices || default_vertex != other.default_vertex ||
        index32 != other.index32) return false;
    for (size_t i = 0; i < element_count; ++i) {
      const auto& a = elements[i];
      const auto& b = other.elements[i];
      if (a.stream != b.stream || a.offset != b.offset || a.type != b.type ||
          a.method != b.method || a.usage != b.usage || a.usage_index != b.usage_index) return false;
    }
    return true;
  }
};
struct MaterialData {
  uint64_t vertex_shader = 0, pixel_shader = 0, shader_variant = 0;
  uint32_t material_owner = 0, material = 0, column = 0, explicit_technique = 0;
  uint32_t technique = 0, pass = 0, pass_mode = 0;
  core::FixedFunctionState fixed;
  std::array<TextureData, kTextureStageCount> textures;
  std::array<std::shared_ptr<const ResourceVersion>, 4> fallbacks;
  std::shared_ptr<const ResourceVersion> tone_lut;
  // Instance vertex inputs and temporal history belong to the owned pose,
  // not to material identity. Pixel and shared material parameters remain exact.
  std::shared_ptr<const Bytes> pixel_constants, shared_constants;
  uint32_t color_mask = 0;
  std::array<float, 3> depth_bias{};
  bool depth_clamp = false;
  bool opaque = false, temporal_variant = false;
  bool temporal_motion = false, temporal_reactive = false, temporal_ui = false, temporal_jitter = false;
  bool operator==(const MaterialData&) const = default;
};
struct ViewTarget {
  std::shared_ptr<const ResourceVersion> storage;
  uint64_t generation = 0;
  uint32_t format = 0, width = 0, height = 0, samples = 0;
  bool operator==(const ViewTarget&) const = default;
};
struct ViewData {
  ViewClassification classification;
  SceneEpoch epoch;
  GpuPassOrigin origin;
  uint64_t title_sequence = 0;
  uint32_t device = 0;
  bool camera_valid = false;
  std::array<float, 16> projection{}, inverse_view{};
  std::array<double, 6> viewport{};
  std::array<uint32_t, 4> scissor{};
  std::array<ViewTarget, kRenderTargetCount> colors;
  std::array<ViewTarget, 4> auxiliary_colors;
  ViewTarget depth;
  uint32_t width = 0, height = 0, logical_width = 0, logical_height = 0, samples = 0;
  bool operator==(const ViewData&) const = default;
};
struct PoseData {
  GeometryKind kind = GeometryKind::kUnknown;
  uint64_t version = 0;
  uint32_t geometry = 0, register_first = 0, register_count = 0;
  bool remapped_palette_valid = false;
  // Exact evaluated VS inputs include the resolved, remapped stack palette.
  // This does not pretend to be a reusable source skeleton or a universal
  // bone-register schema: the consuming translated shader identifies the ABI.
  uint64_t vertex_shader = 0;
  std::shared_ptr<const Bytes> evaluated_vertex_constants;
  // History is per instance/execution, even for instances sharing a material.
  // Retain complete shader ABI values; no guessed register partition is used.
  std::shared_ptr<const Bytes> previous_vertex, previous_shared, temporal_parameters;
  bool operator==(const PoseData&) const = default;
};

// Fingerprints select a small candidate bucket; full semantic equality remains
// authoritative. Do not hash object padding, pointer ownership bookkeeping or
// noncanonical float bits. A collision can cost a comparison, never fidelity.
class RecordFingerprint {
 public:
  void Word(uint64_t word) { value_ = (value_ ^ std::hash<uint64_t>{}(word)) * 1099511628211ull; }
  template <typename T> void Ref(const std::shared_ptr<T>& p) {
    Word(uint64_t(reinterpret_cast<uintptr_t>(p.get())));
  }
  template <typename T, size_t N> void Values(const std::array<T,N>& values) {
    for (const auto& v : values) Word(uint64_t(std::hash<T>{}(v)));
  }
  size_t value() const { return value_; }
 private:
  size_t value_ = 14695981039346656037ull;
};
inline size_t RecordHash(const InstanceData& d) {
  RecordFingerprint h;
  h.Word(d.owner_identity); h.Word(d.owner_generation); h.Word(d.occurrence);
  h.Word(d.producer_occurrence); h.Word(d.drawable); h.Word(d.model);
  h.Word(d.lod); h.Word(d.bucket); h.Values(d.world);
  return h.value();
}
inline size_t RecordHash(const GeometryData& d) {
  RecordFingerprint h;
  h.Word(d.declaration); h.Word(d.element_count); h.Word(d.index32);
  for (const auto& s : d.streams) { h.Ref(s.resource); h.Word(s.offset); h.Word(s.stride); }
  h.Ref(d.indices); h.Ref(d.default_vertex);
  return h.value();
}
inline size_t RecordHash(const MaterialData& d) {
  RecordFingerprint h;
  h.Word(d.vertex_shader); h.Word(d.pixel_shader); h.Word(d.shader_variant);
  h.Word(d.material_owner); h.Word(d.material); h.Word(d.technique); h.Word(d.pass);
  h.Ref(d.pixel_constants); h.Ref(d.shared_constants);
  for (const auto& t : d.textures) h.Ref(t.resource);
  for (const auto& t : d.fallbacks) h.Ref(t);
  h.Ref(d.tone_lut); h.Word(d.color_mask); h.Word(d.temporal_variant);
  return h.value();
}
inline size_t RecordHash(const ViewData& d) {
  RecordFingerprint h;
  h.Word(d.epoch.producer_generation); h.Word(d.epoch.arena_generation);
  h.Word(d.epoch.command_execution); h.Word(d.origin.scope); h.Word(d.title_sequence);
  h.Word(d.device); h.Word(d.width); h.Word(d.height); h.Word(d.samples);
  h.Values(d.projection); h.Values(d.inverse_view); h.Values(d.viewport); h.Values(d.scissor);
  for (const auto& t : d.colors) h.Ref(t.storage);
  for (const auto& t : d.auxiliary_colors) h.Ref(t.storage);
  h.Ref(d.depth.storage);
  return h.value();
}
inline size_t RecordHash(const PoseData& d) {
  RecordFingerprint h;
  h.Word(uint64_t(d.kind)); h.Word(d.version); h.Word(d.geometry);
  h.Word(d.vertex_shader); h.Ref(d.evaluated_vertex_constants);
  h.Ref(d.previous_vertex); h.Ref(d.previous_shared); h.Ref(d.temporal_parameters);
  return h.value();
}

template <typename Data>
struct SceneVersion {
  uint64_t id = 0;
  std::shared_ptr<const Budget::Lease> charge;
  Data data;
};
using SceneInstance = SceneVersion<InstanceData>;
using GeometryVersion = SceneVersion<GeometryData>;
using MaterialPassVersion = SceneVersion<MaterialData>;
using SceneView = SceneVersion<ViewData>;
using PoseVersion = SceneVersion<PoseData>;

struct SceneItem {
  std::shared_ptr<const Budget::Lease> charge;
  uint64_t occurrence = 0;
  SceneEpoch epoch;
  GpuPassOrigin origin;
  std::shared_ptr<const SceneInstance> instance;
  std::shared_ptr<const GeometryVersion> geometry;
  std::shared_ptr<const MaterialPassVersion> material;
  std::shared_ptr<const SceneView> view;
  std::shared_ptr<const PoseVersion> pose;
  PassKind pass_kind = PassKind::kGeometry;
  std::array<BufferUse, 4> storage_buffers{};
  Topology topology{};
  uint32_t guest_primitive = 0, first = 0, count = 0;
  int32_t base_vertex = 0;
  bool indexed = false;
  size_t index_offset = 0;
  // The storage/view records can be shared while each use publishes a distinct
  // content version. A later view with the same camera cannot erase this order.
  std::array<Attachment, kRenderTargetCount> colors;
  std::array<Attachment, 4> auxiliary_colors;
  Attachment depth;
  std::shared_ptr<const Submission> submission;
};

enum class PublicationFailure { kNone, kIncomplete, kCapacity, kAllocation };
struct PublishedItem {
  std::shared_ptr<const SceneItem> item;
  PublicationFailure failure = PublicationFailure::kNone;
  explicit operator bool() const { return bool(item); }
};

// Reserve the exact output versions before publishing a draw's immutable scene
// records. This mutates only the still-private Packet on complete success. The
// caller commits SurfaceResource/auxiliary metadata and the returned counter
// after successful encoding; a refusal or pre-encode fallback commits nothing.
// before_serial must already describe the actual attachment storage, including
// load clears and previous temporal auxiliary writes. Zero is not a per-frame
// reset for a persistent image.
inline std::optional<uint64_t> PlanOutputVersions(Packet& packet, uint64_t current_serial,
    uint32_t written_colors, bool write_depth, uint32_t written_auxiliary) noexcept {
  static_assert(kRenderTargetCount == 4);
  constexpr uint32_t mask = 15;
  if ((written_colors & ~mask) || (written_auxiliary & ~mask)) return {};
  std::array<uint64_t, kRenderTargetCount> colors{};
  std::array<uint64_t, 4> auxiliary{};
  std::array<uint64_t, 4> buffers{};
  uint64_t depth = 0;
  auto next = current_serial;
  const auto plan = [&](const Attachment& attachment, bool written, uint64_t& after) {
    after = attachment.before_serial;
    if (!attachment.storage) return true;
    if (attachment.before_serial > current_serial) return false;
    if (!written) return true;
    if (next == std::numeric_limits<uint64_t>::max()) return false;
    after = ++next;
    return true;
  };
  for (size_t i = 0; i < packet.colors.size(); ++i)
    if (!plan(packet.colors[i], (written_colors & (uint32_t{1} << i)) != 0, colors[i])) return {};
  if (!plan(packet.depth, write_depth, depth)) return {};
  for (size_t i = 0; i < packet.auxiliary_colors.size(); ++i)
    if (!plan(packet.auxiliary_colors[i], (written_auxiliary & (uint32_t{1} << i)) != 0,
              auxiliary[i])) return {};
  for (size_t i = 0; i < packet.storage_buffers.size(); ++i) {
    const auto& use = packet.storage_buffers[i];
    buffers[i] = use.before_serial;
    if (!use.storage) continue;
    if (use.before_serial > current_serial) return {};
    if (use.write) {
      if (next == std::numeric_limits<uint64_t>::max()) return {};
      buffers[i] = ++next;
    }
  }
  for (size_t i = 0; i < packet.storage_buffers.size(); ++i)
    packet.storage_buffers[i].after_serial = buffers[i];
  for (size_t i = 0; i < packet.colors.size(); ++i) packet.colors[i].after_serial = colors[i];
  packet.depth.after_serial = depth;
  for (size_t i = 0; i < packet.auxiliary_colors.size(); ++i)
    packet.auxiliary_colors[i].after_serial = auxiliary[i];
  return next;
}

enum class SealKind { kExecutionCutoff, kCompletedTask };
struct SealEvidence {
  SealKind kind = SealKind::kExecutionCutoff;
  // A cutoff is a submitting-thread occurrence boundary, never a whole frame.
  uint64_t last_occurrence = 0;
  SceneEpoch task;
  uint32_t terminal_serial = 0, executed_commands = 0;
  // These come from the independently verified task completion hook; builders
  // returning or Present occurring must not set them.
  bool producer_closed = false, terminal_executed = false, nested_scopes_closed = false;
};
struct SceneSegment {
  std::shared_ptr<const Budget::Lease> charge;
  SealEvidence evidence;
  std::vector<std::shared_ptr<const SceneItem>> items;
};

// Builds the semantic records before a pass acquires exclusive draw ownership.
// Weak interning shares unchanged immutable values without keeping abandoned
// assets alive; budget charges follow actual external/queued/GPU consumers.
class ScenePublication {
 public:
  explicit ScenePublication(size_t bytes = 16777216, size_t records_per_kind = 4096)
      : budget_(std::make_shared<Budget>(bytes)), limit_(records_per_kind) {}
  PublishedItem Publish(const Packet& packet, ViewHints hints = {}) noexcept {
    if (!packet.occurrence || !packet.count || !packet.vertex_shader ||
        !packet.vertex_constants || (packet.pixel_shader && !packet.pixel_constants) || !packet.shared_constants ||
        packet.element_count > packet.elements.size() || (packet.indexed && !packet.indices))
      return {{}, PublicationFailure::kIncomplete};
    const auto finite = [](const auto& values) {
      return std::ranges::all_of(values, [](auto value) { return std::isfinite(value); });
    };
    const auto& context = packet.context;
    if (context.pose_valid &&
        (!context.pose_version || !context.pose_geometry || context.pose_geometry != context.geometry ||
         context.pose_register_first != 64 || !context.pose_register_count ||
         context.pose_register_count > 192 || context.pose_register_count % 3 ||
         packet.vertex_constants->values.size() <
             (size_t(context.pose_register_first) + context.pose_register_count) * sizeof(std::array<float, 4>)))
      return {{}, PublicationFailure::kIncomplete};
    if ((context.world_valid && !finite(context.world)) ||
        (context.camera_valid && (!finite(context.projection) || !finite(context.inverse_view))))
      return {{}, PublicationFailure::kIncomplete};
    try {
      auto charge = budget_->Acquire(sizeof(SceneItem));
      if (!charge) return {{}, PublicationFailure::kCapacity};
      auto item = std::make_shared<SceneItem>();
      item->charge = std::move(charge);
      item->occurrence = packet.occurrence;
      item->epoch = {context.producer_generation, context.arena_generation, context.command_execution};
      item->origin = packet.origin;
      InstanceData instance;
      if (context.identity_valid && context.owner && context.owner_identity && context.owner_generation &&
          context.producer_generation && context.command_generation && context.arena_generation &&
          context.command_execution && context.command && context.producer_occurrence) {
        instance.owner_identity = context.owner_identity;
        instance.owner_generation = context.owner_generation;
        // A valid entity lifetime is necessary but insufficient. The producer
        // must have independently validated this particular mesh history key.
        instance.history_identity = packet.history_identity;
      }
      instance.occurrence = context.instance_occurrence;
      instance.producer_occurrence = context.producer_occurrence;
      instance.drawable = context.drawable;
      instance.model = context.model;
      instance.lod = context.lod;
      instance.bucket = context.bucket;
      instance.scene_id = context.scene_id;
      instance.visibility_bucket = context.visibility_bucket;
      instance.render_category = context.render_category;
      instance.pass_mask = context.pass_mask;
      instance.filter = context.filter;
      instance.fade = context.producer_fade;
      instance.kind = context.kind;
      instance.world_valid = context.world_valid;
      instance.world = context.world;
      item->instance = Intern(std::move(instance), instances_);

      GeometryData geometry;
      geometry.declaration = packet.declaration;
      geometry.element_count = packet.element_count;
      geometry.elements = packet.elements;
      for (size_t i = 0; i < geometry.streams.size(); ++i)
        geometry.streams[i] = {packet.streams[i].resource, packet.streams[i].offset, packet.streams[i].stride};
      geometry.indices = packet.indices;
      geometry.default_vertex = packet.default_vertex;
      geometry.index32 = packet.index32;
      item->geometry = Intern(std::move(geometry), geometries_);

      MaterialData material;
      material.vertex_shader = packet.vertex_shader;
      material.pixel_shader = packet.pixel_shader;
      material.shader_variant = packet.shader_variant;
      material.material_owner = context.material_owner;
      material.material = context.material;
      material.column = context.column;
      material.explicit_technique = context.explicit_technique;
      material.technique = context.technique;
      material.pass = context.pass;
      material.pass_mode = context.pass_mode;
      material.fixed = packet.fixed;
      for (size_t i = 0; i < material.textures.size(); ++i)
        material.textures[i] = {packet.textures[i].resource, packet.textures[i].fetch};
      material.fallbacks = packet.fallbacks;
      material.tone_lut = packet.tone_lut;
      material.pixel_constants = packet.pixel_constants;
      material.shared_constants = packet.shared_constants;
      material.color_mask = packet.color_mask;
      material.depth_bias = packet.depth_bias;
      material.depth_clamp = packet.depth_clamp;
      material.opaque = packet.opaque;
      material.temporal_variant = packet.temporal_variant;
      material.temporal_motion = packet.temporal_motion;
      material.temporal_reactive = packet.temporal_reactive;
      material.temporal_ui = packet.temporal_ui;
      material.temporal_jitter = packet.temporal_jitter;
      item->material = Intern(std::move(material), materials_);

      ViewData view;
      hints.primary_composite |= packet.primary_gbuffer;
      hints.isolated_ui |= packet.temporal_ui;
      view.classification = ClassifyView(packet.origin, hints);
      view.epoch = item->epoch;
      view.origin = packet.origin;
      view.title_sequence = context.submitted_sequence;
      view.device = context.device;
      view.camera_valid = context.camera_valid;
      view.projection = context.projection;
      view.inverse_view = context.inverse_view;
      view.viewport = packet.viewport;
      view.scissor = packet.scissor_bounds;
      for (size_t i = 0; i < view.colors.size(); ++i) view.colors[i] = Target(packet.colors[i]);
      for (size_t i = 0; i < view.auxiliary_colors.size(); ++i)
        view.auxiliary_colors[i] = Target(packet.auxiliary_colors[i]);
      view.depth = Target(packet.depth);
      view.width = packet.width;
      view.height = packet.height;
      view.logical_width = packet.logical_width;
      view.logical_height = packet.logical_height;
      view.samples = packet.samples;
      item->view = Intern(std::move(view), views_);
      PoseData pose;
      pose.kind = context.kind;
      pose.vertex_shader = packet.vertex_shader;
      pose.evaluated_vertex_constants = packet.vertex_constants;
      pose.previous_vertex = packet.previous_vertex;
      pose.previous_shared = packet.previous_shared;
      pose.temporal_parameters = packet.temporal_parameters;
      if (context.pose_valid) {
        pose.version = context.pose_version;
        pose.geometry = context.pose_geometry;
        pose.register_first = context.pose_register_first;
        pose.register_count = context.pose_register_count;
        pose.remapped_palette_valid = true;
      }
      item->pose = Intern(std::move(pose), poses_);
      if (!item->instance || !item->geometry || !item->material || !item->view || !item->pose)
        return {{}, PublicationFailure::kCapacity};
      item->pass_kind = packet.pass_kind;
      item->storage_buffers = packet.storage_buffers;
      item->topology = packet.topology;
      item->guest_primitive = packet.guest_primitive;
      item->first = packet.first;
      item->count = packet.count;
      item->base_vertex = packet.base_vertex;
      item->indexed = packet.indexed;
      item->index_offset = packet.index_offset;
      item->colors = packet.colors;
      item->auxiliary_colors = packet.auxiliary_colors;
      item->depth = packet.depth;
      item->submission = packet.submission;
      return {std::move(item), PublicationFailure::kNone};
    } catch (...) {
      return {{}, PublicationFailure::kAllocation};
    }
  }

  std::shared_ptr<const SceneSegment> Seal(std::span<const std::shared_ptr<const SceneItem>> items,
                                         const SealEvidence& evidence) noexcept {
    if (items.empty() || items.size() > limit_ || !evidence.last_occurrence ||
        (evidence.kind != SealKind::kExecutionCutoff && evidence.kind != SealKind::kCompletedTask)) return {};
    if (evidence.kind == SealKind::kCompletedTask &&
        (!evidence.task.producer_generation || !evidence.task.arena_generation ||
         !evidence.task.command_execution || !evidence.executed_commands ||
         !evidence.producer_closed || !evidence.terminal_executed || !evidence.nested_scopes_closed)) return {};
    uint64_t previous = 0;
    for (const auto& item : items) {
      if (!item || item->occurrence <= previous || item->occurrence > evidence.last_occurrence ||
          (evidence.kind == SealKind::kCompletedTask && item->epoch != evidence.task)) return {};
      previous = item->occurrence;
    }
    if (previous != evidence.last_occurrence ||
        items.size() > (SIZE_MAX - sizeof(SceneSegment)) / sizeof(items.front())) return {};
    try {
      auto charge = budget_->Acquire(sizeof(SceneSegment) + items.size() * sizeof(items.front()));
      if (!charge) return {};
      auto result = std::make_shared<SceneSegment>();
      result->charge = std::move(charge);
      result->evidence = evidence;
      result->items.assign(items.begin(), items.end());
      return result;
    } catch (...) { return {}; }
  }

  size_t retained_bytes() const { return budget_->live(); }
  size_t peak_retained_bytes() const { return budget_->peak(); }

 private:
  template <typename Data>
  using RecordCache = std::unordered_multimap<size_t,std::weak_ptr<const SceneVersion<Data>>>;
  template <typename Data>
  std::shared_ptr<const SceneVersion<Data>> Intern(Data data, RecordCache<Data>& cache) {
    const size_t fingerprint = RecordHash(data);
    auto [first,last] = cache.equal_range(fingerprint);
    for (auto entry=first;entry!=last;) {
      auto version=entry->second.lock();
      if (!version) entry=cache.erase(entry);
      else {
        if (version->data==data) return version;
        ++entry;
      }
    }
    // Expiration removes only the index. Published scenes retain the actual
    // versions independently, including across lookup collisions and trimming.
    // A full index of live records is memoization pressure, not a reason to
    // refuse a draw: drop the memo once instead of rescanning it per record.
    if (cache.size()>=limit_) {
      std::erase_if(cache,[](const auto& entry){return entry.second.expired();});
      if (cache.size() >= limit_) cache.clear();
    }
    if (next_id_ == std::numeric_limits<uint64_t>::max()) return {};
    auto charge = budget_->Acquire(sizeof(SceneVersion<Data>));
    if (!charge) return {};
    auto result = std::make_shared<const SceneVersion<Data>>(
        SceneVersion<Data>{next_id_++, std::move(charge), std::move(data)});
    cache.emplace(fingerprint,result);
    return result;
  }
  static ViewTarget Target(const Attachment& attachment) {
    return {attachment.storage, attachment.generation, attachment.format,
            attachment.width, attachment.height, attachment.samples};
  }
  std::shared_ptr<Budget> budget_;
  size_t limit_;
  uint64_t next_id_ = 1;
  RecordCache<InstanceData> instances_;
  RecordCache<GeometryData> geometries_;
  RecordCache<MaterialData> materials_;
  RecordCache<ViewData> views_;
  RecordCache<PoseData> poses_;
};

enum class ResourceUseRole { kVertex, kIndex, kShaderBuffer, kSampled, kColor, kDepth, kAuxiliary };
struct StorageLocation {
  StorageKey storage;
  SubresourceRange range;
};
enum class DependencyFailure { kNone, kMissingRecord, kUnknownStorage, kCapacity,
                               kVersionConflict, kFeedback, kAllocation };
struct SceneDependencies {
  std::vector<ResourceUse> uses;
  DependencyFailure failure = DependencyFailure::kNone;
  explicit operator bool() const { return failure == DependencyFailure::kNone; }
};

// The backend supplies the physical storage root, its lifetime generation, and
// the complete sampled/written mip/layer/aspect range. An API view or sampler
// ID is insufficient: different aliases of one allocation must resolve alike.
// This enumerates only inputs and outputs of the owned draw. CPU bookkeeping,
// resource publication, and persistent state operations still need their own
// explicit passes or ordered boundaries; no completeness claim covers them.
template <typename Locate>
SceneDependencies BuildDependencies(const SceneItem& item, Locate&& locate,
                                    size_t maximum_uses = 128) noexcept {
  SceneDependencies result;
  if (!item.geometry || !item.material || !item.view) {
    result.failure = DependencyFailure::kMissingRecord;
    return result;
  }
  try {
    const auto add = [&](const std::shared_ptr<const ResourceVersion>& resource,
                         ResourceUseRole role, Access access, uint64_t before, uint64_t after) {
      if (!resource || result.failure != DependencyFailure::kNone) return;
      const std::optional<StorageLocation> location = locate(*resource, role);
      if (!location || !location->storage.allocation || !location->storage.generation) {
        result.failure = DependencyFailure::kUnknownStorage;
        return;
      }
      ResourceUse use{location->storage, location->range, access, before, after, resource};
      for (const auto& old : result.uses) {
        if (old.storage != use.storage || !Overlaps(old.range, use.range)) continue;
        if (old.access != Access::kRead || use.access != Access::kRead) {
          result.failure = DependencyFailure::kFeedback;
          return;
        }
        if (old.range == use.range) {
          if (old.before != use.before) result.failure = DependencyFailure::kVersionConflict;
          return;
        }
      }
      if (result.uses.size() >= maximum_uses) {
        result.failure = DependencyFailure::kCapacity;
        return;
      }
      result.uses.push_back(std::move(use));
    };
    const auto read = [&](const std::shared_ptr<const ResourceVersion>& resource, ResourceUseRole role) {
      if (resource) add(resource, role, Access::kRead, resource->identity.content_version,
                        resource->identity.content_version);
    };
    const auto& geometry = item.geometry->data;
    const auto& material = item.material->data;
    for (const auto& stream : geometry.streams) read(stream.resource, ResourceUseRole::kVertex);
    if (item.indexed) read(geometry.indices, ResourceUseRole::kIndex);
    read(geometry.default_vertex, ResourceUseRole::kVertex);
    read(material.tone_lut, ResourceUseRole::kShaderBuffer);
    for (const auto& buffer : item.storage_buffers) {
      if (buffer.storage && (buffer.write ? buffer.after_serial <= buffer.before_serial
                                        : buffer.after_serial != buffer.before_serial)) {
        result.failure = DependencyFailure::kVersionConflict;
        break;
      }
      add(buffer.storage, ResourceUseRole::kShaderBuffer, buffer.write ? Access::kReadWrite : Access::kRead,
          buffer.before_serial, buffer.after_serial);
    }
    for (const auto& texture : material.textures) read(texture.resource, ResourceUseRole::kSampled);
    for (const auto& fallback : material.fallbacks) read(fallback, ResourceUseRole::kSampled);
    const auto target = [&](const Attachment& attachment, ResourceUseRole role) {
      if (attachment.after_serial < attachment.before_serial) {
        result.failure = DependencyFailure::kVersionConflict;
        return;
      }
      add(attachment.storage, role,
          attachment.after_serial == attachment.before_serial ? Access::kRead : Access::kReadWrite,
          attachment.before_serial, attachment.after_serial);
    };
    for (const auto& attachment : item.colors) target(attachment, ResourceUseRole::kColor);
    for (const auto& attachment : item.auxiliary_colors) target(attachment, ResourceUseRole::kAuxiliary);
    target(item.depth, ResourceUseRole::kDepth);
    // Partial dependency lists must never be mistaken for complete admission.
    if (result.failure != DependencyFailure::kNone) result.uses.clear();
    return result;
  } catch (...) {
    result.uses.clear();
    result.failure = DependencyFailure::kAllocation;
    return result;
  }
}

}  // namespace rex::graphics::gta4_native::scene
