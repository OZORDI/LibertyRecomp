#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>

namespace gta4::scene_identity {

// This registry describes title lifetimes and execution, not guest memory
// ownership. All published values are copied; no consumer dereferences owner,
// task, page, or command addresses. A missing observation never creates an ID.
struct Owner {
  uint32_t address = 0;
  uint64_t generation = 0;
  explicit operator bool() const { return address && generation; }
  bool operator==(const Owner&) const = default;
};

struct Selection {
  uint32_t scene = UINT32_MAX, bucket = UINT32_MAX, category = UINT32_MAX;
  uint32_t pass_mask = 0, filter = 0;
  bool operator==(const Selection&) const = default;
};

struct Producer {
  Owner owner{};
  Selection selection{};
  uint32_t function = 0, category = 0, mode = 0, fade = 0;
  uint64_t occurrence = 0;
  bool operator==(const Producer&) const = default;
};

// The fields and serial mask are from sub_821BA858/sub_821BA750 and
// sub_821BB2D0 in generated gta4_recomp.4.cpp. The terminal is a serial.
struct Task {
  uint32_t address = 0, page = 0, start = 0, terminal = 0;
  uint32_t phase = UINT32_MAX, ordinal = 0, state = 0;
};
struct Ticket {
  uint64_t generation = 0, page_epoch = 0, execution = 0;
  uint32_t address = 0, page = 0, arena = 0, start = 0, terminal = 0;
  explicit operator bool() const { return generation && execution; }
  bool operator==(const Ticket&) const = default;
};
struct Resolved {
  Producer producer{};
  uint64_t task_generation = 0, page_epoch = 0;
  uint64_t command_generation = 0, execution = 0;
  uint32_t command = 0, header = 0, vtable = 0, serial = 0;
  uint32_t phase = UINT32_MAX, ordinal = 0;
  explicit operator bool() const { return command_generation && execution; }
};
struct Completion {
  uint64_t task_generation = 0, page_epoch = 0, execution = 0;
  uint64_t commands = 0;
  uint32_t phase = UINT32_MAX, ordinal = 0, terminal = 0;
  bool operator==(const Completion&) const = default;
};
enum class Rejection : size_t {
  kOwnerCapacity, kCommandCapacity, kTaskCapacity, kPageCapacity,
  kAllocation, kLayout, kTask, kCommand, kHeader, kIncomplete, kCount
};
struct Statistics {
  uint64_t owners_created = 0, owners_destroyed = 0, commands_allocated = 0;
  uint64_t commands_finalized = 0, producer_joins = 0, execution_joins = 0;
  uint64_t tasks_closed = 0, tasks_completed = 0, completions_evicted = 0;
  std::array<uint64_t, size_t(Rejection::kCount)> rejected{};
  size_t owners = 0, commands = 0, tasks = 0, pages = 0;
};
struct Limits {
  size_t owners = 131072;
  // Python: two retail pages * (0xFA000 / 16-byte minimum DC alignment).
  size_t commands = 128000;
  size_t tasks = 512;
  size_t pages = 4;
  size_t completions = 512;
};

class Registry {
 public:
  static constexpr uint32_t kPageCapacity = 0xFA000;
  static constexpr uint32_t Serial(uint32_t header) { return (header >> 18) & 0x3FFF; }
  static constexpr uint32_t Size(uint32_t header) { return (header >> 3) & 0x7FF0; }
  explicit Registry(Limits limits = {}) : limits_(limits) {}

  // Called after the verified CEntity base constructor. A second constructor
  // at the same address is a new lifetime even if every guest byte is identical.
  Owner Construct(uint32_t address) {
    if (!address) return {};
    std::lock_guard lock(mutex_);
    owners_.erase(address);
    if (owners_.size() >= limits_.owners) return Reject<Owner>(Rejection::kOwnerCapacity);
    const uint64_t generation = Next();
    if (!generation) return {};
    try {
      owners_.emplace(address, generation);
      ++stats_.owners_created;
      return {address, generation};
    } catch (const std::bad_alloc&) { return Reject<Owner>(Rejection::kAllocation); }
  }
  // Called before the verified base destructor starts to tear down the owner.
  // Already-published command provenance retains its old lifetime value.
  void Destroy(uint32_t address) {
    std::lock_guard lock(mutex_);
    stats_.owners_destroyed += owners_.erase(address);
  }
  void DestroyRange(uint32_t address, uint64_t bytes) {
    if (!bytes) return;
    const uint64_t end = uint64_t(address) + bytes;
    if (end < address || end > uint64_t(UINT32_MAX) + 1) return;
    std::lock_guard lock(mutex_);
    auto it = owners_.lower_bound(address);
    while (it != owners_.end() && it->first < end) {
      it = owners_.erase(it); ++stats_.owners_destroyed;
    }
  }
  Owner FindOwner(uint32_t address) const {
    std::lock_guard lock(mutex_);
    const auto it = owners_.find(address);
    return it == owners_.end() ? Owner{} : Owner{address, it->second};
  }
  uint64_t Occurrence() {
    std::lock_guard lock(mutex_);
    return Next();
  }

  // Reset only the page selected for *new production* after sub_821BF990.
  // The other page and every copied Resolved/Completion value remain valid.
  uint64_t ResetPage(uint32_t page) {
    if (!ValidPage(page)) return 0;
    std::lock_guard lock(mutex_);
    InvalidateRange(page, kPageCapacity);
    for (auto& [address, task] : tasks_)
      if (task.value.page == page) task.invalid = true;
    return SetPageEpoch(page);
  }

  // Observe *every* allocator result, including unowned DCs. This prevents an
  // unsupported producer from reusing a formerly identified command address.
  uint64_t Allocate(uint32_t page, uint32_t address, uint32_t requested_size,
                    bool wrapped = false) {
    const uint64_t aligned = uint64_t(requested_size) + ((-uint64_t(requested_size)) & 15);
    if (!ValidPage(page) || !requested_size || !aligned || aligned > kPageCapacity ||
        address < page || uint64_t(address) + aligned > uint64_t(page) + kPageCapacity) {
      // An observed allocation we cannot describe may still have overwritten
      // the arena. Forget its old identities before rejecting the new work.
      if (ValidPage(page)) ResetPage(page);
      return RejectUnlocked<uint64_t>(Rejection::kLayout);
    }
    std::lock_guard lock(mutex_);
    if (wrapped) {
      InvalidateRange(page, kPageCapacity);
      for (auto& [key, task] : tasks_)
        if (task.value.page == page) task.invalid = true;
      if (!SetPageEpoch(page)) return 0;
    }
    const auto page_it = pages_.find(page);
    const uint64_t epoch = page_it == pages_.end() ? SetPageEpoch(page) : page_it->second;
    if (!epoch) return 0;
    InvalidateRange(address, uint32_t(aligned));
    if (commands_.size() >= limits_.commands)
      return Reject<uint64_t>(Rejection::kCommandCapacity);
    const uint64_t generation = Next();
    if (!generation) return 0;
    try {
      Command command{};
      command.address = address; command.size = uint32_t(aligned);
      command.page = page; command.page_epoch = epoch; command.generation = generation;
      commands_.emplace(address, command);
      ++stats_.commands_allocated;
      return generation;
    } catch (const std::bad_alloc&) { return Reject<uint64_t>(Rejection::kAllocation); }
  }

  uint64_t BeginTask(const Task& value) {
    std::lock_guard lock(mutex_);
    // A task-ring slot is reused only for a new task generation. An active old
    // ticket subsequently fails validation rather than joining the new task.
    tasks_.erase(value.address);
    if (!value.address || !ValidPage(value.page) || value.start >= kPageCapacity || value.state != 1)
      return Reject<uint64_t>(Rejection::kLayout);
    if (tasks_.size() >= limits_.tasks) return Reject<uint64_t>(Rejection::kTaskCapacity);
    const auto page = pages_.find(value.page);
    if (page == pages_.end()) return Reject<uint64_t>(Rejection::kTask);
    const uint64_t generation = Next();
    if (!generation) return 0;
    try {
      TaskState state{};
      state.value = value; state.generation = generation; state.page_epoch = page->second;
      tasks_.emplace(value.address, state);
      return generation;
    } catch (const std::bad_alloc&) { return Reject<uint64_t>(Rejection::kAllocation); }
  }
  bool CloseTask(const Task& value) {
    std::lock_guard lock(mutex_);
    const auto it = tasks_.find(value.address);
    if (it == tasks_.end() || !SameTask(it->second.value, value) ||
        it->second.invalid || it->second.closed || value.terminal > 0x3FFF)
      return Reject<bool>(Rejection::kTask);
    it->second.value.terminal = value.terminal;
    it->second.closed = true;
    ++stats_.tasks_closed;
    return true;
  }

  // Called after sub_82146790 has written the complete header. The owner and
  // selection are captured from producer scopes, never recovered from a matrix.
  bool Finalize(uint32_t address, uint32_t vtable, uint32_t header,
                uint32_t task_address, const Producer& producer) {
    std::lock_guard lock(mutex_);
    const auto command = commands_.find(address);
    const auto task = tasks_.find(task_address);
    if (command == commands_.end() || !vtable || command->second.finalized ||
        Size(header) != command->second.size || !Size(header))
      return Reject<bool>(Rejection::kHeader);
    if (task == tasks_.end() || task->second.invalid || task->second.completed ||
        task->second.value.page != command->second.page ||
        task->second.page_epoch != command->second.page_epoch ||
        address < uint64_t(command->second.page) + task->second.value.start)
      return Reject<bool>(Rejection::kTask);
    // The closing DC calls sub_821BA750 in its constructor, before finalization.
    // It is the only admissible append once the producer has closed this task.
    if (task->second.closed && Serial(header) != task->second.value.terminal)
      return Reject<bool>(Rejection::kTask);
    auto& result = command->second;
    result.finalized = true; result.vtable = vtable; result.header = header;
    result.task_generation = task->second.generation; result.task_address = task_address;
    result.producer = producer;
    ++task->second.commands;
    ++stats_.commands_finalized;
    if (producer.owner) ++stats_.producer_joins;
    return true;
  }

  Ticket Enter(const Task& value, uint32_t arena) {
    std::lock_guard lock(mutex_);
    const auto it = tasks_.find(value.address);
    if (it == tasks_.end() || !SameTask(it->second.value, value) || value.state != 3 ||
        !it->second.closed || it->second.invalid || it->second.completed ||
        value.terminal != it->second.value.terminal)
      return Reject<Ticket>(Rejection::kTask);
    const auto page = pages_.find(value.page);
    if (page == pages_.end() || page->second != it->second.page_epoch)
      return Reject<Ticket>(Rejection::kTask);
    const uint64_t occurrence = Next();
    if (!occurrence) return {};
    ++it->second.active;
    return {it->second.generation, it->second.page_epoch, occurrence,
            value.address, value.page, arena, value.start, value.terminal};
  }

  // sub_821BB2D0 advances arena+24 before invoking DC virtual+4. Therefore the
  // end cursor identifies its executing DC even through cached-list replay.
  Resolved Resolve(const Ticket& ticket, uint32_t cursor) {
    std::lock_guard lock(mutex_);
    const auto task = ValidTicket(ticket);
    if (task == tasks_.end()) return Reject<Resolved>(Rejection::kTask);
    const auto command = AtEnd(ticket, cursor);
    if (command == commands_.end()) return Reject<Resolved>(Rejection::kCommand);
    ++stats_.execution_joins;
    const auto& c = command->second;
    return {c.producer, c.task_generation, c.page_epoch, c.generation,
            ticket.execution, c.address, c.header, c.vtable, Serial(c.header),
            task->second.value.phase, task->second.value.ordinal};
  }

  // The native executor has already read these words to select this exact
  // callback. Validate its allocation and active task under the registry lock.
  Resolved ResolveCommand(const Ticket& ticket, uint32_t address, uint32_t header, uint32_t vtable) {
    std::lock_guard lock(mutex_);
    const auto task = ValidTicket(ticket);
    if (task == tasks_.end()) return Reject<Resolved>(Rejection::kTask);
    const auto command = commands_.find(address);
    if (command == commands_.end()) return Reject<Resolved>(Rejection::kCommand);
    const auto& c = command->second;
    if (!c.finalized || c.page != ticket.page || c.page_epoch != ticket.page_epoch ||
        c.task_generation != ticket.generation || c.header != header || c.vtable != vtable)
      return Reject<Resolved>(Rejection::kHeader);
    ++stats_.execution_joins;
    return {c.producer, c.task_generation, c.page_epoch, c.generation, ticket.execution,
            c.address, c.header, c.vtable, Serial(header), task->second.value.phase,
            task->second.value.ordinal};
  }

  // Producer closure, successful terminal execution, and closure of all nested
  // consumers are required. Present and phase-builder return are not inputs.
  std::optional<Completion> Leave(const Ticket& ticket, bool terminal_reached,
                                  uint32_t cursor) {
    std::lock_guard lock(mutex_);
    const auto task = ValidTicket(ticket);
    if (task == tasks_.end()) return Reject<std::optional<Completion>>(Rejection::kTask);
    auto& state = task->second;
    --state.active;
    const auto last = AtEnd(ticket, cursor);
    const auto executed_commands = CountExecuted(ticket, cursor);
    const bool complete = terminal_reached && last != commands_.end() &&
        Serial(last->second.header) == state.value.terminal && executed_commands.has_value();
    state.terminal_seen = state.terminal_seen || complete;
    if (!complete) { ++stats_.rejected[size_t(Rejection::kIncomplete)]; state.invalid = true; }
    if (state.active || state.invalid || !state.terminal_seen) return {};
    state.completed = true;
    Completion completion{state.generation, state.page_epoch, ticket.execution,
                          *executed_commands, state.value.phase, state.value.ordinal,
                          state.value.terminal};
    ++stats_.tasks_completed;
    // This bounded queue is an inspection history, not a queue of render work.
    // The caller receives the completion synchronously even if history is full.
    if (limits_.completions) {
      try {
        if (completed_.size() == limits_.completions) {
          completed_.pop_front(); ++stats_.completions_evicted;
        }
        completed_.push_back(completion);
      } catch (const std::bad_alloc&) { ++stats_.rejected[size_t(Rejection::kAllocation)]; }
    }
    return completion;
  }
  std::optional<Completion> PopCompletion() {
    std::lock_guard lock(mutex_);
    if (completed_.empty()) return {};
    const Completion result = completed_.front(); completed_.pop_front(); return result;
  }
  Statistics statistics() const {
    std::lock_guard lock(mutex_);
    auto result = stats_;
    result.owners = owners_.size(); result.commands = commands_.size();
    result.tasks = tasks_.size(); result.pages = pages_.size();
    return result;
  }

 private:
  struct Command {
    Producer producer{};
    uint64_t generation = 0, page_epoch = 0, task_generation = 0;
    uint32_t address = 0, page = 0, size = 0, header = 0, vtable = 0, task_address = 0;
    bool finalized = false;
  };
  struct TaskState {
    Task value{};
    uint64_t generation = 0, page_epoch = 0, commands = 0;
    size_t active = 0;
    bool closed = false, completed = false, invalid = false, terminal_seen = false;
  };
  using TaskMap = std::unordered_map<uint32_t, TaskState>;
  using CommandMap = std::map<uint32_t, Command>;
  static bool ValidPage(uint32_t page) {
    return page && uint64_t(page) + kPageCapacity <= uint64_t(UINT32_MAX) + 1;
  }
  static bool SameTask(const Task& left, const Task& right) {
    return left.address == right.address && left.page == right.page &&
        left.start == right.start && left.phase == right.phase && left.ordinal == right.ordinal;
  }
  uint64_t Next() {
    if (next_ == UINT64_MAX) return 0;
    return next_++;
  }
  template <class T> T Reject(Rejection reason) {
    ++stats_.rejected[size_t(reason)]; return {};
  }
  template <class T> T RejectUnlocked(Rejection reason) {
    std::lock_guard lock(mutex_); return Reject<T>(reason);
  }
  uint64_t SetPageEpoch(uint32_t page) {
    if (!pages_.contains(page) && pages_.size() >= limits_.pages)
      return Reject<uint64_t>(Rejection::kPageCapacity);
    const uint64_t epoch = Next();
    if (!epoch) return 0;
    try { pages_[page] = epoch; return epoch; }
    catch (const std::bad_alloc&) { return Reject<uint64_t>(Rejection::kAllocation); }
  }
  void InvalidateRange(uint32_t begin, uint32_t size) {
    auto it = commands_.lower_bound(begin);
    if (it != commands_.begin()) {
      const auto previous = std::prev(it);
      if (uint64_t(previous->second.address) + previous->second.size > begin) it = previous;
    }
    const uint64_t end = uint64_t(begin) + size;
    while (it != commands_.end() && it->first < end) {
      const auto task = tasks_.find(it->second.task_address);
      if (task != tasks_.end() && task->second.generation == it->second.task_generation &&
          !task->second.completed) task->second.invalid = true;
      it = commands_.erase(it);
    }
  }
  TaskMap::iterator ValidTicket(const Ticket& ticket) {
    const auto it = tasks_.find(ticket.address);
    if (!ticket || it == tasks_.end() || it->second.invalid || it->second.completed ||
        !it->second.active || it->second.generation != ticket.generation ||
        it->second.page_epoch != ticket.page_epoch || it->second.value.page != ticket.page)
      return tasks_.end();
    return it;
  }
  CommandMap::iterator AtEnd(const Ticket& ticket, uint32_t cursor) {
    if (!cursor || cursor > kPageCapacity || uint64_t(ticket.page) + cursor > UINT32_MAX)
      return commands_.end();
    const uint32_t end = ticket.page + cursor;
    auto it = commands_.lower_bound(end);
    if (it == commands_.begin()) return commands_.end();
    --it;
    const auto& command = it->second;
    if (!command.finalized || command.page != ticket.page ||
        uint64_t(command.address) + command.size != end ||
        command.page_epoch != ticket.page_epoch || command.task_generation != ticket.generation)
      return commands_.end();
    return it;
  }
  std::optional<uint64_t> CountExecuted(const Ticket& ticket, uint32_t cursor) {
    if (cursor <= ticket.start || cursor > kPageCapacity) return {};
    uint64_t position = uint64_t(ticket.page) + ticket.start;
    const uint64_t end = uint64_t(ticket.page) + cursor;
    auto command = commands_.lower_bound(uint32_t(position));
    uint64_t count = 0;
    while (position < end) {
      if (command == commands_.end() || command->first != position || !command->second.finalized ||
          command->second.page != ticket.page || command->second.page_epoch != ticket.page_epoch ||
          command->second.task_generation != ticket.generation || !command->second.size) return {};
      position += command->second.size;
      ++command; ++count;
    }
    if (position != end) return {};
    return count;
  }
  Limits limits_;
  mutable std::mutex mutex_;
  uint64_t next_ = 1;
  std::map<uint32_t, uint64_t> owners_;
  std::unordered_map<uint32_t, uint64_t> pages_;
  CommandMap commands_;
  TaskMap tasks_;
  std::deque<Completion> completed_;
  Statistics stats_{};
};

inline Registry registry{};
inline thread_local Selection selection{};
inline thread_local Producer producer{};
inline thread_local Ticket executing{};
inline thread_local uint32_t closing_task = 0;

class SelectionScope {
 public:
  explicit SelectionScope(Selection value) : previous_(selection) { selection = value; }
  ~SelectionScope() { selection = previous_; }
  SelectionScope(const SelectionScope&) = delete;
  SelectionScope& operator=(const SelectionScope&) = delete;
 private:
  Selection previous_;
};
class ProducerScope {
 public:
  ProducerScope(uint32_t owner, uint32_t function, uint32_t category,
                uint32_t mode, uint32_t fade, Registry& source = registry)
      : previous_(producer) {
    // Delegation through the same entity's base virtual keeps the original
    // producer occurrence, while nested submissions of other owners get IDs.
    if (producer.owner.address == owner && producer.occurrence) return;
    producer = {source.FindOwner(owner), selection, function, category, mode,
                fade, source.Occurrence()};
    // Retain unknown addresses as diagnostics, with generation deliberately zero.
    producer.owner.address = owner;
  }
  ~ProducerScope() { producer = previous_; }
  ProducerScope(const ProducerScope&) = delete;
  ProducerScope& operator=(const ProducerScope&) = delete;
 private:
  Producer previous_;
};

// Implemented in gta4_scene_identity.inc within the native hook translation
// unit. The transition hooks use these without depending on renderer state.
void ObserveAllocation(uint8_t* base, uint32_t address, uint32_t requested_size,
                       bool wrapped);
void Finalize(uint8_t* base, uint32_t command, uint32_t r13);
Resolved Current(uint8_t* base);
bool PublishCompletedTask(const Completion& completion);
class ExecutedListScope {
 public:
  ExecutedListScope(uint8_t* base, uint32_t arena, uint32_t start,
                    uint32_t terminal, uint32_t ordinal, uint32_t r13);
  ~ExecutedListScope();
  std::optional<Completion> Complete(bool terminal_reached);
  ExecutedListScope(const ExecutedListScope&) = delete;
  ExecutedListScope& operator=(const ExecutedListScope&) = delete;
 private:
  uint8_t* base_ = nullptr;
  Ticket ticket_{}, previous_{};
  bool finished_ = false, enabled_ = false;
};

}  // namespace gta4::scene_identity
