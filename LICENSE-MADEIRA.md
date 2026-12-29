# Licensing of Madeira's modifications

This repository is a fork of [DXMT](https://github.com/3Shain/DXMT). **The upstream licence
is unchanged and continues to apply to all upstream code.** See `LICENSE`.

## What is licensed how

| Code | Licence |
|---|---|
| All upstream DXMT code | as in `LICENSE` (MIT) — unchanged |
| Code imported from the `v0.4-d3d9` tag of `dacevedo12/dxmt` (see below) | **LGPL-2.1-or-later**, as received (`COPYING.LIB`) |
| Modifications and new files authored for **Madeira** by Will Faust | **GPL-3.0-or-later** |
| Modifications and new files contributed for **Madeira** by 125hz | **GPL-3.0-or-later**, with the Madeira Converter Exception below |

## The Direct3D 9 / DXSO import (LGPL-2.1-or-later)

The Direct3D 9 frontend and its DXSO/fixed-function shader translator were
imported from a different fork of the same upstream:

- **Origin:** `https://github.com/dacevedo12/dxmt.git`
- **Tag:** `v0.4-d3d9`, commit `e8dd4c656dcb74a6d970a30a397d1558b0e3fb2b`
- **Author:** **David Acevedo.** Every imported file and every spliced block
  listed below was added to that tree by his commit `fe69cd3`
  ("feat(d3d9): add a Direct3D 9 frontend", 2026-08-18); the tag's one later
  commit (`e8dd4c6`, also his) only adds tests, which are not imported. The
  import was compared file by file against the tag: it is identical except
  for comment wording in three places, which named a title and two products.
  None of it was written by Will Faust or by 125hz, and the DXMT code it
  builds on is Feifan He's (see `LICENSE`).
- **Licence at that tag:** **LGPL-2.1-or-later**. The tree's `LICENSE` is the
  DXMT project notice ("Copyright (c) 2023-2026 Feifan He for CodeWeavers",
  LGPL-2.1-or-later) and the full text is in `COPYING.LIB`; the imported files
  carry no per-file notices of their own. That repository's `LICENSE.OLD`
  records that DXMT releases up to v0.80 were MIT; this fork branched in the
  MIT era, which is why the `LICENSE` here is still the MIT one and why it
  stays that way — it states the terms of the code this fork actually took
  from upstream.
- **What the imported code says about its own sources:** its comments state
  that the x87 set-up (`setupFpu`) was ported from Wine's wined3d `setup_fpu`
  and DXVK's `SetupFPU`, that the CPU vertex transform behind
  `ProcessVertices` (`d3d9_process_vertices.hpp`) was ported from wined3d's
  `process_vertices_strided`, and that the render-state defaults follow DXVK.
  Wine is LGPL-2.1-or-later and DXVK is zlib-licensed; the tag carries no
  further notices for these, and none are invented here.

The imported code is kept under **LGPL-2.1-or-later**, exactly as received.
LGPL-2.1 **§3** would let a recipient distribute a copy under the ordinary GNU
GPL instead (the main repository did that for its Wine fork), but that option
is **not** exercised here: whether to convert the imported code, or to keep it
as a separately licensed LGPL-2.1-or-later part of this repository, is left to
the maintainer. Nothing in this repository changes its licence, and every
upstream copyright and licence notice is kept intact.

### Files imported from that tag

Whole files, unmodified except where a compile fix is noted in the source:

| Path | Files |
|---|---|
| `src/d3d9/**` | 71 (the whole directory, including `meson.build`, `d3d9.def`, `version.rc`) |
| `src/airconv/dxso_header.hpp`, `dxso_decoder.hpp`, `dxso_compile.{hpp,cpp}`, `ffp_compile.{hpp,cpp}` | 6 |

Blocks spliced into files this fork already had (the imported blocks remain
LGPL-2.1-or-later; the surrounding code stays under its existing terms):

| Path | What was taken |
|---|---|
| `src/airconv/airconv_public.h` | the DXSO public API: `dxso_shader_t`/`dxso_bitcode_t`, the `DXSO_*` argument structs and enums, and the five `DXSO*` entry points. The SM50 half of the reference header (its `AIRCONV_VERSION`, `SM50_BINDING_INDEX`, `SM50_SHADER_FLAG`, root-signature argument) was deliberately **not** taken — it would change the SM50 wire format this fork's d3d11 already uses. |
| `src/airconv/air_signature.{hpp,cpp}` | `air::InputPointCoord` and the `OutputPointSize` function output, with their AIR metadata arms |
| `src/airconv/nt/air_builder.{hpp,cpp}` | `AIRBuilder::FPBinOp::pow` |
| `src/winemetal/airconv_thunks.{h,c}` | the DXSO unix-call slot numbers, parameter structs (and their `*32` mirrors) and PE-side thunks |
| `src/winemetal/unix/winemetal_unix.c` | the DXSO 32-bit argument-chain converter (`dxso_compilation_argument32_convert`/`_free`) and the `thunk_DXSO*` / `thunk32_DXSO*` handlers |
| `src/dxmt/dxmt_command.metal` | the shader-resolve and stretch-blit shaders and their metadata structs: `resolve_data`, `DXMTResolveMetadata`, `vs_resolve_msaa`, `fs_resolve_msaa_average`, `resolve_depth_output`, `fs_resolve_msaa_depth`, `blit_data`, `DXMTStretchBlitMetadata`, `vs_blit_quad`, `fs_blit_quad` |
| `src/dxmt/dxmt_command.{hpp,cpp}` | `ResolveTextureMode`, `ResolveTextureContext` and `StretchBlitContext` (declarations and definitions, including their PSO/sampler caches) |
| `src/dxmt/dxmt_context.{hpp,cpp}` | `ArgumentEncodingContext::resolveDepthTexture`, `stretchBlit`, `copyTexture`, `optimizeTextureForGPUAccess`, `signalEventByHandle`, the `Rc<BufferAllocation>` overload of `access`, `StretchBlitEncoderData`, the extra `ResolveEncoderData` fields, and the `EncoderType::Resolve` depth/shader branches and `EncoderType::StretchBlit` encode body |
| `src/dxmt/dxmt_command_queue.{hpp,cpp}` | `GpuCompletionStatus`, `GpuCompletionTarget`, `CommandChunk::addCompletionTarget` and the finish-thread completion dispatch, `CommandQueue::HasDeviceError`/`MarkDeviceError`/`FrameLatencySignaled`/`WaitFrameLatency` (`CommandQueue::WaitCPUFenceBounded` is not from the tag; see the poll fix below) |
| `src/dxmt/dxmt_ring_bump_allocator.hpp` | `RingBumpState::preallocate`, `seal_latest`, the `single_writer` constructor argument and its `note_single_writer` assertion, and the `__i386__` `kStagingBlockSize` |
| `src/dxmt/dxmt_format.hpp` | `Recall_sRGB_ForRenderTarget` |
| `src/dxmt/dxmt_shader_cache.{hpp,cpp}` | `GetDXMTShaderCacheDirectory` |
| `src/dxmt/dxmt_buffer.hpp` | `BufferAllocation::length` |
| `src/dxmt/dxmt_texture.{hpp,cpp}` | `TextureAllocation::buffer`, `TextureViewDescriptor::swizzle`, `Texture::miplevelCount`, `checkViewUseSwizzle`, `checkViewUseMipRange` |
| `src/dxmt/dxmt_dynamic.{hpp,cpp}` | the `out_minted_fresh` argument of `DynamicBuffer::allocate` |
| `src/dxmt/dxmt_presenter.{hpp,cpp}` | `Presenter::setDisplaySyncEnabled` |
| `src/util/wsi_window.hpp`, `wsi_window_win32.cpp`, `wsi_window_headless.cpp` | `wsi::foregroundWindow` |
| `src/winemetal/winemetal.h` | `wmtcmd_render_setsamplerstate`, `wmtcmd_blit_optimize_contents`, and the appended `WMTRenderCommandSetBlendFactor` / `SetFragmentSamplerState` / `SetVertexTexture` / `SetVertexSamplerState` and `WMTBlitCommandOptimizeContentsForGPUAccess` enumerators |

The guest-window fix in `src/dxmt/dxmt_buffer.cpp` (`Buffer::allocate`'s
`#ifdef __i386__` `CpuPlaced`) is 125hz's own work (for Madeira): the reference has no
equivalent, because it does not have a shifted guest window to satisfy.

The `[d3d9-census]` instrumentation (WOW64_DESIGN.md §8.4) is 125hz's own
work (for Madeira) under GPL-3.0-or-later, and the reference has no equivalent. New files:
`src/d3d9/gen_d3d9_census.py`, `src/d3d9/d3d9_census.{hpp,cpp}` and the
generated `src/d3d9/d3d9_census_names.h`. Added to files imported from the tag:

| Path | What was added |
|---|---|
| `src/d3d9/d3d9_{buffer,cube_texture,device,interface,query,shader,state_block,surface,swapchain,texture,vertex_declaration,volume,volume_texture}.cpp` | one `#include "d3d9_census.hpp"` and one generated `D3D9_CENSUS(...)` / `D3D9_CENSUS_FRAME(...)` line at the top of each of the 317 `STDMETHODCALLTYPE` definitions, all emitted by `gen_d3d9_census.py`; plus three hand-placed histogram calls (`census::shaderConstF` in `d3d9_device.cpp`'s `Set{Vertex,Pixel}ShaderConstantF`, `census::lockBytes` in `d3d9_buffer.cpp`'s two `Lock`s) |
| `src/d3d9/meson.build` | `d3d9_census.cpp` in `d3d9_src` |

The empty unix-call slot the §8.4 benchmark times (`_d3d9_nop` at slot 150,
`WMTNop`, `struct unixcall_d3d9_nop`, and the `gen_remote_guard.py` `LOCAL_OK`
entry, in `src/winemetal/`) is likewise 125hz's own work (for Madeira); it exists only to
be measured and has no upstream counterpart.

The `Reserved*` enumerators alongside those appended command types, the
`_MTLRenderCommandEncoder_encodeCommands` / `_MTLBlitCommandEncoder_encodeCommands`
cases that decode them, and `Texture::fullView`'s mapping onto this fork's view-0
model are 125hz's own work (for Madeira): the reference expresses them differently (a wider
command set, and a `TextureViewKey` carrying a descriptor rather than an index).

Everything else in the D3D9 path — the guest-window pointer conversions, the
32-bit dispatch-table variants, the iOS build stages — is 125hz's own work (for Madeira)
under GPL-3.0-or-later.

Where a file contains both, the file as a whole may only be distributed under
terms compatible with GPL-3.0-or-later, because the GPL-covered contributions
cannot be separated from it. The underlying upstream code remains available
under MIT **from upstream**, and nothing here withdraws that.

### The native ARM64 D3D9 frontend (`DXMT_MADEIRA`, WOW64_DESIGN.md §8)

125hz's own work (for Madeira) under **GPL-3.0-or-later**; the reference has no
equivalent, because it has no shim, no guest window and no arena. New files:

| Path | What it is |
|---|---|
| `src/util/util_madeira_compat.h` | real `GetCurrentThreadId` / `SwitchToThread` / `SetThreadPriority` / `GetCurrentProcessId` and explicit sentinels, replacing `util_win32_compat.h`'s warn-and-fail stubs in this mode (§8.2(d)) |
| `src/util/wsi_platform_madeira.cpp` | the HOST aligned allocator |
| `src/util/wsi_window_madeira.{hpp,cpp}` | the per-HWND client-size cache and the headless-shaped fullscreen answers |
| `src/d3d9/d3d9_guest_alloc.hpp` | `dxmt::guest_alloc`/`guest_free`/`guest_calloc`, defined to `wsi::aligned_malloc`/`aligned_free` off-Madeira (§8.2(c)) |
| `src/d3d9/d3d9_madeira_window.hpp` | the `madeira_window_*` seam the user32 work leaves through |
| `src/d3d9/unix/d3d9_unix_glue.h` | the pointer macros and NTSTATUS vocabulary the generated unix entries require |
| `src/d3d9/unix/d3d9_native_glue.cpp` | the handle table (and the object-identity map over it), the per-guest-process teardown, the guest arena and sub-allocator, the four input scanners, the window seam, the three transport hooks, the `[d3d9-native-census]` crossing counters, and the six per-method hooks whose shape is not mechanical |
| `src/d3d9/unix/d3d9_native_gen.inc` | generated by `src/d3d9shim/gen_d3d9_thunks.py`: the other 314 per-method hooks, each one a lookup, a forward to the `MTLD3D9*` object and a `catch (...)` |

Changes to files imported from the tag, every one gated on `DXMT_MADEIRA` so
a diff against `v0.4-d3d9` stays readable (§8.9 risk 2):

| Path | Gate sites | What changes |
|---|---|---|
| `src/util/util_win32_compat.h` | `:10` | hands the whole surface to `util_madeira_compat.h` |
| `src/util/wsi_monitor_headless.cpp` | `:19`, `:43` | `getScreenSize` answers from the client-size cache instead of `::GetSystemMetrics` |
| `src/dxmt/dxmt_buffer.cpp` | `:171` | the `CpuPlaced` arm becomes `__i386__ && !DXMT_MADEIRA` — natively there is no guest in that path, so the flag would only add a malloc and a copy |
| `src/dxmt/dxmt_ring_bump_allocator.hpp` | `:25` | same, for the 8 MB `kStagingBlockSize`: reverts to the 32 MB block that suits every other 64-bit target |
| `src/d3d9/d3d9.cpp` | `:12` | includes `util_madeira_compat.h` for `DWORD_PTR` |
| `src/d3d9/d3d9_multithread.hpp` | `:23` | same, for `GetCurrentThreadId` / `SwitchToThread` / `YieldProcessor` |
| `src/d3d9/d3d9_interface.cpp` | `:12`, `:995` | the zero-extent fallback uses `wsi::getWindowSize` rather than leaving the extent at 0 as the upstream `!_WIN32` arm does |
| `src/d3d9/d3d9_device.cpp` | `:1972-2018`, `:2033-2063`, `:2066-2121`, `:2176-2191`, `:2204-2233`, `:2251-2296`, `:2306-2338` | the user32 blocks — fullscreen restyle, the focus-window subclass and its wndproc, the activation minimize and reposition — leave through the `madeira_window_*` seam; the device-state half of every one of them stays |
| `src/d3d9/d3d9_device.cpp` | `TestCooperativeLevel` (not gated) | drops `LockDevice()`, exactly as `MTLD3D9Query::GetDataSize` already does and for the same reason: everything it reads is `const` or an atomic, and log 41 measured 809 calls per frame. Generic (DXVK's `TestCooperativeLevel` takes no lock either), so it is not behind `DXMT_MADEIRA` |

The allocator split's call sites are **not** gated, on purpose: off-Madeira
`guest_alloc` is `wsi::aligned_malloc`, so `d3d9_buffer.cpp`,
`d3d9_surface.cpp`, `d3d9_swapchain.cpp`, `d3d9_texture.cpp`,
`d3d9_cube_texture.cpp`, `d3d9_device.cpp` and `d3d9_mem.cpp` keep their exact
current behaviour on every other target and the diff stays one identifier per
site.

### The i386 D3D9 shim (`src/d3d9shim/`, WOW64_DESIGN.md §8.5)

The shim is a second, separate module: `d3d9.dll` on the i386 farm is now the
shim, and the emulated frontend above ships beside it as `d3d9-emulated.dll`.
One file name, two provenances, so they are recorded separately.

125hz's own work (for Madeira) under **GPL-3.0-or-later**. New files:

| Path | What it is |
|---|---|
| `src/d3d9shim/d3d9_api.py`, `gen_d3d9_thunks.py` | the single description of the boundary and its generator |
| `src/d3d9shim/d3d9shim_ops.h`, `d3d9shim_objects_gen.h`, `d3d9shim_thunks.c` | generated from it (the 320 vtable bodies, the 15 vtables, the parameter blocks and mirrors) |
| `src/d3d9/unix/d3d9_native_hooks.h`, `d3d9_unix.c`, `d3d9_unix_table.c`, `d3d9_native_gen.inc` | generated from the same description: the unix half of the boundary |
| `src/d3d9shim/d3d9shim_object.{c,h}` | the guest-side object model: header, vtables, identity tables, refcounts, `QueryInterface`, the shadow state |
| `src/d3d9shim/d3d9shim_arena.c` | the guest arena — `VirtualAlloc`'d chunks registered with the native sub-allocator (§8.2(c)) |
| `src/d3d9shim/d3d9shim_lock.c` | the `D3DCREATE_MULTITHREADED` recursive spinlock (§8.2(d)) |
| `src/d3d9shim/d3d9shim_custom.c` | the eleven custom slot bodies and the two cursor bodies |
| `src/d3d9shim/d3d9shim_main.c` | `DllMain`, the twelve exports, the unix-call transport and the `madeira-d3d9.txt` A/B knob |
| `src/d3d9shim/d3d9.def`, `meson.build` | the export list (names **and** ordinals, matching `src/d3d9/d3d9.def`) and the i386-only build |

**Three blocks were moved VERBATIM out of the imported frontend** and keep
their LGPL-2.1-or-later licence and David Acevedo's authorship, exactly as
above. They are the same code, relocated
because it has to run on the guest's own thread; each carries the note in its
file header:

| Moved into | From | What |
|---|---|---|
| `src/d3d9shim/d3d9shim_main.c` | `src/d3d9/d3d9.cpp` (`D3DPERF_*` and `DebugSet*`, the block §8.9-1 calls `:44-67`) | the seven `D3DPERF_*` entry points and the PIX nesting counter, plus `DebugSetLevel`/`DebugSetMute` |
| `src/d3d9shim/d3d9shim_main.c` | `src/d3d9/d3d9.cpp` (the block §8.9-1 calls `:85-316`) | the whole `Direct3DShaderValidatorCreate9` state machine: its message ids, vtable, `Begin`/`Instruction`/`End` and the stuck-error behaviour the wine d3d9 test pins against native |
| `src/d3d9shim/d3d9shim_fpu.c` | `src/d3d9/d3d9_device.cpp` (`static setupFpu()`, the block §8.9-1 calls `d3d9_device.cpp:512-521`) | the x87 control-word reprogram and the comment explaining the mask |

Both files were translated from C++ to C — `std::atomic` became the
`Interlocked*` intrinsics, `new`/`delete` became `HeapAlloc`/`HeapFree`, and
the namespace disappeared — without changing any observable behaviour. The
line numbers above are the ones WOW64_DESIGN.md §8.9-1 records; the blocks
have since shifted, and were re-located by content.

`src/d3d9shim/d3d9shim_window.c` is a **reshaping** rather than a move: the
fullscreen restyle, the focus-window subclass and its wndproc, and the cursor
realisation come from the same `d3d9_device.cpp` blocks (`enterFullscreenWindow`,
`leaveFullscreenWindow`, `focusWindowProc`, `hookFocusWindowProc`,
`unhookFocusWindowProc`, `SetCursorProperties`, `SetCursorPosition`,
`ShowCursor`), rewritten from C++ members over `MTLD3D9Device` into C functions
over `struct d3d9shim_device_extra`, with the device-state half of each left
behind on the native side. `d3d9shim_custom.c`'s `GetDC`/`ReleaseDC` are the
same relationship to `d3d9_surface.cpp`'s, including the
`D3DKMT_CREATEDCFROMMEMORY` declaration the toolchain ships no header for.
Those files carry the same provenance note.

`src/d3d9shim/d3d9shim_object.c`'s `d3d9_transform_index` and
`texture_stage_to_slot` are two-line ports of `d3d9_matrix.hpp`'s
`transform_index` and the anonymous-namespace helper at `d3d9_device.cpp`'s
`GetTexture`; same provenance, noted at the functions.

### The `IDirect3DQuery9::GetData` poll fix (WOW64_DESIGN.md §7, §8.4)

125hz's own work (for Madeira) under GPL-3.0-or-later; the reference has no equivalent
(it spins). The `[d3d9-census]` measurement of a 32-bit title showed
`GetData` as the single busiest vtable slot in the frontend at ~85.7k calls
per frame, the application using an `EVENT` query as a GPU fence and
busy-polling it. Three changes, all generic DXMT behaviour with no
application-specific condition anywhere:

| Path | What was changed |
|---|---|
| `src/dxmt/dxmt_command_queue.{hpp,cpp}` | `CommandQueue::WaitCPUFenceBounded(seq, timeout_ns)` — the bounded, cooperative counterpart of `WaitCPUFence`, for a caller that may not block |
| `src/d3d9/d3d9_query.{hpp,cpp}` | `m_flushed_since_issue` (the forward-progress command-buffer submit is now one-off per `Issue(D3DISSUE_END)` instead of re-evaluated on every poll), `m_polls_since_issue` / `m_issue_ns` / `kPollsBeforePark` / `kPollParkNanos` and the capped park in `GetData` around `getDataImpl`, `notePollComplete`, the lock-free `GetDataSize`, and `getDataImpl` calling the inline `d3d9_query_data_size` instead of the virtual override |
| `src/d3d9/d3d9_census.{hpp,cpp}` | the `[d3d9-query]` instrument: `census::query{Issued,Flushed,Poll,Completed}` and the two-line per-window report (`reportQueries`, `qline`). Hand-placed in one class, so `gen_d3d9_census.py` neither emits nor checks it and `d3d9_census_names.h` is unchanged |

## Why

The intent is that derivatives of this work which are *distributed* remain open
source. MIT permits a proprietary derivative; the GPL does not. MIT is
GPL-compatible, so combining them this way is permitted.

Three limits, stated plainly rather than left implied:

- The GPL constrains **distribution**. It does not restrict private
  modification, internal use, or a separate program that merely invokes this
  one.
- **Modifications published earlier, while this repository presented itself as
  MIT, were granted under MIT. That grant cannot be revoked.** Only
  contributions made from 2026-08-28 onward are GPL-only. Anyone who already has a
  copy keeps their MIT rights to it.
- It cannot stop anyone independently reimplementing the same ideas.

## Contributions taken from Madeira's DXMT fork after 2026-10-15

Commits of Madeira's DXMT fork (`willfaust/dxmt`, branch `ios-port`) that this fork took after the two forks diverged on 2026-10-15,
or just before it where this fork did not yet have them, with the authors kept in the commit history. Madeira accepts contributions under
`CONTRIBUTING.md` (GPL-3.0-or-later with the Madeira Converter Exception) and the copyright stays with the authors; code in
`src/d3d9/` sits in the LGPL-2.1-or-later import described above and is offered under that import's terms. The first hash is the commit
in this fork, the second the same commit in Madeira's fork. The pin moved to them on 2026-11-05.

- **125hz**: `840a301288d` (`d8894f4f8ea`), `6a82662c7a0` (`a828d75d257`) and `3940206bcc8` (`19ea6911700`), 2026-10-27, pipelines kept
  in Metal binary archives of our own, compiled once and kept across builds under a size cap (`src/winemetal/unix/winemetal_unix.c`);
  `8dca0db5ebd` (`1f617cd5bbe`), 2026-11-01, frame generation follows one layer and never waits on its lock.
- **Ixion**: `a7989dd2fdd` (`880241a2022`) and `970c92f6896` (`4842a041130`), 2026-10-24, Direct3D 9 dynamic buffers locked in place
  and direct-mapped buffers in cached memory (`src/d3d9/d3d9_buffer.cpp`, `d3d9_buffer.hpp`, `d3d9_buffer_map.hpp`).
- **alantangok**: `55e1e5aebab` (`aa7f5ccff95`) and `da328834976` (`0ec3585ad0f`), 2026-10-18, Direct3D 9 state blocks keep unrecorded
  sampler and texture stage states, and unused fixed-function light uniforms are initialised (`src/d3d9/d3d9_state_block.cpp`,
  `d3d9_state_block_changes.hpp`, `d3d9_device.cpp`, `tests/d3d9/stateblock_recording.c`, `tests/d3d9/check_ffp_light_upload.py`).
- **125hz**, taken 2026-11-14 (willfaust/Madeira#575, willfaust/dxmt#55): `51768d0dc34` (`e82c8646037`), 2026-11-04, Direct3D 9 luminance
  formats as render targets, and `3616bde03fe` (`3d62913b75f`), 2026-11-05, which keeps them out of StretchRect conversions
  (`src/d3d9/d3d9_format.cpp`, `d3d9_interface.cpp`); this fork makes the first one opt-in (`MADEIRA_D3D9_LUMINANCE_RT=1`).

### Taken on 2026-11-14

More commits of Madeira's DXMT fork, from its branches `ios-port` and `codex/dxmt-consolidation`, on the same terms. Here the hash is
the commit in Madeira's fork; this fork's commit has the same subject and author. Where this fork changes a default, the next commit,
by BCD, says so.

- **spitefulowl**: `96a6711f1` (2026-10-07), the shader object airconv returns is dropped after reflection until a variant needs it
  (`src/d3d11/d3d11_pipeline_cache.cpp`). Here the drop is opt-in (`d3d11.keepShaderIR=0`).
- **Mattieus-sudo**: `0b28f9ff` (2026-10-16) with the comment of `98d54419` (2026-10-19), opt-in late readback for tiny Direct3D 9
  render-target readbacks (`src/d3d9/d3d9_device.cpp`).
- **meshoklv**: `988c6335` and `d811847f` (2026-10-20), a shader resource view made for "all mips" reports the resolved count, and the
  GS/TS draw-argument marshal loops advance (`src/d3d11/d3d11_resource.hpp`, `src/dxmt/dxmt_command.metal`); `a4d8ab22` and `dfd523ef`
  (2026-10-21), the opt-ins `DXMT_CMDLIST_KEEP_BLOCK` and `DXMT_DYN_KEEP` (`src/d3d11/d3d11_context_impl.cpp`,
  `src/dxmt/dxmt_ring_bump_allocator.hpp`, `src/dxmt/dxmt_dynamic.cpp`).
- **insertfloppy**: `f25e5568` (2026-10-26), `d3d9.customDriver` (`src/d3d9/d3d9_interface.cpp`).
- **125hz**: `43d07629` (2026-10-09), the kill switch of the 64-bit Direct3D 9 frontend (`src/d3d9/d3d9.cpp`); `91cf47a3` (2026-10-12),
  DXGI swap chains for Direct3D 12 devices that present through Vulkan (`src/dxgi/dxgi_swapchain_vk.cpp`, `dxgi_factory.cpp`; the
  interface declarations in `dxgi_vk_interfaces.h` are vkd3d-proton's, LGPL-2.1-or-later, Copyright 2020 Joshua Ashton for Valve
  Software, header kept).
- **intraducine**: `ebb9189f` and `7bb5e807` (2026-10-28) with `1aab69fd` (2026-11-11), Direct3D 11 textures shared inside the
  process and lossless compression kept on colour typeless textures (`src/d3d11/d3d11_texture_device.cpp`,
  `src/d3d11/d3d11_resource_helper.cpp`, `src/dxmt/dxmt_texture.cpp`, `dxmt_texture.hpp`, `tests/dx11/`). Both adapt the Playport
  authors' work (`playportdev/playport` commit `412de5f8c0bd`), who keep the copyright in their changes: see `docs/playport-port.md`.
  Here both are opt-in (`MADEIRA_D3D11_LOCAL_SHARE=1`, `DXMT_TYPELESS_COMPRESSION=1`). Also the harness
  `tests/d3d9/check_dynamic_rename_wait.py` of `0a690ad7` (2026-10-27), written for the rename drain Madeira took from this fork.

### Fixes taken from upstream DXMT on 2026-11-14

Four one-line fixes of upstream DXMT (`3Shain/dxmt`, Copyright Feifan He for CodeWeavers), taken as they are with the author kept;
the hash is upstream's. Upstream DXMT is MIT up to its v0.80 (2026-04-23) and LGPL-2.1-or-later after it (`COPYING.LIB` here is that
licence's text), and each line stays under upstream's terms at its commit: `aeb5fa67` (2026-04-01, MIT; a state restore bound the
output merger's UAVs to the compute stage, `src/d3d11/d3d11_context_impl.cpp`); `6251cffd` (2026-04-27; a sampler's anisotropy is
clamped to 1..16, `src/d3d11/d3d11_state_object.cpp`); `32c30a88` (2026-07-17; Direct3D 10's DrawIndexedInstanced passed the start
index as the start instance) and `e4f868dc` (2026-10-02; IAGetIndexBuffer wrote the null to its parameter instead of through it),
both in `src/d3d10/d3d10_device.cpp`.

Two more of upstream DXMT's lines are in `src/dxmt/dxmt_command.metal` through meshoklv's backport `d811847f` above, both from
after v0.80 and so LGPL-2.1-or-later at their commits: the increment of the GS/TS draw-argument marshal loops (`aadf0fbb`,
2026-04-27) and the zero-size guard in the same two functions (from `46911d73`, 2026-04-27, 3Shain/dxmt issue #200).

### Fixes taken from upstream DXMT on 2026-12-23

Four fixes of upstream DXMT (`3Shain/dxmt`, Copyright Feifan He for CodeWeavers), with the author kept; the hash is upstream's. All
are from after v0.80 and so LGPL-2.1-or-later at their commits: `f9beaea3` (2026-10-05; a clear pass takes the size of the mip level it
clears, `src/dxmt/dxmt_context.cpp`); `830eb419` (2026-10-05; 32 vertex buffer slots instead of 16,
`src/d3d11/d3d11_context_state.hpp`); `e94c312f` (2026-10-06, Marc-Aurel Zent; ResizeTarget lets go of the swap chain's lock before it
resizes the window, `src/d3d11/d3d11_swapchain.cpp`); `9839e55f` (2026-10-26; the return point of a shader function call is read before
the call is overwritten, `src/airconv/dxbc_converter_cfg.cpp`). The first three are on `bcd/d3d11-src` too, the first on `bcd/d3d9-x64`.

### Taken from Madeira's DXMT fork on 2026-12-29

- **camhoc**: part of `759cc8db271` (`camhoc/dxmt`, 2026-12-28), `nvapi64.dll` stays loaded after it answered that there is no NVIDIA card
  (`src/nvapi/nvapi.cpp`), on the terms of the commits taken on 2026-10-15 and later.

### Taken from Madeira's DXMT fork on 2026-12-30

- **camhoc**: part of `2f3a076ed1b` (`camhoc/dxmt`, 2026-12-29), the native Direct3D 9 frontend answers `GetAdapterMonitor` with user32's monitor
  (`src/d3d9shim`), on the terms of the commits taken on 2026-10-15 and later.

## Contributing

Contributions are accepted under **GPL-3.0-or-later**. See `CONTRIBUTING.md`.

## Additional permission for the Apple Metal Shader Converter (adopted 2026-09-24)

The Madeira-authored modifications and new files in this repository (the
commits by Will Faust) are offered under GPL-3.0-or-later **with** the
following additional permission, reproduced here in full so this grant is
self-contained. Upstream code keeps its own licence and notices and needs
no exception. Prepared 2026-09-16; the copyright holder adopted it on
2026-09-24, as recorded in the adoption line of the top-level Madeira
repository's LICENSE-EXCEPTION.md, before any public push.

The modifications and new files contributed by 125hz (the commits signed off
by 125hz) are offered on the same terms: GPL-3.0-or-later with the
additional permission below. New files written by 125hz say
`Copyright 2026 125hz` in their headers. One value in those commits was
taken from elsewhere: the 8 MB i386 staging block size in
`src/dxmt/dxmt_ring_bump_allocator.hpp` is the value the `v0.4-d3d9` tree
of `https://github.com/dacevedo12/dxmt` (David Acevedo, LGPL-2.1-or-later)
uses for its i386 build; the code around it is 125hz's.

### Madeira Converter Exception, version 1 (of 2026-09-16; in effect from the adoption recorded in the top-level LICENSE-EXCEPTION.md)

Additional permission under GNU GPL version 3 section 7.

If you modify this Program, or any covered work, by linking or combining it
with the Apple Metal Shader Converter dynamic library
(libmetalirconverter.dylib, in any version) or with Apple's Metal,
Foundation, CoreGraphics, QuartzCore, UIKit, AppKit and related system
frameworks, or with modified versions of those libraries, the licensors of
this Program grant you additional permission to convey the resulting work.
Corresponding Source for a non-source form of such a combination shall
include the source code for the parts of the Program used in the
combination, but need not include the source code of those Apple libraries.
This permission does not extend to those libraries, which remain subject to
Apple's own licence terms. You may remove this additional permission from
copies you convey, as GPL-3.0 section 7 allows.

## Changes from BCD's build-time scripts

BCD 0.1.1023 (https://github.com/ssig33/bcd-games, commit `d1415bbc`) changed this tree at build time with scripts in its
`tools/`. Each of those changes is a commit here whose message ends with `Origin: tools/<script> of BCD 0.1.1023`. Under
each script are its commits and its header as it stood in BCD 0.1.1023. A script without a header carried none; that
repository's `LICENSE`, `LICENSE-EXCEPTION.md` and `LICENSE-BCD.md` apply to it. Third-party portions are also listed in
that repository's `THIRD-PARTY-NOTICES.md`.

- `patch-airconv-d9-psize-topology.py`: `1ec14448fb` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-airconv-dec3n.py`: `80d5516267` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-airconv-float-experiments.py`: `e343921fbf` (`bcd/main`)
- `patch-airconv-gow-experiments.py`: `8af921d1fe` (`bcd/main`)
- `patch-airconv-gs-input-siv.py`: `21fddc59c8` (`bcd/main`)
- `patch-airconv-gs-instance-id.py`: `011196f70e` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-d3d11-src-all-arch.py`: `e13ce94ec6` (`bcd/d3d11-src`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-d3d11-src-lsfg-bridge.py`: `b78dca08fc` (`bcd/d3d11-src`)

  > SPDX-License-Identifier: GPL-3.0-or-later
  > Copyright (C) 2026 The Porthole authors. The file this script writes (d3d11_lsfg_bridge.cpp) and the code it puts into
  > d3d11_fence.cpp, d3d11_fence.hpp and d3d11.def were taken from https://github.com/tylerkaska112/Porthole (commit 99ec315:
  > patches/0191-lossless-scaling-d3d12-bridge-dxmt.patch) under GPL-3.0-or-later with the Madeira Converter Exception. Modified by
  > BCD (thebcd69), November 2026: made a patch script for d3d11-src.dll's copy of the sources. See THIRD-PARTY-NOTICES.md.

- `patch-d3d11-src-metallib.py`: `fe1ef75879` (`bcd/d3d11-src`), `3a0c1e5170` (`bcd/d3d9-x64`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxgi-composition.py`: `95f9659563` (`bcd/dxgi-src`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxgi-modes-any-bpp.py`: `7872a5d41c` (`bcd/dxgi-src`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-airconv-unhandled-op.py`: `da97e57bfb` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-bc-half.py`: `32ad2d598a` (`bcd/d3d11-src`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-buffer-rtv.py`: `ba7cfe8d27` (`bcd/d3d11-src`), `9d918718d2` (`bcd/main`)
- `patch-dxmt-copy-structure-count.py`: `d692761540` (`bcd/d3d11-src`), `69263c1846` (`bcd/main`)
- `patch-dxmt-d11-graphics-pso-failed.py`: `c4a74fb86c` (`bcd/d3d11-src`), `874a40457a` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d11-local-share-nomach.py`: `42c935d3d7` (`bcd/d3d11-src`), `1d2edfb5b3` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d11-query-park.py`: `e9b8da535c` (`bcd/d3d11-src`), `27a16fea63` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.
  > Portions copyright 2026 Dragooon: code taken from https://github.com/willfaust/dxmt (pull request #58, commit 3dacbe5b: parking a burst of
  > GetData polls on an event query) under GPL-3.0-or-later with the Madeira Converter Exception and modified for BCD in November 2026.
  > BCD's terms above do not apply to those lines. See THIRD-PARTY-NOTICES.md.

- `patch-dxmt-d11-query-stuck.py`: `b174ed52ab` (`bcd/d3d11-src`), `718efee561` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d11-swapchain-rotation.py`: `8923f97414` (`bcd/d3d11-src`), `b066037e35` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d3d11-blend-state.py`: `a8efffe738` (`bcd/d3d11-src`), `e2d50b6716` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d3d11-fault-info.py`: `76564881d4` (`bcd/d3d11-src`), `565203acf6` (`bcd/main`)
- `patch-dxmt-d3d9-query-park.py`: `34c15f6a51` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-batch-safety.py`: `f5c09a066c` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-ib-range.py`: `5512f31e3b` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-lock-stats.py`: `88dc7480f6` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-query-stuck.py`: `1ebdfb8566` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-sm3-vs-interface.py`: `00d240aefd` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-texfmt-log.py`: `44b80cbe70` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-d9-vb-range.py`: `d281564451` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-frames-made.py`: `8ffe398d0a` (`bcd/d3d11-src`), `cd9701dd4e` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-fullscreen-extent.py`: `ae1c946b9a` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-internal-texture-limit.py`: `1c6bc16a05` (`bcd/d3d11-src`), `239f5d8c72` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply. See LICENSE-BCD.md.

- `patch-dxmt-layer-format.py`: `c1ef194285` (`bcd/d3d11-src`), `47852a9679` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-lsfg.py`: `cc76c4174c` (`bcd/d3d11-src`), `b123b13819` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-or-later
  > Copyright (C) 2026 The Porthole authors. The file this script writes (d3d11_lsfg.hpp) and the code it puts into
  > d3d11_swapchain.cpp were taken from https://github.com/tylerkaska112/Porthole (commit 99ec315: patches 0189, 0191 and 0197)
  > under GPL-3.0-or-later with the Madeira Converter Exception. Modified by BCD (thebcd69), November 2026: made a patch script,
  > BCD's folder in the prefix, the log marker, and the present state of a frame without generated frames is taken where it always
  > was. The pass layout in d3d11_lsfg.hpp follows lsfg-vk 1.0.0 (MIT, Copyright (c) 2025 lsfg-vk; LICENSES/MIT-lsfg-vk.txt).
  > See THIRD-PARTY-NOTICES.md.

- `patch-dxmt-metal-atomics.py`: `546cfd6639` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 Paulo Eduardo Correa (pauloec); thebcd69/bcd-games#43
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.
  > Taken from thebcd69/bcd-games pull request #43 by Paulo Eduardo Correa (2026-11-04). Modified by BCD (thebcd69), 2026-11-11: --if-needed.
  > Portions copyright 2026 Henrique Rocha (iqui27): the iPhone Duo tabletop pose, from thebcd69/bcd-games pull request #31; GPL-3.0-only, modified for BCD in November 2026. See THIRD-PARTY-NOTICES.md.

- `patch-dxmt-srv-getdesc-mips.py`: `b8974bbe7f` (`bcd/d3d11-src`), `917e829e62` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-tess-pso-failed.py`: `f768ef3cbb` (`bcd/d3d11-src`), `f936ed2fab` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-texture-limit.py`: `2cca1e4ad9` (`bcd/d3d11-src`), `e91e065856` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-update-subresource-staging.py`: `bf80926898` (`bcd/d3d11-src`), `c6acece1eb` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-view-private-ref.py`: `af1637174c` (`bcd/d3d11-src`), `e6f454a6d3` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-wsi-tiny-fullscreen.py`: `38f6629f43` (`bcd/d3d11-src`), `bc038dc858` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-dxmt-x64-swapchain-entry.py`: `561a9e4328` (`bcd/d3d11-src`), `5c11de3169` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-or-later
  > Copyright 2026 Bogdan Seniuc
  > Taken by BCD (thebcd69) from https://github.com/thebcd69/bcd-games (pull request #55 by bogsen), November 2026. See THIRD-PARTY-NOTICES.md.

- `patch-winemetal-buffer-errors.py`: `a6bcf264ce` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-cache-spi-weak.py`: `2647d6a112` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-ctl-gpu-time-wow64.py`: `22945932b0` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-frame-ring.py`: `188ff06a7b` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-framegen-ios26.py`: `50784d7cd7` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-framegen-live.py`: `35494d7140` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > Portions copyright 2026 The Porthole authors: code taken from https://github.com/tylerkaska112/Porthole (commit 99ec315, patches 0135 to 0138)
  > under GPL-3.0-or-later and modified for BCD in November 2026. See THIRD-PARTY-NOTICES.md.

- `patch-winemetal-frames-made.py`: `f3d6e7ddfc` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-gl-present.py`: `d63f653a46` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-gpu-error-info.py`: `902c8a606d` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-gpu-span.py`: `68a329e8e2` (`bcd/main`)
- `patch-winemetal-gpu-stall.py`: `d57e4af3f8` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-gpu-trace.py`: `639f4550ab` (`bcd/main`)
- `patch-winemetal-headroom-zero.py`: `f7c19a90b3` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-heap-untracked.py`: `762365e9ab` (`bcd/main`)
- `patch-winemetal-lsfg-pacing.py`: `89b6d8093d` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-lum-probe.py`: `2af9db2e27` (`bcd/main`)
- `patch-winemetal-mtl-tex-fail.py`: `cc0045df32` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-pause-inactive.py`: `58795a9a75` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-postfx.py`: `6121596bd9` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-present-fx.py`: `7e093d287a` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > Portions copyright 2026 The Porthole authors: code taken from https://github.com/tylerkaska112/Porthole (commit 99ec315, patches 0189 and 0196)
  > under GPL-3.0-or-later and modified for BCD in November 2026. See THIRD-PARTY-NOTICES.md.

- `patch-winemetal-probe-safe-read.py`: `7f23e3edbc` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-readback-census.py`: `2ab64ad7aa` (`bcd/main`)
- `patch-winemetal-residency-lock.py`: `dcd04326a8` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

- `patch-winemetal-vt-interp.py`: `790b59c0fa` (`bcd/main`)

  > SPDX-License-Identifier: GPL-3.0-only
  > Copyright 2026 thebcd69 (BCD)
  > BCD Material: additional terms under GPL-3.0 section 7 apply; see LICENSE-BCD.md.

