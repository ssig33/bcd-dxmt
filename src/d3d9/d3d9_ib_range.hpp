// SPDX-License-Identifier: Zlib
// madeira-bcd: DXMT_D9_IB_RANGE (round 624, Call of Duty: World at War K8K2D3). The index-buffer range refresh's bookkeeping, pure
// (no Metal, no COM): MTLD3D9IndexBuffer acts on what it decides, tests/host/check-dxmt-d9-ib-range.py runs it on the host.
#pragma once

#include <cstdint>

namespace dxmt {
namespace d9ib {

// BuildDrawCapture's index-buffer arguments besides a byte range: the draw reads the whole bound index buffer or a range it does not
// know (the whole-mirror refresh), or it does not read the bound index buffer on the GPU at all.
constexpr uint32_t kWhole = 0xffffffffu;
constexpr uint32_t kNone = 0xfffffffeu;

// The switch, read once (d3d9_buffer.cpp): on unless env DXMT_D9_IB_RANGE=0 (the default since round 624, the owner's decision).
bool rangeRefreshEnabled();

// Up to kCap disjoint, sorted byte intervals [lo, hi); touching or overlapping intervals merge.
struct IntervalSet {
  static constexpr uint32_t kCap = 32;
  uint32_t lo[kCap];
  uint32_t hi[kCap];
  uint32_t n = 0;

  void
  clear() {
    n = 0;
  }
  bool
  overlaps(uint32_t a, uint32_t b) const {
    for (uint32_t i = 0; i < n; i++)
      if (a < hi[i] && lo[i] < b)
        return true;
    return false;
  }
  bool
  covers(uint32_t a, uint32_t b) const {
    for (uint32_t i = 0; i < n; i++)
      if (lo[i] <= a && b <= hi[i])
        return true;
    return false;
  }
  // The first interval that is not entirely before [a, b) (touching counts as not before), and how many touch or overlap it.
  void
  span(uint32_t a, uint32_t b, uint32_t &first, uint32_t &count) const {
    uint32_t i = 0;
    while (i < n && hi[i] < a)
      i++;
    uint32_t j = i;
    uint32_t nb = b;
    while (j < n && lo[j] <= nb) {
      if (hi[j] > nb)
        nb = hi[j];
      j++;
    }
    first = i;
    count = j - i;
  }
  bool
  wouldFit(uint32_t a, uint32_t b) const {
    if (a >= b)
      return true;
    uint32_t first, count;
    span(a, b, first, count);
    return count > 0 || n < kCap;
  }
  // Adds [a, b); false, and nothing changed, when it needs a new slot and none is free.
  bool
  add(uint32_t a, uint32_t b) {
    if (a >= b)
      return true;
    uint32_t first, count;
    span(a, b, first, count);
    if (count == 0) {
      if (n == kCap)
        return false;
      for (uint32_t k = n; k > first; k--) {
        lo[k] = lo[k - 1];
        hi[k] = hi[k - 1];
      }
      lo[first] = a;
      hi[first] = b;
      n++;
      return true;
    }
    uint32_t na = a < lo[first] ? a : lo[first];
    uint32_t nb = b > hi[first + count - 1] ? b : hi[first + count - 1];
    lo[first] = na;
    hi[first] = nb;
    uint32_t drop = count - 1;
    for (uint32_t k = first + 1; k + drop < n; k++) {
      lo[k] = lo[k + drop];
      hi[k] = hi[k + drop];
    }
    n -= drop;
    return true;
  }
  // add(), or, when the set is full, one interval over everything: a superset, which only a set that may claim more than it holds
  // (the bytes draws read) can take.
  void
  addOrHull(uint32_t a, uint32_t b) {
    if (add(a, b))
      return;
    uint32_t na = a < lo[0] ? a : lo[0];
    uint32_t nb = b > hi[n - 1] ? b : hi[n - 1];
    n = 1;
    lo[0] = na;
    hi[0] = nb;
  }
};

// A draw's index bytes [lo64, hi64) clamped to a buffer of `size` bytes; false (out_* untouched) when nothing of it is inside.
inline bool
clampRange(uint64_t lo64, uint64_t hi64, uint32_t size, uint32_t &out_lo, uint32_t &out_hi) {
  if (lo64 >= size || hi64 <= lo64)
    return false;
  out_lo = static_cast<uint32_t>(lo64);
  out_hi = hi64 > size ? size : static_cast<uint32_t>(hi64);
  return true;
}

enum class Action {
  Skip,         // the current generation already holds these bytes as the mirror has them: nothing to store
  Store,        // store the range into the current generation (no draw of it read these bytes)
  RenameStore,  // rename first (an earlier draw of this generation read some of these bytes), then store the range
  Whole,        // rename and store the whole mirror (the ranges stored could no longer be tracked)
};

// One index buffer's generation bookkeeping. `reads`: bytes that draws recorded against the current generation read (a superset is
// safe: it only renames more). `clean`: bytes stored into the current generation since the last write lock (exact: a byte in it
// holds what the mirror holds). A stored range always joins both, so clean is inside reads.
struct RangeState {
  IntervalSet reads;
  IntervalSet clean;

  void
  onWriteLock() {
    clean.clear();
  }
  // The whole mirror went into a fresh generation (any whole-mirror refresh, also on the key's Whole action).
  void
  onWholeStored(bool write_locked, uint32_t size) {
    reads.clear();
    clean.clear();
    reads.add(0, size);
    if (!write_locked)
      clean.add(0, size);
  }
  // A draw that reads the bound index buffer without saying where.
  void
  onWholeRead(uint32_t size) {
    reads.addOrHull(0, size);
  }
  Action
  onRangeDraw(uint32_t lo, uint32_t hi, bool write_locked) {
    if (!write_locked && clean.covers(lo, hi)) {
      reads.addOrHull(lo, hi);
      return Action::Skip;
    }
    if (!write_locked && !clean.wouldFit(lo, hi))
      return Action::Whole;
    if (reads.overlaps(lo, hi))
      return Action::RenameStore;
    return Action::Store;
  }
  // After Store / RenameStore put the range into the current generation (renamed: a new one, or the old one after a full drain).
  void
  onRangeStored(uint32_t lo, uint32_t hi, bool renamed, bool write_locked) {
    if (renamed) {
      reads.clear();
      clean.clear();
    }
    reads.addOrHull(lo, hi);
    if (!write_locked)
      clean.add(lo, hi);
  }
};

} // namespace d9ib
} // namespace dxmt
