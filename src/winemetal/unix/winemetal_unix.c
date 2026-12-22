#include <stdatomic.h>
#include "../../../../build/madeira_cfg.h"   /* ml1095: one config file */
#include <sys/mman.h>
#include <mach/vm_statistics.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
/* iOS lacks CGDirectDisplay: provide minimal stubs for single-display use. */
typedef uint32_t CGDirectDisplayID;
#define kCGNullDirectDisplay ((CGDirectDisplayID)0)
static inline CGDirectDisplayID CGMainDisplayID(void) { return 1; }
#else
#import <Cocoa/Cocoa.h>
#endif
#if !TARGET_OS_IOS
#import <ColorSync/ColorSync.h>
#endif
#import <CoreFoundation/CFRunLoop.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#if TARGET_OS_IOS
#include <objc/message.h>
#include <objc/runtime.h>
#else
#include "objc/objc-runtime.h"
#endif
#if TARGET_OS_IOS
/* iOS SDK omits bootstrap.h but the functions exist in libsystem. */
typedef char name_t[128];
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);
#else
#include <bootstrap.h>
#endif
#include <mach/mach_port.h>
/* ml1050: mach_absolute_time / mach_timebase_info / mach_wait_until for the
 * present limiter and the frame timers. */
#include <mach/mach_time.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "../airconv_thunks.h"

/* iOS-Madeira 2026-05-22 draw-call telemetry. Defined further down with
 * the present counter; forward-declared here so the draw command cases
 * (above the definition site in source order) can increment them. */
static _Atomic uint64_t g_madeira_draw_calls;
static _Atomic uint64_t g_madeira_draw_calls_at_last_log;

/* MADEIRA: the default of a behaviour switch on the unix side.
 *
 * This file serves 64-bit and 32-bit (WoW64) callers from one binary, so the
 * default is decided per caller rather than per build: ON for a caller in a
 * 32-bit pseudo-process (ios_wow_base() is its guest-window base) and OFF for
 * a 64-bit caller, which keeps upstream behaviour. The environment variable
 * forces it either way: "0" disables it for every caller, any other
 * non-empty value enables it for every caller. The PE-side counterpart is
 * dxmt::madeiraSwitch (util_madeira_switch.hpp). */
#if TARGET_OS_IOS
extern unsigned long ios_wow_base(void);
#endif
static inline int
madeira_switch_for_caller(const char *name) {
  const char *e = getenv(name);
  if (e && *e)
    return strcmp(e, "0") != 0;
#if TARGET_OS_IOS
  return ios_wow_base() != 0;
#else
  return 0;
#endif
}

/* iOS-Madeira ml1050: the [frame] critical-path breakdown.
 *
 * The storage, the accumulators and the reporter all live in
 * build/ntdll-unix/server_ios.c (see build/ntdll-unix/shims/ios_frame_stats.h
 * for the whole design); this file is one of the two producers.  Declared
 * extern here rather than by including that header because this translation
 * unit is compiled by build/dxmt-ios/build.sh, which does not carry the ntdll
 * shims include path -- exactly the way madeira_log_present_cadence() already
 * reaches ios_srv_wait_us further down.  Both halves are statically linked
 * into the one Madeira image, so these are ordinary intra-image symbols.
 *
 * Everything here is a no-op when the instrument is off; the `on` flag is
 * read through the accumulators, so this file never branches on it. */
extern void ios_frame_game_tick(void);
extern void ios_frame_encode_present(int skipped);
extern void ios_frame_drawable_wait(unsigned long long ns);
extern void ios_frame_gpu(unsigned long long gpu_ns, unsigned long long inflight);
/* madeira-bcd: [frame] GPU timeline (tools/patch-winemetal-gpu-span.py): the
 * buffer's GPUStartTime/GPUEndTime, whose union is the GPU's busy time. */
extern void ios_frame_gpu_span(double start_s, double end_s);
extern void ios_frame_note_display(int panel_hz, int intent_hz, int mode);
extern void ios_frame_limiter(unsigned long long ns);

/* Command buffers committed minus command buffers retired: the honest GPU
 * queue depth, which is the number the `[frame]` line reports as qdepth.  Both
 * ends are visible from this file and from nowhere else -- DXMT's own
 * chunk_ongoing counter is PE-side emulated state. */
static _Atomic uint64_t g_madeira_cmdbuf_inflight;
extern int ios_frame_stats_on;
extern void ios_frame_pass(unsigned kind, unsigned loads, unsigned stores, unsigned clears);

/* Whether THIS caller's [frame] hooks run: only while the instrument is on
 * (ios_frame_stats_on), and -- because this file serves 64-bit callers too --
 * by default only for a caller in a 32-bit (WoW64) pseudo-process, so a
 * 64-bit caller gets no completion handler and no hook calls unless
 * MADEIRA_FRAME_STATS is set to a non-0 value ("0" turns them off for
 * everyone). The environment is read once; the caller check is per call,
 * because one app process hosts 32-bit and 64-bit pseudo-processes side by
 * side. */
static int g_madeira_frame_env = -2;   /* -2 unread, -1 unset, 0 off, 1 on */
static inline int
madeira_frame_hooks_on(void) {
  int env;
  if (!ios_frame_stats_on)
    return 0;
  env = g_madeira_frame_env;
  if (env == -2) {
    const char *e = getenv("MADEIRA_FRAME_STATS");
    env = (e && *e) ? (strcmp(e, "0") != 0) : -1;
    g_madeira_frame_env = env;
  }
  if (env >= 0)
    return env;
#if TARGET_OS_IOS
  return ios_wow_base() != 0;
#else
  return 0;
#endif
}

typedef int NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001
#define STATUS_NOT_IMPLEMENTED 0xC0000002
/* MADEIRA (WOW64_DESIGN.md section 7.4, rule 4: no fake success): the 32-bit
 * variants below fail the call when an argument block cannot be converted, so
 * they need the two NT status values for that. */
#define STATUS_INVALID_PARAMETER 0xC000000D
#define STATUS_INVALID_ADDRESS 0xC0000141

/* ml762: remote backend. Included after the NTSTATUS/STATUS_* defines it uses
 * and before the first routed handler; the packer's include sits much further
 * down, past every handler this routes. */
#include "wmt_remote_client.h"

void
execute_on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

static NTSTATUS
_NSObject_retain(NSObject **obj) {
  /* Dispatch by TAG, not by mode. Guest-local objects legitimately exist in
   * remote mode; only a tagged handle names something on the host. */
  if (wmtr_enabled() && RM_IS_REMOTE((uint64_t)(uintptr_t)*obj)) {
    struct rm_arg_handle a = { (uint64_t)(uintptr_t)*obj };
    struct rm_ret_handle r;
    wmtr_buf_retain(a.handle);   /* ml820: no-op unless it is a registered buffer */
    /* The host returns the SAME handle; identity must not change under retain. */
    wmtr_call(RM_OP_RETAIN, &a, sizeof a, &r, sizeof r, 0);
    return STATUS_SUCCESS;
  }
  [*obj retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_release(NSObject **obj);
/* ml1155: WHICH object did we free? A command buffer's completion crashes in
 * objc_release of an already-freed object (IOGPUMetalCommandBufferStorageReset;
 * ph-valley04/05/14): something we release is released once too often. Every
 * release through here that drops the LAST reference is recorded (pointer and
 * class, lock-free ring); the Mach fault handler looks the crashing pointer up
 * (signal_arm64_ios.c ml1155), so the next crash names the object's class. */
struct wmt_rel_rec { uintptr_t p; const char *cls; };
static struct wmt_rel_rec g_wmt_rel[16384];
static volatile uint64_t g_wmt_rel_n;
__attribute__((visibility("default"))) const char *
madeira_wmt_released_class(uintptr_t addr, uint64_t *releases_ago) {
  uint64_t n = __atomic_load_n(&g_wmt_rel_n, __ATOMIC_RELAXED), i, lim = n > 16384 ? 16384 : n;
  for (i = 0; i < lim; i++) {
    const struct wmt_rel_rec *r = &g_wmt_rel[(n - 1 - i) & 16383];
    if (r->p == addr) { if (releases_ago) *releases_ago = i; return r->cls; }
  }
  return NULL;
}

/* ml1156: the ml1155 answer was an AGXG19FamilyBuffer our release freed, then
 * released again by a completing command buffer. A handle that is dead by the
 * time an encoder binds it would do exactly that (Metal retains the corpse, the
 * command buffer releases it at reset). So: remember every buffer our release
 * frees, forget it when a new buffer is created at that address, and check
 * every binding point; the first hits name the binding path. */
#include <os/lock.h>
#define WMT_FREED_SLOTS 65536
static uintptr_t g_wmt_freed[WMT_FREED_SLOTS];
static os_unfair_lock g_wmt_freed_lock = OS_UNFAIR_LOCK_INIT;
static volatile long g_wmt_stale_hits;
static inline unsigned wmt_freed_hash(uintptr_t p) { return (unsigned)((p >> 4) * 2654435761u) & (WMT_FREED_SLOTS - 1); }
static void wmt_freed_set(uintptr_t p, int add) {
  unsigned i, n;
  if (!p) return;
  os_unfair_lock_lock(&g_wmt_freed_lock);
  for (i = wmt_freed_hash(p), n = 0; n < 64; n++, i = (i + 1) & (WMT_FREED_SLOTS - 1)) {
    if (add) { if (g_wmt_freed[i] == p) break; if (g_wmt_freed[i] <= 1) { g_wmt_freed[i] = p; break; } }
    else { if (g_wmt_freed[i] == p) { g_wmt_freed[i] = 1; break; } if (!g_wmt_freed[i]) break; }
  }
  os_unfair_lock_unlock(&g_wmt_freed_lock);
}
#define wmt_stale_check(o, w) wmt_stale_check_p((uintptr_t)(o), (w))
static int wmt_stale_probe_on(void) {   /* ml1158: the ml1156 probe found its bug (ml1157); off unless madeira.cfg stale-probe = 1 */
  static int on = -1;
  if (on < 0) on = madeira_cfg_int("stale-probe", 0) ? 1 : 0;
  return on;
}
static void wmt_stale_check_p(uintptr_t p, const char *where) {
  const void *obj = (const void *)p;
  if (!wmt_stale_probe_on()) return; unsigned i, n; int hit = 0;
  if (!p) return;
  os_unfair_lock_lock(&g_wmt_freed_lock);
  for (i = wmt_freed_hash(p), n = 0; n < 64; n++, i = (i + 1) & (WMT_FREED_SLOTS - 1)) {
    if (g_wmt_freed[i] == p) { hit = 1; break; }
    if (!g_wmt_freed[i]) break;
  }
  os_unfair_lock_unlock(&g_wmt_freed_lock);
  if (hit) {
    long k = __atomic_add_fetch(&g_wmt_stale_hits, 1, __ATOMIC_RELAXED);
    if (k <= 48 || (k & (k - 1)) == 0) {
      uint64_t ago = 0; const char *cls = madeira_wmt_released_class(p, &ago);
      fprintf(stderr, "[wmt] ml1156 STALE %s: %p was freed by our release (%s, %llu releases ago); hit #%ld\n",
              where, obj, cls ? cls : "?", (unsigned long long)ago, k);
    }
  }
}

static NTSTATUS
_NSObject_release(NSObject **obj) {
  if (wmtr_enabled() && RM_IS_REMOTE((uint64_t)(uintptr_t)*obj)) {
    struct rm_arg_handle a = { (uint64_t)(uintptr_t)*obj };
    wmtr_buf_remove(a.handle);   /* ml820: retires only on the LAST guest reference */
    wmtr_call(RM_OP_RELEASE, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  /* ml820: a guest-local autorelease pool going away is the moment the host
   * objects it mirrored (command buffers, encoders) are released too. */
  if (wmtr_enabled() && [*obj isKindOfClass:[NSAutoreleasePool class]]) wmtr_pool_drain();
  if (*obj && [*obj retainCount] == 1) {   /* ml1155: this release frees it */
    uint64_t k = __atomic_fetch_add(&g_wmt_rel_n, 1, __ATOMIC_RELAXED) & 16383;
    g_wmt_rel[k].p = (uintptr_t)*obj; g_wmt_rel[k].cls = object_getClassName(*obj);
    if (wmt_stale_probe_on() && strstr(g_wmt_rel[k].cls, "Buffer")) wmt_freed_set((uintptr_t)*obj, 1);   /* ml1156 */
  }
  [*obj release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSArray_object(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_ARRAY_OBJECT, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(NSArray *)params->handle objectAtIndex:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSArray_count(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_ARRAY_COUNT, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(NSArray *)params->handle count];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCopyAllDevices(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_COPY_ALL_DEVICES, 0, 0, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)MTLCopyAllDevices();
  return STATUS_SUCCESS;
}

/* ml1042: THE VIDEO MEMORY BUDGET IS WHAT THIS PROCESS CAN AFFORD, NOT WHAT THE
 * GPU COULD ADDRESS.
 *
 * Everything DXGI tells an application about video memory (adapter
 * DedicatedVideoMemory, QueryVideoMemoryInfo.Budget) comes from this one number,
 * and it was Metal's recommendedMaxWorkingSetSize -- on a 12GB phone, most of
 * RAM. An engine budgets system RAM and video RAM as two separate pools: it
 * filled the 4GB of RAM we report (guest band 4070MB dirty) AND streamed
 * textures toward a multi-GB "VRAM" target (IOAccelerator 1983MB and climbing).
 * On this device those are the SAME pool, and the process has one limit. The
 * first run to reach the 3D benchmark sat at 8186MB with 1.5GB in the
 * compressor -- ~2 FPS, scene never finished streaming -- and was jetsammed.
 *
 * So: budget = process limit - the RAM we let the guest believe it has - what
 * our own runtime costs (JIT pool, FEX, Wine, host: ~2.5GB measured), floored at
 * 1GB, never above what Metal recommends. os_proc_available_memory() +
 * phys_footprint gives the real limit, including the Game Mode increase.
 * Documents/madeira-vram-mb.txt overrides the result outright. */
#include <os/proc.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
/* The process limit above can be larger than the device's RAM: an iPad with
 * 7644 MB of RAM measured 8192 MB, so nothing here ever saw a shortage and God
 * of War sat at an 8175 MB footprint with 4.4 GB compressed, drawing black
 * frames. Budgets therefore plan with min(limit, hw.memsize - what iOS keeps
 * for itself). madeira.cfg ram-reserve-mb = that reserve (default 1536; 0 =
 * plan with the limit alone). On a 12 GB phone the cap is above the limit and
 * nothing changes; nor on a 6 GB iPhone 13 Pro (5666 MB of RAM, a 4096 MB
 * limit: 5666 - 1536 = 4130). */
static uint64_t madeira_ram_cap(void) {
  static uint64_t cap = 1;   /* 1 = not computed yet */
  uint64_t c = __atomic_load_n(&cap, __ATOMIC_ACQUIRE);
  if (c == 1) {
    /* Computed into a local and published once: a concurrent caller never
     * sees a half-made 0 ("no cap"). Two first callers may both compute it. */
    uint64_t mem = 0; size_t len = sizeof mem;
    long long reserve = madeira_cfg_int("ram-reserve-mb", 1536); /* RAM left to iOS, MB; 0 = limit only */
    c = 0;
    if (reserve > 0 && !sysctlbyname("hw.memsize", &mem, &len, NULL, 0) && mem > ((uint64_t)reserve << 20))
      c = mem - ((uint64_t)reserve << 20);
    fprintf(stderr, "[wmt] RAM %llu MB, iOS reserve %lld MB -> memory cap %llu MB (madeira.cfg ram-reserve-mb; 0 = off)\n",
            (unsigned long long)(mem >> 20), reserve, (unsigned long long)(c >> 20));
    __atomic_store_n(&cap, c, __ATOMIC_RELEASE);
  }
  return c;
}
/* os_proc_available_memory(), lowered so that footprint + the result stays
 * within the cap. 0 when the limit is unknown. */
static uint64_t madeira_avail_memory(uint64_t foot) {
  uint64_t avail = (uint64_t)os_proc_available_memory(), cap = madeira_ram_cap();
  if (avail && cap && foot + avail > cap) {
    static int said;
    if (!said++)
      fprintf(stderr, "[wmt] process limit %llu MB is above the memory cap %llu MB: "
                      "the video budget, its trim and the mip clamp use the cap\n",
              (unsigned long long)((foot + avail) >> 20), (unsigned long long)(cap >> 20));
    avail = cap > foot ? cap - foot : (1ull << 20);
  }
  return avail;
}
/* The process limit a budget plans with: min(limit, cap). */
static uint64_t madeira_mem_limit(uint64_t foot) {
  uint64_t limit = (uint64_t)os_proc_available_memory() + foot, cap = madeira_ram_cap();
  if (cap && limit > cap) {
    madeira_avail_memory(foot);   /* logs the first lowering */
    limit = cap;
  }
  return limit;
}
static uint64_t madeira_ml1042_video_budget(uint64_t metal_recommended);
/* ml1075: DYNAMIC BUDGET. The number above is a one-off: the game read it once
 * and then grew its heap through a cutscene until jetsam (ph-rdr42: guest heap
 * 2.3 -> 4.0 GB, footprint 4.7 -> 7.9 GB, killed at 8.19). On Windows, DXGI's
 * budget MOVES under memory pressure and RAGE trims its texture pool when it
 * shrinks. So: once the process passes a high-water mark, shrink the advertised
 * budget 1:1 with the excess, floored at 768 MB, recomputed at most every 250 ms,
 * and count the queries -- if the count stays at one, the game does not poll and
 * this cannot help (the budget-change EVENT would be next). */
static uint64_t madeira_ml1075_dynamic_budget(uint64_t base) {
  static uint64_t last_ns, last_budget, last_logged; static unsigned long calls;
  struct timespec ts; uint64_t now;
  calls++;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  now = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
  if (last_budget && now - last_ns < 250000000ull) return last_budget;
  last_ns = now;
  {
    task_vm_info_data_t vmi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    uint64_t foot = 0, limit, high, budget = base;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vmi, &cnt) == KERN_SUCCESS) foot = vmi.phys_footprint;
    limit = madeira_mem_limit(foot);
    /* ml1103: madeira.cfg vram-trim-mb = distance below the kill line where the
     * trim starts (default 1536, the ml1075 value); 0 = never trim. ph-rdr56:
     * raising vram-mb to 3072 doubled the snow-scene frame rate, but in the city
     * the footprint reached 7.1 GB, this trim cut the budget to 2625 MB, and the
     * game went back to evicting and re-streaming (the pop-in). */
    { static long long trim_mb = -1; if (trim_mb < 0) { trim_mb = madeira_cfg_int("vram-trim-mb", 1536); if (trim_mb < 0) trim_mb = 1536;
        fprintf(stderr, "[wmt] ml1103 video budget trim starts %lld MB below the kill line (madeira.cfg vram-trim-mb; 0 = never)\n", trim_mb); }
      high = trim_mb ? (limit > ((uint64_t)trim_mb << 20) ? limit - ((uint64_t)trim_mb << 20) : 0) : ~0ull; }
    if (foot > high) budget = base > foot - high ? base - (foot - high) : 0;
    if (budget < (768ull << 20)) budget = 768ull << 20;
    if (budget > base) budget = base;
    if (!last_logged || (last_logged > budget ? last_logged - budget : budget - last_logged) >= (64ull << 20) || (calls % 5000) == 0) {
      fprintf(stderr, "[wmt] ml1075 video budget now %llu MB (base %llu, footprint %llu of %llu MB; %lu queries so far)\n",
              (unsigned long long)(budget >> 20), (unsigned long long)(base >> 20), (unsigned long long)(foot >> 20),
              (unsigned long long)(limit >> 20), calls);
      last_logged = budget;
    }
    last_budget = budget;
    return budget;
  }
}
static uint64_t madeira_ml1042_video_budget(uint64_t metal_recommended) {
  static uint64_t cached;
  if (cached) return madeira_ml1075_dynamic_budget(cached);

  uint64_t budget = 0;
  { long long mb = madeira_cfg_int("vram-mb", 0);   /* ml1095: madeira.cfg vram-mb = N */
    if (mb >= 256) budget = (uint64_t)mb << 20; }
  uint64_t limit = 0, foot = 0;
  if (!budget) {
    task_vm_info_data_t vmi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vmi, &cnt) == KERN_SUCCESS) foot = vmi.phys_footprint;
    limit = madeira_mem_limit(foot);
    const uint64_t guest_ram = 4096ull << 20;      /* what ml992 lets the guest see */
    const uint64_t overhead  = 2560ull << 20;      /* JIT pool + FEX + Wine + host, measured */
    budget = limit > guest_ram + overhead ? limit - guest_ram - overhead : 0;
    if (budget < (1024ull << 20)) budget = 1024ull << 20;
  }
  if (metal_recommended && budget > metal_recommended) budget = metal_recommended;
  cached = budget;
  fprintf(stderr, "[wmt] ml1042 video memory budget = %llu MB (process limit %llu MB, footprint now %llu MB, "
                  "Metal recommends %llu MB)\n",
          (unsigned long long)(budget >> 20), (unsigned long long)(limit >> 20),
          (unsigned long long)(foot >> 20), (unsigned long long)(metal_recommended >> 20));
  return madeira_ml1075_dynamic_budget(cached);
}

static NTSTATUS
_MTLDevice_recommendedMaxWorkingSetSize(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_DEVICE_MAX_WORKING_SET, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = madeira_ml1042_video_budget([(id<MTLDevice>)params->handle recommendedMaxWorkingSetSize]);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_currentAllocatedSize(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_ALLOCATED_SIZE, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle currentAllocatedSize];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_name(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    char buf[256]; uint32_t got = 0;
    if (wmtr_call(RM_OP_DEVICE_NAME, &a, sizeof a, buf, sizeof buf - 1, &got) == RM_OK) {
      if (got >= sizeof buf) got = sizeof buf - 1;
      buf[got] = 0;
      params->ret = (obj_handle_t)[[NSString alloc] initWithUTF8String:buf];
    } else {
      params->ret = (obj_handle_t)[[NSString alloc] initWithUTF8String:"remote device"];
    }
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle name];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_getCString(void *obj) {
  struct unixcall_nsstring_getcstring *params = obj;
  params->ret = (uint32_t)[(NSString *)params->str getCString:(char *)params->buffer_ptr
                                                    maxLength:params->max_length
                                                     encoding:params->encoding];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newCommandQueue(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_NEW_COMMAND_QUEUE, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newCommandQueueWithMaxCommandBufferCount:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSAutoreleasePool_alloc_init(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  if (wmtr_enabled()) wmtr_pool_begin();   /* ml820 */
  params->ret = (obj_handle_t)[[NSAutoreleasePool alloc] init];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandQueue_commandBuffer(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_COMMAND_BUFFER, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    wmtr_pool_push(params->ret);   /* ml820: autoreleased natively */
    return STATUS_SUCCESS;
  }
  {   /* madeira-bcd: DXMT fault info -- env.MADEIRA_DXMT_FAULT_INFO = 1 creates
       * command buffers with encoder execution status, so a GPU fault or hang
       * names its encoder (tools/patch-dxmt-d3d11-fault-info.py). */
    const char *fi = getenv("MADEIRA_DXMT_FAULT_INFO");
    if (fi && fi[0] == '1') {
      MTLCommandBufferDescriptor *desc = [MTLCommandBufferDescriptor new];
      desc.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
      params->ret = (obj_handle_t)[(id<MTLCommandQueue>)params->handle commandBufferWithDescriptor:desc];
      [desc release];
      return STATUS_SUCCESS;
    }
  }
  params->ret = (obj_handle_t)[(id<MTLCommandQueue>)params->handle commandBuffer];
  return STATUS_SUCCESS;
}

/* ml1174: GPU busy time for the performance overlay. While the overlay shows
 * GPU load, every committed command buffer gets a completion handler that adds
 * the part of its GPUStartTime..GPUEndTime not already covered by an earlier
 * buffer (the union, as DXMT's [gpu-perf] counts it). Off, nothing is attached.
 * Command buffers committed through the remote path (wmtr) are not counted. */
static _Atomic uint64_t g_fgl_busy_ns;   /* madeira-bcd: frame generation, live control: the meter's busy time, readable without its lock */
/* madeira-bcd: present-fx (tools/patch-winemetal-present-fx.py): presents noted on a command buffer and not yet made */
static _Atomic int g_pfx_pending;
static void madeira_pfx_after_commit(id<MTLCommandBuffer> cb);
static _Atomic int g_madeira_gpu_meter;
static os_unfair_lock g_gpu_meter_lock = OS_UNFAIR_LOCK_INIT;
static double g_gpu_meter_busy_s, g_gpu_meter_last_end;
static _Atomic uint64_t g_gpu_meter_cmdbufs;

void madeira_gpu_meter_enable(int on) {
  /* madeira-bcd: frame generation, live control: bit 0 is the overlay's, bit 1 the frame generation guard's */
  if (on) atomic_fetch_or_explicit(&g_madeira_gpu_meter, 1, memory_order_relaxed);
  else atomic_fetch_and_explicit(&g_madeira_gpu_meter, ~1, memory_order_relaxed);
}

/* Busy seconds so far and command buffers counted; both only grow. */
double madeira_gpu_meter_busy_seconds(void) {
  double v;
  os_unfair_lock_lock(&g_gpu_meter_lock);
  v = g_gpu_meter_busy_s;
  os_unfair_lock_unlock(&g_gpu_meter_lock);
  return v;
}

uint64_t madeira_gpu_meter_cmdbufs(void) {
  return atomic_load_explicit(&g_gpu_meter_cmdbufs, memory_order_relaxed);
}

static void madeira_gpu_meter_attach(id<MTLCommandBuffer> cmdbuf) {
  [cmdbuf addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
    double start = buffer.GPUStartTime, end = buffer.GPUEndTime;
    if (start <= 0.0 || end <= start)
      return;
    os_unfair_lock_lock(&g_gpu_meter_lock);
    if (start < g_gpu_meter_last_end)
      start = g_gpu_meter_last_end;
    if (end > start)
      g_gpu_meter_busy_s += end - start;
    if (end > g_gpu_meter_last_end)
      g_gpu_meter_last_end = end;
    atomic_store_explicit(&g_fgl_busy_ns, (uint64_t)(g_gpu_meter_busy_s * 1e9), memory_order_relaxed);   /* madeira-bcd: frame generation, live control */
    os_unfair_lock_unlock(&g_gpu_meter_lock);
    atomic_fetch_add_explicit(&g_gpu_meter_cmdbufs, 1, memory_order_relaxed);
  }];
}

/* madeira-bcd: gpu trace (tools/patch-winemetal-gpu-trace.py) -- opt-in GPU
 * frame trace, float-target value dumps and the MADEIRA_RP_LOAD experiment. */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <time.h>
static pthread_mutex_t madeira_gt_lock = PTHREAD_MUTEX_INITIALIZER;
static int madeira_gt_mode = -1;            /* -1 unread, 0 off, 1 on */
static double madeira_gt_start = 0, madeira_gt_every = 2.0;
static int madeira_gt_full_left = 3, madeira_gt_small_left = 450;
static double madeira_gt_t0, madeira_gt_next_full, madeira_gt_next_small;
static obj_handle_t madeira_gt_present_cb;
static volatile int madeira_gt_tracing;
static unsigned madeira_gt_frame, madeira_gt_lines;
/* madeira-bcd gpu-stall-v1 (round 624, Just Cause 3; tools/patch-winemetal-gpu-stall.py): MADEIRA_GPU_TRACE=slow=<ms>,... starts the
 * frame trace after 3 presents in a row more than <ms> apart instead of at a time. */
static double madeira_gt_slow_ms, madeira_gt_last_present;
static int madeira_gt_slow_run;

static int madeira_gt_on(void) {
  if (madeira_gt_mode < 0) {
    const char *e = getenv("MADEIRA_GPU_TRACE");
    double t = 0, s = 2.0;
    int n = 3;
    if (e && *e) {
      if (!strncmp(e, "slow=", 5))   /* madeira-bcd gpu-stall-v1: a slow frame starts the trace */
        madeira_gt_slow_ms = atof(e + 5) > 0 ? atof(e + 5) : 0;
      else
        t = atof(e);
      const char *c = strchr(e, ',');
      if (c) {
        s = atof(c + 1);
        c = strchr(c + 1, ',');
        if (c) n = atoi(c + 1);
      }
    }
    if (s < 0.25) s = 0.25;
    if (n < 0) n = 0;
    madeira_gt_start = t;
    madeira_gt_every = s;
    madeira_gt_full_left = n;
    madeira_gt_small_left = (int)(900.0 / s);
    madeira_gt_mode = (t > 0 || madeira_gt_slow_ms > 0) ? 1 : 0;
    if (madeira_gt_mode && madeira_gt_slow_ms > 0)
      fprintf(stderr, "[gpu-trace] madeira-bcd on: frame traces after 3 presents in a row more than %.0f ms apart (%d, 60 s apart), "
                      "value dumps every %.2f s from the first such trace (MADEIRA_GPU_TRACE=slow=...)\n", madeira_gt_slow_ms, n, s);
    else if (madeira_gt_mode)
      fprintf(stderr, "[gpu-trace] madeira-bcd on: frame traces from %.0f s after the first frame (%d, 60 s apart), "
                      "value dumps every %.2f s (MADEIRA_GPU_TRACE)\n", t, n, s);
  }
  return madeira_gt_mode;
}

static int madeira_rp_load_on(void) {
  static int mode = -1;
  if (mode < 0) {
    const char *e = getenv("MADEIRA_RP_LOAD");
    mode = e && e[0] == '1';
    if (mode)
      fprintf(stderr, "[rp-load] madeira-bcd render passes: DontCare load/store -> Load/Store (MADEIRA_RP_LOAD=1)\n");
  }
  return mode;
}

/* MADEIRA_BORDER=black: samplers DXMT created with the white border (its
 * stand-in for D3D border colors Metal cannot express -- God of War's
 * (32,32,32,32) -- become white) get a transparent black border instead. An
 * A/B of out-of-range border sampling, 1.0 vs 0.0; the D3D value 32 needs the
 * PE d3d11.dll. */
static int madeira_border_black(void) {
  static int mode = -1;
  if (mode < 0) {
    const char *e = getenv("MADEIRA_BORDER");
    mode = e && !strcmp(e, "black");
    if (mode)
      fprintf(stderr, "[border] madeira-bcd white sampler borders -> transparent black (MADEIRA_BORDER=black)\n");
  }
  return mode;
}

static void madeira_note_border_sampler(const struct WMTSamplerInfo *info, MTLSamplerDescriptor *d) {
  static unsigned n;
  /* DXMT creates every sampler twice: the D3D one, then a cube variant with
   * the same filters and all-border (linear) or all-edge addressing. */
  static _Thread_local struct WMTSamplerInfo prev;
  static _Thread_local int have_prev;
  int all_border = info->s_address_mode == WMTSamplerAddressModeClampToBorderColor &&
                   info->t_address_mode == WMTSamplerAddressModeClampToBorderColor &&
                   info->r_address_mode == WMTSamplerAddressModeClampToBorderColor;
  int prev_all_border = prev.s_address_mode == WMTSamplerAddressModeClampToBorderColor &&
                        prev.t_address_mode == WMTSamplerAddressModeClampToBorderColor &&
                        prev.r_address_mode == WMTSamplerAddressModeClampToBorderColor;
  int cube_variant = have_prev && all_border && !prev_all_border && prev.min_filter == info->min_filter &&
                     prev.mag_filter == info->mag_filter && prev.mip_filter == info->mip_filter &&
                     prev.compare_function == info->compare_function;
  prev = *info;
  have_prev = 1;
  if (info->border_color != WMTSamplerBorderColorOpaqueWhite) return;
  if (info->s_address_mode != WMTSamplerAddressModeClampToBorderColor &&
      info->t_address_mode != WMTSamplerAddressModeClampToBorderColor &&
      info->r_address_mode != WMTSamplerAddressModeClampToBorderColor)
    return;
  if (madeira_border_black()) d.borderColor = MTLSamplerBorderColorTransparentBlack;
  if (cube_variant) return;
  if (++n <= 8 || (n & 255) == 0)
    fprintf(stderr, "[border] madeira-bcd white-border sampler #%u: address %u/%u/%u min/mag/mip %u/%u/%u compare %u%s\n",
            n, (unsigned)info->s_address_mode, (unsigned)info->t_address_mode, (unsigned)info->r_address_mode,
            (unsigned)info->min_filter, (unsigned)info->mag_filter, (unsigned)info->mip_filter,
            (unsigned)info->compare_function, madeira_border_black() ? " -> black" : "");
}

static double madeira_gt_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static unsigned long madeira_gt_id(id obj) {
  return ((unsigned long)(uintptr_t)obj >> 4) & 0xfffff;
}

/* Metal function name per pipeline state (compute: shader_<sha8>, render: the
 * fragment function, ps_<sha8>_<variant>). */
#define MADEIRA_GT_PSO_CAP 65536u
struct madeira_gt_pso { uint64_t pso; char name[24]; };
static struct madeira_gt_pso *madeira_gt_psos;

static void madeira_gt_note_pso(obj_handle_t pso, obj_handle_t fn) {
  if (!madeira_gt_on() || !pso || !fn) return;
  char n[24];
  @autoreleasepool {
    const char *s = [[(id<MTLFunction>)fn name] UTF8String];
    snprintf(n, sizeof n, "%s", s ? s : "?");
  }
  pthread_mutex_lock(&madeira_gt_lock);
  if (!madeira_gt_psos) madeira_gt_psos = calloc(MADEIRA_GT_PSO_CAP, sizeof *madeira_gt_psos);
  if (madeira_gt_psos) {
    uint64_t h = ((uint64_t)pso >> 4) * 2654435761u;
    for (unsigned i = 0; i < 64; i++) {
      struct madeira_gt_pso *e = &madeira_gt_psos[(h + i) % MADEIRA_GT_PSO_CAP];
      if (!e->pso || e->pso == (uint64_t)pso) {
        e->pso = (uint64_t)pso;
        snprintf(e->name, sizeof e->name, "%s", n);
        break;
      }
    }
  }
  pthread_mutex_unlock(&madeira_gt_lock);
}

static const char *madeira_gt_pso_name(obj_handle_t pso) {
  const char *r = "?";
  pthread_mutex_lock(&madeira_gt_lock);
  if (madeira_gt_psos && pso) {
    uint64_t h = ((uint64_t)pso >> 4) * 2654435761u;
    for (unsigned i = 0; i < 64; i++) {
      struct madeira_gt_pso *e = &madeira_gt_psos[(h + i) % MADEIRA_GT_PSO_CAP];
      if (!e->pso) break;
      if (e->pso == (uint64_t)pso) { r = e->name; break; }
    }
  }
  pthread_mutex_unlock(&madeira_gt_lock);
  return r;
}

/* Tracked float textures (retained for the session). */
#define MADEIRA_GT_TEX_CAP 64u
static id<MTLTexture> madeira_gt_tex[MADEIRA_GT_TEX_CAP];
static unsigned madeira_gt_ntex;
static unsigned long long madeira_gt_tex_bytes;

/* bytes per texel, channels, kind (0 f32, 1 f16, 2 u32); 0 = not tracked */
static unsigned madeira_gt_fmt(MTLPixelFormat pf, unsigned *nc, unsigned *kind) {
  switch (pf) {
  case MTLPixelFormatR32Float: *nc = 1; *kind = 0; return 4;
  case MTLPixelFormatRG32Float: *nc = 2; *kind = 0; return 8;
  case MTLPixelFormatRGBA32Float: *nc = 4; *kind = 0; return 16;
  case MTLPixelFormatR16Float: *nc = 1; *kind = 1; return 2;
  case MTLPixelFormatRG16Float: *nc = 2; *kind = 1; return 4;
  case MTLPixelFormatRGBA16Float: *nc = 4; *kind = 1; return 8;
  case MTLPixelFormatR32Uint: *nc = 1; *kind = 2; return 4;
  default: return 0;
  }
}

static void madeira_gt_note_texture(id<MTLTexture> t) {
  if (!madeira_gt_on() || !t) return;
  unsigned nc, kind, bpp = madeira_gt_fmt(t.pixelFormat, &nc, &kind);
  if (!bpp || t.textureType != MTLTextureType2D || t.storageMode == MTLStorageModeMemoryless) return;
  unsigned long long texels = (unsigned long long)t.width * t.height;
  if (texels > 2048ull * 2048ull) return;
  if (kind == 1 && texels > 4096) return;          /* only small 16-bit float targets */
  if (kind == 2 && texels > 65536) return;
  unsigned long long bytes = texels * bpp * (t.mipmapLevelCount > 1 ? 2 : 1);
  pthread_mutex_lock(&madeira_gt_lock);
  if (madeira_gt_ntex < MADEIRA_GT_TEX_CAP && madeira_gt_tex_bytes + bytes <= (160ull << 20)) {
    madeira_gt_tex[madeira_gt_ntex++] = [t retain];
    madeira_gt_tex_bytes += bytes;
    fprintf(stderr, "[gpu-trace] madeira-bcd tracking texture #%u t%05lx fmt %lu %lux%lu mips %lu usage 0x%lx\n",
            madeira_gt_ntex, madeira_gt_id(t), (unsigned long)t.pixelFormat, (unsigned long)t.width,
            (unsigned long)t.height, (unsigned long)t.mipmapLevelCount, (unsigned long)t.usage);
  }
  pthread_mutex_unlock(&madeira_gt_lock);
}

static float madeira_gt_half(uint16_t h) {
  uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu, f;
  if (e == 0) {
    if (!m) f = s;
    else {
      e = 113;
      while (!(m & 0x400u)) { m <<= 1; e--; }
      f = s | (e << 23) | ((m & 0x3ffu) << 13);
    }
  } else if (e == 31) {
    f = s | 0x7f800000u | (m << 13);
  } else {
    f = s | ((e + 112) << 23) | (m << 13);
  }
  float r;
  memcpy(&r, &f, 4);
  return r;
}

static unsigned long madeira_gt_base(id<MTLTexture> t) {
  return t ? madeira_gt_id(t.parentTexture ? t.parentTexture : t) : 0;
}

static void madeira_gt_texdesc(char *out, size_t n, id<MTLTexture> t) {
  if (!t) { snprintf(out, n, "-"); return; }
  id<MTLTexture> base = t.parentTexture ? t.parentTexture : t;
  snprintf(out, n, "t%05lx%s/%lu %lux%lu", madeira_gt_id(base), t.parentTexture ? "v" : "",
           (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height);
}

static void madeira_gt_line(const char *fmt, ...) {
  if (madeira_gt_lines >= 5000) {
    if (madeira_gt_lines++ == 5000) fprintf(stderr, "[gpu-trace] F%u ... (trace capped at 5000 lines)\n", madeira_gt_frame);
    return;
  }
  madeira_gt_lines++;
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  fprintf(stderr, "[gpu-trace] F%u %s\n", madeira_gt_frame, buf);
}

static const char *madeira_gt_la(unsigned a) { return a == 0 ? "dontcare" : a == 1 ? "load" : a == 2 ? "clear" : "?"; }
static const char *madeira_gt_sa(unsigned a) {
  return a == 0 ? "dontcare" : a == 1 ? "store" : a == 2 ? "resolve" : a == 3 ? "store+resolve" : "?";
}

/* attachments of the traced render pass, for the SRV hazard check */
static unsigned long madeira_gt_ratt[9];
static unsigned madeira_gt_natt, madeira_gt_rhaz, madeira_gt_ruav;
static char madeira_gt_rhazd[160], madeira_gt_ruavd[300];

static void madeira_gt_render_pass(const struct WMTRenderPassInfo *info, obj_handle_t enc) {
  if (!madeira_gt_tracing || !info) return;
  madeira_gt_natt = 0;
  madeira_gt_rhaz = 0;
  madeira_gt_rhazd[0] = 0;
  madeira_gt_ruav = 0;
  madeira_gt_ruavd[0] = 0;
  for (unsigned i = 0; i < 8; i++)
    if (info->colors[i].texture) madeira_gt_ratt[madeira_gt_natt++] = madeira_gt_base((id<MTLTexture>)info->colors[i].texture);
  if (info->depth.texture) madeira_gt_ratt[madeira_gt_natt++] = madeira_gt_base((id<MTLTexture>)info->depth.texture);
  char b[1024], d[96];
  int o = snprintf(b, sizeof b, "RP e%05lx rt=%ux%u", madeira_gt_id((id)enc), info->render_target_width,
                   info->render_target_height);
  for (unsigned i = 0; i < 8 && o < (int)sizeof b - 128; i++) {
    if (!info->colors[i].texture) continue;
    madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)info->colors[i].texture);
    o += snprintf(b + o, sizeof b - o, " c%u=%s L%u %s/%s", i, d, (unsigned)info->colors[i].level,
                  madeira_gt_la(info->colors[i].load_action), madeira_gt_sa(info->colors[i].store_action));
  }
  if (info->depth.texture && o < (int)sizeof b - 128) {
    madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)info->depth.texture);
    o += snprintf(b + o, sizeof b - o, " depth=%s %s/%s", d, madeira_gt_la(info->depth.load_action),
                  madeira_gt_sa(info->depth.store_action));
  }
  if (info->stencil.texture && o < (int)sizeof b - 128) {
    snprintf(b + o, sizeof b - o, " stencil %s/%s", madeira_gt_la(info->stencil.load_action),
             madeira_gt_sa(info->stencil.store_action));
  }
  madeira_gt_line("%s", b);
}

/* The DXBC of every compute / pixel shader a traced frame uses is written to
 * Documents/shader-dump by airconv (tools/patch-airconv-gow-experiments.py
 * keeps a registry of live shaders while MADEIRA_GPU_TRACE is set). */
extern int madeira_airconv_dump_function(const char *fn);
static unsigned madeira_gt_dumped, madeira_gt_unknown;

static void madeira_gt_dump_fn(const char *name) {
  static char seen[4096][12];
  static unsigned nseen;
  if (!name || name[0] == '?') return;
  const char *u = strchr(name, '_');
  if (!u) return;
  char key[12];
  snprintf(key, sizeof key, "%.11s", u + 1);
  for (unsigned i = 0; i < nseen; i++)
    if (!strcmp(seen[i], key)) return;
  if (nseen < 4096) snprintf(seen[nseen++], sizeof seen[0], "%s", key);
  int r = madeira_airconv_dump_function(name);
  if (r > 0) madeira_gt_dumped++;
  else if (r < 0) madeira_gt_unknown++;
}

/* per render encoder: draws and fragment functions, printed at endEncoding */
static obj_handle_t madeira_gt_renc;
static unsigned madeira_gt_rdraws, madeira_gt_rnames;
static char madeira_gt_rname[6][24];
static double madeira_gt_rvp[4];

static void madeira_gt_walk(int kind, obj_handle_t enc, const struct wmtcmd_base *c) {
  if (!madeira_gt_tracing) return;
  static obj_handle_t cenc;
  static char cname[24] = "?";
  static uint64_t tg[3];
  static char res[640];
  static int reso;
  static unsigned long hb[16];
  static unsigned hu[16], nh;
  if (kind == 0 && enc != madeira_gt_renc) {
    madeira_gt_renc = enc;
    madeira_gt_rdraws = madeira_gt_rnames = 0;
    madeira_gt_rvp[0] = madeira_gt_rvp[1] = madeira_gt_rvp[2] = madeira_gt_rvp[3] = -1;
  }
  if (kind == 1 && enc != cenc) { cenc = enc; reso = 0; res[0] = 0; nh = 0; snprintf(cname, sizeof cname, "?"); }
  for (; c; c = c->next.ptr) {
    if (kind == 0) {
      switch ((enum WMTRenderCommandType)c->type) {
      case WMTRenderCommandSetPSO: {
        const char *n = madeira_gt_pso_name(((const struct wmtcmd_render_setpso *)c)->pso);
        madeira_gt_dump_fn(n);
        unsigned i = 0;
        for (; i < madeira_gt_rnames; i++) if (!strcmp(madeira_gt_rname[i], n)) break;
        if (i == madeira_gt_rnames && madeira_gt_rnames < 6) snprintf(madeira_gt_rname[madeira_gt_rnames++], 24, "%s", n);
        break;
      }
      case WMTRenderCommandUseResource: {
        const struct wmtcmd_render_useresource *u = (const struct wmtcmd_render_useresource *)c;
        id r = (id)u->resource;
        if (!r) break;
        if (u->usage & 2) {   /* writable in a render pass: a pixel-shader UAV */
          if (madeira_gt_ruav++ < 4) {
            char d[96];
            size_t l = strlen(madeira_gt_ruavd);
            if ([r conformsToProtocol:@protocol(MTLTexture)])
              madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)r);
            else
              snprintf(d, sizeof d, "b%05lx/%lu", madeira_gt_id(r), (unsigned long)[(id<MTLBuffer>)r length]);
            snprintf(madeira_gt_ruavd + l, sizeof madeira_gt_ruavd - l, " %s", d);
          }
        }
        if (![r conformsToProtocol:@protocol(MTLTexture)]) break;
        unsigned long b = madeira_gt_base((id<MTLTexture>)r);
        for (unsigned i = 0; i < madeira_gt_natt; i++)
          if (madeira_gt_ratt[i] == b) {
            if (!madeira_gt_rhaz++) {
              char d[96];
              madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)r);
              snprintf(madeira_gt_rhazd, sizeof madeira_gt_rhazd, "%s:%s%s", d, (u->usage & 1) ? "r" : "",
                       (u->usage & 2) ? "w" : "");
            }
            break;
          }
        break;
      }
      case WMTRenderCommandSetViewports: {
        const struct wmtcmd_render_setviewports *v = (const struct wmtcmd_render_setviewports *)c;
        const struct WMTViewport *vp = v->viewports.ptr;
        if (vp && v->viewport_count && madeira_gt_rvp[2] < 0) {
          madeira_gt_rvp[0] = vp->originX; madeira_gt_rvp[1] = vp->originY;
          madeira_gt_rvp[2] = vp->width; madeira_gt_rvp[3] = vp->height;
        }
        break;
      }
      case WMTRenderCommandDraw: case WMTRenderCommandDrawIndexed: case WMTRenderCommandDrawIndirect:
      case WMTRenderCommandDrawIndexedIndirect: case WMTRenderCommandDrawMeshThreadgroups:
      case WMTRenderCommandDrawMeshThreadgroupsIndirect: case WMTRenderCommandDXMTGeometryDraw:
      case WMTRenderCommandDXMTGeometryDrawIndexed: case WMTRenderCommandDXMTGeometryDrawIndirect:
      case WMTRenderCommandDXMTGeometryDrawIndexedIndirect: case WMTRenderCommandDXMTTessellationMeshDraw:
      case WMTRenderCommandDXMTTessellationMeshDrawIndexed: case WMTRenderCommandDXMTTessellationMeshDrawIndirect:
      case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect:
        madeira_gt_rdraws++;
        break;
      default:
        break;
      }
    } else if (kind == 1) {
      switch ((enum WMTComputeCommandType)c->type) {
      case WMTComputeCommandSetPSO: {
        const struct wmtcmd_compute_setpso *p = (const struct wmtcmd_compute_setpso *)c;
        snprintf(cname, sizeof cname, "%s", madeira_gt_pso_name(p->pso));
        madeira_gt_dump_fn(cname);
        tg[0] = p->threadgroup_size.width; tg[1] = p->threadgroup_size.height; tg[2] = p->threadgroup_size.depth;
        break;
      }
      case WMTComputeCommandUseResource: {
        const struct wmtcmd_compute_useresource *u = (const struct wmtcmd_compute_useresource *)c;
        id r = (id)u->resource;
        char d[96];
        if (!r || reso > (int)sizeof res - 100) break;
        if ([r conformsToProtocol:@protocol(MTLTexture)]) {
          madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)r);
          if (nh < 16) { hb[nh] = madeira_gt_base((id<MTLTexture>)r); hu[nh] = (unsigned)u->usage; nh++; }
        } else
          snprintf(d, sizeof d, "b%05lx/%lu", madeira_gt_id(r), (unsigned long)[(id<MTLBuffer>)r length]);
        reso += snprintf(res + reso, sizeof res - reso, " %s:%s%s", d, (u->usage & 1) ? "r" : "",
                         (u->usage & 2) ? "w" : "");
        break;
      }
      case WMTComputeCommandDispatch: case WMTComputeCommandDispatchThreads: {
        const struct wmtcmd_compute_dispatch *p = (const struct wmtcmd_compute_dispatch *)c;
        madeira_gt_line("CS %s %s=%llux%llux%llu tg=%llux%llux%llu new:%s", cname,
                        c->type == WMTComputeCommandDispatch ? "groups" : "threads",
                        (unsigned long long)p->size.width, (unsigned long long)p->size.height,
                        (unsigned long long)p->size.depth, (unsigned long long)tg[0], (unsigned long long)tg[1],
                        (unsigned long long)tg[2], reso ? res : " -");
        for (unsigned a = 0; a < nh; a++)
          for (unsigned b2 = a + 1; b2 < nh; b2++)
            if (hb[a] == hb[b2] && ((hu[a] & 2) != (hu[b2] & 2)))
              madeira_gt_line("HAZARD CS %s: t%05lx bound both read-only and writable in one dispatch -- D3D11 "
                              "unbinds the SRV (reads 0), DXMT does not", cname, hb[a]);
        reso = 0; res[0] = 0; nh = 0;
        break;
      }
      case WMTComputeCommandDispatchIndirect:
        madeira_gt_line("CS %s indirect tg=%llux%llux%llu new:%s", cname, (unsigned long long)tg[0],
                        (unsigned long long)tg[1], (unsigned long long)tg[2], reso ? res : " -");
        reso = 0; res[0] = 0; nh = 0;
        break;
      default:
        break;
      }
    } else {
      char s[96], d[96];
      switch ((enum WMTBlitCommandType)c->type) {
      case WMTBlitCommandCopyFromTextureToTexture: {
        const struct wmtcmd_blit_copy_from_texture_to_texture *b = (const void *)c;
        madeira_gt_texdesc(s, sizeof s, (id<MTLTexture>)b->src);
        madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)b->dst);
        madeira_gt_line("BLIT tex %s L%u -> %s L%u size %llux%llu", s, b->src_level, d, b->dst_level,
                        (unsigned long long)b->src_size.width, (unsigned long long)b->src_size.height);
        break;
      }
      case WMTBlitCommandCopyFromTextureToBuffer: {
        const struct wmtcmd_blit_copy_from_texture_to_buffer *b = (const void *)c;
        madeira_gt_texdesc(s, sizeof s, (id<MTLTexture>)b->src);
        madeira_gt_line("BLIT readback %s L%u %llux%llu -> b%05lx+%llu", s, b->level,
                        (unsigned long long)b->size.width, (unsigned long long)b->size.height,
                        madeira_gt_id((id)b->dst), (unsigned long long)b->offset);
        break;
      }
      case WMTBlitCommandCopyFromBufferToBuffer: {
        const struct wmtcmd_blit_copy_from_buffer_to_buffer *b = (const void *)c;
        madeira_gt_line("BLIT buf b%05lx+%llu -> b%05lx+%llu %llu bytes", madeira_gt_id((id)b->src),
                        (unsigned long long)b->src_offset, madeira_gt_id((id)b->dst),
                        (unsigned long long)b->dst_offset, (unsigned long long)b->copy_length);
        break;
      }
      case WMTBlitCommandCopyFromBufferToTexture: {
        const struct wmtcmd_blit_copy_from_buffer_to_texture *b = (const void *)c;
        madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)b->dst);
        madeira_gt_line("BLIT upload -> %s", d);
        break;
      }
      case WMTBlitCommandGenerateMipmaps: {
        const struct wmtcmd_blit_generate_mipmaps *b = (const void *)c;
        madeira_gt_texdesc(d, sizeof d, (id<MTLTexture>)b->texture);
        madeira_gt_line("BLIT mipgen %s", d);
        break;
      }
      default:
        break;
      }
    }
  }
}

static void madeira_gt_end_encoder(obj_handle_t enc) {
  if (!madeira_gt_tracing || enc != madeira_gt_renc) return;
  char b[256];
  int o = 0;
  b[0] = 0;
  for (unsigned i = 0; i < madeira_gt_rnames && o < (int)sizeof b - 30; i++)
    o += snprintf(b + o, sizeof b - o, " %s", madeira_gt_rname[i]);
  madeira_gt_line("RP e%05lx end: %u draws, vp0 %.0f,%.0f %.0fx%.0f, fs:%s%s%s", madeira_gt_id((id)enc), madeira_gt_rdraws,
                  madeira_gt_rvp[0], madeira_gt_rvp[1], madeira_gt_rvp[2], madeira_gt_rvp[3], o ? b : " -",
                  madeira_gt_ruav ? " | uav:" : "", madeira_gt_ruav ? madeira_gt_ruavd : "");
  if (madeira_gt_rhaz)
    madeira_gt_line("HAZARD RP e%05lx: an attachment is also bound as a shader resource (%s; %u times) -- D3D11 "
                    "unbinds such an SRV (reads 0), DXMT does not", madeira_gt_id((id)enc), madeira_gt_rhazd,
                    madeira_gt_rhaz);
  madeira_gt_renc = 0;
}

/* Statistics of every tracked texture (full) or of the small ones (level 0
 * and the last level), copied after the frame's command buffer. */
struct madeira_gt_job { unsigned ti, level, w, h, bpp, nc, kind; size_t off, bpr; };

static double madeira_gt_val(const struct madeira_gt_job *j, const uint8_t *p, unsigned x, unsigned y, unsigned c) {
  const uint8_t *r = p + y * j->bpr;
  if (j->kind == 0) { float f; memcpy(&f, r + (x * j->nc + c) * 4, 4); return f; }
  if (j->kind == 1) { uint16_t hv; memcpy(&hv, r + (x * j->nc + c) * 2, 2); return madeira_gt_half(hv); }
  uint32_t u;
  memcpy(&u, r + x * 4, 4);
  return u;
}

static void madeira_gt_stats(const char *tag, double t, unsigned ti, id<MTLTexture> tex, const struct madeira_gt_job *j,
                             const uint8_t *p, int full) {
  unsigned long n = 0, nan = 0, inf = 0, zero = 0, one = 0, b32 = 0;
  double mn = 0, mx = 0, sum[4] = {0, 0, 0, 0}, row = 0, col = 0;
  unsigned long cnt[4] = {0, 0, 0, 0};
  int have = 0;
  for (unsigned y = 0; y < j->h; y++)
    for (unsigned x = 0; x < j->w; x++)
      for (unsigned c = 0; c < j->nc; c++) {
        double v = madeira_gt_val(j, p, x, y, c);
        n++;
        if (v != v) { nan++; continue; }
        if (isinf(v)) { inf++; continue; }
        if (v == 0) zero++;
        if (v == 1.0) one++;
        if (v == 32.0) b32++;
        if (!have) { mn = mx = v; have = 1; }
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        sum[c] += v; cnt[c]++;
        if (c == 0 && y == j->h - 1) row += v;
        if (c == 0 && x == j->w - 1) col += v;
      }
  char vals[400];
  int o = 0;
  vals[0] = 0;
  if ((unsigned long)j->w * j->h <= 16) {
    for (unsigned y = 0; y < j->h; y++)
      for (unsigned x = 0; x < j->w && o < (int)sizeof vals - 40; x++)
        for (unsigned c = 0; c < j->nc && c < 4; c++)
          o += snprintf(vals + o, sizeof vals - o, "%s%g", (x || y || c) ? (c ? "," : " ") : " vals=",
                        madeira_gt_val(j, p, x, y, c));
  }
  fprintf(stderr,
          "[%s] t=%.1f #%u t%05lx fmt %lu %lux%lu L%u %ux%u: n=%lu nan=%lu inf=%lu zero=%lu one=%lu b32=%lu min=%g "
          "max=%g mean=%g/%g/%g/%g lastrow=%g lastcol=%g%s\n",
          tag, t, ti + 1, madeira_gt_id(tex), (unsigned long)tex.pixelFormat, (unsigned long)tex.width,
          (unsigned long)tex.height, j->level, j->w, j->h, n, nan, inf, zero, one, b32, mn, mx,
          cnt[0] ? sum[0] / cnt[0] : 0, cnt[1] ? sum[1] / cnt[1] : 0, cnt[2] ? sum[2] / cnt[2] : 0,
          cnt[3] ? sum[3] / cnt[3] : 0, j->w ? row / j->w : 0, j->h ? col / j->h : 0, vals);
  if (!full || (unsigned long)j->w * j->h <= 16) return;
  /* Where the values are: small grids row by row (channel 0), larger ones as
   * a 16x9 map of block means (finite values; '-' = no finite value). */
  char line[1400];
  if ((unsigned long)j->w * j->h <= 4096 && j->w <= 128) {
    for (unsigned y = 0; y < j->h; y++) {
      o = snprintf(line, sizeof line, "[%s]   t%05lx L%u row %2u:", tag, madeira_gt_id(tex), j->level, y);
      for (unsigned x = 0; x < j->w && o < (int)sizeof line - 16; x++)
        o += snprintf(line + o, sizeof line - o, " %.4g", madeira_gt_val(j, p, x, y, 0));
      fprintf(stderr, "%s\n", line);
    }
  } else if (j->w >= 16 && j->h >= 9) {
    for (unsigned by = 0; by < 9; by++) {
      o = snprintf(line, sizeof line, "[%s]   t%05lx L%u map %u/9:", tag, madeira_gt_id(tex), j->level, by + 1);
      for (unsigned bx = 0; bx < 16; bx++) {
        unsigned x0 = bx * j->w / 16, x1 = (bx + 1) * j->w / 16, y0 = by * j->h / 9, y1 = (by + 1) * j->h / 9;
        double acc = 0;
        unsigned long k = 0;
        for (unsigned y = y0; y < y1; y++)
          for (unsigned x = x0; x < x1; x++) {
            double v = madeira_gt_val(j, p, x, y, 0);
            if (v == v && !isinf(v)) { acc += v; k++; }
          }
        if (k) o += snprintf(line + o, sizeof line - o, " %.4g", acc / k);
        else o += snprintf(line + o, sizeof line - o, " -");
      }
      fprintf(stderr, "%s\n", line);
    }
  }
}

static void madeira_gt_dump(id<MTLCommandBuffer> after, int full) {
  @autoreleasepool {
    id<MTLTexture> list[MADEIRA_GT_TEX_CAP];
    unsigned n;
    pthread_mutex_lock(&madeira_gt_lock);
    n = madeira_gt_ntex;
    for (unsigned i = 0; i < n; i++) list[i] = madeira_gt_tex[i];
    pthread_mutex_unlock(&madeira_gt_lock);
    if (!n) return;
    static struct madeira_gt_job jobs[512];
    unsigned nj = 0;
    size_t total = 0;
    for (unsigned i = 0; i < n && nj < 512; i++) {
      unsigned nc, kind, bpp = madeira_gt_fmt(list[i].pixelFormat, &nc, &kind);
      unsigned W = (unsigned)list[i].width, H = (unsigned)list[i].height, levels = (unsigned)list[i].mipmapLevelCount;
      if (!bpp || (!full && (unsigned long)W * H > 40000)) continue;
      for (unsigned L = 0; L < levels && L < 12 && nj < 512; L++) {
        if (!full && L != 0 && L != levels - 1) continue;
        struct madeira_gt_job *j = &jobs[nj++];
        j->ti = i; j->level = L; j->bpp = bpp; j->nc = nc; j->kind = kind;
        j->w = W >> L ? W >> L : 1;
        j->h = H >> L ? H >> L : 1;
        j->bpr = (size_t)j->w * bpp;
        j->off = total;
        total += (j->bpr * j->h + 255) & ~(size_t)255;
      }
    }
    if (!nj || !total) return;
    id<MTLDevice> dev = after.device;
    id<MTLBuffer> buf = [dev newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!buf) return;
    id<MTLCommandBuffer> cb = [[after commandQueue] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (unsigned k = 0; k < nj; k++) {
      struct madeira_gt_job *j = &jobs[k];
      [blit copyFromTexture:list[j->ti]
                     sourceSlice:0
                     sourceLevel:j->level
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(j->w, j->h, 1)
                        toBuffer:buf
               destinationOffset:j->off
          destinationBytesPerRow:j->bpr
        destinationBytesPerImage:j->bpr * j->h];
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint8_t *base = (const uint8_t *)[buf contents];
    double t = madeira_gt_now() - madeira_gt_t0;
    if (base)
      for (unsigned k = 0; k < nj; k++)
        madeira_gt_stats(full ? "gpu-trace" : "gpu-val", t, jobs[k].ti, list[jobs[k].ti], &jobs[k], base + jobs[k].off,
                         full);
    [buf release];
  }
}

static void madeira_gt_note_present(obj_handle_t cb) {
  if (madeira_gt_on()) madeira_gt_present_cb = cb;
}

static void madeira_gt_after_commit(obj_handle_t cb) {
  if (!madeira_gt_on() || !cb || cb != madeira_gt_present_cb) return;
  madeira_gt_present_cb = 0;
  double now = madeira_gt_now();
  if (madeira_gt_t0 == 0) {
    madeira_gt_t0 = now;
    madeira_gt_next_full = now + madeira_gt_start;
    /* madeira-bcd gpu-stall-v1: in slow mode the value dumps begin with the first slow trace */
    madeira_gt_next_small = madeira_gt_slow_ms > 0 ? HUGE_VAL : now + madeira_gt_start;
  }
  /* madeira-bcd gpu-stall-v1: the present-to-present gap, and how many such gaps in a row were slow */
  double madeira_gap_ms = madeira_gt_last_present > 0 ? (now - madeira_gt_last_present) * 1000.0 : 0;
  madeira_gt_last_present = now;
  if (madeira_gt_slow_ms > 0)
    madeira_gt_slow_run = madeira_gap_ms > madeira_gt_slow_ms ? madeira_gt_slow_run + 1 : 0;
  madeira_gt_frame++;
  if (madeira_gt_tracing) {
    madeira_gt_tracing = 0;
    fprintf(stderr, "[gpu-trace] F%u frame end (%u lines; %u new shader DXBC files in Documents/shader-dump, "
                    "%u names without a live shader); float targets after it:\n", madeira_gt_frame - 1,
            madeira_gt_lines, madeira_gt_dumped, madeira_gt_unknown);
    madeira_gt_dump((id<MTLCommandBuffer>)cb, 1);
    return;
  }
  if (madeira_gt_full_left > 0 && now >= madeira_gt_next_full && (madeira_gt_slow_ms <= 0 || madeira_gt_slow_run >= 3)) {
    madeira_gt_full_left--;
    madeira_gt_next_full = now + 60.0;
    madeira_gt_lines = 0;
    if (madeira_gt_slow_ms > 0) {   /* madeira-bcd gpu-stall-v1 */
      fprintf(stderr, "[gpu-trace] F%u frame begin (slow: %d presents in a row more than %.0f ms apart, the last %.0f ms; t=%.1f s)\n",
              madeira_gt_frame, madeira_gt_slow_run, madeira_gt_slow_ms, madeira_gap_ms, now - madeira_gt_t0);
      if (madeira_gt_next_small == HUGE_VAL) madeira_gt_next_small = now + madeira_gt_every;
    } else
      fprintf(stderr, "[gpu-trace] F%u frame begin (t=%.1f s)\n", madeira_gt_frame, now - madeira_gt_t0);
    madeira_gt_tracing = 1;
    return;
  }
  if (madeira_gt_small_left > 0 && now >= madeira_gt_next_small) {
    madeira_gt_small_left--;
    madeira_gt_next_small = now + madeira_gt_every;
    madeira_gt_dump((id<MTLCommandBuffer>)cb, 0);
  }
}

/* [rb-src]: where each distinct small readback comes from. */
static void madeira_gt_note_bufcopy(obj_handle_t src, uint64_t src_off, obj_handle_t dst, uint64_t dst_off, uint64_t len) {
  static struct { obj_handle_t src; uint64_t off, len; } seen[32];
  static unsigned nseen;
  if (!madeira_gt_on() || len > 256 || !src || !dst) return;
  if (((id<MTLBuffer>)dst).storageMode != MTLStorageModeShared) return;
  pthread_mutex_lock(&madeira_gt_lock);
  unsigned i = 0;
  for (; i < nseen; i++) if (seen[i].src == src && seen[i].off == src_off && seen[i].len == len) break;
  if (i == nseen && nseen < 32) {
    seen[nseen].src = src; seen[nseen].off = src_off; seen[nseen].len = len; nseen++;
    fprintf(stderr, "[rb-src] madeira-bcd small readback #%u: %llu bytes from b%05lx+%llu (storage %lu, %lu bytes) "
                    "to shared b%05lx+%llu\n", nseen, (unsigned long long)len, madeira_gt_id((id)src),
            (unsigned long long)src_off, (unsigned long)((id<MTLBuffer>)src).storageMode,
            (unsigned long)((id<MTLBuffer>)src).length, madeira_gt_id((id)dst), (unsigned long long)dst_off);
  }
  pthread_mutex_unlock(&madeira_gt_lock);
}

/* madeira-bcd gpu-stall-v1 (round 624, agent D2 S15; tools/patch-winemetal-gpu-stall.py): MADEIRA_GPU_STALL_MS=<ms> names a command
 * buffer still unfinished <ms> after its commit, once per stall, and on its completion how long it waited to be scheduled and how long
 * the GPU ran it. Off (nothing tracked, no thread) unless the switch holds a number from 100 to 60000. */
#define MADEIRA_GS_SLOTS 256
static struct { unsigned long long seq; double commit_t, sched_t; int state; } madeira_gs_slot[MADEIRA_GS_SLOTS];
static pthread_mutex_t madeira_gs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t madeira_gs_once = PTHREAD_ONCE_INIT;
static double madeira_gs_limit;                               /* seconds; 0 = off */
static unsigned long long madeira_gs_seq, madeira_gs_open;    /* open: the buffer named for the stall in progress */
static unsigned madeira_gs_stalls, madeira_gs_untracked;

static double madeira_gs_now(void) {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

/* One look at the tracked buffers: the oldest unfinished one, named once when it passes the limit. */
static void madeira_gs_scan(double now) {
  int oldest = -1, inflight = 0, scheduled = 0;
  pthread_mutex_lock(&madeira_gs_lock);
  for (int i = 0; i < MADEIRA_GS_SLOTS; i++) {
    if (!madeira_gs_slot[i].state) continue;
    inflight++;
    if (madeira_gs_slot[i].state == 2) scheduled++;
    if (oldest < 0 || madeira_gs_slot[i].commit_t < madeira_gs_slot[oldest].commit_t) oldest = i;
  }
  if (oldest >= 0 && !madeira_gs_open && now - madeira_gs_slot[oldest].commit_t > madeira_gs_limit) {
    madeira_gs_open = madeira_gs_slot[oldest].seq;
    madeira_gs_stalls++;
    if (madeira_gs_stalls <= 32 || !(madeira_gs_stalls % 100))
      fprintf(stderr, "[gpu-stall] madeira-bcd #%u: command buffer %llu unfinished %.0f ms after its commit (%s); %d in flight, "
                      "%d of them scheduled, %u not tracked\n", madeira_gs_stalls, madeira_gs_slot[oldest].seq,
              (now - madeira_gs_slot[oldest].commit_t) * 1000.0,
              madeira_gs_slot[oldest].state == 2 ? "scheduled: on the GPU or waiting for it" : "committed, not yet scheduled",
              inflight, scheduled, madeira_gs_untracked);
  }
  pthread_mutex_unlock(&madeira_gs_lock);
}

static void *madeira_gs_watch(void *arg) {
  (void)arg;
  for (;;) {
    struct timespec half = { 0, 500 * 1000 * 1000 };
    nanosleep(&half, NULL);
    madeira_gs_scan(madeira_gs_now());
  }
  return NULL;
}

static void madeira_gs_init(void) {
  const char *e = getenv("MADEIRA_GPU_STALL_MS");
  double ms = e && *e ? atof(e) : 0;
  pthread_t thread;
  pthread_attr_t attr;
  if (ms < 100 || ms > 60000) return;
  madeira_gs_limit = ms / 1000.0;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&thread, &attr, madeira_gs_watch, NULL) != 0) madeira_gs_limit = 0;
  pthread_attr_destroy(&attr);
  if (madeira_gs_limit > 0)
    fprintf(stderr, "[gpu-stall] madeira-bcd on: a command buffer unfinished %.0f ms after its commit is named once per stall "
                    "(MADEIRA_GPU_STALL_MS)\n", ms);
}

static void madeira_gs_track(id<MTLCommandBuffer> cb) {
  int slot = -1;
  unsigned long long seq;
  pthread_once(&madeira_gs_once, madeira_gs_init);
  if (madeira_gs_limit <= 0 || !cb) return;
  pthread_mutex_lock(&madeira_gs_lock);
  for (int i = 0; i < MADEIRA_GS_SLOTS; i++)
    if (!madeira_gs_slot[i].state) { slot = i; break; }
  seq = ++madeira_gs_seq;
  if (slot >= 0) {
    madeira_gs_slot[slot].seq = seq;
    madeira_gs_slot[slot].commit_t = madeira_gs_now();
    madeira_gs_slot[slot].sched_t = 0;
    madeira_gs_slot[slot].state = 1;
  } else
    madeira_gs_untracked++;
  pthread_mutex_unlock(&madeira_gs_lock);
  if (slot < 0) return;
  [cb addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
    (void)buffer;
    pthread_mutex_lock(&madeira_gs_lock);
    if (madeira_gs_slot[slot].seq == seq && madeira_gs_slot[slot].state == 1) {
      madeira_gs_slot[slot].state = 2;
      madeira_gs_slot[slot].sched_t = madeira_gs_now();
    }
    pthread_mutex_unlock(&madeira_gs_lock);
  }];
  [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
    double now = madeira_gs_now(), commit_t = 0, sched_t = 0;
    int named = 0;
    pthread_mutex_lock(&madeira_gs_lock);
    if (madeira_gs_slot[slot].seq == seq && madeira_gs_slot[slot].state) {
      commit_t = madeira_gs_slot[slot].commit_t;
      sched_t = madeira_gs_slot[slot].sched_t;
      madeira_gs_slot[slot].state = 0;
      if (madeira_gs_open == seq) {
        madeira_gs_open = 0;
        named = 1;
      }
    }
    pthread_mutex_unlock(&madeira_gs_lock);
    if (named) {
      double gpu = buffer.GPUEndTime - buffer.GPUStartTime;
      char sched_txt[64], gpu_txt[64];
      if (sched_t > 0)
        snprintf(sched_txt, sizeof sched_txt, "%.0f ms until it was scheduled", (sched_t - commit_t) * 1000.0);
      else
        snprintf(sched_txt, sizeof sched_txt, "no scheduled time");
      if (buffer.GPUStartTime > 0 && gpu > 0)
        snprintf(gpu_txt, sizeof gpu_txt, "the GPU ran it %.0f ms", gpu * 1000.0);
      else
        snprintf(gpu_txt, sizeof gpu_txt, "no GPU time");
      fprintf(stderr, "[gpu-stall] madeira-bcd command buffer %llu done %.0f ms after its commit: %s, %s (status %ld%s)\n", seq,
              (now - commit_t) * 1000.0, sched_txt, gpu_txt, (long)buffer.status, buffer.error ? ", an error" : "");
    }
  }];
}

/* madeira-bcd: pause while inactive (tools/patch-winemetal-pause-inactive.py).
 * env.MADEIRA_PAUSE_IN_BACKGROUND = 1: a commit or a present waits while the app
 * is not active, so iOS never refuses the game's GPU work from the background.
 * Without the switch it returns at once (app/Madeira/WineProcessBridge.m). */
extern int madeira_app_wait_active(const char *where);

static NTSTATUS
_MTLCommandBuffer_commit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (wmtr_enabled()) {
    /* Push guest shadows BEFORE the GPU reads them. The app writes into buffer
     * contents with no call of its own, so this is the last point at which the
     * host copy can be made to match. */
    wmtr_flush_buffers();
    struct rm_arg_handle a = { params->handle };
    wmtr_call(RM_OP_COMMIT, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  madeira_app_wait_active("commit");   /* madeira-bcd: pause while inactive */
  /* ml1140: retirement belongs to the GPU completion, not waitUntilCompleted.
   * The finish thread skips that wait for buffers already completed, so the
   * old subtraction counted them as queued forever and omitted their GPU time. */
  if (madeira_frame_hooks_on()) {
    atomic_fetch_add_explicit(&g_madeira_cmdbuf_inflight, 1, memory_order_relaxed);
    [(id<MTLCommandBuffer>)params->handle addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
      uint64_t depth = atomic_fetch_sub_explicit(&g_madeira_cmdbuf_inflight, 1, memory_order_relaxed);
      double span = buffer.GPUEndTime - buffer.GPUStartTime;
      ios_frame_gpu(buffer.GPUStartTime > 0.0 && span > 0.0 ? (unsigned long long)(span * 1e9) : 0, depth);
      ios_frame_gpu_span(buffer.GPUStartTime, buffer.GPUEndTime);   /* madeira-bcd: [frame] GPU timeline */
    }];
  }
  if (atomic_load_explicit(&g_madeira_gpu_meter, memory_order_relaxed))
    madeira_gpu_meter_attach((id<MTLCommandBuffer>)params->handle);
  madeira_gs_track((id<MTLCommandBuffer>)params->handle);   /* madeira-bcd: gpu stall watch (gpu-stall-v1) */
  [(id<MTLCommandBuffer>)params->handle commit];
  if (atomic_load_explicit(&g_pfx_pending, memory_order_relaxed))   /* madeira-bcd: present-fx: a stand-in was presented on a buffer; was it this one? */
    madeira_pfx_after_commit((id<MTLCommandBuffer>)params->handle);
  madeira_gt_after_commit(params->handle);   /* madeira-bcd: gpu trace */
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_waitUntilCompleted(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    wmtr_call(RM_OP_WAIT_COMPLETED, &a, sizeof a, 0, 0, 0);
    wmtr_rb_drain(params->handle);   /* ml820: GPU results back before the guest reads them */
    return STATUS_SUCCESS;
  }
  [(id<MTLCommandBuffer>)params->handle waitUntilCompleted];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_status(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_CMDBUF_STATUS, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    if (params->ret >= WMTCommandBufferStatusCompleted) wmtr_rb_drain(params->handle);   /* ml820 */
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLCommandBuffer>)params->handle status];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSharedEvent(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_NEW_SHARED_EVENT, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newSharedEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_signaledValue(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_SHARED_EVENT_VALUE, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLSharedEvent>)params->handle signaledValue];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeSignalEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_encode_sig a = { params->handle, params->arg0, params->arg1 };
    wmtr_call(RM_OP_ENCODE_SIGNAL, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  [(id<MTLCommandBuffer>)params->handle encodeSignalEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

/* ml1178: no write-combined CPU mappings. DXMT asks for
 * MTLCPUCacheModeWriteCombined on what the CPU only writes (dynamic buffers
 * and textures, upload staging). Under FEX's TSO emulation every x86 integer
 * store is an STLR, and a store-release to a write-combined page waits for the
 * previous store to reach memory: Metro 2033 Redux's intro converts YUV to RGBA with one
 * 32-bit mov per pixel into a mapped dynamic texture and ran at 3 FPS (the
 * JIT loop was LDAPRB x3 + STLR per pixel). Shared memory on Apple GPUs is
 * coherent, so the default cache mode only costs cache footprint.
 * env.MADEIRA_WRITE_COMBINED = 1 keeps DXMT's flag. Applied wherever resource
 * options reach Metal, so a buffer and a texture view over it still agree. */
static MTLResourceOptions
madeira_cpu_cache_mode(MTLResourceOptions options) {
  static int keep = -1;
  if (keep < 0) {
    const char *e = getenv("MADEIRA_WRITE_COMBINED");
    keep = (e && e[0] == '1') ? 1 : 0;
    dprintf(STDERR_FILENO, "[iOS DXMT] ml1178 write-combined CPU mappings %s (env.MADEIRA_WRITE_COMBINED)\n",
            keep ? "kept" : "off");
  }
  return keep ? options : (options & ~(MTLResourceOptions)MTLResourceCPUCacheModeMask);
}

static NTSTATUS
_MTLDevice_newBuffer(void *obj) {
  struct unixcall_mtldevice_newbuffer *params = obj;
  if (wmtr_enabled()) {
    struct WMTBufferInfo *bi = params->info.ptr;
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTBufferInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof *bi; w->extra_count = 0;
    memcpy(buf + sizeof *w, bi, sizeof *bi);
    struct rm_ret_handle_u64 r;
    params->ret = 0;
    if (wmtr_call(RM_OP_NEW_BUFFER_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK && r.handle) {
      params->ret = r.handle;
      bi->gpu_address = r.value;
      /* Private buffers are never touched by the CPU, so they need no shadow. */
      int cpu = ((bi->options & 0x30) != WMTResourceStorageModePrivate);
      /* CRITICAL: if the caller supplied memory, that IS the buffer's storage
       * and must be preserved. The local path passes it to
       * newBufferWithBytesNoCopy; DXMT's ring allocator hands in
       * block.mapped_address and then keeps writing argument-buffer contents
       * and GPU addresses through that same pointer. Substituting our own
       * allocation here meant the app wrote one block while the flush uploaded
       * another, so the shaders read zeros -- draws executed and produced
       * nothing, which is exactly the flat clear with no geometry. */
      void *shadow = bi->memory.ptr;
      int owned = 0;
      if (cpu && !shadow) {
        const size_t want = bi->length ? (size_t)bi->length : 1;
        errno = 0;
        shadow = calloc(1, want);
        owned = 1;
        if (!shadow) {
          /* ml816: retry as a TAGGED anonymous mapping.
           *
           * ml803 already tried a plain mmap here and it failed exactly like the
           * calloc, so I removed it as useless. That was the wrong conclusion:
           * ml815 showed the deciding factor is the allocation TAG, not the
           * call. This kernel picks an address RANGE from the tag and size, so
           * an untagged mapping can be refused while heap-tagged space is free
           * -- 78 otherwise-fatal allocations were recovered that way, with none
           * failing.
           *
           * These are the buffers that matter for what actually renders: the 14
           * failures in the first successful run were 3MB-128MB CPU-visible
           * buffers, ~406MB in total. A shadowless buffer still serves explicit
           * updateContents, but anything the game writes through its MAPPED
           * pointer has nothing to diff, so those bytes never reach the host and
           * the geometry they describe draws as nothing.
           *
           * mmap is zero-filled, so this keeps calloc's semantics. owned==2
           * routes the release through munmap. */
          void *m = mmap(NULL, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                         VM_MAKE_TAG(VM_MEMORY_MALLOC), 0);
          if (m != MAP_FAILED) {
            shadow = m;
            owned = 2;
            static unsigned long tagn;
            if (++tagn <= 32)
              fprintf(stderr, "[wmt-remote] ml816 shadow RECOVERED by tagged mmap: %zu bytes "
                              "options 0x%x at %p (calloc failed) -- range placement, not "
                              "exhaustion\n", want, bi->options, m);
          }
        }
        if (!shadow) {
          /* ml802: say everything needed to act on this.
           *
           * The old line reported only the size and carried on, registering a
           * NULL shadow -- so the buffer got a valid host handle while every
           * write to it was discarded. An explicit updateContents now uploads
           * directly and does not need this allocation at all; what still breaks
           * is a buffer the app writes through its MAPPED pointer, because there
           * is then nothing to diff and nothing to send. That case is reported
             * above; this buffer never takes a mapped pointer (see ml804). */
          fprintf(stderr, "[wmt-remote] shadow alloc FAILED: %llu bytes, options 0x%x, "
                          "errno %d (%s). ml804: KEEPING the buffer registered shadowless -- "
                          "explicit updateContents upload directly; only writes through a "
                          "MAPPED pointer would be lost, and this allocation takes none\n",
                  (unsigned long long)bi->length, bi->options, errno, strerror(errno));
          /* ml804: KEEP the buffer. Register it shadowless and upload directly.
           *
           * ml803 released the host buffer and returned handle 0 on the theory
           * that a caller cannot use a buffer with a NULL CPU pointer. That was
           * wrong for the allocation that actually fails here. It is
           * ResourceInitializer's staging ring, which builds its allocator with
           * placed_buffer=false, never takes a mapped address, and fills the
           * resource entirely through explicit updateContents calls
           * (dxmt_resource_initializer.cpp:553). Those calls carry the source,
           * offset and length, so the direct-upload path serves them completely.
           *
           * Returning 0 made it strictly worse: DXMT ignored the failure and
           * issued updateContents against handle 0, which were then dropped, so
           * the resource never initialised and the frame never completed.
           *
           * A shadow is needed only for writes through a MAPPED pointer, which
           * this buffer never does. Registering with the real length and options
           * is what makes the direct-upload path's range check pass. */
          owned = 0;
        }
        bi->memory.ptr = shadow;   /* only when the caller supplied none */
      }
      wmtr_buf_add(r.handle, shadow, bi->length, bi->options,
                   cpu && shadow != NULL, owned);
    } else {
      bi->memory.ptr = NULL;
      bi->gpu_address = 0;
    }
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTBufferInfo *info = params->info.ptr;
#if TARGET_OS_IOS
  const int suppliedMemory = info->memory.ptr != NULL;
#endif
  id<MTLBuffer> buffer;
  if (info->memory.ptr) {
    buffer = [device newBufferWithBytesNoCopy:info->memory.ptr
                                       length:info->length
                                      options:madeira_cpu_cache_mode((MTLResourceOptions)info->options)
                                  deallocator:NULL];
  } else {
    buffer = [device newBufferWithLength:info->length options:madeira_cpu_cache_mode((MTLResourceOptions)info->options)];
    info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];
  }
#if TARGET_OS_IOS
  if (!buffer && info->length) {
    static _Atomic unsigned reports;
    if (atomic_fetch_add_explicit(&reports, 1, memory_order_relaxed) < 8)
      fprintf(stderr, "[wmt-buffer] local allocation failed length=%llu options=0x%llx placed=%d\n",
              (unsigned long long)info->length, (unsigned long long)info->options, suppliedMemory);
  }
#endif
  params->ret = (obj_handle_t)buffer;
  info->gpu_address = [buffer gpuAddress];
  if (wmt_stale_probe_on()) wmt_freed_set((uintptr_t)buffer, 0);   /* ml1156: a new buffer at a recycled address is alive */
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSamplerState(void *obj) {
  struct unixcall_mtldevice_newsamplerstate *params = obj;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTSamplerInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof(struct WMTSamplerInfo); w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTSamplerInfo));
    struct rm_ret_handle_u64 r;
    if (wmtr_call(RM_OP_NEW_SAMPLER_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) {
      params->ret = r.handle;
      ((struct WMTSamplerInfo *)params->info.ptr)->gpu_resource_id = r.value;
    } else {
      params->ret = 0;
    }
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTSamplerInfo *info = params->info.ptr;

  MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
  sampler_desc.borderColor = (MTLSamplerBorderColor)info->border_color;
  madeira_note_border_sampler(info, sampler_desc);   /* madeira-bcd: gpu trace -- MADEIRA_BORDER */
  sampler_desc.rAddressMode = (MTLSamplerAddressMode)info->r_address_mode;
  sampler_desc.sAddressMode = (MTLSamplerAddressMode)info->s_address_mode;
  sampler_desc.tAddressMode = (MTLSamplerAddressMode)info->t_address_mode;
  sampler_desc.magFilter = (MTLSamplerMinMagFilter)info->mag_filter;
  sampler_desc.minFilter = (MTLSamplerMinMagFilter)info->min_filter;
  sampler_desc.mipFilter = (MTLSamplerMipFilter)info->mip_filter;
  sampler_desc.compareFunction = (MTLCompareFunction)info->compare_function;
  sampler_desc.lodMaxClamp = info->lod_max_clamp;
  sampler_desc.lodMinClamp = info->lod_min_clamp;
  sampler_desc.maxAnisotropy = info->max_anisotroy;
  sampler_desc.lodAverage = info->lod_average;
  sampler_desc.normalizedCoordinates = info->normalized_coords;
  sampler_desc.supportArgumentBuffers = info->support_argument_buffers;
  { /* madeira-bcd: native sampler reduction (tools/patch-winemetal-sampler-reduction.py) */
    static int on = -1, said;
    uint8_t tag = ((const uint8_t *)info)[__builtin_offsetof(struct WMTSamplerInfo, support_argument_buffers) + 1];
    if (on < 0) on = madeira_cfg_int("sampler-reduction", 0) == 3;
    if (on && (tag == 0xA1 || tag == 0xA2)) {
      SEL sel = sel_registerName("setReductionMode:");
      int ok = [device supportsFamily:(MTLGPUFamily)1010] && [sampler_desc respondsToSelector:sel];
      if (ok) ((void (*)(id, SEL, NSUInteger))objc_msgSend)(sampler_desc, sel, (NSUInteger)(tag & 3));
      if (said++ < 6)
        fprintf(stderr, "[sampler-reduction] madeira-bcd %s sampler: %s (min %lu mag %lu mip %lu)\n",
                tag == 0xA1 ? "MINIMUM" : "MAXIMUM",
                ok ? "Metal reductionMode set" : "this device has no Metal reduction (needs an Apple10 GPU and iOS 26) -- averaging",
                (unsigned long)info->min_filter, (unsigned long)info->mag_filter, (unsigned long)info->mip_filter);
    }
  }

  id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sampler_desc];
  info->gpu_resource_id = info->support_argument_buffers ? [sampler gpuResourceID]._impl : 0;
  params->ret = (obj_handle_t)sampler;
  [sampler_desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newDepthStencilState(void *obj) {
  struct unixcall_mtldevice_newdepthstencilstate *params = obj;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTDepthStencilInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof(struct WMTDepthStencilInfo); w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTDepthStencilInfo));
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_NEW_DSS_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTDepthStencilInfo *info = params->info.ptr;

  MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
  desc.depthCompareFunction = (MTLCompareFunction)info->depth_compare_function;
  desc.depthWriteEnabled = info->depth_write_enabled;

  if (info->front_stencil.enabled) {
    desc.frontFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->front_stencil.depth_stencil_pass_op;
    desc.frontFaceStencil.depthFailureOperation = (MTLStencilOperation)info->front_stencil.depth_fail_op;
    desc.frontFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->front_stencil.stencil_fail_op;
    desc.frontFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->front_stencil.stencil_compare_function;
    desc.frontFaceStencil.writeMask = info->front_stencil.write_mask;
    desc.frontFaceStencil.readMask = info->front_stencil.read_mask;
  }

  if (info->back_stencil.enabled) {
    desc.backFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->back_stencil.depth_stencil_pass_op;
    desc.backFaceStencil.depthFailureOperation = (MTLStencilOperation)info->back_stencil.depth_fail_op;
    desc.backFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->back_stencil.stencil_fail_op;
    desc.backFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->back_stencil.stencil_compare_function;
    desc.backFaceStencil.writeMask = info->back_stencil.write_mask;
    desc.backFaceStencil.readMask = info->back_stencil.read_mask;
  }

  params->ret = (obj_handle_t)[device newDepthStencilStateWithDescriptor:desc];
  [desc release];
  return STATUS_SUCCESS;
}

/* iOS-Madeira 2026-05-13: iPhone GPUs (Apple7/Apple8 = A14/A15) lack native
 * BC (DXT/BPTC) texture support — that's Apple9 / Mac2 only. Games like
 * Thumper unconditionally CreateTexture2D(BC1) on their .pc cache files,
 * which then dies in Metal's MTLTextureDescriptor validateWithDevice.
 *
 * Tier-1 fix: remap BC formats to RGBA8 (or matching narrower format) so
 * the descriptor validates. The uploaded BC blob will be interpreted as
 * RGBA8 garbage — black/noise textures with correct geometry. Acceptable
 * for boot validation; tier-3 CPU decompression will follow once a first
 * frame renders. */
static enum WMTPixelFormat remap_unsupported_bc(enum WMTPixelFormat fmt, bool bc_supported) {
  if (bc_supported)
    return fmt;
  switch (fmt) {
  case WMTPixelFormatBC1_RGBA:
  case WMTPixelFormatBC2_RGBA:
  case WMTPixelFormatBC3_RGBA:
  case WMTPixelFormatBC7_RGBAUnorm:
    return WMTPixelFormatRGBA8Unorm;
  case WMTPixelFormatBC1_RGBA_sRGB:
  case WMTPixelFormatBC2_RGBA_sRGB:
  case WMTPixelFormatBC3_RGBA_sRGB:
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    return WMTPixelFormatRGBA8Unorm_sRGB;
  case WMTPixelFormatBC4_RUnorm:
    return WMTPixelFormatR8Unorm;
  case WMTPixelFormatBC4_RSnorm:
    return WMTPixelFormatR8Snorm;
  case WMTPixelFormatBC5_RGUnorm:
    return WMTPixelFormatRG8Unorm;
  case WMTPixelFormatBC5_RGSnorm:
    return WMTPixelFormatRG8Snorm;
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatBC6H_RGBUfloat:
    return WMTPixelFormatRGBA16Float;
  default:
    return fmt;
  }
}

/* Cached per-device check — set on first to_metal_pixel_format call.
 * Safe because Madeira runs a single MTLDevice. */
static int g_bc_supported_cached = -1;
static bool query_bc_support(void) {
  if (__builtin_expect(g_bc_supported_cached >= 0, 1))
    return g_bc_supported_cached != 0;
  /* In remote mode this must describe the HOST gpu. The local probe below
   * creates an MTLDevice directly -- which both answers for the wrong machine
   * and creates a local Metal object in a mode that is supposed to have none. */
  if (wmtr_enabled()) {
    g_bc_supported_cached = wmtr_host_bc();
    return g_bc_supported_cached != 0;
  }
  bool supported = false;
  int float32_filter = -1;
  char dev_class[64] = "?";
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (dev) {
      snprintf(dev_class, sizeof(dev_class), "%s", object_getClassName(dev));   /* ml1249: MTLDebugDevice = validation on */
      if ([dev respondsToSelector:@selector(supportsBCTextureCompression)])
        supported = [dev supportsBCTextureCompression];
      if ([dev respondsToSelector:@selector(supports32BitFloatFiltering)])
        float32_filter = [dev supports32BitFloatFiltering] ? 1 : 0;
      [dev release];
    }
  }
  g_bc_supported_cached = supported ? 1 : 0;
  /* iOS-Madeira 2026-05-18: one-shot log so we can see if A15+ supports BC
   * natively (would skip all the BC decoder work). Fires exactly once
   * per process — first call to to_metal_pixel_format.
   * ml1248: plus 32-bit float filtering, which Apple7/8 iPads have or lack per
   * GPU -- a linear sampler on R32F/RG32F/RGBA32F without it is undefined. */
  dprintf(STDERR_FILENO,
          "[iOS DXMT] supportsBCTextureCompression = %s supports32BitFloatFiltering = %s MTL_DEBUG_LAYER=%s device class %s\n",
          supported ? "YES" : "NO",
          float32_filter < 0 ? "?" : (float32_filter ? "YES" : "NO"),
          getenv("MTL_DEBUG_LAYER") ? getenv("MTL_DEBUG_LAYER") : "unset", dev_class);
  return supported;
}

MTLPixelFormat to_metal_pixel_format(enum WMTPixelFormat format) {
  enum WMTPixelFormat stripped = (enum WMTPixelFormat)ORIGINAL_FORMAT(format);
  {
    /* ml678: prove sRGB survives the BC remap instead of reading the switch and
     * assuming. A BC1_sRGB landing in a linear RGBA8 would wash every albedo
     * out -- one candidate for the flat look that remains after the BC6H fix. */
    enum WMTPixelFormat before = stripped;
    stripped = remap_unsupported_bc(stripped, query_bc_support());
    if (before != stripped) {
      static struct { unsigned s, d, n; } tbl[24];
      static unsigned tn;
      unsigned i;
      for (i = 0; i < tn; i++) if (tbl[i].s == before && tbl[i].d == stripped) break;
      if (i == tn && tn < 24) { tbl[tn].s = before; tbl[tn].d = stripped; tbl[tn].n = 0; tn++; }
      if (i < 24) {
        tbl[i].n++;
        if (tbl[i].n == 1 || (tbl[i].n % 512) == 0)
          fprintf(stderr, "[bc-remap] ml678 %u -> %u  n=%u  (sRGB-in=%d sRGB-out=%d)\n",
                  before, stripped, tbl[i].n,
                  (int)(before == WMTPixelFormatBC1_RGBA_sRGB || before == WMTPixelFormatBC2_RGBA_sRGB ||
                        before == WMTPixelFormatBC3_RGBA_sRGB || before == WMTPixelFormatBC7_RGBAUnorm_sRGB),
                  (int)(stripped == WMTPixelFormatRGBA8Unorm_sRGB));
      }
    }
  }
  return (MTLPixelFormat)stripped;
}

/* iOS-Madeira 2026-05-13: When BC textures are remapped to RGBA8 by
 * to_metal_pixel_format, the game continues to upload BC-compressed bytes
 * with BC row pitch. Metal's replaceRegion/copyFromBuffer validators will
 * abort if bytesPerRow < width * bytes_per_pixel for the (now RGBA8)
 * destination. This helper returns false when the upload would trip that
 * check, letting the call site skip rather than abort. The texture stays
 * zero/garbage — fine for boot validation. */
static bool format_bytes_per_pixel(MTLPixelFormat fmt, size_t *bpp_out) {
  switch (fmt) {
  case MTLPixelFormatA8Unorm:
  case MTLPixelFormatR8Unorm:
  case MTLPixelFormatR8Snorm:
  case MTLPixelFormatR8Uint:
  case MTLPixelFormatR8Sint:
  case MTLPixelFormatStencil8:
    *bpp_out = 1; return true;
  case MTLPixelFormatR16Unorm:
  case MTLPixelFormatR16Snorm:
  case MTLPixelFormatR16Uint:
  case MTLPixelFormatR16Sint:
  case MTLPixelFormatR16Float:
  case MTLPixelFormatRG8Unorm:
  case MTLPixelFormatRG8Snorm:
  case MTLPixelFormatRG8Uint:
  case MTLPixelFormatRG8Sint:
  case MTLPixelFormatDepth16Unorm:
    *bpp_out = 2; return true;
  case MTLPixelFormatRGBA8Unorm:
  case MTLPixelFormatRGBA8Unorm_sRGB:
  case MTLPixelFormatRGBA8Snorm:
  case MTLPixelFormatRGBA8Uint:
  case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatBGRA8Unorm:
  case MTLPixelFormatBGRA8Unorm_sRGB:
  case MTLPixelFormatRG16Unorm:
  case MTLPixelFormatRG16Snorm:
  case MTLPixelFormatRG16Uint:
  case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRG16Float:
  case MTLPixelFormatR32Uint:
  case MTLPixelFormatR32Sint:
  case MTLPixelFormatR32Float:
  case MTLPixelFormatDepth32Float:
  case MTLPixelFormatRGB10A2Unorm:
  case MTLPixelFormatRGB10A2Uint:
  case MTLPixelFormatBGR10A2Unorm:
  case MTLPixelFormatRG11B10Float:
  case MTLPixelFormatRGB9E5Float:
    *bpp_out = 4; return true;
  case MTLPixelFormatRGBA16Unorm:
  case MTLPixelFormatRGBA16Snorm:
  case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatRGBA16Float:
  case MTLPixelFormatRG32Uint:
  case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRG32Float:
  case MTLPixelFormatDepth32Float_Stencil8:
    *bpp_out = 8; return true;
  case MTLPixelFormatRGBA32Uint:
  case MTLPixelFormatRGBA32Sint:
  case MTLPixelFormatRGBA32Float:
    *bpp_out = 16; return true;
  default:
    return false;
  }
}

static bool texture_upload_pitch_ok(id<MTLTexture> tex, size_t width, size_t bytes_per_row) {
  if (bytes_per_row == 0)
    return true;
  size_t bpp;
  if (!format_bytes_per_pixel([tex pixelFormat], &bpp))
    return true;
  return bytes_per_row >= width * bpp;
}

/* madeira_d3d12 copies ONE plane of a combined depth-stencil texture from a
 * buffer and names it in reserved[0] (1 = depth, 2 = stencil, the
 * MTLBlitOption values); Metal leaves a buffer->texture copy into such a
 * texture without the option undefined. Other producers may leave reserved[0]
 * uninitialised, so it counts only for a combined depth-stencil destination. */
static MTLBlitOption b2t_plane_option(id<MTLTexture> dst, uint16_t value) {
  if (value != MTLBlitOptionDepthFromDepthStencil && value != MTLBlitOptionStencilFromDepthStencil)
    return MTLBlitOptionNone;
  if ([dst pixelFormat] != MTLPixelFormatDepth32Float_Stencil8)
    return MTLBlitOptionNone;
  return (MTLBlitOption)value;
}

void
fill_texture_descriptor(MTLTextureDescriptor *desc, struct WMTTextureInfo *info) {
  desc.textureType = (MTLTextureType)info->type;
  desc.pixelFormat = to_metal_pixel_format(info->pixel_format);
  desc.width = info->width;
  desc.height = info->height;
  desc.depth = info->depth;
  desc.arrayLength = info->array_length;
  desc.mipmapLevelCount = info->mipmap_level_count;
  desc.sampleCount = info->sample_count;
  desc.usage = (MTLTextureUsage)info->usage;
  desc.resourceOptions = madeira_cpu_cache_mode((MTLResourceOptions)info->options);
};

void
extract_texture_descriptor(id<MTLTexture> desc, struct WMTTextureInfo *info) {
  info->type = desc.textureType;
  info->pixel_format = desc.pixelFormat;
  info->width = desc.width;
  info->height = desc.height;
  info->depth = desc.depth;
  info->array_length = desc.arrayLength;
  info->mipmap_level_count = desc.mipmapLevelCount;
  info->sample_count = desc.sampleCount;
  info->usage = desc.usage;
  info->options = (enum WMTResourceOptions)desc.resourceOptions;
  info->reserved = 0;
};

static NTSTATUS
_MTLDevice_newTexture(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  if (wmtr_enabled()) {
    struct WMTTextureInfo *ti = params->info.ptr;
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTTextureInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof *ti; w->extra_count = 0;
    memcpy(buf + sizeof *w, ti, sizeof *ti);
    struct rm_ret_handle_u64 r;
    if (wmtr_call(RM_OP_NEW_TEXTURE_FULL, buf, sizeof buf, &r, sizeof r, 0) == RM_OK && r.handle) {
      params->ret = r.handle;
      ti->gpu_resource_id = r.value;
    } else {
      params->ret = 0; ti->gpu_resource_id = 0;
      fprintf(stderr, "[wmt-remote] host could not create a %ux%u texture (format %u)\n",
              ti->width, ti->height, (unsigned)ti->pixel_format);
    }
    /* Mach-port texture sharing cannot work across machines. */
    ti->mach_port = 0;
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  /* madeira-bcd: mtl-tex-fail (night round 2026-11-11, G10 S9: The Witness, Tomb Raider, Transformers, Danganronpa): Metal's descriptor validation
   * aborts the process (SIGABRT, not an exception) on a size beyond the device's limit; refuse the sizes no Apple GPU accepts. */
  if (desc.textureType != MTLTextureTypeTextureBuffer &&
      (desc.width > 32768 || desc.height > 32768 || desc.depth > 2048 || desc.arrayLength > 2048)) {
    static unsigned madeira_tex_refused;
    unsigned n = __atomic_add_fetch(&madeira_tex_refused, 1, __ATOMIC_RELAXED);
    if (n <= 8 || (n & (n - 1)) == 0)
      fprintf(stderr, "[mtl-tex-fail] madeira-bcd #%u: refused %lux%lux%lu (array %lu, mips %lu, format %lu, type %lu, usage 0x%lx): "
              "Metal aborts on a size above every Apple GPU's limit (32768; 3D depth and array length 2048)\n",
              n, (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth, (unsigned long)desc.arrayLength,
              (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
              (unsigned long)desc.usage);
    params->ret = 0;
    info->gpu_resource_id = 0;
    info->mach_port = 0;
    [desc release];
    return STATUS_SUCCESS;
  }

  id<MTLTexture> ret = [device newTextureWithDescriptor:desc];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;
  { /* madeira-bcd: float experiments -- 32-bit float textures a shader may sample */
    static int caps_logged;
    static unsigned f32_count;
    MTLPixelFormat pf = desc.pixelFormat;
    if (!caps_logged) {
      caps_logged = 1;
      BOOL filt = [device respondsToSelector:@selector(supports32BitFloatFiltering)]
                      ? [device supports32BitFloatFiltering] : NO;
      fprintf(stderr, "[f32-tex] madeira-bcd device %s: supports32BitFloatFiltering=%d apple7=%d apple8=%d apple9=%d\n",
              [[device name] UTF8String], (int)filt, (int)[device supportsFamily:MTLGPUFamilyApple7],
              (int)[device supportsFamily:MTLGPUFamilyApple8], (int)[device supportsFamily:MTLGPUFamilyApple9]);
    }
    if ((pf == MTLPixelFormatR32Float || pf == MTLPixelFormatRG32Float || pf == MTLPixelFormatRGBA32Float) &&
        (desc.usage & MTLTextureUsageShaderRead)) {
      f32_count++;
      if (f32_count <= 12 || (f32_count & 255) == 0)
        fprintf(stderr, "[f32-tex] madeira-bcd sampled 32-bit float texture #%u: format %lu %lux%lu mips %lu usage 0x%lx\n",
                f32_count, (unsigned long)pf, (unsigned long)desc.width, (unsigned long)desc.height,
                (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.usage);
    }
  }
  madeira_gt_note_texture(ret);   /* madeira-bcd: gpu trace */

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_newTexture(void *obj) {
  struct unixcall_mtlbuffer_newtexture *params = obj;
  id<MTLBuffer> buffer = (id<MTLBuffer>)params->buffer;
  struct WMTTextureInfo *info = params->info.ptr;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_buf_texture) + sizeof(struct WMTTextureInfo)];
    struct rm_buf_texture *a = (void *)buf;
    a->buffer = params->buffer; a->offset = params->offset;
    a->bytes_per_row = params->bytes_per_row;
    memcpy(buf + sizeof *a, info, sizeof *info);
    struct rm_ret_handle_u64 r;
    if (wmtr_call(RM_OP_BUFFER_NEW_TEXTURE, buf, sizeof buf, &r, sizeof r, 0) == RM_OK && r.handle) {
      params->ret = r.handle;
      info->gpu_resource_id = r.value;
    } else {
      params->ret = 0; info->gpu_resource_id = 0;
      fprintf(stderr, "[wmt-remote] host could not make a buffer-backed %ux%u texture\n",
              info->width, info->height);
    }
    info->mach_port = 0;
    return STATUS_SUCCESS;
  }
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  wmt_stale_check(buffer, "buffer newTexture view");   /* ml1156 */
  id<MTLTexture> ret = [buffer newTextureWithDescriptor:desc offset:params->offset bytesPerRow:params->bytes_per_row];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
}

static inline MTLTextureSwizzleChannels
to_metal_swizzle(struct WMTTextureSwizzleChannels swizzle, enum WMTPixelFormat format) {
  if (format & WMTPixelFormatRGB1Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.r, (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormatR001Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.r, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormat0R01Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleOne, (MTLTextureSwizzle)swizzle.r, MTLTextureSwizzleOne, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormatGBARSwizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b, (MTLTextureSwizzle)swizzle.a,
        (MTLTextureSwizzle)swizzle.r
    );
  }
  return MTLTextureSwizzleChannelsMake(
      (MTLTextureSwizzle)swizzle.r, (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b,
      (MTLTextureSwizzle)swizzle.a
  );
}

static NTSTATUS
_MTLTexture_newTextureView(void *obj) {
  struct unixcall_mtltexture_newtextureview *params = obj;
  if (wmtr_enabled()) {
    /* ml820: the swizzle was sent as 0 and the host built the view without
     * one, so every channel remap DXMT relies on (forced alpha, R001, GBAR,
     * DXGI format flags) was silently dropped. Send the four EFFECTIVE
     * channels exactly as the local path computes them. */
    MTLTextureSwizzleChannels sw = to_metal_swizzle(params->swizzle, params->format);
    uint32_t packed = (uint32_t)sw.red | ((uint32_t)sw.green << 8) |
                      ((uint32_t)sw.blue << 16) | ((uint32_t)sw.alpha << 24);
    struct rm_tex_view a = { params->texture, (uint32_t)params->format,
                             (uint32_t)params->texture_type,
                             params->level_start, params->level_count,
                             params->slice_start, params->slice_count, packed };
    struct rm_ret_handle_u64 r;
    if (wmtr_call(RM_OP_NEW_TEXTURE_VIEW, &a, sizeof a, &r, sizeof r, 0) == RM_OK) {
      params->ret = r.handle; params->gpu_resource_id = r.value;
    } else { params->ret = 0; params->gpu_resource_id = 0; }
    return STATUS_SUCCESS;
  }
  id<MTLTexture> texture = (id<MTLTexture>)params->texture;

  id<MTLTexture> ret = [texture
      newTextureViewWithPixelFormat:to_metal_pixel_format(params->format)
                        textureType:(MTLTextureType)params->texture_type
                             levels:NSMakeRange(params->level_start, params->level_count)
                             slices:NSMakeRange(params->slice_start, params->slice_count)
                            swizzle:to_metal_swizzle(params->swizzle, params->format)];
  params->ret = (obj_handle_t)ret;
  params->gpu_resource_id = [ret gpuResourceID]._impl;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_minimumLinearTextureAlignmentForPixelFormat(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_MIN_LINEAR_ALIGN, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 256;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle minimumLinearTextureAlignmentForPixelFormat:to_metal_pixel_format(params->arg)];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newLibrary(void *obj) {
  struct unixcall_mtldevice_newlibrary *params = obj;
  if (wmtr_enabled()) {
    /* DispatchData stays guest-local (it is a byte container, not an identity),
     * so the metallib BYTES are what travel. dispatch_data_create_map hands us
     * one contiguous view even when the data is a composite of regions. */
    const void *bytes = NULL; size_t len = 0;
    dispatch_data_t flat = dispatch_data_create_map((dispatch_data_t)params->data, &bytes, &len);
    params->ret_error = 0;
    params->ret_library = 0;
    if (flat && bytes && len && len <= RM_CHUNK_BYTES) {
      /* The host builds its OWN dispatch_data from these bytes, then the
       * library from that. Two round trips for three libraries is nothing. */
      uint8_t *msg = malloc(len);
      if (msg) {
        memcpy(msg, bytes, len);
        struct rm_ret_handle rd_;
        if (wmtr_call(RM_OP_DISPATCH_DATA, msg, (uint32_t)len, &rd_, sizeof rd_, 0) == RM_OK) {
          struct rm_arg_handle_u64 a = { params->device, rd_.handle };
          struct rm_ret_handle rl;
          if (wmtr_call(RM_OP_NEW_LIBRARY_DATA, &a, sizeof a, &rl, sizeof rl, 0) == RM_OK)
            params->ret_library = rl.handle;
          struct rm_arg_handle da = { rd_.handle };   /* the library holds its own ref */
          wmtr_call(RM_OP_RELEASE, &da, sizeof da, 0, 0, 0);
        }
        free(msg);
      }
    } else if (len > RM_CHUNK_BYTES) {
      fprintf(stderr, "[wmt-remote] metallib is %zu bytes, over the %u cap -- not sent\n",
              len, RM_CHUNK_BYTES);
    }
    if (flat) dispatch_release(flat);
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  NSError *err = NULL;
  params->ret_library = (obj_handle_t)[device newLibraryWithData:(dispatch_data_t)params->data error:&err];
  params->ret_error = (obj_handle_t)err;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLibrary_newFunction(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  if (wmtr_enabled()) {
    /* arg is a guest pointer to a C string; the NAME crosses, never the pointer. */
    const char *nm = (const char *)params->arg;
    size_t nlen = nm ? strlen(nm) : 0;
    params->ret = 0;
    if (nlen && nlen < 1024) {
      uint8_t buf[sizeof(struct rm_arg_handle) + 1024];
      struct rm_arg_handle *a = (void *)buf;
      a->handle = params->handle;
      memcpy(buf + sizeof *a, nm, nlen);
      struct rm_ret_handle r;
      if (wmtr_call(RM_OP_NEW_FUNCTION, buf, (uint32_t)(sizeof *a + nlen), &r, sizeof r, 0) == RM_OK)
        params->ret = r.handle;
      if (!params->ret)
        fprintf(stderr, "[wmt-remote] newFunction(\"%s\") returned nothing\n", nm);
    }
    return STATUS_SUCCESS;
  }
  id<MTLLibrary> library = (id<MTLLibrary>)params->handle;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->arg encoding:NSUTF8StringEncoding];
  params->ret = (obj_handle_t)[library newFunctionWithName:name];
  [name release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_lengthOfBytesUsingEncoding(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  params->ret = (uint64_t)[(NSString *)params->handle lengthOfBytesUsingEncoding:(NSStringEncoding)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_description(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(NSObject *)params->handle description];
  return STATUS_SUCCESS;
}

/* PIPELINE ARCHIVE (madeira.cfg pso-archive = 1, read by madeira-d3d12;
 * default 0). Metal keeps what it compiled in its own cache, which iOS can empty
 * between sessions: logs 2026-10-26 found 6,904 of 6,986 pipelines there in one
 * session and 19 of the first 500 in the next, which then compiled for minutes at
 * 420-550 ms each. madeira-d3d12 names a directory (MadeiraCtl op 11: its shader
 * cache build directory, one folder per executable). Every render and compute
 * pipeline created below looks in the archives saved there first
 * (MTLPipelineOptionFailOnBinaryArchiveMiss, so a miss costs a lookup, not a
 * compile). A pipeline that is not there is created as before and added, on a
 * utility queue, to an open archive that is saved as the next chunk file every
 * MADEIRA_ARCH_CHUNK pipelines and 10 s after the last one; a saved chunk joins
 * the lookup list at once. A chunk Metal cannot load (another OS or GPU) is
 * deleted. The files live in the app's Documents (the Wine prefix), which iOS
 * does not purge. madeira-d3d12 names a directory that outlives builds (a new
 * build's converter that writes the same shader finds it; a changed shader is
 * a miss), so the chunks are capped: MADEIRA_PSO_ARCHIVE_MB (default 1024) in
 * all, the oldest deleted at load down to three quarters of it, and no chunk
 * added once a session reaches it.
 *
 * Inline add (log 2026-10-27 01:00, the first session with an empty directory):
 * the queue add compiled every pipeline a second time (avg 94 ms rising to
 * 403 ms an add, one queue) and kept 1,536 of the 6,027 misses by the end. A
 * miss now takes one of MADEIRA_ARCH_SLOTS open archives (one thread at a time),
 * is compiled once by the add and created from that archive; with every slot
 * busy, or the add refused, it is created and queued as before. A full slot is
 * saved as a chunk on the queue. MADEIRA_PSO_ARCHIVE_INLINE=0 = the queue only. */
#include <dirent.h>
#define MADEIRA_ARCH_CHUNK 128
static char madeira_arch_dir[1024];
static _Atomic int madeira_arch_named;           /* 0 none, 1 being written, 2 ready */
static os_unfair_lock madeira_arch_lock = OS_UNFAIR_LOCK_INIT;
static NSArray *madeira_arch_list;               /* saved chunks; replaced whole, never mutated */
static dispatch_queue_t madeira_arch_q;          /* adds and saves, in order */
static id<MTLDevice> madeira_arch_device;
static id<MTLBinaryArchive> madeira_arch_open;   /* madeira_arch_q only */
static unsigned madeira_arch_open_n, madeira_arch_next, madeira_arch_timer;
static uint64_t madeira_arch_last_add;
static _Atomic unsigned long long madeira_arch_bytes, madeira_arch_cap;   /* all chunks; the cap */
static _Atomic long madeira_arch_hits, madeira_arch_misses, madeira_arch_added, madeira_arch_add_failed;
static _Atomic uint64_t madeira_arch_add_ns;
#define MADEIRA_ARCH_SLOTS 4
static struct madeira_arch_slot {
  os_unfair_lock lock;
  id<MTLBinaryArchive> open;
  unsigned n;
  uint64_t last;
} madeira_arch_slots[MADEIRA_ARCH_SLOTS];
static _Atomic long madeira_arch_inline, madeira_arch_inline_slow;
static _Atomic uint64_t madeira_arch_inline_add_ns, madeira_arch_inline_create_ns;

static int madeira_arch_inline_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("MADEIRA_PSO_ARCHIVE_INLINE");
    on = !(e && !strcmp(e, "0"));
  }
  return on;
}

static int madeira_arch_name(const char *dir) {
  int expect = 0;
  if (!dir || !*dir || strlen(dir) >= sizeof madeira_arch_dir) return 0;
  if (!atomic_compare_exchange_strong(&madeira_arch_named, &expect, 1))
    return !strcmp(madeira_arch_dir, dir);   /* named already: the same directory is fine */
  strcpy(madeira_arch_dir, dir);
  mkdir(madeira_arch_dir, 0755);
  atomic_store_explicit(&madeira_arch_named, 2, memory_order_release);
  return 1;
}

static id<MTLBinaryArchive> madeira_arch_open_file(const char *path, NSError **err) {
  MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
  id<MTLBinaryArchive> a;
  desc.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
  a = [madeira_arch_device newBinaryArchiveWithDescriptor:desc error:err];
  [desc release];
  return a;
}

struct madeira_arch_file { unsigned k; unsigned long long size; };
static int madeira_arch_file_cmp(const void *x, const void *y) {
  unsigned a = ((const struct madeira_arch_file *)x)->k, b = ((const struct madeira_arch_file *)y)->k;
  return a < b ? -1 : a > b;
}

static void madeira_arch_load(id<MTLDevice> device) {
  NSMutableArray *list = [[NSMutableArray alloc] init];
  struct madeira_arch_file *files = NULL;
  unsigned bad = 0, old = 0, next = 0, nfiles = 0, room = 0;
  int prune;
  unsigned long long bytes = 0, total = 0, cap;
  const char *env = getenv("MADEIRA_PSO_ARCHIVE_MB");
  DIR *d;
  struct dirent *e;
  cap = (env && atoi(env) > 0 ? (unsigned long long)atoi(env) : 1024ull) << 20;
  atomic_store_explicit(&madeira_arch_cap, cap, memory_order_relaxed);
  madeira_arch_device = [device retain];
  madeira_arch_q = dispatch_queue_create("madeira.pso-archive",
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
  if ((d = opendir(madeira_arch_dir))) {
    while ((e = readdir(d))) {
      char path[1200];
      unsigned k;
      int used = 0;
      struct stat st;
      if (sscanf(e->d_name, "chunk-%u%n", &k, &used) != 1 || !used) continue;
      snprintf(path, sizeof path, "%s/%s", madeira_arch_dir, e->d_name);
      if (strcmp(e->d_name + used, ".metalar")) { unlink(path); continue; }   /* a save that did not finish */
      if (k >= next) next = k + 1;
      if (stat(path, &st)) continue;
      if (nfiles == room) {
        struct madeira_arch_file *grown = realloc(files, (room = room ? room * 2 : 64) * sizeof *files);
        if (!grown) break;
        files = grown;
      }
      files[nfiles].k = k;
      files[nfiles++].size = (unsigned long long)st.st_size;
      total += (unsigned long long)st.st_size;
    }
    closedir(d);
  }
  if (nfiles) qsort(files, nfiles, sizeof *files, madeira_arch_file_cmp);
  prune = total > cap;
  for (unsigned i = 0; i < nfiles; i++) {
    char path[1200];
    snprintf(path, sizeof path, "%s/chunk-%u.metalar", madeira_arch_dir, files[i].k);
    if (prune && total > cap / 4 * 3) {   /* over the cap: the oldest go, down to three quarters */
      unlink(path);
      total -= files[i].size;
      old++;
      continue;
    }
    @autoreleasepool {
      NSError *err = nil;
      id<MTLBinaryArchive> a = madeira_arch_open_file(path, &err);
      if (a && !err) {
        [list addObject:a];
        bytes += files[i].size;
      } else {
        unlink(path);
        bad++;
      }
      [a release];
    }
  }
  free(files);
  atomic_store_explicit(&madeira_arch_bytes, bytes, memory_order_relaxed);
  madeira_arch_next = next;
  os_unfair_lock_lock(&madeira_arch_lock);
  madeira_arch_list = list;
  os_unfair_lock_unlock(&madeira_arch_lock);
  fprintf(stderr, "[pso-archive] %lu saved chunk(s), %llu MB of %llu, in %s; %u unreadable and %u old chunk(s) "
                  "deleted (madeira.cfg pso-archive, MADEIRA_PSO_ARCHIVE_MB)\n", (unsigned long)list.count, bytes >> 20,
          cap >> 20, madeira_arch_dir, bad, old);
}

static int madeira_arch_full(void) {
  return atomic_load_explicit(&madeira_arch_bytes, memory_order_relaxed) >=
         atomic_load_explicit(&madeira_arch_cap, memory_order_relaxed);
}

/* The saved chunks (retained; the caller releases), an empty list while none is
 * saved yet, or nil when no directory was named. */
static NSArray *madeira_arch_lookup(id<MTLDevice> device) {
  static dispatch_once_t once;
  NSArray *list;
  if (atomic_load_explicit(&madeira_arch_named, memory_order_acquire) != 2 || !device) return nil;
  dispatch_once(&once, ^{ madeira_arch_load(device); });
  os_unfair_lock_lock(&madeira_arch_lock);
  list = [madeira_arch_list retain];
  os_unfair_lock_unlock(&madeira_arch_lock);
  return list;
}

static void madeira_arch_say(const char *what) {
  long added = atomic_load_explicit(&madeira_arch_added, memory_order_relaxed);
  long in = atomic_load_explicit(&madeira_arch_inline, memory_order_relaxed);
  fprintf(stderr, "[pso-archive] %s: %ld pipelines found in the saved chunks, %ld not (%ld added, avg %.1f ms "
                  "an add, %ld failed); inline %ld (avg %.1f ms the add, %.1f ms the create from it, %ld created slowly)\n",
          what,
          atomic_load_explicit(&madeira_arch_hits, memory_order_relaxed),
          atomic_load_explicit(&madeira_arch_misses, memory_order_relaxed), added,
          added ? (double)atomic_load_explicit(&madeira_arch_add_ns, memory_order_relaxed) / 1e6 / added : 0.0,
          atomic_load_explicit(&madeira_arch_add_failed, memory_order_relaxed), in,
          in ? (double)atomic_load_explicit(&madeira_arch_inline_add_ns, memory_order_relaxed) / 1e6 / in : 0.0,
          in ? (double)atomic_load_explicit(&madeira_arch_inline_create_ns, memory_order_relaxed) / 1e6 / in : 0.0,
          atomic_load_explicit(&madeira_arch_inline_slow, memory_order_relaxed));
}

static void madeira_arch_note_hit(void) {
  long n = atomic_fetch_add_explicit(&madeira_arch_hits, 1, memory_order_relaxed) + 1;
  if (n == 1 || (n % 2000) == 0) madeira_arch_say(n == 1 ? "first pipeline from the saved chunks" : "so far");
}

/* madeira_arch_q: an archive of n pipelines becomes the next chunk file and joins
 * the lookup list. The caller keeps its reference. */
static void madeira_arch_save_archive(id<MTLBinaryArchive> open, unsigned n) {
  char tmp[1200], path[1200];
  NSError *err = nil;
  unsigned k;
  id<MTLBinaryArchive> a;
  struct stat st;
  BOOL ok;
  if (!open || !n) return;
  k = madeira_arch_next++;
  snprintf(tmp, sizeof tmp, "%s/chunk-%u.tmp", madeira_arch_dir, k);
  snprintf(path, sizeof path, "%s/chunk-%u.metalar", madeira_arch_dir, k);
  ok = [open serializeToURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp]] error:&err];
  if (!ok || err || rename(tmp, path)) {
    unlink(tmp);
    fprintf(stderr, "[pso-archive] chunk %u NOT saved (%u pipelines): %s\n", k, n,
            err ? [[err localizedDescription] UTF8String] : "rename failed");
    return;
  }
  if (!stat(path, &st)) atomic_fetch_add_explicit(&madeira_arch_bytes, (unsigned long long)st.st_size, memory_order_relaxed);
  err = nil;
  a = madeira_arch_open_file(path, &err);
  if (a && !err) {
    NSArray *old;
    os_unfair_lock_lock(&madeira_arch_lock);
    old = madeira_arch_list;
    madeira_arch_list = [[old arrayByAddingObject:a] retain];
    os_unfair_lock_unlock(&madeira_arch_lock);
    [old release];
  }
  [a release];
  {
    char what[160];
    snprintf(what, sizeof what, "chunk %u saved, %u pipelines, %lld KB", k, n,
             stat(path, &st) ? -1ll : (long long)(st.st_size >> 10));
    madeira_arch_say(what);
  }
}

/* madeira_arch_q: the queue's open archive. */
static void madeira_arch_save(void) {
  unsigned n = madeira_arch_open_n;
  madeira_arch_open_n = 0;
  madeira_arch_save_archive(madeira_arch_open, n);
  [madeira_arch_open release];
  madeira_arch_open = nil;
}

/* madeira_arch_q: a slot's archive, handed over when it filled up or went idle. */
static void madeira_arch_save_handed(id<MTLBinaryArchive> open, unsigned n) {
  dispatch_async(madeira_arch_q, ^{
    @autoreleasepool { madeira_arch_save_archive(open, n); }
    [open release];
  });
}

/* madeira_arch_q: save the open archive once 10 s have passed without an add. */
static void madeira_arch_arm(void) {
  if (madeira_arch_timer) return;
  madeira_arch_timer = 1;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), madeira_arch_q, ^{
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int again = 0;
    madeira_arch_timer = 0;
    if (madeira_arch_open_n) {
      if (now - madeira_arch_last_add >= 9500000000ull) madeira_arch_save();
      else again = 1;
    }
    for (unsigned i = 0; i < MADEIRA_ARCH_SLOTS; i++) {   /* a slot in use is busy, not idle */
      struct madeira_arch_slot *s = &madeira_arch_slots[i];
      if (!os_unfair_lock_trylock(&s->lock)) { again = 1; continue; }
      if (s->n && now - s->last >= 9500000000ull) {
        @autoreleasepool { madeira_arch_save_archive(s->open, s->n); }
        [s->open release];
        s->open = nil;
        s->n = 0;
      } else if (s->n) {
        again = 1;
      }
      os_unfair_lock_unlock(&s->lock);
    }
    if (again) madeira_arch_arm();
  });
}

/* A pipeline the saved chunks did not have, created: add its functions to the
 * open archive. kind 0 render, 1 compute. The descriptor is copied (the copy
 * holds the functions); its lookup list is cleared. */
static void madeira_arch_add(id descriptor, int kind) {
  id copy;
  if (madeira_arch_full()) return;
  copy = [descriptor copy];
  [copy setBinaryArchives:nil];
  atomic_fetch_add_explicit(&madeira_arch_misses, 1, memory_order_relaxed);
  dispatch_async(madeira_arch_q, ^{
    @autoreleasepool {
      NSError *err = nil;
      BOOL ok = NO;
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (!madeira_arch_open && !madeira_arch_full()) {
        MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
        madeira_arch_open = [madeira_arch_device newBinaryArchiveWithDescriptor:desc error:&err];
        [desc release];
        err = nil;
      }
      if (madeira_arch_open)
        ok = kind ? [madeira_arch_open addComputePipelineFunctionsWithDescriptor:copy error:&err]
                  : [madeira_arch_open addRenderPipelineFunctionsWithDescriptor:copy error:&err];
      [copy release];
      madeira_arch_last_add = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (ok && !err) {
        atomic_fetch_add_explicit(&madeira_arch_added, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&madeira_arch_add_ns, madeira_arch_last_add - t0, memory_order_relaxed);
        if (++madeira_arch_open_n >= MADEIRA_ARCH_CHUNK) madeira_arch_save();
      } else if (atomic_fetch_add_explicit(&madeira_arch_add_failed, 1, memory_order_relaxed) < 3) {
        fprintf(stderr, "[pso-archive] an add failed: %s\n",
                err ? [[err localizedDescription] UTF8String] : "no open archive");
      }
      if (madeira_arch_open_n) madeira_arch_arm();
    }
  });
}

/* A pipeline the saved chunks did not have: compiled once by an add to a slot's
 * archive and created from it; the pipeline (retained), or 0 with *err untouched
 * when no slot was free or the add refused it (the caller creates and queues it).
 * kind 0 render, 1 compute. */
static obj_handle_t madeira_arch_create(id<MTLDevice> device, id descriptor, int kind, MTLPipelineOption options,
                                        NSError **err) {
  struct madeira_arch_slot *s = NULL;
  obj_handle_t pso = 0;
  NSError *e = nil;
  BOOL ok;
  uint64_t t0, t1, t2;
  if (!madeira_arch_inline_on() || !madeira_arch_q || madeira_arch_full()) return 0;
  for (unsigned i = 0; i < MADEIRA_ARCH_SLOTS && !s; i++)
    if (os_unfair_lock_trylock(&madeira_arch_slots[i].lock)) s = &madeira_arch_slots[i];
  if (!s) return 0;
  if (!s->open) {
    MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
    s->open = [device newBinaryArchiveWithDescriptor:desc error:&e];
    [desc release];
    e = nil;
  }
  t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  ok = s->open && (kind ? [s->open addComputePipelineFunctionsWithDescriptor:descriptor error:&e]
                        : [s->open addRenderPipelineFunctionsWithDescriptor:descriptor error:&e]);
  t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (ok && !e) {
    [descriptor setBinaryArchives:@[ s->open ]];
    pso = kind ? (obj_handle_t)[device newComputePipelineStateWithDescriptor:descriptor options:options
                                                                  reflection:nil error:err]
               : (obj_handle_t)[device newRenderPipelineStateWithDescriptor:descriptor options:options
                                                                 reflection:nil error:err];
    [descriptor setBinaryArchives:nil];
    t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    s->last = t2;
    if (pso) {
      atomic_fetch_add_explicit(&madeira_arch_misses, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&madeira_arch_inline, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&madeira_arch_inline_add_ns, t1 - t0, memory_order_relaxed);
      atomic_fetch_add_explicit(&madeira_arch_inline_create_ns, t2 - t1, memory_order_relaxed);
      if (t2 - t1 > 20000000ull)   /* not taken from the archive: compiled again */
        atomic_fetch_add_explicit(&madeira_arch_inline_slow, 1, memory_order_relaxed);
      if (++s->n >= MADEIRA_ARCH_CHUNK) {
        madeira_arch_save_handed(s->open, s->n);   /* the queue takes the reference */
        s->open = nil;
        s->n = 0;
      }
    }
  } else if (atomic_fetch_add_explicit(&madeira_arch_add_failed, 1, memory_order_relaxed) < 3) {
    fprintf(stderr, "[pso-archive] an inline add failed: %s\n",
            e ? [[e localizedDescription] UTF8String] : "no open archive");
  }
  os_unfair_lock_unlock(&s->lock);
  if (pso) dispatch_async(madeira_arch_q, ^{ madeira_arch_arm(); });
  return pso;
}

static NTSTATUS
_MTLDevice_newComputePipelineState(void *obj) {
  struct unixcall_mtldevice_newcomputepso *params = obj;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTComputePipelineInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof(struct WMTComputePipelineInfo); w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTComputePipelineInfo));
    struct rm_ret_handle r;
    params->ret_error = 0;
    params->ret_pso = (wmtr_call(RM_OP_NEW_COMPUTE_PSO_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTComputePipelineInfo *info = params->info.ptr;
  MTLComputePipelineDescriptor *descriptor = [[MTLComputePipelineDescriptor alloc] init];
  NSError *err = NULL;
  descriptor.computeFunction = (id<MTLFunction>)info->compute_function;
  descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth = info->tgsize_is_multiple_of_sgwidth;
  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_buffers & (1 << i))
      descriptor.buffers[i].mutability = MTLMutabilityImmutable;
  }
  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  NSArray *madeira_arch = descriptor.binaryArchives ? nil : madeira_arch_lookup(device);
  params->ret_pso = 0;
  if (madeira_arch.count) {   /* pso-archive: the saved chunks first */
    descriptor.binaryArchives = madeira_arch;
    params->ret_pso = (obj_handle_t)[device
        newComputePipelineStateWithDescriptor:descriptor
                                      options:(MTLPipelineOption)(options | MTLPipelineOptionFailOnBinaryArchiveMiss)
                                   reflection:nil
                                        error:&err];
    descriptor.binaryArchives = nil;
    if (params->ret_pso) madeira_arch_note_hit();
    else err = NULL;
  }
  if (!params->ret_pso && madeira_arch)
    params->ret_pso = madeira_arch_create(device, descriptor, 1, options, &err);
  if (!params->ret_pso) {
    err = NULL;
    params->ret_pso =
        (obj_handle_t)[device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
    if (madeira_arch && params->ret_pso && !err) madeira_arch_add(descriptor, 1);
  }
  [madeira_arch release];
  params->ret_error = (obj_handle_t)err;
  madeira_gt_note_pso(params->ret_pso, info->compute_function);   /* madeira-bcd: gpu trace */
  if (!err && info->binary_archive_for_serialization) {
    [(id<MTLBinaryArchive>)info->binary_archive_for_serialization addComputePipelineFunctionsWithDescriptor:descriptor
                                                                                                      error:&err];
  }
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_blitCommandEncoder(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_BLIT_ENCODER, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    wmtr_pool_push(params->ret);                 /* ml820: autoreleased natively */
    wmtr_enc_note(params->ret, params->handle);  /* ml820: blit destinations read back per cmdbuf */
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle blitCommandEncoder];
  if (params->ret && madeira_frame_hooks_on()) ios_frame_pass(1, 0, 0, 0);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_computeCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  if (wmtr_enabled()) {
    /* arg selects concurrent vs serial dispatch; it changes how Metal may
     * reorder the work, so it travels rather than being defaulted. */
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_COMPUTE_ENCODER, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    wmtr_pool_push(params->ret);   /* ml820 */
    if (!params->ret) fprintf(stderr, "[wmt-remote] host refused a compute encoder\n");
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle
      computeCommandEncoderWithDispatchType:params->arg ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
  if (params->ret && madeira_frame_hooks_on()) ios_frame_pass(2, 0, 0, 0);
  return STATUS_SUCCESS;
}

/* madeira-bcd: rp-lean (tools/patch-winemetal-rp-lean.py). A render pass fills
 * only the colour attachments it uses: a slot with no texture and no resolve
 * texture is not part of the pass in Metal, and a fresh descriptor's slot has
 * none. madeira.cfg rp-lean = 0 fills all eight as before. */
static int madeira_rp_lean_on(void) {
  static int on = -1;
  if (on < 0) on = madeira_cfg_int("rp-lean", 1) ? 1 : 0;
  return on;
}

static NTSTATUS
_MTLCommandBuffer_renderCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  struct WMTRenderPassInfo *info = (struct WMTRenderPassInfo *)params->arg;
  if (wmtr_enabled()) {
    /* The full pass: eight colour attachments with their own load/store
     * actions, levels, slices and resolve targets, plus depth and stencil.
     * The handles inside are already host handles, so they resolve there. */
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTRenderPassInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->handle; w->info_len = sizeof(struct WMTRenderPassInfo); w->extra_count = 0;
    memcpy(buf + sizeof *w, info, sizeof(struct WMTRenderPassInfo));
    struct rm_ret_handle r;
    params->ret = (wmtr_call(RM_OP_RENDER_ENCODER, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    wmtr_pool_push(params->ret);   /* ml820 */
    /* ml820: the GPU writes occlusion counts here; they must come back. */
    if (params->ret && info->visibility_buffer) wmtr_rb_add(params->handle, info->visibility_buffer);
    if (!params->ret) fprintf(stderr, "[wmt-remote] host refused a render encoder\n");
    return STATUS_SUCCESS;
  }
  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  const int madeira_lean = madeira_rp_lean_on();   /* madeira-bcd: rp-lean */
  for (unsigned i = 0; i < 8; i++) {
    if (madeira_lean) {   /* madeira-bcd: rp-lean -- the slots the pass uses, one lookup each */
      if (!info->colors[i].texture && !info->colors[i].resolve_texture)
        continue;
      MTLRenderPassColorAttachmentDescriptor *madeira_att = descriptor.colorAttachments[i];
      madeira_att.clearColor = MTLClearColorMake(
          info->colors[i].clear_color.r, info->colors[i].clear_color.g, info->colors[i].clear_color.b,
          info->colors[i].clear_color.a
      );
      madeira_att.level = info->colors[i].level;
      madeira_att.slice = info->colors[i].slice;
      madeira_att.depthPlane = info->colors[i].depth_plane;
      madeira_att.texture = (id<MTLTexture>)info->colors[i].texture;
      madeira_att.loadAction = (MTLLoadAction)info->colors[i].load_action;
      madeira_att.storeAction = (MTLStoreAction)info->colors[i].store_action;
      madeira_att.resolveTexture = (id<MTLTexture>)info->colors[i].resolve_texture;
      madeira_att.resolveLevel = info->colors[i].resolve_level;
      madeira_att.resolveSlice = info->colors[i].resolve_slice;
      madeira_att.resolveDepthPlane = info->colors[i].resolve_depth_plane;
      continue;
    }
    descriptor.colorAttachments[i].clearColor = MTLClearColorMake(
        info->colors[i].clear_color.r, info->colors[i].clear_color.g, info->colors[i].clear_color.b,
        info->colors[i].clear_color.a
    );
    descriptor.colorAttachments[i].level = info->colors[i].level;
    descriptor.colorAttachments[i].slice = info->colors[i].slice;
    descriptor.colorAttachments[i].depthPlane = info->colors[i].depth_plane;
    descriptor.colorAttachments[i].texture = (id<MTLTexture>)info->colors[i].texture;
    descriptor.colorAttachments[i].loadAction = (MTLLoadAction)info->colors[i].load_action;
    descriptor.colorAttachments[i].storeAction = (MTLStoreAction)info->colors[i].store_action;
    descriptor.colorAttachments[i].resolveTexture = (id<MTLTexture>)info->colors[i].resolve_texture;
    descriptor.colorAttachments[i].resolveLevel = info->colors[i].resolve_level;
    descriptor.colorAttachments[i].resolveSlice = info->colors[i].resolve_slice;
    descriptor.colorAttachments[i].resolveDepthPlane = info->colors[i].resolve_depth_plane;
  }

  if (info->depth.texture) {
    descriptor.depthAttachment.clearDepth = info->depth.clear_depth;
    descriptor.depthAttachment.depthPlane = info->depth.depth_plane;
    descriptor.depthAttachment.level = info->depth.level;
    descriptor.depthAttachment.slice = info->depth.slice;
    descriptor.depthAttachment.texture = (id<MTLTexture>)info->depth.texture;
    descriptor.depthAttachment.loadAction = (MTLLoadAction)info->depth.load_action;
    descriptor.depthAttachment.storeAction = (MTLStoreAction)info->depth.store_action;
  }

  if (info->stencil.texture) {
    descriptor.stencilAttachment.clearStencil = info->stencil.clear_stencil;
    descriptor.stencilAttachment.depthPlane = info->stencil.depth_plane;
    descriptor.stencilAttachment.level = info->stencil.level;
    descriptor.stencilAttachment.slice = info->stencil.slice;
    descriptor.stencilAttachment.texture = (id<MTLTexture>)info->stencil.texture;
    descriptor.stencilAttachment.loadAction = (MTLLoadAction)info->stencil.load_action;
    descriptor.stencilAttachment.storeAction = (MTLStoreAction)info->stencil.store_action;
  }

  descriptor.defaultRasterSampleCount = info->default_raster_sample_count;
  descriptor.renderTargetArrayLength = info->render_target_array_length;
  descriptor.renderTargetHeight = info->render_target_height;
  descriptor.renderTargetWidth = info->render_target_width;
  descriptor.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;

  if (madeira_rp_load_on()) {   /* madeira-bcd: gpu trace -- MADEIRA_RP_LOAD experiment */
    for (unsigned i = 0; i < 8; i++) {
      MTLRenderPassColorAttachmentDescriptor *a = descriptor.colorAttachments[i];
      if (!a.texture || a.texture.storageMode == MTLStorageModeMemoryless) continue;
      if (a.loadAction == MTLLoadActionDontCare) a.loadAction = MTLLoadActionLoad;
      if (a.storeAction == MTLStoreActionDontCare) a.storeAction = MTLStoreActionStore;
    }
    if (descriptor.depthAttachment.texture && descriptor.depthAttachment.texture.storageMode != MTLStorageModeMemoryless) {
      if (descriptor.depthAttachment.loadAction == MTLLoadActionDontCare) descriptor.depthAttachment.loadAction = MTLLoadActionLoad;
      if (descriptor.depthAttachment.storeAction == MTLStoreActionDontCare) descriptor.depthAttachment.storeAction = MTLStoreActionStore;
    }
    if (descriptor.stencilAttachment.texture && descriptor.stencilAttachment.texture.storageMode != MTLStorageModeMemoryless) {
      if (descriptor.stencilAttachment.loadAction == MTLLoadActionDontCare) descriptor.stencilAttachment.loadAction = MTLLoadActionLoad;
      if (descriptor.stencilAttachment.storeAction == MTLStoreActionDontCare) descriptor.stencilAttachment.storeAction = MTLStoreActionStore;
    }
  }
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle renderCommandEncoderWithDescriptor:descriptor];
  madeira_gt_render_pass(info, params->ret);   /* madeira-bcd: gpu trace */

  /* Count realized native passes, including clears and the final present.
   * No new PE ABI or emulated hot-path counters are needed. */
  if (params->ret && madeira_frame_hooks_on()) {
    unsigned loads = 0, stores = 0, clears = 0;
    for (unsigned i = 0; i < 8; ++i) if (info->colors[i].texture) {
      loads += info->colors[i].load_action == WMTLoadActionLoad;
      clears += info->colors[i].load_action == WMTLoadActionClear;
      stores += info->colors[i].store_action != WMTStoreActionDontCare;
    }
    if (info->depth.texture) {
      loads += info->depth.load_action == WMTLoadActionLoad;
      clears += info->depth.load_action == WMTLoadActionClear;
      stores += info->depth.store_action != WMTStoreActionDontCare;
    }
    if (info->stencil.texture) {
      loads += info->stencil.load_action == WMTLoadActionLoad;
      clears += info->stencil.load_action == WMTLoadActionClear;
      stores += info->stencil.store_action != WMTStoreActionDontCare;
    }
    ios_frame_pass(0, loads, stores, clears);
  }

  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandEncoder_endEncoding(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    wmtr_call(RM_OP_END_ENCODING, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  madeira_gt_end_encoder(params->handle);   /* madeira-bcd: gpu trace */
  [(id<MTLCommandEncoder>)params->handle endEncoding];
  return STATUS_SUCCESS;
}

#ifndef DXMT_NO_PRIVATE_API

typedef NS_ENUM(NSUInteger, MTLLogicOperation) {
  MTLLogicOperationClear,
  MTLLogicOperationSet,
  MTLLogicOperationCopy,
  MTLLogicOperationCopyInverted,
  MTLLogicOperationNoop,
  MTLLogicOperationInvert,
  MTLLogicOperationAnd,
  MTLLogicOperationNand,
  MTLLogicOperationOr,
  MTLLogicOperationNor,
  MTLLogicOperationXor,
  MTLLogicOperationEquivalence,
  MTLLogicOperationAndReverse,
  MTLLogicOperationAndInverted,
  MTLLogicOperationOrReverse,
  MTLLogicOperationOrInverted,
};

@interface
MTLRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

@interface
MTLMeshRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

#endif

static NTSTATUS
_MTLDevice_newRenderPipelineState(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  if (wmtr_enabled()) {
    /* The WHOLE descriptor crosses: eight colour attachments, blend factors,
     * write masks, depth/stencil formats, sample count, topology and
     * tessellation. A hand-picked subset is how this became a toy before. */
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTRenderPipelineInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof(struct WMTRenderPipelineInfo); w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTRenderPipelineInfo));
    struct rm_ret_handle r;
    params->ret_error = 0;
    params->ret_pso = (wmtr_call(RM_OP_NEW_RENDER_PSO_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  const struct WMTRenderPipelineInfo *info = params->info.ptr;
  MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_vertex_buffers & (1 << i))
      descriptor.vertexBuffers[i].mutability = MTLMutabilityImmutable;
  }

#ifndef DXMT_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;
  descriptor.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;
  descriptor.tessellationPartitionMode = (MTLTessellationPartitionMode)info->tessellation_partition_mode;
  descriptor.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)info->tessellation_factor_step;
  descriptor.tessellationOutputWindingOrder = (MTLWinding)info->tessellation_output_winding_order;
  descriptor.maxTessellationFactor = info->max_tessellation_factor;

  descriptor.vertexFunction = (id<MTLFunction>)info->vertex_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;

  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  NSError *err = NULL;
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  NSArray *madeira_arch = descriptor.binaryArchives ? nil : madeira_arch_lookup((id<MTLDevice>)params->device);
  params->ret_pso = 0;
  if (madeira_arch.count) {   /* pso-archive: the saved chunks first */
    descriptor.binaryArchives = madeira_arch;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device
        newRenderPipelineStateWithDescriptor:descriptor
                                     options:(MTLPipelineOption)(options | MTLPipelineOptionFailOnBinaryArchiveMiss)
                                  reflection:nil
                                       error:&err];
    descriptor.binaryArchives = nil;
    if (params->ret_pso) madeira_arch_note_hit();
    else err = NULL;
  }
  if (!params->ret_pso && madeira_arch)
    params->ret_pso = madeira_arch_create((id<MTLDevice>)params->device, descriptor, 0, options, &err);
  if (!params->ret_pso) {
    err = NULL;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithDescriptor:descriptor
                                                                                                options:options
                                                                                             reflection:nil
                                                                                                  error:&err];
    if (madeira_arch && params->ret_pso && !err) madeira_arch_add(descriptor, 0);
  }
  [madeira_arch release];
  params->ret_error = (obj_handle_t)err;
  madeira_gt_note_pso(params->ret_pso, info->fragment_function);   /* madeira-bcd: gpu trace */
  if (!err && info->binary_archive_for_serialization) {
    [(id<MTLBinaryArchive>)info->binary_archive_for_serialization addRenderPipelineFunctionsWithDescriptor:descriptor
                                                                                                     error:&err];
  }
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newRenderPipelineStateVD(void *obj) {
  struct unixcall_mtldevice_newrenderpso_vd *params = obj;
  const struct WMTVertexDescriptorInfo *vdi = params->vd.ptr;
  if (wmtr_enabled()) {
    /* The WHOLE descriptor crosses: eight colour attachments, blend factors,
     * write masks, depth/stencil formats, sample count, topology and
     * tessellation. A hand-picked subset is how this became a toy before. */
    /* The vertex descriptor rides after the pipeline info; info_len says so. */
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTRenderPipelineInfo) + sizeof(struct WMTVertexDescriptorInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device;
    w->info_len = sizeof(struct WMTRenderPipelineInfo) + sizeof(struct WMTVertexDescriptorInfo);
    w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTRenderPipelineInfo));
    memcpy(buf + sizeof *w + sizeof(struct WMTRenderPipelineInfo), vdi, sizeof(struct WMTVertexDescriptorInfo));
    struct rm_ret_handle r;
    params->ret_error = 0;
    params->ret_pso = (wmtr_call(RM_OP_NEW_RENDER_PSO_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    return STATUS_SUCCESS;
  }
  const struct WMTRenderPipelineInfo *info = params->info.ptr;
  MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_vertex_buffers & (1 << i))
      descriptor.vertexBuffers[i].mutability = MTLMutabilityImmutable;
  }

#ifndef DXMT_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;
  descriptor.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;
  descriptor.tessellationPartitionMode = (MTLTessellationPartitionMode)info->tessellation_partition_mode;
  descriptor.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)info->tessellation_factor_step;
  descriptor.tessellationOutputWindingOrder = (MTLWinding)info->tessellation_output_winding_order;
  descriptor.maxTessellationFactor = info->max_tessellation_factor;
  {
    MTLVertexDescriptor *vdesc = [[MTLVertexDescriptor alloc] init];
    for (unsigned i = 0; i < 31; i++) {
      if (vdi->attribute_mask & (1u << i)) {
        vdesc.attributes[i].format = (MTLVertexFormat)vdi->attributes[i].format;
        vdesc.attributes[i].offset = vdi->attributes[i].offset;
        vdesc.attributes[i].bufferIndex = vdi->attributes[i].buffer_index;
      }
      if (vdi->layout_mask & (1u << i)) {
        vdesc.layouts[i].stride = vdi->layouts[i].stride;
        vdesc.layouts[i].stepFunction = (MTLVertexStepFunction)vdi->layouts[i].step_function;
        /* ml905: Metal requires stepRate 0 for a constant-step layout; 1 otherwise when unset. */
        vdesc.layouts[i].stepRate = vdi->layouts[i].step_function == 0 ? 0 : (vdi->layouts[i].step_rate ? vdi->layouts[i].step_rate : 1);
      }
    }
    descriptor.vertexDescriptor = vdesc;
  }

  descriptor.vertexFunction = (id<MTLFunction>)info->vertex_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;

  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  NSError *err = NULL;
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  NSArray *madeira_arch = descriptor.binaryArchives ? nil : madeira_arch_lookup((id<MTLDevice>)params->device);
  params->ret_pso = 0;
  if (madeira_arch.count) {   /* pso-archive: the saved chunks first */
    descriptor.binaryArchives = madeira_arch;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device
        newRenderPipelineStateWithDescriptor:descriptor
                                     options:(MTLPipelineOption)(options | MTLPipelineOptionFailOnBinaryArchiveMiss)
                                  reflection:nil
                                       error:&err];
    descriptor.binaryArchives = nil;
    if (params->ret_pso) madeira_arch_note_hit();
    else err = NULL;
  }
  if (!params->ret_pso && madeira_arch)
    params->ret_pso = madeira_arch_create((id<MTLDevice>)params->device, descriptor, 0, options, &err);
  if (!params->ret_pso) {
    err = NULL;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithDescriptor:descriptor
                                                                                                options:options
                                                                                             reflection:nil
                                                                                                  error:&err];
    if (madeira_arch && params->ret_pso && !err) madeira_arch_add(descriptor, 0);
  }
  [madeira_arch release];
  params->ret_error = (obj_handle_t)err;
  madeira_gt_note_pso(params->ret_pso, info->fragment_function);   /* madeira-bcd: gpu trace */
  if (!err && info->binary_archive_for_serialization) {
    [(id<MTLBinaryArchive>)info->binary_archive_for_serialization addRenderPipelineFunctionsWithDescriptor:descriptor
                                                                                                     error:&err];
  }
  [descriptor release];
  return STATUS_SUCCESS;
}

/* madeira-bcd: empty fragment function (tools/patch-winemetal-null-fragment.py).
 * Metal ABORTS on a mesh pipeline with rasterization on and no fragment
 * function; D3D allows a pipeline with no pixel shader (Horizon Zero Dawn's
 * VS + GS pipelines killed its pipeline thread, build 469). Such a pipeline
 * gets an empty fragment function and no colour writes; gs-null-fragment = 0
 * refuses it instead. Returns 0 when the pipeline must be refused. */
static id<MTLLibrary> madeira_null_fs_lib;   /* kept for the process, like the function */
static id<MTLFunction> madeira_null_fs_fn;
static id<MTLDevice> madeira_null_fs_dev;

static id<MTLFunction> madeira_null_fs_get(id<MTLDevice> dev) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSError *e = nil;
    madeira_null_fs_lib = [dev newLibraryWithSource:@"fragment void madeira_null_fragment() {}" options:nil error:&e];
    madeira_null_fs_fn = madeira_null_fs_lib ? [madeira_null_fs_lib newFunctionWithName:@"madeira_null_fragment"] : nil;
    madeira_null_fs_dev = dev;
    if (!madeira_null_fs_fn)
      fprintf(stderr, "[null-fs] madeira-bcd empty fragment function could not be compiled: %s\n",
              e ? [[e localizedDescription] UTF8String] : "?");
  });
  return madeira_null_fs_dev == dev ? madeira_null_fs_fn : nil;
}

static int madeira_null_fs_fix(id<MTLDevice> dev, MTLMeshRenderPipelineDescriptor *d, const char *who) {
  static long long on = -1;
  static unsigned said;
  id<MTLFunction> f;
  if (d.fragmentFunction || !d.rasterizationEnabled) return 1;
  if (on < 0) on = madeira_cfg_int("gs-null-fragment", 1) ? 1 : 0;
  f = on ? madeira_null_fs_get(dev) : nil;
  if (!f) {
    if (said++ < 8)
      fprintf(stderr, "[null-fs] madeira-bcd %s pipeline with no pixel shader REFUSED (%s)\n", who,
              on ? "no empty fragment function" : "gs-null-fragment = 0");
    return 0;
  }
  d.fragmentFunction = f;
  for (unsigned c = 0; c < 8; c++) d.colorAttachments[c].writeMask = MTLColorWriteMaskNone;
  d.alphaToCoverageEnabled = NO;
  if (said++ < 8)
    fprintf(stderr, "[null-fs] madeira-bcd %s pipeline with no pixel shader: empty fragment function, "
                    "no colour writes (gs-null-fragment = 0 refuses it)\n", who);
  return 1;
}

static NTSTATUS
_MTLDevice_newMeshRenderPipelineState(void *obj) {
  struct unixcall_mtldevice_newmeshrenderpso *params = obj;
  if (wmtr_enabled()) {
    /* The whole descriptor crosses, as the render one does: object/mesh/fragment
     * functions, eight colour attachments, payload length and the immutable
     * buffer masks for all three stages. */
    const struct WMTMeshRenderPipelineInfo *mi = params->info.ptr;
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTMeshRenderPipelineInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof *mi; w->extra_count = 0;
    memcpy(buf + sizeof *w, mi, sizeof *mi);
    struct rm_ret_handle r;
    params->ret_error = 0;
    params->ret_pso = (wmtr_call(RM_OP_NEW_MESH_PSO_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    if (!params->ret_pso)
      fprintf(stderr, "[wmt-remote] host refused a mesh pipeline\n");
    return STATUS_SUCCESS;
  }
  const struct WMTMeshRenderPipelineInfo *info = params->info.ptr;
  MTLMeshRenderPipelineDescriptor *descriptor = [[MTLMeshRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_mesh_buffers & (1 << i))
      descriptor.meshBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_object_buffers & (1 << i))
      descriptor.objectBuffers[i].mutability = MTLMutabilityImmutable;
  }

#ifndef DXMT_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;

  descriptor.objectFunction = (id<MTLFunction>)info->object_function;
  descriptor.meshFunction = (id<MTLFunction>)info->mesh_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;
  descriptor.payloadMemoryLength = info->payload_memory_length;

  descriptor.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->mesh_tgsize_is_multiple_of_sgwidth;
  descriptor.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->object_tgsize_is_multiple_of_sgwidth;

  MTLPipelineOption options = MTLPipelineOptionNone;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
      descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                      count:info->num_binary_archives_for_lookup];
    options = info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  }
#endif
  if (!madeira_null_fs_fix((id<MTLDevice>)params->device, descriptor, "mesh")) {   /* madeira-bcd */
    params->ret_pso = 0;
    params->ret_error = 0;
    [descriptor release];
    return STATUS_SUCCESS;
  }
  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithMeshDescriptor:descriptor
                                                                                                  options:options
                                                                                               reflection:nil
                                                                                                    error:&err];
  params->ret_error = (obj_handle_t)err;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (!err && info->binary_archive_for_serialization) {
      [(id<MTLBinaryArchive>)info->binary_archive_for_serialization
          addMeshRenderPipelineFunctionsWithDescriptor:descriptor
                                                 error:&err];
    }
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

/* ---- ml760: shadow mode -------------------------------------------------
 *
 * Pack and validate every real batch, then throw the result away and render
 * locally as usual. The point is to exercise the packer against live traffic
 * where being wrong costs nothing, before anything depends on it.
 *
 * The check that matters is that packed counts equal census counts. If the
 * packer silently skips a command, the two diverge -- which is the failure a
 * remote replay would otherwise show as a subtly wrong frame on another
 * machine, with nothing pointing at the cause.
 */
#include "wmt_remote_pack.h"
#include "../../../../research/remote-metal/host/wmt_decode.h"

static int wmt_shadow_on = -1;
static unsigned long wmt_sh_ok, wmt_sh_packfail, wmt_sh_valfail, wmt_sh_records;
static unsigned long wmt_sh_max_recbytes, wmt_sh_max_sidebytes, wmt_sh_max_records;
static unsigned wmt_sh_last_packerr, wmt_sh_last_valerr, wmt_sh_last_opcode;

static void wmt_shadow_report(void) {
    if (wmt_shadow_on != 1) return;
    fprintf(stderr, "[shadow] ml760 packed=%lu packfail=%lu valfail=%lu records=%lu\n",
            wmt_sh_ok, wmt_sh_packfail, wmt_sh_valfail, wmt_sh_records);
    fprintf(stderr, "[shadow] max record-bytes=%lu sidecar-bytes=%lu records/batch=%lu\n",
            wmt_sh_max_recbytes, wmt_sh_max_sidebytes, wmt_sh_max_records);
    if (wmt_sh_packfail)
        fprintf(stderr, "[shadow] last pack failure: %s (opcode %u)\n",
                wmtw_pack_strerror((enum wmtw_pack_status)wmt_sh_last_packerr), wmt_sh_last_opcode);
    if (wmt_sh_valfail)
        fprintf(stderr, "[shadow] last validate failure: %s\n",
                wmtw_dec_strerror((enum wmtw_dec_status)wmt_sh_last_valerr));
}

static void wmt_shadow_batch(const struct wmtcmd_base *head) {
    if (__builtin_expect(wmt_shadow_on < 0, 0)) {
        const char *e = getenv("DXMT_SHADOW_PACK");
        wmt_shadow_on = (e && e[0] == '1') ? 1 : 0;
        if (wmt_shadow_on) fprintf(stderr, "[shadow] ml760 armed\n");
    }
    if (__builtin_expect(wmt_shadow_on != 1, 1)) return;

    /* Static: this runs per batch and must not allocate. Single-threaded use
     * is assumed here because it is a diagnostic, not a shipping path. */
    static uint8_t recbuf[WMTW_MAX_BATCH_BYTES];
    static uint8_t sidebuf[WMTW_MAX_SIDECAR_BYTES];
    static uint8_t payload[sizeof(struct wmtw_batch) + WMTW_MAX_BATCH_BYTES + WMTW_MAX_SIDECAR_BYTES];

    struct wmtw_packer p = { recbuf, sizeof recbuf, 0, sidebuf, sizeof sidebuf, 0, 0 };
    struct wmtw_pack_result pr;
    if (wmtw_pack_render(head, &p, &pr) != WMTW_PACK_OK) {
        wmt_sh_packfail++;
        wmt_sh_last_packerr = pr.status; wmt_sh_last_opcode = pr.opcode;
        return;
    }
    struct wmtw_batch *b = (void *)payload;
    b->magic = WMTW_BATCH_MAGIC; b->version = WMTW_VERSION; b->encoder_kind = 0;
    b->record_bytes = p.rec_len; b->record_count = p.count;
    b->sidecar_bytes = p.side_len; b->reserved = 0;
    memcpy(payload + sizeof *b, recbuf, p.rec_len);
    if (p.side_len) memcpy(payload + sizeof *b + p.rec_len, sidebuf, p.side_len);

    struct wmtw_dec_result dr; struct wmtw_view v;
    uint32_t plen = (uint32_t)(sizeof *b + p.rec_len + p.side_len);
    if (wmtw_validate_batch(payload, plen, &v, &dr) != WMTW_DEC_OK) {
        wmt_sh_valfail++; wmt_sh_last_valerr = dr.status;
        return;
    }
    wmt_sh_ok++;
    wmt_sh_records += p.count;
    if (p.rec_len  > wmt_sh_max_recbytes)  wmt_sh_max_recbytes  = p.rec_len;
    if (p.side_len > wmt_sh_max_sidebytes) wmt_sh_max_sidebytes = p.side_len;
    if (p.count    > wmt_sh_max_records)   wmt_sh_max_records   = p.count;
}

/* ---- ml758: wmtcmd census ----------------------------------------------
 *
 * Before wmtcmd_* lists can be serialised for the remote Metal transport, we
 * need to know which of the 59 command types a real workload actually emits,
 * and how large their sidecar data gets. Serialising all 59 on speculation
 * would be weeks of schema work for commands no title may ever issue.
 *
 * Counters only -- logging every command would change the timing of the thing
 * being measured. Enabled with DXMT_CMD_CENSUS=1; costs one predictable branch
 * per command otherwise.
 */
#define WMT_CENSUS_RENDER 40
#define WMT_CENSUS_COMPUTE 16
#define WMT_CENSUS_BLIT 12

static int wmt_census_on = -1;
static unsigned long wmt_c_render[WMT_CENSUS_RENDER];
static unsigned long wmt_c_compute[WMT_CENSUS_COMPUTE];
static unsigned long wmt_c_blit[WMT_CENSUS_BLIT];
static unsigned long wmt_batches_render, wmt_batches_compute, wmt_batches_blit;
static unsigned long wmt_records_total, wmt_records_max;
static unsigned long wmt_setbytes_calls, wmt_setbytes_bytes, wmt_setbytes_max;
static unsigned long wmt_viewport_calls, wmt_viewport_max;
static unsigned long wmt_scissor_calls, wmt_scissor_max;
/* first bounded opcode sequence, to show the SHAPE of a batch */
static unsigned short wmt_first_seq[64];
static unsigned wmt_first_len;
static int wmt_first_kind = -1;

/* Report PERIODICALLY, not only at exit. iOS apps are killed or backgrounded,
 * not cleanly exited, so an atexit-only summary never fires -- the first run
 * armed the census, counted commands, and printed nothing. */
static void wmt_census_report(void);

static void wmt_census_report(void) {
    if (wmt_census_on != 1) return;
    fprintf(stderr, "\n[cmd-census] ml758 batches render=%lu compute=%lu blit=%lu\n",
            wmt_batches_render, wmt_batches_compute, wmt_batches_blit);
    fprintf(stderr, "[cmd-census] records total=%lu max-per-batch=%lu\n",
            wmt_records_total, wmt_records_max);
    fprintf(stderr, "[cmd-census] setBytes calls=%lu bytes=%lu max=%lu\n",
            wmt_setbytes_calls, wmt_setbytes_bytes, wmt_setbytes_max);
    fprintf(stderr, "[cmd-census] viewports calls=%lu max-count=%lu | scissors calls=%lu max-count=%lu\n",
            wmt_viewport_calls, wmt_viewport_max, wmt_scissor_calls, wmt_scissor_max);
    for (int i = 0; i < WMT_CENSUS_RENDER; i++)
        if (wmt_c_render[i]) fprintf(stderr, "[cmd-census]   render[%2d] %lu\n", i, wmt_c_render[i]);
    for (int i = 0; i < WMT_CENSUS_COMPUTE; i++)
        if (wmt_c_compute[i]) fprintf(stderr, "[cmd-census]   compute[%2d] %lu\n", i, wmt_c_compute[i]);
    for (int i = 0; i < WMT_CENSUS_BLIT; i++)
        if (wmt_c_blit[i]) fprintf(stderr, "[cmd-census]   blit[%2d] %lu\n", i, wmt_c_blit[i]);
    wmt_shadow_report();
    if (wmt_first_len) {
        fprintf(stderr, "[cmd-census] first %s batch shape:", 
                wmt_first_kind == 0 ? "render" : wmt_first_kind == 1 ? "compute" : "blit");
        for (unsigned i = 0; i < wmt_first_len; i++) fprintf(stderr, " %u", wmt_first_seq[i]);
        fprintf(stderr, "\n");
    }
}

static void wmt_census_init(void) {
    const char *e = getenv("DXMT_CMD_CENSUS");
    wmt_census_on = (e && e[0] == '1') ? 1 : 0;
    if (wmt_census_on) { fprintf(stderr, "[cmd-census] ml758 armed\n"); atexit(wmt_census_report); }
}

/* kind: 0 render, 1 compute, 2 blit */
static inline void wmt_census_batch(const struct wmtcmd_base *head, int kind) {
    if (__builtin_expect(wmt_census_on < 0, 0)) wmt_census_init();
    if (__builtin_expect(wmt_census_on != 1, 1)) return;
    unsigned long n = 0;
    int capture = (wmt_first_len == 0);
    if (kind == 0) wmt_batches_render++; else if (kind == 1) wmt_batches_compute++; else wmt_batches_blit++;
    for (const struct wmtcmd_base *c = head; c; ) {
        unsigned t = c->type;
        if (kind == 0 && t < WMT_CENSUS_RENDER) wmt_c_render[t]++;
        else if (kind == 1 && t < WMT_CENSUS_COMPUTE) wmt_c_compute[t]++;
        else if (kind == 2 && t < WMT_CENSUS_BLIT) wmt_c_blit[t]++;
        if (capture && n < 64) { wmt_first_seq[n] = (unsigned short)t; wmt_first_kind = kind; }
        n++;
        c = (const struct wmtcmd_base *)c->next.ptr;
    }
    if (capture) wmt_first_len = (unsigned)(n < 64 ? n : 64);
    wmt_records_total += n;
    if (n > wmt_records_max) wmt_records_max = n;

    /* First batch, then every 512, then at exit. The first tells us the census
     * is live and shows a real batch shape immediately; the cadence keeps a
     * long-running app reporting without flooding the log. */
    {
        static unsigned long ticks;
        unsigned long t = ++ticks;
        if (t == 1 || (t & 0x1FF) == 0) wmt_census_report();
    }
}

static inline void wmt_census_sidecar_bytes(unsigned long len) {
    if (wmt_census_on != 1) return;
    wmt_setbytes_calls++; wmt_setbytes_bytes += len;
    if (len > wmt_setbytes_max) wmt_setbytes_max = len;
}
static inline void wmt_census_viewports(unsigned long n) {
    if (wmt_census_on != 1) return;
    wmt_viewport_calls++; if (n > wmt_viewport_max) wmt_viewport_max = n;
}
static inline void wmt_census_scissors(unsigned long n) {
    if (wmt_census_on != 1) return;
    wmt_scissor_calls++; if (n > wmt_scissor_max) wmt_scissor_max = n;
}

/* Size of one blit command struct, by type. Zero for anything unknown: a
 * guessed size would copy the wrong bytes onto the wire, and a blit that
 * silently copies garbage is far worse than one that reports itself missing. */
static uint32_t wmt_blit_cmd_size(unsigned type) {
    switch (type) {
    case WMTBlitCommandNop:                       return sizeof(struct wmtcmd_blit_nop);
    case WMTBlitCommandCopyFromBufferToBuffer:    return sizeof(struct wmtcmd_blit_copy_from_buffer_to_buffer);
    case WMTBlitCommandCopyFromBufferToTexture:   return sizeof(struct wmtcmd_blit_copy_from_buffer_to_texture);
    case WMTBlitCommandCopyFromTextureToBuffer:   return sizeof(struct wmtcmd_blit_copy_from_texture_to_buffer);
    case WMTBlitCommandCopyFromTextureToTexture:  return sizeof(struct wmtcmd_blit_copy_from_texture_to_texture);
    case WMTBlitCommandGenerateMipmaps:           return sizeof(struct wmtcmd_blit_generate_mipmaps);
    case WMTBlitCommandWaitForFence:
    case WMTBlitCommandUpdateFence:               return sizeof(struct wmtcmd_blit_fence_op);
    case WMTBlitCommandFillBuffer:                return sizeof(struct wmtcmd_blit_fillbuffer);
    case WMTBlitCommandOptimizeContentsForGPUAccess:
                                                  return sizeof(struct wmtcmd_blit_optimize_contents);
    default:                                      return 0;
    }
}

/* madeira-bcd: probe safe read (tools/patch-winemetal-probe-safe-read.py) */
#include <mach/mach.h>
#include <math.h>
static int madeira_probe_read(void *out, const void *src, size_t n) {
  vm_size_t got = 0;
  kern_return_t kr = vm_read_overwrite(mach_task_self(), (vm_address_t)src, (vm_size_t)n,
                                       (vm_address_t)out, &got);
  if (kr == KERN_SUCCESS && got == n) return 1;
  static unsigned told;
  if (told++ < 8)
    fprintf(stderr, "[rb-probe] madeira-bcd readback value unreadable (kr=%d): the game freed that memory; "
                    "not read\n", (int)kr);
  float *f = out;
  for (size_t i = 0; i < n / sizeof(float); i++) f[i] = NAN;
  return 0;
}
/* madeira-bcd: luminance probe (tools/patch-winemetal-lum-probe.py) */
#include <pthread.h>
#include <time.h>
static int madeira_lum_probe_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("MADEIRA_LUM_PROBE");
    on = !(e && e[0] == '0');
    fprintf(stderr, "[lum-readback] madeira-bcd luminance probe %s (MADEIRA_LUM_PROBE)\n", on ? "on" : "off");
  }
  return on;
}
static int madeira_is_f32(MTLPixelFormat pf) {
  return pf == MTLPixelFormatR32Float || pf == MTLPixelFormatRG32Float || pf == MTLPixelFormatRGBA32Float;
}
static void madeira_lum_note_copy(id<MTLTexture> src, id<MTLBuffer> dst, uint64_t offset,
                                  unsigned level, unsigned w, unsigned h) {
  static id<MTLBuffer> prev_buf;
  static uint64_t prev_off;
  static unsigned prev_level, prev_w, prev_h, n;
  static MTLPixelFormat prev_pf;
  static struct timespec last;
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&lock);
  if (prev_buf) {
    const uint8_t *base = (const uint8_t *)[prev_buf contents];
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double dt = (now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9;
    n++;
    if (base && prev_off + 16 <= [prev_buf length] && (dt >= 0.5 || n <= 4)) {
      float v[4];
      madeira_probe_read(v, base + prev_off, sizeof v);
      unsigned comps = prev_pf == MTLPixelFormatR32Float ? 1 : prev_pf == MTLPixelFormatRG32Float ? 2 : 4;
      fprintf(stderr, "[lum-readback] madeira-bcd #%u fmt %lu level %u %ux%u -> %g %g %g %g (%u comps)\n",
              n, (unsigned long)prev_pf, prev_level, prev_w, prev_h, v[0], v[1], v[2], v[3], comps);
      last = now;
    }
    [prev_buf release];
    prev_buf = nil;
  }
  prev_buf = [dst retain];
  prev_off = offset;
  prev_level = level; prev_w = w; prev_h = h;
  prev_pf = src.pixelFormat;
  pthread_mutex_unlock(&lock);
}

/* madeira-bcd: readback census (tools/patch-winemetal-readback-census.py) */
struct madeira_rb_key { unsigned long fmt; unsigned w, h, level; unsigned long count; };
static pthread_mutex_t madeira_rb_lock = PTHREAD_MUTEX_INITIALIZER;
static int madeira_rb_due(struct timespec *last) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if ((now.tv_sec - last->tv_sec) + (now.tv_nsec - last->tv_nsec) / 1e9 < 0.5) return 0;
  *last = now;
  return 1;
}
static void madeira_rb_tex(id<MTLTexture> src, unsigned level, unsigned w, unsigned h,
                           id<MTLBuffer> dst, uint64_t offset) {
  static struct madeira_rb_key keys[64];
  static unsigned nkeys;
  static unsigned long total;
  static id<MTLBuffer> prev; static uint64_t prev_off; static struct madeira_rb_key prev_key;
  static struct timespec last;
  unsigned long fmt = (unsigned long)src.pixelFormat;
  pthread_mutex_lock(&madeira_rb_lock);
  total++;
  unsigned i;
  for (i = 0; i < nkeys; i++)
    if (keys[i].fmt == fmt && keys[i].w == w && keys[i].h == h && keys[i].level == level) break;
  if (i == nkeys && nkeys < 64) {
    keys[nkeys] = (struct madeira_rb_key){fmt, w, h, level, 0};
    fprintf(stderr, "[rb-tex] madeira-bcd new readback #%lu: fmt %lu %ux%u level %u (texture %lux%lu, %lu mips)\n",
            total, fmt, w, h, level, (unsigned long)src.width, (unsigned long)src.height,
            (unsigned long)src.mipmapLevelCount);
    nkeys++;
  }
  if (i < nkeys) keys[i].count++;
  if ((total & 1023) == 0) {
    unsigned char done[64] = {0};
    fprintf(stderr, "[rb-tex] madeira-bcd %lu readbacks, most frequent:", total);
    for (unsigned k = 0; k < 6; k++) {
      unsigned best = nkeys;
      for (unsigned j = 0; j < nkeys; j++)
        if (!done[j] && keys[j].count && (best == nkeys || keys[j].count > keys[best].count)) best = j;
      if (best == nkeys) break;
      done[best] = 1;
      fprintf(stderr, " [fmt %lu %ux%u L%u x%lu]", keys[best].fmt, keys[best].w, keys[best].h,
              keys[best].level, keys[best].count);
    }
    fprintf(stderr, "\n");
  }
  if (w * h <= 64) {
    if (prev) {
      const uint8_t *base = (const uint8_t *)[prev contents];
      if (base && prev_off + 16 <= [prev length] && madeira_rb_due(&last)) {
        float f[4]; uint32_t u[4];
        madeira_probe_read(f, base + prev_off, 16); memcpy(u, f, 16);
        fprintf(stderr, "[rb-tex] madeira-bcd value fmt %lu %ux%u L%u -> %g %g %g %g | %08x %08x %08x %08x\n",
                prev_key.fmt, prev_key.w, prev_key.h, prev_key.level, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
      }
      [prev release];
    }
    prev = [dst retain]; prev_off = offset;
    prev_key = (struct madeira_rb_key){fmt, w, h, level, 0};
  }
  pthread_mutex_unlock(&madeira_rb_lock);
}
static void madeira_rb_buf(id<MTLBuffer> dst, uint64_t offset, uint64_t length) {
  static id<MTLBuffer> prev; static uint64_t prev_off, prev_len;
  static unsigned long lens[16], counts[16];
  static unsigned nlens;
  static struct timespec last;
  if (length > 256 || dst.storageMode != MTLStorageModeShared) return;
  pthread_mutex_lock(&madeira_rb_lock);
  unsigned i;
  for (i = 0; i < nlens && lens[i] != length; i++) {}
  if (i == nlens && nlens < 16) {
    lens[nlens] = length; counts[nlens] = 0; nlens++;
    fprintf(stderr, "[rb-buf] madeira-bcd new small readback: %llu bytes\n", (unsigned long long)length);
  }
  if (i < nlens) counts[i]++;
  if (prev) {
    const uint8_t *base = (const uint8_t *)[prev contents];
    if (base && prev_off + 32 <= [prev length] && madeira_rb_due(&last)) {
      float f[8];
      madeira_probe_read(f, base + prev_off, 32);
      fprintf(stderr, "[rb-buf] madeira-bcd value %llu bytes -> %g %g %g %g %g %g %g %g\n",
              (unsigned long long)prev_len, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
    }
    [prev release];
  }
  prev = [dst retain]; prev_off = offset; prev_len = length;
  pthread_mutex_unlock(&madeira_rb_lock);
}

static NTSTATUS
_MTLBlitCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  if (wmtr_enabled()) {
    /* Blit commands carry only handles and scalars, so each struct travels
     * verbatim as {type, size, bytes}; the guest-pointer `next` is not sent.
     * That keeps this in step with the descriptor path rather than inventing a
     * second serialiser to drift. */
    static _Thread_local uint8_t *bbuf;
    if (!bbuf) bbuf = malloc(WMTW_MAX_BATCH_BYTES);
    if (!bbuf) return STATUS_SUCCESS;
    struct rm_arg_handle *ha = (void *)bbuf;
    ha->handle = params->encoder;
    size_t off = sizeof *ha;
    for (const struct wmtcmd_base *c = next; c; c = c->next.ptr) {
      uint32_t sz = wmt_blit_cmd_size(c->type);
      if (!sz) {
        static unsigned told;
        if (told++ < 8)
          fprintf(stderr, "[wmt-remote] blit command type %u has no known size -- NOT sent, "
                          "its destination will be stale\n", (unsigned)c->type);
        continue;
      }
      if (off + 8 + sz > WMTW_MAX_BATCH_BYTES) break;
      /* ml820: a copy INTO a CPU-visible buffer is a readback the guest will
       * consume after completion (staging Map, query resolve). */
      if (c->type == WMTBlitCommandCopyFromTextureToBuffer)
        wmtr_rb_add(wmtr_enc_cmdbuf(params->encoder),
                    ((const struct wmtcmd_blit_copy_from_texture_to_buffer *)c)->dst);
      else if (c->type == WMTBlitCommandCopyFromBufferToBuffer)
        wmtr_rb_add(wmtr_enc_cmdbuf(params->encoder),
                    ((const struct wmtcmd_blit_copy_from_buffer_to_buffer *)c)->dst);
      *(uint32_t *)(bbuf + off) = c->type;
      *(uint32_t *)(bbuf + off + 4) = sz;
      memcpy(bbuf + off + 8, c, sz);
      off += 8 + sz;
    }
    if (off > sizeof *ha) {
      struct rm_ret_u64 rr;
      wmtr_call(RM_OP_BLIT_INTO, bbuf, (uint32_t)off, &rr, sizeof rr, 0);
    }
    return STATUS_SUCCESS;
  }
  wmt_census_batch(next, 2);
  id<MTLBlitCommandEncoder> encoder = (id<MTLBlitCommandEncoder>)params->encoder;
  if (madeira_gt_tracing) madeira_gt_walk(2, params->encoder, next);   /* madeira-bcd: gpu trace */
  while (next) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToBuffer: {
      struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (struct wmtcmd_blit_copy_from_buffer_to_buffer *)next;
      wmt_stale_check(body->src, "blit copy src"); wmt_stale_check(body->dst, "blit copy dst");
      if (madeira_lum_probe_on())   /* madeira-bcd: readback census */
        madeira_rb_buf((id<MTLBuffer>)body->dst, body->dst_offset, body->copy_length);
      madeira_gt_note_bufcopy(body->src, body->src_offset, body->dst, body->dst_offset, body->copy_length);   /* madeira-bcd: gpu trace */
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromBufferToTexture: {
      struct wmtcmd_blit_copy_from_buffer_to_texture *body = (struct wmtcmd_blit_copy_from_buffer_to_texture *)next;
      id<MTLTexture> dst = (id<MTLTexture>)body->dst;
      MTLBlitOption plane = b2t_plane_option(dst, body->reserved[0]);
      /* iOS-Madeira: skip BC-pitch uploads to remapped RGBA8 textures. Not for
       * a plane copy: one plane is 4 or 1 bytes per pixel, not the combined
       * format's (as the texture->buffer case below, ml1102). */
      if (!plane && !texture_upload_pitch_ok(dst, body->size.width, body->bytes_per_row))
        break;
      wmt_stale_check(body->src, "blit copy src"); wmt_stale_check(body->dst, "blit copy dst");
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
            sourceBytesPerRow:body->bytes_per_row
          sourceBytesPerImage:body->bytes_per_image
                   sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                    toTexture:dst
             destinationSlice:body->slice
             destinationLevel:body->level
            destinationOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                      options:plane];
      break;
    }
    case WMTBlitCommandCopyFromTextureToBuffer: {
      struct wmtcmd_blit_copy_from_texture_to_buffer *body = (struct wmtcmd_blit_copy_from_texture_to_buffer *)next;
      id<MTLTexture> src = (id<MTLTexture>)body->src;
      /* iOS-Madeira: skip BC-pitch readback to remapped RGBA8 textures.
       * ml1102: not for an ASPECT copy -- a depth or stencil readback of a
       * Depth32Float_Stencil8 texture is 4 or 1 bytes per pixel, not the
       * combined format's, and this check silently dropped every depth capture
       * (all-zero DepthTarget files in ph-rdr55). */
      if (!body->options && !texture_upload_pitch_ok(src, body->size.width, body->bytes_per_row))
        break;
      if (madeira_lum_probe_on() && madeira_is_f32(src.pixelFormat) && body->size.width <= 4 &&
          body->size.height <= 4 && body->size.depth <= 1)   /* madeira-bcd: luminance probe */
        madeira_lum_note_copy(src, (id<MTLBuffer>)body->dst, body->offset, (unsigned)body->level,
                              (unsigned)body->size.width, (unsigned)body->size.height);
      if (madeira_lum_probe_on())   /* madeira-bcd: readback census */
        madeira_rb_tex(src, (unsigned)body->level, (unsigned)body->size.width, (unsigned)body->size.height,
                       (id<MTLBuffer>)body->dst, body->offset);
      [encoder copyFromTexture:src
                       sourceSlice:body->slice
                       sourceLevel:body->level
                      sourceOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                        sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                          toBuffer:(id<MTLBuffer>)body->dst
                 destinationOffset:body->offset
            destinationBytesPerRow:body->bytes_per_row
          destinationBytesPerImage:body->bytes_per_image
                           options:(MTLBlitOption)body->options];   /* ml1098 */
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      struct wmtcmd_blit_copy_from_texture_to_texture *body = (struct wmtcmd_blit_copy_from_texture_to_texture *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                   sourceSlice:body->src_slice
                   sourceLevel:body->src_level
                  sourceOrigin:MTLOriginMake(body->src_origin.x, body->src_origin.y, body->src_origin.z)
                    sourceSize:MTLSizeMake(body->src_size.width, body->src_size.height, body->src_size.depth)
                     toTexture:(id<MTLTexture>)body->dst
              destinationSlice:body->dst_slice
              destinationLevel:body->dst_level
             destinationOrigin:MTLOriginMake(body->dst_origin.x, body->dst_origin.y, body->dst_origin.z)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      struct wmtcmd_blit_generate_mipmaps *body = (struct wmtcmd_blit_generate_mipmaps *)next;
      if (madeira_lum_probe_on()) {   /* madeira-bcd: luminance probe */
        id<MTLTexture> t = (id<MTLTexture>)body->texture;
        static unsigned f32_mips;
        if (madeira_is_f32(t.pixelFormat) && (++f32_mips <= 8 || (f32_mips & 511) == 0))
          fprintf(stderr, "[f32-mipgen] madeira-bcd GenerateMips #%u fmt %lu %lux%lu levels %lu\n", f32_mips,
                  (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height,
                  (unsigned long)t.mipmapLevelCount);
      }
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    /* MADEIRA (WOW64_DESIGN.md section 7.11): re-tile one subresource for GPU
     * access. A Private texture written by a blit or fill can be left in a
     * GPU-compressed layout a render-pass sampler misreads; the Direct3D 9
     * StretchRect scale path issues this before sampling its source. */
    case WMTBlitCommandOptimizeContentsForGPUAccess: {
      struct wmtcmd_blit_optimize_contents *body = (struct wmtcmd_blit_optimize_contents *)next;
      [encoder optimizeContentsForGPUAccess:(id<MTLTexture>)body->texture
                                      slice:body->slice
                                      level:body->level];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      struct wmtcmd_blit_fillbuffer *body = (struct wmtcmd_blit_fillbuffer *)next;
      wmt_stale_check(body->buffer, "blit fill");
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

/* Size of one compute command struct, and how many inline bytes it carries.
 * Zero size means "unknown" -- refused by name rather than guessed, since a
 * wrong size copies the wrong bytes onto the wire. */
static uint32_t wmt_compute_cmd_size(unsigned type, const struct wmtcmd_base *c, uint32_t *inline_len) {
  *inline_len = 0;
  switch (type) {
  case WMTComputeCommandNop:               return sizeof(struct wmtcmd_compute_nop);
  case WMTComputeCommandDispatch:
  case WMTComputeCommandDispatchThreads:   return sizeof(struct wmtcmd_compute_dispatch);
  case WMTComputeCommandDispatchIndirect:  return sizeof(struct wmtcmd_compute_dispatch_indirect);
  case WMTComputeCommandSetPSO:            return sizeof(struct wmtcmd_compute_setpso);
  case WMTComputeCommandSetBuffer:         return sizeof(struct wmtcmd_compute_setbuffer);
  case WMTComputeCommandSetBufferOffset:   return sizeof(struct wmtcmd_compute_setbufferoffset);
  case WMTComputeCommandUseResource:       return sizeof(struct wmtcmd_compute_useresource);
  case WMTComputeCommandSetTexture:        return sizeof(struct wmtcmd_compute_settexture);
  case WMTComputeCommandWaitForFence:
  case WMTComputeCommandUpdateFence:       return sizeof(struct wmtcmd_compute_fence_op);
  case WMTComputeCommandSetBytes: {
    /* The only compute command holding a guest pointer: the bytes themselves
     * must travel, not the address. */
    const struct wmtcmd_compute_setbytes *b = (const void *)c;
    *inline_len = (uint32_t)b->length;
    return sizeof(struct wmtcmd_compute_setbytes);
  }
  default:                                 return 0;
  }
}

static NTSTATUS
_MTLComputeCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  if (wmtr_enabled()) {
    static _Thread_local uint8_t *cbuf;
    if (!cbuf) cbuf = malloc(WMTW_MAX_BATCH_BYTES);
    if (!cbuf) return STATUS_SUCCESS;
    struct rm_arg_handle *ha = (void *)cbuf;
    ha->handle = params->encoder;
    size_t off = sizeof *ha;
    for (const struct wmtcmd_base *c = params->cmd_head.ptr; c; c = c->next.ptr) {
      uint32_t inl = 0;
      uint32_t sz = wmt_compute_cmd_size(c->type, c, &inl);
      if (!sz) {
        static unsigned told;
        if (told++ < 8)
          fprintf(stderr, "[wmt-remote] compute command type %u has no known size -- NOT sent\n",
                  (unsigned)c->type);
        continue;
      }
      if (off + 12 + sz + inl > WMTW_MAX_BATCH_BYTES) break;
      *(uint32_t *)(cbuf + off)     = c->type;
      *(uint32_t *)(cbuf + off + 4) = sz;
      *(uint32_t *)(cbuf + off + 8) = inl;
      memcpy(cbuf + off + 12, c, sz);
      if (inl) {
        const struct wmtcmd_compute_setbytes *b = (const void *)c;
        memcpy(cbuf + off + 12 + sz, b->bytes.ptr, inl);
      }
      off += 12 + sz + inl;
    }
    if (off > sizeof *ha) {
      struct rm_ret_u64 rr;
      wmtr_call(RM_OP_COMPUTE_INTO, cbuf, (uint32_t)off, &rr, sizeof rr, 0);
    }
    return STATUS_SUCCESS;
  }
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  wmt_census_batch(next, 1);
  id<MTLComputeCommandEncoder> encoder = (id<MTLComputeCommandEncoder>)params->encoder;
  if (madeira_gt_tracing) madeira_gt_walk(1, params->encoder, next);   /* madeira-bcd: gpu trace */
  MTLSize threadgroup_size = {0, 0, 0};
  while (next) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreadgroups:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
              threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreads:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
          threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      struct wmtcmd_compute_dispatch_indirect *body = (struct wmtcmd_compute_dispatch_indirect *)next;
      [encoder dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetPSO: {
      struct wmtcmd_compute_setpso *body = (struct wmtcmd_compute_setpso *)next;
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)body->pso];
      threadgroup_size.width = body->threadgroup_size.width;
      threadgroup_size.height = body->threadgroup_size.height;
      threadgroup_size.depth = body->threadgroup_size.depth;
      break;
    }
    case WMTComputeCommandSetBuffer: {
      struct wmtcmd_compute_setbuffer *body = (struct wmtcmd_compute_setbuffer *)next;
      wmt_stale_check(body->buffer, "compute setBuffer");
      [encoder setBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      struct wmtcmd_compute_setbufferoffset *body = (struct wmtcmd_compute_setbufferoffset *)next;
      [encoder setBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandUseResource: {
      struct wmtcmd_compute_useresource *body = (struct wmtcmd_compute_useresource *)next;
      wmt_stale_check(body->resource, "compute useResource");
      [encoder useResource:(id<MTLResource>)body->resource usage:(MTLResourceUsage)body->usage];
      break;
    }
    case WMTComputeCommandSetBytes: {
      struct wmtcmd_compute_setbytes *body = (struct wmtcmd_compute_setbytes *)next;
      wmt_census_sidecar_bytes(body->length);
      [encoder setBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetTexture: {
      struct wmtcmd_compute_settexture *body = (struct wmtcmd_compute_settexture *)next;
      [encoder setTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandWaitForFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLRenderCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  if (wmtr_enabled()) {
    /* Pack with the SAME packer the wire tests exercise: a second walker here
     * would prove nothing about either. The batch replays into the existing
     * encoder, so Metal state survives across the dozen batches a frame sends. */
    /* Allocated on FIRST USE per thread, not as static thread-local storage.
     * As _Thread_local these two arrays were 1.1MB of TLS in EVERY thread the
     * process creates -- wine and FEX make many, none of which encode -- and
     * the run that introduced them died with a guest allocation returning NULL
     * and DXMT zeroing a structure through it. Only encoding threads pay now. */
    static _Thread_local uint8_t *rec, *side;
    if (!rec) {
      rec = malloc(WMTW_MAX_BATCH_BYTES);
      side = malloc(WMTW_MAX_SIDECAR_BYTES);
      if (!rec || !side) {
        free(rec); free(side); rec = side = NULL;
        static unsigned once;
        if (!once++) fprintf(stderr, "[wmt-remote] no packing buffers -- batches dropped\n");
        return STATUS_SUCCESS;
      }
    }
    struct wmtw_packer pk = { rec, WMTW_MAX_BATCH_BYTES, 0, side, WMTW_MAX_SIDECAR_BYTES, 0, 0 };
    struct wmtw_pack_result pr;
    wmtr_batches_packed++;
    if (wmtw_pack_render(next, &pk, &pr) != WMTW_PACK_OK) {
      /* Report each MISSING OPCODE once, not the first eight failures.
       * A pack failure drops the whole batch, so one unsupported command
       * removes every draw in it -- and reporting only the first occurrence
       * hides the rest behind it, costing a run per gap. */
      static unsigned seen[64]; static unsigned seen_n; static unsigned long dropped;
      dropped++;
      wmtr_batches_dropped++;
      /* ml817: the first-occurrence report above goes quiet after the last new
       * opcode, which left the first in-game log unable to say how many
       * batches were lost in total. Tally periodically as well. */
      if ((dropped % 500) == 0)
        fprintf(stderr, "[wmt-remote] pack: %lu batches dropped so far (last opcode %u, %s)\n",
                dropped, pr.opcode, wmtw_pack_strerror(pr.status));
      unsigned k = 0;
      for (; k < seen_n; k++) if (seen[k] == pr.opcode) break;
      if (k == seen_n && seen_n < 64) {
        seen[seen_n++] = pr.opcode;
        fprintf(stderr, "[wmt-remote] pack: UNSUPPORTED render opcode %u (%s) -- batch dropped, "
                        "%u distinct opcode(s) missing so far, %lu batches lost\n",
                pr.opcode, wmtw_pack_strerror(pr.status), seen_n, dropped);
      }
      return STATUS_SUCCESS;
    }
    uint32_t total = (uint32_t)(sizeof(struct rm_arg_handle) + sizeof(struct wmtw_batch)
                                + pk.rec_len + pk.side_len);
    uint8_t *msg = malloc(total);
    if (msg) {
      struct rm_arg_handle *a = (void *)msg;
      a->handle = params->encoder;
      struct wmtw_batch *b = (void *)(msg + sizeof *a);
      b->magic = WMTW_BATCH_MAGIC; b->version = WMTW_VERSION; b->encoder_kind = 0;
      b->record_bytes = pk.rec_len; b->record_count = pk.count;
      b->sidecar_bytes = pk.side_len; b->reserved = 0;
      memcpy((uint8_t *)(b + 1), rec, pk.rec_len);
      memcpy((uint8_t *)(b + 1) + pk.rec_len, side, pk.side_len);
      struct rm_ret_u64 rr;
      if (wmtr_call(RM_OP_ENCODE_INTO, msg, total, &rr, sizeof rr, 0) != RM_OK) {
        static unsigned bad;
        if (bad++ < 8) fprintf(stderr, "[wmt-remote] host rejected a packed batch\n");
      }
      free(msg);
    }
    return STATUS_SUCCESS;
  }
  /* Shadow BEFORE census: the census report is emitted from inside
   * wmt_census_batch, so with the old order it had counted the current batch
   * while shadow had not, and the two totals differed by exactly one batch
   * forever. Ordering it this way makes "packed == batches" an exact equality
   * that either holds or reveals a real skip. */
  wmt_shadow_batch(next);
  wmt_census_batch(next, 0);
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)params->encoder;
  if (madeira_gt_tracing) madeira_gt_walk(0, params->encoder, next);   /* madeira-bcd: gpu trace */
  while (next) {
    switch ((enum WMTRenderCommandType)next->type) {
    default:
      assert(!next->type && "unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandUseResource: {
      struct wmtcmd_render_useresource *body = (struct wmtcmd_render_useresource *)next;
      wmt_stale_check(body->resource, "render useResource");
      [encoder useResource:(id<MTLResource>)body->resource
                     usage:(MTLResourceUsage)body->usage
                    stages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      wmt_stale_check(body->buffer, "render setVertexBuffer");
      [encoder setVertexBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setVertexBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      wmt_stale_check(body->buffer, "render setFragmentBuffer");
      [encoder setFragmentBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setFragmentBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      wmt_stale_check(body->buffer, "render setMeshBuffer");
      [encoder setMeshBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setMeshBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      wmt_stale_check(body->buffer, "render setObjectBuffer");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetObjectBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setObjectBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      wmt_census_sidecar_bytes(body->length);
      [encoder setFragmentBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      [encoder setFragmentTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    /* MADEIRA (WOW64_DESIGN.md section 7.11): the argument-TABLE binds the
     * Direct3D 9 frontend needs. d3d11 binds every texture and sampler through
     * an argument buffer, so these four had no caller until now. */
    case WMTRenderCommandSetVertexTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      [encoder setVertexTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentSamplerState: {
      struct wmtcmd_render_setsamplerstate *body = (struct wmtcmd_render_setsamplerstate *)next;
      [encoder setFragmentSamplerState:(id<MTLSamplerState>)body->sampler atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexSamplerState: {
      struct wmtcmd_render_setsamplerstate *body = (struct wmtcmd_render_setsamplerstate *)next;
      [encoder setVertexSamplerState:(id<MTLSamplerState>)body->sampler atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      /* Blend colour only: Direct3D 9 carries the stencil reference on its
       * depth-stencil state, so it must not be clobbered here the way
       * SetBlendFactorAndStencilRef does for d3d11. */
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      struct wmtcmd_render_setrasterizerstate *body = (struct wmtcmd_render_setrasterizerstate *)next;
      [encoder setTriangleFillMode:(MTLTriangleFillMode)body->fill_mode];
      [encoder setCullMode:(MTLCullMode)body->cull_mode];
      [encoder setDepthClipMode:(MTLDepthClipMode)body->depth_clip_mode];
      [encoder setDepthBias:body->depth_bias slopeScale:body->scole_scale clamp:body->depth_bias_clamp];
      [encoder setFrontFacingWinding:(MTLWinding)body->winding];
      break;
    }
    case WMTRenderCommandSetViewports: {
      struct wmtcmd_render_setviewports *body = (struct wmtcmd_render_setviewports *)next;
      wmt_census_viewports(body->viewport_count);
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      struct wmtcmd_render_setscissorrects *body = (struct wmtcmd_render_setscissorrects *)next;
      wmt_census_scissors(body->rect_count);
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      struct wmtcmd_render_setpso *body = (struct wmtcmd_render_setpso *)next;
      [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)body->pso];
      break;
    }
    case WMTRenderCommandSetDSSO: {
      struct wmtcmd_render_setdsso *body = (struct wmtcmd_render_setdsso *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      [encoder setStencilReferenceValue:body->stencil_ref];
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      [encoder setStencilReferenceValue:body->stencil_ref];
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      struct wmtcmd_render_setvisibilitymode *body = (struct wmtcmd_render_setvisibilitymode *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      struct wmtcmd_render_draw *body = (struct wmtcmd_render_draw *)next;
      atomic_fetch_add_explicit(&g_madeira_draw_calls, 1, memory_order_relaxed);
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      struct wmtcmd_render_draw_indexed *body = (struct wmtcmd_render_draw_indexed *)next;
      atomic_fetch_add_explicit(&g_madeira_draw_calls, 1, memory_order_relaxed);
      wmt_stale_check(body->index_buffer, "draw index buffer");
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                          indexCount:body->index_count
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(id<MTLBuffer>)body->index_buffer
                   indexBufferOffset:body->index_buffer_offset
                       instanceCount:body->instance_count
                          baseVertex:body->base_vertex
                        baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      struct wmtcmd_render_draw_indirect *body = (struct wmtcmd_render_draw_indirect *)next;
      atomic_fetch_add_explicit(&g_madeira_draw_calls, 1, memory_order_relaxed);
      wmt_stale_check(body->indirect_args_buffer, "draw indirect args");
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
          indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      struct wmtcmd_render_draw_indexed_indirect *body = (struct wmtcmd_render_draw_indexed_indirect *)next;
      atomic_fetch_add_explicit(&g_madeira_draw_calls, 1, memory_order_relaxed);
      wmt_stale_check(body->index_buffer, "draw index buffer");
      wmt_stale_check(body->indirect_args_buffer, "draw indirect args");
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(id<MTLBuffer>)body->index_buffer
                   indexBufferOffset:body->index_buffer_offset
                      indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      struct wmtcmd_render_draw_meshthreadgroups *body = (struct wmtcmd_render_draw_meshthreadgroups *)next;
      /* DXIL tessellation draws carry the object threadgroup memory the
       * converter's draw helpers set (see struct wmtcmd_render_draw_meshthreadgroups). */
      if (body->reserved[1] == 0x7e55 && body->reserved[0])
        [encoder setObjectThreadgroupMemoryLength:body->reserved[0] atIndex:0];
      [encoder drawMeshThreadgroups:MTLSizeMake(
                                        body->threadgroup_per_grid.width, body->threadgroup_per_grid.height,
                                        body->threadgroup_per_grid.depth
                                    )
          threadsPerObjectThreadgroup:MTLSizeMake(
                                          body->object_threadgroup_size.width, body->object_threadgroup_size.height,
                                          body->object_threadgroup_size.depth
                                      )
            threadsPerMeshThreadgroup:MTLSizeMake(
                                          body->mesh_threadgroup_size.width, body->mesh_threadgroup_size.height,
                                          body->mesh_threadgroup_size.depth
                                      )];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      struct wmtcmd_render_draw_meshthreadgroups_indirect *body =
          (struct wmtcmd_render_draw_meshthreadgroups_indirect *)next;
      /* madeira-bcd: DXIL tessellation, indirect (same marker as the direct draw) */
      if (body->reserved[1] == 0x7e55 && body->reserved[0])
        [encoder setObjectThreadgroupMemoryLength:body->reserved[0] atIndex:0];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(
                                                          body->object_threadgroup_size.width,
                                                          body->object_threadgroup_size.height,
                                                          body->object_threadgroup_size.depth
                                                      )
                            threadsPerMeshThreadgroup:MTLSizeMake(
                                                          body->mesh_threadgroup_size.width,
                                                          body->mesh_threadgroup_size.height,
                                                          body->mesh_threadgroup_size.depth
                                                      )];
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      struct wmtcmd_render_memory_barrier *body = (struct wmtcmd_render_memory_barrier *)next;
      [encoder memoryBarrierWithScope:(MTLBarrierScope)body->scope
                          afterStages:(MTLRenderStages)body->stages_after
                         beforeStages:(MTLRenderStages)body->stages_before];
      break;
    }
    case WMTRenderCommandDXMTGeometryDraw: {
      struct wmtcmd_render_dxmt_geometry_draw *body = (struct wmtcmd_render_dxmt_geometry_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->warp_count, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndexed: {
      struct wmtcmd_render_dxmt_geometry_draw_indexed *body = (struct wmtcmd_render_dxmt_geometry_draw_indexed *)next;
      wmt_stale_check(body->index_buffer, "gs index buffer");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->warp_count, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndirect: {
      struct wmtcmd_render_dxmt_geometry_draw_indirect *body = (struct wmtcmd_render_dxmt_geometry_draw_indirect *)next;
      wmt_stale_check(body->indirect_args_buffer, "gs indirect args");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndexedIndirect: {
      struct wmtcmd_render_dxmt_geometry_draw_indexed_indirect *body =
          (struct wmtcmd_render_dxmt_geometry_draw_indexed_indirect *)next;
      wmt_stale_check(body->index_buffer, "gs index buffer");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      wmt_stale_check(body->indirect_args_buffer, "gs indirect args");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDraw: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDrawIndexed: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed *)next;
      wmt_stale_check(body->index_buffer, "gs index buffer");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }

    case WMTRenderCommandDXMTTessellationMeshDrawIndirect: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indirect *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indirect *)next;
      wmt_stale_check(body->indirect_args_buffer, "gs indirect args");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed_indirect *body =
          (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed_indirect *)next;
      wmt_stale_check(body->index_buffer, "gs index buffer");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      wmt_stale_check(body->indirect_args_buffer, "gs indirect args");
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandUpdateFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      struct wmtcmd_render_setviewport *body = (struct wmtcmd_render_setviewport *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = body->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      struct wmtcmd_render_setscissorrect *body = (struct wmtcmd_render_setscissorrect *)next;
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = body->scissor_rect};
      [encoder setScissorRect:u.dst];
      break;
    }
    }
    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_pixelFormat(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle pixelFormat];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_width(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    params->ret = wmtr_tex_dim(params->handle, 'w');
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLTexture>)params->handle width];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_height(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    params->ret = wmtr_tex_dim(params->handle, 'h');
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLTexture>)params->handle height];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_depth(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle depth];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_arrayLength(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle arrayLength];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_mipmapLevelCount(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    /* Mip count feeds subresource and format decisions, so a wrong answer is
     * not cosmetic. */
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_TEXTURE_MIPLEVELS, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 1;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLTexture>)params->handle mipmapLevelCount];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_replaceRegion(void *obj) {
  struct unixcall_mtltexture_replaceregion *params = obj;
  if (wmtr_enabled()) {
    uint64_t rows = params->size.height ? params->size.height : 1;
    uint64_t depth = params->size.depth ? params->size.depth : 1;
    uint64_t bytes = params->bytes_per_row * rows * depth;
    if (bytes && bytes <= RM_CHUNK_BYTES - sizeof(struct rm_tex_replace) && params->data.ptr) {
      uint8_t *msg = malloc(sizeof(struct rm_tex_replace) + bytes);
      if (msg) {
        struct rm_tex_replace *a = (void *)msg;
        a->texture = params->texture;
        a->x = params->origin.x; a->y = params->origin.y; a->z = params->origin.z;
        a->w = params->size.width; a->h = params->size.height; a->d = params->size.depth;
        a->level = (uint32_t)params->level; a->slice = (uint32_t)params->slice;
        a->bytes_per_row = (uint32_t)params->bytes_per_row;
        a->bytes_per_image = (uint32_t)params->bytes_per_image;
        memcpy(msg + sizeof *a, params->data.ptr, bytes);
        wmtr_call(RM_OP_TEXTURE_REPLACE, msg, (uint32_t)(sizeof *a + bytes), 0, 0, 0);
        free(msg);
      }
    } else if (bytes > RM_CHUNK_BYTES - sizeof(struct rm_tex_replace)) {
      fprintf(stderr, "[wmt-remote] texture upload of %llu bytes exceeds the message cap"
                      " -- NOT sent\n", (unsigned long long)bytes);
    }
    return STATUS_SUCCESS;
  }
  id<MTLTexture> tex = (id<MTLTexture>)params->texture;
  /* iOS-Madeira: skip BC-pitch uploads to remapped RGBA8 textures. */
  if (!texture_upload_pitch_ok(tex, params->size.width, params->bytes_per_row))
    return STATUS_SUCCESS;
  [tex replaceRegion:MTLRegionMake3D(
                         params->origin.x, params->origin.y, params->origin.z,
                         params->size.width, params->size.height, params->size.depth
                     )
         mipmapLevel:params->level
               slice:params->slice
           withBytes:params->data.ptr
         bytesPerRow:params->bytes_per_row
       bytesPerImage:params->bytes_per_image];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_didModifyRange(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
#if !TARGET_OS_IOS
  [(id<MTLBuffer>)params->handle didModifyRange:NSMakeRange(params->arg, params->ret)];
#else
  (void)params; /* iOS unified memory — no range invalidation needed. */
#endif
  return STATUS_SUCCESS;
}

/* iOS-Madeira 2026-05-13: track Present cadence so we can tell whether the
 * game's render loop is alive (continuous Presents → splash sustained via
 * redraw) or wedged on first frame. Prints once per ~60 frames at ~1Hz. */
static _Atomic uint64_t g_madeira_present_count = 0;
/* iOS-Madeira 2026-05-22: draw-call counter, sampled+reset on each present
 * log line. Tells us if the game is issuing draws between Presents or
 * presenting empty frames. Bumped in WMTRenderCommandDraw{,Indexed,Indirect,
 * IndexedIndirect} cases of the render-command processor.
 * Forward-declared near top of file; definition lives here. */

/* madeira-bcd frames made (tools/patch-winemetal-frames-made.py): a frame made by frame generation and shown besides the game's own
 * goes into the app's ring of frames made (app/Madeira/BCDFrameRing.c), never into the frame ring, so the HUD writes "15+15" and the
 * frame times and lows stay the game's. MadeiraCtl op 31 marks the calling thread's next present as one (DXMT's Lossless Scaling, the
 * Direct3D 12 bridge); VideoToolbox's and MetalFX's pictures are counted where they are shown. */
static __thread int t_madeira_made_next;
static inline int madeira_made_next_take(void) {
  int v = t_madeira_made_next;
  t_madeira_made_next = 0;
  return v;
}
static void madeira_made_note(unsigned n) {
  extern void bcd_frame_made_push_n(uint32_t count) __attribute__((weak_import));
  if (n && bcd_frame_made_push_n)
    bcd_frame_made_push_n(n);
}

static inline void madeira_log_present_cadence(const char *path, double after) {
  uint64_t n = atomic_fetch_add_explicit(&g_madeira_present_count, 1, memory_order_relaxed) + 1;
  {   /* madeira-bcd frame ring (tools/patch-winemetal-frame-ring.py): when this Present happened, for the HUD and the session summary */
    extern void bcd_frame_ring_push(void) __attribute__((weak_import));
    if (madeira_made_next_take())   /* madeira-bcd frames made: a frame frame generation made (op 31), not the game's */
      madeira_made_note(1);
    else if (bcd_frame_ring_push)
      bcd_frame_ring_push();
  }
  /* iOS-Madeira quiet mode: counter always ticks (FPS overlay reads it);
   * only the log line is suppressed. At RAW rates this line fires 100+
   * times/s — real I/O + heat. */
  {
    static int quiet = -1;
    if (quiet < 0) quiet = getenv("MADEIRA_QUIET") != NULL;
    if (quiet) return;
  }
  /* 2026-07-03: every-16 cadence (was 60) + monotonic timestamp + the
   * `after` min-duration arg — measures the black-phase ~1 FPS pacing
   * directly from the log (game-phase log lines carry no timestamps under
   * the WINEDEBUG perf default). */
  if (n == 1 || (n % 16) == 0) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    /* Sample + reset draw counter delta since last log line. */
    uint64_t cur_draws = atomic_load_explicit(&g_madeira_draw_calls, memory_order_relaxed);
    uint64_t last_draws = atomic_exchange_explicit(&g_madeira_draw_calls_at_last_log, cur_draws, memory_order_relaxed);
    uint64_t draws_since_last = cur_draws - last_draws;
    /* 2026-07-03 Mach-exception storm probe: the PC-sampling profiler put
     * ~25% of game-thread time in the exception-resume trampoline. This
     * counter (signal_arm64_ios.c, same binary) exposes exceptions/present.
     * Thousands per present = steady-state trap storm (suspect: guest CALL
     * pushes into trap-mode-protected callret memory at ~70us each). */
    extern volatile int ios_exc_msg_count;
    static int last_exc_count = 0;
    int cur_exc = ios_exc_msg_count;
    int exc_delta = cur_exc - last_exc_count;
    last_exc_count = cur_exc;
    /* iOS-Madeira 2026-07-05: frame anatomy for the locked-60 push —
     * game-thread server_wait wall time + wait/timeout/request counts
     * (server_ios.c, same binary). Deltas cover the 16 presents since
     * the last line. Answers: is the last ~1.5ms/frame server-request
     * WORK or wait-wake LATENCY? */
    extern volatile long long ios_srv_wait_us, ios_srv_wait_req_us;
    extern volatile int ios_srv_wait_count, ios_srv_wait_timeouts, ios_srv_req_count;
    static long long last_wait_us, last_req_us; static int last_wc, last_wt, last_rq;
    long long cur_wait_us = ios_srv_wait_us, cur_req_us = ios_srv_wait_req_us;
    int cur_wc = ios_srv_wait_count, cur_wt = ios_srv_wait_timeouts, cur_rq = ios_srv_req_count;
    dprintf(STDERR_FILENO, "[iOS DXMT] Present #%llu t=%llu.%03lu after=%.4f (draws_since_last=%llu total_draws=%llu machexc_delta=%d srvw=%d/%d w_ms=%.1f wreq_ms=%.1f reqs=%d) [%s]\n",
            (unsigned long long)n,
            (unsigned long long)ts.tv_sec, (unsigned long)(ts.tv_nsec / 1000000),
            after,
            (unsigned long long)draws_since_last,
            (unsigned long long)cur_draws,
            exc_delta,
            cur_wc - last_wc, cur_wt - last_wt,
            (cur_wait_us - last_wait_us) / 1000.0,
            (cur_req_us - last_req_us) / 1000.0,
            cur_rq - last_rq,
            path);
    last_wait_us = cur_wait_us; last_req_us = cur_req_us;
    last_wc = cur_wc; last_wt = cur_wt; last_rq = cur_rq;
  }
}

/* iOS-Madeira 2026-05-18: exposed for SwiftUI FPS overlay. Reads the
 * atomic counter on the calling thread (typically a 100ms Swift Timer). */
uint64_t madeira_get_present_count(void) {
  uint64_t n = atomic_load_explicit(&g_madeira_present_count, memory_order_relaxed);
  {   /* madeira-bcd gl present (tools/patch-winemetal-gl-present.py): the frames the winios OpenGL presenter put on screen */
    extern uint64_t madeira_gl_present_count(void) __attribute__((weak_import));
    if (madeira_gl_present_count)
      n += madeira_gl_present_count();
  }
  return n;
}

/* NOTE (2026-07-03): a presented-handler probe lived here during the
 * visibility-stall investigation. Removed — presentedTime reported 0.000
 * even for frames provably on glass (the splash), so it carries no signal
 * for this layer. See project memory for the full postmortem. */

/* iOS-Madeira 2026-07-05: runtime present-pacing mode, read per present
 * (live-flippable from the Swift UI):
 *   1 = LOCKED (default): afterMinimumDuration(1/60) — exact 60.
 *   0 = MAX: present every frame, free-run to the display refresh
 *       (120Hz ProMotion with CADisableMinimumFrameDurationOnPhone +
 *       the app-side CADisplayLink intent; thermal governor may cap 60).
 *   2 = RAW: mailbox/frame-skip — the game runs UNTHROTTLED; a real
 *       drawable present is submitted at most every 8ms, other frames
 *       release their drawable unpresented so the pool never blocks.
 *       Measures raw stack throughput independent of the panel; the
 *       present COUNTER counts every game present (incl. skipped) so
 *       the FPS overlay reads true game rate.
 *   3 = LOCKED30 (2026-09-15, device feedback): same mechanism as mode 1,
 *       afterMinimumDuration(1/30) — exact 30. A real cap on THIS present
 *       path, not merely a CADisplayLink hint: the drawable is genuinely
 *       held until the next 1/30s boundary, same as mode 1 is at 1/60s.
 *   4 = LOCKED40: the same at 1/40. 25 ms is three refreshes of a 120Hz
 *       panel but rounds to 33 ms at 60Hz, so the app offers it only on a
 *       120Hz panel and holds the panel at its maximum while it runs. */
static volatile int g_madeira_vsync_mode = 1;

/* The app offers the 40 FPS cap only when this is linked (IOSDisplayShim.m
 * has a weak fallback returning 0 for a DXMT without mode 4). */
int madeira_dxmt_has_40_cap(void) { return 1; }

/* ml1050: what the PANEL can do, published from Swift (only UIKit knows it).
 * Nothing branches on these -- they are printed by the [frame] line, because
 * the panel's refresh IS the grid every presentation snaps to and a log that
 * does not state it cannot tell "the pipeline is slow" from "the pipeline
 * missed a vblank by 3 ms". */
static volatile int g_madeira_panel_hz = 0;
static volatile int g_madeira_intent_hz = 0;
void madeira_set_display_max_fps(int panel_hz, int intent_hz) {
  g_madeira_panel_hz = panel_hz;
  g_madeira_intent_hz = intent_hz;
  ios_frame_note_display(panel_hz, intent_hz, g_madeira_vsync_mode);
  dprintf(STDERR_FILENO, "[iOS DXMT] panel_max=%dHz display_intent=%dHz vsync_mode=%d\n",
          panel_hz, intent_hz, g_madeira_vsync_mode);
}

void madeira_set_vsync_locked(int mode) {
  g_madeira_vsync_mode = mode;
  ios_frame_note_display(g_madeira_panel_hz, g_madeira_intent_hz, mode);
  dprintf(STDERR_FILENO, "[iOS DXMT] vsync_mode=%d (1=locked60 0=max 2=raw 3=locked30 4=locked40)\n", mode);
}
int madeira_get_vsync_locked(void) { return g_madeira_vsync_mode; }

/* ml1050: THE PRESENT LIMITER, AND WHY IT IS NOT A SLEEP LADDER.
 *
 * Until now the 60 and 30 caps were expressed ONLY as
 * presentDrawable:afterMinimumDuration:, which is a constraint on when the
 * DISPLAY may show the frame -- it never holds the producer, and it snaps to
 * the panel's vblank grid. That is the right primitive for a cap and the
 * wrong one for pacing, and it is why the 60 cap quantises a 17-25 ms frame
 * to 33.3 ms on a 60 Hz grid (see FPSOverlay.swift's ProMotionIntent).
 *
 * MADEIRA_PRESENT_LIMITER=1 adds the other half, opt-in, for A/B against the
 * min-duration behaviour: hold the PRODUCER to an exact deadline with
 * mach_wait_until and present with no minimum duration at all. mach_wait_until
 * sleeps to an absolute deadline on the same timebase the scheduler uses, so
 * it does not accumulate the per-iteration error a relative nanosleep ladder
 * does and it does not quantise to a timer tick -- the failure mode the brief
 * calls out, where a limiter sleeping in 16.6 ms quanta turns 45 fps into 30.
 * The deadline is advanced from the PREVIOUS deadline rather than from "now",
 * so a frame that ran long is not paid for twice, and it is re-based whenever
 * it falls more than one period behind so a stall cannot bank credit.
 *
 * Default OFF: the min-duration path is what every previous measurement was
 * taken against, and the [frame] line has to show the limiter's own sleep
 * (`limiter=`) before it becomes the default. */
static int madeira_present_limiter_enabled(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("MADEIRA_PRESENT_LIMITER");
    on = (e && *e && *e != '0') ? 1 : 0;
    if (on)
      dprintf(STDERR_FILENO, "[iOS DXMT] ml1050 present limiter ON "
              "(MADEIRA_PRESENT_LIMITER=1 paces the producer with mach_wait_until "
              "instead of afterMinimumDuration)\n");
  }
  return on;
}

/* Returns the nanoseconds actually slept. */
static unsigned long long madeira_present_limit_to(double period_s) {
  static mach_timebase_info_data_t tb;
  static uint64_t deadline_abs;      /* encode thread only -- one writer */
  uint64_t now_abs, period_abs, slept_abs;

  if (!tb.denom) mach_timebase_info(&tb);
  period_abs = (uint64_t)(period_s * 1e9 * (double)tb.denom / (double)tb.numer);
  now_abs = mach_absolute_time();
  if (!deadline_abs || now_abs > deadline_abs + period_abs) {
    /* First frame, or we fell more than a whole period behind: re-base rather
     * than fire a burst of catch-up presents. */
    deadline_abs = now_abs + period_abs;
    return 0;
  }
  if (now_abs >= deadline_abs) {
    deadline_abs += period_abs;      /* late: no sleep, no accumulated debt */
    return 0;
  }
  slept_abs = deadline_abs - now_abs;
  mach_wait_until(deadline_abs);
  deadline_abs += period_abs;
  return (unsigned long long)slept_abs * tb.numer / tb.denom;
}

/* Experimental frame generation (MADEIRA_FRAMEGEN=1, off by default). Every
 * frame -- D3D11 through DXMT, and D3D12, whose runtime presents through this
 * same call -- reaches _MTLCommandBuffer_presentDrawable. With the switch on it:
 *   1. copies the drawable into a history texture (the layer is made
 *      framebufferOnly = NO so the drawable can be read),
 *   2. estimates motion between the previous and this frame on the GPU (block
 *      matching on 1/8-size luma; the game gives no motion vectors),
 *   3. runs MetalFX's frame interpolator (MTLFXFrameInterpolator, iOS 26) on
 *      the two frames, that motion field and a flat depth,
 *   4. presents the generated frame at once and the real one half a frame
 *      later (presentDrawable:atTime:).
 * The panel shows twice the game's frame rate, at the cost of half a frame of
 * latency and the interpolator's GPU time. Without depth, a UI mask or the
 * camera, edges and the HUD show artifacts. MADEIRA_FRAMEGEN_RADIUS (search
 * radius in 1/8-size pixels, default 6), MADEIRA_FRAMEGEN_MVSCALE
 * (motionVectorScale, default 1) and MADEIRA_FRAMEGEN_MVSIGN (-1 flips the
 * vectors) tune it. The FPS caps do not apply while it is on (RAW keeps its
 * own path): the game's own rate is what gets doubled. */
/* madeira-bcd: frame generation, live control (tools/patch-winemetal-framegen-live.py).
 *
 * The switch the game started with (MADEIRA_FRAMEGEN) stays what it was. Added:
 *  - madeira_fgl_set(): the app's in-game menu turns frame generation on and off while the game runs;
 *  - the interpolator and textures of the size before are kept as a spare (a picture that alternates between two
 *    sizes built an interpolator each time; rounds 624/626);
 *  - with MADEIRA_PRESENT_FX=1 (off by default) or their own keys: the path never waits for its extra drawable
 *    (MADEIRA_FRAMEGEN_GATE), pauses while the GPU is full (MADEIRA_FRAMEGEN_GPU_GUARD, a percentage) and takes only
 *    160 ms, not 66 ms, for a stall (MADEIRA_FRAMEGEN_STALL_MS).
 * The drawable gate, the screen-rate gate and the slow-game limits follow Porthole's patches 0135 to 0138
 * (https://github.com/tylerkaska112/Porthole, GPL-3.0-or-later, copyright 2026 The Porthole authors), modified for
 * BCD in November 2026. */
static int g_fg_on;                           /* defined below, as before: what MADEIRA_FRAMEGEN said when a present first asked */

static _Atomic int g_fgl_want = -1;           /* the app's switch: -1 = as the game started, 0 = off, 1 = on */
static _Atomic int g_fgl_measure;             /* 1 = run the interpolator, show nothing extra */
static _Atomic int g_fgl_guard_set = -1;      /* the app's GPU guard percentage; -1 = the key or the default */
static _Atomic int g_fgl_inflight;            /* frames presented by this path and not on the screen yet */
static _Atomic int g_fgl_track_gen;           /* raised when the count above is started again */
static _Atomic int g_fgl_ran;                 /* the path may hold an interpolator and textures */
static _Atomic int g_fgl_revive;              /* switched on from the menu: a path that gave up tries once more */

static int madeira_fgl_env_int(const char *name, int dflt) {
  const char *e = getenv(name);
  return (e && *e) ? atoi(e) : dflt;
}
/* MADEIRA_PRESENT_FX=1: the new present path and its defaults. Read when a session's presents first ask; madeira_fgl_session_reset
 * (below) clears the readings when the session ends, so a later game of the same app run reads its own. */
static int g_fgl_env_mode = -1, g_fgl_env_gate = -1, g_fgl_env_guard = -1;
static double g_fgl_env_stall = -1.0;
static int madeira_fgl_mode(void) {
  if (g_fgl_env_mode < 0) g_fgl_env_mode = madeira_fgl_env_int("MADEIRA_PRESENT_FX", 0) > 0 ? 1 : 0;
  return g_fgl_env_mode;
}
static int madeira_fgl_gate_on(void) {
  if (g_fgl_env_gate < 0) g_fgl_env_gate = madeira_fgl_env_int("MADEIRA_FRAMEGEN_GATE", madeira_fgl_mode()) > 0 ? 1 : 0;
  return g_fgl_env_gate;
}
/* fgl-pure-begin: plain C, no Metal (tests/host/check-framegen-live.py compiles these on the host) */
/* The GPU guard's limit from its key: 0 = off, 1 = the default (95), otherwise 50 to 100. */
static int madeira_fgl_guard_clamp(int v) {
  return v <= 0 ? 0 : v == 1 ? 95 : v < 50 ? 50 : v > 100 ? 100 : v;
}
/* What a frame longer than this is: a stall (the history is dropped). 34 to 500 ms. */
static double madeira_fgl_stall_clamp(int ms, int mode) {
  if (ms <= 0) return mode ? 0.16 : 1.0 / 15.0;
  if (ms < 34) ms = 34;
  if (ms > 500) ms = 500;
  return ms / 1000.0;
}
/* May this frame get a generated twin? inflight: frames presented and not on the screen yet; maxd: the layer's
 * drawables; need: how many the path must be able to hold besides those (3 = the one on the screen, the game's own
 * and the extra one; 2 when the game's own is taken later); dt: the game's frame time; hz: what the screen is held at
 * (0 = not known). 1 = yes, 0 = the screen cannot show two per game frame, -1 = no drawable free. */
static int madeira_fgl_gate_decide(int inflight, int maxd, int need, double dt, double hz) {
  if (hz > 0 && dt > 0 && dt < 1.9 / hz) return 0;
  if (maxd < 2) maxd = 2;
  if (inflight < 0) inflight = 0;
  if (inflight + need > maxd) return -1;
  return 1;
}
struct madeira_fgl_guard {
  uint64_t win_ns, win_busy_ns;        /* where the running one-second window began */
  unsigned long long win_gen;
  int started, paused, full_n, calm_n, first_paused_win;
  double busy, busy_at_pause, cost;    /* the last window's busy share; the share when it paused; what generation took */
  uint64_t paused_ns, resumed_ns, hold_ns;
  unsigned long long pauses;
};
/* One step of the GPU guard. pct: the limit (0 = off); now_ns: a monotonic clock; busy_ns: the GPU's busy time so
 * far; generated: frames generated so far. Returns 1 while generation is paused. Windows are one second long:
 * three in a row at or over the limit with generation running pause it; paused, the first window tells what the
 * generated frames took (at least 5 points), and it comes back after three windows with room for that share and ten
 * points more, but not before the hold time is over (10 s; doubled, up to 5 min, when the pause follows a resume
 * within 30 s). After six hold times (a minute at least) a GPU that is merely not full is enough: one try. */
static int madeira_fgl_guard_step(struct madeira_fgl_guard *g, int pct, uint64_t now_ns, uint64_t busy_ns,
                                  unsigned long long generated) {
  uint64_t el;
  double busy, limit;
  if (pct <= 0) { g->paused = 0; g->started = 0; g->full_n = g->calm_n = 0; return 0; }
  if (!g->started) { g->started = 1; g->win_ns = now_ns; g->win_busy_ns = busy_ns; g->win_gen = generated; return g->paused; }
  el = now_ns - g->win_ns;
  if (el < 1000000000ull) return g->paused;
  busy = busy_ns > g->win_busy_ns ? (double)(busy_ns - g->win_busy_ns) / (double)el : 0.0;
  if (busy > 1.0) busy = 1.0;
  limit = pct >= 100 ? 0.995 : pct / 100.0;
  if (!g->paused) {
    if (generated > g->win_gen && busy >= limit) g->full_n++; else g->full_n = 0;
    if (g->full_n >= 3) {
      g->hold_ns = (g->resumed_ns && now_ns - g->resumed_ns < 30000000000ull && g->hold_ns)
                   ? (g->hold_ns * 2 > 300000000000ull ? 300000000000ull : g->hold_ns * 2) : 10000000000ull;
      g->paused = 1; g->pauses++; g->paused_ns = now_ns; g->busy_at_pause = busy;
      g->cost = 0.05; g->first_paused_win = 1; g->full_n = g->calm_n = 0;
    }
  } else {
    if (g->first_paused_win) {
      g->first_paused_win = 0;
      if (g->busy_at_pause - busy > g->cost) g->cost = g->busy_at_pause - busy;
    }
    /* room for what generation took and ten points more; or, as a probe after six hold times (a minute at least), a
     * GPU that is simply not full: the share measured above also holds whatever else changed in that second */
    if (busy + g->cost + 0.10 <= limit ||
        (busy + 0.15 <= limit && now_ns - g->paused_ns >= (g->hold_ns * 6 > 60000000000ull ? g->hold_ns * 6 : 60000000000ull)))
      g->calm_n++;
    else
      g->calm_n = 0;
    if (g->calm_n >= 3 && now_ns - g->paused_ns >= g->hold_ns) {
      g->paused = 0; g->resumed_ns = now_ns; g->full_n = g->calm_n = 0;
    }
  }
  g->busy = busy; g->win_ns = now_ns; g->win_busy_ns = busy_ns; g->win_gen = generated;
  return g->paused;
}
/* Interpolator builds: 1 = too many (the ninth within 10 s of the first of the last eight): no build now, and none
 * for 10 s. ring: the times of the last eight builds. */
static int madeira_fgl_storm_step(uint64_t ring[8], unsigned *n, uint64_t *until_ns, uint64_t now_ns) {
  if (*until_ns && now_ns < *until_ns) return 1;
  if (*n >= 8 && now_ns - ring[*n % 8] < 10000000000ull) {
    *until_ns = now_ns + 10000000000ull;
    *n = 0;
    return 1;
  }
  ring[*n % 8] = now_ns;
  (*n)++;
  return 0;
}
/* fgl-pure-end */
static int madeira_fgl_guard_percent(void) {
  int live = atomic_load_explicit(&g_fgl_guard_set, memory_order_relaxed);
  if (live >= 0) return live;
  if (g_fgl_env_guard < 0) g_fgl_env_guard = madeira_fgl_guard_clamp(madeira_fgl_env_int("MADEIRA_FRAMEGEN_GPU_GUARD", madeira_fgl_mode() ? 95 : 0));
  return g_fgl_env_guard;
}
static double madeira_fgl_stall_s(void) {
  if (g_fgl_env_stall < 0) g_fgl_env_stall = madeira_fgl_stall_clamp(madeira_fgl_env_int("MADEIRA_FRAMEGEN_STALL_MS", 0), madeira_fgl_mode());
  return g_fgl_env_stall;
}
/* The app, when a session has ended (BCDFrameGenLive.sessionEnded; no present runs then): the keys' readings and the in-game menu's
 * switches go, so the next session of the same app run (MADEIRA_ONE_SESSION_PER_RUN = 0) reads its own game's keys, MADEIRA_FRAMEGEN
 * included, as WineProcessBridge.m's end of a session already unsets them. With one session per app run, the default, it changes
 * nothing: no later present reads them. */
void madeira_fgl_session_reset(void) {
  g_fgl_env_mode = -1; g_fgl_env_gate = -1; g_fgl_env_guard = -1; g_fgl_env_stall = -1.0;
  g_fg_on = -1;
  atomic_store_explicit(&g_fgl_want, -1, memory_order_relaxed);
  atomic_store_explicit(&g_fgl_guard_set, -1, memory_order_relaxed);
  atomic_store_explicit(&g_fgl_measure, 0, memory_order_relaxed);
}
static int madeira_fgl_measuring(void) { return atomic_load_explicit(&g_fgl_measure, memory_order_relaxed); }
/* The two-second line and the gates' own log lines: only where something of this patch is switched on. */
static int madeira_fgl_verbose(void) {
  return madeira_fgl_mode() || madeira_fgl_gate_on() || madeira_fgl_guard_percent() > 0 ||
         atomic_load_explicit(&g_fgl_want, memory_order_relaxed) >= 0;
}

static struct {
  unsigned long long skip_rate, skip_flight, skip_guard, measured, leak_resets;   /* since the last line */
  uint64_t stat_abs, refuse_abs;
  unsigned long long stat_frames, stat_gen0, stat_lines;
  struct madeira_fgl_guard guard;
  uint64_t build_ring[8], storm_until_ns;
  unsigned build_n;
  unsigned long long builds, swaps, storms;
  int reset_history, fbo_asked;
} g_fgl;
/* What the menu reads (madeira_fgl_status): plain values the present thread writes once a second. */
static struct {
  volatile int state, width, height;
  volatile double game_fps, generated_fps, gpu_busy;
} g_fgl_pub;

/* What is in force now (1 or 0). It never makes the present path's own first reading of MADEIRA_FRAMEGEN happen early (the app may ask
 * before a game's settings are exported): until a present has asked, the variable is read as it is now and not kept. */
int madeira_fgl_get(void) {
  int live = atomic_load_explicit(&g_fgl_want, memory_order_relaxed);
  const char *e;
  if (live >= 0) return live;
  if (g_fg_on >= 0) return g_fg_on;
  e = getenv("MADEIRA_FRAMEGEN");
  if (e && *e && *e != '0') {
    if (@available(iOS 26.0, macOS 26.0, *)) return 1;
  }
  return 0;
}
/* The app's switch. on: 1, 0, or -1 for "as the game started". Returns what is in force now (1 or 0). */
int madeira_fgl_set(int on) {
  int was = atomic_load_explicit(&g_fgl_want, memory_order_relaxed);
  if (on > 0) {
    on = 0;
    if (@available(iOS 26.0, macOS 26.0, *)) on = 1;
    if (!on) dprintf(STDERR_FILENO, "[framegen] live switch: MetalFX frame interpolation needs iOS 26 -- stays off\n");
  } else if (on < 0) {
    on = -1;
  }
  atomic_store_explicit(&g_fgl_want, on, memory_order_relaxed);
  if (on == 1) atomic_store_explicit(&g_fgl_revive, 1, memory_order_relaxed);
  if (on != was)
    dprintf(STDERR_FILENO, "[framegen] live switch: %s\n", on == 1 ? "ON" : on == 0 ? "OFF" : "as the game started");
  return madeira_fgl_get();
}
void madeira_fgl_set_measure(int on) {
  if (atomic_exchange_explicit(&g_fgl_measure, on ? 1 : 0, memory_order_relaxed) != (on ? 1 : 0))
    dprintf(STDERR_FILENO, "[framegen] measure only: %s\n", on ? "ON (the passes run, nothing extra is shown)" : "off");
}
/* percent: -1 = the key or the default, 0 = off, 1 = 95, otherwise 50 to 100. */
void madeira_fgl_set_guard(int percent) {
  int v = percent < 0 ? -1 : madeira_fgl_guard_clamp(percent);
  if (atomic_exchange_explicit(&g_fgl_guard_set, v, memory_order_relaxed) != v)
    dprintf(STDERR_FILENO, "[framegen] GPU guard: %d%s\n", v, v < 0 ? " (the key or the default)" : v ? "% busy pauses generation" : " (off)");
}
/* For the in-game menu: 0 off, 1 on and waiting (no generated frame in the last second), 2 generating, 3 paused
 * (the GPU is full), 4 cannot run on this device or picture, 5 measuring only. gpu_busy is -1 without the guard. */
int madeira_fgl_status(int *width, int *height, double *game_fps, double *generated_fps, double *gpu_busy) {
  if (width) *width = g_fgl_pub.width;
  if (height) *height = g_fgl_pub.height;
  if (game_fps) *game_fps = g_fgl_pub.game_fps;
  if (generated_fps) *generated_fps = g_fgl_pub.generated_fps;
  if (gpu_busy) *gpu_busy = g_fgl_pub.gpu_busy;
  if (!madeira_fgl_get()) return 0;
  return g_fgl_pub.state ? g_fgl_pub.state : 1;
}

/* A frame this path lets through is on its way to the screen; on the screen it no longer counts. */
static void madeira_fgl_track(id<MTLDrawable> d) {
  int gen;
  if (!d || !madeira_fgl_gate_on()) return;
  gen = atomic_load_explicit(&g_fgl_track_gen, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_fgl_inflight, 1, memory_order_relaxed);
  [d addPresentedHandler:^(id<MTLDrawable> shown) {
    (void)shown;
    if (atomic_load_explicit(&g_fgl_track_gen, memory_order_relaxed) == gen)
      atomic_fetch_sub_explicit(&g_fgl_inflight, 1, memory_order_relaxed);
  }];
}

static int g_fg_on = -1;
static int madeira_fg_enabled(void) {
  {   /* madeira-bcd: frame generation, live control: the app's switch, when it was used */
    int live = atomic_load_explicit(&g_fgl_want, memory_order_relaxed);
    if (live >= 0) return live;
  }
  if (g_fg_on < 0) {
    const char *e = getenv("MADEIRA_FRAMEGEN");
    g_fg_on = (e && *e && *e != '0') ? 1 : 0;
    if (g_fg_on) {   /* madeira-bcd: frame generation below iOS 26 (tools/patch-winemetal-framegen-ios26.py) */
      if (@available(iOS 26.0, macOS 26.0, *)) {
      } else {
        g_fg_on = 0;
        dprintf(STDERR_FILENO, "[framegen] MADEIRA_FRAMEGEN is set, but MetalFX frame interpolation needs iOS 26 -- off; "
                               "the layer and the presents stay as without it\n");
      }
    }
    if (g_fg_on)
      dprintf(STDERR_FILENO, "[framegen] ON (MADEIRA_FRAMEGEN): MetalFX frame interpolation between game frames\n");
  }
  return g_fg_on;
}
static float madeira_fg_envf(const char *name, float dflt) {
  const char *e = getenv(name);
  return (e && *e) ? (float)atof(e) : dflt;
}

static const char *g_fg_msl =
  "#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "kernel void fg_luma(texture2d<float, access::sample> src [[texture(0)]],\n"
  "                    texture2d<float, access::write> dst [[texture(1)]],\n"
  "                    uint2 gid [[thread_position_in_grid]]) {\n"
  "  if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
  "  constexpr sampler s(coord::normalized, filter::linear, address::clamp_to_edge);\n"
  "  float2 inv = 1.0 / float2(dst.get_width(), dst.get_height());\n"
  "  float2 uv = (float2(gid) + 0.5) * inv, q = inv * 0.25;\n"
  "  float3 c = src.sample(s, uv + float2(-q.x, -q.y)).rgb + src.sample(s, uv + float2(q.x, -q.y)).rgb\n"
  "           + src.sample(s, uv + float2(-q.x, q.y)).rgb + src.sample(s, uv + float2(q.x, q.y)).rgb;\n"
  "  dst.write(float4(dot(c * 0.25, float3(0.299, 0.587, 0.114)), 0, 0, 1), gid);\n"
  "}\n"
  "kernel void fg_flow(texture2d<float, access::read> cur [[texture(0)]],\n"
  "                    texture2d<float, access::read> prev [[texture(1)]],\n"
  "                    texture2d<float, access::write> flow [[texture(2)]],\n"
  "                    constant int &radius [[buffer(0)]],\n"
  "                    uint2 gid [[thread_position_in_grid]]) {\n"
  "  int W = cur.get_width(), H = cur.get_height();\n"
  "  if ((int)gid.x >= W || (int)gid.y >= H) return;\n"
  "  int2 p = int2(gid), hi = int2(W - 1, H - 1);\n"
  "  float best = 1e9; int2 bd = int2(0);\n"
  "  for (int dy = -radius; dy <= radius; dy++)\n"
  "    for (int dx = -radius; dx <= radius; dx++) {\n"
  "      float sad = 0.002 * float(abs(dx) + abs(dy));\n"
  "      for (int py = -2; py <= 2; py++)\n"
  "        for (int px = -2; px <= 2; px++) {\n"
  "          int2 a = clamp(p + int2(px, py), int2(0), hi);\n"
  "          int2 b = clamp(p + int2(px + dx, py + dy), int2(0), hi);\n"
  "          sad += fabs(cur.read(uint2(a)).r - prev.read(uint2(b)).r);\n"
  "        }\n"
  "      if (sad < best) { best = sad; bd = int2(dx, dy); }\n"
  "    }\n"
  "  flow.write(float4(float2(bd), 0, 0), gid);\n"
  "}\n"
  "kernel void fg_motion(texture2d<float, access::sample> flow [[texture(0)]],\n"
  "                      texture2d<float, access::write> motion [[texture(1)]],\n"
  "                      constant float &scale [[buffer(0)]],\n"
  "                      uint2 gid [[thread_position_in_grid]]) {\n"
  "  if (gid.x >= motion.get_width() || gid.y >= motion.get_height()) return;\n"
  "  constexpr sampler s(coord::normalized, filter::linear, address::clamp_to_edge);\n"
  "  float2 uv = (float2(gid) + 0.5) / float2(motion.get_width(), motion.get_height());\n"
  "  motion.write(float4(flow.sample(s, uv).rg * scale, 0, 0), gid);\n"
  "}\n";

static struct {
  NSUInteger w, h;
  MTLPixelFormat fmt;
  id interp;                                 /* id<MTLFXFrameInterpolator> */
  id<MTLTexture> hist[2], luma[2], flow, motion, depth, out;
  id<MTLComputePipelineState> k_luma, k_flow, k_motion;
  int cur, have_prev, dead;
  uint64_t last_abs;
  double dt;
  unsigned long long frames, generated, no_drawable;
} g_fg;

static void madeira_fg_release(void) {
  int i;
  for (i = 0; i < 2; i++) {
    [g_fg.hist[i] release]; g_fg.hist[i] = nil;
    [g_fg.luma[i] release]; g_fg.luma[i] = nil;
  }
  [g_fg.flow release]; [g_fg.motion release]; [g_fg.depth release]; [g_fg.out release];
  g_fg.flow = g_fg.motion = g_fg.depth = g_fg.out = nil;
  [g_fg.interp release]; g_fg.interp = nil;
  g_fg.have_prev = 0;
}

static id<MTLTexture> madeira_fg_tex(id<MTLDevice> dev, MTLPixelFormat f, NSUInteger w, NSUInteger h,
                                     MTLTextureUsage u) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.usage = u;
  d.storageMode = MTLStorageModePrivate;
  return [dev newTextureWithDescriptor:d];
}

/* madeira-bcd: present-fx (tools/patch-winemetal-present-fx.py). With MADEIRA_PRESENT_FX=1 winemetal enlarges the
 * picture itself and frame generation works on the game's resolution; see the script for the whole arrangement.
 * The "to the screen" rule follows Porthole's patch 0196, a command buffer of its own for every generated frame
 * Porthole's patch 0189 (https://github.com/tylerkaska112/Porthole, GPL-3.0-or-later, copyright 2026 The Porthole
 * authors), modified for BCD in November 2026. */
struct madeira_pfx_layer;
/* What the game's side holds in place of a drawable: a picture of the game's size. It answers the two questions the
 * game's side asks a drawable (its texture; and, for frame generation, its layer). */
@interface MadeiraPFXDrawable : NSObject {
@public
  id<MTLTexture> _texture;
  CAMetalLayer *_layer;    /* not retained, like the layer handle the game's side presents with: a layer's last release belongs to the main thread */
  struct madeira_pfx_layer *_entry;
  int _slot, _token;       /* which picture of the layer's pool this is, and the mark it holds it with */
  int _pending;            /* counted in g_pfx_pending */
  int _mode;               /* how the game's side presented it: 0 = presentDrawable, 1 = presentDrawable:afterMinimumDuration: */
  double _after;
}
- (id<MTLTexture>)texture;
- (CAMetalLayer *)layer;
@end
static void madeira_pfx_slot_free(MadeiraPFXDrawable *px);
@implementation MadeiraPFXDrawable
- (id<MTLTexture>)texture { return _texture; }
- (CAMetalLayer *)layer { return _layer; }
- (void)dealloc {
  if (_pending) atomic_fetch_sub_explicit(&g_pfx_pending, 1, memory_order_relaxed);
  madeira_pfx_slot_free(self);
  [_texture release];
  [super dealloc];
}
@end
static Class g_pfx_class;   /* set when the first stand-in is made: before that nothing can be one */
static int madeira_pfx_proxy(id obj) {
  return obj && g_pfx_class && object_getClass(obj) == g_pfx_class;
}
/* deferred: this thread is presenting a stand-in now (the present call must not note it again); committed: the frame
 * generation path already committed the buffer it was given; pair_half: how long after now the real frame of a
 * generated pair is due. */
static __thread struct { int deferred, committed; double pair_half; } g_pfx_tls;
static int madeira_pfx_emit(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, struct madeira_pfx_layer *e);
static void madeira_pfx_finish_pair(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px);

/* madeira-bcd: frame generation, live control: the set of the size before, kept as a spare. */
static __typeof__(g_fg) g_fgl_spare;          /* only its textures, interpolator, w, h and fmt are used */
static uint64_t g_fgl_spare_abs;

static void madeira_fgl_spare_release(void) {
  int i;
  for (i = 0; i < 2; i++) {
    [g_fgl_spare.hist[i] release]; g_fgl_spare.hist[i] = nil;
    [g_fgl_spare.luma[i] release]; g_fgl_spare.luma[i] = nil;
  }
  [g_fgl_spare.flow release]; [g_fgl_spare.motion release]; [g_fgl_spare.depth release]; [g_fgl_spare.out release];
  g_fgl_spare.flow = g_fgl_spare.motion = g_fgl_spare.depth = g_fgl_spare.out = nil;
  [g_fgl_spare.interp release]; g_fgl_spare.interp = nil;
  g_fgl_spare.w = g_fgl_spare.h = 0;
}
#define MADEIRA_FGL_MOVE(dst, src, field) do { (dst).field = (src).field; (src).field = nil; } while (0)
/* The active set's objects go to `to` (which must be empty); the active set is empty afterwards. */
static void madeira_fgl_set_move(__typeof__(g_fg) *to, __typeof__(g_fg) *from) {
  int i;
  for (i = 0; i < 2; i++) { MADEIRA_FGL_MOVE(*to, *from, hist[i]); MADEIRA_FGL_MOVE(*to, *from, luma[i]); }
  MADEIRA_FGL_MOVE(*to, *from, flow); MADEIRA_FGL_MOVE(*to, *from, motion);
  MADEIRA_FGL_MOVE(*to, *from, depth); MADEIRA_FGL_MOVE(*to, *from, out);
  MADEIRA_FGL_MOVE(*to, *from, interp);
  to->w = from->w; to->h = from->h; to->fmt = from->fmt;
  from->w = from->h = 0;
}
/* The picture's size or format changed. 1 = the spare set is of the new size and is the active one now (the set of
 * the size before is the spare); 0 = the active set became the spare and the caller builds a new one. */
static int madeira_fgl_swap_spare(NSUInteger w, NSUInteger h, MTLPixelFormat fmt) {
  static __typeof__(g_fg) tmp;
  g_fg.have_prev = 0;
  g_fgl.reset_history = 1;
  g_fgl_spare_abs = mach_absolute_time();
  if (g_fgl_spare.interp && g_fgl_spare.w == w && g_fgl_spare.h == h && g_fgl_spare.fmt == fmt) {
    madeira_fgl_set_move(&tmp, &g_fgl_spare);
    if (g_fg.interp) madeira_fgl_set_move(&g_fgl_spare, &g_fg); else madeira_fg_release();
    madeira_fgl_set_move(&g_fg, &tmp);
    g_fgl.swaps++;
    if (g_fgl.swaps <= 4 || (g_fgl.swaps % 256) == 0)
      dprintf(STDERR_FILENO, "[framegen] picture %lux%lu again: the interpolator kept for it is used (%llu such changes)\n",
              (unsigned long)w, (unsigned long)h, g_fgl.swaps);
    return 1;
  }
  madeira_fgl_spare_release();
  if (g_fg.interp) madeira_fgl_set_move(&g_fgl_spare, &g_fg); else madeira_fg_release();
  return 0;
}
static uint64_t madeira_fgl_ns(uint64_t abs) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return abs * tb.numer / tb.denom;
}
/* 1 = interpolators are being built too often: none now. */
static int madeira_fgl_build_storm(void) {
  uint64_t now = madeira_fgl_ns(mach_absolute_time());
  int was = g_fgl.storm_until_ns && now < g_fgl.storm_until_ns;
  if (!madeira_fgl_storm_step(g_fgl.build_ring, &g_fgl.build_n, &g_fgl.storm_until_ns, now)) {
    g_fgl.builds++;
    return 0;
  }
  if (!was) {
    g_fgl.storms++;
    dprintf(STDERR_FILENO, "[framegen] the picture size keeps changing (more than eight interpolators in 10 s): no generated "
                           "frames for 10 s, the game's frames present as usual (%llu such pauses)\n", g_fgl.storms);
  }
  return 1;
}
/* A spare nobody came back to within 10 s is released. */
static void madeira_fgl_spare_expire(uint64_t now_abs) {
  if (g_fgl_spare.interp && madeira_fgl_ns(now_abs - g_fgl_spare_abs) > 10000000000ull) {
    dprintf(STDERR_FILENO, "[framegen] the interpolator kept for %lux%lu was not needed for 10 s: released\n",
            (unsigned long)g_fgl_spare.w, (unsigned long)g_fgl_spare.h);
    madeira_fgl_spare_release();
  }
}
/* May this frame get a generated twin (MADEIRA_FRAMEGEN_GATE)? `need` as in madeira_fgl_gate_decide. */
static int madeira_fgl_may_generate(CAMetalLayer *layer, int need, uint64_t now_abs) {
  double hz;
  int r, maxd;
  if (!madeira_fgl_gate_on()) return 1;
  /* what the screen is held at: the app's intent, or 60 where it holds nothing (iOS parks the panel there) */
  hz = g_madeira_intent_hz > 0 ? (double)g_madeira_intent_hz : g_madeira_panel_hz > 0 ? 60.0 : 0.0;
  maxd = layer ? (int)layer.maximumDrawableCount : 3;
  r = madeira_fgl_gate_decide(atomic_load_explicit(&g_fgl_inflight, memory_order_relaxed), maxd, need, g_fg.dt, hz);
  if (r == 1) { g_fgl.refuse_abs = 0; return 1; }
  if (r == 0) { g_fgl.skip_rate++; g_fgl.refuse_abs = 0; return 0; }
  g_fgl.skip_flight++;
  /* A count that never comes down (a frame whose presented handler did not run) would shut generation out for good:
   * after a second of nothing but refusals it starts again from zero. */
  if (!g_fgl.refuse_abs) g_fgl.refuse_abs = now_abs;
  else if (madeira_fgl_ns(now_abs - g_fgl.refuse_abs) > 1000000000ull) {
    atomic_fetch_add_explicit(&g_fgl_track_gen, 1, memory_order_relaxed);
    atomic_store_explicit(&g_fgl_inflight, 0, memory_order_relaxed);
    g_fgl.refuse_abs = 0;
    g_fgl.leak_resets++;
  }
  return 0;
}

/* Pipelines once, textures and the interpolator per drawable size/format. */
static int madeira_fg_setup(id<MTLDevice> dev, id<MTLTexture> src) {
  if (g_fg.dead) return 0;
  if (!g_fg.k_luma) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:g_fg_msl] options:nil error:&err];
    if (!lib) {
      dprintf(STDERR_FILENO, "[framegen] shader compile failed: %s -- off\n", err ? err.description.UTF8String : "?");
      g_fg.dead = 1;
      return 0;
    }
    id<MTLFunction> f1 = [lib newFunctionWithName:@"fg_luma"], f2 = [lib newFunctionWithName:@"fg_flow"],
                    f3 = [lib newFunctionWithName:@"fg_motion"];
    g_fg.k_luma = [dev newComputePipelineStateWithFunction:f1 error:&err];
    g_fg.k_flow = [dev newComputePipelineStateWithFunction:f2 error:&err];
    g_fg.k_motion = [dev newComputePipelineStateWithFunction:f3 error:&err];
    [f1 release]; [f2 release]; [f3 release]; [lib release];
    if (!g_fg.k_luma || !g_fg.k_flow || !g_fg.k_motion) {
      dprintf(STDERR_FILENO, "[framegen] pipeline creation failed -- off\n");
      g_fg.dead = 1;
      return 0;
    }
  }
  if (g_fg.interp && g_fg.w == src.width && g_fg.h == src.height && g_fg.fmt == src.pixelFormat) return 1;

  /* madeira-bcd: frame generation, live control: the set of the size before is kept; too many builds pause */
  if (madeira_fgl_swap_spare(src.width, src.height, src.pixelFormat)) return 1;
  if (madeira_fgl_build_storm()) return 0;
  g_fg.w = src.width; g_fg.h = src.height; g_fg.fmt = src.pixelFormat;
  if (@available(iOS 26.0, macOS 26.0, *)) {
    if (![MTLFXFrameInterpolatorDescriptor supportsDevice:dev]) {
      dprintf(STDERR_FILENO, "[framegen] MetalFX frame interpolation is not supported on this GPU -- off\n");
      g_fg.dead = 1;
      return 0;
    }
    MTLFXFrameInterpolatorDescriptor *desc = [[MTLFXFrameInterpolatorDescriptor alloc] init];
    desc.colorTextureFormat = g_fg.fmt;
    desc.outputTextureFormat = g_fg.fmt;
    desc.depthTextureFormat = MTLPixelFormatDepth32Float;
    desc.motionTextureFormat = MTLPixelFormatRG16Float;
    desc.inputWidth = g_fg.w;  desc.inputHeight = g_fg.h;
    desc.outputWidth = g_fg.w; desc.outputHeight = g_fg.h;
    id<MTLFXFrameInterpolator> fi = [desc newFrameInterpolatorWithDevice:dev];
    if (!fi) {
      desc.uiTextureFormat = g_fg.fmt;   /* in case a UI format is required */
      fi = [desc newFrameInterpolatorWithDevice:dev];
    }
    [desc release];
    if (!fi) {
      dprintf(STDERR_FILENO, "[framegen] no interpolator for %lux%lu fmt %lu -- off\n",
              (unsigned long)g_fg.w, (unsigned long)g_fg.h, (unsigned long)g_fg.fmt);
      g_fg.dead = 1;
      return 0;
    }
    g_fg.interp = fi;
    NSUInteger lw = (g_fg.w + 7) / 8, lh = (g_fg.h + 7) / 8;
    for (int i = 0; i < 2; i++) {
      g_fg.hist[i] = madeira_fg_tex(dev, g_fg.fmt, g_fg.w, g_fg.h, fi.colorTextureUsage | MTLTextureUsageShaderRead);
      g_fg.luma[i] = madeira_fg_tex(dev, MTLPixelFormatR16Float, lw, lh, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    }
    g_fg.flow = madeira_fg_tex(dev, MTLPixelFormatRG16Float, lw, lh, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    g_fg.motion = madeira_fg_tex(dev, MTLPixelFormatRG16Float, g_fg.w, g_fg.h, fi.motionTextureUsage | MTLTextureUsageShaderWrite);
    g_fg.depth = madeira_fg_tex(dev, MTLPixelFormatDepth32Float, g_fg.w, g_fg.h, fi.depthTextureUsage | MTLTextureUsageRenderTarget);
    g_fg.out = madeira_fg_tex(dev, g_fg.fmt, g_fg.w, g_fg.h, fi.outputTextureUsage | MTLTextureUsageShaderRead);
    if (!g_fg.hist[0] || !g_fg.hist[1] || !g_fg.luma[0] || !g_fg.luma[1] || !g_fg.flow || !g_fg.motion ||
        !g_fg.depth || !g_fg.out) {
      dprintf(STDERR_FILENO, "[framegen] texture allocation failed -- off\n");
      madeira_fg_release();
      g_fg.dead = 1;
      return 0;
    }
    dprintf(STDERR_FILENO, "[framegen] interpolator ready: %lux%lu fmt %lu, motion search on %lux%lu\n",
            (unsigned long)g_fg.w, (unsigned long)g_fg.h, (unsigned long)g_fg.fmt, (unsigned long)lw, (unsigned long)lh);
    return 1;
  }
  dprintf(STDERR_FILENO, "[framegen] needs iOS 26 -- off\n");
  g_fg.dead = 1;
  return 0;
}

static void madeira_fg_dispatch(id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> p, NSUInteger w, NSUInteger h) {
  [enc setComputePipelineState:p];
  [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

/* Returns 1 when it presented (the generated frame, then the real one). */
static int madeira_fg_present_inner0(id<MTLCommandBuffer> cb, id<CAMetalDrawable> drawable) {   /* madeira-bcd: frame generation, live control: called by madeira_fg_present_inner below */
  static mach_timebase_info_data_t tb;
  id<MTLTexture> src = drawable.texture;
  id<MTLDevice> dev = src.device;
  uint64_t now = mach_absolute_time();
  int ni, have_prev;

  if (!tb.denom) mach_timebase_info(&tb);
  if (g_fg.last_abs) {
    double d = (double)(now - g_fg.last_abs) * tb.numer / tb.denom / 1e9;
    if (d < 1.0 / 120.0) d = 1.0 / 120.0;
    { double stall = madeira_fgl_stall_s();   /* madeira-bcd: frame generation, live control: 66 ms as before, or MADEIRA_FRAMEGEN_STALL_MS */
      if (d > stall) { d = stall; g_fg.have_prev = 0; } }   /* a stall: no stale history */
    g_fg.dt = g_fg.dt > 0 ? g_fg.dt * 0.8 + d * 0.2 : d;
  }
  g_fg.last_abs = now;
  if (!src || !madeira_fg_setup(dev, src)) return 0;

  ni = g_fg.cur ^ 1;
  have_prev = g_fg.have_prev;
  /* madeira-bcd: frame generation, live control: a frame whose extra drawable is not free, or that the screen cannot show twice, goes out as it is */
  int fgl_gen = !have_prev || madeira_fgl_may_generate((CAMetalLayer *)drawable.layer,
                                                      madeira_pfx_proxy((id)drawable) ? 2 : 3, now);   /* madeira-bcd: present-fx: the game's own drawable is taken later */
  {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:src toTexture:g_fg.hist[ni]];
    [blit endEncoding];
  }
  {
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setTexture:g_fg.hist[ni] atIndex:0];
    [enc setTexture:g_fg.luma[ni] atIndex:1];
    madeira_fg_dispatch(enc, g_fg.k_luma, g_fg.luma[ni].width, g_fg.luma[ni].height);
    if (have_prev && fgl_gen) {
      /* madeira-bcd: frame generation, live control: a slow game moves further between two frames (10 blocks under 20 FPS, with MADEIRA_PRESENT_FX) */
      int radius = (int)madeira_fg_envf("MADEIRA_FRAMEGEN_RADIUS", (madeira_fgl_mode() && g_fg.dt > 0.05) ? 10.0f : 6.0f);
      float scale = 8.0f * madeira_fg_envf("MADEIRA_FRAMEGEN_MVSIGN", 1.0f);
      if (radius < 1) radius = 1;
      if (radius > 16) radius = 16;
      [enc setTexture:g_fg.luma[ni] atIndex:0];
      [enc setTexture:g_fg.luma[g_fg.cur] atIndex:1];
      [enc setTexture:g_fg.flow atIndex:2];
      [enc setBytes:&radius length:sizeof radius atIndex:0];
      madeira_fg_dispatch(enc, g_fg.k_flow, g_fg.flow.width, g_fg.flow.height);
      [enc setTexture:g_fg.flow atIndex:0];
      [enc setTexture:g_fg.motion atIndex:1];
      [enc setBytes:&scale length:sizeof scale atIndex:0];
      madeira_fg_dispatch(enc, g_fg.k_motion, g_fg.w, g_fg.h);
    }
    [enc endEncoding];
  }
  if (!have_prev) {   /* first frame (or after a stall): flat depth once, no generated frame */
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture = g_fg.depth;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    rp.depthAttachment.clearDepth = 0.5;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    g_fg.cur = ni;
    g_fg.have_prev = 1;
    return 0;
  }
  if (!fgl_gen) {   /* madeira-bcd: frame generation, live control: the history moves on, nothing is generated */
    g_fg.cur = ni;
    g_fg.frames++;
    return 0;
  }

  id<CAMetalDrawable> extra = nil;
  if (@available(iOS 26.0, macOS 26.0, *)) {
    id<MTLFXFrameInterpolator> fi = (id<MTLFXFrameInterpolator>)g_fg.interp;
    float mvs = madeira_fg_envf("MADEIRA_FRAMEGEN_MVSCALE", 1.0f);
    fi.colorTexture = g_fg.hist[ni];
    fi.prevColorTexture = g_fg.hist[g_fg.cur];
    fi.depthTexture = g_fg.depth;
    fi.motionTexture = g_fg.motion;
    fi.outputTexture = g_fg.out;
    fi.motionVectorScaleX = mvs;
    fi.motionVectorScaleY = mvs;
    fi.deltaTime = (float)g_fg.dt;
    fi.nearPlane = 0.1f;
    fi.farPlane = 1000.0f;
    fi.fieldOfView = 60.0f;
    fi.aspectRatio = (float)g_fg.w / (float)g_fg.h;
    fi.jitterOffsetX = 0; fi.jitterOffsetY = 0;
    fi.shouldResetHistory = g_fg.generated == 0 || g_fgl.reset_history;   /* madeira-bcd: frame generation, live control: after another size's set */
    g_fgl.reset_history = 0;
    [fi encodeToCommandBuffer:cb];
    extra = madeira_fgl_measuring() ? nil : [(CAMetalLayer *)drawable.layer nextDrawable];   /* madeira-bcd: frame generation, live control: measure only */
  }
  g_fg.cur = ni;
  g_fg.frames++;
  if (!extra || (!madeira_pfx_proxy((id)drawable) &&   /* madeira-bcd: present-fx: a generated frame is enlarged into its drawable */
                 (extra.texture.width != g_fg.w || extra.texture.height != g_fg.h))) {
    if (madeira_fgl_measuring()) g_fgl.measured++; else g_fg.no_drawable++;   /* madeira-bcd: frame generation, live control */
    return 0;   /* the caller presents the real frame as usual */
  }
  if (madeira_pfx_proxy((id)drawable)) {   /* madeira-bcd: present-fx: enlarged like the game's own frames */
    if (!madeira_pfx_emit(cb, g_fg.out, extra.texture, ((MadeiraPFXDrawable *)drawable)->_entry)) {
      g_fg.no_drawable++;
      return 0;
    }
  } else {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:g_fg.out toTexture:extra.texture];
    [blit endEncoding];
  }
  if (madeira_pfx_proxy((id)drawable)) {   /* madeira-bcd: present-fx: the real frame follows from a buffer of its own (madeira_pfx_finish_pair) */
    madeira_fgl_track(extra);
    [cb presentDrawable:extra];
    g_pfx_tls.pair_half = g_fg.dt * 0.5;
  } else {
  madeira_fgl_track(extra); madeira_fgl_track(drawable);   /* madeira-bcd: frame generation, live control: both are on their way to the screen */
  [cb presentDrawable:extra];
  [cb presentDrawable:drawable atTime:CACurrentMediaTime() + g_fg.dt * 0.5];
  }
  g_fg.generated++;
  madeira_made_note(1);   /* madeira-bcd frames made: MetalFX's interpolated frame, shown */
  if (g_fg.generated == 1 || (g_fg.generated % 600) == 0)
    dprintf(STDERR_FILENO, "[framegen] %llu generated / %llu frames (no drawable %llu), game frame %.1f ms\n",
            g_fg.generated, g_fg.frames, g_fg.no_drawable, g_fg.dt * 1000.0);
  return 1;
}
/* madeira-bcd: frame generation, live control: the GPU guard, the count of frames in flight and the report around
 * the present function above. Called with the frame generation lock held, like that function was. */
static void madeira_fgl_report(uint64_t now) {
  double secs;
  unsigned long long gen;
  int pct = madeira_fgl_guard_percent();
  g_fgl.stat_frames++;
  if (!g_fgl.stat_abs) { g_fgl.stat_abs = now; g_fgl.stat_gen0 = g_fg.generated; g_fgl.stat_frames = 0; return; }
  secs = (double)madeira_fgl_ns(now - g_fgl.stat_abs) / 1e9;
  if (secs < 1.0) return;
  gen = g_fg.generated - g_fgl.stat_gen0;
  g_fgl_pub.width = (int)g_fg.w; g_fgl_pub.height = (int)g_fg.h;
  g_fgl_pub.game_fps = g_fgl.stat_frames / secs;
  g_fgl_pub.generated_fps = gen / secs;
  g_fgl_pub.gpu_busy = pct > 0 ? g_fgl.guard.busy : -1.0;
  g_fgl_pub.state = g_fg.dead ? 4 : g_fgl.guard.paused ? 3 : madeira_fgl_measuring() ? 5 : gen ? 2 : 1;
  if (madeira_fgl_verbose() && (++g_fgl.stat_lines % 2) == 0) {
    dprintf(STDERR_FILENO, "[framegen] madeira-bcd %.1f s: game %.1f fps (frame %.1f ms), generated %.1f/s, skipped: screen too slow %llu, "
            "drawables busy %llu, GPU full %llu, measured only %llu | GPU busy %d%% (guard %d%%%s) | %lux%lu | in flight %d%s\n",
            secs, g_fgl.stat_frames / secs, g_fg.dt * 1000.0, gen / secs, g_fgl.skip_rate, g_fgl.skip_flight, g_fgl.skip_guard,
            g_fgl.measured, pct > 0 ? (int)(g_fgl.guard.busy * 100.0 + 0.5) : -1, pct, g_fgl.guard.paused ? ", PAUSED" : "",
            (unsigned long)g_fg.w, (unsigned long)g_fg.h, atomic_load_explicit(&g_fgl_inflight, memory_order_relaxed),
            g_fgl.leak_resets ? " (the count was started again)" : "");
    g_fgl.skip_rate = g_fgl.skip_flight = g_fgl.skip_guard = g_fgl.measured = g_fgl.leak_resets = 0;
  }
  g_fgl.stat_abs = now; g_fgl.stat_gen0 = g_fg.generated; g_fgl.stat_frames = 0;
}

static int madeira_fgl_guard_paused(uint64_t now) {
  int pct = madeira_fgl_guard_percent(), was = g_fgl.guard.paused, paused;
  if (pct > 0) atomic_fetch_or_explicit(&g_madeira_gpu_meter, 2, memory_order_relaxed);   /* the meter runs for the guard */
  else if (!was && !g_fgl.guard.started) return 0;
  else atomic_fetch_and_explicit(&g_madeira_gpu_meter, ~2, memory_order_relaxed);
  paused = madeira_fgl_guard_step(&g_fgl.guard, pct, madeira_fgl_ns(now),
                                  atomic_load_explicit(&g_fgl_busy_ns, memory_order_relaxed), g_fg.generated);
  if (paused != was) {
    if (paused)
      dprintf(STDERR_FILENO, "[framegen] madeira-bcd GPU guard: the GPU was busy %d%% of the time for 3 s (limit %d%%) -- generation "
                             "paused for at least %.0f s, the game's frames present as usual (pause %llu)\n",
              (int)(g_fgl.guard.busy_at_pause * 100.0 + 0.5), pct, g_fgl.guard.hold_ns / 1e9, g_fgl.guard.pauses);
    else
      dprintf(STDERR_FILENO, "[framegen] madeira-bcd GPU guard: the GPU has room again (busy %d%%, generation took about %d points) -- "
                             "generation resumes\n", (int)(g_fgl.guard.busy * 100.0 + 0.5), (int)(g_fgl.guard.cost * 100.0 + 0.5));
    g_fg.have_prev = 0;
  }
  return paused;
}

static int madeira_fg_present_inner(id<MTLCommandBuffer> cb, id<CAMetalDrawable> drawable) {
  uint64_t now = mach_absolute_time();
  int r = 0;
  atomic_store_explicit(&g_fgl_ran, 1, memory_order_relaxed);
  if (atomic_exchange_explicit(&g_fgl_revive, 0, memory_order_relaxed)) g_fg.dead = 0;
  madeira_fgl_spare_expire(now);
  if (madeira_fgl_guard_paused(now)) {
    g_fgl.skip_guard++;
  } else if (!madeira_pfx_proxy((id)drawable) &&   /* madeira-bcd: present-fx: a stand-in's picture can always be read */
             atomic_load_explicit(&g_fgl_want, memory_order_relaxed) == 1 && ((CAMetalLayer *)drawable.layer).framebufferOnly) {
    /* switched on from the menu on a layer whose drawables cannot be read: ask for readable ones (on the main
     * thread, where layer properties are set) and let this frame through */
    if (!(g_fgl.fbo_asked++ % 120)) {
      CAMetalLayer *layer = (CAMetalLayer *)drawable.layer;
      dispatch_async(dispatch_get_main_queue(), ^{ layer.framebufferOnly = NO; });
    }
  } else {
    r = madeira_fg_present_inner0(cb, drawable);
  }
  if (madeira_pfx_proxy((id)drawable)) {   /* madeira-bcd: present-fx: the real frame of a generated pair; a frame let through is counted when it gets its drawable */
    if (r) madeira_pfx_finish_pair(cb, (MadeiraPFXDrawable *)drawable);
  } else
  if (!r) madeira_fgl_track((id<MTLDrawable>)drawable);
  madeira_fgl_report(now);
  return r;
}

/* One layer at a time: the largest one presenting. Every Wine process presents
 * through this call, so a launcher's or a browser helper's windows alternated
 * with the game's on the one shared state, from several threads, and rebuilt
 * the interpolator nearly every frame; a helper killed with its process inside
 * that rebuild left an encoder open and Metal aborted the app. Other layers
 * present as usual; a layer that has not presented for 2 s gives the binding
 * up. MADEIRA_FRAMEGEN_ONE_LAYER=0 follows every layer again (the lock stays). */
static void *g_fg_layer;                 /* compared, never dereferenced */
static uint64_t g_fg_layer_abs, g_fg_layer_area;
static pthread_mutex_t g_fg_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_fg_one_layer = -1;
static unsigned long long g_fg_busy;

static int madeira_fg_other_layer(void *layer, uint64_t area, uint64_t now) {
  static mach_timebase_info_data_t tb;
  void *bound = __atomic_load_n(&g_fg_layer, __ATOMIC_ACQUIRE);
  uint64_t seen = __atomic_load_n(&g_fg_layer_abs, __ATOMIC_RELAXED);
  if (!bound || layer == bound) return 0;
  if (!tb.denom) mach_timebase_info(&tb);
  if (now > seen && (now - seen) * tb.numer / tb.denom > 2000000000ull) return 0;
  return area <= __atomic_load_n(&g_fg_layer_area, __ATOMIC_RELAXED);
}

static int madeira_fg_present(id<MTLCommandBuffer> cb, id<CAMetalDrawable> drawable) {
  void *layer = (void *)drawable.layer;
  id<MTLTexture> t = drawable.texture;
  uint64_t area = t ? (uint64_t)t.width * t.height : 0, now = mach_absolute_time();
  int r;
  if (g_fg_one_layer < 0) {
    const char *e = getenv("MADEIRA_FRAMEGEN_ONE_LAYER");
    g_fg_one_layer = !(e && *e == '0');
  }
  if (g_fg_one_layer && madeira_fg_other_layer(layer, area, now)) return 0;
  /* Never wait: a thread killed with its process can leave the lock held. */
  if (pthread_mutex_trylock(&g_fg_mu)) {
    if (!(g_fg_busy++ % 600))
      dprintf(STDERR_FILENO, "[framegen] busy on another thread: this frame presents as usual (%llu)\n", g_fg_busy);
    return 0;
  }
  if (g_fg_one_layer) {
    if (madeira_fg_other_layer(layer, area, now)) {
      pthread_mutex_unlock(&g_fg_mu);
      return 0;
    }
    if (layer != g_fg_layer) {
      if (g_fg_layer)
        dprintf(STDERR_FILENO, "[framegen] follows layer %p (%llu px) instead of %p (%llu px)\n", layer,
                (unsigned long long)area, g_fg_layer, (unsigned long long)g_fg_layer_area);
      g_fg.have_prev = 0;
      __atomic_store_n(&g_fg_layer, layer, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_fg_layer_abs, now, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fg_layer_area, area, __ATOMIC_RELAXED);
  }
  @autoreleasepool { r = madeira_fg_present_inner(cb, drawable); }
  pthread_mutex_unlock(&g_fg_mu);
  return r;
}

/* madeira-bcd: frame generation, live control: switched off while the game runs, the interpolator, the history
 * and the spare are given back once, by a presenting thread, without waiting for the lock. */
static void madeira_fgl_idle(void) {
  if (!atomic_load_explicit(&g_fgl_ran, memory_order_relaxed) || madeira_fg_enabled()) return;
  if (pthread_mutex_trylock(&g_fg_mu)) return;
  if (atomic_exchange_explicit(&g_fgl_ran, 0, memory_order_relaxed)) {
    madeira_fg_release();
    madeira_fgl_spare_release();
    g_fg.last_abs = 0; g_fg.dt = 0;
    memset(&g_fgl.guard, 0, sizeof g_fgl.guard);
    g_fgl.stat_abs = 0;
    g_fgl_pub.state = 0; g_fgl_pub.generated_fps = 0;
    atomic_fetch_and_explicit(&g_madeira_gpu_meter, ~2, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fgl_track_gen, 1, memory_order_relaxed);
    atomic_store_explicit(&g_fgl_inflight, 0, memory_order_relaxed);
    dprintf(STDERR_FILENO, "[framegen] off: the interpolator and its pictures are released\n");
  }
  pthread_mutex_unlock(&g_fg_mu);
}

/* madeira-bcd: vt-interp (tools/patch-winemetal-vt-interp.py): what present-fx's code below asks the VideoToolbox experiment */
struct madeira_pfx_layer;
static int madeira_vti_want(void);
static int madeira_vti_poll(struct madeira_pfx_layer *e);
static int madeira_vti_take(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px);
/* madeira-bcd: present-fx: the layers, their pictures, the scaler and the presents. */
/* pfx-pure-begin: plain C (tests/host/check-present-fx.py compiles these on the host) */
/* The size a picture of w x h is enlarged to. mode 1: by milli / 1000 (1.1 to 2; even sizes, as bcd.cfg's
 * metalfx-upscale makes them). mode 2, "to the screen": by the smaller of screen / picture in both directions, at
 * most 2, and not at all under 1.1 (a game that already draws about as large as the screen is left alone). The
 * screen's long side goes with the picture's long side. Nothing over 8192. Anything else: w x h itself. */
static void madeira_pfx_target(int mode, int milli, unsigned screen_long, unsigned screen_short, unsigned w, unsigned h,
                               unsigned *ow, unsigned *oh) {
  double f;
  unsigned uw, uh;
  *ow = w; *oh = h;
  if (!w || !h) return;
  if (mode == 1) {
    f = milli / 1000.0;
  } else if (mode == 2 && screen_long && screen_short) {
    double sw = w >= h ? screen_long : screen_short, sh = w >= h ? screen_short : screen_long;
    double fx = sw / (double)w, fy = sh / (double)h;
    f = fx < fy ? fx : fy;
  } else {
    return;
  }
  if (f > 2.0) f = 2.0;
  if (!(f >= 1.1)) return;
  uw = ((unsigned)(w * f + 0.5)) & ~1u;
  uh = ((unsigned)(h * f + 0.5)) & ~1u;
  if (uw > 8192 || uh > 8192 || uw <= w || uh <= h) return;
  *ow = uw; *oh = uh;
}
/* MADEIRA_PFX_UPSCALE: "" or "off" = none, "fit" = to the screen, a number from 1.1 to 2 = that factor.
 * Returns the mode (0, 1, 2); *milli is the factor times 1000 for mode 1. */
static int madeira_pfx_parse(const char *text, int *milli) {
  double f;
  *milli = 0;
  if (!text || !*text) return 0;
  if (!strcmp(text, "fit")) return 2;
  f = atof(text);
  if (!(f >= 1.1)) return 0;
  if (f > 2.0) f = 2.0;
  *milli = (int)(f * 1000.0 + 0.5);
  return 1;
}
/* pfx-pure-end */

static _Atomic int g_pfx_up_mode = -1;        /* 0 none, 1 a factor, 2 to the screen; -1 until MADEIRA_PFX_UPSCALE is read */
static _Atomic int g_pfx_up_milli, g_pfx_screen_long, g_pfx_screen_short;
static _Atomic int g_pfx_broken;              /* gave up for this session: every layer presents as without present-fx */
static _Atomic int g_pfx_force;               /* something else needs the game-size picture (another frame generator) */
static _Atomic int g_pfx_strikes, g_pfx_token_next;
static _Atomic unsigned long long g_pfx_frames, g_pfx_scaled, g_pfx_copied, g_pfx_bilinear, g_pfx_dropped;
static pthread_mutex_t g_pfx_mu = PTHREAD_MUTEX_INITIALIZER;   /* the pictures, scalers and pipelines below; never waited on for long */
static char g_pfx_key;

#define MADEIRA_PFX_LAYERS 8
#define MADEIRA_PFX_PICTURES 3
struct madeira_pfx_layer {
  _Atomic(void *) key;                        /* the CAMetalLayer; compared, never dereferenced */
  id weak;                                    /* the same layer, through objc_storeWeak */
  _Atomic unsigned vw, vh;                    /* the drawable size the game's side asked for */
  _Atomic unsigned rw, rh;                    /* the size the real layer was last given */
  _Atomic int kind;                           /* how the last frame got into its drawable: 0 copy, 1 MetalFX, 2 bilinear */
  _Atomic int v_busy[MADEIRA_PFX_PICTURES];   /* 0 = free, else the mark of the stand-in that holds it */
  /* under g_pfx_mu: */
  id<MTLTexture> v[MADEIRA_PFX_PICTURES];
  unsigned v_w, v_h;
  MTLPixelFormat v_fmt;
  id scaler;                                  /* id<MTLFXSpatialScaler> */
  id<MTLTexture> up;
  unsigned s_iw, s_ih, s_ow, s_oh, s_failed;
  MTLPixelFormat s_ifmt, s_ofmt;
};
static struct madeira_pfx_layer g_pfx_layers[MADEIRA_PFX_LAYERS];

/* madeira-bcd: postfx (tools/patch-winemetal-postfx.py): weak hooks into app's Metal Post-FX engine (inert when off) */
static _Atomic int g_postfx_env = -1;
static int madeira_postfx_env_on(void) {
  int v = atomic_load_explicit(&g_postfx_env, memory_order_relaxed);
  if (v < 0) {
    const char *e = getenv("MADEIRA_POSTFX");
    int next = (e && e[0] == '1' && !e[1]) ? 1 : 0;
    atomic_compare_exchange_strong(&g_postfx_env, &v, next);
    v = next;
  }
  return v;
}
static int madeira_postfx_active(void) {
  extern int bcd_postfx_is_active(void) __attribute__((weak_import));
  return bcd_postfx_is_active && bcd_postfx_is_active();
}
static int madeira_postfx_apply(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst) {
  extern int bcd_postfx_encode(void *cb_ptr, void *src_ptr, void *dst_ptr, int flip_y) __attribute__((weak_import));
  if (!bcd_postfx_encode || !madeira_postfx_active()) return 0;
  return bcd_postfx_encode((__bridge void *)cb, (__bridge void *)src, (__bridge void *)dst, 0);
}
static int madeira_pfx_on(void) {
  return (madeira_fgl_mode() || madeira_postfx_env_on()) && !wmtr_enabled() && !atomic_load_explicit(&g_pfx_broken, memory_order_relaxed);
}
static void madeira_pfx_up_init(void) {
  int expect = -1, milli = 0, mode;
  if (atomic_load_explicit(&g_pfx_up_mode, memory_order_relaxed) >= 0) return;
  mode = madeira_pfx_parse(getenv("MADEIRA_PFX_UPSCALE"), &milli);
  if (mode == 1) atomic_store_explicit(&g_pfx_up_milli, milli, memory_order_relaxed);
  if (atomic_compare_exchange_strong(&g_pfx_up_mode, &expect, mode))   /* a choice the menu made first stays */
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd on (MADEIRA_PRESENT_FX): upscaling %s%s (MADEIRA_PFX_UPSCALE), screen %dx%d\n",
            mode == 2 ? "to the screen" : mode == 1 ? "by a factor of " : "off", mode == 1 ? getenv("MADEIRA_PFX_UPSCALE") : "",
            atomic_load_explicit(&g_pfx_screen_long, memory_order_relaxed), atomic_load_explicit(&g_pfx_screen_short, memory_order_relaxed));
}

/* The app, when a session has ended (BCDPresentFXLive.sessionEnded; no present runs then): the next session reads its own
 * MADEIRA_PFX_UPSCALE and tries present-fx again if this one gave up. One session per app run, the default: nothing reads them later. */
void madeira_pfx_session_reset(void) {
  atomic_store_explicit(&g_pfx_up_mode, -1, memory_order_relaxed);
  atomic_store_explicit(&g_pfx_broken, 0, memory_order_relaxed);
  atomic_store_explicit(&g_postfx_env, -1, memory_order_relaxed);   /* madeira-bcd: postfx */
}

/* The app: the screen's size in pixels (either order). Stored only; read by the "to the screen" rule. */
void madeira_pfx_set_screen(int a, int b) {
  atomic_store_explicit(&g_pfx_screen_long, a > b ? a : b, memory_order_relaxed);
  atomic_store_explicit(&g_pfx_screen_short, a > b ? b : a, memory_order_relaxed);
}
/* The app's upscaling choice, at any time: mode 0 none, 1 a factor (milli = factor * 1000, 1100 to 2000), 2 to the
 * screen. The next frame of each layer follows it. Stored only (it does nothing in a session without present-fx). */
void madeira_pfx_set_upscale(int mode, int milli) {
  if (mode == 1) {
    if (milli < 1100) mode = 0;
    else atomic_store_explicit(&g_pfx_up_milli, milli > 2000 ? 2000 : milli, memory_order_relaxed);
  } else if (mode != 2) {
    mode = 0;
  }
  if (atomic_exchange_explicit(&g_pfx_up_mode, mode, memory_order_relaxed) != mode || mode == 1)
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd upscaling from the app: %s (factor %.3f)\n",
            mode == 2 ? "to the screen" : mode == 1 ? "a factor" : "off", mode == 1 ? atomic_load_explicit(&g_pfx_up_milli, memory_order_relaxed) / 1000.0 : 1.0);
}
/* For the menu: the largest layer's sizes (what the game draws, what is shown) and how the last frame got there
 * (0 a copy, 1 MetalFX, 2 bilinear). Returns the mode in force (0, 1, 2), or -1 before any layer was set up. */
int madeira_pfx_status(int *game_w, int *game_h, int *shown_w, int *shown_h, int *kind) {
  struct madeira_pfx_layer *best = NULL;
  int i, mode = atomic_load_explicit(&g_pfx_up_mode, memory_order_relaxed);
  for (i = 0; i < MADEIRA_PFX_LAYERS; i++) {
    struct madeira_pfx_layer *e = &g_pfx_layers[i];
    if (atomic_load_explicit(&e->key, memory_order_relaxed) &&
        (!best || (uint64_t)e->vw * e->vh > (uint64_t)best->vw * best->vh))
      best = e;
  }
  if (game_w) *game_w = best ? (int)best->vw : 0;
  if (game_h) *game_h = best ? (int)best->vh : 0;
  if (shown_w) *shown_w = best ? (int)best->rw : 0;
  if (shown_h) *shown_h = best ? (int)best->rh : 0;
  if (kind) *kind = best ? atomic_load_explicit(&best->kind, memory_order_relaxed) : 0;
  return best ? (mode < 0 ? 0 : mode) : -1;
}

static struct madeira_pfx_layer *madeira_pfx_entry(CAMetalLayer *layer, int create) {
  int i;
  for (i = 0; i < MADEIRA_PFX_LAYERS; i++)
    if (atomic_load_explicit(&g_pfx_layers[i].key, memory_order_acquire) == (void *)layer) return &g_pfx_layers[i];
  if (!create) return NULL;
  for (i = 0; i < MADEIRA_PFX_LAYERS; i++) {
    void *expect = NULL;
    if (atomic_compare_exchange_strong(&g_pfx_layers[i].key, &expect, (void *)layer) || expect == (void *)layer)
      return &g_pfx_layers[i];
  }
  return NULL;   /* more layers than slots: this one presents as without present-fx */
}
static void madeira_pfx_want_size(struct madeira_pfx_layer *e, unsigned *ow, unsigned *oh) {
  int mode = atomic_load_explicit(&g_pfx_up_mode, memory_order_relaxed);
  madeira_pfx_target(mode < 0 ? 0 : mode, atomic_load_explicit(&g_pfx_up_milli, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_pfx_screen_long, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_pfx_screen_short, memory_order_relaxed),
                     atomic_load_explicit(&e->vw, memory_order_relaxed), atomic_load_explicit(&e->vh, memory_order_relaxed), ow, oh);
}
/* MetalLayer_setProps, on the main thread: the size the real layer gets for the size the game's side asked for. */
static CGSize madeira_pfx_layer_size(CAMetalLayer *layer, double w, double h) {
  struct madeira_pfx_layer *e;
  unsigned ow, oh;
  if (!madeira_pfx_on() || !layer || !(w >= 1.0) || !(h >= 1.0) || w > 16384.0 || h > 16384.0) return CGSizeMake(w, h);
  e = madeira_pfx_entry(layer, 1);
  if (!e) return CGSizeMake(w, h);
  madeira_pfx_up_init();
  objc_storeWeak(&e->weak, layer);
  atomic_store_explicit(&e->vw, (unsigned)w, memory_order_relaxed);
  atomic_store_explicit(&e->vh, (unsigned)h, memory_order_relaxed);
  madeira_pfx_want_size(e, &ow, &oh);
  if (ow != atomic_load_explicit(&e->rw, memory_order_relaxed) || oh != atomic_load_explicit(&e->rh, memory_order_relaxed))
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd layer %p: the game draws %ux%u, the screen gets %ux%u\n", (void *)layer,
            (unsigned)w, (unsigned)h, ow, oh);
  atomic_store_explicit(&e->rw, ow, memory_order_relaxed);
  atomic_store_explicit(&e->rh, oh, memory_order_relaxed);
  return CGSizeMake(ow, oh);
}
/* MetalLayer_getProps: the game's side reads back the size it asked for, not the enlarged one. */
static void madeira_pfx_virtual_size(CAMetalLayer *layer, double *w, double *h) {
  struct madeira_pfx_layer *e;
  unsigned vw, vh;
  if (!madeira_pfx_on()) return;
  e = madeira_pfx_entry(layer, 0);
  if (!e) return;
  vw = atomic_load_explicit(&e->vw, memory_order_relaxed);
  vh = atomic_load_explicit(&e->vh, memory_order_relaxed);
  if (vw && vh) { *w = vw; *h = vh; }
}

static void madeira_pfx_slot_free(MadeiraPFXDrawable *px) {
  int token = px->_token;
  if (px->_entry && px->_slot >= 0 && token)
    atomic_compare_exchange_strong(&px->_entry->v_busy[px->_slot], &token, 0);
  px->_token = 0;
}
/* A short, bounded wait for the lock: a thread killed with its process can leave it held. */
static int madeira_pfx_lock(void) {
  int i;
  for (i = 0; i < 40; i++) {
    if (!pthread_mutex_trylock(&g_pfx_mu)) { atomic_store_explicit(&g_pfx_strikes, 0, memory_order_relaxed); return 1; }
    usleep(500);
  }
  if (atomic_fetch_add_explicit(&g_pfx_strikes, 1, memory_order_relaxed) + 1 >= 20 &&
      !atomic_exchange_explicit(&g_pfx_broken, 1, memory_order_relaxed)) {
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd its lock was not free 20 frames in a row: present-fx is off for the rest of this "
                           "session and every layer goes back to the size the game asked for\n");
    for (i = 0; i < MADEIRA_PFX_LAYERS; i++) {
      struct madeira_pfx_layer *e = &g_pfx_layers[i];
      unsigned vw = atomic_load_explicit(&e->vw, memory_order_relaxed), vh = atomic_load_explicit(&e->vh, memory_order_relaxed);
      @autoreleasepool {
        CAMetalLayer *layer = atomic_load_explicit(&e->key, memory_order_relaxed) ? objc_loadWeak(&e->weak) : nil;
        if (layer && vw && vh) dispatch_async(dispatch_get_main_queue(), ^{ layer.drawableSize = CGSizeMake(vw, vh); });
      }
    }
  }
  return 0;
}
static id<MTLTexture> madeira_pfx_texture(id<MTLDevice> dev, MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  d.usage = usage;
  d.storageMode = MTLStorageModePrivate;
  return [dev newTextureWithDescriptor:d];
}

/* MetalLayer_nextDrawable. 1 = *out is a stand-in for the game's side; 0 = nothing to do for this layer now, take the
 * layer's own drawable as without present-fx; -1 = no picture could be had while the layer is enlarged: no drawable
 * this time (the game's side drops the frame, as it does in the uncapped mode's skips). */
static int madeira_pfx_next(CAMetalLayer *layer, id *out) {
  struct madeira_pfx_layer *e = madeira_pfx_entry(layer, 0);
  unsigned vw, vh, ow, oh;
  int slot = -1, token = 0, i, enlarged;
  id<MTLTexture> tex = nil;
  MTLPixelFormat fmt;
  MadeiraPFXDrawable *px;
  if (!e) return 0;
  vw = atomic_load_explicit(&e->vw, memory_order_relaxed);
  vh = atomic_load_explicit(&e->vh, memory_order_relaxed);
  if (!vw || !vh) return 0;
  int vti_busy = madeira_vti_want() ? madeira_vti_poll(e) : 0;   /* madeira-bcd: vt-interp: 1 = its worker still presents frames of this session */
  madeira_pfx_up_init();
  madeira_pfx_want_size(e, &ow, &oh);
  if (ow != atomic_load_explicit(&e->rw, memory_order_relaxed) || oh != atomic_load_explicit(&e->rh, memory_order_relaxed)) {
    /* the choice changed while the game runs: the real layer follows, on the main thread */
    atomic_store_explicit(&e->rw, ow, memory_order_relaxed);
    atomic_store_explicit(&e->rh, oh, memory_order_relaxed);
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd layer %p: the game draws %ux%u, the screen now gets %ux%u\n", (void *)layer, vw, vh, ow, oh);
    dispatch_async(dispatch_get_main_queue(), ^{ layer.drawableSize = CGSizeMake(ow, oh); });
  }
  {
    CGSize now = layer.drawableSize;
    enlarged = (unsigned)now.width != vw || (unsigned)now.height != vh;   /* also for a frame or two after "off" */
  }
  if (!madeira_fgl_mode() && !madeira_postfx_active()) return 0;   /* madeira-bcd: postfx: keep native drawable when present-fx and post-fx are off */
  if (!enlarged && ow == vw && oh == vh && !madeira_fg_enabled() && !atomic_load_explicit(&g_pfx_force, memory_order_relaxed) && !madeira_postfx_active())   /* madeira-bcd: postfx */
    return 0;
  /* madeira-bcd: vt-interp: the worker may hold the lock for a moment (it enlarges its frames too): wait for it, and never take a real
   * drawable beside the worker's */
  if (pthread_mutex_trylock(&g_pfx_mu) && !(vti_busy && madeira_pfx_lock())) return (enlarged || vti_busy) ? -1 : 0;
  fmt = layer.pixelFormat;
  if (e->v_w != vw || e->v_h != vh || e->v_fmt != fmt) {
    for (i = 0; i < MADEIRA_PFX_PICTURES; i++) { [e->v[i] release]; e->v[i] = nil; }   /* a stand-in still out keeps its own reference */
    e->v_w = vw; e->v_h = vh; e->v_fmt = fmt;
  }
  for (i = 0; i < MADEIRA_PFX_PICTURES && slot < 0; i++)
    if (!atomic_load_explicit(&e->v_busy[i], memory_order_relaxed)) slot = i;
  if (slot >= 0) {
    if (!e->v[slot] && layer.device)
      e->v[slot] = madeira_pfx_texture(layer.device, fmt, vw, vh, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    tex = [e->v[slot] retain];
    if (tex) {
      token = atomic_fetch_add_explicit(&g_pfx_token_next, 1, memory_order_relaxed) + 1;
      if (!token) token = atomic_fetch_add_explicit(&g_pfx_token_next, 1, memory_order_relaxed) + 1;
      atomic_store_explicit(&e->v_busy[slot], token, memory_order_relaxed);
    }
  }
  pthread_mutex_unlock(&g_pfx_mu);
  if (!tex) return (enlarged || vti_busy) ? -1 : 0;   /* madeira-bcd: vt-interp */
  px = [[[MadeiraPFXDrawable alloc] init] autorelease];
  px->_texture = tex;
  px->_layer = layer;
  px->_entry = e;
  px->_slot = slot;
  px->_token = token;
  if (!g_pfx_class) g_pfx_class = object_getClass(px);
  *out = px;
  return 1;
}

static const char *g_pfx_msl =
  "#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "struct PfxOut { float4 pos [[position]]; float2 uv; };\n"
  "vertex PfxOut pfx_vs(uint vid [[vertex_id]]) {\n"
  "  PfxOut o; float2 p = float2((vid << 1) & 2, vid & 2);\n"
  "  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); o.uv = p; return o;\n"
  "}\n"
  "fragment float4 pfx_fs(PfxOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
  "  constexpr sampler s(coord::normalized, filter::linear, address::clamp_to_edge);\n"
  "  return t.sample(s, in.uv);\n"
  "}\n";
static struct { id<MTLRenderPipelineState> pso[2]; MTLPixelFormat fmt[2]; id<MTLLibrary> lib; int dead, next; } g_pfx_bil;
/* The plain bilinear pass for a pair of sizes MetalFX cannot do (called with g_pfx_mu held). */
static id<MTLRenderPipelineState> madeira_pfx_bilinear(id<MTLDevice> dev, MTLPixelFormat fmt) {
  NSError *err = nil;
  MTLRenderPipelineDescriptor *d;
  id<MTLFunction> vs, fs;
  id<MTLRenderPipelineState> pso;
  int i;
  for (i = 0; i < 2; i++)
    if (g_pfx_bil.pso[i] && g_pfx_bil.fmt[i] == fmt) return g_pfx_bil.pso[i];
  if (g_pfx_bil.dead) return nil;
  if (!g_pfx_bil.lib) {
    g_pfx_bil.lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:g_pfx_msl] options:nil error:&err];
    if (!g_pfx_bil.lib) {
      dprintf(STDERR_FILENO, "[present-fx] madeira-bcd the bilinear pass did not compile: %s\n", err ? err.description.UTF8String : "?");
      g_pfx_bil.dead = 1;
      return nil;
    }
  }
  vs = [g_pfx_bil.lib newFunctionWithName:@"pfx_vs"];
  fs = [g_pfx_bil.lib newFunctionWithName:@"pfx_fs"];
  d = [[MTLRenderPipelineDescriptor alloc] init];
  d.vertexFunction = vs;
  d.fragmentFunction = fs;
  d.colorAttachments[0].pixelFormat = fmt;
  pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
  [d release]; [vs release]; [fs release];
  if (!pso) {
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd no bilinear pipeline for format %lu: %s\n", (unsigned long)fmt,
            err ? err.description.UTF8String : "?");
    return nil;
  }
  i = g_pfx_bil.next++ & 1;
  [g_pfx_bil.pso[i] release];
  g_pfx_bil.pso[i] = pso;
  g_pfx_bil.fmt[i] = fmt;
  return pso;
}
/* MetalFX's spatial scaler for this layer's pair of sizes, or nil (called with g_pfx_mu held). */
static id madeira_pfx_scaler(struct madeira_pfx_layer *e, id<MTLDevice> dev, id<MTLTexture> src, id<MTLTexture> dst) {
  unsigned iw = (unsigned)src.width, ih = (unsigned)src.height, ow = (unsigned)dst.width, oh = (unsigned)dst.height;
  MTLFXSpatialScalerDescriptor *desc;
  id<MTLFXSpatialScaler> s;
  if (e->s_iw == iw && e->s_ih == ih && e->s_ow == ow && e->s_oh == oh && e->s_ifmt == src.pixelFormat && e->s_ofmt == dst.pixelFormat)
    return e->s_failed ? nil : e->scaler;
  [e->scaler release]; e->scaler = nil;
  [e->up release]; e->up = nil;
  e->s_iw = iw; e->s_ih = ih; e->s_ow = ow; e->s_oh = oh; e->s_ifmt = src.pixelFormat; e->s_ofmt = dst.pixelFormat;
  e->s_failed = 1;
  if (![MTLFXSpatialScalerDescriptor supportsDevice:dev]) {
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd this GPU has no MetalFX spatial scaler: %ux%u -> %ux%u with a bilinear pass\n", iw, ih, ow, oh);
    return nil;
  }
  desc = [[MTLFXSpatialScalerDescriptor alloc] init];
  desc.colorTextureFormat = src.pixelFormat;
  desc.outputTextureFormat = dst.pixelFormat;
  desc.inputWidth = iw; desc.inputHeight = ih;
  desc.outputWidth = ow; desc.outputHeight = oh;
  s = [desc newSpatialScalerWithDevice:dev];
  [desc release];
  if (s) e->up = madeira_pfx_texture(dev, dst.pixelFormat, ow, oh, s.outputTextureUsage | MTLTextureUsageShaderRead);
  if (!s || !e->up) {
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd no MetalFX scaler for %ux%u (format %lu) -> %ux%u (format %lu): a bilinear pass instead\n",
            iw, ih, (unsigned long)src.pixelFormat, ow, oh, (unsigned long)dst.pixelFormat);
    [s release];
    [e->up release]; e->up = nil;
    return nil;
  }
  e->scaler = s;
  e->s_failed = 0;
  dprintf(STDERR_FILENO, "[present-fx] madeira-bcd MetalFX spatial scaler ready: %ux%u -> %ux%u (format %lu)\n", iw, ih, ow, oh,
          (unsigned long)dst.pixelFormat);
  return s;
}
/* src (the game's picture, or a generated one of the same size and format) into a drawable's texture: a copy when the
 * sizes and formats match, MetalFX's spatial scaler when the drawable has the size the layer was asked to have and is
 * larger, a bilinear pass otherwise. 1 = encoded, 0 = not (nothing may be presented then). */
static int madeira_pfx_emit(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, struct madeira_pfx_layer *e) {
  NSUInteger iw, ih, ow, oh;
  int kind = 0;
  if (!cb || !src || !dst) return 0;
  iw = src.width; ih = src.height; ow = dst.width; oh = dst.height;
  if (iw == ow && ih == oh && src.pixelFormat == dst.pixelFormat) {
    if (madeira_postfx_apply(cb, src, dst)) {   /* madeira-bcd: postfx */
      atomic_fetch_add_explicit(&g_pfx_copied, 1, memory_order_relaxed);
      if (e) atomic_store_explicit(&e->kind, 0, memory_order_relaxed);
      return 1;
    }
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:src toTexture:dst];
    [blit endEncoding];
    atomic_fetch_add_explicit(&g_pfx_copied, 1, memory_order_relaxed);
    if (e) atomic_store_explicit(&e->kind, 0, memory_order_relaxed);
    return 1;
  }
  if (!madeira_pfx_lock()) return 0;
  {
    id<MTLDevice> dev = src.device;
    id<MTLFXSpatialScaler> scaler = nil;
    id<MTLRenderPipelineState> pso = nil;
    if (e && ow >= iw && oh >= ih && ow == atomic_load_explicit(&e->rw, memory_order_relaxed) &&
        oh == atomic_load_explicit(&e->rh, memory_order_relaxed))
      scaler = (id<MTLFXSpatialScaler>)madeira_pfx_scaler(e, dev, src, dst);
    if (scaler) {
      id<MTLBlitCommandEncoder> blit;
      scaler.colorTexture = src;
      scaler.outputTexture = e->up;
      scaler.fence = nil;
      [scaler encodeToCommandBuffer:cb];
      if (!madeira_postfx_apply(cb, e->up, dst)) {   /* madeira-bcd: postfx */
        blit = [cb blitCommandEncoder];
        [blit copyFromTexture:e->up toTexture:dst];
        [blit endEncoding];
      }
      kind = 1;
    } else if (madeira_postfx_active() && madeira_postfx_apply(cb, src, dst)) {   /* madeira-bcd: postfx */
      kind = 2;
    } else if ((pso = madeira_pfx_bilinear(dev, dst.pixelFormat))) {
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      id<MTLRenderCommandEncoder> enc;
      rp.colorAttachments[0].texture = dst;
      rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      enc = [cb renderCommandEncoderWithDescriptor:rp];
      [enc setRenderPipelineState:pso];
      [enc setFragmentTexture:src atIndex:0];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [enc endEncoding];
      kind = 2;
    }
  }
  pthread_mutex_unlock(&g_pfx_mu);
  if (!kind) return 0;
  atomic_fetch_add_explicit(kind == 1 ? &g_pfx_scaled : &g_pfx_bilinear, 1, memory_order_relaxed);
  if (e) atomic_store_explicit(&e->kind, kind, memory_order_relaxed);
  return 1;
}

static void madeira_pfx_commit(id<MTLCommandBuffer> cb) {
  struct unixcall_generic_obj_noret c;
  memset(&c, 0, sizeof c);
  c.handle = (obj_handle_t)cb;
  _MTLCommandBuffer_commit(&c);   /* the same hooks as every other command buffer */
}
/* A real drawable for the stand-in's picture, just now, with the picture encoded into it on cb. nil = none (the
 * frame is dropped). */
static id<CAMetalDrawable> madeira_pfx_resolve(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px) {
  struct timespec t0, t1;
  id<CAMetalDrawable> d;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  d = [px->_layer nextDrawable];
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (madeira_frame_hooks_on())
    ios_frame_drawable_wait((unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)));
  if (!d || !madeira_pfx_emit(cb, px->_texture, d.texture, px->_entry)) {
    unsigned long long n = atomic_fetch_add_explicit(&g_pfx_dropped, 1, memory_order_relaxed) + 1;
    if (n <= 4 || (n % 256) == 0)
      dprintf(STDERR_FILENO, "[present-fx] madeira-bcd a frame was dropped: %s (%llu so far)\n",
              d ? "its picture could not be put into the drawable" : "the layer gave no drawable", n);
    return nil;
  }
  /* frame generation counts the frames on their way to the screen of the layer it follows */
  if (madeira_fg_enabled() && (void *)px->_layer == __atomic_load_n(&g_fg_layer, __ATOMIC_ACQUIRE))
    madeira_fgl_track(d);
  return d;
}
/* Frame generation made and presented its frame on cb (see madeira_fg_present_inner0): that buffer goes first, then
 * the real frame from a buffer of its own, half a game frame later. */
static void madeira_pfx_finish_pair(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px) {
  id<MTLCommandBuffer> real;
  id<CAMetalDrawable> d;
  madeira_pfx_commit(cb);
  g_pfx_tls.committed = 1;
  real = [cb.commandQueue commandBuffer];
  if (!real) return;
  d = madeira_pfx_resolve(real, px);
  if (d) [real presentDrawable:d atTime:CACurrentMediaTime() + g_pfx_tls.pair_half];
  madeira_pfx_commit(real);
}
static NTSTATUS _MTLCommandBuffer_presentDrawable(void *obj);
/* MTLCommandBuffer_presentDrawable with a stand-in: noted on the buffer, presented when the buffer is committed. */
static void madeira_pfx_defer(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px, int mode, double after) {
  px->_mode = mode;
  px->_after = after;
  if (!px->_pending) {
    px->_pending = 1;
    atomic_fetch_add_explicit(&g_pfx_pending, 1, memory_order_relaxed);
  }
  objc_setAssociatedObject(cb, &g_pfx_key, px, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
/* MTLCommandBuffer_commit: the game's buffer is on its way; now its picture is presented from a buffer of ours on
 * the same queue, through the present call's own code (limits, hooks, frame generation). */
static void madeira_pfx_after_commit(id<MTLCommandBuffer> cb) {
  MadeiraPFXDrawable *px = objc_getAssociatedObject(cb, &g_pfx_key);
  unsigned long long n;
  if (!px) return;
  [px retain];
  objc_setAssociatedObject(cb, &g_pfx_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  if (px->_pending) {
    px->_pending = 0;
    atomic_fetch_sub_explicit(&g_pfx_pending, 1, memory_order_relaxed);
  }
  if (madeira_vti_want() && madeira_vti_take(cb, px)) {   /* madeira-bcd: vt-interp: its worker presents this frame and gives the picture back */
    [px release];
    return;
  }
  @autoreleasepool {
    id<MTLCommandBuffer> out = [cb.commandQueue commandBuffer];
    if (out && px->_mode == 1) {
      id<CAMetalDrawable> d = madeira_pfx_resolve(out, px);
      if (d) {
        madeira_log_present_cadence("presentDrawableAfterMinDuration", px->_after);
        [out presentDrawable:d afterMinimumDuration:px->_after];
      }
      madeira_pfx_commit(out);
    } else if (out) {
      struct unixcall_generic_obj_obj_noret p;
      memset(&p, 0, sizeof p);
      p.handle = (obj_handle_t)out;
      p.arg = (obj_handle_t)px;
      g_pfx_tls.deferred = 1;
      g_pfx_tls.committed = 0;
      _MTLCommandBuffer_presentDrawable(&p);
      g_pfx_tls.deferred = 0;
      if (!g_pfx_tls.committed) madeira_pfx_commit(out);
    }
  }
  madeira_pfx_slot_free(px);
  [px release];
  n = atomic_fetch_add_explicit(&g_pfx_frames, 1, memory_order_relaxed) + 1;
  if (n == 1 || (n % 1800) == 0)
    dprintf(STDERR_FILENO, "[present-fx] madeira-bcd %llu frames: %llu enlarged by MetalFX, %llu copied, %llu bilinear, %llu dropped "
                           "(generated frames included)\n", n, atomic_load_explicit(&g_pfx_scaled, memory_order_relaxed),
            atomic_load_explicit(&g_pfx_copied, memory_order_relaxed), atomic_load_explicit(&g_pfx_bilinear, memory_order_relaxed),
            atomic_load_explicit(&g_pfx_dropped, memory_order_relaxed));
}

/* madeira-bcd: lsfg pacing (tools/patch-winemetal-lsfg-pacing.py). While Lossless Scaling frame generation adds frames, each of
 * them comes through the present call below, so the frame-rate limit counts every frame shown: the app says how many are shown per
 * game frame, and the limit used is the game's limit times that number. 1 (the default): nothing changes. */
static _Atomic int g_lsfg_shown = 1;
void madeira_lsfg_set_shown(int frames_per_game_frame) {
  int n = frames_per_game_frame < 1 ? 1 : frames_per_game_frame > 4 ? 4 : frames_per_game_frame;
  if (atomic_exchange_explicit(&g_lsfg_shown, n, memory_order_relaxed) != n)
    dprintf(STDERR_FILENO, "[lsfg] madeira-bcd pacing: %d frame(s) shown per game frame; the frame-rate limit %s\n", n,
            n > 1 ? "counts every one of them" : "is the game's own again");
}
/* lsfgp-pure-begin: plain C (tests/host/check-lsfg.py compiles it on the host) */
/* The present call's mode for the game's mode (1 = 60, 3 = 30, 4 = 40, 0 = the screen's top rate, 2 = no limit) while `shown`
 * frames are shown per game frame: the limit times `shown` as a mode of its own (60 = 1), or the screen's top rate when the product
 * reaches it or is none of the limits the call has. panel_hz: the screen's top rate, 0 when not known. */
static int madeira_lsfg_present_mode(int mode, int shown, int panel_hz) {
  int limit, total;
  if (shown <= 1) return mode;
  limit = mode == 1 ? 60 : mode == 3 ? 30 : mode == 4 ? 40 : 0;
  if (!limit) return mode;
  total = limit * shown;
  if (panel_hz > 0 && total >= panel_hz) return 0;
  return total == 60 ? 1 : 0;
}
/* lsfgp-pure-end */

/* madeira-bcd: vt-interp (tools/patch-winemetal-vt-interp.py). An experiment, inert unless MADEIRA_VT_INTERP is 1 or 3 (and
 * MADEIRA_PRESENT_FX=1): Apple's VideoToolbox low-latency frame interpolation (iOS 26) makes one or three pictures between every
 * two frames of the game, on a worker thread, from the picture present-fx holds. See the script for the whole arrangement. */
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
#include <TargetConditionals.h>
#ifndef MADEIRA_VTI_AVAILABLE   /* tests/host/check-vt-interp.py defines it (stand-ins have no system version) */
#define MADEIRA_VTI_AVAILABLE @available(iOS 26.0, macOS 26.0, *)
#endif
#if TARGET_OS_SIMULATOR
#define MADEIRA_VTI_BUILT 0     /* VideoToolbox's frame processors are not in the simulator's SDK */
#else
#define MADEIRA_VTI_BUILT 1
#endif

/* vti-pure-begin: plain C (tests/host/check-vt-interp.py compiles these on the host) */
/* MADEIRA_VT_INTERP: how many pictures between two frames. 1 or 3; anything else is off. */
static int madeira_vti_parse(const char *text) {
  int v = text ? atoi(text) : 0;
  return v == 1 ? 1 : v == 3 ? 3 : 0;
}
/* How many pictures this game frame gets. want: 1 or 3 (what the session was made for). dt: the game's frame time in
 * seconds. hz: the screen's top rate (0 = not known: 60). backlog: frames waiting behind this one on the worker. The
 * screen has to be able to show them all (a little slack for a game just above half or a quarter of the rate), and a
 * worker that is behind makes none, so it catches up. */
static int madeira_vti_count(int want, double dt, int hz, int backlog) {
  double shown;
  if (want < 1 || backlog > 0 || !(dt > 0.0)) return 0;
  if (hz <= 0) hz = 60;
  shown = dt * (double)hz * 1.05;   /* how many screen refreshes one game frame lasts */
  if (want >= 3 && shown >= 4.0) return 3;
  return shown >= 2.0 ? 1 : 0;
}
/* When picture i of n (i = 1..n) and the game's own frame (i = n + 1) go to the screen, in seconds after the first. */
static double madeira_vti_offset(int i, int n, double dt) {
  if (n < 1 || i <= 1) return 0.0;
  if (i > n + 1) i = n + 1;
  return dt * (double)(i - 1) / (double)(n + 1);
}
#define MADEIRA_VTI_BGRA 0x42475241u   /* 'BGRA' */
#define MADEIRA_VTI_420F 0x34323066u   /* '420f': 8-bit 4:2:0, two planes, full range */
#define MADEIRA_VTI_420V 0x34323076u   /* '420v': the same, video range */
/* The pixel format used, of those the processor takes: BGRA first, then 4:2:0 full range, then video range. 0 = none. */
static unsigned madeira_vti_pick(const unsigned *fourcc, int count) {
  static const unsigned order[3] = { MADEIRA_VTI_BGRA, MADEIRA_VTI_420F, MADEIRA_VTI_420V };
  int o, i;
  for (o = 0; o < 3; o++)
    for (i = 0; i < count; i++)
      if (fourcc[i] == order[o]) return order[o];
  return 0;
}
/* The layer formats handled (Metal's numbers: BGRA8Unorm 80, BGRA8Unorm_sRGB 81, RGBA8Unorm 70, RGBA8Unorm_sRGB 71).
 * *linear: reading such a texture gives linear values (the picture is stored sRGB-encoded). 0 = not handled. */
static int madeira_vti_layer_format(unsigned long fmt, int *linear) {
  *linear = fmt == 81 || fmt == 71;
  return fmt == 80 || fmt == 81 || fmt == 70 || fmt == 71;
}
/* A pixel format's four letters for the log. */
static const char *madeira_vti_fourcc(unsigned v, char out[8]) {
  int i;
  for (i = 0; i < 4; i++) {
    unsigned c = (v >> (24 - 8 * i)) & 0xff;
    out[i] = (c >= 32 && c < 127) ? (char)c : '?';
  }
  out[4] = 0;
  return out;
}
/* Where the test picture's bar starts in frame k (the probe): it moves `step` pixels a frame and wraps before the edge. */
static unsigned madeira_vti_bar_x(unsigned k, unsigned w, unsigned bar, unsigned step) {
  unsigned span = w > bar + 2 * step ? w - bar - 2 * step : 1;
  return step + (k * step) % span;
}
/* vti-pure-end */

static const char *g_vti_msl =
  "#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "struct VtiOut { float4 pos [[position]]; float2 uv; };\n"
  "struct VtiArgs { float lin; float video; };\n"
  "vertex VtiOut vti_vs(uint vid [[vertex_id]]) {\n"
  "  VtiOut o; float2 p = float2((vid << 1) & 2, vid & 2);\n"
  "  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); o.uv = p; return o;\n"
  "}\n"
  "constexpr sampler vti_s(coord::normalized, filter::linear, address::clamp_to_edge);\n"
  "static float3 vti_encode(float3 c) { c = saturate(c); return mix(c * 12.92, 1.055 * pow(c, float3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n"
  "static float3 vti_decode(float3 c) { c = saturate(c); return mix(c / 12.92, pow((c + 0.055) / 1.055, float3(2.4)), step(0.04045, c)); }\n"
  "static float3 vti_stored(texture2d<float> t, float2 uv, float lin) {\n"   /* the picture as it is stored: sRGB-encoded */
  "  float3 c = t.sample(vti_s, uv).rgb; return lin > 0.5 ? vti_encode(c) : saturate(c);\n"
  "}\n"
  "fragment float4 vti_copy(VtiOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
  "  return float4(t.sample(vti_s, in.uv).rgb, 1.0);\n"
  "}\n"
  "fragment float4 vti_y(VtiOut in [[stage_in]], texture2d<float> t [[texture(0)]], constant VtiArgs &a [[buffer(0)]]) {\n"
  "  float y = dot(vti_stored(t, in.uv, a.lin), float3(0.2126, 0.7152, 0.0722));\n"
  "  if (a.video > 0.5) y = (16.0 + 219.0 * y) / 255.0;\n"
  "  return float4(y, 0.0, 0.0, 1.0);\n"
  "}\n"
  "fragment float4 vti_c(VtiOut in [[stage_in]], texture2d<float> t [[texture(0)]], constant VtiArgs &a [[buffer(0)]]) {\n"
  "  float3 c = vti_stored(t, in.uv, a.lin);\n"
  "  float y = dot(c, float3(0.2126, 0.7152, 0.0722));\n"
  "  float2 cc = float2((c.b - y) / 1.8556, (c.r - y) / 1.5748);\n"
  "  cc = (128.0 + (a.video > 0.5 ? 224.0 : 255.0) * cc) / 255.0;\n"
  "  return float4(cc, 0.0, 1.0);\n"
  "}\n"
  "fragment float4 vti_rgb(VtiOut in [[stage_in]], texture2d<float> ty [[texture(0)]], texture2d<float> tc [[texture(1)]],\n"
  "                        constant VtiArgs &a [[buffer(0)]]) {\n"
  "  float y = ty.sample(vti_s, in.uv).r;\n"
  "  float2 cc = tc.sample(vti_s, in.uv).rg * 255.0 - 128.0;\n"
  "  if (a.video > 0.5) { y = (y * 255.0 - 16.0) / 219.0; cc = cc / 224.0; } else { cc = cc / 255.0; }\n"
  "  float3 c = float3(y + 1.5748 * cc.y, y - 0.1873 * cc.x - 0.4681 * cc.y, y + 1.8556 * cc.x);\n"
  "  return float4(a.lin > 0.5 ? vti_decode(c) : saturate(c), 1.0);\n"
  "}\n";

#define MADEIRA_VTI_RING 3
/* One session: a processor made for one size, its pixel buffers and their Metal textures. Everything up to `refs` is
 * set once by madeira_vti_open and only read afterwards. */
struct madeira_vti_session {
  unsigned w, h, fourcc;
  unsigned long layer_fmt;
  int linear, video, planar, frames;         /* frames: 1 or 3, what the configuration was made for */
  int blit_in, blit_out;                     /* the pixel buffer's texture has the layer's own format: plain copies */
  id proc, config;                           /* VTFrameProcessor, VTLowLatencyFrameInterpolationConfiguration */
  CVPixelBufferRef src[MADEIRA_VTI_RING], dst[3];
  id<MTLTexture> src_t[MADEIRA_VTI_RING][2], dst_t[3][2];
  id<MTLTexture> out[3];                     /* the pictures made, in the layer's format and the game's size */
  id<MTLRenderPipelineState> p_in, p_y, p_c, p_out;
  _Atomic int refs;
  _Atomic int reset;                         /* the worker: a copy failed, the next frame has no frame before it */
  /* under g_vti_mu, the game's thread: which buffer the last frame went into */
  int g_last, g_valid;
  long long g_us;
  /* the worker */
  int errors;
};
static struct {
  _Atomic int want;                 /* -1 until MADEIRA_VT_INTERP was read; then 0, 1 or 3 */
  _Atomic int live;                 /* the menu's switch: -1 = as the game started (on), 0 off, 1 on */
  _Atomic int state;                /* 0 nothing yet, 1 the model is loading, 2 ready, -1 not possible (why) */
  _Atomic int outstanding;          /* frames handed to the worker and not presented yet */
  _Atomic int attempts;
  _Atomic(void *) layer;            /* the layer followed: compared, never dereferenced */
  _Atomic unsigned long long layer_abs;
  _Atomic unsigned w, h;            /* what the session is, or is being, made for */
  _Atomic unsigned long fmt;
  struct madeira_vti_session *s;    /* under g_vti_mu */
  uint64_t last_abs;                /* the followed layer's present thread */
  double dt;
  double next_free;                 /* the worker: when the last frame it presented is due */
  char why[220];
  _Atomic unsigned long long frames, generated, skip_rate, skip_busy, errors, pairs, vt_us, wait_us;
  /* the worker's one-second report, for the menu */
  uint64_t stat_abs;
  unsigned long long stat_frames, stat_generated;
  volatile double game_fps, generated_fps, pair_ms;
} g_vti = { .want = -1, .live = -1 };
static pthread_mutex_t g_vti_mu = PTHREAD_MUTEX_INITIALIZER;

static int madeira_vti_want(void) {
  int w = atomic_load_explicit(&g_vti.want, memory_order_relaxed);
  if (w >= 0) return w;
  w = madeira_vti_parse(getenv("MADEIRA_VT_INTERP"));
  if (w) {
    int ok = 0;
    if (MADEIRA_VTI_AVAILABLE) ok = MADEIRA_VTI_BUILT;
    if (!ok) {
      dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd MADEIRA_VT_INTERP=%d: VideoToolbox frame interpolation needs iOS 26 on a device -- off\n", w);
      w = 0;
    } else if (!madeira_fgl_mode()) {
      dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd MADEIRA_VT_INTERP=%d needs env.MADEIRA_PRESENT_FX = 1 (it works on the picture that path holds) -- off\n", w);
      w = 0;
    } else {
      dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd on: up to %d picture(s) between two frames of the game, made by VideoToolbox on a worker thread\n", w);
    }
  }
  atomic_store_explicit(&g_vti.want, w, memory_order_relaxed);
  return w;
}
static int madeira_vti_on(void) {
  return madeira_vti_want() && atomic_load_explicit(&g_vti.live, memory_order_relaxed) != 0 &&
         atomic_load_explicit(&g_lsfg_shown, memory_order_relaxed) <= 1 && g_madeira_vsync_mode != 2;
}
/* A short, bounded wait for the lock (a thread killed with its process can leave it held). */
static int madeira_vti_lock(void) {
  int i;
  for (i = 0; i < 20; i++) {
    if (!pthread_mutex_trylock(&g_vti_mu)) return 1;
    usleep(250);
  }
  return 0;
}
static dispatch_queue_t madeira_vti_queue(void) {
  static dispatch_queue_t q;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    q = dispatch_queue_create("madeira.vt-interp", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
  });
  return q;
}
static uint64_t madeira_vti_abs_ns(uint64_t abs) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return abs * tb.numer / tb.denom;
}

static void madeira_vti_close(struct madeira_vti_session *s) {
  int i, p;
  if (!s) return;
  @autoreleasepool {
#if MADEIRA_VTI_BUILT
    if (MADEIRA_VTI_AVAILABLE) [(VTFrameProcessor *)s->proc endSession];
#endif
    [s->proc release]; [s->config release];
    for (i = 0; i < MADEIRA_VTI_RING; i++) {
      for (p = 0; p < 2; p++) [s->src_t[i][p] release];
      if (s->src[i]) CVPixelBufferRelease(s->src[i]);
    }
    for (i = 0; i < 3; i++) {
      for (p = 0; p < 2; p++) [s->dst_t[i][p] release];
      if (s->dst[i]) CVPixelBufferRelease(s->dst[i]);
      [s->out[i] release];
    }
    [s->p_in release]; [s->p_y release]; [s->p_c release]; [s->p_out release];
  }
  dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd session for %ux%u closed\n", s->w, s->h);
  free(s);
}
static void madeira_vti_release(struct madeira_vti_session *s) {
  if (s && atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) == 1)
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ madeira_vti_close(s); });
}
/* The session in force is given up (the menu's switch, another size, three errors, the end of the game). Frames already
 * with the worker keep their own reference. */
static void madeira_vti_drop(int state) {
  struct madeira_vti_session *s = NULL;
  if (madeira_vti_lock()) {
    s = g_vti.s;
    g_vti.s = NULL;
    atomic_store_explicit(&g_vti.state, state, memory_order_relaxed);
    pthread_mutex_unlock(&g_vti_mu);
  }
  madeira_vti_release(s);
}

/* A pixel buffer the processor takes and Metal can draw into. */
static CVPixelBufferRef madeira_vti_buffer(NSDictionary *need, unsigned fourcc, unsigned w, unsigned h) {
  NSDictionary *mine = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(fourcc), (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h),
                          (id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES };
  CFDictionaryRef resolved = NULL;
  CVPixelBufferRef pb = NULL;
  if (need && CVPixelBufferCreateResolvedAttributesDictionary(kCFAllocatorDefault, (CFArrayRef)@[need, mine], &resolved) != kCVReturnSuccess) {
    if (resolved) CFRelease(resolved);
    resolved = NULL;
  }
  if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, fourcc, resolved ? resolved : (CFDictionaryRef)mine, &pb) != kCVReturnSuccess) pb = NULL;
  if (resolved) CFRelease(resolved);
  if (pb) {   /* what the numbers in it mean: sRGB-encoded, BT.709 */
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
    if (fourcc != MADEIRA_VTI_BGRA)
      CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
  }
  return pb;
}
static id<MTLTexture> madeira_vti_plane(id<MTLDevice> dev, CVPixelBufferRef pb, int plane, MTLPixelFormat fmt) {
  IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
  size_t w = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetWidthOfPlane(pb, plane) : CVPixelBufferGetWidth(pb);
  size_t h = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetHeightOfPlane(pb, plane) : CVPixelBufferGetHeight(pb);
  MTLTextureDescriptor *d;
  if (!surf || !w || !h) return nil;
  d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  d.storageMode = MTLStorageModeShared;
  return [dev newTextureWithDescriptor:d iosurface:surf plane:(NSUInteger)plane];
}
/* The textures of a pixel buffer's planes: one (BGRA, in the layer's own encoding) or two (Y, CbCr). 1 = all there. */
static int madeira_vti_planes(id<MTLDevice> dev, CVPixelBufferRef pb, int planar, int linear, id<MTLTexture> t[2]) {
  if (!pb) return 0;
  if (!planar) {
    t[0] = madeira_vti_plane(dev, pb, 0, linear ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
    return t[0] != nil;
  }
  t[0] = madeira_vti_plane(dev, pb, 0, MTLPixelFormatR8Unorm);
  t[1] = madeira_vti_plane(dev, pb, 1, MTLPixelFormatRG8Unorm);
  return t[0] && t[1];
}
static id<MTLRenderPipelineState> madeira_vti_pipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fragment, MTLPixelFormat fmt) {
  MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
  id<MTLFunction> vs = [lib newFunctionWithName:@"vti_vs"], fs = [lib newFunctionWithName:fragment];
  id<MTLRenderPipelineState> pso;
  d.vertexFunction = vs;
  d.fragmentFunction = fs;
  d.colorAttachments[0].pixelFormat = fmt;
  pso = (vs && fs) ? [dev newRenderPipelineStateWithDescriptor:d error:NULL] : nil;
  [d release]; [vs release]; [fs release];
  return pso;
}
/* One full-picture pass: t0 (and t1) through `pso` into dst. */
static void madeira_vti_pass(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> pso, id<MTLTexture> t0, id<MTLTexture> t1,
                             id<MTLTexture> dst, int linear, int video) {
  struct { float lin, video; } args = { linear ? 1.0f : 0.0f, video ? 1.0f : 0.0f };
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  id<MTLRenderCommandEncoder> enc;
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  enc = [cb renderCommandEncoderWithDescriptor:rp];
  [enc setRenderPipelineState:pso];
  [enc setFragmentTexture:t0 atIndex:0];
  if (t1) [enc setFragmentTexture:t1 atIndex:1];
  [enc setFragmentBytes:&args length:sizeof args atIndex:0];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
}
static void madeira_vti_copy(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst) {
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  [blit copyFromTexture:src toTexture:dst];
  [blit endEncoding];
}
/* The game's picture into source buffer `i`. */
static void madeira_vti_encode_in(id<MTLCommandBuffer> cb, struct madeira_vti_session *s, id<MTLTexture> picture, int i) {
  if (s->planar) {
    madeira_vti_pass(cb, s->p_y, picture, nil, s->src_t[i][0], s->linear, s->video);
    madeira_vti_pass(cb, s->p_c, picture, nil, s->src_t[i][1], s->linear, s->video);
  } else if (s->blit_in) {
    madeira_vti_copy(cb, picture, s->src_t[i][0]);
  } else {
    madeira_vti_pass(cb, s->p_in, picture, nil, s->src_t[i][0], 0, 0);
  }
}
/* Picture `i` the processor made, into s->out[i] (the layer's format). */
static void madeira_vti_encode_out(id<MTLCommandBuffer> cb, struct madeira_vti_session *s, int i) {
  if (s->planar) madeira_vti_pass(cb, s->p_out, s->dst_t[i][0], s->dst_t[i][1], s->out[i], s->linear, s->video);
  else if (s->blit_out) madeira_vti_copy(cb, s->dst_t[i][0], s->out[i]);
  else madeira_vti_pass(cb, s->p_out, s->dst_t[i][0], nil, s->out[i], 0, 0);
}

/* A session for pictures of w x h in the layer's format, or NULL and why. Slow (the model loads): never on a game's thread. */
static struct madeira_vti_session *madeira_vti_open(id<MTLDevice> dev, unsigned w, unsigned h, unsigned long layer_fmt, int frames,
                                                    char *why, size_t why_n) {
  struct madeira_vti_session *s = NULL;
  int linear = 0, ok = 0, i;
  why[0] = 0;
  if (!madeira_vti_layer_format(layer_fmt, &linear)) {
    snprintf(why, why_n, "the game's picture has Metal format %lu; only 8-bit BGRA and RGBA pictures are handled", layer_fmt);
    return NULL;
  }
#if MADEIRA_VTI_BUILT
  if (MADEIRA_VTI_AVAILABLE) {
    @autoreleasepool {
      VTLowLatencyFrameInterpolationConfiguration *config = nil;
      VTFrameProcessor *proc = nil;
      NSError *err = nil;
      NSArray<NSNumber *> *formats;
      unsigned offered[16], fourcc;
      int count = 0;
      id<MTLLibrary> lib = nil;
      struct timespec t0, t1;
      char four[8];
      MTLPixelFormat layer_format = (MTLPixelFormat)layer_fmt;
      do {
        if (![VTLowLatencyFrameInterpolationConfiguration isSupported]) {
          snprintf(why, why_n, "VideoToolbox says this device does not support low-latency frame interpolation");
          break;
        }
        config = [[VTLowLatencyFrameInterpolationConfiguration alloc] initWithFrameWidth:w frameHeight:h numberOfInterpolatedFrames:frames >= 3 ? 2 : 1];
        if (!config) {
          snprintf(why, why_n, "VideoToolbox takes no pictures of %ux%u for %d frame(s) between two (the size is refused)", w, h, frames);
          break;
        }
        formats = config.frameSupportedPixelFormats;
        for (NSNumber *f in formats)
          if (count < 16) offered[count++] = f.unsignedIntValue;
        fourcc = madeira_vti_pick(offered, count);
        if (!fourcc) {
          char list[120] = "";
          for (i = 0; i < count; i++) snprintf(list + strlen(list), sizeof list - strlen(list), "%s'%s'", i ? ", " : "", madeira_vti_fourcc(offered[i], four));
          snprintf(why, why_n, "VideoToolbox takes only the pixel formats %s here; BGRA, 420f and 420v are handled", count ? list : "(none)");
          break;
        }
        proc = [[VTFrameProcessor alloc] init];
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (!proc || ![proc startSessionWithConfiguration:config error:&err]) {
          snprintf(why, why_n, "the VideoToolbox session for %ux%u did not start: %s", w, h, err ? err.localizedDescription.UTF8String : "no reason given");
          break;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        s = calloc(1, sizeof *s);
        if (!s) break;
        s->w = w; s->h = h; s->fourcc = fourcc; s->layer_fmt = layer_fmt; s->linear = linear; s->frames = frames >= 3 ? 3 : 1;
        s->planar = fourcc != MADEIRA_VTI_BGRA;
        s->video = fourcc == MADEIRA_VTI_420V;
        s->proc = [proc retain]; s->config = [config retain];
        s->g_last = -1;
        atomic_store_explicit(&s->refs, 1, memory_order_relaxed);
        ok = 1;
        for (i = 0; i < MADEIRA_VTI_RING && ok; i++) {
          s->src[i] = madeira_vti_buffer(config.sourcePixelBufferAttributes, fourcc, w, h);
          ok = madeira_vti_planes(dev, s->src[i], s->planar, linear, s->src_t[i]);
        }
        for (i = 0; i < s->frames && ok; i++) {
          s->dst[i] = madeira_vti_buffer(config.destinationPixelBufferAttributes, fourcc, w, h);
          ok = madeira_vti_planes(dev, s->dst[i], s->planar, linear, s->dst_t[i]);
          if (ok) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer_format width:w height:h mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            d.storageMode = MTLStorageModePrivate;
            s->out[i] = [dev newTextureWithDescriptor:d];
            ok = s->out[i] != nil;
          }
        }
        if (!ok) { snprintf(why, why_n, "no pixel buffers of %ux%u '%s' that Metal can draw into", w, h, madeira_vti_fourcc(fourcc, four)); break; }
        /* BGRA with a BGRA layer: the buffer's texture has the layer's own format and the picture is copied as it is */
        s->blit_in = s->blit_out = !s->planar && s->src_t[0][0].pixelFormat == layer_format;
        if (s->planar || !s->blit_in) {
          lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:g_vti_msl] options:nil error:&err];
          if (lib && s->planar) {
            s->p_y = madeira_vti_pipeline(dev, lib, @"vti_y", MTLPixelFormatR8Unorm);
            s->p_c = madeira_vti_pipeline(dev, lib, @"vti_c", MTLPixelFormatRG8Unorm);
            s->p_out = madeira_vti_pipeline(dev, lib, @"vti_rgb", layer_format);
            ok = s->p_y && s->p_c && s->p_out;
          } else if (lib) {
            s->p_in = madeira_vti_pipeline(dev, lib, @"vti_copy", s->src_t[0][0].pixelFormat);
            s->p_out = madeira_vti_pipeline(dev, lib, @"vti_copy", layer_format);
            ok = s->p_in && s->p_out;
          } else ok = 0;
          [lib release];
          if (!ok) { snprintf(why, why_n, "the conversion passes did not compile: %s", err ? err.localizedDescription.UTF8String : "no pipeline"); break; }
        }
        dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd session ready: %ux%u, up to %d picture(s) between two frames, pixel format '%s'%s, "
                               "the model loaded in %.0f ms\n", w, h, s->frames, madeira_vti_fourcc(fourcc, four),
                s->planar ? " (the picture is converted to it and back)" : s->blit_in ? "" : " (the picture is copied through a pass)",
                (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
      } while (0);
      [proc release]; [config release];
    }
  } else
#endif
  snprintf(why, why_n, "VideoToolbox frame interpolation needs iOS 26 on a device");
  (void)dev; (void)w; (void)h; (void)frames; (void)i;
  if (s && !ok) { madeira_vti_close(s); s = NULL; }
  if (!s && !why[0]) snprintf(why, why_n, "out of memory");
  return s;
}
/* The game's thread: a session for this size is wanted and none is there or being made. */
static void madeira_vti_kick(id<MTLDevice> dev, unsigned w, unsigned h, unsigned long fmt) {
  int expect = atomic_load_explicit(&g_vti.state, memory_order_relaxed), frames = madeira_vti_want();
  if (expect == 1) return;
  if (expect != 0 && atomic_load_explicit(&g_vti.w, memory_order_relaxed) == w && atomic_load_explicit(&g_vti.h, memory_order_relaxed) == h &&
      atomic_load_explicit(&g_vti.fmt, memory_order_relaxed) == fmt)
    return;   /* ready, or not possible, for this very size */
  if (atomic_load_explicit(&g_vti.attempts, memory_order_relaxed) >= 6) return;   /* a game that keeps changing its size */
  if (!atomic_compare_exchange_strong(&g_vti.state, &expect, 1)) return;
  atomic_fetch_add_explicit(&g_vti.attempts, 1, memory_order_relaxed);
  atomic_store_explicit(&g_vti.w, w, memory_order_relaxed);
  atomic_store_explicit(&g_vti.h, h, memory_order_relaxed);
  atomic_store_explicit(&g_vti.fmt, fmt, memory_order_relaxed);
  [dev retain];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    char why[220];
    struct madeira_vti_session *s = madeira_vti_open(dev, w, h, fmt, frames, why, sizeof why), *old = NULL;
    [dev release];
    if (!madeira_vti_lock()) { madeira_vti_release(s); atomic_store_explicit(&g_vti.state, -1, memory_order_relaxed); return; }
    if (s && atomic_load_explicit(&g_vti.live, memory_order_relaxed) == 0) {   /* switched off while the model loaded */
      atomic_store_explicit(&g_vti.state, 0, memory_order_relaxed);
      pthread_mutex_unlock(&g_vti_mu);
      madeira_vti_release(s);
      return;
    }
    old = g_vti.s;
    g_vti.s = s;
    if (!s) {
      snprintf(g_vti.why, sizeof g_vti.why, "%s", why);
      dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd no extra pictures: %s\n", why);
    }
    atomic_store_explicit(&g_vti.state, s ? 2 : -1, memory_order_relaxed);
    pthread_mutex_unlock(&g_vti_mu);
    madeira_vti_release(old);
  });
}

/* The worker: the pictures between frame `prev` and frame `src` of the ring, into s->out. Returns how many (0: none). */
static int madeira_vti_run(id<MTLCommandQueue> queue, struct madeira_vti_session *s, int prev, long long prev_us, int src, long long us, int n) {
  int made = 0;
#if MADEIRA_VTI_BUILT
  if (MADEIRA_VTI_AVAILABLE) {
    static const double phase1[1] = { 0.5 }, phase3[3] = { 0.25, 0.5, 0.75 };
    const double *phase = n >= 3 ? phase3 : phase1;
    NSMutableArray<NSNumber *> *phases = [NSMutableArray array];
    NSMutableArray<VTFrameProcessorFrame *> *dests = [NSMutableArray array];
    VTFrameProcessorFrame *sf, *pf;
    VTLowLatencyFrameInterpolationParameters *params = nil;
    NSError *err = nil;
    struct timespec t0, t1;
    int i, ok;
    n = n >= 3 ? 3 : 1;
    if (us <= prev_us + n) us = prev_us + n + 1;   /* times that go forwards, with room for the pictures between */
    sf = [[[VTFrameProcessorFrame alloc] initWithBuffer:s->src[src] presentationTimeStamp:CMTimeMake(us, 1000000)] autorelease];
    pf = [[[VTFrameProcessorFrame alloc] initWithBuffer:s->src[prev] presentationTimeStamp:CMTimeMake(prev_us, 1000000)] autorelease];
    for (i = 0; i < n; i++) {
      long long at = prev_us + (long long)((double)(us - prev_us) * phase[i]);
      VTFrameProcessorFrame *df = [[[VTFrameProcessorFrame alloc] initWithBuffer:s->dst[i] presentationTimeStamp:CMTimeMake(at, 1000000)] autorelease];
      if (df) { [dests addObject:df]; [phases addObject:@((float)phase[i])]; }
    }
    if (sf && pf && (int)dests.count == n)
      params = [[[VTLowLatencyFrameInterpolationParameters alloc] initWithSourceFrame:sf previousFrame:pf interpolationPhase:phases
                                                                   destinationFrames:dests] autorelease];
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ok = params && [(VTFrameProcessor *)s->proc processWithParameters:params error:&err];
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!ok) {
      unsigned long long e = atomic_fetch_add_explicit(&g_vti.errors, 1, memory_order_relaxed) + 1;
      s->errors++;
      if (e <= 3 || (e % 256) == 0)
        dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd VideoToolbox made no picture (%s; %llu so far)\n",
                err ? err.localizedDescription.UTF8String : params ? "no reason given" : "the frames were not accepted", e);
      return 0;
    }
    s->errors = 0;
    atomic_fetch_add_explicit(&g_vti.pairs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_vti.vt_us, (unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000), memory_order_relaxed);
    made = n;
  }
#endif
  (void)queue; (void)prev; (void)prev_us; (void)src; (void)us;
  return made;
}
/* The worker, once a second: the numbers the menu shows, and a line in the log every ten seconds. */
static void madeira_vti_report(uint64_t now_abs, int generated) {
  double secs;
  g_vti.stat_frames++;
  g_vti.stat_generated += (unsigned long long)generated;
  if (!g_vti.stat_abs) { g_vti.stat_abs = now_abs; g_vti.stat_frames = 0; g_vti.stat_generated = 0; return; }
  secs = (double)madeira_vti_abs_ns(now_abs - g_vti.stat_abs) / 1e9;
  if (secs < 1.0) return;
  {
    static unsigned long long last_pairs, last_vt, last_wait;
    static unsigned lines;
    unsigned long long pairs = atomic_load_explicit(&g_vti.pairs, memory_order_relaxed), vt = atomic_load_explicit(&g_vti.vt_us, memory_order_relaxed),
                       wait = atomic_load_explicit(&g_vti.wait_us, memory_order_relaxed), dp = pairs - last_pairs;
    g_vti.game_fps = g_vti.stat_frames / secs;
    g_vti.generated_fps = g_vti.stat_generated / secs;
    g_vti.pair_ms = dp ? (double)(vt - last_vt) / 1000.0 / (double)dp : 0.0;
    if ((lines++ % 10) == 0)
      dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd %.1f s: game %.1f fps, pictures %.1f/s, VideoToolbox %.1f ms a pair, %.1f ms waiting for "
                             "the game's frame on the GPU | so far: %llu pictures, skipped: screen cannot show them %llu, worker busy %llu, errors %llu\n",
              secs, g_vti.game_fps, g_vti.generated_fps, g_vti.pair_ms, dp ? (double)(wait - last_wait) / 1000.0 / (double)dp : 0.0,
              atomic_load_explicit(&g_vti.generated, memory_order_relaxed), atomic_load_explicit(&g_vti.skip_rate, memory_order_relaxed),
              atomic_load_explicit(&g_vti.skip_busy, memory_order_relaxed), atomic_load_explicit(&g_vti.errors, memory_order_relaxed));
    last_pairs = pairs; last_vt = vt; last_wait = wait;
  }
  g_vti.stat_abs = now_abs; g_vti.stat_frames = 0; g_vti.stat_generated = 0;
}
/* The worker: one frame of the game. s (may be NULL), copy, prev..us: what the game's thread prepared for the pictures.
 * min_dur: the present call's minimum duration for a frame that goes out alone. */
static void madeira_vti_job(id<MTLCommandQueue> queue, MadeiraPFXDrawable *px, struct madeira_vti_session *s, id<MTLCommandBuffer> copy,
                            int has_prev, int prev, long long prev_us, int src, long long us, double dt, double min_dur) {
  @autoreleasepool {
    struct madeira_pfx_layer *e = px->_entry;
    id held = e ? objc_loadWeak(&e->weak) : nil;
    CAMetalLayer *layer = (held && held == (id)px->_layer) ? [held retain] : nil;
    int n = 0, made = 0, i;
    if (layer) {
      if (s && copy && has_prev) {
        int backlog = atomic_load_explicit(&g_vti.outstanding, memory_order_relaxed) - 1;
        n = madeira_vti_count(s->frames, dt, g_madeira_panel_hz, backlog);
        if (!n) atomic_fetch_add_explicit(backlog > 0 ? &g_vti.skip_busy : &g_vti.skip_rate, 1, memory_order_relaxed);
      }
      if (n) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        [copy waitUntilCompleted];
        clock_gettime(CLOCK_MONOTONIC, &t1);
        atomic_fetch_add_explicit(&g_vti.wait_us, (unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000), memory_order_relaxed);
        if (copy.status == MTLCommandBufferStatusError) {
          atomic_store_explicit(&s->reset, 1, memory_order_relaxed);
        } else {
          made = madeira_vti_run(queue, s, prev, prev_us, src, us, n);
          if (!made && s->errors >= 3 && atomic_load_explicit(&g_vti.state, memory_order_relaxed) == 2) {
            if (madeira_vti_lock()) {
              snprintf(g_vti.why, sizeof g_vti.why, "VideoToolbox failed three times in a row");
              pthread_mutex_unlock(&g_vti_mu);
            }
            dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd three errors in a row: no more extra pictures in this session\n");
            atomic_store_explicit(&g_vti.attempts, 1000, memory_order_relaxed);
            madeira_vti_drop(-1);
          }
        }
      }
      {
        double now = CACurrentMediaTime(), base = now < g_vti.next_free ? g_vti.next_free : now;
        int shown = 0;
        for (i = 0; i < made; i++) {   /* each picture from a command buffer of its own, committed before the next drawable is taken */
          id<MTLCommandBuffer> g = [queue commandBuffer];
          id<CAMetalDrawable> d;
          if (!g) break;
          madeira_vti_encode_out(g, s, i);
          d = [layer nextDrawable];
          if (d && madeira_pfx_emit(g, s->out[i], d.texture, e)) {
            double at = base + madeira_vti_offset(i + 1, made, dt);
            if (at <= now) [g presentDrawable:d]; else [g presentDrawable:d atTime:at];
            shown++;
          }
          madeira_pfx_commit(g);
        }
        {
          id<MTLCommandBuffer> real = [queue commandBuffer];
          id<CAMetalDrawable> d = real ? madeira_pfx_resolve(real, px) : nil;
          if (d) {
            if (shown) [real presentDrawable:d atTime:base + madeira_vti_offset(made + 1, made, dt)];
            else if (px->_mode == 1) [real presentDrawable:d afterMinimumDuration:px->_after];
            else if (min_dur > 0.0) [real presentDrawable:d afterMinimumDuration:min_dur];
            else [real presentDrawable:d];
          }
          if (real) madeira_pfx_commit(real);
        }
        g_vti.next_free = shown ? base + madeira_vti_offset(made + 1, made, dt) : 0.0;
        atomic_fetch_add_explicit(&g_vti.frames, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_vti.generated, (unsigned long long)shown, memory_order_relaxed);
        madeira_made_note((unsigned)shown);   /* madeira-bcd frames made: VideoToolbox's pictures shown, for the HUD's "+N" */
        madeira_vti_report(mach_absolute_time(), shown);
      }
      dispatch_async(dispatch_get_main_queue(), ^{ [layer release]; });   /* a layer's last release belongs to the main thread */
    }
    madeira_pfx_slot_free(px);
    [px release];
    [copy release];
    [queue release];
    madeira_vti_release(s);
    atomic_fetch_sub_explicit(&g_vti.outstanding, 1, memory_order_release);
  }
}

/* madeira_pfx_next, on the game's thread: stand-ins are needed while pictures are wanted or the worker still has frames,
 * and while it has, a new frame waits a moment for a picture of the pool to come back. 1 = the worker has frames. */
static int madeira_vti_poll(struct madeira_pfx_layer *e) {
  int busy = atomic_load_explicit(&g_vti.outstanding, memory_order_acquire) > 0, i, tries;
  atomic_store_explicit(&g_pfx_force, (busy || madeira_vti_on()) ? 1 : 0, memory_order_relaxed);
  if (!busy) return 0;
  for (tries = 0; tries < 400; tries++) {   /* at most 100 ms */
    for (i = 0; i < MADEIRA_PFX_PICTURES; i++)
      if (!atomic_load_explicit(&e->v_busy[i], memory_order_relaxed)) return 1;
    if (atomic_load_explicit(&g_vti.outstanding, memory_order_acquire) <= 0) break;
    usleep(250);
  }
  return 1;
}
/* madeira_pfx_after_commit, on the game's thread: 1 = this frame's present was handed to the worker (which then owns a
 * reference to the stand-in and gives its picture back). 0 = present it as without the key. */
static int madeira_vti_take(id<MTLCommandBuffer> cb, MadeiraPFXDrawable *px) {
  id<MTLCommandQueue> queue = cb.commandQueue;
  id<MTLTexture> picture = px->_texture;
  struct madeira_vti_session *s = NULL;
  id<MTLCommandBuffer> copy = nil;
  void *followed = atomic_load_explicit(&g_vti.layer, memory_order_relaxed);
  uint64_t now = mach_absolute_time();
  unsigned w, h;
  unsigned long fmt;
  int busy, on, vmode, capped, gen = 0, has_prev = 0, prev = -1, src = -1, stall = 0;
  long long prev_us = 0, us = (long long)(madeira_vti_abs_ns(now) / 1000);
  double period, min_dur = 0.0, dt;
  if (!queue || !picture) return 0;
  w = (unsigned)picture.width; h = (unsigned)picture.height; fmt = (unsigned long)picture.pixelFormat;
  busy = atomic_load_explicit(&g_vti.outstanding, memory_order_acquire) > 0;
  if (followed != (void *)px->_layer) {
    /* one layer is followed: the first with a picture of 640x360 or more, until it has not presented for two seconds */
    uint64_t seen = atomic_load_explicit(&g_vti.layer_abs, memory_order_relaxed);
    if (busy || w < 640 || h < 360 || (followed && madeira_vti_abs_ns(now - seen) < 2000000000ull)) return 0;
    atomic_store_explicit(&g_vti.layer, (void *)px->_layer, memory_order_relaxed);
    g_vti.last_abs = 0;
    dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd follows layer %p (%ux%u, Metal format %lu)\n", (void *)px->_layer, w, h, fmt);
  }
  atomic_store_explicit(&g_vti.layer_abs, now, memory_order_relaxed);
  on = madeira_vti_on() && px->_mode == 0;
  if (on) madeira_vti_kick(picture.device, w, h, fmt);
  gen = on && atomic_load_explicit(&g_vti.state, memory_order_relaxed) == 2;
  if (!busy && !gen) return 0;
  /* the game's frame time, as the frame generation path measures it */
  dt = g_vti.dt;
  if (g_vti.last_abs) {
    double d = (double)madeira_vti_abs_ns(now - g_vti.last_abs) / 1e9;
    if (d < 1.0 / 240.0) d = 1.0 / 240.0;
    if (d > 0.25) { d = 0.25; stall = 1; }   /* a stall: the frame before is no neighbour of this one */
    dt = dt > 0 ? dt * 0.8 + d * 0.2 : d;
  } else stall = 1;
  g_vti.last_abs = now;
  g_vti.dt = dt;
  if (gen && madeira_vti_lock()) {
    s = g_vti.s;
    /* a third frame while two are with the worker would be written over the buffer one of them still reads */
    if (s && s->w == w && s->h == h && s->layer_fmt == fmt && atomic_load_explicit(&g_vti.outstanding, memory_order_acquire) <= 1) {
      atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed);
      src = (s->g_last + 1) % MADEIRA_VTI_RING;
      has_prev = s->g_valid && !stall && !atomic_exchange_explicit(&s->reset, 0, memory_order_relaxed);
      prev = s->g_last; prev_us = s->g_us;
      s->g_last = src; s->g_valid = 1; s->g_us = us;
    } else {
      if (s) s->g_valid = 0;
      s = NULL;
    }
    pthread_mutex_unlock(&g_vti_mu);
  }
  if (s) {   /* the picture into its buffer, right behind the game's own command buffer */
    copy = [queue commandBuffer];
    if (copy) {
      [copy retain];
      madeira_vti_encode_in(copy, s, picture, src);
      madeira_pfx_commit(copy);
    } else has_prev = 0;
  }
  /* the start of the present call, on the game's thread as always */
  madeira_app_wait_active("present");
  {
    extern unsigned long long ios_fps_cap_dxmt_pace(void);
    unsigned long long fps_cap_ns = ios_fps_cap_dxmt_pace();
    if (fps_cap_ns) ios_frame_limiter(fps_cap_ns);
  }
  vmode = g_madeira_vsync_mode;
  capped = vmode == 1 || vmode == 3 || vmode == 4;
  period = vmode == 3 ? 1.0 / 30.0 : vmode == 4 ? 1.0 / 40.0 : 1.0 / 60.0;
  if (capped && (s || madeira_present_limiter_enabled()))
    ios_frame_limiter(madeira_present_limit_to(period));   /* the limit holds the game's own frames; the pictures come on top */
  else if (capped)
    min_dur = period;
  if (madeira_frame_hooks_on()) ios_frame_encode_present(0);
  madeira_log_present_cadence(s ? "presentVTInterp" : "presentVTWorker", 0.0);
  atomic_fetch_add_explicit(&g_vti.outstanding, 1, memory_order_acq_rel);
  [px retain];
  [queue retain];
  dispatch_async(madeira_vti_queue(), ^{ madeira_vti_job(queue, px, s, copy, has_prev, prev, prev_us, src, us, dt, min_dur); });
  return 1;
}

/* The in-game menu's switch. on: 1, 0, or -1 for "as the game started". Returns what is in force (1 or 0). */
int madeira_vti_set(int on) {
  int v = on > 0 ? 1 : on < 0 ? -1 : 0, was = atomic_exchange_explicit(&g_vti.live, v, memory_order_relaxed);
  if (v != was && atomic_load_explicit(&g_vti.want, memory_order_relaxed) > 0) {
    dprintf(STDERR_FILENO, "[vt-interp] madeira-bcd live switch: %s\n", v ? "ON" : "OFF (the session is closed; switching on loads the model again)");
    if (!v) {
      atomic_store_explicit(&g_vti.attempts, 0, memory_order_relaxed);
      if (atomic_load_explicit(&g_vti.state, memory_order_relaxed) != 1) madeira_vti_drop(0);
    }
  }
  return atomic_load_explicit(&g_vti.want, memory_order_relaxed) > 0 && v != 0;
}
/* For the in-game menu: 0 = not asked for or switched off, 1 = the model is loading, 2 = ready and waiting (no picture in
 * the last second), 3 = making pictures, 4 = not possible (madeira_vti_why says why). pair_ms: VideoToolbox's time a pair. */
int madeira_vti_status(int *width, int *height, double *game_fps, double *generated_fps, double *pair_ms) {
  int state = atomic_load_explicit(&g_vti.state, memory_order_relaxed);
  if (width) *width = (int)atomic_load_explicit(&g_vti.w, memory_order_relaxed);
  if (height) *height = (int)atomic_load_explicit(&g_vti.h, memory_order_relaxed);
  if (game_fps) *game_fps = g_vti.game_fps;
  if (generated_fps) *generated_fps = g_vti.generated_fps;
  if (pair_ms) *pair_ms = g_vti.pair_ms;
  if (atomic_load_explicit(&g_vti.want, memory_order_relaxed) <= 0 || atomic_load_explicit(&g_vti.live, memory_order_relaxed) == 0) return 0;
  if (state < 0) return 4;
  if (state == 2) return g_vti.generated_fps > 0.5 ? 3 : 2;
  return 1;
}
/* Why no pictures can be made (status 4), as a sentence without a full stop. Returns its length. */
int madeira_vti_why(char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = 0;
  if (madeira_vti_lock()) {
    snprintf(out, (size_t)cap, "%s", g_vti.why);
    pthread_mutex_unlock(&g_vti_mu);
  }
  return (int)strlen(out);
}
/* The game ended: the session and its model are given back. */
void madeira_vti_session_ended(void) {
  if (atomic_load_explicit(&g_vti.want, memory_order_relaxed) > 0) {
    madeira_vti_drop(0);
    atomic_store_explicit(&g_vti.attempts, 0, memory_order_relaxed);
    atomic_store_explicit(&g_vti.layer, NULL, memory_order_relaxed);
    atomic_store_explicit(&g_vti.live, -1, memory_order_relaxed);
  }
  atomic_store_explicit(&g_vti.want, -1, memory_order_relaxed);   /* the next session reads its own MADEIRA_VT_INTERP */
}

/* ---- the probe: what this device's VideoToolbox does, without a game ---- */
static void madeira_vti_say(char *out, int cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void madeira_vti_say(char *out, int cap, const char *fmt, ...) {
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (out && cap > 0) {   /* the caller logs them (the app's log takes stderr only while a game runs) */
    size_t used = strlen(out);
    if (used + 2 < (size_t)cap) snprintf(out + used, (size_t)cap - used, "%s\n", line);
  } else {
    dprintf(STDERR_FILENO, "[vt-interp] probe: %s\n", line);
  }
}
/* The test picture: a light bar of `bar` pixels at x on a dark ground (also for two planes of 4:2:0). */
static void madeira_vti_paint(CVPixelBufferRef pb, unsigned x, unsigned bar) {
  size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), row, col;
  int planar = CVPixelBufferIsPlanar(pb);
  if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return;
  if (planar) {
    unsigned char *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *c = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1), ch = CVPixelBufferGetHeightOfPlane(pb, 1);
    for (row = 0; y && row < h; row++) {
      memset(y + row * ys, 48, w);
      if (x < w) memset(y + row * ys + x, 220, x + bar <= w ? bar : w - x);
    }
    for (row = 0; c && row < ch; row++) memset(c + row * cs, 128, cs);
  } else {
    unsigned char *p = CVPixelBufferGetBaseAddress(pb);
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (row = 0; p && row < h; row++)
      for (col = 0; col < w; col++) {
        unsigned char v = (col >= x && col < x + bar) ? 220 : 48, *q = p + row * stride + col * 4;
        q[0] = v; q[1] = v; q[2] = v; q[3] = 255;
      }
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
}
/* Where the bar is in a picture: the middle of the light pixels of the middle row, or -1 when there are none. */
static double madeira_vti_find(CVPixelBufferRef pb) {
  size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), col, count = 0;
  int planar = CVPixelBufferIsPlanar(pb);
  double sum = 0.0;
  if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return -1.0;
  {
    const unsigned char *base = planar ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
    size_t stride = planar ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
    const unsigned char *row = base ? base + (h / 2) * stride : NULL;
    for (col = 0; row && col < w; col++)
      if ((planar ? row[col] : row[col * 4 + 1]) > 134) { sum += (double)col + 0.5; count++; }
  }
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  return count ? sum / (double)count : -1.0;
}
static unsigned long long madeira_vti_footprint_mb(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
  return (unsigned long long)(info.phys_footprint >> 20);
}
static int madeira_vti_cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}
#if MADEIRA_VTI_BUILT
/* One line of the ladder. kind 0: one picture between two; 1: three; 2: twice as large plus one picture; 3: one picture,
 * put into a Metal command buffer. Returns 1 when the session started. */
static int madeira_vti_probe_one(char *out, int cap, unsigned w, unsigned h, int kind) API_AVAILABLE(ios(26.0), macos(26.0)) {
  static const char *names[4] = { "1 picture", "3 pictures", "2x larger + 1 picture", "1 picture, in a Metal command buffer" };
  int started = 0;
  @autoreleasepool {
    VTLowLatencyFrameInterpolationConfiguration *config;
    VTFrameProcessor *proc = nil;
    NSError *err = nil;
    CVPixelBufferRef src[MADEIRA_VTI_RING] = { NULL, NULL, NULL }, dst[3] = { NULL, NULL, NULL };
    unsigned offered[16], fourcc, scale = kind == 2 ? 2 : 1, bar = w / 16, step = w / 32, k;
    int count = 0, n = kind == 1 ? 3 : 1, ndst = kind == 2 ? 2 : n, i, good = 0, bad = 0, failed = 0, runs = 0;
    double ms[16], load_ms, worst = 0.0;
    unsigned long long before = madeira_vti_footprint_mb(), after;
    struct timespec t0, t1;
    char four[8], list[160] = "", note[160] = "";
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    if (kind == 2)
      config = [[[VTLowLatencyFrameInterpolationConfiguration alloc] initWithFrameWidth:w frameHeight:h spatialScaleFactor:2] autorelease];
    else
      config = [[[VTLowLatencyFrameInterpolationConfiguration alloc] initWithFrameWidth:w frameHeight:h numberOfInterpolatedFrames:n == 3 ? 2 : 1] autorelease];
    if (!config) { madeira_vti_say(out, cap, "%ux%u, %s: refused (no configuration for this size)", w, h, names[kind]); return 0; }
    for (NSNumber *f in config.frameSupportedPixelFormats) {
      if (count < 16) offered[count++] = f.unsignedIntValue;
      snprintf(list + strlen(list), sizeof list - strlen(list), "%s'%s'", list[0] ? " " : "", madeira_vti_fourcc(f.unsignedIntValue, four));
    }
    fourcc = madeira_vti_pick(offered, count);
    if (!fourcc) { madeira_vti_say(out, cap, "%ux%u, %s: pixel formats %s -- none of BGRA, 420f, 420v", w, h, names[kind], list[0] ? list : "(none)"); return 0; }
    proc = [[[VTFrameProcessor alloc] init] autorelease];
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!proc || ![proc startSessionWithConfiguration:config error:&err]) {
      madeira_vti_say(out, cap, "%ux%u, %s: the session did not start (%s)", w, h, names[kind], err ? err.localizedDescription.UTF8String : "no reason given");
      return 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    started = 1;
    load_ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    for (i = 0; i < MADEIRA_VTI_RING; i++) src[i] = madeira_vti_buffer(config.sourcePixelBufferAttributes, fourcc, w, h);
    for (i = 0; i < ndst; i++) dst[i] = madeira_vti_buffer(config.destinationPixelBufferAttributes, fourcc, w * scale, h * scale);
    if (kind == 3) { dev = [MTLCreateSystemDefaultDevice() autorelease]; queue = [[dev newCommandQueue] autorelease]; }
    if (!src[0] || !src[1] || !src[2] || !dst[0] || (ndst > 1 && !dst[1]) || (ndst > 2 && !dst[2]) || (kind == 3 && !queue)) {
      madeira_vti_say(out, cap, "%ux%u, %s: no pixel buffers of format '%s'", w, h, names[kind], madeira_vti_fourcc(fourcc, four));
    } else {
      madeira_vti_paint(src[0], madeira_vti_bar_x(0, w, bar, step), bar);
      for (k = 1; k <= 10 && failed < 3; k++) {   /* ten pairs, with the buffers going round as they do in a game */
        static const double phase1[1] = { 0.5 }, phase3[3] = { 0.25, 0.5, 0.75 };
        const double *phase = n == 3 ? phase3 : phase1;
        int cur = (int)(k % MADEIRA_VTI_RING), prev = (int)((k - 1) % MADEIRA_VTI_RING), ok = 0;
        unsigned x0 = madeira_vti_bar_x(k - 1, w, bar, step), x1 = madeira_vti_bar_x(k, w, bar, step);
        NSMutableArray<NSNumber *> *phases = [NSMutableArray array];
        NSMutableArray<VTFrameProcessorFrame *> *dests = [NSMutableArray array];
        VTFrameProcessorFrame *sf, *pf;
        VTLowLatencyFrameInterpolationParameters *params;
        madeira_vti_paint(src[cur], x1, bar);
        sf = [[[VTFrameProcessorFrame alloc] initWithBuffer:src[cur] presentationTimeStamp:CMTimeMake((int64_t)k * 33333, 1000000)] autorelease];
        pf = [[[VTFrameProcessorFrame alloc] initWithBuffer:src[prev] presentationTimeStamp:CMTimeMake((int64_t)(k - 1) * 33333, 1000000)] autorelease];
        for (i = 0; i < n; i++) {
          VTFrameProcessorFrame *df = [[[VTFrameProcessorFrame alloc] initWithBuffer:dst[i]
                                          presentationTimeStamp:CMTimeMake((int64_t)(k - 1) * 33333 + (int64_t)(33333.0 * phase[i]), 1000000)] autorelease];
          if (df) { [dests addObject:df]; [phases addObject:@((float)phase[i])]; }
        }
        if (kind == 2) {   /* the enlarged copy of the frame itself is the last destination */
          VTFrameProcessorFrame *df = [[[VTFrameProcessorFrame alloc] initWithBuffer:dst[1] presentationTimeStamp:CMTimeMake((int64_t)k * 33333, 1000000)] autorelease];
          if (df) [dests addObject:df];
        }
        params = (sf && pf && (int)dests.count == ndst)
          ? [[[VTLowLatencyFrameInterpolationParameters alloc] initWithSourceFrame:sf previousFrame:pf interpolationPhase:phases destinationFrames:dests] autorelease] : nil;
        err = nil;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (params && kind == 3) {
          id<MTLCommandBuffer> cb = [queue commandBuffer];
          int waited = 0;
          @try {
            [proc processWithCommandBuffer:cb parameters:params];
            [cb commit];
            while (cb.status < MTLCommandBufferStatusCompleted && waited++ < 2000) usleep(1000);
            ok = cb.status == MTLCommandBufferStatusCompleted;
            if (!ok) snprintf(note, sizeof note, "; command buffer status %lu%s%s", (unsigned long)cb.status, cb.error ? ": " : "",
                              cb.error ? cb.error.localizedDescription.UTF8String : "");
          } @catch (NSException *ex) {
            snprintf(note, sizeof note, "; it raised %s", ex.name.UTF8String);
          }
        } else if (params) {
          ok = [proc processWithParameters:params error:&err];
          if (!ok) snprintf(note, sizeof note, "; %s", err ? err.localizedDescription.UTF8String : "no reason given");
        } else snprintf(note, sizeof note, "; the frames were not accepted");
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (!ok) { failed++; continue; }
        if (k > 2 && runs < 16) {   /* the first two pairs warm it up */
          ms[runs] = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
          if (ms[runs] > worst) worst = ms[runs];
          runs++;
        }
        if (x1 > x0)   /* not the pair where the bar wraps */
          for (i = 0; i < n; i++) {
            double want = ((double)x0 + ((double)x1 - (double)x0) * phase[i] + (double)bar / 2.0) * (double)scale, got = madeira_vti_find(dst[i]);
            if (got >= 0.0 && fabs(got - want) <= (double)(step * scale) / 4.0 + 2.0) good++; else bad++;
          }
      }
      [proc endSession];
      after = madeira_vti_footprint_mb();
      if (runs) {
        qsort(ms, (size_t)runs, sizeof ms[0], madeira_vti_cmp_double);
        madeira_vti_say(out, cap, "%ux%u, %s: works. Format '%s' (offered: %s), model loaded in %.0f ms, %.1f ms a pair (middle of %d; longest %.1f), "
                                  "bar in place in %d of %d pictures, memory +%lld MB%s",
                        w, h, names[kind], madeira_vti_fourcc(fourcc, four), list, load_ms, ms[runs / 2], runs, worst, good, good + bad,
                        (long long)after - (long long)before, failed ? note : "");
      } else {
        madeira_vti_say(out, cap, "%ux%u, %s: the session started (format '%s', %.0f ms) but no pair was processed%s", w, h, names[kind],
                        madeira_vti_fourcc(fourcc, four), load_ms, note);
      }
      proc = nil;
    }
    if (proc) [proc endSession];
    for (i = 0; i < MADEIRA_VTI_RING; i++) if (src[i]) CVPixelBufferRelease(src[i]);
    for (i = 0; i < 3; i++) if (dst[i]) CVPixelBufferRelease(dst[i]);
  }
  return started;
}
#endif
/* The whole ladder. Slow (tens of seconds: every line loads a model): call it from a background thread, not while a game
 * runs. out gets its lines, one a line (without a buffer they go to stderr). Returns how many lines of the ladder worked. */
int madeira_vti_probe(char *out, int cap) {
  int worked = 0;
  if (out && cap > 0) out[0] = 0;
#if MADEIRA_VTI_BUILT
  if (MADEIRA_VTI_AVAILABLE) {
    static const unsigned sizes[6][2] = { { 640, 360 }, { 960, 540 }, { 1280, 720 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 } };
    int kind, i;
    BOOL supported = [VTLowLatencyFrameInterpolationConfiguration isSupported];
    madeira_vti_say(out, cap, "VideoToolbox low-latency frame interpolation: %s on this device", supported ? "supported" : "NOT supported");
    if ([(id)[VTLowLatencyFrameInterpolationConfiguration class] respondsToSelector:@selector(maximumDimensions)]) {
      CMVideoDimensions most = [VTLowLatencyFrameInterpolationConfiguration maximumDimensions];
      madeira_vti_say(out, cap, "largest picture it says it takes: %dx%d", (int)most.width, (int)most.height);
    }
    if ([(id)[VTLowLatencyFrameInterpolationConfiguration class] respondsToSelector:@selector(minimumDimensions)]) {
      CMVideoDimensions least = [VTLowLatencyFrameInterpolationConfiguration minimumDimensions];
      madeira_vti_say(out, cap, "smallest picture it says it takes: %dx%d", (int)least.width, (int)least.height);
    }
    if (!supported) return 0;
    for (kind = 0; kind < 3; kind++) {
      int misses = 0;
      for (i = 0; i < 6 && misses < 2; i++) {   /* two sizes in a row that do not start: the larger ones are not tried */
        if (madeira_vti_probe_one(out, cap, sizes[i][0], sizes[i][1], kind)) { worked++; misses = 0; } else misses++;
      }
    }
    worked += madeira_vti_probe_one(out, cap, 1280, 720, 3);
    madeira_vti_say(out, cap, "done: %d line(s) worked", worked);
    return worked;
  }
#endif
  madeira_vti_say(out, cap, "VideoToolbox low-latency frame interpolation needs iOS 26 on a device");
  return 0;
}

static NTSTATUS
_MTLCommandBuffer_presentDrawable(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  if (wmtr_enabled()) {
    /* Presenting hands the drawable back to the host layer; without this the
     * pool leaks one a frame and acquisition eventually blocks forever. */
    struct rm_present a = { params->handle, params->arg };
    wmtr_call(RM_OP_PRESENT_DRAWABLE, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  if (madeira_pfx_proxy((id)params->arg) && !g_pfx_tls.deferred) {   /* madeira-bcd: present-fx: a stand-in is presented when this buffer is committed */
    madeira_pfx_defer((id<MTLCommandBuffer>)params->handle, (MadeiraPFXDrawable *)params->arg, 0, 0.0);
    return STATUS_SUCCESS;
  }
  madeira_app_wait_active("present");   /* madeira-bcd: pause while inactive */
  int mode = madeira_lsfg_present_mode(g_madeira_vsync_mode, atomic_load_explicit(&g_lsfg_shown, memory_order_relaxed),
                                       g_madeira_panel_hz);   /* madeira-bcd: lsfg pacing: the game's own mode unless frames are being added */
  {   /* madeira-bcd fps-gov (tools/patch-winemetal-fps-cap.py): the governor's frame cap, opt-in */
    extern unsigned long long ios_fps_cap_dxmt_pace(void);
    unsigned long long fps_cap_ns = ios_fps_cap_dxmt_pace();
    if (fps_cap_ns)
      ios_frame_limiter(fps_cap_ns);
  }
  /* ml1050: this call IS the frame boundary on the encode thread. */
  if (madeira_frame_hooks_on())
    ios_frame_encode_present(0);
  madeira_gt_note_present(params->handle);   /* madeira-bcd: gpu trace */
  madeira_fgl_idle();   /* madeira-bcd: frame generation, live control: switched off from the menu, its pictures are given back */
  /* Frame generation presents both frames itself (madeira_fg_present). */
  if (mode != 2 && madeira_fg_enabled() &&
      madeira_fg_present((id<MTLCommandBuffer>)params->handle, (id<CAMetalDrawable>)params->arg)) {
    madeira_log_present_cadence("presentFramegen", 0.0);
    return STATUS_SUCCESS;
  }
  if (madeira_pfx_proxy((id)params->arg)) {   /* madeira-bcd: present-fx: the picture goes into a real drawable now, and that is presented below */
    params->arg = (obj_handle_t)madeira_pfx_resolve((id<MTLCommandBuffer>)params->handle, (MadeiraPFXDrawable *)params->arg);
    if (!params->arg) return STATUS_SUCCESS;
  }
  if ((mode == 1 || mode == 3 || mode == 4) && madeira_present_limiter_enabled()) {
    /* Opt-in precise pacing: hold the producer to the deadline and then ask
     * for the next vblank with no minimum duration, so the cap is the
     * limiter's and the only quantisation left is the panel's own. */
    ios_frame_limiter(madeira_present_limit_to(mode == 3 ? (1.0 / 30.0) : mode == 4 ? (1.0 / 40.0) : (1.0 / 60.0)));
    madeira_log_present_cadence(mode == 3 ? "presentLimited30" : mode == 4 ? "presentLimited40" : "presentLimited60", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg];
  } else if (mode == 1) {
    madeira_log_present_cadence("presentDrawable60", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg
                                     afterMinimumDuration:(1.0 / 60.0)];
  } else if (mode == 3) {
    /* Device feedback (2026-09-15): a real 30fps cap, exact same mechanism
     * as the mode-1 60fps cap just above -- afterMinimumDuration holds the
     * drawable on THIS present path, so this is a genuine cap independent
     * of whatever CADisplayLink/ProMotionIntent is doing on the Swift side. */
    madeira_log_present_cadence("presentDrawable30", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg
                                     afterMinimumDuration:(1.0 / 30.0)];
  } else if (mode == 4) {
    /* The same at 40: the drawable pool gives back-pressure, so the game
     * itself runs at the cap. */
    madeira_log_present_cadence("presentDrawable40", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg
                                     afterMinimumDuration:(1.0 / 40.0)];
  } else if (mode == 2) {
    /* Frame-skip gating lives in _MetalLayer_nextDrawable (nil return);
     * only real, ≥18ms-spaced frames reach here. */
    madeira_log_present_cadence("presentRaw", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg];
  } else {
    madeira_log_present_cadence("presentDrawable", 0.0);
    [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_presentDrawableAfterMinimumDuration(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *params = obj;
  if (madeira_pfx_proxy((id)params->arg0)) {   /* madeira-bcd: present-fx: as in MTLCommandBuffer_presentDrawable */
    madeira_pfx_defer((id<MTLCommandBuffer>)params->handle, (MadeiraPFXDrawable *)params->arg0, 1, params->arg1);
    return STATUS_SUCCESS;
  }
  madeira_log_present_cadence("presentDrawableAfterMinDuration", params->arg1);
  madeira_gt_note_present(params->handle);   /* madeira-bcd: gpu trace */
  [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg0
                                   afterMinimumDuration:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFamily(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_SUPPORTS_FAMILY, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle supportsFamily:(MTLGPUFamily)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsBCTextureCompression(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_SUPPORTS_BC, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle supportsBCTextureCompression];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsTextureSampleCount(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_SUPPORTS_SAMPLE_COUNT, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle supportsTextureSampleCount:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_hasUnifiedMemory(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_DEVICE_UNIFIED_MEM, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle hasUnifiedMemory];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_sharedCaptureManager(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = (obj_handle_t)[MTLCaptureManager sharedCaptureManager];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_startCapture(void *obj) {
  struct unixcall_mtlcapturemanager_startcapture *params = obj;
  MTLCaptureDescriptor *desc = [[MTLCaptureDescriptor alloc] init];
  const struct WMTCaptureInfo *info = params->info.ptr;
  desc.destination = (MTLCaptureDestination)info->destination;
  desc.captureObject = (id)info->capture_object;
  NSString *path_str = [[NSString alloc] initWithCString:info->output_url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  desc.outputURL = url;
  [(MTLCaptureManager *)params->capture_manager startCaptureWithDescriptor:desc error:nil];
  [url release];
  [path_str release];
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_stopCapture(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(MTLCaptureManager *)params->handle stopCapture];
  return STATUS_SUCCESS;
}

#include <signal.h>

void
temp_handler(int signum) {
  fprintf(stderr, "received signal %d in temp_handler(), and it may cause problem!\n", signum);
}

static const int SIGNALS[] = {
    SIGHUP,
    SIGINT,
    SIGTERM,
    SIGUSR2,
    SIGILL,
    SIGTRAP,
    SIGABRT,
    SIGFPE,
    SIGBUS,
    SIGSEGV,
    SIGQUIT
#ifdef SIGSYS
    ,
    SIGSYS
#endif
#ifdef SIGXCPU
    ,
    SIGXCPU
#endif
#ifdef SIGXFSZ
    ,
    SIGXFSZ
#endif
#ifdef SIGEMT
    ,
    SIGEMT
#endif
    ,
    SIGUSR1
#ifdef SIGINFO
    ,
    SIGINFO
#endif
};

static NTSTATUS
_MTLDevice_newTemporalScaler(void *obj) {
  struct unixcall_mtldevice_newfxtemporalscaler *params = obj;
  MTLFXTemporalScalerDescriptor *desc = [[MTLFXTemporalScalerDescriptor alloc] init];
  const struct WMTFXTemporalScalerInfo *info = params->info.ptr;
  desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
  desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
  desc.depthTextureFormat = to_metal_pixel_format(info->depth_format);
  desc.motionTextureFormat = to_metal_pixel_format(info->motion_format);
  desc.inputWidth = info->input_width;
  desc.inputHeight = info->input_height;
  desc.outputWidth = info->output_width;
  desc.outputHeight = info->output_height;
  desc.inputContentMaxScale = info->input_content_max_scale;
  desc.inputContentMinScale = info->input_content_min_scale;
  desc.inputContentPropertiesEnabled = info->input_content_properties_enabled;
  #if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    desc.requiresSynchronousInitialization = info->requires_synchronous_initialization;
  }
  #endif
  desc.autoExposureEnabled = info->auto_exposure;

  struct sigaction old_action[sizeof(SIGNALS) / sizeof(int)], new_action;
  if (@available(macOS 16, *)) {} else {
    new_action.sa_handler = temp_handler;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &new_action, &old_action[i]);
  }

  params->ret = (obj_handle_t)[desc newTemporalScalerWithDevice:(id<MTLDevice>)params->device];

  if (@available(macOS 16, *)) {} else {
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &old_action[i], NULL);
  }

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSpatialScaler(void *obj) {
  struct unixcall_mtldevice_newfxspatialscaler *params = obj;
  MTLFXSpatialScalerDescriptor *desc = [[MTLFXSpatialScalerDescriptor alloc] init];
  const struct WMTFXSpatialScalerInfo *info = params->info.ptr;
  desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
  desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
  desc.inputWidth = info->input_width;
  desc.inputHeight = info->input_height;
  desc.outputWidth = info->output_width;
  desc.outputHeight = info->output_height;
  params->ret = (obj_handle_t)[desc newSpatialScalerWithDevice:(id<MTLDevice>)params->device];
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeTemporalScale(void *obj) {
  struct unixcall_mtlcommandbuffer_temporal_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXTemporalScaler> scaler = (id<MTLFXTemporalScaler>)params->scaler;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.depthTexture = (id<MTLTexture>)params->depth;
  scaler.motionTexture = (id<MTLTexture>)params->motion;
  scaler.exposureTexture = (id<MTLTexture>)params->exposure;
  scaler.fence = (id<MTLFence>)params->fence;
  const struct WMTFXTemporalScalerProps *props = params->props.ptr;
  scaler.inputContentWidth = props->input_content_width;
  scaler.inputContentHeight = props->input_content_height;
  scaler.reset = props->reset;
  scaler.depthReversed = props->depth_reversed;
  scaler.motionVectorScaleX = props->motion_vector_scale_x;
  scaler.motionVectorScaleY = props->motion_vector_scale_y;
  scaler.jitterOffsetX = props->jitter_offset_x;
  scaler.jitterOffsetY = props->jitter_offset_y;
  scaler.preExposure = props->pre_exposure;
  [scaler encodeToCommandBuffer:cmdbuf];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeSpatialScale(void *obj) {
  struct unixcall_mtlcommandbuffer_spatial_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)params->scaler;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.fence = (id<MTLFence>)params->fence;
  [scaler encodeToCommandBuffer:cmdbuf];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_string(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [NSString stringWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_alloc_init(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [[NSString alloc] initWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_instance(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret =
      (obj_handle_t)((id(*)(id, SEL))objc_msgSend)(objc_lookUpClass("_CADeveloperHUDProperties"), @selector(instance));
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_addLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_uint64_ret *params = obj;
  params->ret = ((bool (*)(id, SEL, id, id)
  )objc_msgSend)((id)params->handle, @selector(addLabel:after:), (id)params->arg0, (id)params->arg1);
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_updateLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_noret *params = obj;
  ((void (*)(id, SEL, id, id)
  )objc_msgSend)((id)params->handle, @selector(updateLabel:value:), (id)params->arg0, (id)params->arg1);
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_remove(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  ((void (*)(id, SEL, id))objc_msgSend)((id)params->handle, @selector(remove:), (id)params->arg);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_texture(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    /* Already known from the nextDrawable reply -- no round trip needed. */
    params->ret = wmtr_pair_texture(params->handle);
    if (!params->ret)
      fprintf(stderr, "[wmt-remote] texture asked for an unknown drawable 0x%llx\n",
              (unsigned long long)params->handle);
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<CAMetalDrawable>)params->handle texture];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_nextDrawable(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_ret_drawable r;
    params->ret = 0;
    if (wmtr_call(RM_OP_NEXT_DRAWABLE, 0, 0, &r, sizeof r, 0) == RM_OK && r.drawable) {
      wmtr_pair_record(r.drawable, r.texture);
      params->ret = r.drawable;
    } else {
      /* Silent before. A frame with no drawable is drawn nowhere and shows as
       * a black flash, so it has to be counted rather than inferred. */
      static unsigned long missed;
      if (++missed <= 4 || (missed % 256) == 0)
        fprintf(stderr, "[wmt-remote] no drawable from the host (%lu times) -- this frame "
                        "will be blank\n", missed);
    }
    return STATUS_SUCCESS;
  }
  /* iOS-Madeira 2026-07-05 RAW mode (mode 2): the mailbox skip lives HERE,
   * before any drawable is consumed. First attempt gated at the
   * presentDrawable thunk — too late: every game frame had already
   * acquired a drawable, and PRESENTED drawables are held until vsync,
   * so a hot-capped 60Hz panel exhausted the 3-drawable pool and
   * throttled "unlocked" RAW right back to 60 (observed 02:35 run).
   * Returning nil here = no drawable touched, no block anywhere; the
   * PE side (Presenter::encodeCommands / flushCommands) skips the blit
   * and present on nil. Real acquires are spaced ≥18ms so presented
   * drawables can never exhaust the pool even on a 60Hz-capped panel.
   * Skipped frames tick the present counter so the FPS overlay shows
   * TRUE game rate. */
  if (g_madeira_vsync_mode == 2) {
    static struct timespec last_acquire; /* encode-thread only */
    struct timespec now;
    double since;
    clock_gettime(CLOCK_MONOTONIC, &now);
    since = (now.tv_sec - last_acquire.tv_sec) + (now.tv_nsec - last_acquire.tv_nsec) / 1e9;
    if (since < 0.018) {
      params->ret = 0;
      if (madeira_frame_hooks_on())
        ios_frame_encode_present(1);   /* ml1050: a frame that reaches no glass */
      madeira_log_present_cadence("presentSkipped", 0.0);
      return STATUS_SUCCESS;
    }
    last_acquire = now;
  }
  /* 2026-07-03: measure blocking time. When queued presentations never
   * complete (render server not compositing the layer), all 3 pool
   * drawables stay owned by the presentation queue and this call blocks
   * its full 1s timeout — the observed ~1 present/s black-screen pacing. */
  if (madeira_pfx_on()) {   /* madeira-bcd: present-fx: a picture of the game's size stands in for the drawable until the frame is committed */
    id pfx_stand_in = nil;
    int pfx_how = madeira_pfx_next((CAMetalLayer *)params->handle, &pfx_stand_in);
    if (pfx_how) {
      params->ret = pfx_how > 0 ? (obj_handle_t)pfx_stand_in : 0;
      return STATUS_SUCCESS;
    }
  }
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  params->ret = (obj_handle_t)[(CAMetalLayer *)params->handle nextDrawable];
  clock_gettime(CLOCK_MONOTONIC, &t1);
  double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
  /* ml1050: THE number that separates "the pipeline is slow" from "the display
   * is holding the producer". A drawable pool that is never exhausted reports
   * near zero here; a producer parked waiting for the compositor to hand a
   * drawable back reports the remainder of a refresh interval, every frame. */
  if (madeira_frame_hooks_on())
    ios_frame_drawable_wait((unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000000ll
                                                 + (t1.tv_nsec - t0.tv_nsec)));
  static _Atomic uint64_t nd_total = 0, nd_slow = 0;
  uint64_t n = atomic_fetch_add_explicit(&nd_total, 1, memory_order_relaxed) + 1;
  if (ms > 50.0) {
    uint64_t s = atomic_fetch_add_explicit(&nd_slow, 1, memory_order_relaxed) + 1;
    if (s <= 16 || (s % 64) == 0)
      dprintf(STDERR_FILENO, "[iOS DXMT] nextDrawable #%llu BLOCKED %.0fms (nil=%d slow_total=%llu)\n",
              (unsigned long long)n, ms, params->ret == 0, (unsigned long long)s);
  } else if (n <= 8) {
    dprintf(STDERR_FILENO, "[iOS DXMT] nextDrawable #%llu took %.2fms\n", (unsigned long long)n, ms);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFXSpatialScaler(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [MTLFXSpatialScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFXTemporalScaler(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [MTLFXTemporalScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setProps(void *obj) {
  struct unixcall_generic_obj_constptr_noret *params = obj;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTLayerProps)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->handle; w->info_len = sizeof(struct WMTLayerProps); w->extra_count = 0;
    memcpy(buf + sizeof *w, params->arg.ptr, sizeof(struct WMTLayerProps));
    wmtr_call(RM_OP_LAYER_SET_PROPS, buf, sizeof buf, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  const struct WMTLayerProps *props = params->arg.ptr;
  execute_on_main(^{
    layer.device = (id<MTLDevice>)props->device;
    layer.opaque = props->opaque;
    layer.framebufferOnly = madeira_fg_enabled() ? NO : props->framebuffer_only;   /* frame generation reads the drawable */
    layer.contentsScale = props->contents_scale;
#if !TARGET_OS_IOS
    layer.displaySyncEnabled = props->display_sync_enabled;
#endif
    layer.drawableSize = madeira_pfx_layer_size(layer, props->drawable_width, props->drawable_height);   /* madeira-bcd: present-fx: the enlarged size where it upscales; else the size given, as before */
    layer.pixelFormat = to_metal_pixel_format(props->pixel_format);
  });
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_getProps(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  if (wmtr_enabled()) {
    struct WMTLayerProps got;
    if (wmtr_call(RM_OP_LAYER_GET_PROPS, 0, 0, &got, sizeof got, 0) == RM_OK) {
      /* The device stays the guest's own handle: the host's layer.device is a
       * host object and returning it would put an untagged id in guest hands. */
      obj_handle_t keep = ((struct WMTLayerProps *)params->arg.ptr)->device;
      memcpy(params->arg.ptr, &got, sizeof got);
      ((struct WMTLayerProps *)params->arg.ptr)->device = keep;
    }
    return STATUS_SUCCESS;
  }
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  struct WMTLayerProps *props = params->arg.ptr;
  props->device = (obj_handle_t)layer.device;
  props->opaque = layer.opaque;
  props->framebuffer_only = layer.framebufferOnly;
  props->contents_scale = layer.contentsScale;
#if TARGET_OS_IOS
  /* ml1140: WSI window extents are Windows pixels, not UIKit points. Applying
   * the phone's 3x scale again made a 720p present render into a 4K drawable.
   * Core Animation already maps that drawable onto the host view in points.
   * Keep the correction at the iOS boundary so macOS Retina is unchanged.
   *
   * MADEIRA_PRESENT_PIXELS is a per-caller switch (madeira_switch_for_caller):
   * on by default for 32-bit callers only, so a 64-bit caller keeps the
   * layer's own contents scale unless it is set. */
  {
    int enabled = madeira_switch_for_caller("MADEIRA_PRESENT_PIXELS");
    static _Atomic int announced;
    if (enabled && !atomic_exchange_explicit(&announced, 1, memory_order_relaxed))
      fprintf(stderr, "[present-size] ml1140 guest-pixels host-scale=%.1f (MADEIRA_PRESENT_PIXELS=0 reverts)\n",
              (double)layer.contentsScale);
    if (enabled) props->contents_scale = 1.0;
  }
  props->display_sync_enabled = true; /* iOS always syncs to display refresh. */
#else
  props->display_sync_enabled = layer.displaySyncEnabled;
#endif
  props->drawable_height = layer.drawableSize.height;
  props->drawable_width = layer.drawableSize.width;
  madeira_pfx_virtual_size(layer, &props->drawable_width, &props->drawable_height);   /* madeira-bcd: present-fx: the size the game's side asked for */
  props->pixel_format = layer.pixelFormat;
  return STATUS_SUCCESS;
}

typedef struct macdrv_opaque_metal_device *macdrv_metal_device;
typedef struct macdrv_opaque_metal_view *macdrv_metal_view;
typedef struct macdrv_opaque_metal_layer *macdrv_metal_layer;
typedef struct macdrv_opaque_view *macdrv_view;
typedef struct macdrv_opaque_window *macdrv_window;
typedef struct macdrv_opaque_window_data *macdrv_window_data;
typedef struct opaque_window_surface *window_surface;
typedef struct opaque_HWND *HWND;
struct macdrv_win_data {
  HWND hwnd; /* hwnd that this private data belongs to */
  macdrv_window cocoa_window;
  macdrv_view cocoa_view;
  macdrv_view client_cocoa_view;
};

struct macdrv_functions_t {
  void (*macdrv_init_display_devices)(BOOL);
  struct macdrv_win_data *(*get_win_data)(HWND hwnd);
  void (*release_win_data)(struct macdrv_win_data *data);
  macdrv_window (*macdrv_get_cocoa_window)(HWND hwnd, BOOL require_on_screen);
  macdrv_metal_device (*macdrv_create_metal_device)(void);
  void (*macdrv_release_metal_device)(macdrv_metal_device d);
  macdrv_metal_view (*macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d);
  macdrv_metal_layer (*macdrv_view_get_metal_layer)(macdrv_metal_view v);
  void (*macdrv_view_release_metal_view)(macdrv_metal_view v);
  void (*on_main_thread)(dispatch_block_t b);
};

static NTSTATUS
_CreateMetalViewFromHWND(void *obj) {
  struct unixcall_create_metal_view_from_hwnd *params = obj;
  if (wmtr_enabled()) {
    /* The HWND names a window in the GUEST's windowing system and is not sent.
     * The surface that gets presented is the host's own layer, which is what
     * the guest actually needs in order to acquire drawables. */
    struct rm_arg_handle a = { params->device };
    struct rm_ret_view r;
    if (wmtr_call(RM_OP_CREATE_VIEW, &a, sizeof a, &r, sizeof r, 0) == RM_OK) {
      params->ret_view = r.view;
      params->ret_layer = r.layer;
    } else {
      params->ret_view = 0; params->ret_layer = 0;
      fprintf(stderr, "[wmt-remote] host refused to bind a view\n");
    }
    return STATUS_SUCCESS;
  }

  struct macdrv_win_data *(*pfn_get_win_data)(HWND hwnd) = NULL;
  void (*pfn_release_win_data)(struct macdrv_win_data *data) = NULL;
  macdrv_metal_view (*pfn_macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d) = NULL;
  macdrv_metal_layer (*pfn_macdrv_view_get_metal_layer)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_get_win_data = macdrv_functions->get_win_data;
    pfn_release_win_data = macdrv_functions->release_win_data;
    pfn_macdrv_view_create_metal_view = macdrv_functions->macdrv_view_create_metal_view;
    pfn_macdrv_view_get_metal_layer = macdrv_functions->macdrv_view_get_metal_layer;
  } else {
    pfn_get_win_data = dlsym(RTLD_DEFAULT, "get_win_data");
    pfn_release_win_data = dlsym(RTLD_DEFAULT, "release_win_data");
    pfn_macdrv_view_create_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_create_metal_view");
    pfn_macdrv_view_get_metal_layer = dlsym(RTLD_DEFAULT, "macdrv_view_get_metal_layer");
  }

  if (pfn_get_win_data && pfn_release_win_data && pfn_macdrv_view_create_metal_view &&
      pfn_macdrv_view_get_metal_layer) {
    struct macdrv_win_data *win_data = pfn_get_win_data((HWND)params->hwnd);
    macdrv_metal_view view =
        pfn_macdrv_view_create_metal_view(win_data->client_cocoa_view, (macdrv_metal_device)params->device);
    params->ret_view = (obj_handle_t)view;
    if (view) {
      params->ret_layer = (obj_handle_t)pfn_macdrv_view_get_metal_layer(view);
    }
    pfn_release_win_data(win_data);
  }

  return STATUS_SUCCESS;
}

static NTSTATUS
_ReleaseMetalView(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    wmtr_call(RM_OP_RELEASE_VIEW, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }

  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_macdrv_view_release_metal_view = macdrv_functions->macdrv_view_release_metal_view;
  } else {
    pfn_macdrv_view_release_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_release_metal_view");
  }

  if (pfn_macdrv_view_release_metal_view)
    pfn_macdrv_view_release_metal_view((macdrv_metal_view)params->handle);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Initialize(void *args) {
  struct sm50_initialize_params *params = args;

  params->ret =
      SM50Initialize(params->bytecode, params->bytecode_size, params->shader, params->reflection, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Destroy(void *args) {
  struct sm50_destroy_params *params = args;

  SM50Destroy(params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Compile(void *args) {
  struct sm50_compile_params *params = args;

  params->ret = SM50Compile(params->shader, params->args, params->func_name, params->bitcode, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params *params = args;

  SM50GetCompiledBitcode(params->bitcode, params->data_out);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50DestroyBitcode(void *args) {
  struct sm50_destroy_bitcode_params *params = args;

  SM50DestroyBitcode(params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, params->buffer, params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50FreeError(void *args) {
  struct sm50_free_error_params *params = args;

  SM50FreeError(params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params *params = args;

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, params->hull_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params *params = args;

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, params->domain_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params *params = args;

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, params->vertex_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params *params = args;

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, params->geometry_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandEncoder_setLabel(void *args) {
  struct unixcall_generic_obj_obj_noret *params = args;
  if (wmtr_enabled()) {
    /* The label is a GUEST-LOCAL NSString (NSString_* stays local), so its
     * bytes travel; the encoder handle is already a host handle. */
    const char *lbl = params->arg ? [(NSString *)params->arg UTF8String] : NULL;
    size_t n = lbl ? strlen(lbl) : 0;
    if (n && n < 512) {
      uint8_t buf[sizeof(struct rm_arg_handle) + 512];
      struct rm_arg_handle *a = (void *)buf;
      a->handle = params->handle;
      memcpy(buf + sizeof *a, lbl, n);
      wmtr_call(RM_OP_SET_LABEL, buf, (uint32_t)(sizeof *a + n), 0, 0, 0);
    }
    return STATUS_SUCCESS;
  }
  [(id<MTLCommandEncoder>)params->handle setLabel:(NSString *)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_setShouldMaximizeConcurrentCompilation(void *args) {
  struct unixcall_generic_obj_uint64_noret *params = args;
  /* Skipped on iOS below because the selector raises there -- but in remote
   * mode the device lives on macOS, where it is both valid and useful. */
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    wmtr_call(RM_OP_DEVICE_SET_MAXCC, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
#if !TARGET_OS_IOS
  [(id<MTLDevice>)params->handle setShouldMaximizeConcurrentCompilation:(BOOL)params->arg];
#else
  /* setShouldMaximizeConcurrentCompilation: is macOS-only — iOS MTLDevice
   * raises an ObjC exception if we call it. Skip. */
  (void)params;
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params *params = args;
  SM50GetArgumentsInfo(params->shader, params->constant_buffers, params->arguments);
  return STATUS_SUCCESS;
}

/* DXSO (D3D9 shader model 1.x-3.x) compilation, slots 145-149.  Like the
 * SM50 family this is a CPU-only translator: it takes and returns plain
 * memory and touches no Metal object, so it stays on whichever machine runs
 * the guest and is deliberately not remote-guarded. */

static NTSTATUS
thunk_DXSOInitialize(void *args) {
  struct dxso_initialize_params *params = args;

  params->ret = DXSOInitialize(params->bytecode, params->bytecode_size, params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSODestroy(void *args) {
  struct dxso_destroy_params *params = args;

  DXSODestroy(params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSOCompile(void *args) {
  struct dxso_compile_params *params = args;

  params->ret = DXSOCompile(params->shader, params->args, params->func_name, params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSOGetCompiledBitcode(void *args) {
  struct dxso_get_compiled_bitcode_params *params = args;

  DXSOGetCompiledBitcode(params->bitcode, params->data_out);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSODestroyBitcode(void *args) {
  struct dxso_destroy_bitcode_params *params = args;

  DXSODestroyBitcode(params->bitcode);

  return STATUS_SUCCESS;
}

/* MADEIRA, WOW64_DESIGN.md sections 2 and 7 ("shifted guest window").
 *
 * On iOS a 32-bit pseudo-process cannot own the low 4 GB: XNU forces a 4 GB
 * __PAGEZERO, so nothing is ever mapped below 4 GB.  Instead each 32-bit
 * pseudo-process gets a guest window -- one reserved host range [B, B+4G) --
 * and guest address `a` (what the x86 code sees, always < 4 GB) lives at host
 * address B + a.
 *
 * An entry of __wine_unix_call_wow64_funcs receives its OUTER `args` pointer
 * already converted by the WoW64 CPU module, but every pointer EMBEDDED in
 * that 32-bit block is still a GUEST address.  Upstream's UInt32ToPtr is a
 * bare zero-extension, which is correct only under the classic WoW64 identity
 * guest == host.  Here it would produce a sub-4 GB address that is not mapped
 * at all, so the base has to be added.  That makes this function the DXMT
 * counterpart of ios_wow_host_ptr() in build/ntdll-unix/ios_wow.h, and it is
 * the single conversion point for all 22 of its call sites in the thunk32_*
 * handlers below.
 *
 * ios_wow_base() is defined in ntdll's unix side (build/ntdll-unix/
 * virtual_ios.c, declared in ios_wow.h).  DXMT's unix half is statically
 * linked into the very same binary -- libdxmt_combined.a inside Madeira.app --
 * so the symbol resolves at link time with no new dependency.  It returns 0
 * for a process that has no guest window, which collapses this back to the
 * plain zero-extension: a 64-bit caller reaching here, and every non-iOS
 * build, behave exactly as before.  NULL is preserved in both directions. */
#if TARGET_OS_IOS
extern unsigned long ios_wow_base(void);
#endif

static inline void *
UInt32ToPtr(uint32_t v) {
#if TARGET_OS_IOS
  return v ? (void *)(ios_wow_base() + (uint64_t)v) : NULL;
#else
  return (void *)(uint64_t)v;
#endif
}

/* The reverse direction: a host pointer written back into a field that a
 * 32-bit caller will read.  The field is a WMTMemoryPointer (8 bytes on both
 * sides: `void *ptr` plus a `uint32_t high_part` that the i386 side forces to
 * 0), so storing the guest address as a pointer value leaves the high half
 * zero, which is what the i386 accessor asserts on. */
static inline void *
PtrToUInt32Ptr(void *host) {
#if TARGET_OS_IOS
  return host ? (void *)(uint64_t)(uint32_t)((unsigned long)host - ios_wow_base()) : NULL;
#else
  return (void *)(uint64_t)(uint32_t)(uintptr_t)host;
#endif
}

#ifndef DXMT_NATIVE

static NTSTATUS
thunk32_SM50Initialize(void *args) {
  struct sm50_initialize_params32 *params = args;

  params->ret = SM50Initialize(
      UInt32ToPtr(params->bytecode), params->bytecode_size, UInt32ToPtr(params->shader),
      UInt32ToPtr(params->reflection), UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_output_slots;
  uint32_t num_elements;
  uint32_t strides[4];
  uint32_t elements;
};

struct SM50_SHADER_COMMON_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_METAL_VERSION metal_version;
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORAMT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  uint32_t unorm_output_reg_mask;
};

struct SM50_SHADER_GS_PASS_THROUGH_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
};

void
sm50_compilation_argument32_convert(
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *first_arg, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32
) {
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *last_arg = first_arg;

  first_arg->type = SM50_SHADER_ARGUMENT_TYPE_MAX;
  first_arg->next = NULL;

  while (args32) {
    switch (args32->type) {
    case SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT: {
      struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA32 *src = (void *)args32;
      struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA *data =
          malloc(sizeof(struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->num_output_slots = src->num_output_slots;
      data->num_elements = src->num_elements;
      data->strides[0] = src->strides[0];
      data->strides[1] = src->strides[1];
      data->strides[2] = src->strides[2];
      data->strides[3] = src->strides[3];
      data->elements = UInt32ToPtr(src->elements);
      break;
    }
    case SM50_SHADER_COMMON: {
      struct SM50_SHADER_COMMON_DATA32 *src = (void *)args32;
      struct SM50_SHADER_COMMON_DATA *data = malloc(sizeof(struct SM50_SHADER_COMMON_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->metal_version = src->metal_version;
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_PIXEL_SHADER_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_PIXEL_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->unorm_output_reg_mask = src->unorm_output_reg_mask;
      data->disable_depth_output = src->disable_depth_output;
      data->sample_mask = src->sample_mask;
      data->dual_source_blending = src->dual_source_blending;
      break;
    }
    case SM50_SHADER_IA_INPUT_LAYOUT: {
      struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 *src = (void *)args32;
      struct SM50_SHADER_IA_INPUT_LAYOUT_DATA *data = malloc(sizeof(struct SM50_SHADER_IA_INPUT_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->slot_mask = src->slot_mask;
      data->index_buffer_format = src->index_buffer_format;
      data->num_elements = src->num_elements;
      data->elements = UInt32ToPtr(src->elements);
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      struct SM50_SHADER_GS_PASS_THROUGH_DATA32 *src = (void *)args32;
      struct SM50_SHADER_GS_PASS_THROUGH_DATA *data = malloc(sizeof(struct SM50_SHADER_GS_PASS_THROUGH_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->Data = src->Data;
      data->RasterizationDisabled = src->RasterizationDisabled;
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->strip_topology = src->strip_topology;
      break;
    }
    case SM50_SHADER_PSO_TESSELLATOR: {
      struct SM50_SHADER_PSO_TESSELLATOR_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_TESSELLATOR_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_TESSELLATOR_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->max_potential_tess_factor = src->max_potential_tess_factor;
      break;
    }
    case SM50_SHADER_ARGUMENT_TYPE_MAX:
      break;
    }
    args32 = UInt32ToPtr(args32->next);
  }
}

void
sm50_compilation_argument32_free(struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *first_arg) {
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *arg = first_arg->next;

  while (arg) {
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *next = arg->next;
    free(arg);
    arg = next;
  }
}

static NTSTATUS
thunk32_SM50Compile(void *args) {
  struct sm50_compile_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50Compile(
      params->shader, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params32 *params = args;

  SM50GetCompiledBitcode(params->bitcode, UInt32ToPtr(params->data_out));

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params32 *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, UInt32ToPtr(params->buffer), params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->hull_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->domain_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->vertex_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->geometry_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params32 *params = args;

  SM50GetArgumentsInfo(params->shader, UInt32ToPtr(params->constant_buffers), UInt32ToPtr(params->arguments));

  return STATUS_SUCCESS;
}
/* MADEIRA (WOW64_DESIGN.md section 7): imported from dacevedo12/dxmt
 * tag v0.4-d3d9 (LGPL-2.1-or-later, see dxmt/LICENSE-MADEIRA.md).
 * Unchanged except that UInt32ToPtr above is the guest-window conversion
 * (+B) on iOS rather than a bare zero-extension, which is what makes the
 * embedded `elements` / `next` / bytecode pointers usable here. */
/* DXSO compilation argument chain: same shape as SM50's 32-bit
   chain conversion (sm50_compilation_argument32_convert). DXSO has
   its own enum + struct family so the d3d9 caller picks the right
   types at compile time, but the wire-form is byte-identical to
   SM50's so we reuse the same UInt32ToPtr unpack pattern. The IA
   layout's `elements` pointer points at app-side memory: already
   in the wow64 32-bit address space: so it round-trips through
   UInt32ToPtr without further translation. */
struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum DXSO_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
  uint32_t position_transformed;
  uint32_t vs_float_const_count;
};

struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t alpha_test_func;
  uint32_t dual_source_blending;
  uint32_t flat_shading;
  uint32_t emit_sample_mask;
  uint32_t unorm_output_reg_mask;
};

struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint8_t kinds[16];
};

struct DXSO_SHADER_PS_POINT_SPRITE_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct DXSO_SHADER_PS_FOG_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t mode;
  uint32_t coord_is_w;
};

struct DXSO_SHADER_FFP_KEY_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t kind;
  uint32_t has_diffuse;
  uint32_t has_texcoord0;
  uint32_t has_specular;
  uint32_t tex0_mode;
  uint32_t stages[8][3];
  uint32_t point_size;
  uint32_t point_sprite;
  uint32_t point_scale;
  uint32_t texcoord_mask;
  uint32_t texcoord_transform_key;
  uint32_t lighting_key;
  uint32_t fog_vertex_mode;
  uint32_t vertex_blend;
  uint32_t texgen_key;
  uint32_t texcoord_index_key;
  uint32_t sampler_kind_key;
  uint32_t flat_shading;
  uint32_t point_size_per_vertex;
  uint32_t decl_has_diffuse;
  uint32_t range_fog;
  uint32_t emit_sample_mask;
};

struct DXSO_SHADER_VS_POINT_SIZE_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
};



void
dxso_compilation_argument32_convert(
    struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *first_arg, struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 *args32
) {
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *last_arg = first_arg;

  first_arg->type = DXSO_SHADER_ARGUMENT_TYPE_MAX;
  first_arg->next = NULL;

  while (args32) {
    /* Make an unhandled arg type a hard error, not a silent drop: a new
       DXSO_SHADER_* value added to the enum and the 64-bit caller but not to
       this 32-bit converter would otherwise vanish on WoW64 only (the exact
       shape of the historical alpha-test arg-drop). -Wswitch already flags it;
       promote just this switch to an error so the build catches it. */
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
    switch (args32->type) {
    case DXSO_SHADER_IA_INPUT_LAYOUT: {
      struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA *data = malloc(sizeof(struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->index_buffer_format = src->index_buffer_format;
      data->slot_mask = src->slot_mask;
      data->num_elements = src->num_elements;
      data->elements = UInt32ToPtr(src->elements);
      data->position_transformed = src->position_transformed;
      data->vs_float_const_count = src->vs_float_const_count;
      break;
    }
    case DXSO_SHADER_PSO_PIXEL_SHADER: {
      struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA *data = malloc(sizeof(struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->alpha_test_func = src->alpha_test_func;
      data->dual_source_blending = src->dual_source_blending;
      data->flat_shading = src->flat_shading;
      data->emit_sample_mask = src->emit_sample_mask;
      data->unorm_output_reg_mask = src->unorm_output_reg_mask;
      break;
    }
    case DXSO_SHADER_PS_SAMPLER_LAYOUT: {
      struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      memcpy(data->kinds, src->kinds, sizeof(data->kinds));
      break;
    }
    case DXSO_SHADER_PS_POINT_SPRITE: {
      struct DXSO_SHADER_PS_POINT_SPRITE_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_POINT_SPRITE_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_PS_POINT_SPRITE;
      break;
    }
    case DXSO_SHADER_FFP_KEY: {
      struct DXSO_SHADER_FFP_KEY_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_FFP_KEY_DATA *data = malloc(sizeof(struct DXSO_SHADER_FFP_KEY_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_FFP_KEY;
      data->kind = src->kind;
      data->has_diffuse = src->has_diffuse;
      data->has_texcoord0 = src->has_texcoord0;
      data->has_specular = src->has_specular;
      data->tex0_mode = src->tex0_mode;
      memcpy(data->stages, src->stages, sizeof(data->stages));
      data->point_size = src->point_size;
      data->point_sprite = src->point_sprite;
      data->point_scale = src->point_scale;
      data->texcoord_mask = src->texcoord_mask;
      data->texcoord_transform_key = src->texcoord_transform_key;
      data->lighting_key = src->lighting_key;
      data->fog_vertex_mode = src->fog_vertex_mode;
      data->vertex_blend = src->vertex_blend;
      data->texgen_key = src->texgen_key;
      data->texcoord_index_key = src->texcoord_index_key;
      data->sampler_kind_key = src->sampler_kind_key;
      data->flat_shading = src->flat_shading;
      data->point_size_per_vertex = src->point_size_per_vertex;
      data->decl_has_diffuse = src->decl_has_diffuse;
      data->range_fog = src->range_fog;
      data->emit_sample_mask = src->emit_sample_mask;
      break;
    }
    case DXSO_SHADER_VS_POINT_SIZE: {
      struct DXSO_SHADER_VS_POINT_SIZE_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_VS_POINT_SIZE_DATA *data = malloc(sizeof(struct DXSO_SHADER_VS_POINT_SIZE_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_VS_POINT_SIZE;
      (void)src;
      break;
    }
    case DXSO_SHADER_PS_BUMP_ENV:
      /* Reserved: bump-env now rides the shared PS uniform tail, so the
         host never emits this arg. Skip it if an older caller does. */
      break;
    case DXSO_SHADER_PS_FOG: {
      struct DXSO_SHADER_PS_FOG_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PS_FOG_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_FOG_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_PS_FOG;
      data->mode = src->mode;
      data->coord_is_w = src->coord_is_w;
      break;
    }
    case DXSO_SHADER_ARGUMENT_TYPE_MAX:
      break;
    }
#pragma GCC diagnostic pop
    args32 = UInt32ToPtr(args32->next);
  }
}

void
dxso_compilation_argument32_free(struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *first_arg) {
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *arg = first_arg->next;

  while (arg) {
    struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *next = arg->next;
    free(arg);
    arg = next;
  }
}

static NTSTATUS
thunk32_DXSOInitialize(void *args) {
  struct dxso_initialize_params32 *params = args;

  params->ret = DXSOInitialize(
      UInt32ToPtr(params->bytecode), params->bytecode_size, UInt32ToPtr(params->shader)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_DXSOGetCompiledBitcode(void *args) {
  struct dxso_get_compiled_bitcode_params32 *params = args;

  DXSOGetCompiledBitcode(params->bitcode, UInt32ToPtr(params->data_out));

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_DXSOCompile(void *args) {
  struct dxso_compile_params32 *params = args;
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->args);
  dxso_compilation_argument32_convert(&first_arg, args32);

  params->ret = DXSOCompile(
      params->shader, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode)
  );

  dxso_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

#endif /* DXMT_NATIVE */

/* madeira-bcd: gpu-error info (night round 2026-11-11, T3 S14: Sekiro's 10-33 s GPU recovery stalls, every buffer an InnocentVictim and the culprit in no log):
 * one line for the first 8 failed command buffers (then every 64th) with what tells a victim from a culprit. Reads only. */
static void
madeira_gpu_error_note(id<MTLCommandBuffer> cb, NSError *err) {
  static unsigned total, victims;
  static uint64_t first_ns;
  unsigned n = __atomic_add_fetch(&total, 1, __ATOMIC_RELAXED);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (n == 1)
    first_ns = now;
  @autoreleasepool {
    NSString *text = [err localizedDescription];
    NSError *under = [[err userInfo] objectForKey:NSUnderlyingErrorKey];
    int victim = [text rangeOfString:@"InnocentVictim"].location != NSNotFound;
    unsigned v = victim ? __atomic_add_fetch(&victims, 1, __ATOMIC_RELAXED) : __atomic_load_n(&victims, __ATOMIC_RELAXED);
    if (n > 8 && (n & 63) != 0)
      return;
    NSProcessInfoThermalState th = [[NSProcessInfo processInfo] thermalState];
    const char *ths = th == NSProcessInfoThermalStateNominal ? "nominal" : th == NSProcessInfoThermalStateFair ? "fair"
                      : th == NSProcessInfoThermalStateSerious ? "serious" : "critical";
    NSString *label = [cb label];
    fprintf(stderr, "[gpu-error] madeira-bcd #%u (%s): code=%ld domain=%s underlying=%ld label=%s gpu=[%.3f,%.3f] kernel=[%.3f,%.3f] "
            "thermal=%s low-power=%d errors=%u victims=%u since-first=%.1fs\n",
            n, victim ? "victim" : "other", (long)[err code], [[err domain] UTF8String] ? [[err domain] UTF8String] : "?",
            under ? (long)[under code] : -1L, label && [label length] ? [label UTF8String] : "(none)",
            [cb GPUStartTime], [cb GPUEndTime], [cb kernelStartTime], [cb kernelEndTime], ths,
            (int)[[NSProcessInfo processInfo] isLowPowerModeEnabled], n, v, (double)(now - first_ns) / 1e9);
  }
}

static NTSTATUS
_MTLCommandBuffer_error(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  NSError *err = [(id<MTLCommandBuffer>)params->handle error];
  params->ret = (obj_handle_t)err;
  if (err)
    madeira_gpu_error_note((id<MTLCommandBuffer>)params->handle, err);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_logs(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle logs];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLogContainer_enumerate(void *obj) {
  struct unixcall_enumerate *params = obj;
  uint64_t count = 0;
  uint64_t read = 0;
  id *buffer = params->buffer.ptr;
  for (id _ in (id<MTLLogContainer>)params->enumeratable) {
    if (count >= params->start) {
      if (count < params->start + params->buffer_size) {
        buffer[count - params->start] = _;
        read++;
      } else {
        break;
      }
    }
    count++;
  }
  params->ret_read = read;
  return STATUS_SUCCESS;
}

CFStringRef
GetColorSpaceName(enum WMTColorSpace colorspace) {
  switch (colorspace) {
  case WMTColorSpaceSRGB:
    return kCGColorSpaceSRGB;
  case WMTColorSpaceSRGBLinear:
  case WMTColorSpaceHDR_scRGB:
    return kCGColorSpaceExtendedLinearSRGB;
  case WMTColorSpaceBT2020:
    return kCGColorSpaceITUR_2020_sRGBGamma;
  case WMTColorSpaceHDR_PQ:
    return kCGColorSpaceITUR_2100_PQ;
  default:
    return nil;
  }
}

static NTSTATUS
_CGColorSpace_checkColorSpaceSupported(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = false;
  CFStringRef name = GetColorSpaceName((enum WMTColorSpace)params->handle);
  if (!name)
    return STATUS_SUCCESS;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return STATUS_SUCCESS;
  CGColorSpaceRelease(ref);
  params->ret = true;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setColorSpace(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  enum WMTColorSpace colorspace = params->arg;
  CFStringRef name = GetColorSpaceName(colorspace);
  params->ret = false;
  if (!name)
    return STATUS_SUCCESS;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return STATUS_SUCCESS;
  execute_on_main(^{
    layer.colorspace = ref;
    layer.wantsExtendedDynamicRangeContent = WMT_COLORSPACE_IS_HDR(colorspace);
    CGColorSpaceRelease(ref);
  });
  params->ret = true;
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetPrimaryDisplayId(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = CGMainDisplayID();
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetSecondaryDisplayId(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = kCGNullDirectDisplay;

#if !TARGET_OS_IOS
  uint32_t count = 0;
  CGGetOnlineDisplayList(0, NULL, &count);

  if (count == 0)
    return STATUS_SUCCESS;

  CGDirectDisplayID main_display = CGMainDisplayID();
  CGDirectDisplayID displays[count];
  CGGetOnlineDisplayList(count, displays, &count);

  for (uint32_t i = 0; i < count; i++) {
    CGDirectDisplayID id = displays[i];
    if (id == main_display)
      continue;
    if (CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay)
      continue;
    params->ret = id;
    break;
  }
#endif

  return STATUS_SUCCESS;
}

#if !TARGET_OS_IOS
typedef struct icc_XYZ_t {
  uint32_t sig;      // 0x205a5958
  uint32_t reserved; // 0
  int32_t x;
  int32_t y;
  int32_t z;
} icc_XYZ_t;

bool
GetChromaticity_xy(ColorSyncProfileRef profile, CFStringRef tag, float *out_x, float *out_y) {
  CFDataRef tag_data = ColorSyncProfileCopyTag(profile, tag);
  if (!tag_data)
    return false;
  if (CFDataGetLength(tag_data) != sizeof(icc_XYZ_t))
    return false;
  icc_XYZ_t *data = (icc_XYZ_t *)CFDataGetBytePtr(tag_data);
  if (data->sig != 0x205a5958)
    return false;
  double X = (int32_t)__builtin_bswap32(data->x) / 65536.0;
  double Y = (int32_t)__builtin_bswap32(data->y) / 65536.0;
  double Z = (int32_t)__builtin_bswap32(data->z) / 65536.0;
  *out_x = X / (X + Y + Z);
  *out_y = Y / (X + Y + Z);
  return true;
}

bool
GetDisplayColorGamut(ColorSyncProfileRef profile, struct WMTDisplayDescription *desc_out) {
  return GetChromaticity_xy(
             profile, kColorSyncSigMediaWhitePointTag, &desc_out->white_points[0], &desc_out->white_points[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigRedColorantTag, &desc_out->red_primaries[0], &desc_out->red_primaries[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigGreenColorantTag, &desc_out->green_primaries[0], &desc_out->green_primaries[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigBlueColorantTag, &desc_out->blue_primaries[0], &desc_out->blue_primaries[1]
         );
}
#endif /* !TARGET_OS_IOS — end of ColorSync/NSScreen block */

#if !TARGET_OS_IOS
NSScreen *
GetNSScreenForDisplayID(CGDirectDisplayID display_id) {
  for (NSScreen *screen in [NSScreen screens]) {
    CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
    if (id == display_id) {
      return screen;
    }
  }
  return nil;
}
#endif

static NTSTATUS
_WMTGetDisplayDescription(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  struct WMTDisplayDescription *desc_out = params->arg.ptr;
#if TARGET_OS_IOS
  (void)params;
  desc_out->maximum_edr_color_component_value = 1.0;
  desc_out->maximum_reference_edr_color_component_value = 0.0;
  desc_out->maximum_potential_edr_color_component_value = 1.0;
#else
  CGDirectDisplayID display_id = params->handle;
  ColorSyncProfileRef profile = ColorSyncProfileCreateWithDisplayID(display_id);
  if (!profile || !GetDisplayColorGamut(profile, desc_out))
    GetDisplayColorGamut(ColorSyncProfileCreateWithName(kColorSyncGenericRGBProfile), desc_out);
  NSScreen *screen = GetNSScreenForDisplayID(display_id);
  if (screen) {
    desc_out->maximum_edr_color_component_value = [screen maximumExtendedDynamicRangeColorComponentValue];
    desc_out->maximum_reference_edr_color_component_value =
        [screen maximumReferenceExtendedDynamicRangeColorComponentValue];
    desc_out->maximum_potential_edr_color_component_value =
        [screen maximumPotentialExtendedDynamicRangeColorComponentValue];
  } else {
    desc_out->maximum_edr_color_component_value = 1.0;
    desc_out->maximum_reference_edr_color_component_value = 0.0;
    desc_out->maximum_potential_edr_color_component_value = 1.0;
  }
#endif
  return STATUS_SUCCESS;
}

struct DisplaySetting {
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTHDRMetadata hdr_metadata;
};

struct DisplaySetting g_display_settings[2] = {{0, 0, {}}, {0, 0, {}}};

static NTSTATUS
_MetalLayer_getEDRValue(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  struct WMTEDRValue *value = params->arg.ptr;
  value->maximum_edr_color_component_value = 1.0;
  value->maximum_potential_edr_color_component_value = 1.0;

#if !TARGET_OS_IOS
  if (![layer.delegate isKindOfClass:NSView.class])
    return STATUS_SUCCESS;

  NSView *view = (NSView *)layer.delegate;
  if (!view.window)
    return STATUS_SUCCESS;

  if (!view.window.screen)
    return STATUS_SUCCESS;

  NSScreen *screen = view.window.screen;

  value->maximum_edr_color_component_value =
      layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
  value->maximum_potential_edr_color_component_value = screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
#endif

  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLibrary_newFunctionWithConstants(void *obj) {
  struct unixcall_mtllibrary_newfunction_with_constants *params = obj;
  if (wmtr_enabled()) {
    /* Each constant's VALUE is inlined; the pointer inside WMTFunctionConstant
     * is a guest address and cannot cross. */
    const char *nm = (const char *)params->name.ptr;
    size_t nlen = nm ? strlen(nm) : 0;
    const struct WMTFunctionConstant *cs = params->constants.ptr;
    uint8_t buf[4096];
    struct rm_wmt_info *w = (void *)buf;
    size_t off = sizeof *w;
    params->ret = 0; params->ret_error = 0;
    if (nlen && off + nlen < sizeof buf) {
      memcpy(buf + off, nm, nlen); off += nlen;
      w->owner = params->library; w->info_len = (uint32_t)nlen; w->extra_count = 0;
      for (uint64_t k = 0; k < params->num_constants && cs; k++) {
        uint32_t vlen = wmt_const_size(cs[k].type);
        if (!vlen) { fprintf(stderr, "[wmt-remote] unknown function-constant type %u at index %u"
                                     " -- not sent\n", (unsigned)cs[k].type, cs[k].index); continue; }
        if (off + sizeof(struct rm_fn_const) + vlen > sizeof buf) break;
        struct rm_fn_const fc = { (uint16_t)cs[k].type, cs[k].index, vlen };
        memcpy(buf + off, &fc, sizeof fc); off += sizeof fc;
        memcpy(buf + off, cs[k].data.ptr, vlen); off += vlen;
        w->extra_count++;
      }
      struct rm_ret_handle r;
      if (wmtr_call(RM_OP_NEW_FUNCTION_CONSTS, buf, (uint32_t)off, &r, sizeof r, 0) == RM_OK)
        params->ret = r.handle;
    }
    return STATUS_SUCCESS;
  }
  id<MTLLibrary> library = (id<MTLLibrary>)params->library;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->name.ptr encoding:NSUTF8StringEncoding];
  struct WMTFunctionConstant *constants = (struct WMTFunctionConstant *)params->constants.ptr;
  NSError *err = NULL;
  MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
  for (uint64_t i = 0; i < params->num_constants; i++)
    [values setConstantValue:constants[i].data.ptr type:(MTLDataType)constants[i].type atIndex:constants[i].index];

  params->ret = (obj_handle_t)[library newFunctionWithName:name constantValues:values error:&err];
  params->ret_error = (obj_handle_t)err;
  [name release];
  [values release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySetting(void *obj) {
  struct unixcall_query_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  params->ret = false;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (setting->version) {
    *value = setting->hdr_metadata;
    params->colorspace = setting->colorspace;
    params->ret = true;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTUpdateDisplaySetting(void *obj) {
  struct unixcall_update_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  const struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (value) {
    setting->hdr_metadata = *value;
    setting->colorspace = params->colorspace;
    setting->version++;
  } else {
    setting->version = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySettingForLayer(void *obj) {
  struct unixcall_query_display_setting_for_layer *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->layer;
  struct WMTHDRMetadata *hdr_metadata_out = params->hdr_metadata.ptr;

  /* ml1050: THE FRAME BOUNDARY ON THE PRESENTING THREAD.
   *
   * Presenter::synchronizeLayerProperties() issues this call exactly once per
   * Present, on the CALLING thread (dxmt_presenter.cpp:119, reached from the
   * d3d9 swapchain's Present before it commits the present chunk), and it is
   * the only per-frame native call that thread makes.  So it is both free and
   * exact as a frame boundary, and it is what claims IOS_FRAME_ROLE_GAME --
   * no heuristic, no thread-name matching, no guessing which of fifty threads
   * is "the game".  Placed before the early return so the iOS path counts. */
  if (madeira_frame_hooks_on())
    ios_frame_game_tick();

  params->version = 0;
#if TARGET_OS_IOS
  (void)layer;
  return STATUS_SUCCESS;
#else
  if (![layer.delegate isKindOfClass:NSView.class])
    return STATUS_SUCCESS;

  NSView *view = (NSView *)layer.delegate;
  if (!view.window)
    return STATUS_SUCCESS;

  if (!view.window.screen)
    return STATUS_SUCCESS;

  NSScreen *screen = view.window.screen;
  CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];

  struct DisplaySetting *setting = &g_display_settings[id == CGMainDisplayID()];
  *hdr_metadata_out = setting->hdr_metadata;
  params->version = setting->version;
  params->colorspace = setting->colorspace;
  params->edr_value.maximum_edr_color_component_value =
      layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
  params->edr_value.maximum_potential_edr_color_component_value =
      screen.maximumPotentialExtendedDynamicRangeColorComponentValue;

  return STATUS_SUCCESS;
#endif
}

static NTSTATUS
_MTLCommandBuffer_encodeWaitForEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_encode_sig a = { params->handle, params->arg0, params->arg1 };
    wmtr_call(RM_OP_ENCODE_WAIT, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  [(id<MTLCommandBuffer>)params->handle encodeWaitForEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_signalValue(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  [(id<MTLSharedEvent>)params->handle setSignaledValue:params->arg];
  return STATUS_SUCCESS;
}

#ifndef DXMT_NATIVE

typedef struct {
  _Atomic(CFRunLoopRef) runloop_ref;
  MTLSharedEventListener *shared_listener;
} *shared_event_listener_t;

extern NTSTATUS NtSetEvent(void *handle, void *prev_state);

static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  struct unixcall_mtlsharedevent_setevent *params = obj;
  void *nt_event_handle = (shared_event_listener_t)params->event_handle;
  shared_event_listener_t q = (shared_event_listener_t)params->shared_event_listener;
  [(id<MTLSharedEvent>)params->shared_event
      notifyListener:q->shared_listener
             atValue:params->value
               block:^(id<MTLSharedEvent> _e, uint64_t _v) {
                 // NOTE: must ensure no more notification comes after listener been destroyed.
                 while (!atomic_load_explicit(&q->runloop_ref, memory_order_acquire)) {
#if defined(__x86_64__)
                   _mm_pause();
#elif defined(__aarch64__)
          __asm__ __volatile__("yield");
#endif
                 }
                 CFRunLoopPerformBlock(q->runloop_ref, kCFRunLoopCommonModes, ^{
                   NtSetEvent(nt_event_handle, NULL);
                 });
                 CFRunLoopWakeUp(q->runloop_ref);
               }];
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
  CFRunLoopRef uninited = NULL;
  if (q && atomic_compare_exchange_strong(&q->runloop_ref, &uninited, CFRunLoopGetCurrent())) {
    /* Add a dummy source so the runloop stays running */
    CFRunLoopSourceContext source_context = {0};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &source_context);
    CFRunLoopAddSource(q->runloop_ref, source, kCFRunLoopCommonModes);
    CFRunLoopRun();
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  shared_event_listener_t q = malloc(sizeof(*q));
  if (q) {
    q->runloop_ref = NULL;
    q->shared_listener = [[MTLSharedEventListener alloc] init];
  }
  params->ret = (obj_handle_t)q;
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
  if (q && q->runloop_ref) {
    CFRunLoopStop(q->runloop_ref);
    q->runloop_ref = NULL;
    [q->shared_listener release];
    q->shared_listener = nil;
    free(q);
  }
  return STATUS_SUCCESS;
}

#else
static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  // nop
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  return STATUS_SUCCESS;
}

#endif

static NTSTATUS
_MTLDevice_newFence(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newFence];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newEvent(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_updateContents(void *obj) {
  struct unixcall_mtlbuffer_updatecontents *params = obj;
  if (wmtr_enabled()) {
    /* Copy the entry out under the lock rather than holding a pointer into the
     * table across a memcpy and an RPC. */
    struct wmtr_buf b;
    const int found = wmtr_buf_lookup(params->buffer, &b);
    const int in_range = found && params->offset + params->length <= b.length;

    if (found && b.shadow && in_range) {
      memcpy((char *)b.shadow + params->offset, params->data.ptr, params->length);
      /* ml822: send it now, always.
       *
       * ml821 skipped this and let the pre-submission flush carry the bytes,
       * on the reasoning that the memcpy above is already the snapshot and the
       * flush hashes this shadow before the GPU reads it. That removes a real
       * duplicate -- these bytes were being sent twice, because this path never
       * rebased the page checksums it dirtied -- but it makes delivery depend
       * entirely on the hash noticing every write, and it lost a race with
       * readback: a completing GPU write downloads host bytes over a shadow
       * whose update had not been sent yet, and rebases the checksum, so the
       * write disappears with nothing reporting it.
       *
       * Deduplicating this is still worth doing. It needs the checksum rebased
       * here under the registry lock, and tests through the real entry points
       * for the readback ordering -- not an inference. */
      wmtr_buf_upload(params->buffer, (const char *)b.shadow + params->offset,
                      params->offset, params->length);
    } else if (found && !b.shadow && in_range) {
      /* ml802: a registered-but-shadowless buffer uploads DIRECTLY.
       *
       * The shadow exists to diff a buffer the app writes through a mapped
       * pointer, so the flush can find what changed. An explicit updateContents
       * needs none of that: the caller has already told us the source, the
       * offset and the length, which is exactly what the upload takes. Requiring
       * a persistent shadow merely to service explicit uploads is what made a
       * failed 32MB calloc silently discard every write to that buffer -- the
       * staging ring's sixth block, whose contents then never reached the host. */
      wmtr_buf_upload(params->buffer, (const char *)params->data.ptr,
                      params->offset, params->length);
    } else {
      /* Rate limited: this used to log per update, and one run produced 75,525
       * lines. Name WHICH failure it is -- "unregistered" covered three
       * different causes and was wrong for two of them. */
      static unsigned long unreg;
      if (++unreg <= 4 || (unreg % 4096) == 0)
        fprintf(stderr, "[wmt-remote] updateContents DROPPED on 0x%llx: %s "
                        "(offset %llu length %llu, buffer length %llu) (%lu so far)\n",
                (unsigned long long)params->buffer,
                !found      ? "NOT_FOUND — never registered"
                            : "OUT_OF_RANGE — write exceeds the buffer",
                (unsigned long long)params->offset,
                (unsigned long long)params->length,
                (unsigned long long)(found ? b.length : 0), unreg);
    }
    return STATUS_SUCCESS;
  }
  id<MTLBuffer> local = (id<MTLBuffer>)params->buffer;
  char *contents = [local contents];
#if TARGET_OS_IOS
  if (!contents && params->length) {
    static _Atomic unsigned reports;
    if (atomic_fetch_add_explicit(&reports, 1, memory_order_relaxed) < 8)
      fprintf(stderr, "[wmt-buffer] local update unavailable buffer=%s storage=%lu capacity=%llu offset=%llu length=%llu\n",
              local ? "no-CPU-mapping" : "missing", (unsigned long)[local storageMode], (unsigned long long)[local length],
              (unsigned long long)params->offset, (unsigned long long)params->length);
  }
#endif
  memcpy(contents + params->offset, params->data.ptr, params->length);
#if !TARGET_OS_IOS
  /* Managed storage mode doesn't exist on iOS (unified memory). */
  if ([(id<MTLBuffer>)params->buffer storageMode] == MTLStorageModeManaged)
    [(id<MTLBuffer>)params->buffer didModifyRange:NSMakeRange(params->offset, params->length)];
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetOSVersion(void *obj) {
  struct unixcall_get_os_version *params = obj;
  if (wmtr_enabled()) {
    struct rm_os_version v;
    if (wmtr_call(RM_OP_OS_VERSION, 0, 0, &v, sizeof v, 0) == RM_OK) {
      params->ret_major = v.major; params->ret_minor = v.minor; params->ret_patch = v.patch;
    } else {
      params->ret_major = params->ret_minor = params->ret_patch = 0;
    }
    return STATUS_SUCCESS;
  }
  NSOperatingSystemVersion version = [NSProcessInfo processInfo].operatingSystemVersion;
  params->ret_major = version.majorVersion;
  params->ret_minor = version.minorVersion;
  params->ret_patch = version.patchVersion;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newBinaryArchive(void *obj) {
  struct unixcall_mtldevice_newbinaryarchive *params = obj;
  NSString *path_str = NULL;
  NSURL *url = NULL;
  MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
  if (params->url.ptr != NULL) {
    path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
    url = [[NSURL alloc] initFileURLWithPath:path_str];
    desc.url = url;
  }
  NSError *err = NULL;
  params->ret_archive = (obj_handle_t)[(id<MTLDevice>)params->device newBinaryArchiveWithDescriptor:desc error:&err];
  params->ret_error = (obj_handle_t)err;
  [desc release];
  if (url)
    [url release];
  if (path_str)
    [path_str release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBinaryArchive_serialize(void *obj) {
  struct unixcall_mtlbinaryarchive_serialize *params = obj;
  NSString *path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  NSError *err = NULL;
  [(id<MTLBinaryArchive>)params->archive serializeToURL:url error:&err];
  params->ret_error = (obj_handle_t)err;
  [url release];
  [path_str release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_DispatchData_alloc_init(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  params->ret = (obj_handle_t)dispatch_data_create((void *)params->handle, params->arg, NULL, NULL);
  return STATUS_SUCCESS;
}

@interface MTLSharedTextureHandle ()

- (MTLSharedTextureHandle *)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;

@end

static NTSTATUS
_MTLDevice_newSharedTexture(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  if (wmtr_enabled()) {
    /* A shared texture cannot cross machines; the host makes an ordinary one
     * and no port comes back, which the caller treats as "unshared". */
    struct WMTTextureInfo *ti = params->info.ptr;
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTTextureInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device; w->info_len = sizeof *ti; w->extra_count = 0;
    memcpy(buf + sizeof *w, ti, sizeof *ti);
    struct rm_ret_handle_u64 r;
    if (wmtr_call(RM_OP_NEW_TEXTURE_FULL, buf, sizeof buf, &r, sizeof r, 0) == RM_OK && r.handle) {
      params->ret = r.handle;
      ti->gpu_resource_id = r.value;
    } else {
      params->ret = 0; ti->gpu_resource_id = 0;
    }
    ti->mach_port = 0;
    return STATUS_SUCCESS;
  }
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;

  if (info->mach_port) {
    MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:info->mach_port];
    id<MTLTexture> ret = [device newSharedTextureWithHandle:handle];
    extract_texture_descriptor(ret, info);
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    [handle release];
  } else {
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);
    id<MTLTexture> ret = [device newSharedTextureWithDescriptor:desc];
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
#if TARGET_OS_IOS
    /* An iOS app cannot bootstrap-register the port, so the caller could only
     * fail the creation (Crysis Remastered then crashed on the views it never
     * got). Without a port DXMT keeps the texture unshared (ml866). */
    info->mach_port = 0;
#else
    MTLSharedTextureHandle *handle = [ret newSharedTextureHandle];
    info->mach_port = [handle createMachPort]; // implicitly add ref to underlying IOSurface
    [handle release];
#endif
    [desc release];
  }

  return STATUS_SUCCESS;
}

/* Private API to register a mach port with the bootstrap server */
extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, int flags);

static NTSTATUS
_WMTBootstrapRegister(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t rp = params->mach_port;
  mach_port_t bp;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  NTSTATUS ret = bootstrap_register2(bp, params->name, rp, 0) != KERN_SUCCESS ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
  mach_port_deallocate(mach_task_self(), bp);
  return ret;
}

static NTSTATUS
_WMTBootstrapLookUp(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t rp = 0;
  mach_port_t bp;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  NTSTATUS ret = bootstrap_look_up(bp, params->name, &rp) != KERN_SUCCESS ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
  mach_port_deallocate(mach_task_self(), bp);
  params->mach_port = rp;
  return ret;
}

@protocol MTLDeviceSPI <MTLDevice>

- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)machPort;

@end

@interface MTLSharedEventHandle ()

- (mach_port_t)eventPort;

@end

static NTSTATUS
_MTLSharedEvent_createMachPort(void *obj) {
  struct unixcall_mtlsharedevent_createmachport *params = obj;
  id<MTLSharedEvent> event = (id<MTLSharedEvent>)params->event;
  MTLSharedEventHandle *handle = [event newSharedEventHandle];
  mach_port_t port = [handle eventPort];
  
  // The eventPort method returns a send right that's owned by the handle.
  // We need to add our own send right since we're keeping the port but releasing the handle.
  // This increments the send right count so the port remains valid.
  mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);
  
  params->ret_mach_port = port;
  [handle release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSharedEventWithMachPort(void *obj) {
  struct unixcall_mtldevice_newsharedeventwithmachport *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  id<MTLDeviceSPI> deviceSPI = (id<MTLDeviceSPI>)device;
  params->ret_event = (obj_handle_t)[deviceSPI newSharedEventWithMachPort:params->mach_port];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_registryID(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    struct rm_ret_u64 r;
    params->ret = (wmtr_call(RM_OP_DEVICE_REGISTRY_ID, &a, sizeof a, &r, sizeof r, 0) == RM_OK) ? r.value : 0;
    return STATUS_SUCCESS;
  }
  params->ret = [(id<MTLDevice>)params->handle registryID];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_waitUntilSignaledValue(void *obj) {
  struct unixcall_mtlsharedevent_waituntilsignaledvalue *params = obj;
  bool timeout = [(id<MTLSharedEvent>)params->event waitUntilSignaledValue:params->value timeoutMS:params->timeout_ms];
  params->ret_timeout = timeout;
  return STATUS_SUCCESS;
}

/*
 * Definition from cache.c
 */

NTSTATUS _CacheReader_alloc_init(void *obj);
NTSTATUS _CacheReader_get(void *obj);
NTSTATUS _CacheWriter_alloc_init(void *obj);
NTSTATUS _CacheWriter_set(void *obj);
NTSTATUS _WMTSetMetalShaderCachePath(void *obj);

#ifndef DXMT_NATIVE
/* ------------------------------------------------------------------------
 * MADEIRA (WOW64_DESIGN.md section 7.4): 32-bit variants for every slot whose
 * argument block carries an EMBEDDED pointer.
 *
 * The outer `args` pointer is converted for us by the WoW64 CPU module; every
 * pointer inside the block is still a GUEST address, and under the shifted
 * guest window (section 2) a guest address is NOT a host address.  Before
 * this, these slots were shared verbatim between the two tables, so a 32-bit
 * caller had its guest pointers dereferenced as host pointers.
 *
 * Why the 64-bit struct is reused instead of a `*_params32` mirror: DXMT wraps
 * every embedded pointer in WMTMemoryPointer / WMTConstMemoryPointer, which is
 * 8 bytes on both sides (`void *ptr` plus an i386-only `uint32_t high_part`
 * the 32-bit side forces to 0).  The blocks are therefore layout-identical and
 * the only thing that differs is the VALUE of the pointer fields, so each
 * variant converts them in place, calls the 64-bit handler, and puts the guest
 * values back.  Restoring matters: the block is the guest's own memory and it
 * reads its own fields again (DXMT reuses the WMTBufferInfo it passed in).
 *
 * Rules followed here (section 7.4): every embedded pointer is converted at
 * every level of nesting before any dereference; NULL stays NULL; an OUT
 * pointer field written back for the guest is converted the other way with
 * PtrToUInt32Ptr; handles, sizes, flags and gpu_address are never touched.
 * ------------------------------------------------------------------------ */

/* Guest -> host for a pointer field an i386 caller wrote.  It stored 4 bytes
 * of guest address and a zero high half, so the 64-bit read of the field is
 * the zero-extended guest address; UInt32ToPtr adds the window base and
 * preserves NULL. */
static inline void *
wow_in(const void *field) {
  return UInt32ToPtr((uint32_t)(uintptr_t)field);
}

/* Host -> guest, for a field the guest will read back. */
static inline void *
wow_out(const void *host) {
  return PtrToUInt32Ptr((void *)host);
}

/* MADEIRA (WOW64_DESIGN.md sections 3 and 7.5).  Guest -> host for a pointer
 * carried in a field that is 64 bits WIDE on both sides -- a raw uint64_t /
 * obj_handle_t, not a WMTMemoryPointer.  Such a field can hold EITHER
 * namespace and the two must be told apart before anything is added to it:
 *
 *  - a GUEST address, which the i386 caller wrote from one of its own 32-bit
 *    pointers.  It is always < 4 GB and needs the window base.
 *  - a HOST address the unix side produced earlier and handed back through a
 *    deliberately 64-bit-wide field, so that it crosses the boundary intact.
 *    airconv's sm50_ptr64_t exists for exactly this (it is `void *` on LP64 and
 *    a `uint64_t` box on i386), and SM50_COMPILED_BITCODE::Data -- the compiled
 *    AIR blob from SM50GetCompiledBitcode / DXSOGetCompiledBitcode -- is one.
 *    Such a value must be passed through UNTOUCHED.  Adding the window base to
 *    it truncates the top half first (UInt32ToPtr takes a uint32_t), which
 *    lands on an unrelated, usually unmapped, address inside the window.
 *
 * The test is EXACT, not a heuristic: XNU reserves a 4 GB __PAGEZERO for every
 * arm64 binary (section 1), so no host mapping can ever exist below 4 GB, and a
 * guest address is below 4 GB by construction (invariant 1).  This is the same
 * discrimination ios_wow_fixup_peb64_ptrs() makes in build/ntdll-unix/env_ios.c.
 * Off iOS, and for a process with no guest window, ios_wow_base() is 0 and both
 * arms collapse to the classic identity. */
static inline uint64_t
wow_in_wide(uint64_t field) {
  if (field >= 0x100000000ull)
    return field; /* already a host address; never rebase it */
  return (uint64_t)(uintptr_t)UInt32ToPtr((uint32_t)field);
}

static NTSTATUS
_NSString_getCString32(void *obj) {
  struct unixcall_nsstring_getcstring *params = obj;
  uint64_t guest = params->buffer_ptr;
  NTSTATUS status;

  /* OUT buffer; the POINTER is IN.  64-bit-wide field, so wow_in_wide. */
  params->buffer_ptr = wow_in_wide(guest);
  status = _NSString_getCString(obj);
  params->buffer_ptr = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newBuffer32(void *obj) {
  struct unixcall_mtldevice_newbuffer *params = obj;
  void *guest_info = params->info.ptr;
  struct WMTBufferInfo *info = wow_in(guest_info);
  void *guest_memory;
  uint64_t storage_mode;
  NTSTATUS status;

  if (!info) {
    params->ret = 0;
    return STATUS_INVALID_PARAMETER;
  }

  /* MADEIRA (WOW64_DESIGN.md section 7.5).  Two paths exist here:
   *
   *  - caller-supplied memory (info->memory.ptr non-NULL) is DXMT's normal
   *    path -- the ring bump allocator hands in its own PE-side heap block and
   *    keeps writing argument-buffer contents through that same pointer.  For
   *    a 32-bit caller that block came from a VirtualAlloc inside the guest
   *    window, so adding B gives a host address that names the same bytes and
   *    the app can keep using its 32-bit pointer.  This works.
   *
   *  - Metal-allocated memory (info->memory.ptr NULL on a CPU-visible buffer)
   *    makes the handler write [buffer contents] back into the field.  That is
   *    a pointer into Metal's own heap, which is NOT in the guest window, so
   *    there is no 32-bit address that names it: truncating it would hand the
   *    guest a pointer to something else entirely.  Refuse loudly instead.
   *    Private and memoryless buffers are exempt: the CPU never maps them and
   *    the handler leaves the field NULL. */
  storage_mode = (uint64_t)info->options & 0x30;
  if (!info->memory.ptr && storage_mode != WMTResourceStorageModePrivate &&
      storage_mode != (uint64_t)WMTResourceStorageModeMemoryless) {
    fprintf(
        stderr,
        "winemetal: MTLDevice_newBuffer from a 32-bit caller with no caller-supplied memory "
        "(length %llu, options 0x%llx): [buffer contents] has no guest address, refusing. "
        "Route the allocation through the ring allocator (WOW64_DESIGN.md section 7.5).\n",
        (unsigned long long)info->length, (unsigned long long)info->options
    );
    params->ret = 0;
    return STATUS_INVALID_ADDRESS;
  }

  guest_memory = info->memory.ptr;
  info->memory.ptr = wow_in(guest_memory);
  params->info.ptr = info;

  status = _MTLDevice_newBuffer(obj);

  /* gpu_address is a Metal GPU virtual address, never a CPU one -- untouched.
   * memory.ptr goes back to the guest value the caller gave us (the handler
   * leaves it alone on this path, except for private/memoryless buffers where
   * it writes NULL, which is representable). */
  info->memory.ptr = info->memory.ptr ? guest_memory : NULL;
  params->info.ptr = guest_info;
  return status;
}

static NTSTATUS
_MTLDevice_newSamplerState32(void *obj) {
  struct unixcall_mtldevice_newsamplerstate *params = obj;
  void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newSamplerState(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newDepthStencilState32(void *obj) {
  struct unixcall_mtldevice_newdepthstencilstate *params = obj;
  const void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newDepthStencilState(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newTexture32(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newTexture(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newSharedTexture32(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newSharedTexture(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLBuffer_newTexture32(void *obj) {
  struct unixcall_mtlbuffer_newtexture *params = obj;
  void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLBuffer_newTexture(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLLibrary_newFunction32(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  uint64_t guest = params->arg;
  NTSTATUS status;

  /* `arg` is a guest pointer to the function name (a C string), not a value. */
  params->arg = wow_in_wide(guest);
  status = _MTLLibrary_newFunction(obj);
  params->arg = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newComputePipelineState32(void *obj) {
  struct unixcall_mtldevice_newcomputepso *params = obj;
  const void *guest_info = params->info.ptr;
  struct WMTComputePipelineInfo *info = wow_in(guest_info);
  const void *guest_archives = NULL;
  NTSTATUS status;

  if (!info) {
    params->ret_pso = 0;
    params->ret_error = 0;
    return STATUS_INVALID_PARAMETER;
  }
  /* Second level: an array of binary-archive HANDLES, reached through a guest
   * pointer.  The handles themselves are host handles and are not converted. */
  guest_archives = info->binary_archives_for_lookup.ptr;
  info->binary_archives_for_lookup.ptr = wow_in(guest_archives);
  params->info.ptr = info;

  status = _MTLDevice_newComputePipelineState(obj);

  info->binary_archives_for_lookup.ptr = guest_archives;
  params->info.ptr = guest_info;
  return status;
}

static NTSTATUS
_MTLDevice_newRenderPipelineState32(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  const void *guest_info = params->info.ptr;
  struct WMTRenderPipelineInfo *info = wow_in(guest_info);
  const void *guest_archives = NULL;
  NTSTATUS status;

  if (!info) {
    params->ret_pso = 0;
    params->ret_error = 0;
    return STATUS_INVALID_PARAMETER;
  }
  guest_archives = info->binary_archives_for_lookup.ptr;
  info->binary_archives_for_lookup.ptr = wow_in(guest_archives);
  params->info.ptr = info;

  status = _MTLDevice_newRenderPipelineState(obj);

  info->binary_archives_for_lookup.ptr = guest_archives;
  params->info.ptr = guest_info;
  return status;
}

static NTSTATUS
_MTLDevice_newMeshRenderPipelineState32(void *obj) {
  struct unixcall_mtldevice_newmeshrenderpso *params = obj;
  const void *guest_info = params->info.ptr;
  struct WMTMeshRenderPipelineInfo *info = wow_in(guest_info);
  const void *guest_archives = NULL;
  NTSTATUS status;

  if (!info) {
    params->ret_pso = 0;
    params->ret_error = 0;
    return STATUS_INVALID_PARAMETER;
  }
  guest_archives = info->binary_archives_for_lookup.ptr;
  info->binary_archives_for_lookup.ptr = wow_in(guest_archives);
  params->info.ptr = info;

  status = _MTLDevice_newMeshRenderPipelineState(obj);

  info->binary_archives_for_lookup.ptr = guest_archives;
  params->info.ptr = guest_info;
  return status;
}

static NTSTATUS
_MTLCommandBuffer_renderCommandEncoder32(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  uint64_t guest = params->arg;
  NTSTATUS status;

  /* `arg` is a guest pointer to a WMTRenderPassInfo.  Everything inside it is
   * handles and scalars, so one level is enough. */
  params->arg = wow_in_wide(guest);
  status = _MTLCommandBuffer_renderCommandEncoder(obj);
  params->arg = guest;
  return status;
}

/* The three encodeCommands slots are the hard ones: each walks a
 * caller-allocated singly linked list of wmtcmd_* records whose every `next`
 * is a guest pointer, so the conversion happens at EVERY hop, not once.  Four
 * command kinds also carry a payload pointer.  The chain is converted in
 * place, the handler runs, and the chain is converted back -- the nodes live
 * in the guest's own command heap and it reuses them. */
enum wow_cmd_kind {
  WOW_CMD_BLIT,
  WOW_CMD_COMPUTE,
  WOW_CMD_RENDER,
};

/* Convert one node's payload pointer, if its type carries one. */
static void
wow_cmd_payload(struct wmtcmd_base *node, enum wow_cmd_kind kind, int to_host) {
  struct WMTMemoryPointer *payload = NULL;

  switch (kind) {
  case WOW_CMD_RENDER:
    if (node->type == WMTRenderCommandSetFragmentBytes)
      payload = &((struct wmtcmd_render_setbytes *)node)->bytes;
    else if (node->type == WMTRenderCommandSetViewports)
      payload = &((struct wmtcmd_render_setviewports *)node)->viewports;
    else if (node->type == WMTRenderCommandSetScissorRects)
      payload = &((struct wmtcmd_render_setscissorrects *)node)->scissor_rects;
    /* MADEIRA (WOW64_DESIGN.md section 7.11): the four commands appended for
     * the Direct3D 9 frontend -- SetBlendFactor, SetVertexTexture and the two
     * SamplerState binds -- carry only obj_handle_t values and scalars, so
     * they have no payload to convert. Their `next` still rides the chain
     * walk below. Any later command that DOES carry a CPU pointer must be
     * added here or the 32-bit path dereferences a guest address. */
    break;
  case WOW_CMD_COMPUTE:
    if (node->type == WMTComputeCommandSetBytes)
      payload = &((struct wmtcmd_compute_setbytes *)node)->bytes;
    break;
  case WOW_CMD_BLIT:
    /* No blit command carries a CPU pointer. */
    break;
  }
  if (payload)
    payload->ptr = to_host ? wow_in(payload->ptr) : wow_out(payload->ptr);
}

/* `head` must already be a host pointer. */
static void
wow_cmd_chain(struct wmtcmd_base *head, enum wow_cmd_kind kind, int to_host) {
  struct wmtcmd_base *node = head;

  while (node) {
    struct wmtcmd_base *next;

    wow_cmd_payload(node, kind, to_host);
    if (to_host) {
      node->next.ptr = wow_in(node->next.ptr);
      next = node->next.ptr;
    } else {
      next = node->next.ptr; /* still a host pointer at this point */
      node->next.ptr = wow_out(node->next.ptr);
    }
    node = next;
  }
}

static NTSTATUS
_encodeCommands32(void *obj, enum wow_cmd_kind kind, NTSTATUS (*handler)(void *)) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const void *guest_head = params->cmd_head.ptr;
  struct wmtcmd_base *head = wow_in(guest_head);
  NTSTATUS status;

  params->cmd_head.ptr = head;
  wow_cmd_chain(head, kind, 1);

  status = handler(obj);

  wow_cmd_chain(head, kind, 0);
  params->cmd_head.ptr = guest_head;
  return status;
}

static NTSTATUS
_MTLBlitCommandEncoder_encodeCommands32(void *obj) {
  return _encodeCommands32(obj, WOW_CMD_BLIT, _MTLBlitCommandEncoder_encodeCommands);
}

static NTSTATUS
_MTLComputeCommandEncoder_encodeCommands32(void *obj) {
  return _encodeCommands32(obj, WOW_CMD_COMPUTE, _MTLComputeCommandEncoder_encodeCommands);
}

static NTSTATUS
_MTLRenderCommandEncoder_encodeCommands32(void *obj) {
  return _encodeCommands32(obj, WOW_CMD_RENDER, _MTLRenderCommandEncoder_encodeCommands);
}

static NTSTATUS
_MTLTexture_replaceRegion32(void *obj) {
  struct unixcall_mtltexture_replaceregion *params = obj;
  void *guest = params->data.ptr;
  NTSTATUS status;

  params->data.ptr = wow_in(guest);
  status = _MTLTexture_replaceRegion(obj);
  params->data.ptr = guest;
  return status;
}

static NTSTATUS
_MTLCaptureManager_startCapture32(void *obj) {
  struct unixcall_mtlcapturemanager_startcapture *params = obj;
  void *guest_info = params->info.ptr;
  struct WMTCaptureInfo *info = wow_in(guest_info);
  const void *guest_url = NULL;
  NTSTATUS status;

  if (!info) {
    params->ret = 0;
    return STATUS_INVALID_PARAMETER;
  }
  guest_url = info->output_url.ptr;
  info->output_url.ptr = wow_in(guest_url);
  params->info.ptr = info;

  status = _MTLCaptureManager_startCapture(obj);

  info->output_url.ptr = guest_url;
  params->info.ptr = guest_info;
  return status;
}

static NTSTATUS
_MTLDevice_newTemporalScaler32(void *obj) {
  struct unixcall_mtldevice_newfxtemporalscaler *params = obj;
  const void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newTemporalScaler(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLDevice_newSpatialScaler32(void *obj) {
  struct unixcall_mtldevice_newfxspatialscaler *params = obj;
  const void *guest = params->info.ptr;
  NTSTATUS status;

  params->info.ptr = wow_in(guest);
  status = _MTLDevice_newSpatialScaler(obj);
  params->info.ptr = guest;
  return status;
}

static NTSTATUS
_MTLCommandBuffer_encodeTemporalScale32(void *obj) {
  struct unixcall_mtlcommandbuffer_temporal_scale *params = obj;
  const void *guest = params->props.ptr;
  NTSTATUS status;

  params->props.ptr = wow_in(guest);
  status = _MTLCommandBuffer_encodeTemporalScale(obj);
  params->props.ptr = guest;
  return status;
}

static NTSTATUS
_NSString_string32(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  const void *guest = params->buffer_ptr.ptr;
  NTSTATUS status;

  params->buffer_ptr.ptr = wow_in(guest);
  status = _NSString_string(obj);
  params->buffer_ptr.ptr = guest;
  return status;
}

static NTSTATUS
_NSString_alloc_init32(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  const void *guest = params->buffer_ptr.ptr;
  NTSTATUS status;

  params->buffer_ptr.ptr = wow_in(guest);
  status = _NSString_alloc_init(obj);
  params->buffer_ptr.ptr = guest;
  return status;
}

static NTSTATUS
_MetalLayer_setProps32(void *obj) {
  struct unixcall_generic_obj_constptr_noret *params = obj;
  const void *guest = params->arg.ptr;
  NTSTATUS status;

  params->arg.ptr = wow_in(guest);
  status = _MetalLayer_setProps(obj);
  params->arg.ptr = guest;
  return status;
}

static NTSTATUS
_MetalLayer_getProps32(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  void *guest = params->arg.ptr;
  NTSTATUS status;

  /* INOUT: the handler reads the requested drawable size and writes the
   * granted one back into the same block, which stays guest memory. */
  params->arg.ptr = wow_in(guest);
  status = _MetalLayer_getProps(obj);
  params->arg.ptr = guest;
  return status;
}

static NTSTATUS
_MTLLogContainer_enumerate32(void *obj) {
  struct unixcall_enumerate *params = obj;
  void *guest = params->buffer.ptr;
  NTSTATUS status;

  /* OUT array of handles; the ARRAY pointer is what needs converting. */
  params->buffer.ptr = wow_in(guest);
  status = _MTLLogContainer_enumerate(obj);
  params->buffer.ptr = guest;
  return status;
}

static NTSTATUS
_WMTGetDisplayDescription32(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  void *guest = params->arg.ptr;
  NTSTATUS status;

  params->arg.ptr = wow_in(guest);
  status = _WMTGetDisplayDescription(obj);
  params->arg.ptr = guest;
  return status;
}

static NTSTATUS
_MetalLayer_getEDRValue32(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  void *guest = params->arg.ptr;
  NTSTATUS status;

  params->arg.ptr = wow_in(guest);
  status = _MetalLayer_getEDRValue(obj);
  params->arg.ptr = guest;
  return status;
}

static NTSTATUS
_MTLLibrary_newFunctionWithConstants32(void *obj) {
  struct unixcall_mtllibrary_newfunction_with_constants *params = obj;
  const void *guest_name = params->name.ptr;
  const void *guest_constants = params->constants.ptr;
  struct WMTFunctionConstant *constants = wow_in(guest_constants);
  uint64_t i;

  NTSTATUS status;

  params->name.ptr = wow_in(guest_name);
  params->constants.ptr = constants;
  /* Two levels: each constant's `data` is its own guest pointer. */
  if (constants) {
    for (i = 0; i < params->num_constants; i++)
      constants[i].data.ptr = wow_in(constants[i].data.ptr);
  }

  status = _MTLLibrary_newFunctionWithConstants(obj);

  if (constants) {
    for (i = 0; i < params->num_constants; i++)
      constants[i].data.ptr = wow_out(constants[i].data.ptr);
  }
  params->constants.ptr = guest_constants;
  params->name.ptr = guest_name;
  return status;
}

static NTSTATUS
_WMTQueryDisplaySetting32(void *obj) {
  struct unixcall_query_display_setting *params = obj;
  void *guest = params->hdr_metadata.ptr;
  NTSTATUS status;

  params->hdr_metadata.ptr = wow_in(guest);
  status = _WMTQueryDisplaySetting(obj);
  params->hdr_metadata.ptr = guest;
  return status;
}

static NTSTATUS
_WMTUpdateDisplaySetting32(void *obj) {
  struct unixcall_update_display_setting *params = obj;
  const void *guest = params->hdr_metadata.ptr;
  NTSTATUS status;

  params->hdr_metadata.ptr = wow_in(guest);
  status = _WMTUpdateDisplaySetting(obj);
  params->hdr_metadata.ptr = guest;
  return status;
}

static NTSTATUS
_WMTQueryDisplaySettingForLayer32(void *obj) {
  struct unixcall_query_display_setting_for_layer *params = obj;
  void *guest = params->hdr_metadata.ptr;
  NTSTATUS status;

  params->hdr_metadata.ptr = wow_in(guest);
  status = _WMTQueryDisplaySettingForLayer(obj);
  params->hdr_metadata.ptr = guest;
  return status;
}

static NTSTATUS
_MTLBuffer_updateContents32(void *obj) {
  struct unixcall_mtlbuffer_updatecontents *params = obj;
  const void *guest = params->data.ptr;
  NTSTATUS status;

  params->data.ptr = wow_in(guest);
  status = _MTLBuffer_updateContents(obj);
  params->data.ptr = guest;
  return status;
}

static NTSTATUS
_DispatchData_alloc_init32(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  obj_handle_t guest = params->handle;
  NTSTATUS status;

  /* Despite the struct's name this slot's `handle` is the BYTES pointer
   * (dispatch_data_create(ptr, length)) and `arg` is the length.
   *
   * MADEIRA (WOW64_DESIGN.md section 7.5): the field is 64 bits wide on both
   * sides and both namespaces genuinely reach it, so it must be discriminated
   * rather than rebased unconditionally:
   *
   *  - WMT::Device::newLibrary(const void *bytecode, ...) passes PE-side bytes
   *    (the internal library blob compiled into the module, dxmt_command.cpp) --
   *    a guest address, which needs the window base.
   *  - WMT::Device::newLibraryFromNativeBuffer() and WMT::MakeDispatchData()
   *    pass the unix side's own SM50_COMPILED_BITCODE::Data, the AIR blob that
   *    SM50GetCompiledBitcode / DXSOGetCompiledBitcode allocated in the host
   *    heap.  It is a host address that crossed intact through a 64-bit field
   *    and must NOT be rebased.
   *
   * Rebasing it unconditionally is what produced the d3d9 shader-compile crash:
   * a host bitcode pointer was truncated to 32 bits and then offset by B, so
   * dispatch_data_create() memmove'd from unallocated window space. */
  params->handle = (obj_handle_t)wow_in_wide(guest);
  status = _DispatchData_alloc_init(obj);
  params->handle = guest;
  return status;
}

static NTSTATUS
_CacheReader_alloc_init32(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  const void *guest = params->path.ptr;
  NTSTATUS status;

  params->path.ptr = wow_in(guest);
  status = _CacheReader_alloc_init(obj);
  params->path.ptr = guest;
  return status;
}

static NTSTATUS
_CacheReader_get32(void *obj) {
  struct unixcall_cache_get *params = obj;
  const void *guest = params->key.ptr;
  NTSTATUS status;

  params->key.ptr = wow_in(guest);
  status = _CacheReader_get(obj);
  params->key.ptr = guest;
  return status;
}

static NTSTATUS
_CacheWriter_alloc_init32(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  const void *guest = params->path.ptr;
  NTSTATUS status;

  params->path.ptr = wow_in(guest);
  status = _CacheWriter_alloc_init(obj);
  params->path.ptr = guest;
  return status;
}

static NTSTATUS
_CacheWriter_set32(void *obj) {
  struct unixcall_cache_set *params = obj;
  const void *guest = params->key.ptr;
  NTSTATUS status;

  params->key.ptr = wow_in(guest);
  status = _CacheWriter_set(obj);
  params->key.ptr = guest;
  return status;
}

static NTSTATUS
_WMTSetMetalShaderCachePath32(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  const void *guest = params->path.ptr;
  NTSTATUS status;

  params->path.ptr = wow_in(guest);
  status = _WMTSetMetalShaderCachePath(obj);
  params->path.ptr = guest;
  return status;
}
#endif /* DXMT_NATIVE */

/* MADEIRA (WOW64_DESIGN.md section 8.4, measurement 2): the empty unix call.
 *
 * Deliberately the shortest possible handler. Section 8.4's whole point is
 * that the cost of ONE crossing decides the architecture of section 8.5, and
 * that the 150-400 ns estimate must not be built on -- so what this measures
 * has to be the crossing and nothing else. It touches no Metal object and
 * dereferences nothing, which is also why it is listed in gen_remote_guard.py's
 * LOCAL_OK set: there is no handle here that could belong to another machine,
 * so guarding it in remote mode would only measure the guard.
 *
 * No `_d3d9_nop32`. Rule 1 of section 7.4 exists for argument blocks with an
 * embedded pointer; this one has none, so a 32-bit caller's block is already
 * correct and sharing the handler is the right answer rather than an
 * oversight -- the same reason slots 66/67/47/72 share theirs (section 7.11).
 *
 * Named `_d3d9_nop` after the thing being costed, not after what it does. */
static NTSTATUS
_d3d9_nop(void *obj) {
  (void)obj;
  return STATUS_SUCCESS;
}
/* madeira-d3d12's shader-converter service: runtime DXIL -> metallib. Defined
 * in research/madeira-d3d12/src/unix/ and compiled into the same static
 * library as the rest of this unix side. */
extern int madeira_ir_convert(void *args);
static NTSTATUS _madeira_ir_convert(void *args) { return (NTSTATUS)madeira_ir_convert(args); }

/* The wow64 table must stay the SAME LENGTH as the native one, because the slot
 * number is the ABI. A 32-bit guest would hand us narrowed pointers, so pointing
 * this at the native handler would read the wrong addresses rather than fail.
 * Our ARM64EC guests are 64-bit and never take this path; if one ever does, it
 * gets a named refusal instead of silent corruption. */
static NTSTATUS _madeira_ir_convert_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLDevice_newRenderPipelineStateVD_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLDevice_newResidencySet_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLResidencySet_addAllocation_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLResidencySet_commit_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLCommandQueue_addResidencySet_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLDevice_newGeometryEmulationPipelineState_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLResidencySet_removeAllocation_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLDevice_heapTextureSizeAndAlign_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLDevice_newPlacementHeap_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLHeap_newTextureAtOffset_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }

/* ml1098: runtime control (winemetal.h, struct madeira_ctl_args). */
static volatile int g_madeira_capture_req;
void madeira_capture_request(int frames) {   /* called from the app's UI */
  __sync_fetch_and_add(&g_madeira_capture_req, frames > 0 ? frames : 1);
  fprintf(stderr, "[capture] ml1098 UI requested %d frame(s)\n", frames);
}
/* ml1136: live GPU encoder-sync mode from the overlay (0 = no request). The D3D12
 * runtime polls it once per Present (op 6) and switches at a list boundary, so a
 * mode can be A/B-tested in one spot instead of across runs. */
static volatile int g_madeira_fence_req;
void madeira_set_fence_mode(int mode) {
  g_madeira_fence_req = mode;
  fprintf(stderr, "[fence-mode] ml1136 UI requested fence-chain %d\n", mode);
}
/* madeira-bcd: pipeline cache warm-up (tools/patch-winemetal-pso-warm.py).
 * MadeiraCtl op 10 from madeira-d3d12 (pso-warm = N): compile one lazy pipeline
 * on a utility-QoS queue with DXMT's own builder, release it at once, keep
 * only Metal's cached compile. See the script for the numbers. */
static dispatch_queue_t madeira_pso_warm_q[4];
static unsigned madeira_pso_warm_nq;
static _Atomic unsigned madeira_pso_warm_rr;
static _Atomic long madeira_pso_warm_sent, madeira_pso_warm_done, madeira_pso_warm_hits, madeira_pso_warm_failed;
static _Atomic uint64_t madeira_pso_warm_ns_compiled, madeira_pso_warm_ns_hits, madeira_pso_warm_said_ns;

static int madeira_pso_warm_setup(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    long long n = madeira_cfg_int("pso-warm", 0);
    if (n <= 0) return;
    if (n > 4) n = 4;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    for (long long i = 0; i < n; i++) madeira_pso_warm_q[i] = dispatch_queue_create("madeira.pso-warm", attr);
    madeira_pso_warm_nq = (unsigned)n;
    fprintf(stderr, "[pso-warm] madeira-bcd pipeline cache warm-up on: %lld utility queue(s) (madeira.cfg pso-warm)\n", n);
  });
  return madeira_pso_warm_nq > 0;
}

/* One finished warm-up: tally it, and report every 500 and whenever the
 * backlog empties (at most every 10 s). A build under 3 ms was a cache hit. */
static void madeira_pso_warm_note(uint64_t ns, int ok) {
  long done = atomic_fetch_add_explicit(&madeira_pso_warm_done, 1, memory_order_relaxed) + 1;
  long sent = atomic_load_explicit(&madeira_pso_warm_sent, memory_order_relaxed);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!ok)
    atomic_fetch_add_explicit(&madeira_pso_warm_failed, 1, memory_order_relaxed);
  else if (ns < 3000000) {
    atomic_fetch_add_explicit(&madeira_pso_warm_hits, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&madeira_pso_warm_ns_hits, ns, memory_order_relaxed);
  } else
    atomic_fetch_add_explicit(&madeira_pso_warm_ns_compiled, ns, memory_order_relaxed);
  if ((done % 500) == 0 ||
      (done >= sent && now - atomic_load_explicit(&madeira_pso_warm_said_ns, memory_order_relaxed) > 10000000000ull)) {
    long hits = atomic_load_explicit(&madeira_pso_warm_hits, memory_order_relaxed);
    long failed = atomic_load_explicit(&madeira_pso_warm_failed, memory_order_relaxed);
    long compiled = done - hits - failed;
    double msc = (double)atomic_load_explicit(&madeira_pso_warm_ns_compiled, memory_order_relaxed) / 1e6;
    double msh = (double)atomic_load_explicit(&madeira_pso_warm_ns_hits, memory_order_relaxed) / 1e6;
    atomic_store_explicit(&madeira_pso_warm_said_ns, now, memory_order_relaxed);
    fprintf(stderr, "[pso-warm] madeira-bcd %ld of %ld pipelines warmed: %ld compiled (avg %.1f ms), "
                    "%ld already in Metal's cache (avg %.2f ms), %ld failed; %ld waiting\n",
            done, sent, compiled, compiled > 0 ? msc / compiled : 0.0, hits, hits ? msh / hits : 0.0, failed,
            sent > done ? sent - done : 0);
  }
}

/* kind 0: render pipeline, 1: render pipeline + vertex descriptor, 2: compute. */
static uint32_t madeira_pso_warm_submit(obj_handle_t device, const void *info, const void *vd, unsigned kind) {
  size_t isz = kind == 2 ? sizeof(struct WMTComputePipelineInfo) : sizeof(struct WMTRenderPipelineInfo);
  size_t vsz = kind == 1 ? sizeof(struct WMTVertexDescriptorInfo) : 0;
  unsigned char *copy;
  uintptr_t f0, f1 = 0;
  struct WMTConstMemoryPointer *lookup;
  obj_handle_t *archives, ser;
  unsigned narch, i;
  if (!device || !info || kind > 2 || (kind == 1 && !vd)) return 0;
  copy = malloc(isz + vsz + 255 * sizeof(obj_handle_t));
  if (!copy) return 0;
  memcpy(copy, info, isz);
  if (vsz) memcpy(copy + isz, vd, vsz);
  archives = (obj_handle_t *)(copy + isz + vsz);
  if (kind == 2) {
    struct WMTComputePipelineInfo *c = (struct WMTComputePipelineInfo *)copy;
    f0 = (uintptr_t)c->compute_function;
    lookup = &c->binary_archives_for_lookup; narch = c->num_binary_archives_for_lookup; ser = c->binary_archive_for_serialization;
  } else {
    struct WMTRenderPipelineInfo *r = (struct WMTRenderPipelineInfo *)copy;
    f0 = (uintptr_t)r->vertex_function;
    f1 = (uintptr_t)r->fragment_function;
    lookup = &r->binary_archives_for_lookup; narch = r->num_binary_archives_for_lookup; ser = r->binary_archive_for_serialization;
  }
  /* The game may release the pipeline (and its functions) before the queue
   * gets to it. The same goes for its binary archives, and the lookup list is
   * in the caller's memory: the copy gets a list of its own. */
  if (f0) [(id)f0 retain];
  if (f1) [(id)f1 retain];
  if (!lookup->ptr) narch = 0;
  for (i = 0; i < narch; i++) {
    archives[i] = ((const obj_handle_t *)lookup->ptr)[i];
    if (archives[i]) [(id)archives[i] retain];
  }
  if (narch) lookup->ptr = archives;
  if (ser) [(id)ser retain];
  [(id)device retain];
  atomic_fetch_add_explicit(&madeira_pso_warm_sent, 1, memory_order_relaxed);
  dispatch_async(madeira_pso_warm_q[atomic_fetch_add_explicit(&madeira_pso_warm_rr, 1, memory_order_relaxed) %
                                    madeira_pso_warm_nq], ^{
    @autoreleasepool {
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      obj_handle_t pso = 0;
      if (kind == 2) {
        struct unixcall_mtldevice_newcomputepso p;
        memset(&p, 0, sizeof p);
        p.device = device; p.info.ptr = copy;
        _MTLDevice_newComputePipelineState(&p);
        pso = p.ret_pso;
      } else if (kind == 1) {
        struct unixcall_mtldevice_newrenderpso_vd p;
        memset(&p, 0, sizeof p);
        p.device = device; p.info.ptr = copy; p.vd.ptr = copy + isz;
        _MTLDevice_newRenderPipelineStateVD(&p);
        pso = p.ret_pso;
      } else {
        struct unixcall_mtldevice_newrenderpso p;
        memset(&p, 0, sizeof p);
        p.device = device; p.info.ptr = copy;
        _MTLDevice_newRenderPipelineState(&p);
        pso = p.ret_pso;
      }
      madeira_pso_warm_note(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, pso != 0);
      if (pso) [(id)pso release];
      if (f0) [(id)f0 release];
      if (f1) [(id)f1 release];
      for (unsigned k = 0; k < narch; k++)
        if (archives[k]) [(id)archives[k] release];
      if (ser) [(id)ser release];
      [(id)device release];
      free(copy);
    }
  });
  return 1;
}

/* madeira-bcd: native file access for the D3D12 shader cache (tools/patch-winemetal-sc-native.py).
 * madeira-d3d12's cache entries, %LOCALAPPDATA%\Madeira\ShaderCache\<build>\<bb>\<key>.msc,
 * read and written here relative to an open descriptor of the build directory
 * instead of through Wine's file API (three wineserver requests and a server
 * realpath() per entry). The same files, names and contents. MadeiraCtl ops
 * 20 (open), 21 (get) and 22 (put); see the script. */
#include <pthread.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

/* One get or put; madeira_d3d12.c (struct mad_scn_io) has the same layout. */
struct madeira_scn_io {
  uint64_t key[2];   /* the entry's key: file <key[0] >> 56 as %02x>/<key[0]><key[1] as %016llx>.msc */
  uint64_t data;     /* get: where the entry goes; put: the entry */
  uint64_t cap;      /* get: room at data (0: only whether the entry is there) */
  uint64_t len;      /* get: the entry's length (out); put: its length */
  uint32_t handle;   /* from op 20 */
  uint32_t flags;    /* 0 */
};
#define MADEIRA_SCN_MAX 8
#define MADEIRA_SCN_MAX_LEN (256ull << 20)   /* madeira_d3d12.c mad_sc_read_file's limit */

static struct { char dir[1024]; int fd; } madeira_scn_tab[MADEIRA_SCN_MAX];
static unsigned madeira_scn_n;
static pthread_mutex_t madeira_scn_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t madeira_scn_nonce;   /* set at the first open, under the lock: this run's temporary names */
static _Atomic uint64_t madeira_scn_seq, madeira_scn_again;
static _Atomic uint32_t madeira_scn_errors;

static uint32_t madeira_scn_open(const char *dir) {
  uint32_t h = 0;
  unsigned i;
  if (!dir || !*dir || strlen(dir) >= sizeof madeira_scn_tab[0].dir) return 0;
  pthread_mutex_lock(&madeira_scn_mu);
  if (!madeira_scn_nonce) madeira_scn_nonce = (uint32_t)time(NULL) | 1u;   /* differs from an earlier run's leftovers */
  for (i = 0; i < madeira_scn_n && !h; i++)
    if (!strcmp(madeira_scn_tab[i].dir, dir)) h = i + 1;
  if (!h && madeira_scn_n < MADEIRA_SCN_MAX) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
      snprintf(madeira_scn_tab[madeira_scn_n].dir, sizeof madeira_scn_tab[0].dir, "%s", dir);
      madeira_scn_tab[madeira_scn_n].fd = fd;
      h = ++madeira_scn_n;
    } else
      fprintf(stderr, "[sc-native] madeira-bcd cannot open the shader cache directory (errno %d); "
                      "madeira-d3d12 keeps Wine's file calls\n", errno);
  }
  pthread_mutex_unlock(&madeira_scn_mu);
  return h;
}

/* A handle's directory descriptor, -1 for none; entries never change once made. */
static int madeira_scn_dirfd(uint32_t h) {
  int fd = -1;
  pthread_mutex_lock(&madeira_scn_mu);
  if (h >= 1 && h <= madeira_scn_n) fd = madeira_scn_tab[h - 1].fd;
  pthread_mutex_unlock(&madeira_scn_mu);
  return fd;
}

/* "<bb>/<key[0]><key[1]>.msc", as madeira_d3d12.c mad_sc_path names it. */
static void madeira_scn_name(const uint64_t key[2], char out[64]) {
  snprintf(out, 64, "%02x/%016llx%016llx.msc", (unsigned)(key[0] >> 56),
           (unsigned long long)key[0], (unsigned long long)key[1]);
}

static void madeira_scn_error(const char *what, int e) {
  uint32_t n = atomic_fetch_add_explicit(&madeira_scn_errors, 1, memory_order_relaxed) + 1;
  if (n <= 8)
    fprintf(stderr, "[sc-native] madeira-bcd shader cache %s failed natively (errno %d); "
                    "that entry goes through Wine's file calls\n", what, e);
}

static uint32_t madeira_scn_get(struct madeira_scn_io *io) {
  char name[64];
  struct stat st;
  unsigned char *b = (unsigned char *)(uintptr_t)io->data;
  uint64_t off = 0;
  int dfd = madeira_scn_dirfd(io->handle), fd;
  if (dfd < 0) return 3;
  madeira_scn_name(io->key, name);
  if (!io->cap) {   /* is it there? (as GetFileAttributesW answers: anything by that name) */
    if (fstatat(dfd, name, &st, 0) != 0) {
      if (errno == ENOENT || errno == ENOTDIR) return 0;
      madeira_scn_error("lookup", errno);
      return 3;
    }
    io->len = (uint64_t)st.st_size;
    return 2;
  }
  fd = openat(dfd, name, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT || errno == ENOTDIR) return 0;
    madeira_scn_error("read", errno);
    return 3;
  }
  /* Not a regular file, or past the reader's limit: the caller's Wine path decides, as before. */
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > MADEIRA_SCN_MAX_LEN) {
    close(fd);
    return 3;
  }
  io->len = (uint64_t)st.st_size;
  if (io->len > io->cap || !b) { close(fd); return 2; }
  while (off < io->len) {
    ssize_t r = pread(fd, b + off, (size_t)(io->len - off), (off_t)off);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    off += (uint64_t)r;
  }
  close(fd);
  return off == io->len ? 1u : 3u;
}

static uint32_t madeira_scn_put(const struct madeira_scn_io *io) {
  char name[64], tmp[96], bucket[4];
  const unsigned char *b = (const unsigned char *)(uintptr_t)io->data;
  uint64_t off = 0;
  int dfd = madeira_scn_dirfd(io->handle), fd = -1, tries, ok = 1;
  if (dfd < 0 || !b || !io->len || io->len > MADEIRA_SCN_MAX_LEN) return 0;
  madeira_scn_name(io->key, name);
  for (tries = 0; fd < 0 && tries < 4; tries++) {
    snprintf(tmp, sizeof tmp, "%s.%08x%llx.tmp", name, madeira_scn_nonce,
             (unsigned long long)atomic_fetch_add_explicit(&madeira_scn_seq, 1, memory_order_relaxed));
    fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0 && errno == ENOENT) {   /* no bucket directory yet: made as Wine's CreateDirectoryW makes it */
      snprintf(bucket, sizeof bucket, "%02x", (unsigned)(io->key[0] >> 56));
      if (mkdirat(dfd, bucket, 0777) == 0 || errno == EEXIST)
        fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    }
    if (fd < 0 && errno != EEXIST) break;
  }
  if (fd < 0) { madeira_scn_error("write", errno); return 0; }
  while (off < io->len) {
    ssize_t w = pwrite(fd, b + off, (size_t)(io->len - off), (off_t)off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) { ok = 0; break; }
    off += (uint64_t)w;
  }
  if (close(fd) != 0) ok = 0;
  if (ok) {
    /* A count only: an entry already there was converted twice, by two threads
     * that missed the same key at once (or an earlier run's file is replaced). */
    struct stat st;
    int again = fstatat(dfd, name, &st, 0) == 0;
    if (renameat(dfd, tmp, dfd, name) == 0) {
      if (again) {
        uint64_t n = atomic_fetch_add_explicit(&madeira_scn_again, 1, memory_order_relaxed) + 1;
        if (n == 1 || n == 10 || n == 100 || n % 1000 == 0)
          fprintf(stderr, "[sc-native] madeira-bcd %llu shader-cache entries were already there when stored "
                          "(converted twice, e.g. by two threads at once)\n", (unsigned long long)n);
      }
      return 1;
    }
  }
  madeira_scn_error("write", errno);
  unlinkat(dfd, tmp, 0);
  return 0;
}

static uint32_t madeira_scn_ctl(struct madeira_ctl_args *a) {
  struct madeira_scn_io *io = (struct madeira_scn_io *)(uintptr_t)a->ptr;
  switch (a->op) {
  case 20: return madeira_scn_open((const char *)(uintptr_t)a->ptr);
  case 21: return io ? madeira_scn_get(io) : 3;
  case 22: return io ? madeira_scn_put(io) : 0;
  default: return 0;
  }
}

/* madeira-bcd: late render-pass store actions (tools/patch-winemetal-rp-store.py).
 * MadeiraCtl op 24 from madeira-d3d12 (rp-discard = 1): the store actions of an
 * open render encoder whose pass said MTLStoreActionUnknown, set before
 * endEncoding; 0xff leaves one alone, encoder 0 is a probe. */
struct madeira_rp_store_req { uint64_t enc; uint8_t color[8], depth, stencil, pad[6]; };
static uint32_t madeira_rp_store(const struct madeira_rp_store_req *r) {
  id<MTLRenderCommandEncoder> enc;
  unsigned i;
  if (!r->enc) return 1;
  enc = (id<MTLRenderCommandEncoder>)(uintptr_t)r->enc;
  for (i = 0; i < 8; i++)
    if (r->color[i] != 0xff) [enc setColorStoreAction:(MTLStoreAction)r->color[i] atIndex:i];
  if (r->depth != 0xff) [enc setDepthStoreAction:(MTLStoreAction)r->depth];
  if (r->stencil != 0xff) [enc setStencilStoreAction:(MTLStoreAction)r->stencil];
  return 1;
}

static NTSTATUS _madeira_ctl(void *args) {
  struct madeira_ctl_args *a = args;
  if (!a) return STATUS_SUCCESS;
  a->ret = 0;
  switch (a->op) {
  case 0: {
    int n;
    do { n = g_madeira_capture_req; } while (n && !__sync_bool_compare_and_swap(&g_madeira_capture_req, n, 0));
    a->ret = (uint32_t)n;
    break;
  }
  case 1: {
    const char *docs = getenv("MADEIRA_DOCS_DIR");
    char path[1400];
    int fd;
    if (!docs || !*docs || !a->name[0] || !a->ptr) break;
    snprintf(path, sizeof path, "%s/capture", docs);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/capture/%s", docs, a->name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { fprintf(stderr, "[capture] ml1098 cannot create %s: %s\n", path, strerror(errno)); break; }
    {
      const unsigned char *p = (const unsigned char *)(uintptr_t)a->ptr;
      uint64_t left = a->len; int ok = 1;
      while (left) { ssize_t w = write(fd, p, left > (1u << 20) ? (1u << 20) : (size_t)left); if (w <= 0) { ok = 0; break; } p += w; left -= (uint64_t)w; }
      close(fd);
      a->ret = ok ? 1u : 0u;
    }
    break;
  }
  case 3: {   /* ml1108: GPU start/end of a COMPLETED command buffer (seconds, CACurrentMediaTime base) */
    struct { uint64_t cb; double start, end; } *t = (void *)(uintptr_t)a->ptr;
    if (!t || !t->cb || wmtr_enabled()) break;
    t->start = [(id<MTLCommandBuffer>)(uintptr_t)t->cb GPUStartTime];
    t->end = [(id<MTLCommandBuffer>)(uintptr_t)t->cb GPUEndTime];
    a->ret = 1;
    break;
  }
  case 4: {   /* ml1128: probe role for the CALLING thread (runs on it); len = role char, ptr = Windows TID */
    extern void ios_xp_set_role(int role, uint64_t wtid);
    ios_xp_set_role((int)a->len, a->ptr);
    a->ret = 1;
    break;
  }
  case 30: {  /* madeira-bcd: present-fx (tools/patch-winemetal-present-fx.py): ptr = five uint32: winemetal enlarges the picture itself
               * (1/0), the upscaling mode (0 none, 1 a factor, 2 to the screen), the factor times 1000, the screen's long
               * and short side in pixels */
    uint32_t *o = (uint32_t *)(uintptr_t)a->ptr;
    int on;
    if (!o || a->len < 5 * sizeof(uint32_t) || wmtr_enabled()) break;
    on = madeira_fgl_mode() && !wmtr_enabled() && !atomic_load_explicit(&g_pfx_broken, memory_order_relaxed);   /* madeira-bcd: postfx */
    if (on) madeira_pfx_up_init();
    o[0] = on ? 1u : 0u;
    o[1] = on && atomic_load_explicit(&g_pfx_up_mode, memory_order_relaxed) > 0 ? (uint32_t)atomic_load_explicit(&g_pfx_up_mode, memory_order_relaxed) : 0u;
    o[2] = (uint32_t)atomic_load_explicit(&g_pfx_up_milli, memory_order_relaxed);
    o[3] = (uint32_t)atomic_load_explicit(&g_pfx_screen_long, memory_order_relaxed);
    o[4] = (uint32_t)atomic_load_explicit(&g_pfx_screen_short, memory_order_relaxed);
    a->ret = 1;
    break;
  }
  case 31:    /* madeira-bcd frames made (tools/patch-winemetal-frames-made.py): the calling thread's next present is a frame made by frame
               * generation, counted apart from the game's (no pointer, no length) */
    t_madeira_made_next = 1;
    a->ret = 1;
    break;
  case 6:     /* ml1136: requested fence-chain mode (0 = none) */
    a->ret = (uint32_t)g_madeira_fence_req;
    break;
  case 11:    /* pipeline archive directory (pso-archive); ptr = a unix path */
    if (a->ptr && !wmtr_enabled()) a->ret = madeira_arch_name((const char *)(uintptr_t)a->ptr);
    break;
  case 10: {  /* madeira-bcd: pipeline cache warm-up (tools/patch-winemetal-pso-warm.py); len = kind
               * (0 render, 1 render + vertex descriptor, 2 compute), ptr = { device, info, vd } */
    const uint64_t *r = (const uint64_t *)(uintptr_t)a->ptr;
    if (!r || wmtr_enabled() || !madeira_pso_warm_setup()) break;
    a->ret = madeira_pso_warm_submit((obj_handle_t)r[0], (const void *)(uintptr_t)r[1],
                                     (const void *)(uintptr_t)r[2], (unsigned)a->len);
    break;
  }
  case 5: {   /* ml1128: the PE counter block the probe samples */
    extern volatile uint64_t ios_xp_pe_block, ios_xp_pe_len;
    ios_xp_pe_len = a->len; ios_xp_pe_block = a->ptr;
    a->ret = 1;
    break;
  }
  case 7: {   /* ml2000: memory headroom for DXMT's automatic mip clamp.
               * len = os_proc_available_memory() bytes (lowered to the memory
               * cap, see madeira_ram_cap), ptr = phys_footprint
               * bytes (0 when task_info fails), ret = 1 for a known metric.
               * ret stays 0 before the first usable sample and in remote mode,
               * where textures live on the other machine. No
               * pointer is read or written, which is why the wow64 entry may
               * forward this op unchanged. */
    task_vm_info_data_t vmi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    uint64_t avail, foot;
    if (wmtr_enabled()) break;
    foot = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vmi, &cnt) == KERN_SUCCESS
               ? (uint64_t)vmi.phys_footprint : 0;
    avail = madeira_avail_memory(foot);
    /* BCD (2026-12-15): zero headroom after a valid local reading is pressure.
     * Keep it distinct from an unavailable metric so auto clamp can recover. */
    static atomic_bool headroom_measured;
    if (avail)
      atomic_store_explicit(&headroom_measured, true, memory_order_relaxed);
    else if (!foot || !atomic_load_explicit(&headroom_measured, memory_order_relaxed))
      break;
    a->len = avail;
    a->ptr = foot;
    a->ret = 1;
    break;
  }
  case 8: {   /* madeira-bcd: GPU fault attribution (tools/patch-dxmt-gpu-fault-info.py) */
    MTLCommandBufferDescriptor *desc;
    id<MTLCommandBuffer> cb;
    if (wmtr_enabled() || !a->ptr) break;
    desc = [MTLCommandBufferDescriptor new];
    desc.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    cb = [(id<MTLCommandQueue>)(uintptr_t)a->ptr commandBufferWithDescriptor:desc];
    [desc release];
    a->len = (uint64_t)(uintptr_t)cb;
    a->ret = cb ? 1u : 0u;
    break;
  }
  case 9: {   /* madeira-bcd: which encoders of a failed command buffer faulted */
    struct { uint64_t cb, buf, size; } *t = (void *)(uintptr_t)a->ptr;
    char *out; size_t cap, n = 0;
    unsigned completed = 0, pending = 0;
    if (wmtr_enabled() || !t || !t->cb || !t->buf || t->size < 64) break;
    out = (char *)(uintptr_t)t->buf; cap = (size_t)t->size; out[0] = 0;
    @autoreleasepool {
      NSError *err = [(id<MTLCommandBuffer>)(uintptr_t)t->cb error];
      NSArray *infos = err ? err.userInfo[MTLCommandBufferEncoderInfoErrorKey] : nil;
      if (err) {   /* the MTLCommandBufferError code: 3 timeout, 4 page fault, ... */
        int w0 = snprintf(out, cap, "code %ld (%s): ", (long)err.code, err.domain.UTF8String ? err.domain.UTF8String : "?");
        if (w0 > 0 && (size_t)w0 < cap) n = (size_t)w0;
      }
      for (int pass = 0; pass < 2; pass++) {
        for (id<MTLCommandBufferEncoderInfo> info in infos) {
          MTLCommandEncoderErrorState st = info.errorState;
          const char *sn;
          int w;
          if (pass == 0) {
            if (st == MTLCommandEncoderErrorStateCompleted) completed++;
            if (st == MTLCommandEncoderErrorStatePending) pending++;
            if (st != MTLCommandEncoderErrorStateFaulted) continue;
            sn = "FAULTED";
          } else {
            if (st == MTLCommandEncoderErrorStateAffected) sn = "affected";
            else if (st == MTLCommandEncoderErrorStateUnknown) sn = "unknown";
            else continue;
          }
          if (n + 32 >= cap) break;
          w = snprintf(out + n, cap - n, "%s[%s] %s", (n && out[n - 2] != ':') ? "; " : "", sn,
                       info.label.length ? info.label.UTF8String : "(no label)");
          if (w < 0 || (size_t)w >= cap - n) { n = cap - 1; break; }
          n += (size_t)w;
          for (NSString *sp in info.debugSignposts) {
            w = snprintf(out + n, cap - n, " {%s}", sp.UTF8String);
            if (w < 0 || (size_t)w >= cap - n) { n = cap - 1; break; }
            n += (size_t)w;
          }
        }
      }
      if (n + 48 < cap)
        snprintf(out + n, cap - n, "%s(%u completed, %u pending, %u encoders)", n ? "; " : "",
                 completed, pending, (unsigned)infos.count);
    }
    a->ret = 1;
    break;
  }
  case 2: {
    char v[512];
    if (madeira_cfg_get(a->name, v, sizeof v)) {
      if (a->ptr && a->len) { strncpy((char *)(uintptr_t)a->ptr, v, (size_t)a->len - 1); ((char *)(uintptr_t)a->ptr)[a->len - 1] = 0; }
      a->ret = 1;
    }
    break;
  }
  case 20: case 21: case 22:   /* madeira-bcd: native file access for the D3D12 shader cache
                                * (tools/patch-winemetal-sc-native.py): open, get, put */
    a->ret = madeira_scn_ctl(a);
    break;
  case 24:    /* madeira-bcd: late render-pass store actions (tools/patch-winemetal-rp-store.py) */
    if (!a->ptr || a->len < sizeof(struct madeira_rp_store_req) || wmtr_enabled()) break;
    a->ret = madeira_rp_store((const struct madeira_rp_store_req *)(uintptr_t)a->ptr);
    break;
  default: break;
  }
  return STATUS_SUCCESS;
}
/* ml2000: the other ops carry guest pointers in ptr (which would need
 * UInt32ToPtr) and stay unimplemented for 32-bit callers. Op 7 is pointer-free
 * and struct madeira_ctl_args has the same offsets on i386 (two uint32, then
 * uint64s at 8 and 16, name at 24), so the i386 d3d11.dll gets the same
 * headroom reading. */
static NTSTATUS _madeira_ctl_wow64(void *args) {
  struct madeira_ctl_args *a = args;
  if (a && a->op == 7) return _madeira_ctl(args);
  if (a && a->op == 31) return _madeira_ctl(args);   /* madeira-bcd frames made: no pointer in it */
  /* madeira-bcd ctl-gpu-time-wow64-v1 (round 624, Far Cry 2 Z7CADQ; tools/patch-winemetal-ctl-gpu-time-wow64.py): op 3 for a
   * 32-bit caller while the [frame] instrument is on (MADEIRA_FRAME_STATS), its guest pointer converted; then DXMT's [gpu-perf]
   * line appears for 32-bit games too. Without the switch: not implemented, as before. */
  if (a && a->op == 3 && madeira_frame_hooks_on()) {
    struct madeira_ctl_args host = *a;
    host.ptr = (uint64_t)(uintptr_t)UInt32ToPtr((uint32_t)a->ptr);
    NTSTATUS status = _madeira_ctl(&host);
    a->ret = host.ret;
    return status;
  }
  return STATUS_NOT_IMPLEMENTED;
}

#if TARGET_OS_IOS
/* On iOS we statically link DXMT's unix side into the host app (Madeira.app),
 * alongside ntdll's own __wine_unix_call_funcs. Rename ours so the linker
 * doesn't get a duplicate symbol; our ntdll's load_builtin_unixlib picks
 * it up by name when a DLL registers winemetal.so as its unix path.        */
#define __wine_unix_call_funcs dxmt_winemetal_unix_call_funcs
/* MADEIRA (WOW64_DESIGN.md section 7): same treatment for the 32-bit table,
 * so the iOS ntdll has a name to bind to.  It matters because the static-link
 * fallback in load_builtin_unixlib (build/ntdll-unix/virtual_ios.c, the
 * `strstr(match, "winemetal")` branch) currently ignores its `wow` argument
 * and hands every caller the 64-bit table -- see the hand-off note in
 * WOW64_DESIGN.md section 7; that branch has to select this symbol when
 * `wow` is set, exactly as get_unixlib_funcs() does for a real .so.  The
 * naming also matches build/ntdll-unix/build.sh's compile_unixlib, which
 * renames both tables to <prefix>_unix_call{,_wow64}_funcs. */
#define __wine_unix_call_wow64_funcs dxmt_winemetal_unix_call_wow64_funcs
#endif


/* ml880: residency sets (slots 129-132). Local bodies need iOS 18 / macOS 15;
 * on anything older the calls are no-ops and the runtime falls back to its
 * per-draw useResource lists. */
static NTSTATUS
_MTLDevice_newResidencySet(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    struct rm_ret_handle r;
    uint32_t st = wmtr_call(RM_OP_NEW_RESIDENCY_SET, &a, sizeof a, &r, sizeof r, 0);
    params->ret = (st == RM_OK) ? r.handle : 0;
    fprintf(stderr, "[wmt-remote] ml881 newResidencySet: op=%u status=%u handle=%#llx\n",
            (unsigned)RM_OP_NEW_RESIDENCY_SET, st, (unsigned long long)params->ret);
    return STATUS_SUCCESS;
  }
  params->ret = 0;
  if (@available(iOS 18.0, macOS 15.0, *)) {
    MTLResidencySetDescriptor *d = [[MTLResidencySetDescriptor alloc] init];
    d.initialCapacity = (NSUInteger)params->arg;
    NSError *e = nil;
    params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newResidencySetWithDescriptor:d error:&e];
  }
  return STATUS_SUCCESS;
}

/* madeira-bcd: residency-set lock (build 1022; Ghost of Tsushima HZP968: AGXMetalG19P+0x4b0 SEGV inside
 * _MTLResidencySet_commit): MTLResidencySet mutations are not thread-safe. Serialize
 * addAllocation / removeAllocation / commit / addResidencySet with a strict leaf lock
 * (wmt_stale_check stays outside so it never nests with g_wmt_freed_lock). */
static os_unfair_lock g_wmt_resset_lock = OS_UNFAIR_LOCK_INIT;

static NTSTATUS
_MTLResidencySet_addAllocation(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    wmtr_call(RM_OP_RESIDENCY_ADD, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  if (@available(iOS 18.0, macOS 15.0, *)) {
    wmt_stale_check(params->arg, "residency add");   /* ml1156 */
    os_unfair_lock_lock(&g_wmt_resset_lock);
    [(id<MTLResidencySet>)params->handle addAllocation:(id<MTLAllocation>)params->arg];
    os_unfair_lock_unlock(&g_wmt_resset_lock);
  }
  return STATUS_SUCCESS;
}

/* ml1050: the set RETAINS what it holds, and the D3D12 runtime only ever added.
 * Every texture, buffer and view the application destroyed therefore stayed
 * allocated for the rest of the run. Removal is staged until the next commit. */
static NTSTATUS
_MTLResidencySet_removeAllocation(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  if (wmtr_enabled()) return STATUS_SUCCESS;   /* the remote host owns its own set */
  if (@available(iOS 18.0, macOS 15.0, *)) {
    os_unfair_lock_lock(&g_wmt_resset_lock);
    [(id<MTLResidencySet>)params->handle removeAllocation:(id<MTLAllocation>)params->arg];
    os_unfair_lock_unlock(&g_wmt_resset_lock);
  }
  return STATUS_SUCCESS;
}

/* ml1072: placement heaps for the D3D12 runtime's small-texture sub-allocator. */
static NTSTATUS
_MTLDevice_heapTextureSizeAndAlign(void *obj) {
  struct unixcall_mtldevice_heaptexturesizealign *params = obj;
  params->ret_size = 0; params->ret_align = 0;
  if (wmtr_enabled()) return STATUS_SUCCESS;
  {
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, params->info.ptr);
    MTLSizeAndAlign sa = [(id<MTLDevice>)params->device heapTextureSizeAndAlignWithDescriptor:desc];
    params->ret_size = sa.size; params->ret_align = sa.align;
    [desc release];
  }
  return STATUS_SUCCESS;
}
static NTSTATUS
_MTLDevice_newPlacementHeap(void *obj) {
  struct unixcall_mtldevice_newplacementheap *params = obj;
  params->ret = 0;
  if (wmtr_enabled()) return STATUS_SUCCESS;
  {
    MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
    hd.type = MTLHeapTypePlacement;
    hd.size = params->size;
    hd.storageMode = ((params->options & 0x30) == WMTResourceStorageModePrivate) ? MTLStorageModePrivate : MTLStorageModeShared;
    { /* madeira-bcd: heap-untracked (tools/patch-winemetal-heap-untracked.py) */
      static int untracked = -1, said;
      if (untracked < 0) untracked = madeira_cfg_int("heap-untracked", 0) > 0;
      hd.hazardTrackingMode = untracked ? MTLHazardTrackingModeUntracked : MTLHazardTrackingModeTracked;
      if (untracked && said++ < 3)
        fprintf(stderr, "[heap-untracked] madeira-bcd placement heap %llu MB: hazard tracking OFF (madeira.cfg heap-untracked = 1; "
                        "the D3D12 runtime's encoder fences order its work)\n", (unsigned long long)(params->size >> 20));
    }
    params->ret = (obj_handle_t)[(id<MTLDevice>)params->device newHeapWithDescriptor:hd];
    [hd release];
  }
  return STATUS_SUCCESS;
}
static NTSTATUS
_MTLHeap_newTextureAtOffset(void *obj) {
  struct unixcall_mtlheap_newtextureatoffset *params = obj;
  struct WMTTextureInfo *info = params->info.ptr;
  params->ret = 0;
  if (wmtr_enabled()) return STATUS_SUCCESS;
  {
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);
    id<MTLTexture> t = [(id<MTLHeap>)params->heap newTextureWithDescriptor:desc offset:params->offset];
    params->ret = (obj_handle_t)t;
    info->gpu_resource_id = t ? [t gpuResourceID]._impl : 0;
    info->mach_port = 0;
    [desc release];
  }
  return STATUS_SUCCESS;
}

/* ml1145: buffers placed in a placement heap (D3D12 placed resources in DEFAULT heaps). */
static NTSTATUS
_MTLDevice_heapBufferSizeAndAlign(void *obj) {
  struct unixcall_mtldevice_heapbuffersizealign *params = obj;
  params->ret_size = 0; params->ret_align = 0;
  if (wmtr_enabled()) return STATUS_SUCCESS;
  {
    MTLSizeAndAlign sa = [(id<MTLDevice>)params->device heapBufferSizeAndAlignWithLength:params->length
                                                                                  options:madeira_cpu_cache_mode((MTLResourceOptions)params->options)];
    params->ret_size = sa.size; params->ret_align = sa.align;
  }
  return STATUS_SUCCESS;
}
static NTSTATUS
_MTLHeap_newBufferAtOffset(void *obj) {
  struct unixcall_mtlheap_newbufferatoffset *params = obj;
  struct WMTBufferInfo *info = params->info.ptr;
  params->ret = 0;
  if (wmtr_enabled()) return STATUS_SUCCESS;
  {
    id<MTLBuffer> b = [(id<MTLHeap>)params->heap newBufferWithLength:info->length
                                                             options:madeira_cpu_cache_mode((MTLResourceOptions)info->options)
                                                              offset:params->offset];
    params->ret = (obj_handle_t)b;
    if (wmt_stale_probe_on()) wmt_freed_set((uintptr_t)b, 0);   /* ml1156 */
    info->memory.ptr = (b && [b storageMode] != MTLStorageModePrivate) ? [b contents] : NULL;
    info->gpu_address = b ? [b gpuAddress] : 0;
  }
  return STATUS_SUCCESS;
}
static NTSTATUS _MTLDevice_heapBufferSizeAndAlign_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }
static NTSTATUS _MTLHeap_newBufferAtOffset_wow64(void *args) { (void)args; return STATUS_NOT_IMPLEMENTED; }

static NTSTATUS
_MTLResidencySet_commit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle a = { params->handle };
    wmtr_call(RM_OP_RESIDENCY_COMMIT, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  if (@available(iOS 18.0, macOS 15.0, *)) {
    os_unfair_lock_lock(&g_wmt_resset_lock);
    [(id<MTLResidencySet>)params->handle commit];
    [(id<MTLResidencySet>)params->handle requestResidency];
    os_unfair_lock_unlock(&g_wmt_resset_lock);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandQueue_addResidencySet(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  if (wmtr_enabled()) {
    struct rm_arg_handle_u64 a = { params->handle, params->arg };
    wmtr_call(RM_OP_QUEUE_ADD_RESIDENCY, &a, sizeof a, 0, 0, 0);
    return STATUS_SUCCESS;
  }
  if (@available(iOS 18.0, macOS 15.0, *)) {
    os_unfair_lock_lock(&g_wmt_resset_lock);
    [(id<MTLCommandQueue>)params->handle addResidencySet:(id<MTLResidencySet>)params->arg];
    os_unfair_lock_unlock(&g_wmt_resset_lock);
  }
  return STATUS_SUCCESS;
}

/* ml927: geometry-shader emulation pipeline (converter mesh emulation). The
 * attachments cross as a WMTMeshRenderPipelineInfo and the libraries, names
 * and configuration as a WMTGeometryEmulationInfo right after it; the host
 * builds the functions (with their function constants and the linked stage-in
 * function) itself. Local backend (ml1138): built here the same way; iPhones
 * with mesh shaders render locally. */
static NTSTATUS
_MTLDevice_newGeometryEmulationPipelineState(void *obj) {
  struct unixcall_mtldevice_newgeompso *params = obj;
  params->ret_error = 0;
  params->ret_pso = 0;
  if (wmtr_enabled()) {
    uint8_t buf[sizeof(struct rm_wmt_info) + sizeof(struct WMTMeshRenderPipelineInfo) + sizeof(struct WMTGeometryEmulationInfo)];
    struct rm_wmt_info *w = (void *)buf;
    w->owner = params->device;
    w->info_len = sizeof(struct WMTMeshRenderPipelineInfo) + sizeof(struct WMTGeometryEmulationInfo);
    w->extra_count = 0;
    memcpy(buf + sizeof *w, params->info.ptr, sizeof(struct WMTMeshRenderPipelineInfo));
    memcpy(buf + sizeof *w + sizeof(struct WMTMeshRenderPipelineInfo), params->ge.ptr, sizeof(struct WMTGeometryEmulationInfo));
    struct rm_ret_handle r;
    params->ret_pso = (wmtr_call(RM_OP_NEW_GEOM_PSO_INFO, buf, sizeof buf, &r, sizeof r, 0) == RM_OK) ? r.handle : 0;
    if (!params->ret_pso)
      fprintf(stderr, "[wmt-remote] host refused a geometry-emulation pipeline\n");
    return STATUS_SUCCESS;
  }
  /* ml1138: LOCAL geometry emulation, exactly what IRRuntimeNewGeometryEmulationPipeline
   * (and rmetald's RM_OP_NEW_GEOM_PSO_INFO) does. Object stage = the vertex
   * shader's converter object entry with tessellation off, with the stage-in
   * function linked in; mesh stage = the geometry shader, told the vertex output
   * size; fragment = the pixel shader. Until now the local backend refused these,
   * the fallback plain pipeline cannot link a VS converted for stage-in
   * ("unresolved visible function reference: irconverter_stage_in_shader"), and a
   * UE5 title froze on the device waiting for its WriteToSlice pipelines. */
  @autoreleasepool {
    const struct WMTMeshRenderPipelineInfo *i = params->info.ptr;
    const struct WMTGeometryEmulationInfo *g = params->ge.ptr;
    id<MTLLibrary> Ls = (id<MTLLibrary>)g->stagein_library, Lv = (id<MTLLibrary>)g->vertex_library;
    id<MTLLibrary> Lg = (id<MTLLibrary>)g->geometry_library, Lf = (id<MTLLibrary>)g->fragment_library;
    MTLMeshRenderPipelineDescriptor *d;
    MTLFunctionConstantValues *cv;
    id<MTLFunction> fsi, fo, fm, ff = nil;
    NSError *e = nil;
    BOOL tess = NO;
    int vsz = (int)g->gs_vertex_size_bytes;
    if (!Ls || !Lv || !Lg || (g->fragment_function[0] && !Lf)) {
      fprintf(stderr, "[winemetal] ml1138 geometry pipeline: missing library (stage-in %d vertex %d geometry %d fragment %d)\n",
              !!Ls, !!Lv, !!Lg, !!Lf);
      return STATUS_SUCCESS;
    }
    d = [[[MTLMeshRenderPipelineDescriptor alloc] init] autorelease];
    for (unsigned c = 0; c < 8; c++) {
      d.colorAttachments[c].pixelFormat = to_metal_pixel_format(i->colors[c].pixel_format);
      d.colorAttachments[c].blendingEnabled = i->colors[c].blending_enabled;
      d.colorAttachments[c].writeMask = (MTLColorWriteMask)i->colors[c].write_mask;
      d.colorAttachments[c].alphaBlendOperation = (MTLBlendOperation)i->colors[c].alpha_blend_operation;
      d.colorAttachments[c].rgbBlendOperation = (MTLBlendOperation)i->colors[c].rgb_blend_operation;
      d.colorAttachments[c].sourceRGBBlendFactor = (MTLBlendFactor)i->colors[c].src_rgb_blend_factor;
      d.colorAttachments[c].sourceAlphaBlendFactor = (MTLBlendFactor)i->colors[c].src_alpha_blend_factor;
      d.colorAttachments[c].destinationRGBBlendFactor = (MTLBlendFactor)i->colors[c].dst_rgb_blend_factor;
      d.colorAttachments[c].destinationAlphaBlendFactor = (MTLBlendFactor)i->colors[c].dst_alpha_blend_factor;
    }
    d.depthAttachmentPixelFormat = to_metal_pixel_format(i->depth_pixel_format);
    d.stencilAttachmentPixelFormat = to_metal_pixel_format(i->stencil_pixel_format);
    d.alphaToCoverageEnabled = i->alpha_to_coverage_enabled;
    d.rasterizationEnabled = i->rasterization_enabled;
    d.rasterSampleCount = i->raster_sample_count ? i->raster_sample_count : 1;

    if (g->tessellation) {
      /* DXIL tessellation, built exactly as the converter runtime's
       * IRRuntimeNewGeometryTessellationEmulationPipeline builds it. */
      id<MTLLibrary> Lh = (id<MTLLibrary>)g->hull_library, Ld = (id<MTLLibrary>)g->domain_library;
      id<MTLFunction> th = nil, tt = nil, td = nil, tm = nil;
      MTLFunctionConstantValues *vc = [[[MTLFunctionConstantValues alloc] init] autorelease];
      MTLFunctionConstantValues *hc = [[[MTLFunctionConstantValues alloc] init] autorelease];
      BOOL on = YES;
      float mtf = g->max_tessellation_factor;
      if (!Lh || !Ld) {
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline: missing library (hull %d domain %d)\n", !!Lh, !!Ld);
        return STATUS_SUCCESS;
      }
      fsi = [[Ls newFunctionWithName:Ls.functionNames.firstObject] autorelease];
      [vc setConstantValue:&on type:MTLDataTypeBool withName:@"tessellationEnabled"];
      e = nil;
      fo = [[Lv newFunctionWithName:[NSString stringWithFormat:@"%s.dxil_irconverter_object_shader", g->vertex_function]
                     constantValues:vc error:&e] autorelease];
      if (!fo)
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline: object function '%s.dxil_irconverter_object_shader': %s\n",
                g->vertex_function, e ? [[e localizedDescription] UTF8String] : "?");
      [hc setConstantValue:&vsz type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
      [hc setConstantValue:&mtf type:MTLDataTypeFloat withName:@"max_tessellation_factor_fc"];
      e = nil;
      th = [[Lh newFunctionWithName:@"irconverter_hull_shader" constantValues:hc error:&e] autorelease];
      if (!th)
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline: hull function: %s\n", e ? [[e localizedDescription] UTF8String] : "?");
      e = nil;
      tt = [[Lh newFunctionWithName:@"irconverter_tessellator" constantValues:hc error:&e] autorelease];
      if (!tt)
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline: tessellator function: %s\n", e ? [[e localizedDescription] UTF8String] : "?");
      td = [[Ld newFunctionWithName:@"irconverter_dxil_domain_shader"] autorelease];
      tm = [[Ld newFunctionWithName:[NSString stringWithUTF8String:g->geometry_function]] autorelease];
      if (g->fragment_function[0])
        ff = [[Lf newFunctionWithName:[NSString stringWithUTF8String:g->fragment_function]] autorelease];
      if (!fsi || !fo || !th || !tt || !td || !tm || (g->fragment_function[0] && !ff)) {
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline REFUSED: stage-in %d object %d hull %d tessellator %d domain %d "
                        "mesh '%s' %d fragment %d\n", !!fsi, !!fo, !!th, !!tt, !!td, g->geometry_function, !!tm, !!ff);
        return STATUS_SUCCESS;
      }
      d.objectFunction = fo;
      d.meshFunction = tm;
      d.fragmentFunction = ff;
      if (!madeira_null_fs_fix((id<MTLDevice>)params->device, d, "DXIL tessellation"))   /* madeira-bcd */
        return STATUS_SUCCESS;
      {
        MTLLinkedFunctions *ol = [MTLLinkedFunctions linkedFunctions], *ml = [MTLLinkedFunctions linkedFunctions];
        ol.functions = @[ fsi, th ];
        ml.functions = @[ tt, td ];
        d.objectLinkedFunctions = ol;
        d.meshLinkedFunctions = ml;
      }
      e = nil;
      params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithMeshDescriptor:d
                                                                                                      options:MTLPipelineOptionNone
                                                                                                   reflection:nil
                                                                                                        error:&e];
      if (!params->ret_pso)
        fprintf(stderr, "[winemetal] DXIL tessellation pipeline: %s\n", e ? [[e localizedDescription] UTF8String] : "?");
      else {
        static unsigned said;
        if (said++ < 4)
          fprintf(stderr, "[winemetal] DXIL tessellation pipeline OK: vs '%s' mesh '%s' ps '%s', vertex %u B, max factor %.1f\n",
                  g->vertex_function, g->geometry_function, g->fragment_function, g->gs_vertex_size_bytes, (double)mtf);
      }
      return STATUS_SUCCESS;
    }

    cv = [[[MTLFunctionConstantValues alloc] init] autorelease];
    fsi = [[Ls newFunctionWithName:Ls.functionNames.firstObject] autorelease];
    [cv setConstantValue:&tess type:MTLDataTypeBool withName:@"tessellationEnabled"];
    fo = [[Lv newFunctionWithName:[NSString stringWithFormat:@"%s.dxil_irconverter_object_shader", g->vertex_function]
                   constantValues:cv error:&e] autorelease];
    if (!fo)
      fprintf(stderr, "[winemetal] ml1138 geometry pipeline: object function '%s.dxil_irconverter_object_shader': %s\n",
              g->vertex_function, e ? [[e localizedDescription] UTF8String] : "?");
    [cv setConstantValue:&vsz type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
    e = nil;
    fm = [[Lg newFunctionWithName:[NSString stringWithUTF8String:g->geometry_function] constantValues:cv error:&e] autorelease];
    if (!fm)
      fprintf(stderr, "[winemetal] ml1138 geometry pipeline: mesh function '%s': %s\n", g->geometry_function,
              e ? [[e localizedDescription] UTF8String] : "?");
    if (g->fragment_function[0])
      ff = [[Lf newFunctionWithName:[NSString stringWithUTF8String:g->fragment_function]] autorelease];
    if (!fsi || !fo || !fm || (g->fragment_function[0] && !ff)) {
      fprintf(stderr, "[winemetal] ml1138 geometry pipeline REFUSED: stage-in %d object %d mesh %d fragment %d\n",
              !!fsi, !!fo, !!fm, !!ff);
      return STATUS_SUCCESS;
    }
    d.objectFunction = fo;
    d.meshFunction = fm;
    d.fragmentFunction = ff;
    if (!madeira_null_fs_fix((id<MTLDevice>)params->device, d, "geometry-emulation"))   /* madeira-bcd */
      return STATUS_SUCCESS;
    {
      MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
      lf.functions = @[ fsi ];
      d.objectLinkedFunctions = lf;
    }
    e = nil;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithMeshDescriptor:d
                                                                                                    options:MTLPipelineOptionNone
                                                                                                 reflection:nil
                                                                                                      error:&e];
    if (!params->ret_pso)
      fprintf(stderr, "[winemetal] ml1138 geometry pipeline: %s\n", e ? [[e localizedDescription] UTF8String] : "?");
    else {
      static unsigned said;
      if (said++ < 4)
        fprintf(stderr, "[winemetal] ml1138 local geometry pipeline OK: vs '%s' gs '%s' ps '%s', vertex %u B\n",
                g->vertex_function, g->geometry_function, g->fragment_function, g->gs_vertex_size_bytes);
    }
  }
  return STATUS_SUCCESS;
}

#include "wmt_remote_guard.h"

const void *__wine_unix_call_funcs[] = {
    &_NSObject_retain,
    &_NSObject_release,
    &_NSArray_object,
    &_NSArray_count,
    &_MTLCopyAllDevices,
    &_MTLDevice_recommendedMaxWorkingSetSize,
    &_MTLDevice_currentAllocatedSize,
    &_MTLDevice_name,
    &_NSString_getCString,
    &_MTLDevice_newCommandQueue,
    &_NSAutoreleasePool_alloc_init,
    &_MTLCommandQueue_commandBuffer,
    &_MTLCommandBuffer_commit,
    &_MTLCommandBuffer_waitUntilCompleted,
    &_MTLCommandBuffer_status,
    &_MTLDevice_newSharedEvent,
    &_MTLSharedEvent_signaledValue,
    &_MTLCommandBuffer_encodeSignalEvent,
    &_MTLDevice_newBuffer,
    &_MTLDevice_newSamplerState,
    &_MTLDevice_newDepthStencilState,
    &_MTLDevice_newTexture,
    &_MTLBuffer_newTexture,
    &_MTLTexture_newTextureView,
    &_MTLDevice_minimumLinearTextureAlignmentForPixelFormat,
    &_MTLDevice_newLibrary,
    &_MTLLibrary_newFunction,
    &_NSString_lengthOfBytesUsingEncoding,
    &_rmg_NSObject_description,
    &_MTLDevice_newComputePipelineState,
    &_MTLCommandBuffer_blitCommandEncoder,
    &_MTLCommandBuffer_computeCommandEncoder,
    &_MTLCommandBuffer_renderCommandEncoder,
    &_MTLCommandEncoder_endEncoding,
    &_MTLDevice_newRenderPipelineState,
    &_MTLDevice_newMeshRenderPipelineState,
    &_MTLBlitCommandEncoder_encodeCommands,
    &_MTLComputeCommandEncoder_encodeCommands,
    &_MTLRenderCommandEncoder_encodeCommands,
    &_rmg_MTLTexture_pixelFormat,
    &_MTLTexture_width,
    &_MTLTexture_height,
    &_rmg_MTLTexture_depth,
    &_rmg_MTLTexture_arrayLength,
    &_MTLTexture_mipmapLevelCount,
    &_MTLTexture_replaceRegion,
    &_rmg_MTLBuffer_didModifyRange,
    &_MTLCommandBuffer_presentDrawable,
    &_rmg_MTLCommandBuffer_presentDrawableAfterMinimumDuration,
    &_MTLDevice_supportsFamily,
    &_MTLDevice_supportsBCTextureCompression,
    &_MTLDevice_supportsTextureSampleCount,
    &_MTLDevice_hasUnifiedMemory,
    &_rmg_MTLCaptureManager_sharedCaptureManager,
    &_rmg_MTLCaptureManager_startCapture,
    &_rmg_MTLCaptureManager_stopCapture,
    &_rmg_MTLDevice_newTemporalScaler,
    &_rmg_MTLDevice_newSpatialScaler,
    &_rmg_MTLCommandBuffer_encodeTemporalScale,
    &_rmg_MTLCommandBuffer_encodeSpatialScale,
    &_NSString_string,
    &_NSString_alloc_init,
    &_DeveloperHUDProperties_instance,
    &_DeveloperHUDProperties_addLabel,
    &_DeveloperHUDProperties_updateLabel,
    &_DeveloperHUDProperties_remove,
    &_MetalDrawable_texture,
    &_MetalLayer_nextDrawable,
    &_rmg_MTLDevice_supportsFXSpatialScaler,
    &_rmg_MTLDevice_supportsFXTemporalScaler,
    &_MetalLayer_setProps,
    &_MetalLayer_getProps,
    &_CreateMetalViewFromHWND,
    &_ReleaseMetalView,
    &thunk_SM50Initialize,
    &thunk_SM50Destroy,
    &thunk_SM50Compile,
    &thunk_SM50GetCompiledBitcode,
    &thunk_SM50DestroyBitcode,
    &thunk_SM50GetErrorMessage,
    &thunk_SM50FreeError,
    &thunk_SM50CompileGeometryPipelineVertex,
    &thunk_SM50CompileGeometryPipelineGeometry,
    NULL,
    &thunk_SM50CompileTessellationPipelineHull,
    &thunk_SM50CompileTessellationPipelineDomain,
    &_MTLCommandEncoder_setLabel,
    &_MTLDevice_setShouldMaximizeConcurrentCompilation,
    &thunk_SM50GetArgumentsInfo,
    &_rmg_MTLCommandBuffer_error,
    &_rmg_MTLCommandBuffer_logs,
    &_rmg_MTLLogContainer_enumerate,
    &_rmg_CGColorSpace_checkColorSpaceSupported,
    &_rmg_MetalLayer_setColorSpace,
    &_WMTGetPrimaryDisplayId,
    &_rmg_WMTGetSecondaryDisplayId,
    &_WMTGetDisplayDescription,
    &_MetalLayer_getEDRValue,
    &_MTLLibrary_newFunctionWithConstants,
    &_rmg_WMTQueryDisplaySetting,
    &_rmg_WMTUpdateDisplaySetting,
    &_WMTQueryDisplaySettingForLayer,
    &_MTLCommandBuffer_encodeWaitForEvent,
    &_rmg_MTLSharedEvent_signalValue,
    &_rmg_MTLSharedEvent_setWin32EventAtValue,
    &_rmg_MTLDevice_newFence,
    &_rmg_MTLDevice_newEvent,
    &_MTLBuffer_updateContents,
    &_SharedEventListener_create,
    &_SharedEventListener_start,
    &_SharedEventListener_destroy,
    &_WMTGetOSVersion,
    &_rmg_MTLDevice_newBinaryArchive,
    &_rmg_MTLBinaryArchive_serialize,
    &_DispatchData_alloc_init,
    &_CacheReader_alloc_init,
    &_CacheReader_get,
    &_CacheWriter_alloc_init,
    &_CacheWriter_set,
    &_WMTSetMetalShaderCachePath,
    &_MTLDevice_newSharedTexture,
    &_rmg_WMTBootstrapRegister,
    &_rmg_WMTBootstrapLookUp,
    &_rmg_MTLSharedEvent_createMachPort,
    &_rmg_MTLDevice_newSharedEventWithMachPort,
    &_MTLDevice_registryID,
    &_rmg_MTLSharedEvent_waitUntilSignaledValue,
    /* madeira-d3d12 runtime DXIL conversion. APPENDED, never inserted: the slot
     * number is the ABI, so an insertion would silently send every later call
     * to the wrong function.
     *
     * Deliberately not remote-guarded. It is a pure byte transform that never
     * dereferences a Metal handle, so it is safe on the guest even when
     * rendering is remote. What must follow the rendering backend is the
     * TARGET, and that is chosen by the caller and passed in. */
    &_madeira_ir_convert,
    &_MTLDevice_newRenderPipelineStateVD,
    &_MTLDevice_newResidencySet,
    &_MTLResidencySet_addAllocation,
    &_MTLResidencySet_commit,
    &_MTLCommandQueue_addResidencySet,
    &_MTLDevice_newGeometryEmulationPipelineState,
    &_rmg_MTLResidencySet_removeAllocation,
    &_rmg_MTLDevice_heapTextureSizeAndAlign,
    &_rmg_MTLDevice_newPlacementHeap,
    &_rmg_MTLHeap_newTextureAtOffset,
    &_madeira_ctl,   /* ml1098 */
    /* 127-138 are madeira-d3d12 (above); 139-140 are the placement-heap buffers; 141-144 stay NULL;
     * 145-149 are the DXSO (D3D9 shader) compiler; 150 is the unix-call benchmark nop.
     * The slot number is the ABI: never insert, never reuse. */
    &_MTLDevice_heapBufferSizeAndAlign,   /* ml1145: 139 */
    &_MTLHeap_newBufferAtOffset,          /* ml1145: 140 */
    NULL, /* 141 */
    NULL, /* 142 */
    NULL, /* 143 */
    NULL, /* 144 */
    &thunk_DXSOInitialize,              /* 145 */
    &thunk_DXSODestroy,
    &thunk_DXSOCompile,
    &thunk_DXSOGetCompiledBitcode,
    &thunk_DXSODestroyBitcode,          /* 149 */
    /* MADEIRA (WOW64_DESIGN.md section 8.4, measurement 2): appended at the
     * END of both tables, which is the only place a slot may be added --
     * rules 3 and 4 of section 7.4. 150 in both. */
    &_d3d9_nop,                         /* 150 */
};

#ifndef DXMT_NATIVE
const void *__wine_unix_call_wow64_funcs[] = {
    &_NSObject_retain,
    &_NSObject_release,
    &_NSArray_object,
    &_NSArray_count,
    &_MTLCopyAllDevices,
    &_MTLDevice_recommendedMaxWorkingSetSize,
    &_MTLDevice_currentAllocatedSize,
    &_MTLDevice_name,
    &_NSString_getCString32,
    &_MTLDevice_newCommandQueue,
    &_NSAutoreleasePool_alloc_init,
    &_MTLCommandQueue_commandBuffer,
    &_MTLCommandBuffer_commit,
    &_MTLCommandBuffer_waitUntilCompleted,
    &_MTLCommandBuffer_status,
    &_MTLDevice_newSharedEvent,
    &_MTLSharedEvent_signaledValue,
    &_MTLCommandBuffer_encodeSignalEvent,
    &_MTLDevice_newBuffer32,
    &_MTLDevice_newSamplerState32,
    &_MTLDevice_newDepthStencilState32,
    &_MTLDevice_newTexture32,
    &_MTLBuffer_newTexture32,
    &_MTLTexture_newTextureView,
    &_MTLDevice_minimumLinearTextureAlignmentForPixelFormat,
    &_MTLDevice_newLibrary,
    &_MTLLibrary_newFunction32,
    &_NSString_lengthOfBytesUsingEncoding,
    &_rmg_NSObject_description,
    &_MTLDevice_newComputePipelineState32,
    &_MTLCommandBuffer_blitCommandEncoder,
    &_MTLCommandBuffer_computeCommandEncoder,
    &_MTLCommandBuffer_renderCommandEncoder32,
    &_MTLCommandEncoder_endEncoding,
    &_MTLDevice_newRenderPipelineState32,
    &_MTLDevice_newMeshRenderPipelineState32,
    &_MTLBlitCommandEncoder_encodeCommands32,
    &_MTLComputeCommandEncoder_encodeCommands32,
    &_MTLRenderCommandEncoder_encodeCommands32,
    &_rmg_MTLTexture_pixelFormat,
    &_MTLTexture_width,
    &_MTLTexture_height,
    &_rmg_MTLTexture_depth,
    &_rmg_MTLTexture_arrayLength,
    &_MTLTexture_mipmapLevelCount,
    &_MTLTexture_replaceRegion32,
    &_rmg_MTLBuffer_didModifyRange,
    &_MTLCommandBuffer_presentDrawable,
    &_rmg_MTLCommandBuffer_presentDrawableAfterMinimumDuration,
    &_MTLDevice_supportsFamily,
    &_MTLDevice_supportsBCTextureCompression,
    &_MTLDevice_supportsTextureSampleCount,
    &_MTLDevice_hasUnifiedMemory,
    &_rmg_MTLCaptureManager_sharedCaptureManager,
    &_rmg_MTLCaptureManager_startCapture32,
    &_rmg_MTLCaptureManager_stopCapture,
    &_rmg_MTLDevice_newTemporalScaler32,
    &_rmg_MTLDevice_newSpatialScaler32,
    &_rmg_MTLCommandBuffer_encodeTemporalScale32,
    &_rmg_MTLCommandBuffer_encodeSpatialScale,
    &_NSString_string32,
    &_NSString_alloc_init32,
    &_DeveloperHUDProperties_instance,
    &_DeveloperHUDProperties_addLabel,
    &_DeveloperHUDProperties_updateLabel,
    &_DeveloperHUDProperties_remove,
    &_MetalDrawable_texture,
    &_MetalLayer_nextDrawable,
    &_rmg_MTLDevice_supportsFXSpatialScaler,
    &_rmg_MTLDevice_supportsFXTemporalScaler,
    &_MetalLayer_setProps32,
    &_MetalLayer_getProps32,
    &_CreateMetalViewFromHWND,
    &_ReleaseMetalView,
    &thunk32_SM50Initialize,
    &thunk_SM50Destroy,
    &thunk32_SM50Compile,
    &thunk32_SM50GetCompiledBitcode,
    &thunk_SM50DestroyBitcode,
    &thunk32_SM50GetErrorMessage,
    &thunk_SM50FreeError,
    &thunk32_SM50CompileGeometryPipelineVertex,
    &thunk32_SM50CompileGeometryPipelineGeometry,
    NULL,
    &thunk32_SM50CompileTessellationPipelineHull,
    &thunk32_SM50CompileTessellationPipelineDomain,
    &_MTLCommandEncoder_setLabel,
    &_MTLDevice_setShouldMaximizeConcurrentCompilation,
    &thunk32_SM50GetArgumentsInfo,
    &_rmg_MTLCommandBuffer_error,
    &_rmg_MTLCommandBuffer_logs,
    &_rmg_MTLLogContainer_enumerate32,
    &_rmg_CGColorSpace_checkColorSpaceSupported,
    &_rmg_MetalLayer_setColorSpace,
    &_WMTGetPrimaryDisplayId,
    &_rmg_WMTGetSecondaryDisplayId,
    &_WMTGetDisplayDescription32,
    &_MetalLayer_getEDRValue32,
    &_MTLLibrary_newFunctionWithConstants32,
    &_rmg_WMTQueryDisplaySetting32,
    &_rmg_WMTUpdateDisplaySetting32,
    &_WMTQueryDisplaySettingForLayer32,
    &_MTLCommandBuffer_encodeWaitForEvent,
    &_rmg_MTLSharedEvent_signalValue,
    &_rmg_MTLSharedEvent_setWin32EventAtValue,
    &_rmg_MTLDevice_newFence,
    &_rmg_MTLDevice_newEvent,
    &_MTLBuffer_updateContents32,
    &_SharedEventListener_create,
    &_SharedEventListener_start,
    &_SharedEventListener_destroy,
    &_WMTGetOSVersion,
    &_rmg_MTLDevice_newBinaryArchive,
    &_rmg_MTLBinaryArchive_serialize,
    &_DispatchData_alloc_init32,
    &_CacheReader_alloc_init32,
    &_CacheReader_get32,
    &_CacheWriter_alloc_init32,
    &_CacheWriter_set32,
    &_WMTSetMetalShaderCachePath32,
    &_MTLDevice_newSharedTexture32,
    &_rmg_WMTBootstrapRegister,
    &_rmg_WMTBootstrapLookUp,
    &_rmg_MTLSharedEvent_createMachPort,
    &_rmg_MTLDevice_newSharedEventWithMachPort,
    &_MTLDevice_registryID,
    &_rmg_MTLSharedEvent_waitUntilSignaledValue,
    &_madeira_ir_convert_wow64,
    &_MTLDevice_newRenderPipelineStateVD_wow64,
    &_MTLDevice_newResidencySet_wow64,
    &_MTLResidencySet_addAllocation_wow64,
    &_MTLResidencySet_commit_wow64,
    &_MTLCommandQueue_addResidencySet_wow64,
    &_MTLDevice_newGeometryEmulationPipelineState_wow64,
    &_MTLResidencySet_removeAllocation_wow64,
    &_MTLDevice_heapTextureSizeAndAlign_wow64,
    &_MTLDevice_newPlacementHeap_wow64,
    &_MTLHeap_newTextureAtOffset_wow64,
    &_madeira_ctl_wow64,
    /* 127-138 are madeira-d3d12 (above); 139-140 are the placement-heap buffers; 141-144 stay NULL;
     * 145-149 are the DXSO (D3D9 shader) compiler; 150 is the unix-call benchmark nop.
     * The slot number is the ABI: never insert, never reuse. */
    &_MTLDevice_heapBufferSizeAndAlign_wow64,   /* 139 */
    &_MTLHeap_newBufferAtOffset_wow64,   /* 140 */
    NULL, /* 141 */
    NULL, /* 142 */
    NULL, /* 143 */
    NULL, /* 144 */
    &thunk32_DXSOInitialize,            /* 145 */
    &thunk_DXSODestroy,                 /* handle only, no conversion needed */
    &thunk32_DXSOCompile,
    &thunk32_DXSOGetCompiledBitcode,
    &thunk_DXSODestroyBitcode,          /* handle only */
    /* 150: no `_d3d9_nop32`.  The block is two uint64_t with no embedded
     * pointer, so there is nothing for a 32-bit variant to convert and
     * sharing the 64-bit handler is correct, not a gap (section 7.11 says the
     * same about slots 47, 66, 67 and 72). */
    &_d3d9_nop,                         /* 150 */
};
#endif
