// RAGE drawable, model and material publication scopes.
namespace scene_host {
namespace scene = rex::graphics::gta4_native::scene;
std::atomic<uint64_t> next_instance_occurrence{1};
bool Readable(uint8_t* base, uint32_t address, size_t size) {
  auto* kernel = REX_KERNEL_STATE();
  auto* memory = kernel ? kernel->memory() : nullptr;
  if (!base || !memory || !address || !size || size - 1 > UINT32_MAX - address) return false;
  const uint32_t last = address + uint32_t(size - 1);
  auto* heap = memory->LookupHeap(address);
  if (!heap || heap != memory->LookupHeap(last)) return false;
  using rex::memory::PageAccess;
  const auto access = heap->QueryRangeAccess(address, last);
  return access == PageAccess::kReadOnly || access == PageAccess::kReadWrite ||
      access == PageAccess::kExecuteReadOnly || access == PageAccess::kExecuteReadWrite;
}
bool Matrix(uint8_t* base, uint32_t address, std::array<float, 16>& output) {
  return Readable(base, address, sizeof(output)) && LoadFiniteGuestFloats(base, address, output);
}
struct CameraInputs {
  uint32_t view = 0;
  bool valid = false;
  std::array<uint32_t, 16> raw_projection{}, raw_inverse{};
  std::array<float, 16> projection{}, inverse_view{};
};
thread_local CameraInputs camera;

const CameraInputs& PublishCamera(uint8_t* base, uint32_t view) {
  constexpr size_t matrix_bytes = sizeof(camera.raw_projection);
  static_assert(kViewportProjectionOffset >= kViewportViewInverseOffset);
  constexpr size_t range = kViewportProjectionOffset - kViewportViewInverseOffset + matrix_bytes;
  if (!view || uint64_t(view) + kViewportProjectionOffset + matrix_bytes > uint64_t(UINT32_MAX) + 1 ||
      !Readable(base, view + kViewportViewInverseOffset, range)) {
    camera = {};
    return camera;
  }
  const auto* projection = base + view + kViewportProjectionOffset;
  const auto* inverse = base + view + kViewportViewInverseOffset;
  if (camera.view == view &&
      !std::memcmp(projection, camera.raw_projection.data(), matrix_bytes) &&
      !std::memcmp(inverse, camera.raw_inverse.data(), matrix_bytes)) return camera;
  camera.view = view;
  std::memcpy(camera.raw_projection.data(), projection, matrix_bytes);
  std::memcpy(camera.raw_inverse.data(), inverse, matrix_bytes);
  camera.valid = LoadFiniteGuestFloats(base, view + kViewportProjectionOffset, camera.projection) &&
                 LoadFiniteGuestFloats(base, view + kViewportViewInverseOffset, camera.inverse_view);
  if (!camera.valid) { camera.projection = {}; camera.inverse_view = {}; }
  return camera;
}

class DrawableScope {
 public:
  DrawableScope(uint8_t* base, const scene::Context& c)
      : previous_(current), command_(scene::executing_command.occurrence),
        phase_(gta4::gpu_pass::current.scope), identity_(gta4::scene_identity::Current(base)),
        instance_(std::make_shared<const scene::DrawableInstance>(scene::DrawableInstance{
            c.instance_occurrence, c.drawable, c.material_owner, c.bucket, c.lod})) { current = this; }
  ~DrawableScope() { current = previous_; }
  DrawableScope(const DrawableScope&) = delete;
  DrawableScope& operator=(const DrawableScope&) = delete;
  static const DrawableScope* Active(const scene::Context& c) {
    return current && current->instance_->occurrence == c.instance_occurrence &&
           current->command_ == scene::executing_command.occurrence &&
           current->phase_ == gta4::gpu_pass::current.scope ? current : nullptr;
  }
  const auto& instance() const { return instance_; }
  const auto& identity() const { return identity_; }
 private:
  static inline thread_local DrawableScope* current = nullptr;
  DrawableScope* previous_;
  uint64_t command_, phase_;
  gta4::scene_identity::Resolved identity_;
  std::shared_ptr<const scene::DrawableInstance> instance_;
};

class Scope {
 public:
  enum class Kind { kRigidDrawable, kPosedDrawable, kModel, kPosedModel, kGeometry, kReplay };
  Scope(Kind kind, PPCContext& ctx, uint8_t* base) : active_(scene::UsesSceneBackend()) {
    if (!active_) return;
    previous_ = scene::current;
    auto& c = scene::current;
    if (kind == Kind::kRigidDrawable || kind == Kind::kPosedDrawable) {
      c = {};
      c.instance_occurrence = next_instance_occurrence.fetch_add(1, std::memory_order_relaxed);
      c.drawable = ctx.r3.u32; c.material_owner = ctx.r4.u32;
      const bool rigid = kind == Kind::kRigidDrawable;
      c.kind = rigid ? scene::GeometryKind::kRigid : scene::GeometryKind::kPosed;
      c.bucket = rigid ? ctx.r6.u32 : ctx.r7.u32;
      c.lod = rigid ? ctx.r7.u32 : ctx.r8.u32;
      drawable_.emplace(base, c);
    } else if (kind == Kind::kModel || kind == Kind::kPosedModel) {
      c.model = ctx.r3.u32; c.geometry = 0;
      c.material = c.technique = c.pass = 0;
      if (kind == Kind::kPosedModel) c.kind = scene::GeometryKind::kPosed;
    } else if (kind == Kind::kGeometry) {
      c.geometry = ctx.r3.u32;
    } else {
      c.cached_replay = 1;
      // Replay replaces shader constants with an owned captured bank. Until
      // that bank is proven to encode this outer world, the world is a hint
      // we must not publish as a validated transform or temporal-history key.
      c.world_valid = 0;
      c.world = {};
    }
  }
  ~Scope() { if (active_) scene::current = previous_; }
 private:
  std::optional<DrawableScope> drawable_;
  bool active_;
  scene::Context previous_{};
};
void World(uint8_t* base, uint32_t source) {
  if (!scene::UsesSceneBackend() || !scene::current.instance_occurrence) return;
  // lvx in generated sub_828BD250 aligns each source row down to 16 bytes.
  auto& c = scene::current;
  c.matrix_source = source;
  c.world_valid = Matrix(base, source & 0xFFFFFFF0u, c.world);
}
void Select(uint32_t material, uint32_t column, uint32_t explicit_handle) {
  if (!scene::UsesSceneBackend()) return;
  auto& c = scene::current;
  c.material = material; c.column = column; c.explicit_technique = explicit_handle;
  c.technique = c.pass = c.pass_mode = 0;
}
void Pass(uint32_t material, uint32_t mode) {
  if (!scene::UsesSceneBackend()) return;
  scene::current.material = material; scene::current.pass_mode = mode;
}
void Draw(uint8_t* base, uint32_t device, std::span<const uint8_t> replay_vertex) {
  if (!scene::UsesSceneBackend()) return;
  const gta4::scene_resources::ReadTransaction resources;
  auto& c = scene::current;
  const auto* drawable = DrawableScope::Active(c);
  const auto provenance = drawable && scene::executing_command.occurrence ? drawable->identity() : gta4::scene_identity::Current(base);
  c.owner_identity = provenance.producer.owner.generation;
  c.owner_generation = provenance.producer.owner.generation;
  c.producer_generation = provenance.task_generation;
  c.command_generation = provenance.command_generation;
  c.arena_generation = provenance.page_epoch;
  c.command_execution = provenance.execution;
  c.producer_occurrence = provenance.producer.occurrence;
  c.owner = provenance.producer.owner.address;
  c.command = provenance.command;
  c.command_serial = provenance.serial;
  c.identity_valid = bool(provenance) && bool(provenance.producer.owner);
  c.producer_function = provenance.producer.function;
  c.scene_id = provenance.producer.selection.scene;
  c.visibility_bucket = provenance.producer.selection.bucket;
  c.render_category = provenance.producer.selection.category;
  c.pass_mask = provenance.producer.selection.pass_mask;
  c.filter = provenance.producer.selection.filter;
  c.producer_category = provenance.producer.category;
  c.producer_mode = provenance.producer.mode;
  c.producer_fade = provenance.producer.fade;
  c.pose_version = 0;
  c.pose_geometry = c.pose_register_first = c.pose_register_count = c.pose_valid = 0;
  c.device = device; c.camera_valid = 0; c.view = 0;
  c.submitted_sequence = 0;
  c.allocations = {};
  if (!Readable(base, device, kGuestDeviceSize)) return;
  if (c.geometry) {
    const auto* palette = replay_vertex.empty() ? gta4::scene_producer::AppliedPalette(device)
                                                : gta4::scene_resources::AppliedPalette(replay_vertex);
    if (palette && palette->geometry == c.geometry) {
      c.pose_version = palette->version;
      c.pose_geometry = palette->geometry;
      c.pose_register_first = palette->first_register;
      c.pose_register_count = palette->register_count;
      c.pose_valid = 1;
    }
  }
  c.submitted_sequence = uint64_t(LoadU32(base, device + kSubmittedFrameOffset)) + 1;
  c.view = LoadU32(base, kCurrentViewportGlobal);
  const auto& current_camera = PublishCamera(base, c.view);
  c.camera_valid = current_camera.valid;
  c.projection = current_camera.projection;
  c.inverse_view = current_camera.inverse_view;
  // Read the actual active globals after pass application, also while a cached
  // list has installed ScopedReplayDrawState. Never dereference them later.
  c.technique = LoadU32(base, kActiveDeferredTechniqueGlobal);
  c.pass = LoadU32(base, 0x831C3DDC);
}
}  // namespace scene_host
