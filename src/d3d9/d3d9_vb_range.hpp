// SPDX-License-Identifier: Zlib
// madeira-bcd: DXMT_D9_VB_RANGE (Resident Evil 4, B1TDSR build 686). The vertex-buffer range refresh's bookkeeping, pure (no Metal, no COM):
// MTLD3D9VertexBuffer acts on what it decides, MTLD3D9Device::RefreshVertexBuffersForDraw feeds it, tests/host/check-dxmt-d9-vb-range.py
// runs it on the host. The per-buffer generation state machine is the index buffer's (d3d9_ib_range.hpp: RangeState, IntervalSet).
#pragma once

#include <cstdint>

#include "d3d9_ib_range.hpp"

namespace dxmt {
namespace d9vb {

// BuildDrawCapture's vertex range argument when the draw gives none (every draw but DrawPrimitive): every bound vertex buffer takes the
// whole-mirror refresh, as before.
constexpr uint32_t kWhole = 0xffffffffu;

// The switch, read once (d3d9_buffer.cpp): off unless env DXMT_D9_VB_RANGE=1.
bool rangeRefreshEnabled();

// D3D9_MAX_VERTEX_STREAMS and the D3DPRIMITIVETYPE values, repeated so that this header stays free of the Direct3D include surface;
// MTLD3D9Device::RefreshVertexBuffersForDraw static_asserts them.
constexpr uint32_t kMaxStreams = 16;
constexpr uint32_t kPointList = 1;
constexpr uint32_t kLineList = 2;
constexpr uint32_t kLineStrip = 3;
constexpr uint32_t kTriangleList = 4;
constexpr uint32_t kTriangleStrip = 5;
constexpr uint32_t kTriangleFan = 6;

// The vertices a non-indexed DrawPrimitive reads: points N, lines 2N, a line strip N + 1, triangles 3N, a strip or a fan N + 2. 0 for a
// type it does not know (the caller keeps the whole-mirror refresh).
inline uint64_t
vertexCount(uint32_t primitive_type, uint32_t primitive_count) {
  const uint64_t n = primitive_count;
  switch (primitive_type) {
  case kPointList:
    return n;
  case kLineList:
    return 2 * n;
  case kLineStrip:
    return n + 1;
  case kTriangleList:
    return 3 * n;
  case kTriangleStrip:
  case kTriangleFan:
    return n + 2;
  default:
    return 0;
  }
}

// Whether every stream steps per vertex at the default frequency (SetStreamSourceFreq 1). Any other setting is instancing or an
// instance divider, which changes which bytes a draw reads: such a draw keeps the whole-mirror refresh.
inline bool
defaultFrequencies(const uint32_t *freq, uint32_t n) {
  for (uint32_t i = 0; i < n; i++)
    if (freq[i] != 1)
      return false;
  return true;
}

// The bytes [lo, hi) that a non-indexed draw of `vertex_count` vertices from `first_vertex` reads through a stream bound at `offset` with
// `stride`: [offset + first * stride, offset + (first + count) * stride), clipped to a buffer of `size` bytes. False (lo / hi untouched)
// for a stride of 0, nothing to draw, or nothing of the range inside the buffer. No 64-bit overflow: the first byte is below 2^64 as the
// product of two 32-bit numbers plus a 32-bit one, and the count is cut to the vertices that start inside the buffer before it is
// multiplied.
inline bool
streamRange(
    uint32_t first_vertex, uint64_t vertex_count, uint32_t offset, uint32_t stride, uint32_t size, uint32_t &lo, uint32_t &hi
) {
  if (stride == 0 || vertex_count == 0)
    return false;
  const uint64_t first_byte = offset + static_cast<uint64_t>(first_vertex) * stride;
  if (first_byte >= size)
    return false;
  const uint64_t room = (size - first_byte + stride - 1) / stride;   // vertices that start inside the buffer
  const uint64_t n = vertex_count < room ? vertex_count : room;
  return d9ib::clampRange(first_byte, first_byte + n * stride, size, lo, hi);
}

// One stream as the draw finds it.
struct StreamIn {
  const void *buffer;   // the bound vertex buffer (its identity), null for an unbound stream
  uint32_t offset;      // SetStreamSource's OffsetInBytes
  uint32_t stride;      // SetStreamSource's Stride
  uint32_t extent;      // the byte, counted from the start of a vertex, that the highest-reaching declaration element of this stream ends at
  uint32_t size;        // the buffer's size in bytes
};

// What one stream's refresh is: the range [lo, hi) of its buffer, or (range false) the whole-mirror refresh.
struct StreamPlan {
  bool range;
  uint32_t lo;
  uint32_t hi;
};

// The refresh of every bound stream for a draw that reads `vertex_count` vertices from `first_vertex` (first_vertex == kWhole: the draw
// gave no range). A stream gets a range only when everything the range rests on holds: a vertex declaration, the default frequency on
// all streams, a stride that is known and covers every declared element, a buffer that no other stream uses (two ranges of one
// buffer would have to be stored together, one rename would drop the first), and something of the range inside the buffer.
inline void
planDraw(
    uint32_t first_vertex, uint64_t vertex_count, bool has_declaration, const uint32_t *stream_freq, const StreamIn *in,
    StreamPlan *out
) {
  const bool usable = first_vertex != kWhole && vertex_count != 0 && has_declaration && defaultFrequencies(stream_freq, kMaxStreams);
  for (uint32_t s = 0; s < kMaxStreams; s++) {
    out[s].range = false;
    out[s].lo = 0;
    out[s].hi = 0;
    if (!usable || !in[s].buffer || in[s].stride == 0 || in[s].extent > in[s].stride)
      continue;
    bool shared = false;
    for (uint32_t t = 0; t < kMaxStreams; t++)
      if (t != s && in[t].buffer == in[s].buffer)
        shared = true;
    if (shared)
      continue;
    out[s].range = streamRange(first_vertex, vertex_count, in[s].offset, in[s].stride, in[s].size, out[s].lo, out[s].hi);
  }
}

// MTLD3D9VertexBuffer::refreshRange's decision before any copy. A buffer whose device copy is current (not dirty) holds what the mirror
// holds as far as the whole-mirror refresh would have it (its first test is the same): nothing to store, only the read to record, so
// that a later write of those bytes renames. Otherwise the index buffer's state machine.
inline d9ib::Action
onRangeDraw(d9ib::RangeState &state, bool dirty, bool write_locked, uint32_t lo, uint32_t hi) {
  if (!dirty) {
    state.reads.addOrHull(lo, hi);
    return d9ib::Action::Skip;
  }
  return state.onRangeDraw(lo, hi, write_locked);
}

} // namespace d9vb
} // namespace dxmt
