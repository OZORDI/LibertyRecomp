#pragma once
#import <Metal/Metal.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <span>
#include <atomic>
#include "scene_gpu_timing.h"
#include "../gta4_native/scene/budget.h"

namespace rex::ui::metal { class UploadArena; struct UploadSlice; }
namespace rex::graphics::gta4_metal {
template <typename Value> class ConstantUploadCache;

enum class SceneWorkKind { kGeometry, kClear, kResolve, kUpload, kPostProcess, kTemporal, kReadback, kDiagnostic };
enum class ScenePublicationPoint { kPresent, kReadback, kPressure, kShutdown, kStream };

// One texture use reported by published work, in encode order. `replaces`
// means the use discards all prior contents before observing any of them
// (Clear/DontCare load of a full attachment; depth needs depth and stencil).
struct FrameTextureAccess {
  id<MTLTexture> __unsafe_unretained texture = nil;
  bool replaces = false;
};
class FrameLiveness;

// Execution state is supplied by the renderer, never embedded as a pointer to
// the producer's current guest state in a published scene.
struct SceneFrameExecution {
  id<MTLCommandBuffer> commands = nil;
  ui::metal::UploadArena* arena = nullptr;
  ConstantUploadCache<ui::metal::UploadSlice>* uploads = nullptr;
  std::shared_ptr<SceneGpuTiming> timing;
  // Set by RenderFrameScene: the publication's texture liveness and the index
  // of the first work entry passed to the current Encode/EncodeFollowing.
  const FrameLiveness* liveness = nullptr;
  size_t entry = 0;
  // The title submission this work belongs to. Streamed publications encode
  // into their own command buffer (`commands`), ordered before it.
  id<MTLCommandBuffer> submission = nil;
  id<MTLCommandBuffer> Identity() const { return submission ? submission : commands; }
};

// A host rendering operation: semantic scene records or a native image pass.
// Implementations own their parameters, resource references and upload bytes.
// They may not retain transient spans, guest pointers or the producer State.
struct SceneFrameEntry;
class SceneFrameWork {
 public:
  virtual ~SceneFrameWork() = default;
  virtual SceneWorkKind kind() const noexcept = 0;
  virtual size_t owned_bytes() const noexcept = 0;
  // Submit independent compiler requests before waiting on the first one.
  // Image passes with already prepared programs have no prewarm work.
  virtual bool Prewarm(std::string&) const { return true; }
  virtual bool Encode(const SceneFrameExecution&, std::string&) const = 0;
  // A native consumer may join adjacent semantic batches. Image operations
  // keep their position and terminate such a group; nothing is reordered.
  virtual size_t EncodeFollowing(std::span<const SceneFrameEntry>,
      const SceneFrameExecution& execution,std::string& error) const {
    return Encode(execution,error)?1:0;
  }
  // Appends every texture this work reads or attaches, in encode order. False
  // means the uses are not described: no texture contents may be discarded
  // across this work.
  virtual bool Accesses(std::vector<FrameTextureAccess>&) const { return false; }
  // False: the work touches presenter, mailbox or temporal state and must be
  // encoded on the recording thread into the title submission itself.
  virtual bool Asynchronous() const { return true; }
  // True: a following entry may continue this work's render pass, so a
  // publication is never cut directly after it.
  virtual bool Continues() const { return false; }
};

struct SceneFrameReceipt {
  enum class Status { kPublished, kEncoding, kEncoded, kFailed };
  std::atomic<Status> status{Status::kPublished};
};
struct SceneFrameEntry {
  std::shared_ptr<const gta4_native::scene::Budget::Lease> charge;
  std::shared_ptr<const SceneFrameWork> operation;
};
struct FrameScene {
  uint64_t generation = 0, title_frame = 0;
  ScenePublicationPoint point = ScenePublicationPoint::kPresent;
  std::vector<SceneFrameEntry> work;
  std::shared_ptr<SceneFrameReceipt> receipt;
  std::shared_ptr<const SceneFrameReceipt> predecessor;
  __weak id<MTLCommandBuffer> submission = nil;
  size_t owned_bytes = 0;
};

// Forward texture liveness over one publication, built before encoding. A
// render pass may end with DontCare (or resolve without storing samples) only
// when the next use of that texture in this publication replaces it and no
// undescribed work runs before that use. A texture with no later use is stored:
// a later publication or title frame may load it.
class FrameLiveness {
 public:
  void Build(std::span<const SceneFrameEntry>);
  bool DiscardableAfter(id<MTLTexture>, size_t entry) const noexcept;
  void Clear() noexcept { opaque_.clear(); uses_.clear(); }
 private:
  struct Use { uint32_t entry; bool replaces; };
  std::vector<uint32_t> opaque_;
  std::unordered_map<const void*, std::vector<Use>> uses_;
  std::vector<FrameTextureAccess> scratch_;
};
std::atomic<uint64_t>& DiscardedAttachmentStores() noexcept;

// This is the only executor of published frame work. It sees owned scene/image
// operations, not title commands, guest memory or the front-end binding state.
bool RenderFrameScene(const FrameScene&, const SceneFrameExecution&, std::string&);

class SceneFrameRecording {
 public:
  struct Statistics {
    uint64_t publications = 0, pressure_cutoffs = 0, operations = 0, streamed = 0;
    uint64_t prewarm_and_encode_ns = 0;
    size_t peak_owned_bytes = 0;
  };
  explicit SceneFrameRecording(const SceneFrameExecution& execution,
      std::shared_ptr<gta4_native::scene::Budget> budget,
      size_t maximum_bytes = 67108864, size_t maximum_operations = 16384);
  bool Append(std::shared_ptr<const SceneFrameWork>, std::string&);
  std::shared_ptr<const FrameScene> Publish(ScenePublicationPoint, uint64_t title_frame, std::string&);
  bool Consume(ScenePublicationPoint, uint64_t title_frame, std::string&);
  // Waits for every streamed publication of this recording, then orders the
  // title submission after them. Required before the submission is committed.
  bool Synchronize(std::string&);
  bool Matches(id<MTLCommandBuffer> commands) const { return execution_.commands == commands; }
  void SetTiming(std::shared_ptr<SceneGpuTiming> timing) {execution_.timing=std::move(timing);}
  bool consuming() const { return consuming_; }
  bool pending() const { return !work_.empty(); }
  Statistics statistics() const { return statistics_; }
  const SceneFrameExecution& execution() const { return execution_; }
 private:
  SceneFrameExecution execution_;
  size_t maximum_bytes_, maximum_operations_, owned_bytes_ = 0;
  uint64_t generation_ = 0;
  std::vector<SceneFrameEntry> work_;
  std::shared_ptr<gta4_native::scene::Budget> budget_;
  std::shared_ptr<const SceneFrameReceipt> predecessor_;
  bool consuming_ = false, failed_ = false;
  Statistics statistics_;
  // Streaming: finished prefixes of the frame are encoded by the frame encoder
  // thread into their own command buffers, each signalling `event_`, while the
  // recording thread keeps producing. Anything encoded into the title
  // submission itself ends streaming for this recording (GPU order).
  bool Stream(std::string&);
  id<MTLEvent> event_ = nil;
  uint64_t event_value_ = 0, waited_value_ = 0;
  size_t synchronous_entries_ = 0;
  bool main_encoded_ = false;
};

// A serialized producer call can replace its frame slot at a readback/commit.
// The scope follows that slot, rather than retaining a stale command buffer.
class ScopedSceneFrameRecording {
 public:
  explicit ScopedSceneFrameRecording(std::shared_ptr<SceneFrameRecording>&);
  ~ScopedSceneFrameRecording();
  ScopedSceneFrameRecording(const ScopedSceneFrameRecording&) = delete;
  ScopedSceneFrameRecording& operator=(const ScopedSceneFrameRecording&) = delete;
 private:
  std::shared_ptr<SceneFrameRecording>* previous_;
};

SceneFrameRecording* CurrentSceneFrameRecording(id<MTLCommandBuffer>) noexcept;
// Waits until every streamed publication has been encoded and committed.
bool DrainSceneFrameEncoder(std::string& error);
// Publications encoded on the frame encoder thread (process total).
std::atomic<uint64_t>& StreamedScenePublications() noexcept;
// Standalone utility tests/initialization execute the same owned operation
// immediately. The title renderer supplies a recording scope on every call.
bool SubmitSceneFrameWork(id<MTLCommandBuffer>, std::shared_ptr<const SceneFrameWork>, std::string&);
}  // namespace rex::graphics::gta4_metal
