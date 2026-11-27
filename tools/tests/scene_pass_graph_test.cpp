#include "graphics/gta4_native/scene/pass_graph.h"
#include "graphics/gta4_native/scene/scene.h"

#include <algorithm>
#include "graphics/gta4_native/scene/weak_index.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

namespace scene = rex::graphics::gta4_native::scene;
namespace {
void Require(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "scene pass graph: " << message << '\n';
    std::exit(EXIT_FAILURE);
  }
}

struct Values {
  std::array<float, 4> transform{1, 2, 3, 4};
  std::vector<uint8_t> bytes{11, 22, 33};
};

scene::Pass MakePass(uint64_t occurrence, scene::PassKind kind = scene::PassKind::kGeometry) {
  scene::Pass pass;
  pass.occurrence = occurrence;
  pass.view = 1;
  pass.kind = kind;
  pass.payload = std::make_shared<const Values>();
  return pass;
}

scene::ResourceUse Use(uint64_t storage, uint64_t generation, scene::Access access,
                       uint64_t before, uint64_t after,
                       std::shared_ptr<const void> owner = std::make_shared<const Values>()) {
  scene::ResourceUse use;
  use.storage = {storage, generation};
  use.access = access;
  use.before = before;
  use.after = after;
  use.owner = std::move(owner);
  return use;
}

class Encoder final : public scene::PassEncoder {
 public:
  std::vector<uint64_t> encoded;
  uint64_t reject = 0, fail = 0;
  bool verify_values = false;
  scene::EncodeResult Encode(const scene::Pass& pass) noexcept override {
    if (pass.occurrence == reject) return scene::EncodeResult::kRejectedBeforeEncoding;
    encoded.push_back(pass.occurrence);
    if (verify_values) {
      const auto payload = std::static_pointer_cast<const Values>(pass.payload);
      Require(payload->transform == std::array<float, 4>{1, 2, 3, 4}, "transient transform changed");
      Require(payload->bytes == std::vector<uint8_t>{11, 22, 33}, "transient payload changed");
      for (const auto& use : pass.resources) {
        const auto resource = std::static_pointer_cast<const Values>(use.owner);
        Require(resource->bytes == std::vector<uint8_t>{11, 22, 33}, "owned asset bytes changed");
      }
    }
    return pass.occurrence == fail ? scene::EncodeResult::kFailedAfterEncoding
                                   : scene::EncodeResult::kEncoded;
  }
};

void Complete(scene::PassGraph& graph, scene::DrainResult& result) {
  Require(result.status == scene::DrainResult::Status::kDrained, "drain failed");
  if (result.retirement) {
    Require(result.retirement->Complete(), "first completion was rejected");
    Require(!result.retirement->Complete(false), "completion changed an already completed batch");
    result.retirement.reset();
  }
  graph.Collect();
}

void PublicationOwnsSourceAndInFlightVersions() {
  scene::PassGraph graph({2, 4, 4});
  Values source;
  auto owned = std::make_shared<const Values>(source);
  std::weak_ptr<const Values> lifetime = owned;
  auto pass = MakePass(1);
  pass.payload = owned;
  pass.resources = {Use(17, 1, scene::Access::kRead, 3, 3, owned)};
  Require(graph.Append(pass) == scene::Admission::kAccepted, "owned pass was not admitted");
  source.transform.fill(0);
  source.bytes.assign(100, 0);
  pass = {};
  owned.reset();
  Encoder encoder;
  encoder.verify_values = true;
  auto result = graph.Drain(encoder, scene::Boundary::kReadback);
  Require(encoder.encoded == std::vector<uint64_t>{1}, "owned pass was not encoded exactly once");
  graph.Collect();
  Require(!lifetime.expired(), "resource retired before GPU completion");
  Require(graph.statistics().retained == 1, "in-flight node escaped accounting");
  auto retained = result.retirement;
  Complete(graph, result);
  Require(!lifetime.expired(), "an external immutable observation was invalidated");
  retained.reset();
  Require(lifetime.expired(), "completed resource retained after the last consumer");
  Require(graph.statistics().retained == 0, "retirement accounting leaked");
}

void AliasVersionsAndAddressReuse() {
  scene::PassGraph graph;
  auto producer = MakePass(1);
  producer.resources = {Use(19, 1, scene::Access::kWrite, 0, 5)};
  Require(graph.Append(producer) == scene::Admission::kAccepted, "producer rejected");
  auto stale_alias = MakePass(2, scene::PassKind::kResolve);
  stale_alias.resources = {Use(19, 1, scene::Access::kRead, 0, 0)};
  Require(graph.Append(stale_alias) == scene::Admission::kVersionConflict,
          "stale alias observed pre-producer contents");
  stale_alias.resources.front().before = stale_alias.resources.front().after = 5;
  Require(graph.Append(stale_alias) == scene::Admission::kAccepted, "published alias rejected");
  Require(std::ranges::find(graph.dependencies(2), 1) != graph.dependencies(2).end(),
          "alias did not depend on its producer");
  auto reused = MakePass(3);
  reused.resources = {Use(19, 2, scene::Access::kRead, 0, 0)};
  Require(graph.Append(reused) == scene::Admission::kAccepted,
          "reused allocation incorrectly inherited old content serial");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kResolve);
  Require(encoder.encoded == std::vector<uint64_t>{1, 2, 3}, "alias order changed");
  Complete(graph, result);
}

void MainDepthAndSampledDepthStayDistinct() {
  scene::PassGraph graph;
  auto depth = MakePass(1);
  depth.resources = {Use(1, 1, scene::Access::kWrite, 0, 3)};
  depth.resources.front().range.aspects = uint8_t(scene::Aspect::kDepth);
  auto resolve = MakePass(2, scene::PassKind::kResolve);
  resolve.resources = {Use(1, 1, scene::Access::kRead, 3, 3),
                       Use(2, 1, scene::Access::kWrite, 0, 8)};
  resolve.resources.front().range.aspects = uint8_t(scene::Aspect::kDepth);
  auto light = MakePass(3, scene::PassKind::kLighting);
  light.resources = {Use(2, 1, scene::Access::kRead, 8, 8)};
  Require(graph.Append(depth) == scene::Admission::kAccepted, "depth producer rejected");
  Require(graph.Append(resolve) == scene::Admission::kAccepted, "sampled-depth resolve rejected");
  Require(graph.Append(light) == scene::Admission::kAccepted, "sampled-depth consumer rejected");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kReadback);
  Require(encoder.encoded == std::vector<uint64_t>{1, 2, 3}, "resolved depth read preceded resolve");
  Complete(graph, result);
}

void DepthStencilAspectsUsePhysicalStorage() {
  scene::PassGraph graph;
  auto depth = MakePass(1);
  auto stencil = MakePass(2);
  auto sampled_depth = MakePass(3);
  for (auto* pass : {&depth, &stencil, &sampled_depth}) {
    pass->order = scene::Order::kIndependent;
    pass->reorder_domain = 7;
  }
  depth.locality_key = 2;
  depth.resources = {Use(31, 1, scene::Access::kWrite, 0, 5)};
  depth.resources.front().range.aspects = uint8_t(scene::Aspect::kDepth);
  stencil.locality_key = 0;
  stencil.resources = {Use(31, 1, scene::Access::kRead, 0, 0)};
  stencil.resources.front().range.aspects = uint8_t(scene::Aspect::kStencil);
  sampled_depth.locality_key = 1;
  sampled_depth.resources = {Use(31, 1, scene::Access::kRead, 5, 5)};
  sampled_depth.resources.front().range.aspects = uint8_t(scene::Aspect::kDepth);
  Require(graph.Append(depth) == scene::Admission::kAccepted, "depth aspect producer rejected");
  Require(graph.Append(stencil) == scene::Admission::kAccepted, "stencil inherited a depth-only version");
  Require(graph.dependencies(2).empty(), "disjoint depth/stencil aspects were treated as one version");
  Require(graph.Append(sampled_depth) == scene::Admission::kAccepted, "physical depth sample rejected");
  Require(graph.dependencies(3).size() == 1 && graph.dependencies(3).front() == 1,
          "sampled depth view did not depend on the physical depth attachment");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kResolve);
  Require(encoder.encoded == std::vector<uint64_t>{2, 1, 3}, "aspect scheduling violated depth production");
  Complete(graph, result);

  auto feedback = MakePass(4);
  feedback.resources = {Use(31, 1, scene::Access::kWrite, 5, 9),
                        Use(31, 1, scene::Access::kRead, 5, 5)};
  feedback.resources.front().range.aspects = uint8_t(scene::Aspect::kDepth) | uint8_t(scene::Aspect::kStencil);
  feedback.resources.back().range.aspects = uint8_t(scene::Aspect::kDepth);
  Require(graph.Append(feedback) == scene::Admission::kFeedback,
          "sampled depth/combined attachment feedback escaped physical alias detection");
}

void ReorderOnlyIndependentValidatedPasses() {
  scene::PassGraph graph;
  auto a = MakePass(1);
  auto b = MakePass(2);
  auto consumer = MakePass(3);
  for (auto* pass : {&a, &b, &consumer}) {
    pass->order = scene::Order::kIndependent;
    pass->reorder_domain = 7;
  }
  a.locality_key = 2;
  b.locality_key = 1;
  consumer.locality_key = 0;
  a.resources = {Use(1, 1, scene::Access::kWrite, 0, 1)};
  b.resources = {Use(2, 1, scene::Access::kWrite, 0, 1)};
  consumer.resources = {Use(1, 1, scene::Access::kRead, 1, 1)};
  Require(graph.Append(a) == scene::Admission::kAccepted, "independent a rejected");
  Require(graph.Append(b) == scene::Admission::kAccepted, "independent b rejected");
  Require(graph.Append(consumer) == scene::Admission::kAccepted, "independent consumer rejected");
  Require(graph.dependencies(2).empty(), "independent storage was unnecessarily serialized");
  Require(graph.dependencies(3).size() == 1 && graph.dependencies(3).front() == 1,
          "read-after-write dependency was lost");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kViewChange);
  Require(encoder.encoded == std::vector<uint64_t>{2, 1, 3}, "topological locality order incorrect");
  Complete(graph, result);

  auto water = MakePass(4, scene::PassKind::kWater);
  water.order = scene::Order::kIndependent;
  water.reorder_domain = 7;
  Require(graph.Append(water) == scene::Admission::kInvalid, "persistent water was reordered");
  water.order = scene::Order::kStrict;
  Require(graph.Append(water) == scene::Admission::kAccepted, "strict water rejected");
  auto ui = MakePass(5, scene::PassKind::kUi);
  ui.locality_key = 0;
  Require(graph.Append(ui) == scene::Admission::kAccepted, "UI rejected");
  result = graph.Drain(encoder, scene::Boundary::kPresent);
  Require(encoder.encoded == std::vector<uint64_t>{2, 1, 3, 4, 5}, "UI/water order changed");
  Complete(graph, result);
}

void MixedFamiliesAndCompatibilityBoundary() {
  scene::PassGraph graph;
  Encoder encoder;
  const std::array kinds = {scene::PassKind::kShadow, scene::PassKind::kReflection,
      scene::PassKind::kGeometry, scene::PassKind::kResolve, scene::PassKind::kLighting,
      scene::PassKind::kWater, scene::PassKind::kPostProcess, scene::PassKind::kUi};
  uint64_t occurrence = 0;
  std::vector<uint64_t> expected;
  for (const auto kind : kinds) {
    auto pass = MakePass(++occurrence, kind);
    expected.push_back(occurrence);
    Require(graph.Append(pass) == scene::Admission::kAccepted, "mixed family rejected");
  }
  // A CPU consumer executes synchronously only after this drain. It is not
  // postponed to Present and is not encoded as an ordinary scene draw.
  auto before_cpu = graph.Drain(encoder, scene::Boundary::kReadback);
  Require(encoder.encoded == expected && graph.statistics().queued == 0,
          "readback boundary did not emit all prior families");
  auto unsupported = MakePass(++occurrence);
  expected.push_back(occurrence);
  Require(encoder.Encode(unsupported) == scene::EncodeResult::kEncoded, "compatibility draw failed");
  auto next = MakePass(++occurrence);
  expected.push_back(occurrence);
  Require(graph.Append(next) == scene::Admission::kAccepted, "post-compatibility pass rejected");
  auto after_cpu = graph.Drain(encoder, scene::Boundary::kTaskChange);
  Require(encoder.encoded == expected, "mixed execution dropped or duplicated an occurrence");
  Complete(graph, before_cpu);
  Complete(graph, after_cpu);
}

void AdmissionFailureAndHeldRetirement() {
  scene::PassGraph graph({1, 4, 4});
  Encoder encoder;
  Require(graph.Append(MakePass(1)) == scene::Admission::kAccepted, "first budget admission failed");
  auto second = MakePass(2);
  Require(graph.Append(second) == scene::Admission::kCapacity, "queue limit not enforced");
  auto result = graph.Drain(encoder, scene::Boundary::kUnsupported);
  Require(encoder.Encode(second) == scene::EncodeResult::kEncoded, "ordered fallback failed");
  Require(encoder.encoded == std::vector<uint64_t>{1, 2}, "budget fallback duplicated prior draw");
  Require(graph.Append(MakePass(3)) == scene::Admission::kCapacity,
          "in-flight memory was excluded from the bound");
  auto held = result.retirement;
  Complete(graph, result);
  Require(graph.Append(MakePass(3)) == scene::Admission::kCapacity,
          "external observer escaped retained memory bound");
  held.reset();
  Require(graph.Append(MakePass(3)) == scene::Admission::kAccepted,
          "capacity did not return after the last consumer");
  auto final = graph.Drain(encoder, scene::Boundary::kSubmission);
  Complete(graph, final);
  Require(encoder.encoded == std::vector<uint64_t>{1, 2, 3}, "admission failure dropped work");
}

void RejectedEncodeAndPartialFailureAreDifferent() {
  scene::PassGraph graph;
  Encoder encoder;
  for (uint64_t occurrence : {1, 2, 3})
    Require(graph.Append(MakePass(occurrence)) == scene::Admission::kAccepted, "append failed");
  encoder.reject = 2;
  auto first = graph.Drain(encoder, scene::Boundary::kSubmission);
  Require(first.status == scene::DrainResult::Status::kBlockedBeforeEncoding &&
          first.stopped_occurrence == 2 && first.encoded == 1,
          "pre-encode rejection was not distinguished");
  Require(!graph.WithdrawLast(2), "withdrawn pass still had a later dependent");
  auto last = graph.WithdrawLast(3);
  Require(last && last->occurrence == 3, "pending last pass could not be handed back");
  auto rejected = graph.WithdrawLast(2);
  Require(rejected && rejected->occurrence == 2, "unencoded pass ownership not returned");
  encoder.reject = 0;
  Require(encoder.Encode(*rejected) == scene::EncodeResult::kEncoded, "owned fallback failed");
  Require(encoder.Encode(*last) == scene::EncodeResult::kEncoded, "later fallback failed");
  Require(encoder.encoded == std::vector<uint64_t>{1, 2, 3}, "prefix was encoded twice during fallback");
  first.retirement->Complete();
  first.retirement.reset();
  graph.Collect();

  Require(graph.Append(MakePass(4)) == scene::Admission::kAccepted, "next append failed");
  Require(graph.Append(MakePass(5)) == scene::Admission::kAccepted, "trailing append failed");
  encoder.fail = 4;
  auto failed = graph.Drain(encoder, scene::Boundary::kResolve);
  Require(failed.status == scene::DrainResult::Status::kFailedAfterEncoding && graph.failed(),
          "partial encoding did not poison the graph");
  Require(failed.retirement && failed.retirement->pass_count() == 1,
          "partial encoding lost GPU resource retention");
  Require(!graph.WithdrawLast(5), "partial failure silently changed to compatibility");
  Require(graph.Append(MakePass(6)) == scene::Admission::kFailed,
          "failed graph accepted new work");
  auto retry = graph.Drain(encoder, scene::Boundary::kPresent);
  Require(retry.status == scene::DrainResult::Status::kFailedAfterEncoding &&
          encoder.encoded == std::vector<uint64_t>{1, 2, 3, 4}, "partial draw was encoded again");
  failed.retirement->Complete(false);
  graph.Collect();
  graph.AbandonAfterDeviceLoss();
  Require(graph.statistics().abandoned_on_device_loss == 1, "unencoded reset work not accounted");
}

void SubresourcesFeedbackAndPredecessors() {
  scene::PassGraph graph;
  auto first = MakePass(1);
  first.resources = {Use(4, 1, scene::Access::kWrite, 0, 1)};
  Require(graph.Append(first) == scene::Admission::kAccepted, "mip producer rejected");
  auto unrelated = MakePass(2);
  unrelated.resources = {Use(4, 1, scene::Access::kRead, 0, 0)};
  unrelated.resources.front().range.first_mip = 1;
  Require(graph.Append(unrelated) == scene::Admission::kAccepted, "independent mip inherited version");
  auto unsplit = MakePass(3);
  unsplit.resources = {Use(4, 1, scene::Access::kRead, 1, 1)};
  unsplit.resources.front().range.mip_count = 2;
  Require(graph.Append(unsplit) == scene::Admission::kVersionConflict,
          "partial subresource production pretended to publish a complete view");
  auto feedback = MakePass(3);
  feedback.resources = {Use(5, 1, scene::Access::kWrite, 0, 1),
                        Use(5, 1, scene::Access::kRead, 0, 0)};
  Require(graph.Append(feedback) == scene::Admission::kFeedback, "attachment feedback admitted");
  auto missing = MakePass(3);
  missing.predecessors = {17};
  Require(graph.Append(missing) == scene::Admission::kPredecessor, "unknown predecessor admitted");
  missing.predecessors = {1};
  Require(graph.Append(missing) == scene::Admission::kAccepted, "valid predecessor rejected");
  auto overflow = MakePass(4);
  overflow.resources = {Use(6, 1, scene::Access::kRead, 0, 0)};
  overflow.resources.front().range.first_mip = std::numeric_limits<uint32_t>::max();
  overflow.resources.front().range.mip_count = 2;
  Require(graph.Append(overflow) == scene::Admission::kInvalid, "overflowing subresource admitted");
  overflow.resources.front().range.mip_count = 1;
  Require(graph.Append(overflow) == scene::Admission::kAccepted, "last valid subresource rejected");
  Require(scene::Overlaps(overflow.resources.front().range, overflow.resources.front().range),
          "last subresource overflowed overlap comparison");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kAlias);
  Complete(graph, result);
}

void SealedGraphNeedsActualConsumption() {
  scene::PassGraph graph;
  auto first=MakePass(1),second=MakePass(2);
  first.resources={Use(11,1,scene::Access::kWrite,0,1)};
  second.resources={Use(11,1,scene::Access::kRead,1,1)};
  Require(graph.Append(first)==scene::Admission::kAccepted && graph.Append(second)==scene::Admission::kAccepted,
      "frame graph admission failed");
  auto published=graph.Seal();
  Require(published && graph.statistics().queued==2 && graph.statistics().encoded==0,
      "sealing a frame graph executed or lost its work");
  auto third=MakePass(3);third.predecessors={2};
  Require(graph.Append(third)==scene::Admission::kAccepted,"sealed predecessor lost its occurrence receipt");
  Encoder encoder;
  auto a=published->Drain(encoder,scene::Boundary::kSubmission);
  Require(a.encoded==2 && graph.statistics().encoded==2,"actual sealed execution was not reported");
  auto b=graph.Drain(encoder,scene::Boundary::kPresent);
  Require(b.encoded==1 && encoder.encoded==std::vector<uint64_t>{1,2,3},"sealed graph changed exact execution order");
  a.retirement->Complete(true);b.retirement->Complete(true);
  a.retirement.reset();b.retirement.reset();graph.Collect();
  Require(graph.statistics().encoded==3 && graph.statistics().retained==0,
      "completed sealed frame receipts leaked or were counted twice");
  std::cout << "scene_graph_publication=passed no_fake_encoding=true ordered_predecessors=true retirement=true\n";
}

void CompactRetirementKeepsGpuButReleasesCpu() {
  struct CompactEncoder : scene::PassEncoder {
    std::shared_ptr<const void> gpu;
    uint64_t fail=0;
    scene::EncodeResult Encode(const scene::Pass& pass) noexcept override {
      const auto cpu=std::static_pointer_cast<const Values>(pass.payload);
      Require(cpu->bytes==std::vector<uint8_t>{11,22,33},"CPU source retired before encoding");
      return pass.occurrence==fail?scene::EncodeResult::kFailedAfterEncoding:scene::EncodeResult::kEncoded;
    }
    std::shared_ptr<const void> RetirementPayload() const noexcept override {return gpu;}
  };
  for (bool partial:{false,true}) {
    scene::PassGraph graph;
    auto cpu=std::make_shared<const Values>();
    auto gpu=std::make_shared<const int>(73);
    std::weak_ptr<const Values> cpu_lifetime=cpu;
    std::weak_ptr<const int> gpu_lifetime=gpu;
    auto pass=MakePass(1);pass.payload=cpu;pass.resources={Use(17,1,scene::Access::kRead,0,0,cpu)};
    Require(graph.Append(pass)==scene::Admission::kAccepted,"compact fixture admission failed");
    pass={};cpu.reset();
    CompactEncoder encoder;encoder.gpu=gpu;encoder.fail=partial?1:0;gpu.reset();
    auto result=graph.Drain(encoder,scene::Boundary::kSubmission);encoder.gpu.reset();
    Require(result.retirement && result.retirement->pass_count()==1,"compact GPU receipt was lost");
    Require(cpu_lifetime.expired(),"consumed CPU source remained charged until GPU completion");
    Require(!gpu_lifetime.expired(),"compact GPU inputs retired before actual completion");
    Require(result.status==(partial?scene::DrainResult::Status::kFailedAfterEncoding:scene::DrainResult::Status::kDrained),
        "compaction hid an encoding failure");
    result.retirement->Complete(!partial);result.retirement.reset();graph.Collect();
    Require(gpu_lifetime.expired(),"completed compact GPU retirement leaked");
  }
  std::cout << "scene_compact_retirement=passed cpu_after_encoding=true gpu_after_completion=true partial_failure=true\n";
}

void CompletionFromGpuThreadAndDuplicateOccurrences() {
  scene::PassGraph graph;
  auto pass = MakePass(1);
  Require(graph.Append(pass) == scene::Admission::kAccepted, "first occurrence rejected");
  Require(graph.Append(pass) == scene::Admission::kOccurrence, "duplicate pending occurrence admitted");
  Encoder encoder;
  auto result = graph.Drain(encoder, scene::Boundary::kSubmission);
  Require(graph.Append(pass) == scene::Admission::kOccurrence, "duplicate encoded occurrence admitted");
  std::thread completion([retirement = result.retirement] { retirement->Complete(); });
  completion.join();
  result.retirement.reset();
  graph.Collect();
  Require(graph.statistics().retained == 0, "GPU-thread completion did not retire storage");
  Require(graph.Append(pass) == scene::Admission::kOccurrence, "completed occurrence executed again");
}

scene::Packet ScenePacket() {
  scene::Packet packet;
  packet.occurrence = 1;
  packet.count = 3;
  packet.vertex_shader = 1;
  packet.pixel_shader = 2;
  packet.context.kind = scene::GeometryKind::kRigid;
  packet.context.world_valid = packet.context.camera_valid = 1;
  packet.context.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  packet.context.projection = packet.context.inverse_view = packet.context.world;
  packet.context.instance_occurrence = 4;
  packet.context.owner_identity = packet.context.owner_generation = 7;
  packet.context.owner = 41;
  packet.context.command = 43;
  packet.context.command_generation = 47;
  packet.context.producer_occurrence = 53;
  packet.context.identity_valid = 1;
  packet.context.producer_generation = 11;
  packet.context.arena_generation = 13;
  packet.context.command_execution = 17;
  packet.origin.scope = 19;
  packet.origin.retail_phase = 31;
  packet.origin.source = rex::graphics::gta4_native::GpuPassOriginSource::kVerifiedBoth;
  packet.primary_gbuffer = true;
  auto budget = std::make_shared<scene::Budget>(65536);
  const std::array<uint8_t, 4> bytes{1, 2, 3, 4};
  packet.vertex_constants = scene::CopyBytes(budget, bytes);
  packet.pixel_constants = packet.shared_constants = packet.vertex_constants;
  auto resource = std::make_shared<scene::ResourceVersion>();
  resource->identity.owned_version = 23;
  resource->identity.host_version = 29;
  packet.streams.front().resource = resource;
  packet.streams.front().stride = 16;
  packet.colors.front().storage = resource;
  packet.colors.front().before_serial = 0;
  packet.colors.front().after_serial = 31;
  return packet;
}

void IndexedPublicationKeepsExactEquality() {
  scene::ScenePublication publication;
  auto packet=ScenePacket();
  const auto first=publication.Publish(packet);
  Require(bool(first),"indexed baseline publication failed");
  // Neither field participates in the bucket fingerprint. Full equality must
  // distinguish both and must find the older value after the collision.
  packet.depth_bias[0]=1.0f;
  packet.textures[0].fetch[0]=7;
  const auto changed=publication.Publish(packet);
  Require(bool(changed) && first.item->material!=changed.item->material,
      "colliding material records lost depth bias or sampler fetch state");
  Require(scene::RecordHash(first.item->material->data)==scene::RecordHash(changed.item->material->data),
      "collision fixture no longer tests equality after fingerprint selection");
  packet.depth_bias[0]=0.0f;packet.textures[0].fetch[0]=0;
  const auto same=publication.Publish(packet);
  Require(same && same.item->material==first.item->material,"collision displaced a live material version");
  packet.context.world[1]=-0.0f;packet.viewport[0]=-0.0;
  const auto signed_zero=publication.Publish(packet);
  Require(signed_zero && signed_zero.item->instance==first.item->instance &&
      signed_zero.item->view==first.item->view,"equal signed zeros select different scene buckets");
  std::vector<std::shared_ptr<const scene::SceneItem>> retained;
  for (uint32_t pass=1;pass<=512;++pass) {
    packet.context.pass=pass;
    auto item=publication.Publish(packet);
    Require(bool(item),"indexed material working set exhausted its metadata quota");
    retained.push_back(std::move(item.item));
  }
  packet.context.pass=0;
  const auto revisited=publication.Publish(packet);
  Require(revisited && revisited.item->material==first.item->material,
      "indexed material lookup failed after a large live working set");
  std::cout << "scene_indexed_records=passed live_materials=512 collision_equality=true signed_zero=true\n";
}

void SemanticPublicationAndVersionSharing() {
  scene::ScenePublication publication;
  auto packet = ScenePacket();
  auto first = publication.Publish(packet);
  Require(bool(first), "complete scene item rejected");
  packet.occurrence = 2;
  packet.colors.front().before_serial = 31;
  packet.colors.front().after_serial = 37;
  auto second = publication.Publish(packet);
  Require(bool(second), "second scene item rejected");
  Require(first.item->instance == second.item->instance &&
          first.item->geometry == second.item->geometry &&
          first.item->material == second.item->material && first.item->view == second.item->view,
          "unchanged semantic versions were copied per draw");
  Require(first.item->colors.front().after_serial == 31 &&
          second.item->colors.front().after_serial == 37,
          "sharing a view erased ordered attachment content versions");
  Require(first.item->view->data.classification.role == scene::ViewRole::kMain,
          "explicit primary scene association was lost");
  Require(first.item->instance->data.owner_identity == 7 &&
          first.item->instance->data.history_identity == 0,
          "entity lifetime was used as an unproved temporal mesh key");
  const auto original_world = first.item->instance->data.world;
  packet.context.world.fill(0);
  packet.context.owner_generation = packet.context.owner_identity = 41;
  packet.context.instance_occurrence = 43;
  packet.occurrence = 3;
  auto third = publication.Publish(packet);
  Require(bool(third) && third.item->instance != first.item->instance,
          "source owner reuse replaced the old instance");
  Require(first.item->instance->data.world == original_world,
          "published world transform referred to reused source storage");
  auto weak_geometry = std::weak_ptr(first.item->geometry);
  auto weak_material = std::weak_ptr(first.item->material);
  first = {};
  second = {};
  third = {};
  Require(weak_geometry.expired() && weak_material.expired(), "intern cache pinned unused assets");
  Require(publication.retained_bytes() == 0, "scene metadata budget leaked after all consumers");
}

void ViewClassificationDoesNotGuess() {
  using Origin = rex::graphics::gta4_native::GpuPassOrigin;
  using Source = rex::graphics::gta4_native::GpuPassOriginSource;
  Origin origin;
  origin.source = Source::kVerifiedBoth;
  origin.scope = 1;
  origin.retail_phase = 31;
  Require(scene::ClassifyView(origin, {}).role == scene::ViewRole::kUnknown,
          "GBuffer phase alone identified the main camera");
  Require(scene::ClassifyView(origin, {.primary_composite = true}).role == scene::ViewRole::kMain,
          "current main association ignored");
  origin.retail_phase = 21;
  Require(scene::ClassifyView(origin, {}).role == scene::ViewRole::kShadow, "warp shadow misclassified");
  for (uint32_t phase : {17, 19, 20, 36}) {
    origin.retail_phase = phase;
    Require(scene::ClassifyView(origin, {}).role == scene::ViewRole::kReflection,
            "reflection view misclassified");
    Require(scene::ClassifyView(origin, {.primary_composite = true}).evidence == scene::ViewEvidence::kConflict,
            "conflicting main/reflection evidence accepted");
  }
  for (uint32_t phase : {2, 13, 24}) {
    origin.retail_phase = phase;
    Require(scene::ClassifyView(origin, {}).role == scene::ViewRole::kUi, "known UI phase misclassified");
  }
  origin.retail_phase = 23;
  Require(scene::ClassifyView(origin, {}).role == scene::ViewRole::kUnknown,
          "shared frontend/phone phase invented a view role");
  Require(scene::ClassifyView(origin, {.registered_offscreen = true}).role == scene::ViewRole::kOffscreen,
          "registered offscreen output ignored");
  origin.source = Source::kMismatch;
  Require(scene::ClassifyView(origin, {.primary_composite = true}).role == scene::ViewRole::kUnknown,
          "conflicting execution provenance admitted temporal main identity");
}

void SceneTaskSealRequiresActualClosure() {
  scene::ScenePublication publication;
  auto packet = ScenePacket();
  auto published = publication.Publish(packet);
  Require(bool(published), "seal fixture publication failed");
  std::array items{published.item};
  scene::SealEvidence cutoff;
  cutoff.last_occurrence = packet.occurrence;
  auto sealed = publication.Seal(items, cutoff);
  Require(sealed && sealed->evidence.kind == scene::SealKind::kExecutionCutoff,
          "executed occurrence cutoff unavailable");
  scene::SealEvidence completed;
  completed.kind = scene::SealKind::kCompletedTask;
  completed.last_occurrence = packet.occurrence;
  completed.task = published.item->epoch;
  completed.terminal_serial = 3;
  completed.executed_commands = 4;
  Require(!publication.Seal(items, completed), "Present/builder return sealed an open task");
  completed.producer_closed = completed.terminal_executed = true;
  Require(!publication.Seal(items, completed), "open nested consumer sealed task");
  completed.nested_scopes_closed = true;
  Require(bool(publication.Seal(items, completed)), "proved task closure rejected");
  completed.task.arena_generation = 47;
  Require(!publication.Seal(items, completed), "arena reuse sealed a different generation");
  packet.occurrence = 2;
  packet.context.command_execution = 53;
  auto other = publication.Publish(packet);
  std::array mixed{published.item, other.item};
  completed.task = published.item->epoch;
  completed.last_occurrence = 2;
  Require(!publication.Seal(mixed, completed), "one task closure sealed another consumer");
  cutoff.last_occurrence = 2;
  Require(bool(publication.Seal(mixed, cutoff)), "serialized mixed-task execution cutoff rejected");
  scene::ScenePublication exhausted(0);
  Require(exhausted.Publish(packet).failure == scene::PublicationFailure::kCapacity,
          "publication budget did not refuse before ownership transfer");
}

void OwnedDrawDependenciesAndDepthOnlyPublication() {
  scene::ScenePublication publication;
  auto packet = ScenePacket();
  const auto resource = [](uint64_t identity) {
    auto value = std::make_shared<scene::ResourceVersion>();
    value->identity.owned_version = identity;
    value->identity.host_version = 1;
    return value;
  };
  packet.streams.front().resource = resource(23);
  packet.default_vertex = packet.streams.front().resource;
  packet.indices = resource(31);
  packet.indexed = true;
  packet.textures.front().resource = resource(61);
  packet.fallbacks.front() = packet.textures.front().resource;
  packet.colors.front().storage = resource(67);
  packet.auxiliary_colors.front().storage = resource(71);
  packet.auxiliary_colors.front().after_serial = 31;
  packet.depth.storage = resource(73);
  packet.depth.after_serial = 31;
  packet.tone_lut = resource(79);
  auto published = publication.Publish(packet);
  Require(bool(published), "resource fixture publication failed");
  const auto locate = [](const scene::ResourceVersion& value, scene::ResourceUseRole role)
      -> std::optional<scene::StorageLocation> {
    scene::StorageLocation location;
    location.storage = {value.identity.owned_version, value.identity.host_version};
    if (role == scene::ResourceUseRole::kVertex || role == scene::ResourceUseRole::kIndex ||
        role == scene::ResourceUseRole::kShaderBuffer)
      location.range.aspects = uint8_t(scene::Aspect::kBuffer);
    if (role == scene::ResourceUseRole::kDepth)
      location.range.aspects = uint8_t(scene::Aspect::kDepth) | uint8_t(scene::Aspect::kStencil);
    return location;
  };
  auto dependencies = scene::BuildDependencies(*published.item, locate);
  Require(bool(dependencies), "complete resources rejected");
  std::vector<uint64_t> actual;
  for (const auto& use : dependencies.uses) actual.push_back(use.storage.allocation);
  std::ranges::sort(actual);
  Require(actual == std::vector<uint64_t>{23, 31, 61, 67, 71, 73, 79},
          "resource dependency list omitted a draw input or output");
  Require(!scene::BuildDependencies(*published.item, locate, 1), "dependency budget did not fail closed");
  auto unknown = scene::BuildDependencies(*published.item,
      [](const auto&, auto) -> std::optional<scene::StorageLocation> { return {}; });
  Require(unknown.failure == scene::DependencyFailure::kUnknownStorage && unknown.uses.empty(),
          "partial dependency list published on unknown storage");
  packet.occurrence = 2;
  packet.colors.front().storage = packet.textures.front().resource;
  auto feedback = publication.Publish(packet);
  auto alias = scene::BuildDependencies(*feedback.item, locate);
  Require(alias.failure == scene::DependencyFailure::kFeedback && alias.uses.empty(),
          "sampled/output alias was hidden by distinct semantic bindings");
  packet.occurrence = 3;
  packet.pixel_shader = 0;
  packet.pixel_constants.reset();
  packet.colors = {};
  auto depth_only = publication.Publish(packet);
  Require(bool(depth_only) && !depth_only.item->material->data.pixel_shader,
          "valid no-pixel-shader depth-only scene was rejected");
}

void PoseAndAmbiguousHistoryPublication() {
  scene::ScenePublication publication;
  auto packet = ScenePacket();
  packet.context.kind = scene::GeometryKind::kPosed;
  packet.context.pose_valid = 1;
  packet.context.pose_version = 59;
  packet.context.geometry = packet.context.pose_geometry = 61;
  packet.context.pose_register_first = 64;
  packet.context.pose_register_count = 3;
  Require(publication.Publish(packet).failure == scene::PublicationFailure::kIncomplete,
          "truncated evaluated palette was published");
  auto budget = std::make_shared<scene::Budget>(65536);
  std::vector<uint8_t> bank(4096, 7);
  packet.vertex_constants = scene::CopyBytes(budget, bank);
  auto pose = publication.Publish(packet);
  Require(bool(pose) && pose.item->pose->data.remapped_palette_valid &&
          pose.item->pose->data.version == 59 && pose.item->pose->data.register_count == 3,
          "validated per-geometry palette metadata was lost");
  bank.assign(4096, 0);
  packet.vertex_constants = scene::CopyBytes(budget, bank);
  Require(pose.item->pose->data.evaluated_vertex_constants->values.front() == 7,
          "resolved pose referenced reused guest/upload bytes");
  packet.occurrence = 2;
  packet.context.pose_geometry = 67;
  Require(publication.Publish(packet).failure == scene::PublicationFailure::kIncomplete,
          "one geometry's remapped palette was attributed to another geometry");
  packet.context.pose_geometry = packet.context.geometry;
  packet.context.identity_valid = 0;
  packet.history_identity = 71;
  auto ambiguous = publication.Publish(packet);
  Require(bool(ambiguous) && ambiguous.item->instance->data.history_identity == 0 &&
          ambiguous.item->instance->data.owner_identity == 0,
          "ambiguous provenance established persistent temporal identity");
}

void OutputVersionsArePlannedBeforePublication() {
  auto packet = ScenePacket();
  for (auto& color : packet.colors) color.storage = std::make_shared<scene::ResourceVersion>();
  packet.depth.storage = std::make_shared<scene::ResourceVersion>();
  for (auto& color : packet.auxiliary_colors) color.storage = std::make_shared<scene::ResourceVersion>();
  packet.colors[0].before_serial = 91;
  packet.colors[1].before_serial = 98;
  packet.colors[2].before_serial = 97;
  packet.depth.before_serial = 99;
  packet.auxiliary_colors[0].before_serial = 89;
  packet.auxiliary_colors[3].before_serial = 99;
  auto planned = scene::PlanOutputVersions(packet, 100, 5, true, 9);
  Require(planned && *planned == 105, "output serial plan lost or duplicated writes");
  Require(packet.colors[0].after_serial == 101 && packet.colors[2].after_serial == 102 &&
          packet.depth.after_serial == 103 && packet.auxiliary_colors[0].after_serial == 104 &&
          packet.auxiliary_colors[3].after_serial == 105,
          "color/depth/temporal output order differs from the reserved plan");
  Require(packet.colors[1].after_serial == 98, "read-only attachment was assigned a write version");
  scene::ScenePublication publication;
  auto published = publication.Publish(packet);
  Require(bool(published) && published.item->auxiliary_colors[0].after_serial == 104,
          "scene publication omitted the planned temporal write");
  for (auto& color : packet.colors) color.before_serial = color.after_serial;
  packet.depth.before_serial = packet.depth.after_serial;
  for (auto& color : packet.auxiliary_colors) color.before_serial = color.after_serial;
  packet.occurrence = 2;
  auto next = scene::PlanOutputVersions(packet, *planned, 0, false, 1);
  Require(next && *next == 106 && packet.auxiliary_colors[0].before_serial == 104 &&
          packet.auxiliary_colors[0].after_serial == 106,
          "temporal image reuse reset its predecessor serial");
  const auto previous_color = packet.colors[0].after_serial;
  const auto previous_depth = packet.depth.after_serial;
  const auto previous_auxiliary = packet.auxiliary_colors[0].after_serial;
  Require(!scene::PlanOutputVersions(packet, 18446744073709551614ull, 5, true, 9),
          "output serial overflow was admitted");
  Require(packet.colors[0].after_serial == previous_color && packet.depth.after_serial == previous_depth &&
          packet.auxiliary_colors[0].after_serial == previous_auxiliary,
          "a partial reservation failure changed the private packet");
  Require(!scene::PlanOutputVersions(packet, 0, 5, true, 9),
          "stale global cursor admitted an existing newer attachment");
  Require(published.item->colors[0].after_serial == 101,
          "later private planning changed the already published scene item");
}

void LateFailureFromRetiredDeviceDoesNotPoisonNewDevice() {
  scene::PassGraph graph;
  Encoder encoder;
  Require(graph.Append(MakePass(1)) == scene::Admission::kAccepted, "old device append failed");
  auto old = graph.Drain(encoder, scene::Boundary::kSubmission);
  graph.AbandonAfterDeviceLoss();
  Require(graph.Append(MakePass(2)) == scene::Admission::kAccepted, "new device append failed");
  old.retirement->Complete(false);
  graph.Collect();
  Require(!graph.failed(), "old device completion poisoned the replacement device");
  auto current = graph.Drain(encoder, scene::Boundary::kPresent);
  Complete(graph, current);
  old.retirement.reset();
  Require(graph.statistics().retained == 0, "old device failed submission retained resources forever");
}
}  // namespace

void CompletionLeasesAreImmutable() {
  auto budget=std::make_shared<scene::Budget>(128);
  auto first=budget->Acquire(96);auto second=budget->Acquire(32);
  Require(first && second && !budget->Acquire(1),"completion lease fixture did not fill its quota");
  auto observer=first;
  std::thread complete([first=std::move(first)] {});
  complete.join();
  Require(observer->bytes==96 && budget->live()==128 && !budget->Acquire(1),
      "Completion returned capacity still owned by another consumer");
  observer.reset();
  Require(budget->live()==32,"Last completion owner did not return its actual charge");
  auto reused=budget->Acquire(96);Require(bool(reused),"Freed completion storage was not reusable");
  second.reset();reused.reset();
  Require(budget->live()==0,"Immutable completion ownership leaked its quota");
}

void InstanceInputsDoNotDuplicateMaterials() {
  scene::ScenePublication publication;
  auto packet=ScenePacket();packet.temporal_variant=true;
  packet.previous_vertex=packet.vertex_constants;
  packet.previous_shared=packet.shared_constants;
  packet.temporal_parameters=packet.vertex_constants;
  const auto first=publication.Publish(packet);Require(bool(first),"Material/pose baseline");
  auto input_budget=std::make_shared<scene::Budget>(1048576);
  constexpr size_t count=256;
  std::vector<std::shared_ptr<const scene::SceneItem>> instances;
  for(size_t i=0;i<count;++i) {
    const std::array<uint8_t,4> current{uint8_t(i),2,3,4};
    const std::array<uint8_t,4> previous{4,3,2,uint8_t(i)};
    packet.vertex_constants=scene::CopyBytes(input_budget,current);
    packet.previous_vertex=scene::CopyBytes(input_budget,previous);
    packet.previous_shared=packet.previous_vertex;
    packet.temporal_parameters=packet.vertex_constants;
    auto result=publication.Publish(packet);Require(bool(result),"Instance inputs publication");
    Require(result.item->material==first.item->material,
        "Per-instance vertex/temporal inputs duplicated the shared material record");
    Require(result.item->pose!=first.item->pose &&
        result.item->pose->data.evaluated_vertex_constants==packet.vertex_constants &&
        result.item->pose->data.previous_vertex==packet.previous_vertex &&
        result.item->pose->data.previous_shared==packet.previous_shared &&
        result.item->pose->data.temporal_parameters==packet.temporal_parameters,
        "Shared material lost its independent owned pose inputs");
    instances.push_back(std::move(result.item));
  }
  const std::array<uint8_t,4> changed_color{8,6,4,2};
  packet.pixel_constants=scene::CopyBytes(input_budget,changed_color);
  auto changed=publication.Publish(packet);
  Require(changed && changed.item->material!=first.item->material &&
      changed.item->pose==instances.back()->pose,
      "Evaluated pixel material parameters were incorrectly merged into pose identity");
  Require(first.item->pose->data.evaluated_vertex_constants->values==std::vector<uint8_t>({1,2,3,4}),
      "Later source updates replaced the first instance's owned vertex bank");
  std::printf("scene_material_pose_identity=passed instances=%zu shared_materials=1 independent_pose=true pixel_parameters_preserved=true\n",count);
}

void CollectionTracksCompletionProgress() {
  constexpr size_t batches = 32, passes_per_batch = 4, idle_polls = 2048;
  scene::PassGraph graph({batches * passes_per_batch, 4, 4});
  std::vector<std::shared_ptr<scene::PassGraph>> children;
  std::vector<scene::DrainResult> receipts;
  uint64_t occurrence = 0;
  for (size_t batch = 0; batch < batches; ++batch) {
    for (size_t pass = 0; pass < passes_per_batch; ++pass)
      Require(graph.Append(MakePass(++occurrence)) == scene::Admission::kAccepted,
              "completion progress fixture admission");
    children.push_back(graph.Seal());
    Require(bool(children.back()), "completion progress fixture sealing");
  }
  const auto pending = graph.statistics();
  for (size_t i = 0; i < idle_polls; ++i) graph.Collect();
  Require(graph.statistics().collection_passes == pending.collection_passes,
          "idle collection rescanned sealed scenes without completion progress");
  Encoder encoder;
  for (const auto& child : children) {
    receipts.push_back(child->Drain(encoder, scene::Boundary::kSubmission));
    Require(receipts.back().status == scene::DrainResult::Status::kDrained,
            "completion progress fixture drain");
  }
  const auto encoded = graph.statistics();
  for (size_t i = 0; i < idle_polls; ++i) graph.Collect();
  Require(graph.statistics().collection_passes == encoded.collection_passes,
          "in-flight ownership was rescanned before any GPU completion");
  Require(graph.statistics().retained == batches * passes_per_batch,
          "idle collection revoked in-flight resource ownership");
  std::thread gpu([&] {
    for (auto& result : receipts) Require(result.retirement->Complete(), "GPU completion event");
  });
  gpu.join();
  // A child observing progress must not consume the notification for its parent.
  children.front()->Collect();
  receipts.clear();
  graph.Collect();
  Require(graph.statistics().retained == 0 && graph.statistics().queued == 0 &&
          graph.statistics().encoded == batches * passes_per_batch,
          "completion-driven collection lost progress or counted work twice");
  Require(graph.statistics().collection_passes > encoded.collection_passes,
          "completed submissions did not trigger reclamation");
  const auto reclaimed = graph.statistics();
  for (size_t i = 0; i < idle_polls; ++i) graph.Collect();
  Require(graph.statistics().collection_passes == reclaimed.collection_passes,
          "completed empty scene repeatedly walked its lifetime graph");
  std::printf("scene_completion_progress=passed batches=%zu idle_polls=%zu scans=%llu skipped=%llu gpu_thread=true child_before_parent=true\n",
      batches, idle_polls,
      static_cast<unsigned long long>(graph.statistics().collection_passes),
      static_cast<unsigned long long>(graph.statistics().collection_skips));
}

void CollectionPropagatesNonCompletionChanges() {
  // Withdrawal can empty a sealed child without a GPU completion event.
  scene::PassGraph parent;
  Require(parent.Append(MakePass(1)) == scene::Admission::kAccepted, "withdrawal event admission");
  auto child = parent.Seal();
  parent.Collect();
  auto withdrawn = child->WithdrawLast(1);
  Require(bool(withdrawn), "sealed child withdrawal");
  parent.Collect();
  Require(parent.statistics().queued == 0 && parent.statistics().retained == 1,
          "withdrawal event invalidated external source ownership");
  withdrawn.reset();
  Require(parent.statistics().retained == 0, "withdrawn source capacity did not return");

  // Partial encoding failure must reach the parent before the GPU completes.
  Require(parent.Append(MakePass(2)) == scene::Admission::kAccepted, "failure event admission");
  child = parent.Seal();
  parent.Collect();
  Encoder encoder; encoder.fail = 2;
  auto failed = child->Drain(encoder, scene::Boundary::kSubmission);
  Require(failed.status == scene::DrainResult::Status::kFailedAfterEncoding,
          "partial encoding fixture did not fail");
  parent.Collect();
  Require(parent.failed(), "parent hid a child encoding failure until GPU completion");
  parent.AbandonAfterDeviceLoss();
  Require(parent.Append(MakePass(3)) == scene::Admission::kAccepted,
          "device reset did not permit new work");
  Require(failed.retirement->Complete(false), "failed old-device completion");
  failed.retirement.reset(); parent.Collect();
  Require(!parent.failed(), "old-device failure poisoned replacement device after progress");
  encoder.fail = 0;
  auto result = parent.Drain(encoder, scene::Boundary::kPresent);
  Complete(parent, result);
  Require(parent.statistics().retained == 0, "failure/reset progress leaked a resource receipt");
  std::puts("scene_collection_mutations=passed withdrawal=true early_failure=true reset=true old_device_isolated=true");
}

void VersionIndexDoesNotOwnAdmission() {
  struct Value { uint64_t generation; };
  struct CollidingHash { size_t operator()(uint64_t) const noexcept { return 0; } };
  scene::WeakIndex<uint64_t,Value,CollidingHash> index(2);
  auto a=std::make_shared<const Value>(Value{1});
  auto b=std::make_shared<const Value>(Value{2});
  auto c=std::make_shared<const Value>(Value{3});
  index.Remember(1,a); index.Remember(2,b);
  Require(index.Find(1)==a,"version index lookup hash collision");
  index.Remember(3,c);
  Require(index.size()==2 && index.Find(1)==a && !index.Find(2) && index.Find(3)==c,
          "version index did not evict only its cold lookup entry");
  Require(b->generation==2,"lookup eviction revoked an externally owned version");
  std::weak_ptr<const Value> weak=b; b.reset();
  Require(weak.expired(),"weak lookup unexpectedly owned a retired version");
  index.Clear();
  Require(index.size()==0 && a->generation==1 && c->generation==3,
          "index reset mutated still-owned versions");
  index.Remember(1,a); a.reset(); index.CollectExpired();
  Require(index.size()==0,"expired lookup maintenance retained dead metadata");
  scene::WeakIndex<uint64_t,Value,CollidingHash> disabled(0);
  disabled.Remember(3,c);
  Require(disabled.size()==0 && !disabled.Find(3) && c->generation==3,
          "a disabled memoization table invalidated owned source data");
  std::puts("scene_weak_index=passed bounded_lru=true full_key_collision=true external_ownership=true no_admission_gate=true");
}

int main() {
  VersionIndexDoesNotOwnAdmission();
  CollectionTracksCompletionProgress();
  CollectionPropagatesNonCompletionChanges();
  InstanceInputsDoNotDuplicateMaterials();
  CompletionLeasesAreImmutable();
  PublicationOwnsSourceAndInFlightVersions();
  AliasVersionsAndAddressReuse();
  MainDepthAndSampledDepthStayDistinct();
  DepthStencilAspectsUsePhysicalStorage();
  ReorderOnlyIndependentValidatedPasses();
  MixedFamiliesAndCompatibilityBoundary();
  AdmissionFailureAndHeldRetirement();
  RejectedEncodeAndPartialFailureAreDifferent();
  SubresourcesFeedbackAndPredecessors();
  CompletionFromGpuThreadAndDuplicateOccurrences();
  CompactRetirementKeepsGpuButReleasesCpu();
  SealedGraphNeedsActualConsumption();
  SemanticPublicationAndVersionSharing();
  IndexedPublicationKeepsExactEquality();
  ViewClassificationDoesNotGuess();
  SceneTaskSealRequiresActualClosure();
  OwnedDrawDependenciesAndDepthOnlyPublication();
  PoseAndAmbiguousHistoryPublication();
  OutputVersionsArePlannedBeforePublication();
  LateFailureFromRetiredDeviceDoesNotPoisonNewDevice();
  std::cout << "scene pass graph ownership, scheduling, and retirement checks passed\n";
}
