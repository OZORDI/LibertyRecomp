#include "scene_source_memory.h"
#include "resources.h"
#include "../gta4_native/core/draw_state.h"
#include "../gta4_native/native_buffer_metadata.h"
#include <algorithm>
#include <cstring>
#include <xxhash.h>
#include <fmt/format.h>

namespace rex::graphics::gta4_metal {
namespace {
thread_local const SourceMemory* current_source=nullptr;
uint64_t Key(uint32_t address,bool physical){return (uint64_t(physical)<<32)|address;}
SourceBytes Subview(const SourceBytes& owner,std::span<const uint8_t> requested) {
  if(!owner.owner() || requested.empty())return {};
  const auto begin=reinterpret_cast<uintptr_t>(owner.data());
  const auto desired=reinterpret_cast<uintptr_t>(requested.data());
  if(desired<begin || desired-begin>owner.size() || requested.size()>owner.size()-(desired-begin))return {};
  return {owner.owner(),owner.offset()+size_t(desired-begin),requested.size()};
}
}
const SourceMemory* CurrentSourceMemory() noexcept{return current_source;}
ScopedSourceMemory::ScopedSourceMemory(const SourceMemory& source):previous_(current_source){current_source=&source;}
ScopedSourceMemory::~ScopedSourceMemory(){current_source=previous_;}
SourceBytes ShareSourceBytes(std::span<const uint8_t> bytes){return current_source?current_source->Share(bytes):SourceBytes{};}
void SourceBytes::assign(std::span<const uint8_t> bytes) {
  if(auto captured=ShareSourceBytes(bytes);captured.owner()){*this=std::move(captured);return;}
  auto copy=std::make_shared<gta4_native::scene::Bytes>();
  copy->values.assign(bytes.begin(),bytes.end());
  owner_=std::move(copy);offset_=0;length_=bytes.size();
}
size_t SourceMemoryCache::Hash::operator()(const Key& key) const noexcept {
  const std::array<uint64_t, 2> words{key.address, key.size};
  return XXH3_64bits(words.data(), sizeof(words));
}
SourceBytes SourceMemoryCache::Copy(Key key,std::span<const uint8_t> source) {
  auto previous=index_.Find(key);
  auto result=gta4_native::scene::CopyBytes(budget_,source,previous);
  if(!result)return {};
  if (result == previous) {
    ++statistics_.reuses;
  } else {
    ++statistics_.snapshots;
    statistics_.copied_bytes += source.size();
    index_.Remember(key, result);
  }
  return {std::move(result),0,source.size()};
}
bool SourceMemory::Capture(GuestMemory live,SourceMemoryCache& cache,uint32_t address,
    size_t length,bool physical,std::string& error,SourceBytes* captured) {
  if(!length)return true;
  const uint64_t key=Key(address,physical);
  auto next=ranges_.upper_bound(key);
  for(auto it=next;it!=ranges_.begin();) {
    --it;const auto& r=it->second;
    if(r.physical!=physical)break;
    if(r.address<=address && uint64_t(address)-r.address<=r.bytes.size() &&
        length<=r.bytes.size()-(uint64_t(address)-r.address)) {
      if(captured)*captured={r.bytes.owner(),r.bytes.offset()+size_t(address-r.address),length};
      return true;
    }
  }
  const auto source=live.Read(address,length,physical);
  if(source.size()!=length){error="Scene asset source is not readable at capture";return false;}
  auto bytes=cache.Copy({key,length},source);
  if(!bytes.owner()){error="Scene asset source byte budget is exhausted";return false;}
  if(captured)*captured=bytes;
  ranges_.insert_or_assign(key,Range{address,physical,std::move(bytes)});
  return true;
}
void SourceMemory::Adopt(uint32_t address,bool physical,SourceBytes bytes) {
  if(bytes.empty())return;
  const uint64_t key=Key(address,physical);
  auto next=ranges_.upper_bound(key);
  for(auto it=next;it!=ranges_.begin();) {
    --it;const auto& r=it->second;
    if(r.physical!=physical)break;
    if(r.address<=address && uint64_t(address)-r.address<=r.bytes.size() &&
        bytes.size()<=r.bytes.size()-(uint64_t(address)-r.address))return;
  }
  ranges_.insert_or_assign(key,Range{address,physical,std::move(bytes)});
}
SourceBytes SourceMemory::Find(uint32_t address,size_t length,bool physical) const {
  if(!length)return {};
  const uint64_t key=Key(address,physical);
  auto next=ranges_.upper_bound(key);
  for(auto it=next;it!=ranges_.begin();) {
    --it;const auto& r=it->second;
    if(r.physical!=physical)break;
    const uint64_t offset=uint64_t(address)-r.address;
    if(offset<=r.bytes.size() && length<=r.bytes.size()-offset)return {r.bytes.owner(),r.bytes.offset()+size_t(offset),length};
  }
  return {};
}
size_t SourceMemory::retained_source_bytes() const {
  size_t total = 0;
  for (const auto& [key, range] : ranges_)
    total += range.bytes.owner()->values.capacity();
  return total;
}
bool SourceMemory::SameRanges(const SourceMemory& other) const {
  return ranges_.size() == other.ranges_.size() &&
      std::equal(ranges_.begin(), ranges_.end(), other.ranges_.begin(), [](const auto& a, const auto& b) {
        return a.first == b.first && a.second.bytes.SameStorage(b.second.bytes);
      });
}
bool SourceMemory::DefineBuffer(uint32_t handle) {
  if (!handle || Buffer(handle)) return true;
  const auto header = Find(handle, 32, false);
  if (!header.owner()) return false;
  using gta4_native::core::LoadGuestWord;
  const auto flags = LoadGuestWord(header, 0);
  const auto desc = gta4_native::DecodeNativeBufferMetadata(flags, LoadGuestWord(header, 24), LoadGuestWord(header, 28));
  if (!desc) return false;
  auto payload = Find(desc->guest_address, desc->guest_size, false);
  if (!payload.owner()) return false;
  buffers_.push_back({handle, flags, desc->guest_address, header, std::move(payload)});
  return true;
}
const SourceMemory::BufferVersion* SourceMemory::Buffer(uint32_t handle) const {
  if (mesh_) return mesh_->Buffer(handle);
  for (const auto& buffer : buffers_) if (buffer.handle == handle) return &buffer;
  return nullptr;
}
std::span<const uint8_t> SourceMemory::Read(uint32_t address,size_t length,bool physical) const {
  if (!length) return {};
  const auto* owner = physical ? material_ : mesh_;
  if (auto bytes = (owner ? owner : this)->Find(address, length, physical); bytes.owner())
    return {bytes.data(), bytes.size()};
  if(!misses_.fetch_add(1,std::memory_order_relaxed)){missing_address_=address;missing_size_=length;missing_physical_=physical;}
  return {};
}
std::string SourceMemory::missing_description() const {
  return fmt::format("owned-source-misses={} address={:08X} bytes={} physical={}",misses(),missing_address_,missing_size_,missing_physical_);
}
SourceBytes SourceMemory::Share(std::span<const uint8_t> bytes) const {
  for(const auto& blob:blobs_)if(auto found=Subview(blob,bytes);found.owner())return found;
  if (mesh_) if (auto found = mesh_->Share(bytes); found.owner()) return found;
  if (material_) if (auto found = material_->Share(bytes); found.owner()) return found;
  for(const auto& [key,range]:ranges_)if(auto found=Subview(range.bytes,bytes);found.owner())return found;
  return {};
}
}  // namespace rex::graphics::gta4_metal
