#pragma once

#include <array>
#include <optional>

#include "effects.h"

namespace rex::graphics::gta4_metal::temporal {

// Per-pixel geometric admission, independent of the AA reactive color mask.
// Missing visible geometry is represented by invalid expected previous depth.
// The caller owns submission and synchronization; this class never waits.
// Serialized by the renderer, like Live and the temporal effect instances.
class MotionCoverage {
 public:
  MotionCoverage() = default;
  MotionCoverage(const MotionCoverage&) = delete;
  MotionCoverage& operator=(const MotionCoverage&) = delete;

  bool Encode(id<MTLCommandBuffer>, const Inputs&, id<MTLLibrary>, std::string&);
  static constexpr double kMaximumInvalidFraction = 0.005;
  struct Counts {
    uint32_t flags = 0, invalid = 0, estimated = 0, pixels = 0;
    // No non-finite data, and pixels without any correspondence stay within
    // kMaximumInvalidFraction. Camera-only estimates are admitted (the
    // interpolator needs a vector everywhere; static-world estimates are exact).
    bool Admitted() const {
      return flags == 0 && pixels && double(invalid) <= kMaximumInvalidFraction * pixels;
    }
  };
  // Same-frame verdict: true only after THIS frame's encode completed and was
  // admitted. Invalidate at each new scene; a previous frame never counts.
  bool Complete() const;
  Counts LastCounts() const;
  void Invalidate() { encoded_ = false; }
  // Asynchronous verdict for presentation: the newest validation whose GPU
  // work has already completed (normally one or two frames old), so frame
  // generation never makes the CPU wait for the frame being presented.
  // Forget() drops every verdict, e.g. after a temporal history reset.
  std::optional<Counts> LatestCompleted() const;
  void Forget();

 private:
  struct Record {
    id<MTLBuffer> result = nil;
    id<MTLCommandBuffer> owner = nil;
    uint32_t pixels = 0;
    uint64_t order = 0;
    bool valid = false;
  };
  static Counts Read(const Record&);
  static bool Finished(const Record&);
  id<MTLLibrary> library_ = nil;
  id<MTLComputePipelineState> pipeline_ = nil;
  // Results stay readable while newer frames are in flight.
  std::array<Record, 4> records_{};
  size_t current_ = 0;
  uint64_t order_ = 0;
  bool encoded_ = false;
};

}  // namespace rex::graphics::gta4_metal::temporal
