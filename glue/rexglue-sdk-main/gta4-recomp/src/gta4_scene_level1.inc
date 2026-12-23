// Level 1 phase takeover: rigid CDrawEntityDC executions (vtable 0x82001070,
// execute sub_821BB6D8, generated .4:14324) that the render thread executes
// inside the retail SceneToGBuffer pass (retail phase 31). Execution-time pass
// attribution comes from gta4::gpu_pass::current (ScopedExecutedList in the
// sub_821BB2D0 hook), never from the recording-time phase markers.
//
// Admitted draws keep every per-instance guest side effect (quaternion
// normalisation, world matrix build/upload, ambient globals, stencil id) and
// the existing host model/material/geometry walk. Each material pass is looked
// up in a per-pass material cache keyed by (shader instance, technique, pass,
// render mode) and validated against the freshly evaluated texture bindings,
// programs and boolean constants. A validated hit publishes the cached
// immutable binding record, giving the Metal consumer a stable material id.
// Constants, raster state (which carries the per-entity stencil id, viewport
// and clip planes) and geometry are always published live.
namespace level1 {
namespace scene = rex::graphics::gta4_native::scene;
REXCVAR_DEFINE_BOOL(gta4_level1_rigid_entities, false, "GTA IV/Graphics",
                    "Level 1: validated per-pass material binding cache for rigid entity draws "
                    "in SceneToGBuffer (stable binding records and material tags; the lean Metal "
                    "path does not depend on it)");
REXCVAR_DEFINE_BOOL(gta4_level1_profile, false, "GTA IV/Diagnostics",
                    "Level 1: time each material pass application and geometry dispatch on the "
                    "render thread (split by Level 1 admission) in the gta4-level1-cpu report");
REXCVAR_DEFINE_BOOL(gta4_level1_material_verify, false, "GTA IV/Diagnostics",
                    "Level 1: record-and-compare mode; every material-cache hit is compared "
                    "with the freshly evaluated pass and the cached record is never published");

constexpr uint32_t kSceneToGBuffer = 31;              // RetailGpuPassName(31)
constexpr uint32_t kModelInfoTable = 0x82B3A1A0;      // generated .4:14324 (lhz +48)
constexpr uint32_t kRigidDrawableEntry = 0x828CC158;  // slot 8 (+32) gtaDrawable/fragDrawable/rmcDrawable
constexpr uint32_t kMaterialOverride = 0x831C2F54;    // sub_828C4078 (generated .65:39133)
constexpr uint32_t kCustomCollector = 0x831C2F0C;     // sub_828C4338 collector test
constexpr uint32_t kRenderMode = 0x82B0D1F8;

enum Fallback : uint32_t {
  kNotGBuffer, kCaptureMode, kUnreadable, kExtendedFlags, kOverride, kCollector,
  kNoDrawable, kNotRigid, kFallbackCount
};
constexpr const char* kFallbackNames[kFallbackCount] = {
  "not-gbuffer", "capture-mode", "unreadable", "extended-flags", "material-override",
  "custom-collector", "no-drawable", "not-rigid"};

struct Counters {
  std::atomic<uint64_t> executed{0}, taken{0}, passes{0}, hits{0}, misses{0}, content_changes{0};
  std::atomic<uint64_t> verified{0}, mismatches{0}, raster_varies{0}, tagged{0}, evictions{0};
  std::array<std::atomic<uint64_t>, kFallbackCount> fallback{};
  std::array<std::atomic<uint64_t>, 40> phases{};  // executed DCs by retail phase (39 = unattributed)
  std::atomic<uint64_t> changed_handles{0}, changed_fetch{0}, dc_executions{0}, fetch_null_handle{0};
  // Diagnostic breakdown of content changes: per texture stage (handle or
  // fetch differs) and per fetch word (handle equal, word differs).
  std::array<std::atomic<uint64_t>, rex::graphics::gta4_native::kTextureStageCount> stage_handle{}, stage_fetch{};
  std::array<std::atomic<uint64_t>, 6> fetch_word{};
};
Counters counters;

// Render-thread cost accounting ([1] = admitted rigid pass, [0] = other passes).
struct PassTiming {
  std::array<std::atomic<uint64_t>, 2> apply_ns{}, applies{}, geometry_ns{}, geometries{};
};
PassTiming timing;
uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The render thread is the only executor of deferred DCs; these are scoped.
thread_local bool entity_active = false;
struct PassKey {
  uint32_t material = 0, technique = 0, pass = 0, mode = 0;
  bool operator==(const PassKey&) const = default;
};
struct PassKeyHash {
  size_t operator()(const PassKey& k) const noexcept {
    return size_t(XXH3_64bits(&k, sizeof(k)));
  }
};
thread_local PassKey pass_key{};
thread_local bool pass_active = false;
thread_local uint32_t pass_record = 0;  // nonzero while a cached pass's geometry executes

Fallback Admit(uint8_t* base, uint32_t command) {
  const auto& origin = gta4::gpu_pass::current;
  ++counters.phases[origin.attributed() && origin.retail_phase < 39 ? origin.retail_phase : 39];
  if (!origin.attributed() || origin.retail_phase != kSceneToGBuffer) return kNotGBuffer;
  if (g_active_native_capture.active || PhoneCaptureActive() || TvDetailActive()) return kCaptureMode;
  if (!scene_host::Readable(base, command, 56)) return kUnreadable;
  if (LoadU8(base, command + 54) & 3) return kExtendedFlags;
  if (LoadU32(base, kMaterialOverride)) return kOverride;
  if (LoadU32(base, kCustomCollector)) return kCollector;
  const uint32_t model = LoadU32(base, kModelInfoTable + uint32_t(LoadU16(base, command + 48)) * 4);
  if (!model || !scene_host::Readable(base, model + 8, 8)) return kNoDrawable;
  const uint32_t primary = LoadU32(base, model + 8);
  const uint32_t secondary = primary ? 0 : LoadU32(base, model + 12);
  uint32_t drawable = 0;
  if (primary && scene_host::Readable(base, primary + 180, 4)) drawable = LoadU32(base, primary + 180);
  else if (secondary && scene_host::Readable(base, secondary, 4)) drawable = LoadU32(base, secondary);
  if (!drawable || !scene_host::Readable(base, drawable, 4)) return kNoDrawable;
  const uint32_t vtable = LoadU32(base, drawable);
  if (!scene_host::Readable(base, vtable + 32, 4) || LoadU32(base, vtable + 32) != kRigidDrawableEntry)
    return kNotRigid;
  return kFallbackCount;
}

void Report(uint8_t* base) {
  static uint32_t last_frame = 0;
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  if (!device) return;
  const uint32_t frame = LoadU32(base, device + kSubmittedFrameOffset);
  if (frame == last_frame || frame % 300) return;
  last_frame = frame;
  const auto f = [](const auto& value) { return value.load(std::memory_order_relaxed); };
  // Cumulative CPU time of the executing (render) thread, independent of the
  // Level 1 cvar, for same-condition per-frame/per-draw comparisons.
  // POSIX clock_gettime (rather than Darwin's clock_gettime_nsec_np) so this
  // also builds on Linux.
  timespec thread_cpu{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_cpu);
  const uint64_t thread_cpu_ns =
      uint64_t(thread_cpu.tv_sec) * 1'000'000'000ull + uint64_t(thread_cpu.tv_nsec);
  REXLOG_INFO("gta4-level1-cpu: frame={} render-thread-cpu-ns={} dc-executions={} "
              "apply-ns={},{} applies={},{} geometry-ns={},{} geometries={},{}",
              frame, thread_cpu_ns, f(counters.dc_executions),
              f(timing.apply_ns[0]), f(timing.apply_ns[1]), f(timing.applies[0]), f(timing.applies[1]),
              f(timing.geometry_ns[0]), f(timing.geometry_ns[1]), f(timing.geometries[0]), f(timing.geometries[1]));
  if (!REXCVAR_GET(gta4_level1_rigid_entities)) return;
  std::string fallbacks;
  for (uint32_t i = 0; i < kFallbackCount; ++i)
    fallbacks += fmt::format(" fallback-{}={}", kFallbackNames[i], f(counters.fallback[i]));
  for (uint32_t i = 0; i < counters.phases.size(); ++i)
    if (const auto count = f(counters.phases[i])) fallbacks += fmt::format(" phase{}={}", i, count);
  fallbacks += fmt::format(" changed-handles={} changed-fetch={}", f(counters.changed_handles), f(counters.changed_fetch));
  fallbacks += " stage-handle=";
  for (const auto& value : counters.stage_handle) fallbacks += fmt::format("{},", f(value));
  fallbacks += " stage-fetch=";
  for (const auto& value : counters.stage_fetch) fallbacks += fmt::format("{},", f(value));
  fallbacks += fmt::format(" hits-unbound-fetch-differs={}", f(counters.fetch_null_handle));
  fallbacks += " fetch-word=";
  for (const auto& value : counters.fetch_word) fallbacks += fmt::format("{},", f(value));
  REXLOG_INFO("gta4-level1: frame={} executed={} taken={} passes={} hits={} misses={} content-changes={} "
              "verified={} mismatches={} raster-varies={} tagged={} evictions={}{}",
              frame, f(counters.executed), f(counters.taken), f(counters.passes), f(counters.hits),
              f(counters.misses), f(counters.content_changes), f(counters.verified), f(counters.mismatches),
              f(counters.raster_varies), f(counters.tagged), f(counters.evictions), fallbacks);
}

// Scope of one CDrawEntityDC execution. Admission reads guest state only; it
// performs no title side effect, so a refused command runs unchanged.
class EntityScope {
 public:
  EntityScope(uint8_t* base, uint32_t command) : previous_(entity_active) {
    counters.dc_executions.fetch_add(1, std::memory_order_relaxed);
    Report(base);
    if (!REXCVAR_GET(gta4_level1_rigid_entities)) return;
    ++counters.executed;
    const auto reason = Admit(base, command);
    if (reason == kFallbackCount) { ++counters.taken; entity_active = true; }
    else ++counters.fallback[reason];
  }
  ~EntityScope() { entity_active = previous_; }
  EntityScope(const EntityScope&) = delete;
  EntityScope& operator=(const EntityScope&) = delete;
 private:
  bool previous_;
};

// One rigid material pass (scene_materials::EvaluateBody<false>), spanning
// the pass application and its geometry dispatch.
class PassScope {
 public:
  PassScope(uint8_t* base, bool rigid, uint32_t material, uint32_t technique, uint32_t pass)
      : previous_key_(pass_key), previous_active_(pass_active), previous_record_(pass_record) {
    pass_record = 0;
    pass_active = rigid && entity_active;
    if (!pass_active) return;
    pass_key = {material, technique, pass, LoadU32(base, kRenderMode)};
    ++counters.passes;
  }
  ~PassScope() { pass_key = previous_key_; pass_active = previous_active_; pass_record = previous_record_; }
  PassScope(const PassScope&) = delete;
  PassScope& operator=(const PassScope&) = delete;
 private:
  PassKey previous_key_;
  bool previous_active_;
  uint32_t previous_record_;
};

// Times one stage of the executing material pass when gta4_level1_profile is
// set; the lane is the pass's Level 1 admission.
class StageTimer {
 public:
  StageTimer(std::array<std::atomic<uint64_t>, 2>& ns, std::array<std::atomic<uint64_t>, 2>& count)
      : ns_(ns), count_(count), start_(REXCVAR_GET(gta4_level1_profile) ? NowNs() : 0) {}
  ~StageTimer() {
    if (!start_) return;
    const size_t lane = pass_active ? 1 : 0;
    ns_[lane].fetch_add(NowNs() - start_, std::memory_order_relaxed);
    count_[lane].fetch_add(1, std::memory_order_relaxed);
  }
  StageTimer(const StageTimer&) = delete;
  StageTimer& operator=(const StageTimer&) = delete;
 private:
  std::array<std::atomic<uint64_t>, 2>& ns_;
  std::array<std::atomic<uint64_t>, 2>& count_;
  uint64_t start_;
};

// Immutable published result of one material pass. Bindings are compared
// exactly (handle + six fetch words per stage) before a record is reused.
struct MaterialRecord {
  uint32_t id = 0;
  std::array<uint32_t, rex::graphics::gta4_native::kTextureStageCount> handles{};
  std::array<std::array<uint32_t, 6>, rex::graphics::gta4_native::kTextureStageCount> fetch{};
  std::shared_ptr<const scene::TextureBindings> bindings;
  uint32_t vertex_program = 0, pixel_program = 0, vertex_booleans = 0, pixel_booleans = 0;
  rex::graphics::gta4_native::core::FixedFunctionState raster{};
};
constexpr size_t kMaximumRecords = 8192;

// Fetch words of stages whose texture handle is null are not consumed: the
// Metal draw binds the 1x1 zero fallback texture and sampler for them (draw.mm
// texture loop, `if(!handle) continue;`; renderer.mm fallback_textures). Rigid
// GBuffer materials carry such a raw stage-4 fetch constant whose base address
// alternates between two buffers (0x1F4300A4 / 0x1F42F0A4) across executions,
// which made ~30-40% of real hits count as content changes. Compare fetch
// words only where a handle is bound.
template <typename Fetch, typename Handles>
bool BoundFetchEqual(const Fetch& a, const Fetch& b, const Handles& handles) {
  for (size_t i = 0; i < handles.size(); ++i) if (handles[i] && a[i] != b[i]) return false;
  return true;
}
std::unordered_map<PassKey, MaterialRecord, PassKeyHash> records;
uint32_t next_record = 1;

// Called once per selected pass after the live publication. Returns the
// bindings to publish (the cached record on a validated hit).
void CacheMaterial(scene::MaterialInput& material,
                   const std::array<uint32_t, rex::graphics::gta4_native::kTextureStageCount>& handles,
                   const std::array<std::array<uint32_t, 6>, rex::graphics::gta4_native::kTextureStageCount>& fetch) {
  if (!pass_active || !material.textures) return;
  auto found = records.find(pass_key);
  if (found == records.end()) {
    if (records.size() >= kMaximumRecords) { records.clear(); ++counters.evictions; }
    MaterialRecord record;
    record.id = next_record++;
    record.handles = handles; record.fetch = fetch; record.bindings = material.textures;
    record.vertex_program = material.vertex_program; record.pixel_program = material.pixel_program;
    record.vertex_booleans = material.vertex_booleans; record.pixel_booleans = material.pixel_booleans;
    record.raster = material.raster;
    pass_record = record.id;
    records.emplace(pass_key, std::move(record));
    ++counters.misses;
    return;
  }
  auto& record = found->second;
  // Only the binding record is substituted; programs, booleans, raster and
  // constants are always the live publication.
  const bool same = record.bindings == material.textures ||
      (record.handles == handles && BoundFetchEqual(record.fetch, fetch, handles) &&
       std::ranges::equal(*record.bindings, *material.textures, {}, &scene::TextureInput::font_id,
                          &scene::TextureInput::font_id));
  if (!same) {
    if (record.handles != handles) ++counters.changed_handles;
    else ++counters.changed_fetch;
    for (size_t i = 0; i < handles.size(); ++i) {
      if (record.handles[i] != handles[i]) { ++counters.stage_handle[i]; continue; }
      if (!handles[i] || record.fetch[i] == fetch[i]) continue;
      ++counters.stage_fetch[i];
      for (size_t j = 0; j < 6; ++j) if (record.fetch[i][j] != fetch[i][j]) {
        ++counters.fetch_word[j];
        static std::atomic<uint32_t> samples{0};
        const uint32_t sample = samples.fetch_add(1, std::memory_order_relaxed);
        if (sample < 8 || sample % 16384 == 0)
          REXLOG_INFO("gta4-level1: fetch-change material={:08X} pass={} stage={} handle={:08X} word={} old={:08X} new={:08X}",
                      pass_key.material, pass_key.pass, i, handles[i], j,
                      __builtin_bswap32(record.fetch[i][j]), __builtin_bswap32(fetch[i][j]));
      }
    }
    // Content validation failed: the shader instance's textures, programs or
    // booleans changed (streaming, technique variant). Replace the record.
    ++counters.content_changes;
    record.id = next_record++;
    record.handles = handles; record.fetch = fetch; record.bindings = material.textures;
    record.vertex_program = material.vertex_program; record.pixel_program = material.pixel_program;
    record.vertex_booleans = material.vertex_booleans; record.pixel_booleans = material.pixel_booleans;
    record.raster = material.raster;
    pass_record = record.id;
    return;
  }
  ++counters.hits;
  if (record.fetch != fetch) ++counters.fetch_null_handle;  // unbound-stage words differ only
  if (!(record.raster == material.raster)) ++counters.raster_varies;
  if (REXCVAR_GET(gta4_level1_material_verify)) {
    // Record-and-compare: the cached immutable bindings must equal the fresh
    // evaluation element by element; the fresh result is always published.
    bool equal = record.bindings && material.textures &&
        record.bindings->size() == material.textures->size();
    for (size_t i = 0; equal && i < record.bindings->size(); ++i) {
      const auto& a = (*record.bindings)[i];
      const auto& b = (*material.textures)[i];
      // Unbound stages compare by handle only (BoundFetchEqual).
      equal = a.handle == b.handle && a.font_id == b.font_id && (!a.handle || a.fetch == b.fetch);
    }
    ++counters.verified;
    if (!equal && counters.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
      REXLOG_WARN("gta4-level1: material-mismatch material={:08X} technique={:08X} pass={:08X} mode={}",
                  pass_key.material, pass_key.technique, pass_key.pass, pass_key.mode);
    pass_record = record.id;
    return;
  }
  material.textures = record.bindings;
  pass_record = record.id;
}

// Draw tag for the Metal consumer: the material record of the executing pass.
uint32_t Tag() {
  if (!pass_active || !pass_record) return 0;
  counters.tagged.fetch_add(1, std::memory_order_relaxed);
  return pass_record;
}
}  // namespace level1
