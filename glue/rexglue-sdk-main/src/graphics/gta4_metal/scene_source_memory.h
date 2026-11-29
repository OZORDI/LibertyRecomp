#pragma once
#include "../gta4_native/scene/packet.h"
#include "../gta4_native/scene/weak_index.h"
#include <atomic>
#include <map>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace rex::graphics::gta4_metal {
class GuestMemory;

// CPU source storage is shared through capture, decoding and resource caches.
// It is never an emulated GPU allocation. A subview keeps its complete owner.
class SourceBytes {
 public:
  SourceBytes()=default;
  SourceBytes(std::shared_ptr<const gta4_native::scene::Bytes> owner,size_t offset,size_t length)
      : owner_(std::move(owner)),offset_(offset),length_(length) {}
  const uint8_t* data() const {return owner_?owner_->values.data()+offset_:nullptr;}
  size_t size() const {return length_;}
  bool empty() const {return !length_;}
  const uint8_t* begin() const {return data();}
  const uint8_t* end() const {return data()?data()+length_:nullptr;}
  operator std::span<const uint8_t>() const {return {data(),size()};}
  const auto& owner() const {return owner_;}
  size_t offset() const {return offset_;}
  void assign(std::span<const uint8_t>);
  template<std::contiguous_iterator Iterator> void assign(Iterator first,Iterator last) {
    assign(std::span<const uint8_t>(std::to_address(first),size_t(last-first)));
  }
  bool SameStorage(const SourceBytes& b)const{return owner_==b.owner_&&offset_==b.offset_&&length_==b.length_;}
 private:
  std::shared_ptr<const gta4_native::scene::Bytes> owner_;
  size_t offset_=0,length_=0;
};

class SourceMemoryCache;
class SourceMemory {
 public:
  struct BufferVersion {
    uint32_t handle, flags, address;
    SourceBytes header, payload;
  };
  struct Range {uint32_t address=0;bool physical=false;SourceBytes bytes;};
  // captured, when supplied, receives the owned bytes covering the request.
  bool Capture(GuestMemory,SourceMemoryCache&,uint32_t address,size_t length,bool physical,std::string&,
      SourceBytes* captured=nullptr);
  // Publishes an already-owned version without reading guest memory. The
  // caller must hold proof that the guest range is unchanged since capture.
  void Adopt(uint32_t address,bool physical,SourceBytes bytes);
  // The enclosing frame record owns these immutable banks through execution.
  void BindBlobs(std::span<const SourceBytes> blobs) { blobs_ = blobs; }
  // Compose the immutable assets with the transient banks for one execution.
  void BindAssets(const SourceMemory& mesh, const SourceMemory& material) {
    mesh_ = &mesh;
    material_ = &material;
  }
  bool SameRanges(const SourceMemory&) const;
  void TakeRanges(SourceMemory& scratch) { ranges_.swap(scratch.ranges_); }
  void ClearRanges() { ranges_.clear(); }
  bool DefineBuffer(uint32_t handle);
  const BufferVersion* Buffer(uint32_t handle) const;
  std::span<const uint8_t> Read(uint32_t address,size_t length,bool physical) const;
  SourceBytes Share(std::span<const uint8_t>) const;
  uint64_t misses() const {return misses_.load(std::memory_order_relaxed);}
  std::string missing_description() const;
  size_t retained_source_bytes() const;
  size_t metadata_bytes()const{return sizeof(*this)+ranges_.size()*sizeof(Range)+buffers_.capacity()*sizeof(BufferVersion);}
 private:
  SourceBytes Find(uint32_t address, size_t length, bool physical) const;
  std::map<uint64_t,Range> ranges_;
  std::vector<BufferVersion> buffers_;
  const SourceMemory* mesh_ = nullptr;
  const SourceMemory* material_ = nullptr;
  std::span<const SourceBytes> blobs_;
  mutable std::atomic<uint64_t> misses_{0};
  mutable uint32_t missing_address_=0;
  mutable size_t missing_size_=0;
  mutable bool missing_physical_=false;
};

class SourceMemoryCache {
 public:
  struct Key {
    uint64_t address=0;size_t size=0;
    bool operator==(const Key&)const=default;
  };
  struct Hash { size_t operator()(const Key&) const noexcept; };
  struct Statistics {uint64_t snapshots=0,reuses=0,copied_bytes=0;};
  explicit SourceMemoryCache(size_t bytes):budget_(std::make_shared<gta4_native::scene::Budget>(bytes)){}
  SourceBytes Copy(Key,std::span<const uint8_t>);
  size_t live_bytes()const{return budget_->live();}
  size_t peak_bytes()const{return budget_->peak();}
  Statistics statistics()const{return statistics_;}
  void Clear(){index_.Clear();}
 private:
  std::shared_ptr<gta4_native::scene::Budget> budget_;
  gta4_native::scene::WeakIndex<Key,gta4_native::scene::Bytes,Hash> index_{8192};
  Statistics statistics_{};
};

// A renderer execution can read only the resources supplied by its published
// scene. A missing range is an error, never permission to read live guest data.
class ScopedSourceMemory {
 public:
  explicit ScopedSourceMemory(const SourceMemory&);
  ~ScopedSourceMemory();
  ScopedSourceMemory(const ScopedSourceMemory&)=delete;
  ScopedSourceMemory& operator=(const ScopedSourceMemory&)=delete;
 private:
  const SourceMemory* previous_;
};
const SourceMemory* CurrentSourceMemory() noexcept;
SourceBytes ShareSourceBytes(std::span<const uint8_t>);
}  // namespace rex::graphics::gta4_metal
