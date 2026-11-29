#include "scene_retirement.h"
#include "scene_encoder.h"
#include <algorithm>
#include <cassert>
#include <utility>

namespace rex::graphics::gta4_metal {
using RetirementBudget = gta4_native::scene::Budget;
static_assert(SceneRetirement::kLateObjectCapacity >=
    2 + 6 + std::tuple_size_v<decltype(SceneInputBindings::vertices)> + 1,
    "Completion slots must cover every late program and uploaded stream");

SceneRetirement::SceneRetirement(std::shared_ptr<const RetirementBudget::Lease> charge,
    id<MTLCommandBuffer> commands) : charge_(std::move(charge)), commands_(commands),
      slot_bytes_(std::make_shared<std::atomic<size_t>>(0)) {}
SceneRetirement::Statistics SceneRetirement::statistics() const noexcept {
  std::lock_guard lock(mutex_);
  auto result = statistics_;
  result.metadata_bytes = charge_->bytes + table_.capacity * sizeof(Pin) + slot_bytes_->load();
  return result;
}
std::shared_ptr<SceneRetirement> SceneRetirement::Create(
    const std::shared_ptr<RetirementBudget>& budget, id<MTLCommandBuffer> commands) {
  if (!budget || !commands || commands.status >= MTLCommandBufferStatusCommitted) return {};
  auto charge = budget->Acquire(sizeof(SceneRetirement) + sizeof(std::atomic<size_t>));
  if (!charge) return {};
  return std::shared_ptr<SceneRetirement>(new SceneRetirement(std::move(charge), commands));
}
SceneRetirement::~SceneRetirement() {
  // Avoid a recursive destructor chain for a submission containing many draws.
  for (; slots_;) {
    auto previous = std::move(slots_);
    slots_ = std::move(previous->next);
  }
}
bool SceneRetirement::Matches(id<MTLCommandBuffer> commands,
    const std::shared_ptr<RetirementBudget>& budget) const noexcept {
  return commands && commands_ == commands && charge_->owner == budget &&
      commands.status < MTLCommandBufferStatusCommitted;
}
size_t SceneRetirement::Hash(const void* address, PinKind kind) noexcept {
  const auto key = reinterpret_cast<uintptr_t>(address);
  return (key >> 4) ^ (key >> 17) ^ (size_t(kind) << 1);
}
bool SceneRetirement::Contains(const void* key, PinKind kind) const noexcept {
  if (kind == PinKind::kObject) {
    for (auto* entry = late_objects_[Hash(key,kind) & (late_objects_.size() - 1)]; entry; entry = entry->next)
      if ((__bridge const void*)entry->value == key) return true;
  }
  if (!table_.capacity) return false;
  size_t index = Hash(key,kind) & (table_.capacity - 1);
  for (;;) {
    const auto& current = table_.entries[index];
    if (current.kind == PinKind::kEmpty) return false;
    if (current.kind == kind && current.key == key) return true;
    index = (index + 1) & (table_.capacity - 1);
  }
}
void SceneRetirement::Insert(Table& table, Pin pin) noexcept {
  size_t index = Hash(pin.key,pin.kind) & (table.capacity - 1);
  for (; table.entries[index].kind != PinKind::kEmpty;)
    index = (index + 1) & (table.capacity - 1);
  table.entries[index] = std::move(pin);
}
SceneRetirement::Admission::Admission(std::shared_ptr<SceneRetirement> owner)
    : owner_(std::move(owner)) {}
SceneRetirement::Admission::~Admission() {
  if (exclusive_) owner_->admission_open_ = false;
}
bool SceneRetirement::Admission::Reuse(const void* key, PinKind kind) {
  if (owner_->Contains(key,kind) || std::any_of(pins_.begin(), pins_.begin() + count_,
      [&](const auto& previous) { return previous.kind == kind && previous.key == key; })) {
    ++reuses_;return true;
  }
  return false;
}
bool SceneRetirement::Admission::AddObject(__unsafe_unretained id object) {
  if (!object) return true;
  const void* key = (__bridge const void*)object;
  if (Reuse(key,PinKind::kObject)) return true;
  if (count_ == kMaximumPins) return false;
  // The validated record owns the input during lookup. Retain only a new
  // physical owner, not every cache hit encountered by every admitted draw.
  pins_.push_back({key,PinKind::kObject,{},object});++count_;return true;
}
template<class T> bool SceneRetirement::Admission::AddOwner(
    const std::shared_ptr<const T>& value, PinKind kind) {
  if (!value || Reuse(value.get(),kind)) return true;
  if (count_ == kMaximumPins) return false;
  pins_.push_back({value.get(),kind,value,nil});++count_;return true;
}
bool SceneRetirement::Admission::Prepare(const SceneDrawRecord& record) {
  std::unique_lock<std::mutex> lock;
  if (owner_) lock = std::unique_lock(owner_->mutex_);
  if (!owner_ || prepared_ || exclusive_ || owner_->admission_open_ || record.retirement ||
      !record.item || !record.item->geometry || !record.item->material || !record.item->view ||
      record.inputs.resource_count > record.inputs.resources.size()) return false;
  // This transaction lives on the serialized admission owner. A second staged
  // append cannot invalidate the first append's preallocated table capacity.
  owner_->admission_open_ = exclusive_ = true;
  target_ = &record;
  const auto object = [&](__unsafe_unretained id value) { return AddObject(value); };
  const auto root = [&](const std::shared_ptr<const SceneStorage>& value) {
    return AddOwner(value,PinKind::kRoot);
  };
  const auto resource = [&](const std::shared_ptr<const scene::ResourceVersion>& value) {
    if (!value) return true;
    if (const auto* buffer = dynamic_cast<const SceneBuffer*>(value.get()))
      return root(buffer->allocation) && object(buffer->buffer);
    if (const auto* texture = dynamic_cast<const SceneTexture*>(value.get())) {
      return root(texture->allocation) && object(texture->image) && object(texture->storage) &&
          object(texture->sampler) && AddOwner(texture->owned_input,PinKind::kInput);
    }
    // Unknown native owners retain their original contract, never an unsafe
    // assumption that only a Metal object was needed.
    return AddOwner(value,PinKind::kInput);
  };
  const auto& item = *record.item;
  for (const auto& stream : item.geometry->data.streams) if (!resource(stream.resource)) return false;
  if (!resource(item.geometry->data.indices) || !resource(item.geometry->data.default_vertex)) return false;
  for (const auto& texture : item.material->data.textures) if (!resource(texture.resource)) return false;
  for (const auto& texture : item.material->data.fallbacks) if (!resource(texture)) return false;
  if (!resource(item.material->data.tone_lut)) return false;
  for (const auto& attachment : item.colors) if (!resource(attachment.storage)) return false;
  for (const auto& attachment : item.auxiliary_colors) if (!resource(attachment.storage)) return false;
  if (!resource(item.depth.storage)) return false;
  for (const auto& buffer : item.storage_buffers) if (!resource(buffer.storage)) return false;
  for (__unsafe_unretained id buffer : record.inputs.vertices) if (!object(buffer)) return false;
  for (size_t i = 0; i < record.inputs.resource_count; ++i)
    if (!object(record.inputs.resources[i])) return false;
  for (__unsafe_unretained id buffer : record.inputs.storage_writes) if (!object(buffer)) return false;
  if (!object(record.inputs.defaults) || !object(record.inputs.indices) ||
      !object(record.realization.visibility)) return false;

  auto slot_charge = owner_->charge_->owner->Acquire(sizeof(Slot));
  if (!slot_charge) return false;
  slot_ = std::make_unique<Slot>();
  slot_->charge = std::move(slot_charge);
  slot_->occurrence = item.occurrence;
  slot_->owner = owner_.get();
  if (count_ > SIZE_MAX - owner_->statistics_.unique_owners) return false;
  const size_t needed = count_ + owner_->statistics_.unique_owners;
  if (needed > owner_->table_.capacity / 2) {
    size_t capacity = std::max(size_t(16), owner_->table_.capacity);
    for (; needed > capacity / 2;) {
      if (capacity > SIZE_MAX / 2) return false;
      capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(Pin)) return false;
    replacement_.charge = owner_->charge_->owner->Acquire(capacity * sizeof(Pin));
    if (!replacement_.charge) return false;
    replacement_.entries = std::make_unique<Pin[]>(capacity);
    replacement_.capacity = capacity;
    for (size_t i = 0; i < owner_->table_.capacity; ++i) {
      const auto& previous = owner_->table_.entries[i];
      if (previous.kind != PinKind::kEmpty) Insert(replacement_, previous);
    }
  }
  prepared_ = true;
  return true;
}
void SceneRetirement::Admission::Commit(SceneDrawRecord& record) noexcept {
  assert(prepared_ && exclusive_ && target_ == &record && !record.retirement);
  std::lock_guard lock(owner_->mutex_);
  if (replacement_.capacity) std::swap(owner_->table_, replacement_);
  for (size_t i = 0; i < count_; ++i) Insert(owner_->table_, std::move(pins_[i]));
  owner_->statistics_.unique_owners += count_;
  owner_->statistics_.owner_reuses += reuses_;
  ++owner_->statistics_.draws;
  slot_->accounted_bytes = owner_->slot_bytes_;
  slot_->accounted_bytes->fetch_add(sizeof(Slot));
  record.retirement = owner_;
  record.retirement_slot = std::move(slot_);
  owner_->admission_open_ = exclusive_ = prepared_ = false;
}
bool SceneRetirement::CanPrepare(const SceneDrawRecord& record) const noexcept {
  return record.retirement.get() == this && record.retirement_slot && record.item &&
      record.retirement_slot->owner == this && !record.retirement_prepared &&
      record.retirement_slot->occurrence == record.item->occurrence;
}
bool SceneRetirement::StorePrepared(const SceneDrawRecord& record,
    const PreparedSceneDraw& draw) noexcept {
  std::lock_guard lock(mutex_);
  if (!CanPrepare(record) || !draw.program || !draw.depth_state ||
      draw.inputs.get() != &record.inputs || draw.resource_count > draw.resources.size()) return false;
  // PreparedSceneDraw owns these values through this call. Probe borrowed
  // identities first; only newly inserted completion cells add strong owners.
  std::array<const void*, kLateObjectCapacity> objects{};
  size_t count = 0;
  const auto retain = [&](__unsafe_unretained id value) {
    if (!value) return false;
    const void* key = (__bridge const void*)value;
    if (std::find(objects.begin(), objects.begin() + count, key) != objects.begin() + count) return true;
    if (count == objects.size()) return false;
    objects[count++] = key;
    return true;
  };
  if (!retain(draw.program) || !retain(draw.depth_state)) return false;
  // The shared validated input record cannot acquire different base resources
  // during preparation. Only the separate late-upload array needs new pins.
  for (size_t i = 0; i < draw.resource_count; ++i)
    if (!retain(draw.resources[i])) return false;
  for (size_t i = 0; i < draw.vertices.size(); ++i) {
    if (record.inputs.vertex_bytes[i]) { if (!retain(draw.vertices[i])) return false; }
    else if (draw.vertices[i] != record.inputs.vertices[i]) return false;
  }
  if (record.inputs.index_bytes) { if (!retain(draw.indices)) return false; }
  else if (draw.indices != record.inputs.indices) return false;
  // Only fixed pre-admitted cells are populated. No source-tree traversal,
  // hash sets, capacity growth, or second quota request occurs at consumption.
  auto slot = std::move(record.retirement_slot);
  size_t retained = 0;
  for (size_t i = 0; i < count; ++i) {
    const void* key = objects[i];
    if (Contains(key,PinKind::kObject)) { ++statistics_.late_object_reuses; continue; }
    auto& entry = slot->objects[retained++];
    entry.value = (__bridge id)key;
    const auto bucket = Hash(key,PinKind::kObject) & (late_objects_.size() - 1);
    entry.next = late_objects_[bucket];
    late_objects_[bucket] = &entry;
    ++statistics_.late_objects;
  }
  record.retirement_prepared = true;
  if (retained) {
    slot->next = std::move(slots_);
    slots_ = std::move(slot);
  } else {
    // The physical owners already have completion leases. Release the actual
    // unused preparation allocation, not just its accounting credit.
    ++statistics_.released_preparation_slots;
  }
  return true;
}
}  // namespace rex::graphics::gta4_metal
