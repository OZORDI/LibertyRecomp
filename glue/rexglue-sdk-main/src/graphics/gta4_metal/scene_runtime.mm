#include "scene_runtime.h"
#include "scene_source_memory.h"
#include "resources.h"
#include "../gta4_native/native_virtual_resource_registry.h"
#include "../gta4_native/native_reflection_registry.h"
#include "renderer.h"
#include "scene_lean.h"
#include "scene_native_pass.h"
#include <rex/graphics/gta4_native/fire_escape_trace.h>
#include "shaders.h"
#include "../gta4_native/core/geometry.h"
#include "../gta4_native/native_buffer_metadata.h"
#include "../gta4_native/native_frame_scheduling.h"
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/logging.h>
#include <rex/cvar.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <thread>
#include <unordered_set>
#include <variant>
#include <fmt/format.h>
#include <xxhash.h>

namespace rex::graphics::gta4_metal {
namespace native = gta4_native;
namespace scene = native::scene;
namespace {
uint64_t Now(){return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
// Mesh and material lifetimes are independent of the drawable occurrences
// that use them. Source versions belong to these assets through worker execution.
template <typename Stamp, size_t N>
class AssetAllocations {
 public:
  void Store(const std::array<Stamp, N>& source) {
    for (size_t i = 0; i < N; ++i)
      if (source[i] != Stamp{}) entries_.emplace_back(i, source[i]);
  }
  bool Matches(const std::array<Stamp, N>& source) const {
    auto it = entries_.begin();
    for (size_t i = 0; i < N; ++i) {
      if (it != entries_.end() && it->first == i) {
        if (it->second != source[i]) return false;
        ++it;
      } else if (source[i] != Stamp{}) return false;
    }
    return true;
  }
  void Apply(std::array<Stamp, N>& empty) const {
    for (const auto& [i, stamp] : entries_) empty[i] = stamp;
  }
  size_t owned_bytes() const { return entries_.capacity() * sizeof(typename decltype(entries_)::value_type); }
 private:
  std::vector<std::pair<size_t, Stamp>> entries_;
};
struct MeshAsset {
  scene::GeometryInput geometry;
  std::array<bool, native::kVertexStreamCount> streams;
  scene::PrimitiveInput::Source source;
  AssetAllocations<scene::BufferAllocationStamps, native::kVertexStreamCount> vertices;
  scene::BufferAllocationStamps indices;
  SourceMemory sources;
  std::shared_ptr<const scene::Budget::Lease> charge;
};
struct MaterialAsset {
  uint32_t vertex_program, pixel_program, texture_mask;
  uint64_t resource_epoch = 0;
  bool versions_complete = false;
  std::shared_ptr<const scene::TextureBindings> textures;
  AssetAllocations<scene::TextureAllocationStamps, native::kTextureStageCount> allocations;
  SourceMemory sources;
  std::shared_ptr<const scene::Budget::Lease> charge;
};
struct PassState {
  std::shared_ptr<const scene::ViewInput> view;
  native::core::FixedFunctionState raster;
  std::shared_ptr<const scene::Budget::Lease> charge;
};
struct ModelPart {
  std::shared_ptr<const MeshAsset> mesh;
  std::shared_ptr<const MaterialAsset> material;
  bool operator==(const ModelPart&) const = default;
};
struct ModelAsset {
  std::vector<ModelPart> parts;
  std::shared_ptr<const scene::Budget::Lease> charge;
};
struct MeshInstance {
  ModelPart part;
  std::shared_ptr<const PassState> pass;
  scene::InstanceContext context;
  scene::MaterialDispatch dispatch;
  native::GpuPassOrigin origin;
  scene::DeferredCommand command;
  native::LightingContext lighting;
  scene::PrimitiveInput primitive;
  uint32_t device, level1, vertex_booleans, pixel_booleans;
  std::array<SourceBytes, 4> blobs;
  std::unique_ptr<native::TemporalCommand> temporal;
  std::unique_ptr<native::FireTraceContext> fire;
};
struct InstanceList {
  explicit InstanceList(const std::shared_ptr<scene::Budget>& budget) : charge(budget) {}
  scene::Budget::Reservation charge;
  std::deque<MeshInstance> records;
};
struct ImageOperation {
  using Value=std::variant<native::DeviceCommand,native::RegisterShaderCommand,native::ClearCommand,
      native::ResolveCommand,native::RenderPhaseMarkerCommand,native::PresentCommand,
      native::ResourceUnlockCommand,native::ReleaseResourceCommand,native::RegisterVirtualResourceCommand,
      native::RegisterReflectionTargetCommand,native::UpdateEnvironmentalDataCommand,
      native::DepthSurfaceHandoffCommand,native::TemporalCommand>;
  std::shared_ptr<const scene::Budget::Lease> charge;
  Value value;
  scene::ViewInput view;
  native::GpuPassOrigin origin;
  scene::DeferredCommand command;
  SourceMemory sources;
};
struct SourceTask {scene::TaskCompleted completed;native::GpuPassOrigin origin;};
// An upstream drawable occurrence may contain several models and material
// passes. A non-mesh operation ends this run even if the drawable later resumes.
struct MeshRun {
  size_t first, count;
  std::shared_ptr<const scene::DrawableInstance> instance;
  uint64_t command, pass_scope;
  uint32_t model, device;
  std::shared_ptr<const ModelAsset> asset;
};
using SceneEntry=std::variant<MeshRun,size_t,std::shared_ptr<const ImageOperation>,SourceTask>;
struct NativeFrameScene {
  uint64_t sequence=0;
  uint32_t title_frame=0;
  uint32_t title_device=0;
  bool complete=false;
  std::vector<SceneEntry> entries;
  std::unique_ptr<InstanceList> draws;
};
}
struct SceneRuntime::State {
  std::shared_ptr<ui::metal::MetalContext> context;
  GuestMemory live;
  Renderer& renderer;
  ShaderCache source_stock,source_overrides;
  struct ProgramInputs {
    uint64_t hash = 0, vertex_semantics = 0;
    uint32_t textures = 0;
    native::ShaderStage stage{};
    std::weak_ptr<const scene::LayoutInput> last_layout;
    std::array<bool, native::kVertexStreamCount> streams{};
  };
  std::unordered_map<uint32_t, ProgramInputs> programs;
  native::NativeVirtualResourceRegistry virtuals;
  native::NativeReflectionRegistry reflections;
  std::unordered_map<uint32_t, TextureInfo> produced;
  SourceMemoryCache geometry{268435456},textures{134217728},parameters{67108864};
  static constexpr size_t kMetadataBudget = 67108864;
  // Two queued prefixes and the one under construction must fit simultaneously.
  static constexpr size_t kMaxPrefixBytes = kMetadataBudget / 4;
  static constexpr size_t kCompletedTaskBytes = kMetadataBudget / 16;
  std::shared_ptr<scene::Budget> metadata=std::make_shared<scene::Budget>(kMetadataBudget);
  size_t building_bytes = 0;
  uint64_t task_prefixes = 0, size_prefixes = 0, pressure_retries = 0, queue_wait_ns = 0;
  std::vector<SceneEntry> building;
  std::unique_ptr<InstanceList> building_draws;
  uint64_t drawable_runs = 0, grouped_meshes = 0, command_runs = 0, command_meshes = 0;
  uint64_t sequence=0,captured=0,published=0,cutoffs=0,capture_ns=0;
  std::atomic<uint64_t> consumed{0},consumer_ns{0},missing_reads{0};
  struct Ticket {bool finished=false;std::string error;};
  struct Work {
    std::shared_ptr<const NativeFrameScene> frame;
    std::function<bool(std::string&)> action;
    std::shared_ptr<Ticket> ticket;
  };
  mutable std::mutex mutex;
  std::condition_variable wake,space;
  std::deque<Work> queue;
  size_t outstanding=0;
  bool stopping=false,started=false;
  std::string failure;
  std::thread worker;
  State(std::shared_ptr<ui::metal::MetalContext> c,memory::Memory* memory,Renderer& r)
      :context(std::move(c)),live(memory),renderer(r),source_stock(context),
       source_overrides(context,"override_shader_archive"){}
  bool Enqueue(Work work,bool wait,std::string& error) {
    const auto ticket=work.ticket;
    std::unique_lock lock(mutex);
    if (outstanding >= 2) {
      const auto wait_start = Now();
      space.wait(lock,[&]{return outstanding<2 || stopping || !failure.empty();});
      queue_wait_ns += Now() - wait_start;
    }
    if(stopping || !failure.empty()){error=failure.empty()?"Native scene worker stopped":failure;return false;}
    queue.push_back(std::move(work));++outstanding;wake.notify_one();
    if(wait)space.wait(lock,[&]{return ticket->finished;});
    if(wait && !ticket->error.empty()){error=ticket->error;return false;}
    return true;
  }
  bool RenderMesh(const ModelPart& part, const MeshInstance& occurrence, std::string& error,
                  const scene::DrawableInstance* instance = nullptr) {
    const auto& mesh = *part.mesh;
    const auto& material = *part.material;
    SourceMemory sources;
    sources.BindAssets(mesh.sources, material.sources);
    sources.BindBlobs(occurrence.blobs);
    const ScopedSourceMemory scope(sources);
    scene::Input input;
    input.geometry = mesh.geometry;
    input.material.raster = occurrence.pass->raster;
    input.material.textures = material.textures;
    input.material.vertex_program = material.vertex_program;
    input.material.pixel_program = material.pixel_program;
    const auto& [vertex, pixel, vertices, diagnostic] = occurrence.blobs;
    input.material.vertex_version = vertex.owner();
    input.material.pixel_version = pixel.owner();
    input.material.vertex_constants = vertex;
    input.material.pixel_constants = pixel;
    input.material.host_constants = true;
    input.material.vertex_booleans = occurrence.vertex_booleans;
    input.material.pixel_booleans = occurrence.pixel_booleans;
    static_cast<scene::InstanceContext&>(input.context) = occurrence.context;
    mesh.vertices.Apply(input.context.allocations.vertices);
    input.context.allocations.indices = mesh.indices;
    material.allocations.Apply(input.context.allocations.textures);
    input.primitive = occurrence.primitive;
    input.primitive.inline_vertices = vertices;
    input.view = occurrence.pass->view;
    input.device = occurrence.device;
    input.dispatch = occurrence.dispatch;
    input.origin = occurrence.origin;
    input.command = occurrence.command;
    input.lighting = occurrence.lighting;
    input.level1 = occurrence.level1;
    input.diagnostic_device = diagnostic;
    input.fire = occurrence.fire.get();
    if (occurrence.temporal) {
      input.has_temporal_instance = true;
      input.temporal_instance = *occurrence.temporal;
    }
    const bool result = renderer.CaptureScene(input, error, instance);
    missing_reads += sources.misses();
    if (!result) error += fmt::format(" [geometry={:08X} material={:08X} phase={} vs={:08X} ps={:08X} {}]",
        input.context.geometry, input.context.material, input.origin.retail_phase,
        material.vertex_program, material.pixel_program, sources.missing_description());
    return result;
  }
  bool Run(const NativeFrameScene& frame,std::string& error) {
    const auto start=Now();
    for(const auto& entry:frame.entries) {
      bool good=std::visit([&](const auto& value)->bool {
        using T=std::decay_t<decltype(value)>;
        if constexpr(std::is_same_v<T,size_t>) {
          const auto& occurrence = frame.draws->records[value];
          return RenderMesh(occurrence.part, occurrence, error);
        } else if constexpr (std::is_same_v<T, MeshRun>) {
          auto mesh = frame.draws->records.begin() + value.first;
          for (size_t i = 0; i < value.count; ++i, ++mesh) {
            const auto& part = value.asset ? value.asset->parts[i] : mesh->part;
            if (!RenderMesh(part, *mesh, error, value.instance.get())) return false;
          }
          return true;
        }else if constexpr(std::is_same_v<T,std::shared_ptr<const ImageOperation>>) {
          const ScopedSourceMemory scope(value->sources);
          const bool result=std::visit([&](const auto& operation) {
            using Action = std::decay_t<decltype(operation)>;
            if constexpr (std::is_same_v<Action, native::ClearCommand> || std::is_same_v<Action, native::ResolveCommand>)
              return renderer.SubmitSceneAttachment(operation, value->view, value->origin, error);
            else
              return renderer.SubmitSceneOperation(std::as_bytes(std::span(&operation,1)),value->view,value->origin,error);
          },value->value);
          missing_reads+=value->sources.misses();
          if(!result)error+=fmt::format(" [DC={:08X} occurrence={} {}]",value->command.command,
              value->command.occurrence,value->sources.missing_description());
          return result;
        }else return renderer.CompleteSceneTask(value.completed,value.origin,error);
      },entry);
      if(!good){error="Native frame "+std::to_string(frame.sequence)+": "+error;return false;}
    }
    // The guest's submitted/completed counters are a command-processor
    // acknowledgement boundary, not a Metal GPU-retirement signal. The old
    // Vulkan/native path published 16552 after the complete title frame had
    // been consumed. Preserve that contract here, after the native consumer
    // has accepted the whole frame, so sub_828BF420 can leave its retail wait.
    if(frame.complete && frame.title_device) {
      const uint32_t completed = __builtin_bswap32(frame.title_frame);
      const std::array<uint8_t,sizeof(completed)> bytes = {
          uint8_t(completed & 0xFFu), uint8_t((completed >> 8) & 0xFFu),
          uint8_t((completed >> 16) & 0xFFu), uint8_t((completed >> 24) & 0xFFu)};
      if(!live.Write(frame.title_device + 16552, bytes)) {
        error=fmt::format("Native title completion acknowledgement failed for frame {}",frame.title_frame);
        return false;
      }
      // The title's swap throttle (sub_828BF420, hooked in gta4_native_hooks.cpp)
      // blocks in os_sync_wait_on_address on this guest word instead of spinning.
      if(const auto word=live.Writable(frame.title_device + 16552, sizeof(completed));
          word.size()==sizeof(completed) && reinterpret_cast<uintptr_t>(word.data())%sizeof(completed)==0)
        os_sync_wake_by_address_all(word.data(),sizeof(completed),OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
    consumer_ns+=Now()-start;
    if(frame.complete)++consumed;
    return true;
  }
  void Worker() {
    pthread_setname_np("Liberty native scene");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED,0);
    for(;;) {
      Work work;
      {
        std::unique_lock lock(mutex);wake.wait(lock,[&]{return stopping||!queue.empty();});
        if(queue.empty()){if(stopping)return;continue;}
        work=std::move(queue.front());queue.pop_front();
      }
      std::string error;
      {std::lock_guard lock(mutex);error=failure;}
      if(error.empty())@autoreleasepool {
        try {
          bool good=!work.frame || Run(*work.frame,error);
          if(good && work.action)good=work.action(error);
          if(!good && error.empty())error="Native scene work failed without a reason";
        }catch(const std::exception& e){error=e.what();}
        catch(...){error="Native scene consumer raised an exception";}
      }
      work.frame.reset();work.action={};
      {
        std::lock_guard lock(mutex);
        if(!error.empty() && failure.empty()) {
          failure=error;REXLOG_ERROR("gta4-native-scene: execution-failed reason={}",error);
        }
        work.ticket->error=std::move(error);work.ticket->finished=true;--outstanding;
      }
      space.notify_all();
    }
  }
  // As in the viewer's ready model, placements share an ordered list of
  // mesh/material handles. A draw-list or attachment boundary can split a
  // placement. Intern only the part sequence actually present in that run.
  scene::WeakIndex<uint32_t, ModelAsset> models{8192};
  struct ResidentModel { std::shared_ptr<const ModelAsset> asset; size_t bytes; };
  std::deque<ResidentModel> resident_models;
  size_t resident_bytes = 0;
  uint64_t model_instance_hits = 0;
  static constexpr size_t kResidentModelBytes = 8 * 1024 * 1024;
  void RetainModel(const std::shared_ptr<const ModelAsset>& asset) {
    size_t bytes = asset->charge->bytes;
    for (const auto& part : asset->parts) {
      bytes += part.mesh->charge->bytes + part.material->charge->bytes +
          part.mesh->sources.retained_source_bytes() + part.material->sources.retained_source_bytes();
      if (bytes > kResidentModelBytes) return;
    }
    while (!resident_models.empty() && resident_bytes > kResidentModelBytes - bytes) {
      resident_bytes -= resident_models.front().bytes;
      resident_models.pop_front();
    }
    resident_models.push_back({asset, bytes});
    resident_bytes += bytes;
  }
  void AssembleModels() {
    for (auto& entry : building) {
      auto* run = std::get_if<MeshRun>(&entry);
      if (!run || !run->instance || !run->model || run->asset) continue;
      auto first = building_draws->records.begin() + run->first;
      auto previous = models.Find(run->model);
      if (previous && previous->parts.size() == run->count &&
          std::equal(previous->parts.begin(), previous->parts.end(), first,
              [](const ModelPart& part, const MeshInstance& occurrence) { return part == occurrence.part; })) {
        run->asset = std::move(previous);
        ++model_instance_hits;
      } else {
        auto model = std::make_shared<ModelAsset>();
        model->charge = metadata->Acquire(sizeof(ModelAsset) + run->count * sizeof(ModelPart));
        if (!model->charge) continue;
        model->parts.reserve(run->count);
        for (size_t i = 0; i < run->count; ++i) model->parts.push_back(first[i].part);
        RetainModel(model);
        models.Remember(run->model, model);
        run->asset = std::move(model);
      }
      for (size_t i = 0; i < run->count; ++i) first[i].part = {};
    }
  }
  bool Publish(bool complete,uint32_t title_frame,bool wait,std::string& error,
      std::function<bool(std::string&)> action={}) {
    std::shared_ptr<NativeFrameScene> frame;
    if(!building.empty()) {
      AssembleModels();
      frame=std::make_shared<NativeFrameScene>();frame->sequence=++sequence;
      frame->title_frame=title_frame;frame->complete=complete;frame->entries.swap(building);
      frame->draws = std::move(building_draws);
      building_bytes = 0;
      for(const auto& entry: frame->entries) {
        if(const auto* operation=std::get_if<std::shared_ptr<const ImageOperation>>(&entry)) {
          if(*operation) {
            if(const auto* present=std::get_if<native::PresentCommand>(&(*operation)->value)) {
              frame->title_device=present->device;
              break;
            }
          }
        }
      }
    }
    // A budget retry may have an empty builder while a queued prefix still
    // retains all source leases. A synchronous empty ticket drains that prefix.
    if(!frame && !action && !wait)return true;
    Work work;work.frame=std::move(frame);work.action=std::move(action);work.ticket=std::make_shared<Ticket>();
    if(!Enqueue(std::move(work),wait,error))return false;
    if(complete)++published;else ++cutoffs;
    return true;
  }
  bool CaptureView(uint32_t device,scene::ViewInput& view,std::string& error) {
    if(!device)return true;
    const auto data=live.Read(device,native::kGuestDeviceSize);
    if(data.empty()){error="Native image operation has no readable view";return false;}
    for(size_t i=0;i<view.colors.size();++i)view.colors[i]=live.Surface(native::core::LoadGuestWord(data,12432+i*sizeof(uint32_t)));
    view.depth=live.Surface(native::core::LoadGuestWord(data,12448));return true;
  }
  // Last captured asset sources whose guest ranges have a complete allocation
  // history (scene_resource_stamps.h). Generation changes on reallocation,
  // content on a published write lock; a guest-write unlock, release or
  // device loss also forgets the entry. Weak: renderer caches and queued
  // scenes own the bytes, so expiry only means an ordinary recapture.
  struct OwnedRange {uint32_t address=0;std::weak_ptr<const scene::Bytes> owner;size_t offset=0,length=0;};
  struct OwnedTexture {std::array<uint32_t,6> fetch{};scene::TextureAllocationStamps stamps{};std::vector<OwnedRange> ranges;};
  struct OwnedBuffer {std::array<uint8_t,32> header{};scene::BufferAllocationStamps stamps{};OwnedRange payload;size_t validation_offset=0;};
  static constexpr size_t kOwnedSourceEntries=16384;
  std::unordered_map<uint32_t,OwnedTexture> owned_textures;
  std::unordered_map<uint32_t,OwnedBuffer> owned_buffers;
  uint64_t proven_reuses=0,unproven_sources=0;
  uint64_t resource_epoch = 1, material_instance_hits = 0, mesh_instance_hits = 0;
  void ForgetOwned(uint32_t handle){
    ++resource_epoch;
    owned_textures.erase(handle);owned_buffers.erase(handle);
    frame_textures.erase(handle);frame_buffers.erase(handle);
  }
  // Title-frame source memo. A texture (same fetch words) or geometry buffer
  // (same 32-byte header) already validated against guest memory in this title
  // frame reuses those owned bytes instead of re-reading and comparing the whole
  // source for every draw that binds it. The console GPU reads these bytes later
  // than the CPU queued the draws, so a write inside one frame without a lock
  // would already race the title; guest-write unlock, release, resolve, device
  // loss and present drop entries, and each reuse still compares one rotating
  // slice with guest memory and recaptures on any difference.
  struct FrameRange {uint32_t address=0;SourceBytes bytes;};
  struct FrameTexture {scene::TextureAllocationStamps stamps{};bool covered=false;std::array<uint32_t,6> fetch{};std::vector<FrameRange> ranges;size_t pick=0,cursor=0;};
  struct FrameBuffer {scene::BufferAllocationStamps stamps{};std::array<uint8_t,32> header{};FrameRange head,payload;size_t check=0;};
  std::unordered_map<uint32_t,FrameTexture> frame_textures;
  std::unordered_map<uint32_t,FrameBuffer> frame_buffers;
  uint64_t frame_source_reuses=0,frame_source_recaptures=0;
  void ForgetFrameSources(){frame_textures.clear();frame_buffers.clear();}
  // One bounded slice per reuse, rotating through the source across reuses.
  bool SliceMatches(const FrameRange& range,size_t& cursor,bool physical) {
    constexpr size_t kSlice=4096;
    const size_t size=range.bytes.size();
    if(!size)return true;
    if(cursor>=size)cursor=0;
    const size_t length=std::min(kSlice,size-cursor);
    const auto live_bytes=live.Read(range.address+uint32_t(cursor),length,physical);
    const bool same=live_bytes.size()==length && !std::memcmp(live_bytes.data(),range.bytes.data()+cursor,length);
    cursor+=length;
    return same;
  }
  template<class Map,class Value> static void Remember(Map& map,uint32_t handle,Value&& value) {
    if(map.size()>=kOwnedSourceEntries && !map.contains(handle))map.clear();
    map.insert_or_assign(handle,std::forward<Value>(value));
  }
  static SourceBytes Lock(const OwnedRange& range) {
    auto owner=range.owner.lock();
    return owner?SourceBytes{std::move(owner),range.offset,range.length}:SourceBytes{};
  }
  bool CurrentMeshBuffer(const MeshAsset& mesh, uint32_t handle, const scene::BufferAllocationStamps& stamps) {
    if (!handle) return true;
    const auto* asset = mesh.sources.Buffer(handle);
    auto found = frame_buffers.find(handle);
    if (!asset || found == frame_buffers.end()) return false;
    auto& frame = found->second;
    if (frame.stamps != stamps || !asset->header.SameStorage(frame.head.bytes) ||
        !asset->payload.SameStorage(frame.payload.bytes)) return false;
    const auto header = live.Read(handle, frame.header.size(), false);
    if (header.size() == frame.header.size() && std::equal(header.begin(), header.end(), frame.header.begin()) &&
        SliceMatches(frame.payload, frame.check, false)) {
      ++frame_source_reuses;
      return true;
    }
    // A write missed by the title lock hooks invalidates both shortcuts.
    frame_buffers.erase(found);
    owned_buffers.erase(handle);
    ++frame_source_recaptures;
    return false;
  }
  bool Buffer(SourceMemory& source,uint32_t handle,const scene::BufferAllocationStamps& stamps,std::string& error) {
    if(!handle)return true;
    if(auto found=frame_buffers.find(handle);found!=frame_buffers.end() && found->second.stamps == stamps) {
      auto& memo=found->second;
      // The header is read live every time (32 bytes): lock state and layout
      // changes are always seen.
      const auto header=live.Read(handle,32,false);
      size_t cursor=memo.check;
      if(header.size()==32 && std::equal(header.begin(),header.end(),memo.header.begin()) &&
          SliceMatches(memo.payload,cursor,false)) {
        memo.check=cursor;
        source.Adopt(handle,false,memo.head.bytes);
        source.Adopt(memo.payload.address,false,memo.payload.bytes);
        ++frame_source_reuses;return true;
      }
      frame_buffers.erase(found);owned_buffers.erase(handle);++frame_source_recaptures;
    }
    if(!source.Capture(live,geometry,handle,32,false,error))return false;
    const auto header=source.Read(handle,32,false);
    const auto layout=native::DecodeNativeBufferMetadata(native::core::LoadGuestWord(header,0),
        native::core::LoadGuestWord(header,24),native::core::LoadGuestWord(header,28));
    if(!layout || !layout->HasValidPayload(67108864)){error="Native geometry source descriptor is invalid";return false;}
    const bool proven=header.size()==32 && !layout->guest_locked && stamps.header.ContainsVirtual(handle,32) &&
        stamps.payload.ContainsVirtual(layout->guest_address,layout->guest_size);
    if(proven)if(auto found=owned_buffers.find(handle);found!=owned_buffers.end() && found->second.stamps==stamps &&
        std::equal(header.begin(),header.end(),found->second.header.begin())) {
      auto& owned=found->second;
      // The renderer's rolling sweep of clean buffers is preserved: one slice
      // per reuse is compared with guest memory, recapturing on any change.
      if(const auto payload=Lock(owned.payload);payload.size()==layout->guest_size) {
        const auto range=native::GetNativeBufferShadowValidationRange(payload.size(),owned.validation_offset);
        const auto slice=live.Read(layout->guest_address+uint32_t(range.offset),range.length,false);
        if(slice.size()==range.length && !std::memcmp(slice.data(),payload.data()+range.offset,range.length)) {
          owned.validation_offset=range.next_offset;
          source.Adopt(layout->guest_address,false,payload);
          RememberFrameBuffer(source,handle,header,layout->guest_address,payload,stamps);
          ++proven_reuses;return true;
        }
      }
    }
    unproven_sources+=!proven;
    SourceBytes payload;
    if(!source.Capture(live,geometry,layout->guest_address,layout->guest_size,false,error,&payload))return false;
    if(proven && payload.owner()) {
      OwnedBuffer owned;std::copy(header.begin(),header.end(),owned.header.begin());owned.stamps=stamps;
      owned.payload={layout->guest_address,payload.owner(),payload.offset(),payload.size()};
      Remember(owned_buffers,handle,std::move(owned));
    }else owned_buffers.erase(handle);
    RememberFrameBuffer(source,handle,header,layout->guest_address,payload,stamps);
    return true;
  }
  void RememberFrameBuffer(SourceMemory& source,uint32_t handle,std::span<const uint8_t> header,
      uint32_t address,const SourceBytes& payload,const scene::BufferAllocationStamps& stamps) {
    if(header.size()!=32 || !payload.owner() || layout_locked(header))return;
    SourceBytes head;std::string ignored;
    if(!source.Capture(live,geometry,handle,32,false,ignored,&head) || !head.owner())return;
    FrameBuffer memo;memo.stamps=stamps;std::copy(header.begin(),header.end(),memo.header.begin());
    memo.head={handle,head};memo.payload={address,payload};
    Remember(frame_buffers,handle,std::move(memo));
  }
  static bool layout_locked(std::span<const uint8_t> header) {
    const auto layout=native::DecodeNativeBufferMetadata(native::core::LoadGuestWord(header,0),
        native::core::LoadGuestWord(header,24),native::core::LoadGuestWord(header,28));
    return !layout || layout->guest_locked;
  }
  // Only descriptor math is memoized. The bytes at each resulting address
  // still require allocation stamps or exact source validation for this draw.
  struct TextureFootprint {
    std::array<uint32_t, 6> fetch;
    TextureInfo info;
    struct Mip { uint32_t address; size_t length; };
    std::array<Mip, xenos::kTextureMaxMips> mips;
    bool valid = false;
  };
  std::array<TextureFootprint, 256> footprints{};
  uint64_t footprint_hits = 0, footprint_misses = 0;

  const TextureFootprint* DescribeTexture(const std::array<uint32_t, 6>& words) {
    auto& entry = footprints[XXH3_64bits(words.data(), sizeof(words)) % footprints.size()];
    if (entry.valid && entry.fetch == words) {
      ++footprint_hits;
      return &entry;
    }
    ++footprint_misses;
    entry.valid = false;
    auto& info = entry.info;
    if (!TextureInfo::Prepare(std::bit_cast<xenos::xe_gpu_texture_fetch_t>(words), &info) ||
        info.mip_min_level > info.mip_max_level || info.mip_max_level >= entry.mips.size()) return nullptr;
    const auto layout = texture_util::GetGuestTextureLayout(info.dimension, info.pitch >> 5,
        info.width + 1, info.height + 1, info.depth + 1, info.is_tiled, info.format, info.has_packed_mips,
        info.memory.base_address != 0, info.mip_max_level);
    for (uint32_t mip = info.mip_min_level; mip <= info.mip_max_level; ++mip) {
      uint32_t x, y;
      const auto& level = mip ? layout.mips[mip] : layout.base;
      entry.mips[mip] = {info.GetMipLocation(mip, &x, &y, true), level.level_data_extent_bytes};
    }
    entry.fetch = words;
    entry.valid = true;
    return &entry;
  }
  bool Texture(SourceMemory& source,uint32_t handle,const std::array<uint32_t,6>& words,std::string& error,
      const scene::TextureAllocationStamps* stamps=nullptr, bool* versioned=nullptr) {
    if (versioned) *versioned = !handle;
    if (!handle || reflections.contains(handle)) return true;
    const auto* resource = virtuals.Find(handle);
    if (resource) {
      if (!resource->guest_write_conflict) return true;
      if (resource->guest_backing_width != resource->logical_width ||
          resource->guest_backing_height != resource->logical_height) {
        error = "Virtual texture guest write has no complete backing";
        return false;
      }
    }
    const auto* footprint = DescribeTexture(words);
    if (!footprint) { error = "Native material texture descriptor is invalid"; return false; }
    const auto& info = footprint->info;
    if (const auto previous = produced.find(handle); !resource && previous != produced.end()) {
      const auto& image = previous->second;
      if (info.dimension == image.dimension && info.format == image.format &&
          info.width == image.width && info.height == image.height && info.depth == image.depth)
        return true;
      // A following draw can restore the old fetch after replacing its named texture.
      // Only another resolve can publish a new GPU-produced image under that handle.
      produced.erase(previous);
    }
    if(!resource)if(auto found=frame_textures.find(handle);found!=frame_textures.end() && found->second.fetch==words &&
        (!stamps || found->second.stamps == *stamps)) {
      auto& memo=found->second;
      const auto& checked=memo.ranges[memo.pick];
      size_t cursor=memo.cursor;
      if(SliceMatches(checked,cursor,true)) {
        memo.cursor=cursor;
        if(memo.cursor>=checked.bytes.size()){memo.cursor=0;memo.pick=(memo.pick+1)%memo.ranges.size();}
        for(const auto& range:memo.ranges)source.Adopt(range.address,true,range.bytes);
        if (versioned) *versioned = memo.covered;
        ++frame_source_reuses;return true;
      }
      frame_textures.erase(found);owned_textures.erase(handle);++resource_epoch;++frame_source_recaptures;
    }
    // Same fetch and identical complete stamps: every mip range below was
    // covered by the same allocation generation/content when last captured.
    const bool proven=!resource && stamps && stamps->header.ContainsVirtual(handle,52);
    if(proven)if(auto found=owned_textures.find(handle);found!=owned_textures.end() &&
        found->second.fetch==words && found->second.stamps==*stamps) {
      std::array<SourceBytes,xenos::kTextureMaxMips> held;
      const auto& ranges=found->second.ranges;
      size_t alive=0;
      for(;alive<ranges.size() && alive<held.size();++alive)if(!(held[alive]=Lock(ranges[alive])).owner())break;
      if(alive==ranges.size()) {
        if (versioned) *versioned = true;
        for(size_t i=0;i<alive;++i)source.Adopt(ranges[i].address,true,std::move(held[i]));
        ++proven_reuses;return true;
      }
    }
    OwnedTexture owned;
    bool covered=proven;
    unproven_sources+=!proven;
    FrameTexture memo;memo.fetch=words;if(stamps)memo.stamps=*stamps;
    bool memo_complete=!resource;
    for(uint32_t mip=info.mip_min_level;mip<=info.mip_max_level;++mip) {
      const auto [address, length] = footprint->mips[mip];
      SourceBytes bytes;
      if(!source.Capture(live,textures,address,length,true,error,&bytes))return false;
      if(memo_complete) {
        memo_complete=bool(bytes.owner());
        if(memo_complete)memo.ranges.push_back({address,bytes});
      }
      if(!covered)continue;
      const uint32_t physical=address&0x1FFFFFFFu;
      covered=bytes.owner() && (stamps->base.ContainsPhysical(physical,bytes.size()) ||
          stamps->mips.ContainsPhysical(physical,bytes.size()));
      if(covered)owned.ranges.push_back({address,bytes.owner(),bytes.offset(),bytes.size()});
    }
    if(covered && !owned.ranges.empty()) {
      memo.covered = true;
      if (versioned) *versioned = true;
      owned.fetch=words;owned.stamps=*stamps;Remember(owned_textures,handle,std::move(owned));
    }else owned_textures.erase(handle);
    if(memo_complete && !memo.ranges.empty())Remember(frame_textures,handle,std::move(memo));
    return true;
  }
  bool RegisterProgram(const native::RegisterShaderCommand& command,std::string& error) {
    auto found = programs.find(command.shader);
    if (found != programs.end() && found->second.hash == command.hash &&
        found->second.stage == command.stage) return true;
    const auto* stock = source_stock.Metadata(command.hash, command.stage, error);
    if (!stock) return false;
    ProgramInputs inputs;
    inputs.stage = command.stage;
    inputs.hash = command.hash;
    auto include = [&](const ShaderMetadata& shader) {
      inputs.textures |= shader.used_texture_mask;
      for (size_t i = 0; i < shader.attribute_count; ++i)
        inputs.vertex_semantics |= uint64_t{1} << shader.attributes[i].semantic_location;
    };
    include(*stock);
    std::string optional_error;
    if (const auto* replacement = source_overrides.Metadata(command.hash, command.stage, optional_error))
      include(*replacement);
    programs.insert_or_assign(command.shader, std::move(inputs));
    return true;
  }

  struct ConstantBank {
    std::vector<uint8_t> guest;
    SourceBytes host;
  };
  std::array<ConstantBank,2> constant_banks;
  std::array<uint8_t,0x1000> converted_constants;
  SourceBytes Constants(std::span<const uint8_t> bytes,size_t stage,bool host) {
    if (host) return parameters.Copy({stage,bytes.size()},bytes);
    auto& bank = constant_banks[stage];
    if (bank.host.owner() && bank.guest.size() == bytes.size() &&
        std::memcmp(bank.guest.data(), bytes.data(), bytes.size()) == 0) return bank.host;
    native::core::CopyGuestWordsToHost(converted_constants.data(), bytes.data(), bytes.size());
    auto version = parameters.Copy({stage,bytes.size()}, std::span(converted_constants).first(bytes.size()));
    if (version.owner()) {
      bank.guest.assign(bytes.begin(),bytes.end());
      bank.host = version;
    }
    return version;
  }
  void AppendDraw(size_t index, const scene::Input& input) {
    const auto& c = input.context;
    const uint64_t command = input.command.occurrence;
    const auto& instance = input.drawable_instance;
    if (!command && !instance) {
      building.emplace_back(index);
      return;
    }
    // Preserve nesting even when the same DC executes several drawables.
    const uint32_t model = instance ? c.model : 0;
    auto* run = building.empty() ? nullptr : std::get_if<MeshRun>(&building.back());
    if (run && run->command == command && run->instance == instance && run->model == model &&
        run->pass_scope == input.origin.scope && run->device == input.device) {
      ++run->count;
    } else {
      building.emplace_back(MeshRun{index, 1, instance, command, input.origin.scope, model, input.device, {}});
      if (command) ++command_runs;
      if (instance) ++drawable_runs;
    }
    if (command) ++command_meshes;
    if (instance) ++grouped_meshes;
  }
  scene::WeakIndex<uint64_t, PassState> pass_states{1024};
  std::shared_ptr<const PassState> PublishPassState(const scene::Input& input, std::string& error) {
    const auto& raster = input.material.raster;
    const auto key = XXH3_64bits(&raster, sizeof(raster)) ^ reinterpret_cast<uintptr_t>(input.view.get());
    if (auto old = pass_states.Find(key); old && old->view == input.view &&
        std::memcmp(&old->raster, &raster, sizeof(raster)) == 0) return old;
    auto pass = std::make_shared<PassState>();
    pass->charge = metadata->Acquire(sizeof(PassState) + sizeof(scene::ViewInput));
    if (!pass->charge) { error = "Native pass ownership is exhausted"; return {}; }
    pass->view = input.view;
    std::memcpy(&pass->raster, &raster, sizeof(raster));
    pass_states.Remember(key, pass);
    building_bytes += pass->charge->bytes;
    return pass;
  }
  scene::WeakIndex<uint32_t, MeshAsset> meshes{8192};
  scene::WeakIndex<uint32_t, MaterialAsset> materials{8192};
  SourceMemory mesh_scratch, material_scratch;

  std::shared_ptr<const MeshAsset> PublishMesh(const scene::Input& input,
      const std::array<bool, native::kVertexStreamCount>& streams, std::string& error) {
    const auto& bindings = input.geometry;
    const auto& allocations = input.context.allocations;
    const auto key = input.context.geometry ? input.context.geometry : bindings.indices;
    const auto previous = meshes.Find(key);
    const bool same = previous && previous->geometry == bindings && previous->streams == streams &&
        previous->source == input.primitive.source && previous->vertices.Matches(allocations.vertices) &&
        previous->indices == allocations.indices;
    const auto bound = input.primitive.source != scene::PrimitiveInput::Source::kInline;
    const auto indexed = input.primitive.source == scene::PrimitiveInput::Source::kIndexed;
    if (same) {
      bool current = !indexed || CurrentMeshBuffer(*previous, bindings.indices, allocations.indices);
      for (size_t i = 0; bound && current && i < streams.size(); ++i)
        if (streams[i]) current = CurrentMeshBuffer(*previous, bindings.streams[i].handle, allocations.vertices[i]);
      if (current) {
        ++mesh_instance_hits;
        return previous;
      }
    }
    for (size_t i = 0; bound && i < streams.size(); ++i)
      if (streams[i] && !Buffer(mesh_scratch, bindings.streams[i].handle, allocations.vertices[i], error)) return {};
    if (indexed && !Buffer(mesh_scratch, bindings.indices, allocations.indices, error)) return {};
    if (same && previous->sources.SameRanges(mesh_scratch)) return previous;
    auto mesh = std::make_shared<MeshAsset>();
    mesh->geometry = bindings;
    mesh->streams = streams;
    mesh->source = input.primitive.source;
    mesh->vertices.Store(allocations.vertices);
    mesh->indices = allocations.indices;
    mesh->sources.TakeRanges(mesh_scratch);
    if (input.primitive.source != scene::PrimitiveInput::Source::kInline) {
      for (size_t i = 0; i < streams.size(); ++i)
        if (streams[i] && !mesh->sources.DefineBuffer(bindings.streams[i].handle)) {
          error = "Native scene mesh has an incomplete stream";
          return {};
        }
    }
    if (input.primitive.source == scene::PrimitiveInput::Source::kIndexed &&
        !mesh->sources.DefineBuffer(bindings.indices)) {
      error = "Native scene mesh has an incomplete index buffer";
      return {};
    }
    mesh->charge = metadata->Acquire(sizeof(MeshAsset) + mesh->vertices.owned_bytes() + mesh->sources.metadata_bytes());
    if (!mesh->charge) { error = "Native mesh ownership is exhausted"; return {}; }
    building_bytes += mesh->charge->bytes;
    meshes.Remember(key, mesh);
    return mesh;
  }

  std::shared_ptr<const MaterialAsset> PublishMaterial(const scene::Input& input,
      uint32_t textures_used, std::string& error) {
    const auto& bindings = input.material;
    const auto& allocations = input.context.allocations.textures;
    const auto key = input.context.material ? input.context.material : bindings.pixel_program;
    const auto previous = materials.Find(key);
    const bool same = previous && previous->textures == bindings.textures &&
        previous->texture_mask == textures_used && previous->vertex_program == bindings.vertex_program &&
        previous->pixel_program == bindings.pixel_program &&
        previous->allocations.Matches(allocations);
    // Every CPU mip in this material is covered by these allocation/content
    // generations. The immutable material can serve another instance directly.
    if (same && previous->versions_complete && previous->resource_epoch == resource_epoch) {
      ++material_instance_hits;
      return previous;
    }
    bool complete = true;
    for (size_t i = 0; i < bindings.Bindings().size(); ++i) {
      if (!(textures_used & (uint32_t{1} << i))) continue;
      const auto& texture = bindings.Bindings()[i];
      bool versioned = false;
      if (!Texture(material_scratch, texture.handle, texture.fetch, error, &allocations[i], &versioned)) return {};
      complete &= versioned;
    }
    if (same && previous->sources.SameRanges(material_scratch) && previous->versions_complete == complete &&
        (!complete || previous->resource_epoch == resource_epoch)) return previous;
    auto material = std::make_shared<MaterialAsset>();
    material->texture_mask = textures_used;
    material->resource_epoch = resource_epoch;
    material->versions_complete = complete;
    material->vertex_program = bindings.vertex_program;
    material->pixel_program = bindings.pixel_program;
    material->textures = bindings.textures;
    material->allocations.Store(allocations);
    material->sources.TakeRanges(material_scratch);
    material->charge = metadata->Acquire(sizeof(MaterialAsset) + sizeof(scene::TextureBindings) +
        material->allocations.owned_bytes() + material->sources.metadata_bytes());
    if (!material->charge) { error = "Native material ownership is exhausted"; return {}; }
    building_bytes += material->charge->bytes;
    materials.Remember(key, material);
    return material;
  }
  bool Draw(const scene::Input& input,std::string& error) {
    if (!building_draws) building_draws = std::make_unique<InstanceList>(metadata);
    auto& records = building_draws->records;
    auto& record = records.emplace_back();
    try {
      if (CaptureInstance(input, record, error)) return true;
    } catch (...) {
      records.pop_back();
      throw;
    }
    records.pop_back();
    return false;
  }
  bool CaptureInstance(const scene::Input& input, MeshInstance& draw, std::string& error) {
    const auto start=Now();
    if (input.material.vertex_constants.size() != 0x1000 || input.material.pixel_constants.size() != 0xE00) {
      error = "Invalid scene constant bank size"; return false;
    }
    draw.context = input.context;
    draw.dispatch = input.dispatch;
    draw.origin = input.origin;
    draw.command = input.command;
    draw.lighting = input.lighting;
    draw.device = input.device;
    draw.level1 = input.level1;
    draw.pass = PublishPassState(input, error);
    if (!draw.pass) return false;
    draw.primitive = input.primitive;
    draw.primitive.inline_vertices = {};
    draw.vertex_booleans = input.material.vertex_booleans;
    draw.pixel_booleans = input.material.pixel_booleans;
    if (input.fire) draw.fire = std::make_unique<native::FireTraceContext>(*input.fire);
    if (input.has_temporal_instance) draw.temporal = std::make_unique<native::TemporalCommand>(input.temporal_instance);
    auto& [vertex, pixel, inline_vertices, diagnostic] = draw.blobs;
    const auto bank = [&](const std::shared_ptr<const scene::Bytes>& version,
                          std::span<const uint8_t> bytes, size_t stage) -> SourceBytes {
      if (!version) return Constants(bytes, stage, input.material.host_constants);
      if (!input.material.host_constants || version->values.data() != bytes.data() ||
          version->values.size() != bytes.size()) return {};
      return {version, 0, bytes.size()};
    };
    vertex=bank(input.material.vertex_version,input.material.vertex_constants,0);
    pixel=bank(input.material.pixel_version,input.material.pixel_constants,1);
    if(!vertex.owner() || !pixel.owner()){error="Native scene constant ownership is exhausted";return false;}
    if(!input.primitive.inline_vertices.empty()) {
      inline_vertices=parameters.Copy({2,input.primitive.inline_vertices.size()},input.primitive.inline_vertices);
      if(!inline_vertices.owner()){error="Native inline geometry ownership is exhausted";return false;}
    }
    if(!input.diagnostic_device.empty()) {
      diagnostic=parameters.Copy({3,input.diagnostic_device.size()},input.diagnostic_device);
      if(!diagnostic.owner()){error="Native diagnostic snapshot ownership is exhausted";return false;}
    }
    uint32_t textures_used=0;std::array<bool,native::kVertexStreamCount> streams{};
    for(uint32_t handle:{input.material.vertex_program,input.material.pixel_program}) {
      if(!handle)continue;
      const auto program=programs.find(handle);
      if(program==programs.end()){error="Native material references an unknown program";return false;}
      auto& inputs = program->second;
      textures_used |= inputs.textures;
      if (inputs.stage != native::ShaderStage::kVertex) continue;
      const auto& layout = input.geometry.layout;
      if (inputs.last_layout.lock() != layout) {
        if (layout->count > layout->elements.size()) {error="Invalid scene layout count";return false;}
        std::array<bool, native::kVertexStreamCount> selected{};
        for (size_t e = 0; e < layout->count; ++e) {
          const auto& element = layout->elements[e];
          if (element.stream >= selected.size()) {error="Native geometry stream index is invalid";return false;}
          const auto location = native::core::ConvertVertexUsageToLocation(element.usage, element.usage_index);
          if (location < 64 && (inputs.vertex_semantics & (uint64_t{1} << location)))
            selected[element.stream] = true;
        }
        inputs.streams = selected;
        inputs.last_layout = layout;
      }
      for (size_t i = 0; i < streams.size(); ++i) streams[i] |= inputs.streams[i];
    }
    // Scratch holds one transaction only, including through exceptions or a
    // budget retry. Persistent assets retain the exact published versions.
    struct ResetSources {
      SourceMemory& mesh;
      SourceMemory& material;
      ~ResetSources() { mesh.ClearRanges(); material.ClearRanges(); }
    } reset{mesh_scratch, material_scratch};
    draw.part.mesh = PublishMesh(input, streams, error);
    if (!draw.part.mesh) return false;
    draw.part.material = PublishMaterial(input, textures_used, error);
    if (!draw.part.material) return false;
    const size_t entry_bytes = sizeof(MeshInstance) + sizeof(SceneEntry) +
        (input.drawable_instance ? sizeof(scene::DrawableInstance) : 0) +
        (draw.temporal ? sizeof(native::TemporalCommand) : 0) + (draw.fire ? sizeof(native::FireTraceContext) : 0);
    if (!building_draws->charge.Grow(entry_bytes)) { error = "Native scene record ownership is exhausted"; return false; }
    try {
      AppendDraw(building_draws->records.size() - 1, input);
    } catch (...) {
      building_draws->charge.Undo(entry_bytes);
      throw;
    }
    building_bytes += entry_bytes;
    ++captured;capture_ns+=Now()-start;
    return true;
  }
};

SceneRuntime::SceneRuntime(std::shared_ptr<ui::metal::MetalContext> context,memory::Memory* memory,Renderer& renderer)
    :state_(std::make_unique<State>(std::move(context),memory,renderer)){}
SceneRuntime::~SceneRuntime() {
  if(!state_->started)return;
  std::string error;Finish(error);
  {std::lock_guard lock(state_->mutex);state_->stopping=true;}
  state_->wake.notify_all();state_->space.notify_all();
  if(state_->worker.joinable())state_->worker.join();
}
bool SceneRuntime::Initialize(std::string& error,const std::string& directory) {
  if(state_->started){error="Native scene worker is already initialized";return false;}
  if(directory.empty()) {
    if(!state_->source_stock.Initialize(error)||!state_->source_overrides.Initialize(error))return false;
  }else {
    const std::filesystem::path path(directory);
    if(!state_->source_stock.InitializeFile((path/"title_shader_archive.bin").string(),error)||
        !state_->source_overrides.InitializeFile((path/"override_shader_archive.bin").string(),error))return false;
  }
  state_->worker=std::thread([this]{state_->Worker();});state_->started=true;return true;
}
bool SceneRuntime::Capture(const scene::Input& input,std::string& error) {
  if(!state_->started || !input.geometry.layout){error="Native scene source is not initialized";return false;}
  error.clear();
  try {
    {std::lock_guard lock(state_->mutex);if(!state_->failure.empty()){error=state_->failure;return false;}}
    if (!state_->Draw(input,error)) {
      if (error.find("exhausted") == std::string::npos) return false;
      ++state_->pressure_retries;
      state_->resident_models.clear();
      state_->resident_bytes = 0;
      state_->ForgetFrameSources();
      if (!state_->Publish(false,0,true,error)) return false;
      error.clear();
      if (!state_->Draw(input,error)) return false;
    }
    if (state_->building_bytes < State::kMaxPrefixBytes) return true;
    ++state_->size_prefixes;
    return state_->Publish(false,0,false,error);
  }catch(const std::exception& e){error=e.what();return false;}
}

bool SceneRuntime::Attachment(const scene::AttachmentPass& pass, std::string& error) {
  if (!pass.view) { error = "Missing native pass attachments"; return false; }
  return RecordOperation({}, &pass, error);
}
bool SceneRuntime::Operation(std::span<const std::byte> bytes,std::string& error) {
  return RecordOperation(bytes, nullptr, error);
}
bool SceneRuntime::RecordOperation(std::span<const std::byte> bytes, const scene::AttachmentPass* pass,
                                   std::string& error) {
  native::CommandHeader header{};
  auto operation=std::make_shared<ImageOperation>();
  if (pass) {
    std::visit([&](const auto& action) { header = action.header; operation->value = action; }, pass->action);
    operation->view = *pass->view;
    operation->command = pass->command;
    operation->origin = pass->origin;
  } else {
    if(bytes.size()<sizeof(header)){error="Short native image operation";return false;}
    std::memcpy(&header,bytes.data(),sizeof(header));
  }
  const auto take=[&]<class T>()->bool {
    if (pass) {
      if (header.size == sizeof(T) && std::holds_alternative<T>(operation->value)) return true;
      error = "Invalid native attachment action";
      return false;
    }
    if(bytes.size()!=sizeof(T)){error="Native image operation size mismatch";return false;}
    T value;std::memcpy(&value,bytes.data(),sizeof(T));operation->value=value;return true;
  };
  bool close=false,wait=false;uint32_t title_frame=0;
  switch(header.type) {
    case native::CommandType::kDeviceCreated:case native::CommandType::kDeviceDestroyed:
      if(!take.template operator()<native::DeviceCommand>())return false;
      if (header.type == native::CommandType::kDeviceDestroyed) {
        state_->programs.clear(); state_->virtuals.Clear(); state_->constant_banks = {};
        ++state_->resource_epoch;
        state_->resident_models.clear();
        state_->resident_bytes = 0;
        state_->models.Clear();
        state_->meshes.Clear();
        state_->materials.Clear();
        state_->produced.clear(); state_->reflections.clear();
        state_->owned_textures.clear(); state_->owned_buffers.clear(); state_->ForgetFrameSources();
      }
      wait=true;break;
    case native::CommandType::kRegisterShader:
      if(!take.template operator()<native::RegisterShaderCommand>() || !state_->RegisterProgram(std::get<native::RegisterShaderCommand>(operation->value),error))return false;break;
    case native::CommandType::kClear:
      if(!take.template operator()<native::ClearCommand>() || (!pass && !state_->CaptureView(std::get<native::ClearCommand>(operation->value).device,operation->view,error)))return false;break;
    case native::CommandType::kResolve:{
      if(!take.template operator()<native::ResolveCommand>())return false;
      const auto& resolve=std::get<native::ResolveCommand>(operation->value);
      if(!pass && !state_->CaptureView(resolve.device,operation->view,error))return false;
      TextureInfo info;
      if (!TextureInfo::Prepare(std::bit_cast<xenos::xe_gpu_texture_fetch_t>(resolve.destination_fetch), &info)) {
        error = "Invalid scene resolve destination"; return false;
      }
      ++state_->resource_epoch;
      state_->produced.insert_or_assign(resolve.destination_texture, info);
      state_->virtuals.PublishHostWrite(resolve.destination_texture);
      state_->owned_textures.erase(resolve.destination_texture);
      state_->frame_textures.erase(resolve.destination_texture);
      break;
    }
    case native::CommandType::kRenderPhaseMarker:if(!take.template operator()<native::RenderPhaseMarkerCommand>())return false;break;
    case native::CommandType::kPresent:{
      if(!take.template operator()<native::PresentCommand>())return false;
      const auto& present=std::get<native::PresentCommand>(operation->value);
      if(!state_->Texture(operation->sources,present.frontbuffer_texture,std::bit_cast<std::array<uint32_t,6>>(present.frontbuffer_fetch),error))return false;
      close=true;title_frame=present.submitted_frame;
      state_->ForgetFrameSources();  // the source memo never spans title frames
      break;
    }
    case native::CommandType::kResourceUnlock: {
      if (!take.template operator()<native::ResourceUnlockCommand>()) return false;
      const auto& unlock = std::get<native::ResourceUnlockCommand>(operation->value);
      if (unlock.access == native::ResourceUnlockAccess::kGuestWrite) state_->ForgetOwned(unlock.resource);
      if (unlock.access == native::ResourceUnlockAccess::kGuestWrite &&
          state_->virtuals.MarkGuestWrite(unlock.resource)) {
        const auto companion = state_->virtuals.Find(unlock.resource)->companion;
        if (companion) state_->virtuals.MarkGuestWrite(companion);
      }
      break;
    }
    case native::CommandType::kReleaseResource:{
      if(!take.template operator()<native::ReleaseResourceCommand>())return false;
      const auto handle=std::get<native::ReleaseResourceCommand>(operation->value).resource;
      state_->programs.erase(handle);state_->virtuals.Erase(handle);state_->produced.erase(handle);native::EraseNativeReflectionRegistration(state_->reflections,handle);
      state_->ForgetOwned(handle);break;
    }
    case native::CommandType::kRegisterVirtualResource:{
      if(!take.template operator()<native::RegisterVirtualResourceCommand>())return false;
      const auto& value=std::get<native::RegisterVirtualResourceCommand>(operation->value);
      ++state_->resource_epoch;
      state_->virtuals.Register(value);break;
    }
    case native::CommandType::kRegisterReflectionTarget:{
      if(!take.template operator()<native::RegisterReflectionTargetCommand>())return false;
      const auto& value=std::get<native::RegisterReflectionTargetCommand>(operation->value);
      ++state_->resource_epoch;
      native::RegisterNativeReflectionTarget(state_->reflections,
          {value.family, value.role, value.wrapper, value.surface, value.texture, value.logical_width,
           value.logical_height, value.physical_width, value.physical_height, value.sample_count_override});
      break;
    }
    case native::CommandType::kUpdateEnvironmentalData:if(!take.template operator()<native::UpdateEnvironmentalDataCommand>())return false;break;
    case native::CommandType::kDepthSurfaceHandoff:if(!take.template operator()<native::DepthSurfaceHandoffCommand>())return false;break;
    case native::CommandType::kTemporalUpdate:if(!take.template operator()<native::TemporalCommand>())return false;break;
    default:error="A legacy draw/state command reached native frame publication";return false;
  }
  operation->charge=state_->metadata->Acquire(sizeof(ImageOperation)+operation->sources.metadata_bytes()+sizeof(SceneEntry));
  if(!operation->charge) {
    if(!state_->Publish(false,0,true,error))return false;
    operation->charge=state_->metadata->Acquire(sizeof(ImageOperation)+operation->sources.metadata_bytes()+sizeof(SceneEntry));
    if(!operation->charge){error="Native image operation quota is exhausted";return false;}
  }
  const size_t entry_bytes = operation->charge->bytes;
  state_->building.emplace_back(std::shared_ptr<const ImageOperation>(std::move(operation)));
  state_->building_bytes += entry_bytes;
  if (close && title_frame && title_frame % 300 == 0) {
    REXLOG_INFO("gta4-scene-worker: frame={} task-prefixes={} size-prefixes={} pressure-retries={} queue-wait-ns={} owned-read-misses={} drawable-runs={} grouped-meshes={} command-runs={} command-meshes={} source-geometry-bytes={} source-texture-bytes={} source-parameter-bytes={} source-record-bytes={} capture-ns={} source-copied-bytes={} source-reuses={} proven-reuses={} unproven-sources={} worker-ns={} footprint-hits={} footprint-misses={} frame-source-reuses={} frame-source-recaptures={} material-instance-hits={} mesh-instance-hits={} model-instance-hits={} resident-model-bytes={}",
        title_frame, state_->task_prefixes, state_->size_prefixes, state_->pressure_retries,
        state_->queue_wait_ns, state_->missing_reads.load(), state_->drawable_runs, state_->grouped_meshes, state_->command_runs, state_->command_meshes, state_->geometry.live_bytes(),
        state_->textures.live_bytes(), state_->parameters.live_bytes(), state_->metadata->live(), state_->capture_ns,
        state_->geometry.statistics().copied_bytes + state_->textures.statistics().copied_bytes,
        state_->geometry.statistics().reuses + state_->textures.statistics().reuses, state_->proven_reuses, state_->unproven_sources, state_->consumer_ns.load(),
        state_->footprint_hits, state_->footprint_misses, state_->frame_source_reuses, state_->frame_source_recaptures, state_->material_instance_hits, state_->mesh_instance_hits, state_->model_instance_hits, state_->resident_bytes);
    const auto& lean = GlobalLeanStatistics();
    const auto l = [](const std::atomic<uint64_t>& value) { return value.load(std::memory_order_relaxed); };
    REXLOG_INFO("gta4-level1-lean: frame={} recorded={} gbuffer-untagged={} untagged={} refused={} batches={} encoded={} passes={} record-ns={} encode-ns={} upload-bytes={} upload-reuses={} gated={},{},{},{} folded-resolves={} discarded-stores={} streamed={}",
        title_frame, l(lean.recorded), l(lean.gbuffer), l(lean.untagged), l(lean.refused), l(lean.batches), l(lean.encoded), l(lean.passes),
        l(lean.record_ns), l(lean.encode_ns), l(lean.upload_bytes), l(lean.upload_reuses), l(lean.gated[0]), l(lean.gated[1]), l(lean.gated[2]), l(lean.gated[3]),
        l(FoldedMsaaResolves()), l(DiscardedAttachmentStores()), l(StreamedScenePublications()));
  }
  if(close||wait)return state_->Publish(close,title_frame,wait,error);
  return true;
}
bool SceneRuntime::CompleteTask(const scene::TaskCompleted& completed,const native::GpuPassOrigin& origin,std::string& error) {
  if(!scene::ValidTaskCompleted(completed,origin)){error="Invalid native scene task closure";return false;}
  state_->building.emplace_back(SourceTask{completed,origin});
  state_->building_bytes += sizeof(SceneEntry);
  if (state_->building_bytes < State::kCompletedTaskBytes) return true;
  ++state_->task_prefixes;
  return state_->Publish(false,0,false,error);
}
bool SceneRuntime::Execute(std::span<const std::byte> bytes,std::span<std::byte> output,std::string& error) {
  // Readbacks/capabilities are explicit synchronization points, not deferred
  // guest pointers stored in a scene. The caller remains live until completion.
  return state_->Publish(false,0,true,error,[&](std::string& issue){return state_->renderer.Execute(bytes,output,issue);});
}
bool SceneRuntime::Finish(std::string& error) {
  if(!state_->started)return true;
  return state_->Publish(false,0,true,error,[&](std::string& issue){return state_->renderer.Finish(issue);});
}
SceneRuntime::Statistics SceneRuntime::statistics()const {
  const auto& s=*state_;
  return {s.captured,s.published,s.consumed.load(),s.cutoffs,s.missing_reads.load(),s.capture_ns,s.consumer_ns.load(),
      s.geometry.live_bytes()+s.textures.live_bytes()+s.parameters.live_bytes(),
      s.geometry.peak_bytes()+s.textures.peak_bytes()+s.parameters.peak_bytes(),s.metadata->peak(),s.drawable_runs,s.grouped_meshes,s.command_runs,s.command_meshes};
}
}  // namespace rex::graphics::gta4_metal
