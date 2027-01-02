/* main.c -- ZOOKEEPER DX Switch wrapper entry point.
 *
 * Unity 2022.3 / IL2CPP. Loads libmain + libunity + libil2cpp, then drives the
 * lifecycle the Java UnityPlayer normally runs (initJni -> recreate GFX state ->
 * render loop), calling the native entry points recovered from libunity.so's
 * JNI_OnLoad (see unity_entrypoints.h). The engine owns its own EGL/GLES3 context
 * created from android_native_window(); SDL is audio/HID only.
 *
 * Heap + syscall scaffolding adapted from cr3_nx's main.c (MIT).
 */

#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <fcntl.h>  /* #329: open() for the base.apk verification read */
#include <switch.h>
#include <SDL2/SDL.h>

#include "config.h"
#include "asset_pack.h"
#include "nx_patch_os.h"      /* Deus Ex Go: derived libunity patch + phase flags */
#include "unity_sendmessage.h"  /* Java->Unity callback channel */
#include "nx_nre_trace.h"       /* managed stack trace on NullReferenceException */
#include "nx_fonts.h"           /* console shared fonts -> /system/fonts */
#include <dirent.h>
#include <strings.h>  /* strncasecmp */
#include "util.h"
#include "error.h"
#include "so_util.h"
/* Unity 6 Choreographer patch (unity6_choreo.c). */
int unity6_patch_choreographer(so_module *unity);
#include "imports.h"
#include "jni_fake.h"
#include "android_native_unity.h"
#include "opensles.h"
#include "unity_entrypoints.h"
#include "diag.h"
#include "os_video.h"
#include "vsync_fake.h"  /* Unity 6 vsync counter thread */

#define LIB_MAIN   "libmain.so"
#define LIB_UNITY  "libunity.so"
#define LIB_IL2CPP "libil2cpp.so"
/* The reference port carried LIB_FB_* names for the Firebase native libs it had
 * to intercept. The Room Three has no Firebase -- there are no Firebase class
 * literals in its global-metadata.dat and no FirebaseCpp P/Invokes -- so those
 * are gone. libmain / libunity / libil2cpp are the only three modules loaded. */

void unity_environment_init(const char *data_root);   /* unity_glue.c */
int  nx_join_asset_splits(void);                      /* asset_splits.c */

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

/* Build #100: Unity allocator fallback. Set at boot to the original allocator
 * address (libunity.so+0x122bbac); the wrapper below is BL-patched in place
 * of the call at +0xf9eac4. */
uintptr_t unity_alloc_orig_addr = 0;
void *unity_alloc_fallback(size_t size, int cat, size_t align, int tag) {
  typedef void *(*alloc_fn)(size_t, int, size_t, int);
  void *p = ((alloc_fn)unity_alloc_orig_addr)(size, cat, align, tag);
  if (!p) {
    debugPrintf("[alloc] FALLBACK: Unity alloc(%zu, cat=%d, align=%zu, tag=%d) -> null, malloc fallback\n",
                size, cat, align, tag);
    p = malloc(size ? size : 1);
  }
  return p;
}

/* mmap arena. In overcommit mode (g_overcommit) this is a big *virtual* window in
 * the alias region: Unity's PROT_NONE pool reservations cost only address space
 * and physical pages are committed on demand via svcMapPhysicalMemory. In the
 * fallback path it's a fully heap-backed 256MB-aligned slab (the Switch has no
 * native overcommit). Consumed by mmap_fake/munmap_fake (libc_shim.c). */
extern void *__real_memalign(size_t align, size_t size); /* bypass the GPU-arena wrapper */
void  *g_mmap_arena_base = NULL;
size_t g_mmap_arena_size = 0;
int    g_overcommit      = 0;          /* 1 = alias-region on-demand commit */
u64    g_alias_base = 0, g_alias_size = 0;
/* captured in __libnx_initheap for logging from main() (log file isn't open yet) */
unsigned g_oc_heap_mb = 0, g_oc_freed_mb = 0;
/* graphics-reserve outcome, captured in __libnx_initheap, logged from main() */
unsigned g_gfx_free_mb = 0, g_gfx_heap_mb = 0;
/* #260: set to 1 when the game enters the render loop (below, right after
 * the "[boot] resumed + focus=true" print). imports.c gates the vsync
 * counter bind on this so a hot condvar during BOOT can never bind the
 * wrong mutex. Non-static so imports.c can read it (extern). */
__attribute__((used)) unsigned g_in_render_loop = 0;
int g_gfx_override = 0, g_gfx_base_moved = 0;
/* granular setup diagnostics so a failed gate tells us WHICH step bailed */
int      g_oc_hint_map = 0, g_oc_hint_unmap = 0;
unsigned g_oc_alias_mb = 0;
void    *g_oc_win = NULL;
int      g_oc_probe_tried = 0, g_oc_shrink_tried = 0;
/* stack-region overcommit arena armer (libc_shim.c) */
extern int oc_arena_init(void *window, size_t window_bytes, void *pool, size_t pool_bytes);
/* mesa refcount guard armer (gpu_arena.c, build #173) */
extern void ref173_arm(void);
/* slab free-list guard armer (gpu_arena.c, build #175) */
extern void walk175_arm(void);
extern void free178_arm(void);
extern void mutex179_arm(void);
extern void lock272_arm(void);
extern void lock274_arm(void);
extern void lock292_arm(void);
extern void lock280_arm(void);
extern void mutex180_arm(void);
extern void signal181_arm(void);
extern void dispatch182_arm(void);
extern void worker183_arm(void);
extern void coremask184_arm(void);
extern void synth349_prepare(void);   /* #349: constant /proc + /sys nodes as real files */
extern void createthread185_arm(void);
extern void tag299_capture_main(void);   /* #300: main thread's real handle */
extern void tag299_fix_main(void);
extern void tls213_arm(void);
extern void entry195_arm(void);
extern void work217_arm(void);
extern void bypass186_arm(void);
extern void waiter188_arm(void);
extern unsigned waiter188_unlock_n; /* #248: waiter unlock-bl count (gpu_arena.c) */
extern unsigned start251_n; /* #251: svc #9 stub hook firing count (gpu_arena.c) */
extern unsigned worker183_n; /* #259: worker entry stage count (gpu_arena.c, print-free) */
extern unsigned waiter220_n; /* #261: lockspin retry-loop firing count (gpu_arena.c, print-free) */
extern uintptr_t waiter220_last_mtx; /* #261: last spun-on mutex (gpu_arena.c) */
extern unsigned waiter220_last_tid; /* #261: last spinning tid (gpu_arena.c) */
extern unsigned lock274_fires_id; /* #275: lock274 id-match self-check fires (gpu_arena.c) */
extern unsigned lock274_fires_tp; /* #275: lock274 tp-match self-check fires (gpu_arena.c) */
extern unsigned unlock277_fires_tp; /* #277: unlock277 tp-clear fires (gpu_arena.c) */
extern uint64_t lock274_lr_table[16]; /* #279: sampled-LR table, 8 slots x (lr, count) (gpu_arena.c) */
extern unsigned lock280_null_n; /* #280: NULL-mutex guard fires (gpu_arena.c) */
extern void waiter219_arm(void);
extern void waiter220_arm(void);
extern void waiter221_arm(void);
extern void start251_arm(void);
extern void unlock231_arm(void);
extern void unlock235_arm(void);
extern void unlock277_arm(void);
extern void post237_arm(void);
extern void chain190_arm(void);
extern void spin191_arm(void);
extern void table192_arm(void);
unsigned g_oc_probe_rc = 0, g_oc_shrink_rc = 0;
unsigned long g_oc_win_addr = 0;
u64      g_oc_sysres = 0;   /* system resource size (0 => svcMapPhysicalMemory unusable) */

so_module main_mod, unity_mod, il2cpp_mod;

/* defined in libc_shim.c; consumed by the GC stop-the-world bridge there */
extern uintptr_t g_il2cpp_base;

/* Replacement icall for UnityEngine.Application::get_internetReachability.
 * Returns NetworkReachability.NotReachable (0). See the frame-0 install site
 * for why (unblocks FirebaseManager.IsGetMessage / the boot coroutine). The
 * il2cpp icall ABI for this static getter is "int32_t func(MethodInfo*)"; we
 * ignore the hidden arg and just report no network. */
/* Screen/Display size for the managed accessors -- see OS_SCREEN_HOOK_LIST. */
__attribute__((unused)) static int32_t nx_screen_width(void)  { return (int32_t)(screen_width  > 0 ? screen_width  : 1280); }
__attribute__((unused)) static int32_t nx_screen_height(void) { return (int32_t)(screen_height > 0 ? screen_height : 720); }

__attribute__((unused)) static int32_t nx_internet_reachability(void) { return 0; }  /* NetworkReachability.NotReachable -- installed via OS_TIME_HOOK_LIST */

/* Replacement for Common.FirebaseManager.IsGetMessage (instance method, returns
 * bool). The FirebaseLoading boot state spins on this; force it complete and log
 * once so the run tells us whether state 5 is even reached. */
__attribute__((unused)) static int32_t nx_is_get_message(void) {
  static int once = 0;
  if (!once) { once = 1; debugPrintf("[hook] FirebaseManager.IsGetMessage reached -> forced 1\n"); }
  return 1;
}

/* Unity's native time base is frozen in our environment (it never advances the
 * engine clock -- likely it expects Android Choreographer frame timestamps we
 * don't deliver). Every managed Time.* accessor therefore reads a frozen value:
 * deltaTime==0, time/realtimeSinceStartup constant. That freezes all time-based
 * game logic -- DOTween (the boot logo fade), WaitForSeconds, etc. -- which is
 * what holds the black screen (the fade never completes, so boot never starts).
 * Work around it by driving our own monotonic frame clock and redirecting the
 * managed Time accessors to it. nx_time_tick() runs once per render-loop frame. */
static volatile float  g_unity_dt   = 1.0f / 60.0f;
static volatile double g_unity_time = 0.0;
static volatile uint32_t g_frame_count = 0;   /* Time.frameCount source */
static uint64_t g_time_prev_ns  = 0;
static uint64_t g_time_start_ns = 0;
static uint64_t nx_now_ns(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void nx_time_tick(void) {
  uint64_t now = nx_now_ns();
  g_frame_count++;                    /* advance Time.frameCount once per frame */
  if (!g_time_start_ns) g_time_start_ns = now;
  if (g_time_prev_ns) {
    double dt = (double)(now - g_time_prev_ns) / 1e9;
    if (dt < 0) dt = 0;
    if (dt > 0.1) dt = 0.1;            /* clamp, mirrors Unity maximumDeltaTime */
    g_unity_dt = (float)dt;
    g_unity_time += dt;
  }
  g_time_prev_ns = now;
}
__attribute__((unused)) static float nx_delta_time(void) { return g_unity_dt; }
__attribute__((unused)) static float nx_time_f(void)     { return (float)g_unity_time; }
__attribute__((unused)) static int   nx_frame_count(void){ return (int)g_frame_count; }
uint32_t     port_frame_count(void){ return g_frame_count; } /* audio pump warmup gate */
__attribute__((unused)) static float nx_realtime_since_startup(void) {
  uint64_t now = nx_now_ns();
  if (!g_time_start_ns) g_time_start_ns = now;
  return (float)((double)(now - g_time_start_ns) / 1e9);
}

/* fbstub42: TimeManager::Update entry hook. The Switch port's player loop drives
 * Update with a frozen vsync timestamp as newTime, so deltaTime collapses to the
 * 1e-5 floor and every native time reader (the PreloadManager included) starves,
 * which is what wedges async scene loading (the resident-scene black screen). We
 * redirect Update's entry (libunity 0x4a171c) here, replay its tiny prologue
 * (frameCount++, aux counter++, pause check), then re-enter its body (0x4a1740 --
 * frameless, re-reads everything from x0) with a wall-clock newTime, so Update
 * derives all deltaTime variants and m_Time correctly. All offsets are DERIVED
 * FOR THIS BUILD -- see nx_patch_os.h for the signature evidence. */
static void   (*g_unity_update_body)(void *, double) = NULL; /* OS_OFF_TIMEMGR_UPDATE_BODY */
static void     *g_tm = NULL;                       /* captured TimeManager instance */
static void   *(*g_get_time_manager)(void) = NULL;  /* OS_OFF_GET_TIME_MANAGER (subsystem 7) */
static uint64_t  g_clk_base_ns = 0;
static volatile uint64_t g_last_main_tick_ns = 0;
static Mutex     g_clock_lock;                       /* main-hook vs clock-thread */
static Thread    g_clock_thr;
#define CLOCK_STALL_NS 100000000ULL                  /* 100ms main silence => stalled */
/* Re-run Update's body with a wall-clock newTime so deltaTime/m_Time advance even
 * while UnityMain is parked in a synchronous scene-load (the frame-0 async hang). */
static void nx_clock_tick(void *tm) {
  uint64_t now = nx_now_ns();
  if (!g_clk_base_ns) g_clk_base_ns = now;
  double wall    = (double)(now - g_clk_base_ns) / 1e9;
  double sref    = *(volatile double *)((char *)tm + 0xe8);   /* m_StartupRef */
  double newTime = sref + wall;
  if (g_unity_update_body) g_unity_update_body(tm, newTime);
}
static void nx_time_update_hook(void *tm) {
  g_tm = tm;
  { static int once = 0; if (!once) { once = 1; debugPrintf("[time] Update hook first fire (tm=%p)\n", tm); } }
  g_last_main_tick_ns = nx_now_ns();                          /* main thread is live */
  *(volatile uint64_t *)((char *)tm + 0xc8) += 1;            /* frameCount++ (prologue) */
  *(volatile uint32_t *)((char *)tm + 0xd0) += 1;            /* aux counter++           */
  if (*(volatile uint8_t *)((char *)tm + 0xf8) != 0) return; /* paused -> early return  */
  mutexLock(&g_clock_lock);
  nx_clock_tick(tm);
  mutexUnlock(&g_clock_lock);
}
static void nx_clock_thread(void *arg) {
  (void)arg;
  static uint8_t clk_tls[BIONIC_TLS_SIZE] __attribute__((aligned(16)));
  install_bionic_tls(clk_tls);
  while (!jni_quit_requested) {
    svcSleepThread(8000000ULL);                              /* ~8ms keep-alive */
    /* Fetch the TimeManager singleton directly -- the entry hook may never fire
     * during a boot-coroutine load (the player loop isn't ticking Update yet), so
     * g_tm can stay NULL. GetTimeManager() returns it once the subsystem exists;
     * until then it's NULL and we skip. */
    void *tm = g_get_time_manager ? g_get_time_manager() : g_tm;
    { static void *seen = NULL; if (tm && tm != seen) { seen = tm; debugPrintf("[time] clock thread got TimeManager=%p (driving native clock)\n", tm); } }
    if (tm && g_unity_update_body &&
        (nx_now_ns() - g_last_main_tick_ns) > CLOCK_STALL_NS &&
        mutexTryLock(&g_clock_lock)) {                       /* only while main is silent */
      nx_clock_tick(tm);
      { static unsigned _n = 0; if ((_n++ & 0x3f) == 0) debugPrintf("[time] clock thread driving Update (main stalled)\n"); }
      mutexUnlock(&g_clock_lock);
    }
  }
}
static void nx_install_time_fix(void) {
  uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
  /* Refuse to splice anything while the 67f2 offsets are undetermined: these
   * three writes are NOT verify-first, so a stale offset corrupts rather than
   * degrades. Fill OS_OFF_TIMEMGR_* in nx_patch_os.h to arm this. */
  if (!OS_OFF_TIMEMGR_UPDATE_ENTRY || !OS_OFF_TIMEMGR_UPDATE_BODY ||
      !OS_OFF_GET_TIME_MANAGER) {
    debugPrintf("[boot] time-fix SKIPPED: TimeManager offsets not derived for this "
                "libunity (see nx_patch_os.h)\n");
    return;
  }
  /* Verify-first. The entry splice is a raw 16-byte overwrite, so a stale offset
   * would corrupt rather than degrade; check both landmarks before touching
   * anything. Update's prologue opens `ldr x8,[x0,#0xc8]`, GetTimeManager opens
   * `mov w0,#7` (subsystem index). */
  {
    uint32_t w_upd = *(volatile uint32_t *)(ub + OS_OFF_TIMEMGR_UPDATE_ENTRY);
    uint32_t w_gtm = *(volatile uint32_t *)(ub + OS_OFF_GET_TIME_MANAGER);
    if (w_upd != OS_WORD_TIMEMGR_STOCK || w_gtm != OS_WORD_GETTIMEMGR_STOCK) {
      debugPrintf("[time] SKIP time-fix: Update@+0x%x=0x%08x (want 0x%08x), "
                  "GetTimeManager@+0x%x=0x%08x (want 0x%08x) -- libunity differs "
                  "from expected 67f2 (see PORTING sec 7)\n",
                  OS_OFF_TIMEMGR_UPDATE_ENTRY, w_upd, OS_WORD_TIMEMGR_STOCK,
                  OS_OFF_GET_TIME_MANAGER, w_gtm, OS_WORD_GETTIMEMGR_STOCK);
      return;
    }
  }
  g_unity_update_body = (void (*)(void *, double))(ub + OS_OFF_TIMEMGR_UPDATE_BODY);
  g_get_time_manager  = (void *(*)(void))(ub + OS_OFF_GET_TIME_MANAGER);
  uint32_t stub[4] = {
    0x58000050u,  /* ldr x16, #8 */
    0xd61f0200u,  /* br  x16     */
    (uint32_t)((uintptr_t)&nx_time_update_hook & 0xffffffffu),
    (uint32_t)((uintptr_t)&nx_time_update_hook >> 32),
  };
  so_patch_code((void *)(ub + OS_OFF_TIMEMGR_UPDATE_ENTRY), stub, sizeof stub);
  if (R_SUCCEEDED(threadCreate(&g_clock_thr, nx_clock_thread, NULL, NULL, 0x8000, 0x2C, -2)))
    threadStart(&g_clock_thr);
  debugPrintf("[boot] installed TimeManager::Update hook @libunity+0x%x "
              "+ clock thread (newTime <- startupRef + wallclock)\n",
              OS_OFF_TIMEMGR_UPDATE_ENTRY);
}

/* (The reference port carried an il2cpp "finish-flag" probe here that walked a
 * PvZ-specific boot state machine from a hardcoded il2cpp offset. That chain has
 * no counterpart in this game, so it has been removed rather than left as a
 * stale offset behind a disabled flag.) */


/* Measured for THIS build: libmain 0.05M + libunity 18.2M + libil2cpp 50.1M
 * = 71M mapped (1MB-aligned). 160M leaves headroom for relocated segments. */
#define SO_REGION_BYTES (160u * 1024 * 1024)

/* Reserve the virtual arena window at the TOP of the alias region (deep in the
 * 64GB region, where libnx never allocates) after verifying it is fully unmapped.
 * No physical backing yet -- pages are committed on demand. */
__attribute__((unused)) static void *overcommit_reserve_window(size_t size) {
  size = (size + MMAP_ARENA_ALIGN - 1) & ~(MMAP_ARENA_ALIGN - 1);
  if (!g_alias_base || g_alias_size < size + MMAP_ARENA_ALIGN) return NULL;
  u64 top = g_alias_base + g_alias_size;
  u64 win = (top - size) & ~(MMAP_ARENA_ALIGN - 1);
  u64 a = win;
  while (a < win + size) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) return NULL;
    if (mi.type != MemType_Unmapped) return NULL;   /* collision -> bail */
    a = mi.addr + mi.size;
  }
  return (void *)win;
}

/* virtmemFindStack refuses large windows even when the stack region has room, so
 * scan the region directly via svcQueryMemory for the largest 256MB-aligned
 * unmapped hole (and log the whole map for diagnosis). svcMapMemory only aliases
 * into the stack region, so the OC window must live here. */
/* Build #124: arm ALL usable stack holes as OC windows, not just the two
 * largest. Total free stack VA is ~constant across boots (~1917 MB in both
 * the #122 and #123 boots); only its fragmentation varies. Arming just the
 * top-2 holes made reserve capacity a lottery -- 1664 MB in the lucky #122
 * boot vs 1152 MB in #123, which then died OOM when Unity's ~2.1 GB of
 * PROT_NONE reservations spilled into the physical heap-backed fallback.
 * The OC arena (libc_shim.c) already holds OC_NWIN=6 windows. The largest
 * hole is the primary window (returned); every other hole is stashed here,
 * largest first. The runner-up is armed exactly as the old window 2 was;
 * further extras only when >=64 MB after 64 MB alignment AND arming them
 * still leaves >=48 MB of raw stack VA unreserved (thread-stack headroom). */
#define OC_EXTRA_MAX 5
static void  *g_oc_extra[OC_EXTRA_MAX];   /* extra stack holes (OC windows 2..6) */
static size_t g_oc_extra_sz[OC_EXTRA_MAX];
static int    g_oc_nextra = 0;
extern int oc_arena_add_window(void *window, size_t window_bytes);
static void *oc_find_stack_window(size_t want, size_t *out_size) {
  *out_size = 0;
  g_oc_nextra = 0;
  u64 sbase = 0, ssize = 0;
  svcGetInfo(&sbase, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&ssize, InfoType_StackRegionSize,    CUR_PROCESS_HANDLE, 0);
  if (!sbase || !ssize) return NULL;
  u64 end = sbase + ssize, a = sbase;
  u64 h_a[16], h_l[16]; int nh = 0;                  /* unmapped holes, raw */
  u64 free_total = 0;
  int holes = 0, mapped = 0;
  while (a < end) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
    u64 ms = mi.addr, me = mi.addr + mi.size;
    if (me <= a) break;                              /* no-progress guard */
    if (mi.type == MemType_Unmapped) {
      u64 hs = ms < sbase ? sbase : ms, he = me > end ? end : me;
      if (he > hs) {
        if (nh < 16) { h_a[nh] = hs; h_l[nh] = he - hs; nh++; }
        free_total += he - hs;
        if (holes < 8)
          debugPrintf("[oc] stack hole %d: %p .. %p (%u MB)\n",
                      holes++, (void *)hs, (void *)he, (unsigned)((he - hs) >> 20));
      }
    } else mapped++;
    a = me;
  }
  if (!nh) {
    debugPrintf("[oc] stack scan: base=%p size=%u MB, %d holes, %d mapped spans, largest=0 MB\n",
                (void *)sbase, (unsigned)(ssize >> 20), holes, mapped);
    return NULL;
  }
  /* sort holes by length, descending (insertion sort, nh is tiny) */
  for (int i = 1; i < nh; i++) {
    u64 ka = h_a[i], kl = h_l[i]; int j = i - 1;
    while (j >= 0 && h_l[j] < kl) { h_a[j + 1] = h_a[j]; h_l[j + 1] = h_l[j]; j--; }
    h_a[j + 1] = ka; h_l[j + 1] = kl;
  }
  u64 best_a = h_a[0], best_l = h_l[0];
  debugPrintf("[oc] stack scan: base=%p size=%u MB, %d holes, %d mapped spans, largest=%u MB\n",
              (void *)sbase, (unsigned)(ssize >> 20), holes, mapped, (unsigned)(best_l >> 20));
  u64 aligned = (best_a + (MMAP_ARENA_ALIGN - 1)) & ~(MMAP_ARENA_ALIGN - 1);
  if (aligned >= best_a + best_l) return NULL;
  u64 avail = ((best_a + best_l) - aligned) & ~(MMAP_ARENA_ALIGN - 1);
  if (!avail) return NULL;
  if (avail > want) avail = want;
  *out_size = avail;
  /* Raw stack VA still unreserved after the primary window takes its share
   * (alignment sliver + armed size) out of its hole. */
  u64 free_left = free_total - ((aligned - best_a) + avail);
  for (int i = 1; i < nh && g_oc_nextra < OC_EXTRA_MAX; i++) {
    u64 a2 = (h_a[i] + (MMAP_ARENA_ALIGN - 1)) & ~(MMAP_ARENA_ALIGN - 1);
    if (a2 >= h_a[i] + h_l[i]) continue;
    u64 v2 = ((h_a[i] + h_l[i]) - a2) & ~(MMAP_ARENA_ALIGN - 1);
    if (v2 > want) v2 = want;
    if (!v2) continue;
    u64 consume = (a2 - h_a[i]) + v2;                /* raw VA this window eats */
    if (g_oc_nextra > 0) {                           /* extras beyond window 2 are gated */
      if (v2 < (u64)64 * 1024 * 1024) continue;   /* Build #129: was 128 MB; a 64 MB window still delays spillover into the physical fallback */
      if (free_left < consume + (u64)48 * 1024 * 1024) continue;
    }
    g_oc_extra[g_oc_nextra] = (void *)a2;
    g_oc_extra_sz[g_oc_nextra] = v2;
    g_oc_nextra++;
    free_left -= consume;
  }
  return (void *)aligned;
}

/* Build #288: clip [hs,he) against one excluded VA region; returns 1 if any
 * of the span survives outside the region, 0 if it is fully inside it. */
static int oc288_clip(u64 *hs, u64 *he, u64 rb, u64 rs) {
  if (!rs) return 1;
  u64 re = rb + rs;
  if (*he <= rb || *hs >= re) return 1;          /* no overlap */
  if (*hs >= rb && *he <= re) return 0;          /* fully inside */
  if (*hs < rb) *he = rb; else *hs = re;         /* edge overlap: keep outside */
  return *he > *hs;
}

/* Build #288: full-VA probe for a NON-STACK OC window. The stack region is
 * maxed (all usable holes armed, #124) and the heap region already rejects
 * svcMapMemory aliasing ([heapprobe], rc=0xdc01, #286/#287 both modes; the
 * alias region is rejected the same way). This scans the whole user VA space
 * for the largest unmapped hole OUTSIDE the stack/heap/alias regions (i.e.
 * code/ASLR gaps), tests a 1-page svcMapMemory alias there (same sentinel
 * pattern as [heapprobe]), and arms the hole as an extra OC window if the
 * kernel accepts. OC_NWIN=6; SP uses 4 windows, FR 3 -- slots are free.
 * Pure diagnostic if the test fails: nothing is armed and the engine runs
 * exactly as before. Runs once at boot, after the stack windows are armed. */
static void oc288_probe_nonstack_window(void) {
  u64 sbase = 0, ssize = 0, hbase = 0, hsize = 0, abase = 0, asize = 0;
  svcGetInfo(&sbase, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&ssize, InfoType_StackRegionSize,    CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&hbase, InfoType_HeapRegionAddress,  CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&hsize, InfoType_HeapRegionSize,     CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&abase, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&asize, InfoType_AliasRegionSize,    CUR_PROCESS_HANDLE, 0);
  const u64 top = 0x8000000000ULL;   /* user AS top (same bound as __wrap_free) */
  u64 best_a = 0, best_l = 0;
  unsigned holes = 0;
  u64 a = 0x1000;                    /* skip the null page: svcQueryMemory(0) fails */
  for (unsigned iter = 0; iter < 4096 && a < top; iter++) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
    u64 ms = mi.addr, me = mi.addr + mi.size;
    if (me <= a) break;              /* no-progress guard */
    a = me;
    if (mi.type != MemType_Unmapped) continue;
    u64 hs = ms, he = me;
    if (!oc288_clip(&hs, &he, sbase, ssize)) continue;
    if (!oc288_clip(&hs, &he, hbase, hsize)) continue;
    if (!oc288_clip(&hs, &he, abase, asize)) continue;
    u64 al = (hs + (MMAP_ARENA_ALIGN - 1)) & ~(MMAP_ARENA_ALIGN - 1);
    u64 avail = (he > al) ? ((he - al) & ~(MMAP_ARENA_ALIGN - 1)) : 0;
    if (avail < (u64)256 * 1024 * 1024) continue;
    holes++;
    if (avail > best_l) { best_l = avail; best_a = al; }
  }
  if (!best_a) {
    debugPrintf("[oc288] VA scan: %u holes >=256MB outside stack/heap/alias -- none usable\n", holes);
    return;
  }
  debugPrintf("[oc288] VA scan: %u holes >=256MB outside stack/heap/alias, largest %u MB @ %p\n",
              holes, (unsigned)(best_l >> 20), (void *)best_a);
  /* Alias test: 1 page, sentinel, verify, unmap (same pattern as [heapprobe]). */
  void *src = memalign(0x1000, 0x1000);
  if (!src) { debugPrintf("[oc288] NOT armed: test page alloc failed\n"); return; }
  *(volatile u32 *)src = 0xABCD1234;
  Result rc = svcMapMemory((void *)best_a, src, 0x1000);
  if (R_FAILED(rc)) {
    debugPrintf("[oc288] alias test @ %p FAILED rc=0x%x -- NOT armed\n", (void *)best_a, rc);
    free(src);
    return;
  }
  u32 v = *(volatile u32 *)best_a;
  Result u = svcUnmapMemory((void *)best_a, src, 0x1000);
  debugPrintf("[oc288] alias test @ %p rc=0x%x read=0x%x unmap=0x%x WORKS=%d\n",
              (void *)best_a, rc, v, u, v == 0xABCD1234);
  free(src);
  if (v != 0xABCD1234 || R_FAILED(u)) {
    debugPrintf("[oc288] NOT armed: sentinel mismatch or unmap failed\n");
    return;
  }
  /* Arm it, capped at OC_WINDOW_BYTES: the game needs ~1 GB more, and the
   * window bitmaps cost ~1.5 MB per 256 MB of window. The virtmem
   * reservation keeps libnx allocations out; if the hole lies outside
   * virtmem's managed range the reservation fails and we arm anyway --
   * heap/stack growth cannot reach this VA (both regions excluded) and all
   * game mmaps go through the wrapper. */
  size_t arm_sz = (size_t)best_l;
  if (arm_sz > OC_WINDOW_BYTES) arm_sz = OC_WINDOW_BYTES;
  virtmemLock();
  VirtmemReservation *rv = virtmemAddReservation((void *)best_a, arm_sz);
  virtmemUnlock();
  if (oc_arena_add_window((void *)best_a, arm_sz))
    debugPrintf("[oc288] ARMED non-stack window %u MB @ %p (reservation %s)\n",
                (unsigned)(arm_sz >> 20), (void *)best_a, rv ? "ok" : "N/A");
  else
    debugPrintf("[oc288] NOT armed: oc_arena_add_window failed (slots full?)\n");
}

/* Build #403: arm a VA-only OC window inside the ALIAS region.
 *
 * #402 ended in a real crash instead of a hang, and it is an allocation that
 * returned NULL: libil2cpp+0x2c3e140 `str x19,[x0]` with x0=0 (far=0,
 * esr=0x92000045) while [nv376] showed the newlib heap climbing 1744 -> 1800
 * MB and `heap=1800/19 MB` at the last GPU map. At that moment the engine holds
 * nine 320 MB PROT_NONE reserves (Unity's Dynamic Heap): five were served by
 * the stack-region OC windows (cheap VA, committed lazily), and the other four
 * fell through to mmap_fallback, which memalign()s 256 MB of REAL heap for
 * each ([fb129] phantom tail ... +63 MB). ~1 GB of the 2800 MB newlib heap was
 * spent on reservations the engine never touches -- that is the memory the
 * scene load runs out of.
 *
 * svcMapMemory only accepts a destination inside a region this process owns.
 * The stack region is exhausted (#402: 1792 MB of ~2045 MB armed, the rest
 * fragmented below the 256 MB over-map granularity), and #288's probe of an
 * address-space hole failed rc=0xdc01 (KernelError_InvalidAddress). The alias
 * region is the other region the kernel lets us map into and nothing in this
 * port uses it; overcommit_reserve_window() already walks a candidate at its
 * top with svcQueryMemory and refuses unless every page is unmapped. So probe
 * one page there and arm it as an extra OC window only if the kernel accepts
 * the alias. A refusal changes nothing (the log says why).
 */
#define OC403_ALIAS_WINDOW ((size_t)3072 * 1024 * 1024)
static void oc403_alias_window(void) {
  void *win = overcommit_reserve_window(OC403_ALIAS_WINDOW);
  if (!win) {
    debugPrintf("[oc403] alias window: no clean %u MB at the top of the alias region -- not armed\n",
                (unsigned)(OC403_ALIAS_WINDOW >> 20));
    return;
  }
  void *src = __real_memalign(0x1000, 0x1000);
  if (!src) { debugPrintf("[oc403] alias probe: test page alloc failed -- not armed\n"); return; }
  *(volatile u32 *)src = 0x403ABC;
  Result rc = svcMapMemory(win, src, 0x1000);
  if (R_FAILED(rc)) {
    debugPrintf("[oc403] alias probe @ %p FAILED rc=0x%x -- not armed\n", win, rc);
    free(src);
    return;
  }
  u32 v = *(volatile u32 *)win;
  Result u = svcUnmapMemory(win, src, 0x1000);
  free(src);
  if (v != 0x403ABC || R_FAILED(u)) {
    debugPrintf("[oc403] alias probe @ %p read=0x%x unmap=0x%x -- not armed\n", win, v, u);
    return;
  }
  size_t got = OC403_ALIAS_WINDOW;
  virtmemLock();
  VirtmemReservation *rv = virtmemAddReservation(win, got);
  virtmemUnlock();
  if (oc_arena_add_window(win, got))
    debugPrintf("[oc403] ARMED alias window %u MB @ %p (reservation %s) -- big PROT_NONE "
                "reserves now stay VA-only instead of eating the heap\n",
                (unsigned)(got >> 20), win, rv ? "ok" : "N/A");
  else
    debugPrintf("[oc403] NOT armed: oc_arena_add_window failed (slots full?)\n");
}

/* Try to set up alias-region overcommit, recording each step's outcome into the
 * g_oc_* globals (logged from main). Alias-region overcommit turned out to be
 * impossible on this process: svcMapPhysicalMemory requires a non-zero kernel
 * "system resource" pool (for page-table/block bookkeeping) and our title-override
 * process has none -> it returns InvalidState (0xfa01). The unsafe pool
 * (svcMapPhysicalMemoryUnsafe) is ~44MB and already consumed. So we just record the
 * diagnostics and stay on the fully heap-backed arena. (Confirmed via Atmosphere
 * kern_svc_physical_memory.cpp: `R_UNLESS(GetTotalSystemResourceSize() > 0,
 * ResultInvalidState())`.) */
static int overcommit_setup(void *addr, size_t size, size_t so_zone,
                            void **out_addr, size_t *out_fake) {
  (void)addr; (void)size; (void)so_zone; (void)out_addr; (void)out_fake;
  g_oc_hint_map   = envIsSyscallHinted(0x2c);
  g_oc_hint_unmap = envIsSyscallHinted(0x2d);
  svcGetInfo(&g_alias_base, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&g_alias_size, InfoType_AliasRegionSize,    CUR_PROCESS_HANDLE, 0);
  g_oc_alias_mb = (unsigned)(g_alias_size >> 20);
  svcGetInfo(&g_oc_sysres, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
  return 0;   /* no system resource -> svcMapPhysicalMemory unusable; heap-backed */
}

/* Reserve a slice of address space for the .so images; the rest is the newlib
 * heap the engine mallocs from. (Verbatim from cr3_nx.) */
void __libnx_initheap(void) {
  void *addr;
  size_t size = 0;
  size_t mem_available = 0, mem_used = 0;

  const size_t gfx_reserve = (size_t)GFX_RESERVE_MB * 1024 * 1024;

  if (envHasHeapOverride()) {
    /* TITLE OVERRIDE PATH -- and the one that actually matters, because that is
     * how this port is launched. hbloader has already called svcSetHeapSize and
     * handed us the result, so the reserve in the `else` branch below NEVER RUNS.
     * That is why raising GFX_RESERVE_MB appeared to do nothing: the boot log
     * still read `free=3 MB` at 192 MB and at 600 MB alike.
     *
     * Leaving the tail unused is not enough either. The memory is already
     * COMMITTED to this process; switch-mesa needs it back in the system pool
     * before nvservices can map it. So shrink the process heap and return it.
     *
     * The arithmetic must be relative to the HEAP BASE, not to the override
     * address: hbloader loads the NRO itself out of the low end of the heap, so
     * the override region starts above the base and svcSetHeapSize sizes the
     * whole thing. Shrinking by the wrong origin would unmap the running NRO. */
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();

    u64 heap_base = 0;
    if (R_SUCCEEDED(svcGetInfo(&heap_base, InfoType_HeapRegionAddress,
                               CUR_PROCESS_HANDLE, 0)) &&
        heap_base && (uintptr_t)addr >= (uintptr_t)heap_base) {
      const size_t head      = (uintptr_t)addr - (uintptr_t)heap_base; /* NRO etc */
      const size_t cur_total = head + size;
      const size_t floor     = head + (size_t)1536 * 1024 * 1024;      /* keep this much */
      if (cur_total > gfx_reserve && cur_total - gfx_reserve > floor) {
        const size_t want_total = (cur_total - gfx_reserve) & ~0x1FFFFF;
        void *na = NULL;
        if (R_SUCCEEDED(svcSetHeapSize(&na, want_total))) {
          if ((uintptr_t)na == (uintptr_t)heap_base) {
            size = ((uintptr_t)heap_base + want_total) - (uintptr_t)addr;
          } else {
            /* The base moved, so `addr` now points into memory we no longer
             * own. Rejecting the result is NOT enough -- the heap has already
             * shrunk. Put it back before anything touches it. */
            void *rb = NULL;
            svcSetHeapSize(&rb, cur_total);
            g_gfx_base_moved = 1;   /* reported from main(); see above */
          }
        }
        /* On failure addr/size stay exactly as hbloader gave them, i.e. the old
         * behaviour: a smaller heap is only adopted when the shrink succeeded
         * AND the base held. */
      }
    }
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    /* Non-override path (forwarder / applet). Same reserve, simpler: nothing
     * has claimed the heap yet, so we just ask for less. */
    if (mem_available > mem_used + gfx_reserve)
      size = (mem_available - mem_used - gfx_reserve) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  /* Capture what the reserve achieved; main() logs it. debugPrintf CANNOT be
   * used here -- __libnx_initheap runs before the filesystem is up and before
   * the log file exists, which is exactly why g_oc_* above use the same
   * capture-then-log-later pattern. */
  {
    u64 tot = 0, used = 0;
    svcGetInfo(&tot,  InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    g_gfx_free_mb  = (unsigned)((tot - used) >> 20);
    g_gfx_heap_mb  = (unsigned)(size >> 20);
    g_gfx_override = envHasHeapOverride() ? 1 : 0;
  }

  const size_t MB = 1024 * 1024;
  size_t so_zone = SO_REGION_BYTES;
  if (so_zone > size / 2)
    so_zone = size / 2;

  extern char *fake_heap_start;
  extern char *fake_heap_end;

  /* Preferred path: alias-region overcommit. Secures the virtual window and
   * test-commits a page FIRST, then shrinks the heap to [newlib + so_zone] so the
   * freed physical (~2.5GB) is available for on-demand commits. Everything is
   * secured before the shrink so a failure can't strand us with a shrunk heap. */
  void *oc_addr; size_t oc_fake;
  if (overcommit_setup(addr, size, so_zone, &oc_addr, &oc_fake)) {
    fake_heap_start = (char *)oc_addr;
    fake_heap_end   = (char *)oc_addr + oc_fake;
    heap_so_base    = (void *)ALIGN_MEM((uintptr_t)oc_addr + oc_fake, 0x1000);
    heap_so_limit   = so_zone;
    return;
  }

  /* Fallback: fully heap-backed 256MB-aligned arena (no overcommit). */
  const size_t big_align    = MMAP_ARENA_ALIGN;
  const size_t newlib_floor = 448 * MB;   /* malloc + il2cpp managed/GC heap */
  size_t arena_sz = MMAP_ARENA_RESERVE;
  size_t fake_heap_size;

  if (size > so_zone + big_align + newlib_floor + 256 * MB) {
    size_t avail = size - so_zone - big_align - newlib_floor;
    if (arena_sz > avail) arena_sz = avail & ~(big_align - 1);   /* clamp to RAM */
    /* #340: the 64 MB alignment pad exists only to align the arena base. The
     * arena is disabled (MMAP_ARENA_RESERVE 0 -> arena_sz 0, #291), so nothing
     * is placed after the heap but the .so zone and the pad was never handed to
     * newlib at all: "[boot] mem layout: newlib=2736 MB" under a 2960 MB heap
     * (+160 MB .so zone +64 MB pad). Test #339 then died on exactly the memory
     * this costs:
     *     [fb316] memalign FAILED: 53772 KB (heap 2648/84 MB)
     *     [xd] desc=0x101 pc=libil2cpp.so+0x2c3e0b8 far=0 esr=92000045
     *     ins+0 a9007c13 stp x19,xzr,[x0]        <- x0 = NULL from the alloc
     * while #335, with 106 MB free, served the same 52 MB request. Give the pad
     * back whenever no arena needs it. */
    fake_heap_size = size - so_zone - arena_sz - (arena_sz ? big_align : 0); /* newlib gets the rest */
  } else {
    /* heap too small for a dedicated arena (e.g. applet mode): skip it; the mmap
     * allocator falls back to a memalign-backed bitmap arena. */
    fake_heap_size = (size > so_zone) ? size - so_zone : size / 2;
    arena_sz = 0;
  }

  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base  = (void *)ALIGN_MEM((uintptr_t)addr + fake_heap_size, 0x1000);
  heap_so_limit = so_zone;

  if (arena_sz) {
    g_mmap_arena_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base + so_zone, big_align);
    g_mmap_arena_size = arena_sz;
  }
}

static void check_syscalls(void) {
  if (!envIsSyscallHinted(0x77)) fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78)) fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73)) fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE) fatal_error("Own process handle is unavailable.");
}


/* ===========================================================================
 * First-boot asset optimisation.
 *
 * After the splits are joined, assets/bin/Data holds this title's engine
 * files -- a handful of multi-MB blobs (data.unity3d, global-metadata.dat,
 * unity default resources) plus the Managed/ tree. We fold the whole assets/
 * tree into one flat pack with an index (asset_pack.c) and serve every read
 * out of it through the libc shim; after that the engine does one file open
 * instead of many, which matters on FAT where per-file directory lookups
 * dominate small reads (the Managed/Resources dll blobs, json configs).
 *
 * The pack covers everything under assets/, so the StreamingAssets folders go in
 * too. That is fine for the save data the game reads back out of DevSaves and
 * HubRestartChapterSaves, which goes through the shim like any other read. The
 * ending videos in assets/4-3/ are packed as well and would need a real path if
 * a future change ever gives them a player -- there is none today (see
 * check_data).
 *
 * This runs once. Afterwards the loose tree is gone and the pack is what boots.
 * ======================================================================== */

static void remove_tree(const char *path) {
  DIR *dir = opendir(path);
  if (dir) {
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
      char child[768];
      snprintf(child, sizeof child, "%s/%s", path, entry->d_name);
      struct stat st;
      if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(child);
      else unlink(child);
    }
    closedir(dir);
  }
  rmdir(path);
  unlink(path);
}

/* Users install by extracting APKs, which drags in a lot that a Switch build
 * has no use for: the Java side, resources, signatures, the 32-bit libraries.
 * None of it is read by this port. Deleting it keeps the pack build from
 * sweeping it up and reclaims a few hundred MB.
 *
 * Only the engine's own assets/bin/Data is preserved -- everything named here
 * is Android packaging, not game content. */
static void cleanup_android_files(void) {
  static const char *dirs[] = {
    "META-INF", "res", "kotlin", "org", "okhttp3", "com", "androidx",
    "google", "firebase-common", "DebugProbesKt.bin",
    "lib/armeabi-v7a", "lib/x86", "lib/x86_64",
    /* NOTHING under assets/ is pruned for this title. AotA's assets/ tree is
     * small (base APK + UnityDataAssetPack merged: bin/Data with data.unity3d,
     * datapack.unity3d, Managed/, Resources/ and a few configs) and every
     * top-level entry is game data -- there is no leftover development
     * content to reclaim. A prune list that names things which cannot be
     * there is a list nobody re-checks, so none is kept. */
  };
  static const char *files[] = {
    "base.apk", "AndroidManifest.xml", "resources.arsc", "classes.dex",
    "classes2.dex", "classes3.dex", "classes4.dex", "stamp-cert-sha256",
    "assets/google-services-desktop.json",
    /* Harmless if absent (unlink no-ops): drops Firebase/UnityServices
     * configs that no engine code path reads. */
    "assets/UnityServicesProjectConfiguration.json",
  };
  /* Only act if this actually looks like an extracted APK -- never start
   * deleting in a directory that is already clean. */
  if (access(game_path("AndroidManifest.xml"), F_OK) != 0 &&
      access(game_path("classes.dex"), F_OK) != 0 &&
      access(game_path("resources.arsc"), F_OK) != 0 &&
      access(game_path("META-INF"), F_OK) != 0)
    return;

  debugPrintf("[pack] removing unused Android files\n");
  for (unsigned i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
    char path[768]; snprintf(path, sizeof path, "%s/%s", DATA_ROOT, dirs[i]);
    remove_tree(path);
  }
  for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++) {
    char path[768]; snprintf(path, sizeof path, "%s/%s", DATA_ROOT, files[i]);
    unlink(path);
  }
  /* Any remaining *.dex / *.properties / *.version at the root is packaging. */
  DIR *root = opendir(DATA_ROOT);
  if (root) {
    struct dirent *e;
    while ((e = readdir(root)) != NULL) {
      const char *dot = strrchr(e->d_name, '.');
      if (!dot) continue;
      if (strcmp(dot, ".dex") && strcmp(dot, ".properties") && strcmp(dot, ".version"))
        continue;
      char path[768]; snprintf(path, sizeof path, "%s/%s", DATA_ROOT, e->d_name);
      unlink(path);
    }
    closedir(root);
  }
}

/* Unity and IL2CPP write into assets/bin/Data at runtime (extracted metadata,
 * unity.ver). The pack is read-only, so leave the directories behind for those
 * writes to land in. */
static void create_asset_skeleton(void) {
  /* Relative here, resolved at call time: game_path() is a function now, so
   * these cannot be a static initialiser. */
  static const char *dirs[] = {
    "assets", "assets/bin", "assets/bin/Data",
    "assets/bin/Data/Managed", "assets/bin/Data/Managed/Metadata",
    "assets/bin/Data/Resources",
  };
  for (unsigned i = 0; i < sizeof(dirs) / sizeof(*dirs); i++)
    mkdir(game_path(dirs[i]), 0777);
}

/* Accept either module layout. Extracting the APK leaves the libraries in
 * lib/arm64-v8a/; most install guides say to move them to the root of the game
 * folder. Both work -- there is no reason to make a wrong guess fatal. */
static int resolve_module_path(const char *name, char *out, size_t cap) {
  struct stat st;
  snprintf(out, cap, "%s/%s", DATA_ROOT, name);
  if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 1;
  snprintf(out, cap, "%s/lib/arm64-v8a/%s", DATA_ROOT, name);
  if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 1;
  return 0;
}

/* Short directory listing for error messages. "Missing libmain.so" when the
 * user can see libmain.so on the card is a useless message; showing the exact
 * path searched and what is actually there answers it immediately. */
static void describe_dir(const char *dir, char *out, size_t cap) {
  DIR *d = opendir(dir);
  if (!d) { snprintf(out, cap, "  (cannot open this folder)"); return; }
  size_t used = 0; int n = 0;
  struct dirent *e;
  out[0] = 0;
  while ((e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (n >= 12) { if (cap - used > 8) snprintf(out + used, cap - used, "  ...\n"); break; }
    int w = snprintf(out + used, cap - used, "  %s\n", e->d_name);
    if (w < 0 || (size_t)w >= cap - used) break;
    used += (size_t)w; n++;
  }
  closedir(d);
  if (!n) snprintf(out, cap, "  (this folder is empty)");
}

/* ===========================================================================
 * Data check -- specific to THE ROOM THREE.
 *
 * Verified against a full extraction of this title, so the list below is
 * this game's, not a template's (AotA ships a Unity build that packs the
 * player data into data.unity3d -- there is NO globalgamemanagers.assets
 * and NO levelN files here):
 *
 *   assets/bin/Data/boot.config
 *   assets/bin/Data/data.unity3d                  13.6 MB player data
 *   assets/bin/Data/datapack.unity3d               from UnityDataAssetPack
 *   assets/bin/Data/resources.resource             from UnityDataAssetPack
 *   assets/bin/Data/unity default resources        3.7 MB
 *   assets/bin/Data/Managed/Metadata/global-metadata.dat  15 MB (IL2CPP)
 *   assets/bin/Data/Managed/Resources/             4 dll-resource blobs
 *   assets/bin/Data/RuntimeInitializeOnLoads.json
 *   assets/bin/Data/ScriptingAssemblies.json
 *   assets/bin/Data/unity_app_guid
 *
 * This title IS an Android App Bundle with Play Asset Delivery: the base APK
 * holds the files above except datapack.unity3d/resources.resource, which
 * come from split_UnityDataAssetPack.apk. The user must merge the base APK
 * AND the asset-pack APK(s) into one assets/ tree -- the error text says so.
 *
 * What DOES need care is the split chains. If this title ever ships .splitN
 * parts, a truncated copy is far more likely than a missing file, and a chain
 * that is half-extracted joins into a corrupt file rather than failing loudly.
 * We therefore check each expected stem and, when one is missing, look for a
 * leftover .split0 so the message can distinguish "you are missing files"
 * from "the join has not run or did not finish".
 *
 * Runs AFTER nx_join_asset_splits(): split stems only exist post-join.
 * ======================================================================== */

/* Present either as a loose file or inside the pack index. */
static int have_data(const char *rel) {
  /* asset_pack_stat_path_info, NOT asset_pack_stat_relative.
   *
   * stat_relative resolves FILE entries only -- it calls find_relative and
   * stops. Directories live in a separate index and are only reachable through
   * stat_path_info's find_directory_relative fallback. On a loose install the
   * difference is invisible, because the stat() below answers for both; once
   * the pack is built and the loose tree is gone, a directory probe silently
   * became "missing" and killed the SECOND boot with a bogus fatal error.
   * (That is exactly what assets/AssetBundles/Android/inventory did.)
   *
   * stat_path_info takes the "assets/..."-prefixed path as-is; its normaliser
   * strips the prefix itself. */
  if (asset_pack_active() && !strncmp(rel, "assets/", 7) &&
      asset_pack_stat_path_info(rel, NULL, NULL, NULL))
    return 1;
  struct stat st;
  char path[768];
  snprintf(path, sizeof path, "%s/%s", DATA_ROOT, rel);
  return stat(path, &st) == 0;
}

static void missing_data(const char *rel) {
  char listing[512];
  describe_dir(game_path("assets/bin/Data"), listing, sizeof listing);

  /* A leftover .splitN next to a missing stem is the interesting case: the
   * files are there, the join just has not completed. Say that instead of
   * telling the user to go and find data they already have. */
  char probe[800];
  snprintf(probe, sizeof probe, "%s.split0", rel);
  if (have_data(probe))
    fatal_error("Game data is not fully assembled:\n  %s\n\n"
                "Its .split parts are still present, so the boot-time join\n"
                "did not finish. All parts of a chain must be present before\n"
                "it can be joined.\n\n"
                "Check for a partial copy, then relaunch -- the join retries\n"
                "on every boot and never deletes parts until it succeeds.",
                rel);

  fatal_error("Missing game data:\n  %s\n\n"
              "assets/bin/Data currently contains:\n%s\n"
              "Copy the whole assets folder from your own copy of the game.\n"
              "This title is an App Bundle, so there is more than one APK:\n"
              "extract the base APK AND the asset-pack APK(s), then merge\n"
              "their assets/ folders together.",
              rel, listing);
}

static void check_data(void) {
  char path[768];

  /* 1. the three native modules -- root or lib/arm64-v8a/ */
  static const char *mods[] = { LIB_MAIN, LIB_UNITY, LIB_IL2CPP };
  for (unsigned i = 0; i < sizeof mods / sizeof *mods; i++) {
    if (resolve_module_path(mods[i], path, sizeof path)) continue;
    char listing[512];
    describe_dir(DATA_ROOT, listing, sizeof listing);
    fatal_error("Could not find %s.\n\n"
                "Looked in:\n  %s/\n  %s/lib/arm64-v8a/\n\n"
                "%s/ currently contains:\n%s\n"
                "Put the .nro in the same folder as the\n"
                "game files -- any folder name works.",
                mods[i], DATA_ROOT, DATA_ROOT, DATA_ROOT, listing);
  }

  /* 2. engine singletons a Unity IL2CPP player cannot start without.
   *    Generic checks only -- the per-title file census (scene counts, bundle
   *    lists) lives with the title that was measured, not here.
   *    NOTE (AotA): this Unity build packs the player data (global game
   *    managers + scenes) into data.unity3d -- there is no
   *    globalgamemanagers.assets and no levelN files in this title. */
  static const char *core[] = {
    "assets/bin/Data/boot.config",
    "assets/bin/Data/data.unity3d",
    "assets/bin/Data/Resources/unity default resources",
    "assets/bin/Data/Managed/Metadata/global-metadata.dat",
  };
  for (unsigned i = 0; i < sizeof core / sizeof *core; i++)
    if (!have_data(core[i])) missing_data(core[i]);

  /* 3. The Play Asset Delivery pack (UnityDataAssetPack) must be merged in:
   *    datapack.unity3d + resources.resource live in assets/bin/Data only
   *    after the base APK and the asset-pack APK(s) are merged together. */
  if (!have_data("assets/bin/Data/datapack.unity3d"))
    missing_data("assets/bin/Data/datapack.unity3d");

}

/* load a module, advance the .so arena, resolve its imports against the table */
static int load_module(so_module *mod, const char *name) {
  char path[768];
  if (!resolve_module_path(name, path, sizeof path)) {
    debugPrintf("[mod] %s not found at %s/ or %s/lib/arm64-v8a/\n",
                name, DATA_ROOT, DATA_ROOT);
    return -1;
  }
  debugPrintf("[mod] loading %s\n", path);
  if (so_load(mod, path, heap_so_base, heap_so_limit) < 0)
    return -1;
  size_t used = ALIGN_MEM(mod->load_size, 0x1000);
  heap_so_base = (char *)heap_so_base + used;
  heap_so_limit -= used;
  debugPrintf("[mod] %-14s virtbase=%p size=0x%zx  (resolve: addr - virtbase = vaddr)\n",
              name, mod->load_virtbase, mod->load_size);
  crx_resolve_imports(mod);   /* so_resolve(mod, dynlib_functions, ...) */
  /* NOTE: so_patch_stack_canaries() intentionally NOT called. Per-thread bionic
   * TLS (install_bionic_tls) makes the engine's stack-protector guard consistent,
   * so the canary checks pass on their own. NOPing 2000+ b.ne sites risked a
   * false-positive in non-canary code (e.g. allocator list logic) -> corruption. */
  return 0;
}

/* [aud139] Runtime loading for dlopen_fake (libc_shim.c). Until now dlopen
 * returned a dummy handle for everything, so libraries that ship in the
 * game root but are not part of the boot trio -- libfmod.so and
 * libfmodstudio.so -- were never loaded at all: every FMOD5_* dlsym came
 * back NULL, FMODUnity init threw EntryPointNotFoundException, and the
 * game had no audio whatsoever. Load the file for real (same path as the
 * boot modules: so_load into the arena + import resolution), run its
 * init_array, then call its JNI_OnLoad(fake_vm) like a JVM would after
 * loadLibrary -- that is what registers org/fmod's natives with the fake
 * env (jni_fake.c captures them). Deduped by soname; the boot trio is
 * answered from the existing globals. Returns the module as the handle,
 * or NULL when no such file ships with the game. */
extern so_module unity_mod, il2cpp_mod, main_mod;
static struct { char name[64]; so_module *mod; } g_dynloaded[8];
static unsigned g_dynloaded_n;

void *nx_dynload(const char *soname) {
  if (!soname || !*soname) return NULL;
  if (!strcmp(soname, "libunity.so"))  return &unity_mod;
  if (!strcmp(soname, "libil2cpp.so")) return &il2cpp_mod;
  if (!strcmp(soname, "libmain.so"))   return &main_mod;
  for (unsigned i = 0; i < g_dynloaded_n; i++)
    if (!strcmp(g_dynloaded[i].name, soname)) return g_dynloaded[i].mod;
  if (g_dynloaded_n >= 8) {
    debugPrintf("[aud139] dynload table full, refusing %s\n", soname);
    return NULL;
  }
  so_module *mod = calloc(1, sizeof(so_module));
  if (!mod) return NULL;
  if (load_module(mod, soname) < 0) {
    debugPrintf("[aud139] %s not loadable (not shipped?) -- dummy handle\n",
                soname);
    free(mod);
    return NULL;
  }
  snprintf(g_dynloaded[g_dynloaded_n].name,
           sizeof g_dynloaded[g_dynloaded_n].name, "%s", soname);
  g_dynloaded[g_dynloaded_n].mod = mod;
  g_dynloaded_n++;
  /* [aud141] THE missing step in builds #139/#140: so_finalize() is what
   * actually MAPS the image (svcMapProcessCodeMemory + per-page RX/RW
   * permissions). The boot trio gets it explicitly in main(); nx_dynload
   * skipped it, so load_virtbase stayed a bare virtmem reservation and
   * the first live-image dereference -- reading .init_array[0] -- took a
   * translation fault (FAR = virtbase + 0x16BA98 for libfmod) at runtime
   * (#139) and at boot (#140) alike. Everything before this point works
   * on the load_base heap buffer, which is why load + import resolution
   * looked fine. Finalize also rebases mod->syms/dynstrtab onto the live
   * image, so the JNI_OnLoad dynsym walk below reads mapped memory. */
  so_finalize(mod);
  so_flush_caches(mod);
  debugPrintf("[aud141] %s finalized (code memory mapped)\n", soname);
  so_execute_init_array(mod);
  /* JNI_OnLoad lookup in THIS module only (so_resolve_external would find
   * libunity's first): walk the module's own dynsym like so_lookup_export. */
  void *onload = NULL;
  for (int i = 0; i < mod->num_syms; i++) {
    if (mod->syms[i].st_shndx == 0 /* SHN_UNDEF */) continue;
    if ((mod->syms[i].st_info >> 4) == 0 /* STB_LOCAL */) continue;
    const char *sname = mod->dynstrtab + mod->syms[i].st_name;
    if (sname[0] == 'J' && !strcmp(sname, "JNI_OnLoad")) {
      onload = (void *)((uintptr_t)mod->load_virtbase + mod->syms[i].st_value);
      break;
    }
  }
  if (onload) {
    debugPrintf("[aud139] calling %s JNI_OnLoad(fake_vm)...\n", soname);
    ((int (*)(void *, void *))onload)(fake_vm, NULL);
    debugPrintf("[aud139] %s JNI_OnLoad returned\n", soname);
  }
  debugPrintf("[aud139] loaded %s @ %p (exports now searchable)\n",
              soname, mod->load_virtbase);
  return mod;
}

/* engine entry points (unity_entrypoints.h), resolved post-finalize */
static fn_initJni  Unity_initJni;
static fn_gfxstate Unity_nativeRecreateGfxState;
static fn_v        Unity_nativeSendSurfaceChanged;
static fn_z        Unity_nativeRender;
static fn_inject   Unity_nativeInjectEvent;
static fn_v        Unity_nativeResume;
static fn_vz       Unity_nativeFocusChanged;
static fn_z        Unity_nativeDone;
static fn_v        Unity_nativeApplicationUnload;

/* ---------------------------------------------------------------------------
 * Build #119 "jobsnoop": read-only diagnostic thread. Static analysis of this
 * game's libunity.so shows the native job system is created and its workers
 * run, yet no job is ever submitted after init (zero enqueue, zero futex WAKE
 * on the queue state words). To see the submission-side state at runtime, this
 * thread peeks libunity's job-system globals every ~5s and logs one line:
 *   qptr  = global JobQueue*          (libunity VA 0x17c2a90)
 *   flag  = config byte, job-worker-count != -1   (VA 0x17c2838)
 *   count = cached worker count (i32) (VA 0x16fc374)
 *   js2   = second JobSystem object*  (VA 0x17c27c0)
 *   pools/impl from the JobQueue struct (+8/+16/+24, impl* at +32) and the
 *   impl stop-flag byte (impl+76), read only when the pointers look sane.
 * STRICTLY read-only: never writes libunity memory. Runtime address of each
 * global = unity_mod.load_virtbase + VA (the VAs extend past the .so file
 * size into .bss, as with the wrapper's other libunity offsets).
 * ------------------------------------------------------------------------- */
#define NX_JS_VA_QUEUE   0x17c2a90u
#define NX_JS_VA_FLAG    0x17c2838u
#define NX_JS_VA_COUNT   0x16fc374u
#define NX_JS_VA_JS2     0x17c27c0u

/* ---------------------------------------------------------------------------
 * Build #120 "jobcount": entry-trampoline call counters on libunity's native
 * job-system functions (VAs in this game's libunity.so, capstone-verified):
 *   push     0x121c744  JobQueue push (CAS state word + futex WAKE)
 *   schedule 0x1219f18  Schedule wrapper (what submitters call)
 *   complete 0x121ac18  Wait/Complete (JobHandle.Complete funnel)
 * #119 proved both job systems exist (qptr/js2 non-null, count=2) yet zero
 * submissions ever arrive. These counters say exactly which stage is never
 * reached: sched=0 -> submitters never call (fn-ptr/icall delivery gap);
 * sched>0 but push=0 -> queue selection; push>0 -> jobs vanish deeper in.
 * Install (in nx_patch_libunity, after the stock patches verify): the first
 * 16 bytes of each target are replaced with ldr x16,[pc,#8] / br x16 /
 * .quad trampoline -- but ONLY after the target's 4 original prologue words
 * match the expected values byte-for-byte; any mismatch skips that target.
 * The trampoline atomically increments its counter (x15/x16/x17 are free at
 * a function entry), executes the 4 displaced prologue instructions
 * verbatim (all capstone-verified non-PC-relative), then branches to
 * target+16 via nx_ret_<name>. Read-only apart from the 16-byte patches.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_push_count, nx_sched_count, nx_complete_count;
volatile uint64_t nx_ret_push, nx_ret_sched, nx_ret_complete;
/* Build #428: the LAST job that entered push and schedule, with its two
 * arguments and its caller.
 *
 * runs/b427 froze 3 s after frame 1 with the job queue stuck: snoop printed
 * the same line 114 times (push=68 sched=69 compl=0 count=2, heap 1916/71 MB),
 * so no job was ever completed after the first burst. The counters alone say
 * a job is pending but not WHICH one, so this stores x0/x1/x30 (first two
 * arguments + return address) of the last push and the last schedule. Those
 * three stores are plain stp/str into .bss: no locks, no calls, so the
 * trampoline still costs the same and cannot deadlock. The snoop thread
 * resolves each word to module+offset when it prints [js428]. */
volatile uint64_t nx_js428_push[5], nx_js428_sched[5];

__attribute__((naked)) static void nx_tramp_push(void) {
  __asm__ volatile(
    "adrp x16, nx_push_count\n"
    "add x16, x16, :lo12:nx_push_count\n"
    ".Lnx_inc_push:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lnx_inc_push\n"
    "adrp x16, nx_js428_push\n"        /* #428: remember this job */
    "add x16, x16, :lo12:nx_js428_push\n"
    "stp x0, x1, [x16]\n"
    "stp x2, x3, [x16, #16]\n"        /* #430: wake target + generation */
    "str x30, [x16, #32]\n"
    "stp x29, x30, [sp, #-0x60]!\n"   /* displaced from 0x121c744 */
    "stp x28, x27, [sp, #0x10]\n"
    "stp x26, x25, [sp, #0x20]\n"
    "stp x24, x23, [sp, #0x30]\n"
    "adrp x16, nx_ret_push\n"
    "ldr x16, [x16, :lo12:nx_ret_push]\n"
    "br x16\n"
  );
}

__attribute__((naked)) static void nx_tramp_schedule(void) {
  __asm__ volatile(
    "adrp x16, nx_sched_count\n"
    "add x16, x16, :lo12:nx_sched_count\n"
    ".Lnx_inc_sched:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lnx_inc_sched\n"
    "adrp x16, nx_js428_sched\n"       /* #428: remember this job */
    "add x16, x16, :lo12:nx_js428_sched\n"
    "stp x0, x1, [x16]\n"
    "stp x2, x3, [x16, #16]\n"        /* #430 */
    "str x30, [x16, #32]\n"
    "sub sp, sp, #0xa0\n"             /* displaced from 0x1219f18 */
    "stp x30, x27, [sp, #0x50]\n"
    "stp x26, x25, [sp, #0x60]\n"
    "stp x24, x23, [sp, #0x70]\n"
    "adrp x16, nx_ret_sched\n"
    "ldr x16, [x16, :lo12:nx_ret_sched]\n"
    "br x16\n"
  );
}

__attribute__((naked)) static void nx_tramp_complete(void) {
  __asm__ volatile(
    "adrp x16, nx_complete_count\n"
    "add x16, x16, :lo12:nx_complete_count\n"
    ".Lnx_inc_complete:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lnx_inc_complete\n"
    "sub sp, sp, #0xe0\n"             /* displaced from 0x121ac18 */
    "stp x29, x30, [sp, #0x80]\n"
    "stp x28, x27, [sp, #0x90]\n"
    "stp x26, x25, [sp, #0xa0]\n"
    "adrp x16, nx_ret_complete\n"
    "ldr x16, [x16, :lo12:nx_ret_complete]\n"
    "br x16\n"
  );
}

/* Build #287: newlib heap headroom (gpu_arena.c) for the snoop line. */
extern void mem287_heap_mb(unsigned *used_mb, unsigned *free_mb);
/* Build #290: mmap-arena usage (gpu_arena.c) for the snoop line. */
extern void mem290_arena_snap(unsigned *used_mb, unsigned *free_mb, unsigned *spill);

/* ---------------------------------------------------------------------------
 * Build #365: the message registry loses its first 64 entries, and #364 could
 * not tell "never written" from "zeroed in place".
 *
 * #364 shape (snoop.log): count=67, nulls=63, first_nonnull=63, nz_page=47/4096
 * bytes, drops311=1 -- slots 0..62 read zero while the tail 63..66 holds live
 * pointers, and the whole thing sits in ONE 4 KB page that is otherwise zero.
 * A re-committed page would read zero everywhere, tail included, so the entries
 * either were never written or were zeroed where they stand.  One snapshot
 * cannot separate those, so this thread samples the registry header -- the same
 * global the loop at libunity+0xc5040c loads (`adrp x8,0x172a000` /
 * `ldr x29,[x8,#1768]`) -- every 40 ms and prints one line whenever the data
 * pointer, the count, the first non-NULL slot or the NULL count changes.  The
 * first sample therefore says whether the array was ever populated.
 *
 * The same thread re-checks the il2cpp metadata mapping recorded in
 * libc_shim.c: its first word must stay 0xFAB11BAF.  A change means the reserve
 * handed that VA out again, which is the #362 "referenced script (Unknown)"
 * cascade that leaves NULL entries in engine containers.
 *
 * Every read is preceded by svcQueryMemory, so a stale pointer cannot fault
 * this thread.  Output goes to its own file with plain fprintf, like snoop.log.
 * ------------------------------------------------------------------------- */
#define NX365_REG_HDR 0x172a6e8u
#ifndef NX366_META_FNV
#define NX366_META_FNV 0x4b2768a77992cedbull   /* packaged global-metadata.dat */
#endif
static int nx365_readable(uintptr_t p, size_t n) {
  MemoryInfo mi; u32 pi;
  uintptr_t a = p, e = p + n;
  if (!p || e < a) return 0;
  while (a < e) {
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) return 0;
    if (mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) return 0;
    uintptr_t m = (uintptr_t)mi.addr + mi.size;
    if (m <= a) return 0;
    a = m;
  }
  return 1;
}
/* #366: same FNV-1a 64 the metadata map uses, so the two hashes compare. */
static uint64_t nx366_fnv1a(const uint8_t *p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
  return h;
}
/* Build #369: re-hash the mapped il2cpp metadata from the snoop thread, so the
 * log says whether the bytes il2cpp parsed are still the packaged ones at the
 * moment every Behaviour reports "referenced script (Unknown)". The #366 probe
 * only hashed at map time, and #369 had to repair it first: it keyed on the
 * exact 15,167,624-byte file size while the engine passes the page-rounded
 * 15,171,584 to mmap(), so it never fired in any build (#366/#367/#368 have no
 * [md366] line at all). Hashing 15 MB every 5 s costs ~20 ms on a thread that
 * does nothing else, and gives a before/after pair for the metadata mapping. */
static void md369_dump(FILE *f) {
  extern uintptr_t nx_md366_base(void);
  extern size_t    nx_md366_len(void);
  extern int       nx_md366_ready(void);
  extern uintptr_t nx_md365_base(void);
  extern size_t    nx_md365_len(void);
  if (!f) return;
  if (!nx_md366_ready()) {
    fprintf(f, "[md369] metadata NOT tracked (md365 base=0x%llx len=%zu)\n",
            (unsigned long long)nx_md365_base(), nx_md365_len());
    fflush(f);
    return;
  }
  uintptr_t b = nx_md366_base();
  size_t n = nx_md366_len();
  uint64_t h = (b && n && nx365_readable(b, n)) ?
               nx366_fnv1a((const uint8_t *)b, n) : 0ull;
  uint32_t magic = (b && nx365_readable(b, 16)) ? *(uint32_t volatile *)b : 0u;
  fprintf(f, "[md369] metadata rehash base=0x%llx len=%zu magic=%08x "
             "fnv=%016llx expect=%016llx %s\n",
          (unsigned long long)b, n, magic, (unsigned long long)h,
          (unsigned long long)NX366_META_FNV,
          (h == (uint64_t)NX366_META_FNV) ? "MATCH" : "MISMATCH");
  fflush(f);
}

/* Build #371: registry watch for the OC arena (libc_shim.c).
 *
 * #370's reg365.log proves the message registry is not merely short of
 * entries: it is being ZEROED WHILE IT IS FILLED.
 *   [reg365] t=20 data=0x415821b230 count=48 cap=128 nulls=32 first=32
 *   [reg365] t=24 data=0x4158231010 count=68 cap=256 nulls=64 first=64
 * A prefix of the array is zero and the entries appended after that moment
 * survive, so one page holding live pointers was written with zeros between
 * two appends, twice. The prefix size tracks capacity/4 exactly, which a
 * random over-write would not do.
 *
 * The address-space work rules the obvious sites out: no boot in runs/ has a
 * single "[mmap] MAP_FIXED" line, so the MAP_FIXED path in mmap_fake (whose
 * `memset(addr,0,length)` would zero a whole range, live pages included) never
 * runs. That leaves the OC arena: `oc_map_fresh_locked` memsets every page it
 * maps through svcMapMemory, and `oc_decommit_locked` really unmaps pages on
 * mprotect(PROT_NONE) and hands their pool pages back. If the managed heap
 * (the 319 MB "[mmap] -> [OC reserve]" block the registry lives in) has a
 * committed page decommitted and later re-committed, the engine's contents are
 * gone -- Linux' PROT_NONE keeps them. Both the registry array and its header
 * sit in OC window 1/2 in #370 (0x4158231010, 0x4190000190).
 *
 * So #371 logs every OC commit, decommit, alloc and free with its caller, and
 * marks the ones that touch the registry's data range. These two values are
 * published by the sampler below; they are zero until the array exists, which
 * is why the arena log is not filtered to them: the events that matter start
 * at boot.
 */
__attribute__((used)) volatile uintptr_t nx371_reg_base;
__attribute__((used)) volatile uintptr_t nx371_reg_len;

static void *nx_reg365_thread(void *arg) {  const uintptr_t ub = (uintptr_t)arg;
  extern uintptr_t nx_md365_base(void);
  extern uintptr_t nx_md366_base(void);
  extern size_t    nx_md366_len(void);
  extern int       nx_md366_ready(void);
  extern volatile uint64_t nx_bs366_null;
  FILE *f = fopen("sdmc:/switch/aota/reg365.log", "a");
  if (!f) return NULL;
  fprintf(f, "[reg365] sampler start ub=0x%llx hdr_va=0x%llx\n",
          (unsigned long long)ub, (unsigned long long)(ub + NX365_REG_HDR));
  fflush(f);
  uintptr_t p_hdr = 0, p_data = 0, p_count = ~(uintptr_t)0;
  uintptr_t p_first = 0, p_nulls = ~(uintptr_t)0;
  uint32_t p_magic = 0;
  int have = 0, lines = 0;
  for (int tick = 0; tick < 4000 && lines < 400; tick++) {
    uintptr_t hdr = 0, data = 0, count = 0, cap = 0;
    if (nx365_readable(ub + NX365_REG_HDR, 8))
      hdr = *(uintptr_t volatile *)(ub + NX365_REG_HDR);
    if (hdr && (hdr & 7) == 0 && nx365_readable(hdr, 32)) {
      data  = *(uintptr_t volatile *)hdr;
      count = *(uintptr_t volatile *)(hdr + 16);
      cap   = *(uintptr_t volatile *)(hdr + 24);
    }
    nx371_reg_base = data;
    nx371_reg_len  = (data && count <= 4096) ? (uintptr_t)count * 8u : 0;
    uintptr_t nulls = 0, first = ~(uintptr_t)0, d0 = 0, d63 = 0;
    if (data && (data & 7) == 0 && count <= 4096 &&
        nx365_readable(data, (size_t)count * 8u + 16u)) {
      for (uintptr_t i = 0; i < count; i++) {
        uintptr_t v = *(uintptr_t volatile *)(data + 8u * i);
        if (v) { if (first == ~(uintptr_t)0) first = i; }
        else nulls++;
      }
      d0 = *(uintptr_t volatile *)data;
      if (count > 63) d63 = *(uintptr_t volatile *)(data + 8u * 63u);
    }
    uintptr_t mb = nx_md365_base();
    uint32_t magic = 0;
    if (mb && nx365_readable(mb, 16)) magic = *(uint32_t volatile *)mb;
    /* #366: hash the mapped metadata once as soon as its mapping is known and
     * again after ~4 s. First hash != expect means il2cpp parsed the wrong
     * bytes (corrupt extraction); later != first means something wrote over
     * the mapping while the engine was running (aliasing). */
    if (nx_md366_ready()) {
      static int md_stage = 0;
      if (md_stage == 0 || (md_stage == 1 && tick >= 100)) {
        uintptr_t mbase = nx_md366_base();
        size_t mlen = nx_md366_len();
        uint64_t h = (mbase && mlen && nx365_readable(mbase, mlen)) ?
                     nx366_fnv1a((const uint8_t *)mbase, mlen) : 0ull;
        fprintf(f, "[md366] t=%d %s base=0x%llx len=%zu fnv=%016llx "
                   "expect=%016llx %s bsnull=%llu\n",
                tick, md_stage ? "later" : "first",
                (unsigned long long)mbase, mlen, (unsigned long long)h,
                (unsigned long long)NX366_META_FNV,
                (h == (uint64_t)NX366_META_FNV) ? "MATCH" : "MISMATCH",
                (unsigned long long)nx_bs366_null);
        fflush(f);
        md_stage++;
      }
    }
    if (!have || hdr != p_hdr || data != p_data || count != p_count ||
        first != p_first || nulls != p_nulls || magic != p_magic) {
      fprintf(f, "[reg365] t=%d hdr=0x%llx data=0x%llx count=%llu cap=%llu "
                 "nulls=%llu first=%lld d0=0x%llx d63=0x%llx md=0x%llx magic=%08x\n",
              tick, (unsigned long long)hdr, (unsigned long long)data,
              (unsigned long long)count, (unsigned long long)cap,
              (unsigned long long)nulls, (long long)first,
              (unsigned long long)d0, (unsigned long long)d63,
              (unsigned long long)mb, magic);
      /* #371: a data pointer that changed is a grown array. Count the live
       * pointers just BEFORE it: if the "missing" head is sitting there, the
       * header's data field is shifted and nothing was zeroed; if the words
       * before it are zero too, a page really was re-zeroed in place. */
      if (data && data != p_data && nx365_readable(data - 512u, 512u)) {
        unsigned pre = 0;
        for (int k = 1; k <= 64; k++) {
          uintptr_t w = *(uintptr_t volatile *)(data - (uintptr_t)k * 8u);
          if (w) pre++;
        }
        fprintf(f, "[reg371] t=%d data=0x%llx pre_nz=%u/%u w-8=0x%llx w-16=0x%llx "
                   "w-24=0x%llx cap=%llu\n",
                tick, (unsigned long long)data, pre, 64u,
                (unsigned long long)*(uintptr_t volatile *)(data - 8),
                (unsigned long long)*(uintptr_t volatile *)(data - 16),
                (unsigned long long)*(uintptr_t volatile *)(data - 24),
                (unsigned long long)cap);
        fflush(f);
      }
      fflush(f);
      lines++; have = 1;
      p_hdr = hdr; p_data = data; p_count = count;
      p_first = first; p_nulls = nulls; p_magic = magic;
    }
    svcSleepThread((tick < 800 ? 40000000ull : 400000000ull));
  }
  fprintf(f, "[reg365] sampler done lines=%d\n", lines);
  fflush(f); fclose(f);
  return NULL;
}

/* Build #428: print the last job push/schedule and, while jobs are pending,
 * the raw words of the queue header, its implementation and the js2 object.
 * Reads are probed with nx365_readable(), so a stale pointer cannot fault the
 * snoop thread. Output goes to snoop.log, the channel that keeps working. */
static void js428_sym(char *b, size_t n, uint64_t a) {
  if (!a) { snprintf(b, n, "0"); return; }
  so_module *m = so_find_module_by_addr((const void *)(uintptr_t)a);
  if (m)
    snprintf(b, n, "%.20s+0x%llx", m->name,
             (unsigned long long)(a - (uint64_t)(uintptr_t)m->load_virtbase));
  else
    snprintf(b, n, "0x%llx", (unsigned long long)a);
}
static void js428_words(FILE *f, const char *tag, uintptr_t p, int n) {
  if (!p || (p & 7u)) return;
  fprintf(f, "[js428] %s", tag);
  for (int i = 0; i < n; i++) {
    uint64_t v = 0;
    if (nx365_readable(p + 8u * (uintptr_t)i, 8)) v = *(volatile uint64_t *)(p + 8u * (uintptr_t)i);
    fprintf(f, " %llx", (unsigned long long)v);
  }
  fprintf(f, "\n");
}
static void js428_dump(FILE *f, void *qptr, int32_t count, void *impl, void *js2,
                       uint64_t q0) {
  if (!f) return;
  char a[48], b[48], c[48], d[48], e[48], g[48];
  js428_sym(a, sizeof a, nx_js428_push[0]);
  js428_sym(b, sizeof b, nx_js428_push[1]);
  js428_sym(c, sizeof c, nx_js428_push[4]);
  js428_sym(d, sizeof d, nx_js428_sched[0]);
  js428_sym(e, sizeof e, nx_js428_sched[1]);
  js428_sym(g, sizeof g, nx_js428_sched[4]);
  fprintf(f, "[js429] push x0=%s x1=%s lr=%s | sched x0=%s x1=%s lr=%s count=%d\n",
          a, b, c, d, e, g, (int)count);
  /* #430: push's x2 is the futex target the engine wakes (libunity+0x121c838
   * -> futex_wake(x2, 1)) and x3 is the (generation<<32 | job) token the wake
   * is conditional on ([push_x0+0x40] == low32(x3), 0x121c830). Both are
   * printed DEAD: they are the last push before the freeze, which is the one
   * whose wake the workers never got. */
  {
    char i2[48], j2[48];
    js428_sym(i2, sizeof i2, nx_js428_push[2]);
    js428_sym(j2, sizeof j2, nx_js428_sched[2]);
    fprintf(f, "[js430] push x2=%s x3hi=%llx x3lo=%llx | sched x2=%s x3hi=%llx x3lo=%llx"
               " | push_arg0+0x40=%llx\n",
            i2,
            (unsigned long long)(nx_js428_push[3] >> 32),
            (unsigned long long)(nx_js428_push[3] & 0xffffffffu),
            j2,
            (unsigned long long)(nx_js428_sched[3] >> 32),
            (unsigned long long)(nx_js428_sched[3] & 0xffffffffu),
            (unsigned long long)((nx_js428_push[0] && !(nx_js428_push[0] & 7u) &&
                                  nx365_readable(nx_js428_push[0] + 0x40u, 8))
                                 ? *(volatile uint64_t *)(nx_js428_push[0] + 0x40u) : 0));
    /* #430: the object push was told to wake, and the callback word it calls
     * at +56 before queueing (0x121c790). */
    js428_words(f, "wakeobj", (uintptr_t)nx_js428_push[2], 14);
  }
  if (count > 0) {
    /* #429: #428 named the queue (push x0 == impl) but not the job. Unity's
     * push (libunity+0x121c744) indexes 64-byte job records from [queue+8] by
     * a 16-bit index, so push x1 should be such a record: its first words
     * hold the job function + user data. The queue header words at +128/+192
     * are the head/tail that push compares before it signals (0x121b7a0), and
     * impl+64 is the semaphore whose value decides if a worker ever wakes. */
    js428_words(f, "q", (uintptr_t)qptr, 12);
    js428_words(f, "impl", (uintptr_t)impl, 16);
    js428_words(f, "impl+0x80", (uintptr_t)impl + 0x80u, 8);
    js428_words(f, "impl+0xc0", (uintptr_t)impl + 0xc0u, 8);
    js428_words(f, "sem", (uintptr_t)impl + 64u, 12);
    js428_words(f, "qnode", (uintptr_t)q0, 16);
    js428_words(f, "job", (uintptr_t)nx_js428_push[1], 16);
    js428_words(f, "sjob", (uintptr_t)nx_js428_sched[1], 16);
    js428_words(f, "js2", (uintptr_t)js2, 8);
  }
  fflush(f);
}

/* #498: main-thread progress counters (object reads + il2cpp layout calls).
 * Used by the snoop freeze signature and wedge330 trigger 4 so a slow frame 0
 * that is still doing work is not killed. */
volatile unsigned nx_rd498_prog;
extern volatile unsigned nx495_build_seq;

static void *nx_jobsnoop_thread(void *arg) {
  (void)arg;
  while (!unity_mod.load_virtbase) sleep(1);
  const uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
  /* #248: the snoop thread no longer prints via debugPrintf. Test #247:
   * the snoop reported only ONCE in 10 min (should be ~120x at 5s
   * intervals) — and in the #247 retest it reported ZERO times — which
   * is consistent with debugPrintf wedging the thread (the same trap
   * that wedged the worker/waiter hook paths). So the snoop now writes
   * to its OWN file, sdmc:/switch/aota/snoop.log, with plain fprintf
   * on its own FILE* (no g_log_lock, no debugPrintf). This thread is
   * a wrapper pthread with proper TLS, so newlib file I/O works here
   * (unlike the game-created worker thread, whose TLS is zero). The
   * report now also carries wunlock = waiter188_unlock_n, the count
   * of jobs whose waiter reached the unlock bl (gpu_arena.c, #248) —
   * the unlock print itself is gone since #247, so this counter is
   * the only observable for the waiter reaching the unlock bl. The
   * user sends back BOTH debug.log and snoop.log after the test. */
  FILE *sf = fopen("sdmc:/switch/aota/snoop.log", "a");
  { pthread_t rt;
    if (pthread_create(&rt, NULL, nx_reg365_thread, (void *)ub) == 0)
      pthread_detach(rt); }
  /* #432: the freeze detector lives HERE, on the one thread that survived
   * every freeze. #431's stage words showed sentinel/alive2/wd/catcher all stop
   * being scheduled ~5-7 s in (stage 12/21/10, lifebeat frozen), so the stall
   * catcher can never reach its fault. This thread only needs to see the same
   * progress signature for 4 cycles (20 s) with frame <= 1: then it writes
   * diag432_dump_all() to snoop.log, flushes it, and faults -- creport carries
   * PC+stack for every thread even with our fs path dead. */
  uint64_t sig432 = 0;
  int same432 = 0, fired432 = 0, last_frame432 = -999, framelo432 = 0;
  for (;;) {
    void *qptr = *(void *volatile *)(ub + NX_JS_VA_QUEUE);
    unsigned flag = *(volatile uint8_t *)(ub + NX_JS_VA_FLAG);
    int32_t count = *(volatile int32_t *)(ub + NX_JS_VA_COUNT);
    void *js2 = *(void *volatile *)(ub + NX_JS_VA_JS2);
    void *pool0 = NULL, *pool1 = NULL, *pool2 = NULL, *impl = NULL;
    int stop = -1;
    uint64_t q0 = 0, s128 = 0, s192 = 0;
    if (qptr && ((uintptr_t)qptr & 0xFu) == 0) {
      uintptr_t q = (uintptr_t)qptr;
      q0    = *(volatile uint64_t *)(q + 0);
      pool0 = *(void *volatile *)(q + 8);
      pool1 = *(void *volatile *)(q + 16);
      pool2 = *(void *volatile *)(q + 24);
      impl  = *(void *volatile *)(q + 32);
      if (impl && ((uintptr_t)impl & 0xFu) == 0) {
        stop = *(volatile uint8_t *)((uintptr_t)impl + 76);
        s128 = *(volatile uint64_t *)((uintptr_t)impl + 128);
        s192 = *(volatile uint64_t *)((uintptr_t)impl + 192);
      }
    }
    /* #279: report the sampled-LR table (top 4 slots by count) as lrsmp=.
     * The tramp writes the table lock-free; aligned u64 loads are atomic,
     * a stale lr/count pair is acceptable for a diagnostic. The snoop
     * prints only 1-2 lines before dying (#277/#278), but the spin fires
     * ~334M times in the first 5s, so line 2 already carries ~5000
     * samples. Empty when no sample has landed yet. */
    char lrsmp[256]; lrsmp[0] = 0;
    {
      uint64_t lr[8], cnt[8];
      int used_[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      char *p = lrsmp;
      size_t rem = sizeof(lrsmp);
      for (int i = 0; i < 8; i++) { lr[i] = lock274_lr_table[2 * i]; cnt[i] = lock274_lr_table[2 * i + 1]; }
      for (int k = 0; k < 4; k++) {
        int best = -1;
        for (int i = 0; i < 8; i++)
          if (!used_[i] && cnt[i] && (best < 0 || cnt[i] > cnt[best])) best = i;
        if (best < 0) break;
        used_[best] = 1;
        int n = snprintf(p, rem, "%s%llx:%llu", k ? "," : "",
                         (unsigned long long)lr[best], (unsigned long long)cnt[best]);
        if (n < 0 || (size_t)n >= rem) break;
        p += n; rem -= (size_t)n;
      }
    }
    /* Build #285: periodic PC sample (diag_sample_all_pcs) + SDL device
     * status (audio_fmod_status) + queued bytes, on the snoop line.
     * The watchdog only dumps on stalls, but at ~1 FPS frames keep
     * advancing, so the lag cause was invisible; the pcs= list shows
     * where every thread spends its time. audst says whether the SDL
     * device is playing (1), paused (2), stopped (0), or never opened
     * (-1) -- test #284 showed the queue never drains. */
    char pcs[4096]; pcs[0] = 0;
    diag_sample_all_pcs(pcs, sizeof pcs);
    int audst = audio_fmod_status();
    uint32_t audq = audio_fmod_queued();
    /* Build #287: heap headroom on the lossless snoop line (see
     * mem287_heap_mb). Test #286 lost all [mem150] lines, so the FR
     * silent death could not be tied to heap exhaustion. */
    unsigned heap_used = 0, heap_free = 0;
    mem287_heap_mb(&heap_used, &heap_free);
    /* #494: main-thread il2cpp API counters (progress even when heap is flat). */
    unsigned a424_scene = 0, a424_img = 0;
    { extern void nx_api424_counts(unsigned *, unsigned *);
      nx_api424_counts(&a424_scene, &a424_img); }
    /* Build #290: mmap-arena usage on the lossless snoop line (see
     * mem290_arena_snap). Test #289 lost all [mem150] lines, so the
     * arena used/free/spill numbers were unanswerable. */
    unsigned marena_used = 0, marena_free = 0, marena_spill = 0;
    mem290_arena_snap(&marena_used, &marena_free, &marena_spill);
    /* Build #358: libunity's CPU-affinity filter word (VA 0x16fc950). -1 means
     * "use the classification mask as-is" (the healthy state); any other value
     * ANDs the big.LITTLE masks, so a stray 0x4 turns a 3-core report into
     * "1 big (mask: 0x4)". Logging it here says when the engine writes it. */
    uint32_t cpumask = *(volatile uint32_t *)(ub + 0x16fc950u);
    /* #431: this thread is the only channel that survived the #430 freeze, so
     * it now carries the RAM state of every other witness: their lifebeats and
     * the stage each one stopped at, plus where the debug.log flusher sits.
     * "lb= climbing, st= stuck at 11" means that witness is alive but blocked
     * inside one fs write; "lb= frozen" means the thread itself is gone. */
    char lb431[128]; lb431[0] = 0;
    { extern void diag431_beacons(char *, size_t); diag431_beacons(lb431, sizeof lb431); }
    /* #432: is ANYTHING in this process still moving? frame + job counters +
     * heap + produced/flushed bytes are read from RAM only, so this test keeps
     * working after the fs path dies. */
    {
      /* #494: ring/flush were in this signature and the shim's own futex log
       * spam changed them every cycle, so same_sig was always 0 in #493 and
       * only frame_still fired. The signature is now frame / job counters /
       * heap / main-thread il2cpp API counters only. */
      uint64_t s = (uint64_t)(unsigned)diag_frame_now() * 0x9e3779b97f4a7c15ull;
      s ^= (uint64_t)(unsigned)count * 0xc2b2ae3d27d4eb4full;
      s ^= (nx_push_count & 0xffffffffull) * 0x165667b19e3779f9ull;
      s ^= (nx_complete_count & 0xffffffffull) * 0x85ebca77c2b2ae63ull;
      s ^= (uint64_t)heap_used * 0x27d4eb2f165667c5ull;
      s ^= (uint64_t)a424_scene * 0x94d049bb133111ebull;
      s ^= (uint64_t)a424_img * 0xbf58476d1ce4e5b9ull;
      s ^= (uint64_t)nx495_build_seq * 0xd6e8feb86659fd93ull;
      s ^= (uint64_t)nx_rd498_prog * 0xa0761d6478bd642full;
      int fr = diag_frame_now();
      if (fr == last_frame432) framelo432++; else { framelo432 = 0; last_frame432 = fr; }
      if (s == sig432) same432++; else { same432 = 0; sig432 = s; }
      /* #435: #434 never reached this point: it needs 8 snoop cycles (5 s
       * each = 40 s) with a frozen frame, and the whole process stopped being
       * scheduled inside cycle 8 -- the dump missed the wall by one cycle.
       * 3 cycles (15 s) of a frame that will not move past 1 is already far
       * beyond any legitimate load, so fire there. */
      /* #436: #434 stopped at snoop cycle 8 and #435 at cycle 4, so a detector
       * that needs framelo432 >= 3 (cycle 5, because the 0->1 frame change
       * resets the counter once) is still one cycle too late. Frame 1 that
       * lives through TWO snoop samples (~10 s) is already the wall: none of
       * #429..#435 ever returned from frame 1. Fire at framelo432 >= 1 (or
       * same432 >= 1) so the dump runs inside cycle 3.
       * #451: that was too eager. In #450 the detector fired at frame_still=1
       * (~5-10 s into frame 0) while the log shows active work right up to
       * that moment (rmw450 loads success, apk reads, vsync bumps=420). Frame 0
       * is a legitimate multi-second load (see #434: ~11 s). Require 4 stalled
       * snoop cycles (~20 s) before faulting; the 45 s stall catcher remains
       * the final backstop. */
      /* #456 lowered frame 1 to 2 samples, but test #456 showed the loader
       * was still actively doing resource lookups (our own 250 ms rs456 wait
       * had slowed it down) when the detector fired.  #457: give frame 1
       * 6 stalled samples (~30 s) so a slow legitimate load can finish;
       * the 45 s stall catcher stays the backstop.  Frame 0 keeps 4.
       * #472: test #471 froze at frame 1 with a completely identical snoop
       * signature (frame/count/push/heap/flush seq unchanged) from cycle 3 on,
       * yet the run ended at cycle 7 before same432 reached 6, so no dump and
       * no creport were written.  same432 >= 3 (~15 s of TOTAL producer
       * silence, not just an unmoving frame) is already the wall; fire there
       * so the dump + live pc + creport land while the freeze still holds. */
      /* #488: #486/#487 were killed at frame=1 after only ~20 s (4 snoop
       * cycles) while the main thread was still loading (last logged work:
       * InputSystem.InputActionState; creport main PC libunity+0xe344c4).
       * #485 reached the layout-mismatch warnings only after ~20 s.  Give
       * frame 1 up to 40 s (8 cycles) before the freeze dump/fault. */
      /* #494: #493 showed the main thread was still resolving classes during
       * frame 1 (#99..#112 in the ring) when #488's 40 s frame_still killed it;
       * same_sig was useless because ring/flush churned. Frame 1 now gets 60 s
       * of truly flat progress (same432 >= 12) or 120 s of unmoving frame
       * (framelo432 >= 24); the 45 s stall catcher stays as a backstop. */
      /* #500: #499 reached frame 1 and made real progress the whole time
       * (all 198 object reads complete, 0 SHORT, 0 layout warnings) but the
       * frame-1 timer `framelo432 >= 24` (120 s) fired anyway while
       * same_sig was only 1 — the 1.5 s fallback waits make frame 1 load
       * simply take longer.  Frame 1 now also needs the progress signature to
       * be flat (same432 >= 6, ~30 s) before the frame timer can fire; 60 s of
       * total flatness (same432 >= 12) still fires on its own, and the wedge
       * trigger 4 (frame idle 90 s + progress flat 30 s) is the backstop. */
      if (!fired432 && ((fr == 1 && (same432 >= 12 ||
                                     (framelo432 >= 24 && same432 >= 6))) ||
                        (fr <= 0 && same432 >= 4 && framelo432 >= 4))) {
        fired432 = 1;
        if (sf) {
          fprintf(sf, "[d432] FROZEN: frame=%d same_sig=%d frame_still=%d "
                      "count=%d push=%llu compl=%llu heap=%u/%u ring=%lu flush=%lu drop=%lu "
                      "prog=%u seq=%u\n",
                  fr, same432, framelo432, (int)count,
                  (unsigned long long)nx_push_count,
                  (unsigned long long)nx_complete_count, heap_used, heap_free,
                  log_ring_queued(), log_flush_seq(), log_dropped_lines(),
                  (unsigned)nx_rd498_prog, (unsigned)nx495_build_seq);
          /* #489: the debug.log flusher stopped before the freeze in #486-#488
           * (fl=2,<short> frozen, 20-36 KB queued, drop=0), so the tail of the
           * run is still in the RAM ring.  Copy it to snoop.log, which this
           * thread can still write. */
          /* #520: late loading-manager state into the ring before the dump. */
          { extern void nx_mgr520_dump(const char *); nx_mgr520_dump("frozen"); }
          /* #522: fixed frame-1 init-loop counters and registry state. */
          { extern void nx_pat522_dump(FILE *); nx_pat522_dump(sf); }
          { extern void log_dump_pending(FILE *); log_dump_pending(sf); }
          /* #472: write the pause-free dump FIRST (pure RAM reads, cannot
           * wedge), then the live pc sample (pauses main).  #437 lost the
           * whole dump when the pause path stopped mid-way; this order keeps
           * the thread list and stacks even if the pause does not return. */
          { extern void diag432_dump_all(FILE *); diag432_dump_all(sf); }
          /* #484: #483's snoop.log ends right after this dump, with no [d434]
           * lines and no creport: diag434_live_pc (pauses main thread and the
           * PreloadManager thread) never returned.  Fault directly here so the
           * creport always lands; the pause-based live pc is not worth losing
           * the fault. */
          /* #496: #495's freeze dump shows every thread fs=00('') at FROZEN
           * (nothing inside an fs request), and the pause-free stack scan
           * cannot tell live from stale frames (the creport SP is stale).
           * diag434_live_pc now checks fs first, stops the main thread ONCE,
           * copies pc/lr/sp/regs + the live stack words into locals, resumes,
           * and only then writes them; keep the fault right after it. */
          /* #500: #499 re-tested diag434_live_pc (which pauses the main
           * thread) and the log stopped right after the thread list with no
           * [d434] line and no creport — the pause wedged the process again,
           * exactly like #483.  Never pause here: dump, flush, fault. */
          fprintf(sf, "[d432] faulting now (live pc skipped, #500)\n");
          fflush(sf);
        }
        { extern void diag432_fault(unsigned long);
          diag432_fault((unsigned long)((same432 & 0xff) | ((framelo432 & 0xff) << 8))); }
      }
    }
    unsigned fl431st = 0; long fl431last = 0;
    { extern void log431_flusher(unsigned *, long *); log431_flusher(&fl431st, &fl431last); }
    /* #433: how much CPU the futex poll loop burns. poll= climbing fast with
     * slow= still 0 means every waiter still yield-spins (starvation); slow=
     * climbing means proven-idle waits now sleep 1 ms instead. */
    extern unsigned long fx433_poll_iterations(void);
    extern unsigned long fx433_slow_iterations(void);
    if (sf) {
      fprintf(sf, "[snoop] qptr=%p flag=%u count=%d js2=%p q0=%llx pools=%p/%p/%p impl=%p stop=%d s128=%llx s192=%llx push=%llu sched=%llu compl=%llu wunlock=%u start251=%u w183=%u lspin=%u lmtx=%p ltid=%u l274id=%u l274tp=%u u277tp=%u n280=%u lrsmp=%s pcs=%s audst=%d audq=%u heap=%u/%u marena=%u/%u/%u cpumask=%x %s fl=%u,%ld poll=%lu slow=%lu drop=%lu pend=%lu\n",
              qptr, flag, (int)count, js2,
              (unsigned long long)q0, pool0, pool1, pool2, impl, stop,
              (unsigned long long)s128, (unsigned long long)s192,
              (unsigned long long)nx_push_count,
              (unsigned long long)nx_sched_count,
              (unsigned long long)nx_complete_count,
              waiter188_unlock_n, start251_n, worker183_n, waiter220_n, (void *)waiter220_last_mtx, waiter220_last_tid, lock274_fires_id, lock274_fires_tp, unlock277_fires_tp, lock280_null_n, lrsmp, pcs, audst, (unsigned)audq, heap_used, heap_free, marena_used, marena_free, marena_spill,               (unsigned)cpumask, lb431, fl431st, fl431last,
              fx433_poll_iterations(), fx433_slow_iterations(), log_dropped_lines(),
              log_ring_pending());
      fprintf(sf, "[d494] api424 scene=%u img=%u frame=%d count=%d push=%llu compl=%llu heap=%u/%u fsq=%lu fl=%u,%ld drop=%lu\n",
              a424_scene, a424_img, (int)diag_frame_now(), (int)count,
              (unsigned long long)nx_push_count,
              (unsigned long long)nx_complete_count, heap_used, heap_free,
              log_flush_seq(), fl431st, fl431last, log_dropped_lines());
      fflush(sf);
      /* #522: periodic counters of the frame-1 init loop. */
      { extern void nx_pat522_dump(FILE *); nx_pat522_dump(sf); }
      /* #310: failed svcArbitrateLock records (bss, written by the lock
       * tramp without any I/O) are printed here, on this thread, which has
       * never wedged on the file path. */
      { extern void arb310_dump(FILE *f); arb310_dump(sf); }
      /* #334: the lock-path records moved off write() -- that write recursed
       * through fsdev back into the lock hook and ran a game thread's 4 MB
       * stack into its guard page in #333. They are bss now and print here. */
      { extern void lock292_dump(FILE *f); lock292_dump(sf); }
      { extern void mutex179_dump(FILE *f); mutex179_dump(sf); }
      /* #376: every nvmap create Mesa asked for, with its size and the heap
       * headroom at that moment (a request that never returned is marked). */
      { extern void nv376_dump(FILE *f); nv376_dump(sf); }
      /* #311: NULL message-registry entries skipped by the loop trampoline. */
      { extern void msg311_dump(FILE *f); msg311_dump(sf); }
      /* #315: NULL registry slots compacted just before the introsort. */
      { extern void msg315_dump(FILE *f); msg315_dump(sf); }
      { extern void msg364_dump(FILE *f); msg364_dump(sf); }
      { extern void es370_dump(FILE *f); es370_dump(sf); }
      /* #369: is the mapped il2cpp metadata still byte-identical? */
      md369_dump(sf);
      /* #402: main thread's call chain, read from its stack without pausing
       * it (pause would risk wedging fsdev, #304). */
      diag402_dump(sf);
      /* #426: same scan for EVERY engine thread stack we handed out, plus the
       * fake-futex slots that still have waiters. Together they say which
       * thread sleeps where and whether its wakeup was lost. */
      diag426_dump(sf);
      { extern void futex_dump_slots(FILE *f); futex_dump_slots(sf); }
      /* #428/#429: which job is still pending in the frozen queue. */
      js428_dump(sf, qptr, count, impl, js2, q0);
    }
    sleep(5);
  }
  return NULL;
}

static void nx_jobsnoop_start(void) {
  static int started;
  if (started) return;
  started = 1;
  pthread_t th;
  if (pthread_create(&th, NULL, nx_jobsnoop_thread, NULL) == 0)
    pthread_detach(th);
  debugPrintf("[boot] #119 jobsnoop active\n");
}

/* Build #120: verify-first install of the entry counters above. Writes go
 * through so_patch_code, the same write+cache-flush path as every other
 * nx_patch_libunity patch. A target whose prologue words differ from the
 * capstone-verified expectations (different libunity build) is skipped with
 * a loud log and left byte-identical. */
#define NX_JC_VA_PUSH      0x121c744u
#define NX_JC_VA_SCHEDULE  0x1219f18u
#define NX_JC_VA_COMPLETE  0x121ac18u

static void nx_jobcount_hook(uintptr_t ub, uint32_t va, const char *name,
                             void *tramp, volatile uint64_t *ret_slot,
                             const uint32_t expect[4]) {
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + va + 4u * (uint32_t)i);
  if (memcmp(cur, expect, sizeof cur) != 0) {
    debugPrintf("[jobcount] SKIP %s: prologue mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                name, cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  *ret_slot = ub + va + 16;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)tramp,
    (uint32_t)((uintptr_t)tramp >> 32),
  };
  so_patch_code((void *)(ub + va), patch, sizeof patch);
  debugPrintf("[jobcount] hooked %s @ %p\n", name, (void *)(ub + va));
}

static void nx_jobcount_install(uintptr_t ub) {
  static const uint32_t exp_push[4]     = { 0xa9ba7bfd, 0xa9016ffc, 0xa90267fa, 0xa9035ff8 };
  static const uint32_t exp_sched[4]    = { 0xd10283ff, 0xa9056ffe, 0xa90667fa, 0xa9075ff8 };
  static const uint32_t exp_complete[4] = { 0xd10383ff, 0xa9087bfd, 0xa9096ffc, 0xa90a67fa };
  nx_jobcount_hook(ub, NX_JC_VA_PUSH,     "push",     (void *)nx_tramp_push,     &nx_ret_push,     exp_push);
  nx_jobcount_hook(ub, NX_JC_VA_SCHEDULE, "schedule", (void *)nx_tramp_schedule, &nx_ret_sched,    exp_sched);
  nx_jobcount_hook(ub, NX_JC_VA_COMPLETE, "complete", (void *)nx_tramp_complete, &nx_ret_complete, exp_complete);
  debugPrintf("[boot] #120 job counters active\n");
}

/* Build #521: the #520 creport (Threads[00], tid 20182) gave the first live
 * main-thread PC since the loading-manager wait ended: PC libunity+0xe344c4
 * (entry+4 of 0xe344c0), LR libunity+0xe33b78 (return from `bl 0xe344c0` at
 * 0xe33b74 in 0xe33aec), SP 0x8363e6bd0. 0xe33aec is a run-once initializer
 * guarded by the byte at libunity VA 0x17966f8? no: 0x1796000+1800 = 0x1796708
 * (exit at 0xe34308 when set). It calls 0xe345d0 on three globals (base+
 * 0x17966e0/e8/f0), checks the object at base+0x17966f8, calls 0xe344c0 on
 * the list object at base+0x17b1ef0, walks the list at [0x10d3824()+13536],
 * then does hash-map inserts via 0xe34674, 0xe34328 and 0xe3a3b0. Main's
 * stack was byte-identical for the last 5 snoop cycles (25 s) and main was
 * in no futex slot. Count entries into these functions and the 0xe344c0
 * list iteration (loop head 0xe34508), and dump the registry words + list
 * object at FROZEN and on every snoop cycle. */
volatile uint64_t nx_p521_cnt[6], nx_p521_a0_521[6], nx_p521_a1_521[6];
volatile uint64_t nx_ret_521_e33aec, nx_ret_521_loop, nx_ret_521_e38708,
                  nx_ret_521_e3a3b0, nx_ret_521_e34328, nx_ret_521_e34674;
#define P521_ENTRY_TRAMP(NAME, IDXSTR, DISP_ASM) \
  __attribute__((naked)) static void nx_tramp_521_##NAME(void) { \
    __asm__ volatile( \
      "adrp x16, nx_p521_cnt\n" \
      "add x16, x16, :lo12:nx_p521_cnt\n" \
      "add x16, x16, #" IDXSTR "\n" \
      ".Lp521inc_" #NAME ":\n" \
      "ldaxr x17, [x16]\n" \
      "add x17, x17, #1\n" \
      "stlxr w15, x17, [x16]\n" \
      "cbnz w15, .Lp521inc_" #NAME "\n" \
      "stp x0, x30, [x16, #8]\n" \
      DISP_ASM \
      "adrp x16, nx_ret_521_" #NAME "\n" \
      "ldr x16, [x16, :lo12:nx_ret_521_" #NAME "]\n" \
      "br x16\n" \
    ); \
  }
P521_ENTRY_TRAMP(e33aec, "0",
  "sub sp, sp, #0xb0\n"
  "stp x29, x30, [sp, #80]\n"
  "stp x28, x27, [sp, #96]\n"
  "stp x26, x25, [sp, #112]\n")
P521_ENTRY_TRAMP(e38708, "48",
  "sub sp, sp, #0x60\n"
  "stp x30, x23, [sp, #48]\n"
  "stp x22, x21, [sp, #64]\n"
  "stp x20, x19, [sp, #80]\n")
P521_ENTRY_TRAMP(e3a3b0, "72",
  "sub sp, sp, #0x60\n"
  "stp x30, x23, [sp, #48]\n"
  "stp x22, x21, [sp, #64]\n"
  "stp x20, x19, [sp, #80]\n")
P521_ENTRY_TRAMP(e34328, "96",
  "str x30, [sp, #-48]!\n"
  "stp x22, x21, [sp, #16]\n"
  "stp x20, x19, [sp, #32]\n"
  "ldr x8, [x0, #16]\n")
P521_ENTRY_TRAMP(e34674, "120",
  "sub sp, sp, #0x40\n"
  "stp x30, x1, [sp, #32]\n"
  "stp x20, x19, [sp, #48]\n"
  "ldr w9, [x0, #48]\n")
__attribute__((naked)) static void nx_tramp_521_loop(void) {
  __asm__ volatile(
    "adrp x16, nx_p521_cnt\n"
    "add x16, x16, :lo12:nx_p521_cnt\n"
    "add x16, x16, #24\n"
    ".Lp521inc_loop:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lp521inc_loop\n"
    "stp x21, x19, [x16, #8]\n"
    "ldr x9, [x19, #8]\n"
    "add x9, x9, x21, lsl #4\n"
    "ldp x0, x9, [x9]\n"
    "ldr w10, [x0, #48]\n"
    "adrp x16, nx_ret_521_loop\n"
    "ldr x16, [x16, :lo12:nx_ret_521_loop]\n"
    "br x16\n"
  );
}
static void nx_pat521_hook(uintptr_t ub, uint32_t va, const char *name,
                           void *tramp, volatile uint64_t *ret_slot,
                           const uint32_t expect[4]) {
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + va + 4u * (uint32_t)i);
  if (memcmp(cur, expect, sizeof cur) != 0) {
    debugPrintf("[p521] SKIP %s: prologue mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                name, cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  *ret_slot = ub + va + 16;
  uint32_t patch[4] = {
    0x58000050u, 0xd61f0200u,
    (uint32_t)(uintptr_t)tramp, (uint32_t)((uintptr_t)tramp >> 32),
  };
  so_patch_code((void *)(ub + va), patch, sizeof patch);
  debugPrintf("[p521] hooked %s @ %p\n", name, (void *)(ub + va));
}
static void nx_pat521_install(uintptr_t ub) {
  static const uint32_t exp_aec[4]  = { 0xd102c3ff, 0xa9057bfd, 0xa9066ffc, 0xa90767fa };
  static const uint32_t exp_loop[4] = { 0xf9400669, 0x8b151129, 0xa9402520, 0xb940300a };
  static const uint32_t exp_h1[4]   = { 0xd10183ff, 0xa9035ffe, 0xa90457f6, 0xa9054ff4 };
  static const uint32_t exp_h2[4]   = { 0xf81d0ffe, 0xa90157f6, 0xa9024ff4, 0xf9400808 };
  static const uint32_t exp_h3[4]   = { 0xd10103ff, 0xa90207fe, 0xa9034ff4, 0xb9403009 };
  nx_pat521_hook(ub, 0xe33aecu, "e33aec", (void *)nx_tramp_521_e33aec, &nx_ret_521_e33aec, exp_aec);
  nx_pat521_hook(ub, 0xe34508u, "loop", (void *)nx_tramp_521_loop, &nx_ret_521_loop, exp_loop);
  nx_pat521_hook(ub, 0xe38708u, "e38708", (void *)nx_tramp_521_e38708, &nx_ret_521_e38708, exp_h1);
  nx_pat521_hook(ub, 0xe3a3b0u, "e3a3b0", (void *)nx_tramp_521_e3a3b0, &nx_ret_521_e3a3b0, exp_h1);
  nx_pat521_hook(ub, 0xe34328u, "e34328", (void *)nx_tramp_521_e34328, &nx_ret_521_e34328, exp_h2);
  nx_pat521_hook(ub, 0xe34674u, "e34674", (void *)nx_tramp_521_e34674, &nx_ret_521_e34674, exp_h3);
}
void nx_pat521_dump(FILE *f) {
  if (!f) return;
  uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
  fprintf(f, "[p521] cnt aec=%llu aec_arg=%llx aec_lr=%llx loop=%llu loop_idx=%llu loop_list=%llx "
             "e387=%llu e3a3=%llu e343=%llu e346=%llu\n",
          (unsigned long long)nx_p521_cnt[0], (unsigned long long)nx_p521_a0_521[0],
          (unsigned long long)nx_p521_a1_521[0], (unsigned long long)nx_p521_cnt[1],
          (unsigned long long)nx_p521_a0_521[1], (unsigned long long)nx_p521_a1_521[1],
          (unsigned long long)nx_p521_cnt[2], (unsigned long long)nx_p521_cnt[3],
          (unsigned long long)nx_p521_cnt[4], (unsigned long long)nx_p521_cnt[5]);
  if (!ub) return;
  uint64_t w[6] = { 0, 0, 0, 0, 0, 0 };
  uintptr_t rva = ub + 0x17966e0u;
  if (nx365_readable(rva, sizeof w)) {
    for (int i = 0; i < 6; i++) w[i] = *(volatile uint64_t *)(rva + 8u * (uintptr_t)i);
    fprintf(f, "[p521] reg g1760=%llx g1768=%llx g1776=%llx g1784=%llx w1808=%llx guard1800=%llx\n",
            (unsigned long long)w[0], (unsigned long long)w[1],
            (unsigned long long)w[2], (unsigned long long)w[3],
            (unsigned long long)w[4], (unsigned long long)w[5]);
  } else fprintf(f, "[p521] reg unreadable @ %p\n", (void *)rva);
  for (int i = 0; i < 4; i++) {
    uintptr_t o = (uintptr_t)w[i];
    if (!o || !nx365_readable(o, 0x40)) continue;
    char b[160]; int n = 0;
    for (int k = 0; k < 5; k++) {
      uint64_t v = *(volatile uint64_t *)(o + 8u * (uintptr_t)k);
      n += snprintf(b + n, sizeof b - (size_t)n, " %llx", (unsigned long long)v);
    }
    fprintf(f, "[p521] obj%d %p:%s\n", i, (void *)o, b);
  }
  uintptr_t x0 = ub + 0x17b1ef0u;
  if (nx365_readable(x0, 0x40)) {
    char b[160]; int n = 0;
    for (int k = 0; k < 8; k++) {
      uint64_t v = *(volatile uint64_t *)(x0 + 8u * (uintptr_t)k);
      n += snprintf(b + n, sizeof b - (size_t)n, " %llx", (unsigned long long)v);
    }
    fprintf(f, "[p521] x0obj %p:%s\n", (void *)x0, b);
    uint64_t arr = *(volatile uint64_t *)(x0 + 8), cnt = *(volatile uint64_t *)(x0 + 16);
    if (arr && cnt && cnt < 100000 && nx365_readable((uintptr_t)arr, 16 * 4)) {
      uint64_t lim = cnt > 4 ? 4 : cnt;
      for (uint64_t k = 0; k < lim; k++) {
        uint64_t e0 = *(volatile uint64_t *)((uintptr_t)arr + 16 * k);
        uint64_t e1 = *(volatile uint64_t *)((uintptr_t)arr + 16 * k + 8);
        fprintf(f, "[p521] x0item[%llu]=%llx,%llx\n", (unsigned long long)k,
                (unsigned long long)e0, (unsigned long long)e1);
      }
    } else fprintf(f, "[p521] x0list arr=%llx cnt=%llu (not read)\n", (unsigned long long)arr, (unsigned long long)cnt);
  }
  fflush(f);
}
/* Build #522: #521's counters were mis-indexed (the saved x0/x30 at [cnt+8]
 * overwrote the next counters, and byte offsets 48..120 fell outside cnt[6]
 * into the a0/a1 arrays), so the huge "loop"/"e387" values were actually
 * x0=0x3dce9798 and LR=libunity+0xe34410 saved at the single 0xe33aec entry.
 * What #521 proved: 0xe33aec ran exactly once, called from 0xe34408/0xe3440c
 * right at the frame-1 transition, and main never returned from it. #520 and
 * #521 creport agree: main PC=libunity+0xe344c4 (cbz x8 at entry of
 * 0xe344c0), LR=libunity+0xe33b78 (return from bl at 0xe33b74), X8=0xe,
 * X0=libunity+0x17c1ef0 (the #521 dump read 0x17b1ef0, one page low).
 * X19=heap object (0xcdc173010 in #521) is the object from 0x10d3824();
 * 0xe33aec walks [x19+13536] for [x19+13552] entries at 0xe33b8c..0xe33ba4
 * and calls 0xe344c0 per entry. An entry with count [x0+16]==0 takes the
 * cbz at 0xe344c4 and never reaches loop head 0xe34508 -- which is why the
 * #521 loop/e387 counters stayed 0 while the stack stayed identical: main
 * spins in the 0xe33b8c list walk. #522: fixed counters/storage, dumps the
 * real object ub+0x17c1ef0 and the caller object [x19+13536]/[+13552] + array
 * head, and hooks 0xe344c0 itself with a veneer that replays ldr x8,[x0,#16]
 * then branches to 0xe345cc (count==0) or sub/str + 0xe344d0 (body), counting
 * every call and saving x0/x30/x19/x22. All hooks verify-first. */
volatile uint64_t nx_p522_cnt[8];
volatile uint64_t nx_p522_v[32];
volatile uint64_t nx_p522_null;
volatile uint64_t nx_p522_nv[8];
volatile uint64_t nx_ret_522_c40_z, nx_ret_522_c40_b, nx_ret_522_e33aec,
                  nx_ret_522_loop, nx_ret_522_e38708, nx_ret_522_e3a3b0,
                  nx_ret_522_e34328, nx_ret_522_e34674;
#define P522_ENTRY_TRAMP(NAME, CNT, VOFF, DISP_ASM) \
  __attribute__((naked)) static void nx_tramp_522_##NAME(void) { \
    __asm__ volatile( \
      "adrp x16, nx_p522_cnt\n" \
      "add x16, x16, :lo12:nx_p522_cnt\n" \
      "add x16, x16, #" CNT "\n" \
      ".Lp522c_" #NAME ":\n" \
      "ldaxr x17, [x16]\n" \
      "add x17, x17, #1\n" \
      "stlxr w15, x17, [x16]\n" \
      "cbnz w15, .Lp522c_" #NAME "\n" \
      "adrp x16, nx_p522_v\n" \
      "add x16, x16, :lo12:nx_p522_v\n" \
      "add x16, x16, #" VOFF "\n" \
      "stp x0, x30, [x16]\n" \
      "stp x19, x22, [x16, #16]\n" \
      DISP_ASM \
      "adrp x16, nx_ret_522_" #NAME "\n" \
      "ldr x16, [x16, :lo12:nx_ret_522_" #NAME "]\n" \
      "br x16\n" \
    ); \
  }
P522_ENTRY_TRAMP(e33aec, "16", "64",
  "sub sp, sp, #0xb0\n"
  "stp x29, x30, [sp, #80]\n"
  "stp x28, x27, [sp, #96]\n"
  "stp x26, x25, [sp, #112]\n")
P522_ENTRY_TRAMP(e38708, "32", "128",
  "sub sp, sp, #0x60\n"
  "stp x30, x23, [sp, #48]\n"
  "stp x22, x21, [sp, #64]\n"
  "stp x20, x19, [sp, #80]\n")
P522_ENTRY_TRAMP(e3a3b0, "40", "160",
  "sub sp, sp, #0x60\n"
  "stp x30, x23, [sp, #48]\n"
  "stp x22, x21, [sp, #64]\n"
  "stp x20, x19, [sp, #80]\n")
P522_ENTRY_TRAMP(e34328, "48", "192",
  "str x30, [sp, #-48]!\n"
  "stp x22, x21, [sp, #16]\n"
  "stp x20, x19, [sp, #32]\n"
  "ldr x8, [x0, #16]\n")
P522_ENTRY_TRAMP(e34674, "56", "224",
  "sub sp, sp, #0x40\n"
  "stp x30, x1, [sp, #32]\n"
  "stp x20, x19, [sp, #48]\n"
  "ldr w9, [x0, #48]\n")
__attribute__((naked)) static void nx_tramp_522_loop(void) {
  __asm__ volatile(
    "adrp x16, nx_p522_cnt\n"
    "add x16, x16, :lo12:nx_p522_cnt\n"
    "add x16, x16, #24\n"
    ".Lp522l_inc:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lp522l_inc\n"
    "adrp x16, nx_p522_v\n"
    "add x16, x16, :lo12:nx_p522_v\n"
    "add x16, x16, #96\n"
    "stp x21, x19, [x16]\n"
    "ldr x9, [x19, #8]\n"
    "add x9, x9, x21, lsl #4\n"
    "ldp x0, x9, [x9]\n"
    "ldr w10, [x0, #48]\n"
    "stp x0, x9, [x16, #16]\n"
    "adrp x16, nx_ret_522_loop\n"
    "ldr x16, [x16, :lo12:nx_ret_522_loop]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_522_c40(void) {
  __asm__ volatile(
    "adrp x16, nx_p522_cnt\n"
    "add x16, x16, :lo12:nx_p522_cnt\n"
    ".Lp522a_inc:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lp522a_inc\n"
    "adrp x16, nx_p522_v\n"
    "add x16, x16, :lo12:nx_p522_v\n"
    "stp x0, x30, [x16]\n"
    "stp x19, x22, [x16, #16]\n"
    "cbnz x0, .Lp522a_xok\n"
    "adrp x16, nx_p522_null\n"
    "add x16, x16, :lo12:nx_p522_null\n"
    ".Lp522a_ninc:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lp522a_ninc\n"
    "adrp x16, nx_p522_nv\n"
    "add x16, x16, :lo12:nx_p522_nv\n"
    "stp x19, x22, [x16]\n"
    "stp x0, x30, [x16, #16]\n"
    "ret\n"
    ".Lp522a_xok:\n"
    "ldr x8, [x0, #16]\n"
    "cbnz x8, .Lp522a_body\n"
    "adrp x16, nx_ret_522_c40_z\n"
    "ldr x16, [x16, :lo12:nx_ret_522_c40_z]\n"
    "br x16\n"
    ".Lp522a_body:\n"
    "adrp x16, nx_p522_cnt\n"
    "add x16, x16, :lo12:nx_p522_cnt\n"
    "add x16, x16, #8\n"
    ".Lp522a_binc:\n"
    "ldaxr x17, [x16]\n"
    "add x17, x17, #1\n"
    "stlxr w15, x17, [x16]\n"
    "cbnz w15, .Lp522a_binc\n"
    "adrp x16, nx_p522_v\n"
    "add x16, x16, :lo12:nx_p522_v\n"
    "add x16, x16, #32\n"
    "stp x0, x30, [x16]\n"
    "stp x19, x22, [x16, #16]\n"
    "sub sp, sp, #0x80\n"
    "str x30, [sp, #48]\n"
    "adrp x16, nx_ret_522_c40_b\n"
    "ldr x16, [x16, :lo12:nx_ret_522_c40_b]\n"
    "br x16\n"
  );
}
static void nx_pat522_hook(uintptr_t ub, uint32_t va, const char *name,
                           void *tramp, volatile uint64_t *ret_slot,
                           const uint32_t expect[4]) {
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + va + 4u * (uint32_t)i);
  if (memcmp(cur, expect, sizeof cur) != 0) {
    debugPrintf("[p522] SKIP %s: prologue mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                name, cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  *ret_slot = ub + va + 16;
  uint32_t patch[4] = {
    0x58000050u, 0xd61f0200u,
    (uint32_t)(uintptr_t)tramp, (uint32_t)((uintptr_t)tramp >> 32),
  };
  so_patch_code((void *)(ub + va), patch, sizeof patch);
  debugPrintf("[p522] hooked %s @ %p\n", name, (void *)(ub + va));
}
static void nx_pat522_install(uintptr_t ub) {
  static const uint32_t exp_aec[4]  = { 0xd102c3ff, 0xa9057bfd, 0xa9066ffc, 0xa90767fa };
  static const uint32_t exp_loop[4] = { 0xf9400669, 0x8b151129, 0xa9402520, 0xb940300a };
  static const uint32_t exp_h1[4]   = { 0xd10183ff, 0xa9035ffe, 0xa90457f6, 0xa9054ff4 };
  static const uint32_t exp_h2[4]   = { 0xf81d0ffe, 0xa90157f6, 0xa9024ff4, 0xf9400808 };
  static const uint32_t exp_h3[4]   = { 0xd10103ff, 0xa90207fe, 0xa9034ff4, 0xb9403009 };
  static const uint32_t exp_c40[4]  = { 0xf9400808, 0xb4000848, 0xd10203ff, 0xf9001bfe };
  nx_pat522_hook(ub, 0xe33aecu, "e33aec", (void *)nx_tramp_522_e33aec, &nx_ret_522_e33aec, exp_aec);
  nx_pat522_hook(ub, 0xe34508u, "loop", (void *)nx_tramp_522_loop, &nx_ret_522_loop, exp_loop);
  nx_pat522_hook(ub, 0xe38708u, "e38708", (void *)nx_tramp_522_e38708, &nx_ret_522_e38708, exp_h1);
  nx_pat522_hook(ub, 0xe3a3b0u, "e3a3b0", (void *)nx_tramp_522_e3a3b0, &nx_ret_522_e3a3b0, exp_h1);
  nx_pat522_hook(ub, 0xe34328u, "e34328", (void *)nx_tramp_522_e34328, &nx_ret_522_e34328, exp_h2);
  nx_pat522_hook(ub, 0xe34674u, "e34674", (void *)nx_tramp_522_e34674, &nx_ret_522_e34674, exp_h3);
  {
    uint32_t cur[4];
    for (int i = 0; i < 4; i++)
      cur[i] = *(volatile uint32_t *)(ub + 0xe344c0u + 4u * (uint32_t)i);
    if (memcmp(cur, exp_c40, sizeof cur) != 0) {
      debugPrintf("[p522] SKIP e344c0: prologue mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                  cur[0], cur[1], cur[2], cur[3]);
    } else {
      nx_ret_522_c40_z = ub + 0xe345ccu;
      nx_ret_522_c40_b = ub + 0xe344d0u;
      void *tramp = (void *)nx_tramp_522_c40;
      uint32_t patch[4] = {
        0x58000050u, 0xd61f0200u,
        (uint32_t)(uintptr_t)tramp, (uint32_t)((uintptr_t)tramp >> 32),
      };
      so_patch_code((void *)(ub + 0xe344c0u), patch, sizeof patch);
      debugPrintf("[p522] hooked e344c0 @ %p\n", (void *)(ub + 0xe344c0u));
    }
  }
}
void nx_pat522_dump(FILE *f) {
  if (!f) return;
  uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
  fprintf(f, "[p522] cnt c40=%llu body=%llu aec=%llu loop=%llu e387=%llu e3a3=%llu e343=%llu e346=%llu\n",
          (unsigned long long)nx_p522_cnt[0], (unsigned long long)nx_p522_cnt[1],
          (unsigned long long)nx_p522_cnt[2], (unsigned long long)nx_p522_cnt[3],
          (unsigned long long)nx_p522_cnt[4], (unsigned long long)nx_p522_cnt[5],
          (unsigned long long)nx_p522_cnt[6], (unsigned long long)nx_p522_cnt[7]);
  fprintf(f, "[p522] c40  item=%llx lr=%llx x19=%llx x22=%llx\n",
          (unsigned long long)nx_p522_v[0], (unsigned long long)nx_p522_v[1],
          (unsigned long long)nx_p522_v[2], (unsigned long long)nx_p522_v[3]);
  fprintf(f, "[p522] body item=%llx lr=%llx x19=%llx x22=%llx\n",
          (unsigned long long)nx_p522_v[4], (unsigned long long)nx_p522_v[5],
          (unsigned long long)nx_p522_v[6], (unsigned long long)nx_p522_v[7]);
  fprintf(f, "[p522] aec  x0=%llx lr=%llx x19=%llx x22=%llx\n",
          (unsigned long long)nx_p522_v[8], (unsigned long long)nx_p522_v[9],
          (unsigned long long)nx_p522_v[10], (unsigned long long)nx_p522_v[11]);
  fprintf(f, "[p522] loop idx=%llx list=%llx item=%llx w=%llx\n",
          (unsigned long long)nx_p522_v[12], (unsigned long long)nx_p522_v[13],
          (unsigned long long)nx_p522_v[14], (unsigned long long)nx_p522_v[15]);
  fprintf(f, "[p522] null n=%llu x19=%llx x22=%llx x0=%llx lr=%llx\n",
          (unsigned long long)nx_p522_null,
          (unsigned long long)nx_p522_nv[0], (unsigned long long)nx_p522_nv[1],
          (unsigned long long)nx_p522_nv[2], (unsigned long long)nx_p522_nv[3]);
  if (!ub) return;
  uint64_t w[6] = { 0, 0, 0, 0, 0, 0 };
  uintptr_t rva = ub + 0x17966e0u;
  if (nx365_readable(rva, sizeof w)) {
    for (int i = 0; i < 6; i++) w[i] = *(volatile uint64_t *)(rva + 8u * (uintptr_t)i);
    fprintf(f, "[p522] reg g1760=%llx g1768=%llx g1776=%llx g1784=%llx w1808=%llx guard1800=%llx\n",
            (unsigned long long)w[0], (unsigned long long)w[1],
            (unsigned long long)w[2], (unsigned long long)w[3],
            (unsigned long long)w[4], (unsigned long long)w[5]);
  } else fprintf(f, "[p522] reg unreadable @ %p\n", (void *)rva);
  for (int i = 0; i < 4; i++) {
    uintptr_t o = (uintptr_t)w[i];
    if (!o || !nx365_readable(o, 0x40)) continue;
    char b[160]; int n = 0;
    for (int k = 0; k < 5; k++) {
      uint64_t v = *(volatile uint64_t *)(o + 8u * (uintptr_t)k);
      n += snprintf(b + n, sizeof b - (size_t)n, " %llx", (unsigned long long)v);
    }
    fprintf(f, "[p522] obj%d %p:%s\n", i, (void *)o, b);
  }
  /* Real static object (creport X0 = ub+0x17c1ef0). */
  uintptr_t x0 = ub + 0x17c1ef0u;
  if (nx365_readable(x0, 0x40)) {
    char b[160]; int n = 0;
    for (int k = 0; k < 8; k++) {
      uint64_t v = *(volatile uint64_t *)(x0 + 8u * (uintptr_t)k);
      n += snprintf(b + n, sizeof b - (size_t)n, " %llx", (unsigned long long)v);
    }
    uint64_t arr = *(volatile uint64_t *)(x0 + 8), cnt = *(volatile uint64_t *)(x0 + 16);
    fprintf(f, "[p522] x0obj %p:%s | arr=%llx cnt=%llu\n", (void *)x0, b,
            (unsigned long long)arr, (unsigned long long)cnt);
  } else fprintf(f, "[p522] x0obj unreadable @ %p\n", (void *)x0);
  /* Caller object from 0x10d3824(): x19 saved at e344c0 entry, arr +0x34E0, cnt +0x34F0. */
  uintptr_t co = (uintptr_t)nx_p522_v[2];
  if (!co) co = (uintptr_t)nx_p522_nv[0];
  if (co && nx365_readable(co + 0x34C0u, 0x48)) {
    uint64_t arr = *(volatile uint64_t *)(co + 0x34E0u);
    uint64_t cnt = *(volatile uint64_t *)(co + 0x34F0u);
    uint64_t hit = (uintptr_t)nx_p522_nv[1];
    fprintf(f, "[p522] callobj %p arr=%llx cnt=%llu hitx22=%llx\n", (void *)co,
            (unsigned long long)arr, (unsigned long long)cnt, (unsigned long long)hit);
    fprintf(f, "[p522] callraw");
    for (int k = 0; k < 9; k++) {
      uint64_t v = *(volatile uint64_t *)(co + 0x34C0u + 8u * (uintptr_t)k);
      fprintf(f, " %llx", (unsigned long long)v);
    }
    fprintf(f, "\n");
    if (arr && nx365_readable((uintptr_t)arr, 8 * 8)) {
      uint64_t lim = cnt > 32 ? 32 : cnt;
      uint64_t hidx = 0xffffffffu;
      if (hit >= arr + 8 && ((hit - arr) & 7) == 0) hidx = (hit - arr) / 8 - 1;
      fprintf(f, "[p522] callidx hit=%lld\n", (long long)hidx);
      for (uint64_t k = 0; k < lim; k++) {
        uint64_t p = 0;
        if (nx365_readable((uintptr_t)arr + 8u * (uintptr_t)k, 8))
          p = *(volatile uint64_t *)((uintptr_t)arr + 8u * (uintptr_t)k);
        uint64_t c = 0, w0 = 0, w1 = 0;
        if (p && nx365_readable((uintptr_t)p + 48u, 4)) {
          c = *(volatile uint64_t *)((uintptr_t)p + 16u);
          w0 = *(volatile uint64_t *)((uintptr_t)p);
          w1 = *(volatile uint64_t *)((uintptr_t)p + 8u);
        }
        fprintf(f, "[p522] callitem[%llu]=%llx cnt=%llu w0=%llx w1=%llx\n",
                (unsigned long long)k, (unsigned long long)p,
                (unsigned long long)c, (unsigned long long)w0, (unsigned long long)w1);
      }
    }
  } else fprintf(f, "[p522] callobj unreadable @ %p\n", (void *)co);
  /* Body item object (x0 at e344c0 with count != 0). */
  uintptr_t bi = (uintptr_t)nx_p522_v[4];
  if (bi && nx365_readable(bi, 0x40)) {
    char b[160]; int n = 0;
    for (int k = 0; k < 8; k++) {
      uint64_t v = *(volatile uint64_t *)(bi + 8u * (uintptr_t)k);
      n += snprintf(b + n, sizeof b - (size_t)n, " %llx", (unsigned long long)v);
    }
    fprintf(f, "[p522] bodyobj %p:%s\n", (void *)bi, b);
  }
  fflush(f);
}
/* Build #155: guard trampoline for the main-thread job dispatch, SUPERSEDING
 * the #151/#152 branch-force entries (removed from nx_patch_os.h) and the
 * #154 disp154 hook (removed here; its logging folds into this trampoline).
 * Test #154 PROVED the #152 patch's flaw: it replaced stock 0x122eb88
 * `mov x0, x26` with the relocated vtable load, so x0 was never set to the
 * object and the dispatch called the accessor (vtable+0x38 = 0x122a2b0
 * itself) with x0=1 -- the accessor fault in tests #152/#153/#154 was that
 * deleted mov, not Unity logic. This trampoline implements the FULL stock
 * sequence plus the #151 NULL guard plus vcall logging in one place.
 * Install (in nx_patch_libunity, AFTER the branch forces, verify-first
 * against the STOCK words at 0x122eb84): the 4 words at 0x122eb84 are
 * replaced with ldr x16,[pc,#8] / br x16 / .quad trampoline, exactly like
 * the #120 job counters. The trampoline: cbz x26 -> epilogue 0x122ebc4
 * (mov x0, x24; restores; ret -- every return through it already returns
 * x24, so the NULL skip keeps #151's return semantics); ldr x8, [x26];
 * mov x0, x26 (RESTORED -- the #152 fix); mov x1, x22; ldr x8, [x8, #0x38];
 * [disp155] vcall log; blr x8; branch to 0x122eb98. The dispatch epilogue
 * restores x30 from its own stack, so the trampoline's blr clobbering x30
 * is harmless, and the NULL path jumps with the dispatch's sp intact.
 * Any word mismatch skips the hook with a loud log and leaves the dispatch
 * byte-identical (stock: it would crash on NULL exactly as before #151).
 * NOTE (lesson from run #156): disp155_fmt MUST stay a global, not static
 * -- a static const array referenced only from an asm string is invisible
 * to the compiler and gets eliminated, failing the link. */
const char disp155_fmt[] = "[disp155] vcall method=%p obj=%p key=%p x26=%p\n";
volatile uint64_t nx_ret_guard155, nx_ret_guard155_null;

__attribute__((naked)) static void nx_tramp_guard155(void) {
  __asm__ volatile(
    "cbz x26, .Lguard155_null\n"   /* NULL object -> epilogue (no vcall) */
    "ldr x8, [x26]\n"              /* stock 0x122eb84: vtable */
    "mov x0, x26\n"                  /* stock 0x122eb88: object (RESTORED) */
    "mov x1, x22\n"                  /* stock 0x122eb8c: key */
    "ldr x8, [x8, #0x38]\n"         /* stock 0x122eb90: method */
    "stp x29, x30, [sp, #-0x40]!\n"
    "stp x0, x1, [sp, #0x10]\n"
    "str x8, [sp, #0x20]\n"
    "adrp x0, disp155_fmt\n"
    "add x0, x0, :lo12:disp155_fmt\n"
    "ldr x1, [sp, #0x20]\n"         /* method */
    "ldr x2, [sp, #0x10]\n"         /* object */
    "mov x3, x22\n"                  /* key */
    "mov x4, x26\n"                  /* x26 */
    "bl debugPrintf\n"
    "ldr x8, [sp, #0x20]\n"         /* method */
    "ldp x0, x1, [sp, #0x10]\n"     /* object, key */
    "ldp x29, x30, [sp], #0x40\n"
    "blr x8\n"                       /* stock 0x122eb94: method(object, key) */
    "adrp x16, nx_ret_guard155\n"
    "ldr x16, [x16, :lo12:nx_ret_guard155]\n"
    "br x16\n"                       /* -> 0x122eb98 dispatch continuation */
    ".Lguard155_null:\n"
    "adrp x16, nx_ret_guard155_null\n"
    "ldr x16, [x16, :lo12:nx_ret_guard155_null]\n"
    "br x16\n"                       /* -> 0x122ebc4 epilogue (returns x24) */
  );
}

#define NX_GUARD155_VA 0x122eb84u

static void nx_guard155_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400348u, 0xaa1a03e0u, 0xaa1603e1u, 0xf9401d08u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_GUARD155_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[guard155] SKIP: dispatch sequence mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_guard155 = ub + 0x122eb98u;
  nx_ret_guard155_null = ub + 0x122ebc4u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_guard155,
    (uint32_t)((uintptr_t)nx_tramp_guard155 >> 32),
  };
  so_patch_code((void *)(ub + NX_GUARD155_VA), patch, sizeof patch);
  debugPrintf("[guard155] hooked dispatch @ %p -> tramp %p ret %p null %p\n",
              (void *)(ub + NX_GUARD155_VA), (void *)nx_tramp_guard155,
              (void *)nx_ret_guard155, (void *)nx_ret_guard155_null);
}

/* Build #311: the message-definition registry check dereferences a NULL entry.
 *
 * Test #310 finally got past the start-up stall AND past the #309 lock
 * assert: debug.log shows the whole player init (boot.config, il2cpp
 * metadata, SystemInfo, initJni) and then `[render] nativeRender frame=0
 * calling...`, and the process died on a DATA ABORT, not a libnx assert:
 * xd.log pc=libunity+0xc505e8 far=0 esr=0x92000005, faulting thread tid=16854
 * (Unity Main Thread), and no `[arb310] fail` line was ever recorded -- the
 * svcArbitrateLock that killed #309 did not fail again.
 *
 * libunity+0xc505e8 is inside the function 0xc50370..0xc50778 (FDE from
 * .eh_frame of THIS libunity), whose .rodata references are
 * `./Runtime/BaseClasses/MessageIdentifier.cpp`,
 * "There are conflicting definitions of the message: " and
 * "There are conflicting options of the message: ". That function walks a
 * Unity dynamic_array {data, label, size, capacity} held in the global at
 * 0x172a000+1768 (x29) and validates every registered message:
 *     c503b8 ldr x8,[x29,#16] / cbz  -> empty list is fine
 *     c50408 mov x21, x0 (= [x29], the data pointer)
 *     c5040c ldr x24, [x21]          <- the crash: element 0 == NULL
 *     c50410 add x0, sp, #0x68 / mov x1, x24 / bl 0xc527b8
 *     c5041c ldr x8,[sp,#120] / cmp x8, x0 / b.eq 0xc505e8 (conflict tail)
 *     c506b4 ldr x0,[x29] / ldr x2,[x29,#16] / add x21,x21,#8 / cmp end
 *     c506c8 b.ne 0xc5040c           <- loop head
 * The failing instruction was a *copy* of the conflict tail, but the fault
 * itself is the element load: x24 ([x21]) is 0, so `ldr x24,[x24]` faults on
 * address 0. The registry is a runtime structure (x29 = 0x55e0000190, our
 * overcommit arena), so nothing on disk can tell us which entry is null.
 *
 * So this build installs a verify-first hook on the loop head (the same
 * ldr x16,[pc,#8]/br x16/.quad trampoline shape as #120/#155, overwriting
 * the 4 words at 0xc5040c..0xc50418, i.e. ldr/add/mov/bl). The trampoline:
 *   - loads x24 = [x21]; if non-NULL it replays the displaced add/mov and
 *     the displaced `bl 0xc527b8`, then continues at 0xc5041c -- byte-for
 *     byte the stock behaviour;
 *   - if x24 is NULL it records the event in bss with NO I/O, advances to
 *     the stock advance/limit-check at 0xc506b4 (which itself does
 *     add x21,x21,#8 and compares against [x29] + [x29+16]*8) and keeps
 *     iterating, so an absent message definition no longer kills the boot.
 * The record (first hit only, plus a count) is printed by the snoop thread
 * as `[msg311] ...` in snoop.log: base/size/capacity/label of the array,
 * the index and slot of the null entry, and how many nulls were skipped.
 * NO array dereference in the dump -- the pointers are only printed.
 *
 * Test #312 (PlayerPrefs fix) reached this loop again and the crash moved one
 * step further: xd.log pc=libunity+0xc507e8 far=0x18 esr=0x92000005 on the
 * Unity Main Thread, i.e. `ldr w8,[x0,#24]` with x0=0 inside the comparator
 * `0xc507e8` that the introsort at `0xc52ff8` calls as `blr x21` with the
 * ELEMENT VALUES as x0/x1 (c53078: ldr x1,[x24]; c53080: ldr x0,[x8,#8]).
 * That proves the registry is a dynamic_array<T*> and that skipping a NULL
 * only moves the fault from the conflict check to the sort (twice, x0 and x1
 * were both 0) and later to the per-entry `ldrb w14,[x13,#24]` index pass.
 *
 * So #313 removes the NULL slots instead of tolerating them: the null path of
 * the trampoline calls nx_msg313_drop(), which shifts the remaining pointers
 * down by one, decrements [x29+16] (the element count) and re-enters the loop
 * head with x21 unchanged, so the shifted-in entry is validated next.  The
 * loop limit is recomputed from [x29] and [x29+16] on every stock iteration
 * (0xc506b4), so the shortened array is walked consistently; nothing else
 * holds array slots (entries are referenced by pointer), and the post-sort
 * pass only rewrites entry->index from the new order.  If the slot does not
 * look like a removable NULL pointer the trampoline falls back to the old
 * #311 advance path, so a surprise layout can never loop forever. */
typedef struct {
  uintptr_t hit;      /* 1 after the first null entry */
  uintptr_t nulls;    /* number of null entries dropped (#313) */
  uintptr_t base;     /* [x29]     array data pointer */
  uintptr_t size;     /* [x29+16]  element count */
  uintptr_t cap;      /* [x29+24]  capacity */
  uintptr_t label;    /* [x29+8]   dynamic_array label (printed as a value) */
  uintptr_t slot;     /* x21 of the first null entry */
  uintptr_t idx;      /* (slot - base) / 8 */
  uintptr_t drops;    /* #364: successful nx_msg313_drop() calls */
} msg311_rec;
__attribute__((used)) msg311_rec msg311_r;
volatile uint64_t nx_ret_msg311_cont;   /* -> libunity+0xc5041c (after the bl) */
volatile uint64_t nx_ret_msg311_skip;   /* -> libunity+0xc506b4 (advance+check) */
volatile uint64_t nx_ret_msg311_call;   /* -> libunity+0xc527b8 (displaced bl) */
volatile uint64_t nx_ret_msg311_head;   /* -> libunity+0xc5040c (loop head) */

/* Build #313: drop the NULL element at `slot` from the dynamic_array
 * {data,label,count,capacity} at `hdr` and shrink count by one.  Returns 1 on
 * success (caller re-enters the loop head with x21 unchanged) or 0 when the
 * slot cannot be validated, in which case the caller keeps the #311 skip.
 * Callee-saved registers are preserved by the C ABI, and the target function
 * keeps the array header in x29 and its cursor in x21 across this call.
 * No I/O here: the trampoline runs on the Unity Main Thread. */
__attribute__((used, noinline)) static int nx_msg313_drop(uintptr_t hdr, uintptr_t slot) {
  if (!hdr) return 0;
  uintptr_t *a = (uintptr_t *)*(volatile uintptr_t *)hdr;
  uintptr_t n = *(volatile uintptr_t *)(hdr + 16);
  uintptr_t cap = *(volatile uintptr_t *)(hdr + 24);
  uintptr_t off = slot - (uintptr_t)a;
  if (!a || !n || n > cap || (off & 7u)) return 0;
  uintptr_t i = off >> 3;
  if (i >= n) return 0;
  if (a[i] != 0) return 0;            /* only a real NULL element is dropped */
  for (uintptr_t k = i; k + 1 < n; k++) a[k] = a[k + 1];
  a[n - 1] = 0;
  *(volatile uintptr_t *)(hdr + 16) = n - 1;
  msg311_r.drops++;                 /* #364: prove the shift really happened */
  return 1;
}

__attribute__((naked)) static void nx_tramp_msg311(void) {
  __asm__ volatile(
    "ldr x24, [x21]\n"              /* displaced stock 0xc5040c */
    "cbnz x24, .Lmsg311_ok\n"
    /* NULL entry: record, never call anything */
    "adrp x8, msg311_r\n"
    "add x8, x8, :lo12:msg311_r\n"
    "ldr x9, [x8, #8]\n"            /* nulls */
    "add x9, x9, #1\n"
    "str x9, [x8, #8]\n"
    "ldr x9, [x8, #0]\n"            /* hit */
    "cbnz x9, .Lmsg311_skip\n"
    "mov x9, #1\n"
    "str x9, [x8, #0]\n"
    "ldr x10, [x29]\n"              /* array data */
    "str x10, [x8, #16]\n"
    "ldr x10, [x29, #16]\n"         /* size */
    "str x10, [x8, #24]\n"
    "ldr x10, [x29, #24]\n"         /* capacity */
    "str x10, [x8, #32]\n"
    "ldr x10, [x29, #8]\n"          /* label */
    "str x10, [x8, #40]\n"
    "str x21, [x8, #48]\n"          /* slot */
    "ldr x10, [x29]\n"
    "sub x10, x21, x10\n"
    "lsr x10, x10, #3\n"            /* index */
    "str x10, [x8, #56]\n"
    /* #313: remove the NULL slot and validate the shifted-in entry next */
    "mov x0, x29\n"
    "mov x1, x21\n"
    "adrp x16, nx_msg313_drop\n"
    "add x16, x16, :lo12:nx_msg313_drop\n"
    "blr x16\n"
    "cbz w0, .Lmsg311_skip\n"
    "adrp x16, nx_ret_msg311_head\n"
    "ldr x16, [x16, :lo12:nx_ret_msg311_head]\n"
    "br x16\n"                      /* -> 0xc5040c, same index again */
    ".Lmsg311_skip:\n"
    "adrp x16, nx_ret_msg311_skip\n"
    "ldr x16, [x16, :lo12:nx_ret_msg311_skip]\n"
    "br x16\n"                      /* -> 0xc506b4: advance + limit check */
    ".Lmsg311_ok:\n"
    "add x0, sp, #0x68\n"           /* displaced stock 0xc50410 */
    "mov x1, x24\n"                 /* displaced stock 0xc50414 */
    "adrp x16, nx_ret_msg311_call\n"
    "ldr x16, [x16, :lo12:nx_ret_msg311_call]\n"
    "blr x16\n"                     /* displaced stock 0xc50418 */
    "adrp x16, nx_ret_msg311_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_msg311_cont]\n"
    "br x16\n"                      /* -> 0xc5041c, stock continuation */
  );
}

/* snoop thread only (plain fprintf on its own FILE*, never debugPrintf). */
void msg311_dump(FILE *f) {
  if (!f || !msg311_r.hit) return;
  fprintf(f, "[msg311] null msg entry dropped=%llu idx=%llu slot=0x%llx base=0x%llx "
             "size=%llu cap=%llu label=0x%llx\n",
          (unsigned long long)msg311_r.nulls,
          (unsigned long long)msg311_r.idx,
          (unsigned long long)msg311_r.slot,
          (unsigned long long)msg311_r.base,
          (unsigned long long)msg311_r.size,
          (unsigned long long)msg311_r.cap,
          (unsigned long long)msg311_r.label);
  fflush(f);
}

#define NX_MSG311_VA 0xc5040cu

static void nx_msg311_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf94002b8u, 0x9101a3e0u, 0xaa1803e1u, 0x940008e8u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_MSG311_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[msg311] SKIP: registry loop mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_msg311_cont = ub + 0xc5041cu;
  nx_ret_msg311_skip = ub + 0xc506b4u;
  nx_ret_msg311_call = ub + 0xc527b8u;
  nx_ret_msg311_head = ub + 0xc5040cu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_msg311,
    (uint32_t)((uintptr_t)nx_tramp_msg311 >> 32),
  };
  so_patch_code((void *)(ub + NX_MSG311_VA), patch, sizeof patch);
  debugPrintf("[msg311] hooked registry loop @ %p -> tramp %p cont %p skip %p head %p\n",
              (void *)(ub + NX_MSG311_VA), (void *)nx_tramp_msg311,
              (void *)nx_ret_msg311_cont, (void *)nx_ret_msg311_skip,
              (void *)nx_ret_msg311_head);
}

/* ---------------------------------------------------------------------------
 * Build #366: NULL guard at libunity+0xe344c0.
 *
 * Log #365 (xdraw.log) faulted exactly like #364: pc=libunity+0xe344c0,
 * far=0x10, `ins+0 f9400808 ldr x8,[x0,#0x10]`, x0=0, and lr=0xe33b94 -- the
 * loop at 0xe33b84 that walks `vector<Behaviour*>` at [x19+0x34E0] (count at
 * [x19+0x34F0]) and calls this accessor on every element. x22 at the fault is
 * 0x7914cbed18 and the array starts at 0x7914cbea90, so elements 0..79 were
 * real and element 80 is NULL: the *container* handed the reporter of
 * "The referenced script on this Behaviour is missing!" a NULL entry, and the
 * reporter dereferenced it.
 *
 * That message is printed 342x in #365 and 0x in the healthy #361, i.e. the
 * NULL entry only exists because every Behaviour's script resolved to
 * Unknown. The guard does not repair that; it keeps one NULL element from
 * killing the process, so the run can report where the missing-script state
 * actually hurts. The displaced instruction is the single ldr; x0==0 returns
 * NULL (the same value the accessor would produce for an empty object) and
 * the caller's register state is untouched, because the function's own
 * prologue (saving x30) has not run yet.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_bs366_cont;   /* -> libunity+0xe344c4 (the cbz) */
__attribute__((used)) volatile uint64_t nx_bs366_null;   /* NULL elements skipped */
__attribute__((naked)) static void nx_tramp_bs366(void) {
  __asm__ volatile(
    "cbz x0, .Lbs366_null\n"
    "ldr x8, [x0, #0x10]\n"          /* displaced stock 0xe344c0 */
    "adrp x16, nx_ret_bs366_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_bs366_cont]\n"
    "br x16\n"                        /* -> 0xe344c4, stock cbz x8 */
    ".Lbs366_null:\n"
    "adrp x6, nx_bs366_null\n"
    "add x6, x6, :lo12:nx_bs366_null\n"
    "ldr x9, [x6]\n"
    "add x9, x9, #1\n"
    "str x9, [x6]\n"
    "ret\n"                            /* x0 stays NULL: a NULL object has no data */
  );
}
#define NX_BS366_VA 0xe344c0u
static void nx_bs366_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400808u, 0xb4000848u, 0xd10203ffu, 0xf9001bfeu };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_BS366_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[bs366] SKIP: behaviour accessor mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_bs366_cont = ub + 0xe344c4u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_bs366,
    (uint32_t)((uintptr_t)nx_tramp_bs366 >> 32),
  };
  so_patch_code((void *)(ub + NX_BS366_VA), patch, sizeof patch);
  debugPrintf("[bs366] hooked behaviour accessor @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_BS366_VA), (void *)nx_tramp_bs366,
              (void *)nx_ret_bs366_cont);
}

/* ---------------------------------------------------------------------------
 * Build #399: out-of-range layout-bitmap read in the script fixup.
 *
 * Log #398 (the first run past the entry-mark resume fix) reaches the first
 * scene load and stops in stock code:
 *
 *   [xd] desc=0x101 pc=libunity.so+0xc4e4ac far=0x720004d3c8 esr=92000006
 *   [xd] x9=0x71e004d3d0 x10=0x07fffffe x21=0x71e007e010 x20=0x515fd04420
 *   ins-16 ...+0xc4e49c: b9404809  ldr  w9,[x0,#72]
 *   ins-12 ...+0xc4e4a0: 1b087528  madd w8,w9,w8,w29
 *   ins-8  ...+0xc4e4a4: f9400809  ldr  x9,[x0,#16]
 *   ins-4  ...+0xc4e4a8: 53057d0a  lsr  w10,w8,#5
 *   ins    ...+0xc4e4ac: b86a5929  ldr  w9,[x9,w10,uxtw #2]  <-- far = x9+4*w10
 *
 * far - x9 = 0x1fffff f8 = 4 * 0x07fffffe, so w8 was 0xffffffc0: a small
 * NEGATIVE script/layout index (the engine's "unknown" placeholder, the -1
 * family) turned by `lsr w8,#5` into a huge unsigned word index. The loop
 * around it (0xc4e48c..0xc4e520) walks 0x10-byte entries at [x21+0x28] whose
 * first word is that index, and #398 logs 112x "serialization layout" plus
 * 276x "referenced script (Unknown)" before it dies -- the index is negative
 * because that Behaviour's script never resolved.
 *
 * The missing class cannot be invented here, but an unreadable bitmap word is
 * not a dispatch: skip the entry (branch to the loop increment at 0xc4e510)
 * after naming it, exactly like the layout-cache miss this code takes for an
 * unknown object. Only suspicious word indices (>= 0x100000, i.e. a bitmap of
 * 32M+ bits) are probed with svcQueryMemory, so an ordinary load pays one
 * compare; a readable entry replays the stock words unchanged.
 * Verify-first: the four words at 0xc4e4a4 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_bs399_cont;   /* -> libunity+0xc4e4b4 (tbz w8,#0) */
volatile uint64_t nx_ret_bs399_skip;   /* -> libunity+0xc4e510 (next entry)  */
__attribute__((used)) static uint64_t nx_bs399_hits;
__attribute__((used, noinline)) static int nx_bs399_rd(uint64_t a, uint64_t *v) {
  MemoryInfo mi; u32 pi;
  if (!a || (a >> 39)) return 0;
  if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R)) return 0;
  *v = *(volatile uint64_t *)a;
  return 1;
}
__attribute__((used, noinline)) static int nx_bs399_ok(uint64_t obj, uint64_t base,
                                                       uint32_t idx) {
  const uint64_t addr = base + (uint64_t)idx * 4u;
  MemoryInfo mi; u32 pi;
  if (base && !(base >> 39) && !(addr >> 39) &&
      R_SUCCEEDED(svcQueryMemory(&mi, &pi, addr)) && (mi.perm & Perm_R))
    return 1;
  const uint64_t n = ++nx_bs399_hits;
  if (n <= 8 || (n & 63u) == 0u) {
    uint64_t cnt = 0, arr = 0, e0 = 0, e1 = 0, e2 = 0, e3 = 0;
    if (nx_bs399_rd(obj + 0x38, &cnt) && nx_bs399_rd(obj + 0x28, &arr) && arr) {
      nx_bs399_rd(arr + 0, &e0); nx_bs399_rd(arr + 16, &e1);
      nx_bs399_rd(arr + 32, &e2); nx_bs399_rd(arr + 48, &e3);
    }
    debugPrintf("[bs399] unreadable bitmap #%llu obj=0x%llx base=0x%llx idx=0x%x "
                "count=0x%llx arr=0x%llx e=0x%llx,0x%llx,0x%llx,0x%llx -> skip entry\n",
                (unsigned long long)n, (unsigned long long)obj,
                (unsigned long long)base, (unsigned)idx,
                (unsigned long long)cnt, (unsigned long long)arr,
                (unsigned long long)e0, (unsigned long long)e1,
                (unsigned long long)e2, (unsigned long long)e3);
  }
  return 0;
}
__attribute__((naked)) static void nx_tramp_bs399(void) {
  __asm__ volatile(
    "ldr x9, [x0, #16]\n"               /* displaced stock 0xc4e4a4 */
    "lsr w10, w8, #5\n"                 /* displaced stock 0xc4e4a8 */
    "cmp w10, #0x100000\n"               /* an ordinary bitmap word? */
    "b.hs 2f\n"                           /* huge index: probe it */
    ".Lbs399_load:\n"
    "ldr w9, [x9, w10, uxtw #2]\n"       /* displaced stock 0xc4e4ac */
    "lsr w8, w9, w8\n"                   /* displaced stock 0xc4e4b0 */
    "adrp x16, nx_ret_bs399_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_bs399_cont]\n"
    "br x16\n"                            /* -> 0xc4e4b4, stock tbz w8,#0 */
    "2:\n"
    "stp x9, x8, [sp, #-48]!\n"
    "stp x10, x0, [sp, #16]\n"
    "str x30, [sp, #32]\n"
    "mov x1, x9\n"                        /* base */
    "ldr x0, [sp, #24]\n"                 /* obj */
    "ldr w2, [sp, #16]\n"                 /* idx */
    "adrp x16, nx_bs399_ok\n"
    "add x16, x16, :lo12:nx_bs399_ok\n"
    "blr x16\n"
    "mov w3, w0\n"
    "ldr x30, [sp, #32]\n"
    "ldp x10, x0, [sp, #16]\n"
    "ldp x9, x8, [sp], #48\n"
    "cbnz w3, .Lbs399_load\n"
    "adrp x16, nx_ret_bs399_skip\n"
    "ldr x16, [x16, :lo12:nx_ret_bs399_skip]\n"
    "br x16\n"                            /* -> 0xc4e510, next entry */
  );
}
#define NX_BS399_VA 0xc4e4a4u
static void nx_bs399_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400809u, 0x53057d0au, 0xb86a5929u, 0x1ac82528u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_BS399_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[bs399] SKIP: layout-bitmap load mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_bs399_cont = ub + 0xc4e4b4u;
  nx_ret_bs399_skip = ub + 0xc4e510u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_bs399,
    (uint32_t)((uintptr_t)nx_tramp_bs399 >> 32),
  };
  so_patch_code((void *)(ub + NX_BS399_VA), patch, sizeof patch);
  debugPrintf("[bs399] hooked layout-bitmap load @ %p -> tramp %p cont %p skip %p\n",
              (void *)(ub + NX_BS399_VA), (void *)nx_tramp_bs399,
              (void *)nx_ret_bs399_cont, (void *)nx_ret_bs399_skip);
}

/* ---------------------------------------------------------------------------
 * Build #416: #415's builder hook never fired -- the run died earlier, in the
 * serialized-array reader, inside OUR own resume point:
 *
 *   [xd] desc=0x101 pc=aota_nx+0x936b88 far=0 esr=92000045   (memset)
 *   [xd] ins+0 = 3d800000  str q0,[x0]      (x0 = 0, x2 = x4 = 0x1d19994)
 *   [xd] lr    = aota_nx+0xcf6a8           (inside nx_tramp_as401)
 *   Unity: A scripted object ... (Read 56 bytes but expected 2364 bytes)
 *
 * Chain (all stock): 0xf3b900 (our #401 site) -> 0x5a31a8 grow helper ->
 * 0x58bd8c -> `bl 0x122bb3c` (MemoryManager::Allocate of count*4 bytes) which
 * returns NULL, and 0x5a31a8 then memsets (new-old)*4 bytes at base+old*4 =
 * NULL. The count from the out-of-step stream was 0x746665 = 7,630,437 u32
 * elements (0x1d19994 bytes), small enough to pass the #401 threshold of 64M.
 * The last heap line before the crash is `[nv376] heap=1586/14 MB`, so the
 * allocator had no room; [mem403] stayed silent, so it was not our malloc.
 *
 * #416 stops guessing at the allocator and makes the vector safe:
 *   - 0x5a31dc (`ldr x9,[x19]`, right after the grow call) is hooked. When the
 *     base is NULL the requested size is undone (`str x21,[x19,#16]` restores
 *     the old size) and the memset is skipped: the vector stays empty instead
 *     of claiming storage it does not have.
 *   - the #401 trampoline now also clears the caller's count slot [sp,#12]
 *     when the base is NULL, because 0xf3b910 would otherwise read count*4
 *     bytes from NULL.
 * Both paths print one `[sz416]` line with vector base/size/capacity.
 * Verify-first: the four words at 0x5a31dc are compared before patching.
 * ------------------------------------------------------------------------- */
__attribute__((used)) static volatile uint64_t nx_sz416_cont;   /* ub + 0x5a31ec */
__attribute__((used)) static uint64_t nx_sz416_hits;
__attribute__((used, noinline)) static void nx_sz416_note(uint64_t vec, uint64_t count) {
  uint64_t base = 0, size = 0, cap = 0;
  MemoryInfo mi; u32 pi;
  if (vec && !(vec >> 39) && R_SUCCEEDED(svcQueryMemory(&mi, &pi, vec)) && (mi.perm & Perm_R)) {
    base = *(volatile uint64_t *)(vec + 0);
    size = *(volatile uint64_t *)(vec + 16);
    cap  = *(volatile uint64_t *)(vec + 24);
  }
  uint64_t n = ++nx_sz416_hits;
  if (n > 16 && (n & 255u) != 0u) return;
  debugPrintf("[sz416] NULL vector base #%llu vec=0x%llx count=%llu base=0x%llx "
              "size=0x%llx cap=0x%llx -> growth cancelled\n",
              (unsigned long long)n, (unsigned long long)vec,
              (unsigned long long)count, (unsigned long long)base,
              (unsigned long long)size, (unsigned long long)cap);
}
__attribute__((naked)) static void nx_tramp_sz416(void) {
  __asm__ volatile(
    "stp x9, x2, [sp, #-16]!\n"
    "ldr x9, [x19]\n"                     /* displaced stock 0x5a31dc */
    "ldp x20, x19, [sp, #0x20]\n"         /* displaced stock 0x5a31e0 */
    "lsl x2, x8, #2\n"                    /* displaced stock 0x5a31e4 */
    "mov w1, wzr\n"                       /* displaced stock 0x5a31e8 */
    "cbnz x9, 1f\n"
    "mov x0, x19\n"                        /* vector */
    "lsr x1, x2, #2\n"                    /* element count */
    "adrp x16, nx_sz416_note\n"
    "add x16, x16, :lo12:nx_sz416_note\n"
    "blr x16\n"
    "str x21, [x19, #16]\n"                /* keep the old size, base is NULL */
    "ldp x9, x2, [sp], #16\n"
    "ldp x30, x21, [sp], #32\n"            /* 0x5a31f0, memset skipped */
    "ret\n"
    "1:\n"
    "ldp x9, x2, [sp], #16\n"
    "adrp x16, nx_sz416_cont\n"
    "ldr x16, [x16, :lo12:nx_sz416_cont]\n"
    "br x16\n"                            /* -> 0x5a31ec */
  );
}
#define NX_SZ416_VA 0x5a31dcu
static void nx_sz416_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400269u, 0xa9414ff4u, 0xd37ef502u, 0x2a1f03e1u };
  const volatile uint32_t *cur = (const volatile uint32_t *)(ub + NX_SZ416_VA);
  if (cur[0] != exp[0] || cur[1] != exp[1] ||
      cur[2] != exp[2] || cur[3] != exp[3]) {
    debugPrintf("[sz416] SKIP: vector grow mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_sz416_cont = ub + 0x5a31ecu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_sz416,
    (uint32_t)((uintptr_t)nx_tramp_sz416 >> 32),
  };
  so_patch_code((void *)(ub + NX_SZ416_VA), patch, sizeof patch);
  debugPrintf("[sz416] hooked vector grow @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_SZ416_VA), (void *)nx_tramp_sz416,
              (void *)nx_sz416_cont);
}

/* ---------------------------------------------------------------------------
 * Build #401: an implausible element count in the serialized-array reader.
 *
 * Log #400 is the first run with the arc381 pop order fixed (#400) and it is
 * clean on every front we have been chasing: no [arcobj], [arcnull], [arclist]
 * or [bs399] hit, frame 0 returns, frame 1 runs, the scene load starts. It then
 * dies on an allocation that cannot be real:
 *
 *   [xd] desc=0x101 pc=aota_nx+0x935cc8 far=0 esr=92000045
 *   ins+0 ...+0x935cc8: 3d800000  str q0,[x0]        (x0 = 0)
 *   lr = libunity+0xf3b910, x2 = x4 = 0x1b1a55080, x9 = 0
 *   Unity: Trying to allocate: 7275368576B ... MemoryLabel: TempOverflow
 *   [oc125] alloc fail #6 7039 MB / [fb316] memalign FAILED 7208956 KB
 *
 * aota_nx+0x935cc8 is memset (nm: memset = 0x935c40), reached with dest=NULL
 * and len 0x1b1a55080 = 4 * 0x6c695420 through the tail call at 0x5a31f4
 * (`b memset@plt`) of the vector-resize helper 0x5a31a8: the 7,27 GB chunk
 * failed, the helper stored the new count anyway and zero-filled from the NULL
 * base. 0x6c695420 is the 4-byte element count that 0xf3b8bc read from its
 * stream (cursor [x0+56], limit [x0+64]):
 *
 *   0xf3b8f4: ldr w8,[x8]           (memory path, cursor already advanced)
 *   0xf3b8ec: ldr w8,[sp,#12]       (file path, 4 bytes just read)
 *   0xf3b900: sxtw x1,w8; mov x0,x20; mov w2,#1; bl 0x5a31a8   <- resize dst
 *   0xf3b910: ldr w8,[sp,#12]; cbz w8; ldr x1,[x20]; lsl w2,w8,#2; bl 0xf9cc3c
 *
 * 1.818.813.472 elements is not an array this game can hold (4-byte items,
 * 4 GB of RAM), so the count is garbage -- the Rewired ControllerDataFiles
 * layout mismatch logged just before this ("Read 56 bytes but expected 2364
 * bytes") is the likely reason the stream is one object out of step. Both
 * entry paths converge on 0xf3b900, so one hook covers memory and file
 * streams: counts above 64M elements (256 MB of 4-byte items) skip the resize
 * and the read, leaving the destination vector empty, and log the stream, its
 * cursor/limit and the bytes that produced the count. The skip path writes 0
 * into the stock count slot [sp,#12], so the stock code at 0xf3b910 takes its
 * own cbz and returns -- no allocation, no memset. Ordinary counts replay the
 * four displaced words unchanged.
 * Verify-first: the four words at 0xf3b900 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_as401_cont;   /* -> libunity+0xf3b910 */
volatile uint64_t nx_as401_resize;     /* -> libunity+0x5a31a8 */
__attribute__((used)) static uint64_t nx_as401_hits;
__attribute__((used, noinline)) static int nx_as401_rd(uint64_t a, uint64_t *v) {
  MemoryInfo mi; u32 pi;
  if (!a || (a >> 39)) return 0;
  if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R)) return 0;
  *v = *(volatile uint64_t *)a;
  return 1;
}
__attribute__((used, noinline)) static void nx_as401_bad(uint64_t stream, uint64_t dst,
                                                         uint32_t count, uint64_t lr) {
  uint64_t n = ++nx_as401_hits;
  if (n > 8 && (n & 63u) != 0u) return;
  uint64_t cur = 0, end = 0, lim = 0, f0 = 0, f1 = 0, f2 = 0, f3 = 0;
  uint64_t f4 = 0, f5 = 0, f6 = 0, f7 = 0;
  nx_as401_rd(stream + 0x38, &cur);
  nx_as401_rd(stream + 0x40, &end);
  nx_as401_rd(stream + 0x48, &lim);   /* #516: stock helper reads limit at stream+72 */
  nx_as401_rd(stream + 0x00, &f0); nx_as401_rd(stream + 0x08, &f1);
  nx_as401_rd(stream + 0x10, &f2); nx_as401_rd(stream + 0x18, &f3);
  nx_as401_rd(stream + 0x20, &f4); nx_as401_rd(stream + 0x28, &f5);
  nx_as401_rd(stream + 0x30, &f6); nx_as401_rd(stream + 0x38, &f7);
  uint64_t b0 = 0, b1 = 0;
  int rb = nx_as401_rd(cur, &b0) && nx_as401_rd(cur + 8, &b1);
  debugPrintf("[as401] implausible array count #%llu count=0x%x (%u elems, %u MB) "
              "stream=0x%llx dst=0x%llx cur=0x%llx end=0x%llx lim=0x%llx room=0x%llx lr=0x%llx -> empty\n",
              (unsigned long long)n, (unsigned)count, (unsigned)count,
              (unsigned)(((uint64_t)count * 4u) >> 20),
              (unsigned long long)stream, (unsigned long long)dst,
              (unsigned long long)cur, (unsigned long long)end,
              (unsigned long long)lim,
              (unsigned long long)(lim > cur ? lim - cur : 0),
              (unsigned long long)lr);
  debugPrintf("[as401] stream+00=0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx "
              "curbytes=%s 0x%llx 0x%llx\n",
              (unsigned long long)f0, (unsigned long long)f1, (unsigned long long)f2,
              (unsigned long long)f3, (unsigned long long)f4, (unsigned long long)f5,
              (unsigned long long)f6, (unsigned long long)f7,
              rb ? "ok" : "unreadable",
              (unsigned long long)b0, (unsigned long long)b1);
}
__attribute__((naked)) static void nx_tramp_as401(void) {
  __asm__ volatile(
    "mov w9, #0x04000000\n"              /* 64M elements = 256 MB of u32 */
    "cmp w8, w9\n"
    "b.hs 2f\n"                           /* implausible count: do not resize */
    "sxtw x1, w8\n"                       /* displaced stock 0xf3b900 */
    "mov x0, x20\n"                       /* displaced stock 0xf3b904 */
    "mov w2, #1\n"                        /* displaced stock 0xf3b908 */
    "stp x30, x0, [sp, #-16]!\n"
    "adrp x16, nx_as401_resize\n"
    "ldr x16, [x16, :lo12:nx_as401_resize]\n"
    "blr x16\n"                           /* displaced stock 0xf3b90c */
    "ldp x30, x0, [sp], #16\n"
    "b 3f\n"
    "2:\n"
    "str wzr, [sp, #12]\n"                /* stock reloads the count from here */
    "stp x19, x30, [sp, #-16]!\n"
    "mov x0, x19\n"                       /* stream */
    "mov x1, x20\n"                       /* destination vector */
    "mov w2, w8\n"                        /* count */
    "mov x3, x30\n"                       /* caller lr */
    "adrp x16, nx_as401_bad\n"
    "add x16, x16, :lo12:nx_as401_bad\n"
    "blr x16\n"
    "ldp x19, x30, [sp], #16\n"
    "3:\n"
    "ldr x9, [x20]\n"                     /* vector base after the resize */
    "cbnz x9, 4f\n"
    "ldr w9, [sp, #12]\n"                 /* stock count slot */
    "cbz w9, 4f\n"
    "str wzr, [sp, #12]\n"                /* do not read into a NULL base (#416) */
    "stp x0, x30, [sp, #-16]!\n"
    "mov x0, x20\n"
    "mov x1, x9\n"
    "adrp x16, nx_sz416_note\n"
    "add x16, x16, :lo12:nx_sz416_note\n"
    "blr x16\n"
    "ldp x0, x30, [sp], #16\n"
    "4:\n"
    "adrp x16, nx_ret_as401_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_as401_cont]\n"
    "br x16\n"                            /* -> 0xf3b910, stock cbz w8 */
  );
}
#define NX_AS401_VA 0xf3b900u
static void nx_as401_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x93407d01u, 0xaa1403e0u, 0x52800022u, 0x97d99e27u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_AS401_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[as401] SKIP: array-count read mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_as401_cont = ub + 0xf3b910u;
  nx_as401_resize = ub + 0x5a31a8u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_as401,
    (uint32_t)((uintptr_t)nx_tramp_as401 >> 32),
  };
  so_patch_code((void *)(ub + NX_AS401_VA), patch, sizeof patch);
  debugPrintf("[as401] hooked array-count read @ %p -> tramp %p cont %p resize %p\n",
              (void *)(ub + NX_AS401_VA), (void *)nx_tramp_as401,
              (void *)nx_ret_as401_cont, (void *)nx_as401_resize);
}

/* ---------------------------------------------------------------------------
 * Build #516: garbage u32-array count at the il2cpp array alloc of 0xf3b7f0.
 *
 * runs/b515log (xdraw.log):
 *   tid=1338 Loading.PreloadManager
 *   desc=0x101 pc=libil2cpp.so+0x2c3e0b8 far=0 esr=92000045
 *   ins+0 a9007c13 stp x19,xzr,[x0]     (x0 = NULL)
 *   x19=klass 0x8c38e6b0, x20=0x746665, x21=klass+0x135, x22=0x1d19994
 *   stk: libunity+0x10d5b74 <- 0xf3b84c <- 0xf3b860 <- 0xf3b37c
 * 0x2c3e068 is il2cpp_array_new_specific (klass, count); count = x20 =
 * 0x746665 = ASCII "eft" from the desynced stream (same bytes as #420).
 * The count reached it through libunity 0xf3b7f0 -> bl 10d5b58 at 0xf3b85c:
 *   0xf3b844 ldr x0,[x20,#56]   (klass)
 *   0xf3b848 bl  10d5eb4        (element size)
 *   0xf3b84c ldr x8,[x20,#56]
 *   0xf3b850 sxtw x1,w0
 *   0xf3b854 ldr x2,[sp,#16]    (count read by helper 0xf3b8bc)
 *   0xf3b858 mov x0,x8
 *   0xf3b85c bl  10d5b58        -> il2cpp_array_new_specific -> alloc NULL
 * The count 0x746665 passed as401's 64M threshold, then the ~30 MB alloc
 * returned NULL (heap 2177/47 MB at line 16783, five 256 MB heap-fallback
 * blocks) and the stock stp wrote to NULL. Clamp implausible counts
 * (> 2M elements = 8 MB of u32, the st477 rule) to 0 before the call and
 * write the clamp back to the stock count slot [sp,#16] so the later
 * memcpy at 0xf3b8a0 (as420) copies 0 bytes. Verify-first on the four
 * words at 0xf3b84c.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_as516_cont;   /* -> libunity+0xf3b85c */
__attribute__((used)) static uint64_t nx_as516_hits;
__attribute__((used, noinline)) static uint64_t nx_as516_check(uint64_t klass, uint64_t esz,
    uint64_t count, uint64_t stream, uint64_t obj, uint64_t desc) {
  if (count <= 0x00200000ull) return count;
  uint64_t n = ++nx_as516_hits;
  if (n <= 8u || (n & 63u) == 0u) {
    uint64_t cur = 0, lim = 0;
    nx_as401_rd(stream + 56, &cur);
    nx_as401_rd(stream + 72, &lim);
    debugPrintf("[as516] implausible u32-array count #%llu count=0x%llx (%llu elems, %llu MB) "
                "esz=%llu klass=0x%llx stream=0x%llx cur=0x%llx lim=0x%llx obj=0x%llx "
                "desc=0x%llx -> empty\n",
                (unsigned long long)n, (unsigned long long)count,
                (unsigned long long)count,
                (unsigned long long)((count * (esz ? esz : 4ull)) >> 20),
                (unsigned long long)esz, (unsigned long long)klass,
                (unsigned long long)stream, (unsigned long long)cur,
                (unsigned long long)lim, (unsigned long long)obj,
                (unsigned long long)desc);
  }
  return 0;
}
__attribute__((naked)) static void nx_tramp_as516(void) {
  __asm__ volatile(
    "ldr x8, [x20, #56]\n"               /* displaced 0xf3b84c */
    "sxtw x1, w0\n"                      /* displaced 0xf3b850 */
    "ldr x2, [sp, #16]\n"                /* displaced 0xf3b854 */
    "mov x0, x8\n"                       /* displaced 0xf3b858 */
    "mov w9, #0x00200000\n"
    "cmp x2, x9\n"
    "b.ls 1f\n"
    "sub sp, sp, #48\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x8, [sp, #16]\n"
    "str x30, [sp, #32]\n"
    "mov x3, x21\n"                      /* stream */
    "mov x4, x19\n"                      /* target object */
    "mov x5, x20\n"                      /* type descriptor */
    "adrp x16, nx_as516_check\n"
    "add x16, x16, :lo12:nx_as516_check\n"
    "blr x16\n"
    "mov x2, x0\n"
    "str x2, [sp, #64]\n"                /* clamp caller's [sp,#16] */
    "ldr x0, [sp, #0]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x8, [sp, #24]\n"
    "ldr x30, [sp, #32]\n"
    "add sp, sp, #48\n"
    "1:\n"
    "adrp x16, nx_ret_as516_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_as516_cont]\n"
    "br x16\n"                           /* -> 0xf3b85c bl 10d5b58 */
  );
}
#define NX_AS516_VA 0xf3b84cu
static void nx_as516_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9401e88u, 0x93407c01u, 0xf9400be2u, 0xaa0803e0u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_AS516_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[as516] SKIP: u32-array alloc site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_as516_cont = ub + 0xf3b85cu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_as516,
    (uint32_t)((uintptr_t)nx_tramp_as516 >> 32),
  };
  so_patch_code((void *)(ub + NX_AS516_VA), patch, sizeof patch);
  debugPrintf("[as516] hooked u32-array alloc @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_AS516_VA), (void *)nx_tramp_as516,
              (void *)nx_ret_as516_cont);
}

/* ---------------------------------------------------------------------------
 * Build #517: garbage u32-vector count in the SHARED stream reader 0x75a25c.
 *
 * runs/b516log (xdraw.log):
 *   tid=3845 Loading.PreloadManager
 *   desc=0x101 pc=aota_nx+0x943c48 far=0 esr=92000045   (= memset+0x88)
 *   ins+0 3d800000 str q0,[x0]      (x0 = 0, x1 = 0, x2 = 0xfe000000)
 *   lr=libunity+0x75a2b0            (after bl 0x7398a4 in 75a25c)
 *   stk: libunity+0xf3ebe4 <- 0xf3b37c
 * 0x75a25c is the shared "read u32 count + resize vector" helper (19 call
 * sites: 0xf3af50, 0xf3ebe0, ...). It reads the count at 75a294/75a288, stores
 * it at [sp,#12], then:
 *   75a2a0 sxtw x1,w8; mov x0,x20; mov w2,#1; bl 0x7398a4 (grow)
 *   75a2b0 ldr w8,[sp,#12]; cbz; ldr x1,[x20]; lsl x2,w8,#2; bl 0xf9cc3c
 * 0x7398a4 (the vector grow helper) tail-calls memset(base+old*4, 0, (new-old)*4)
 * and faults with NULL base when the count is garbage. Here w8 was 0x3f800000
 * (float 1.0f) read from the desynced stream (bad mode again: 24 [rd478] SHORT,
 * 324 layout warnings, 22 foundv=0; [as516] and [as401] never fired).
 * Clamp counts > 2M elements (= 8 MB of u32, the st477 rule) to 0: write 0 into
 * the stock count slot [sp,#12] and skip the grow/read; the stock reload at
 * 75a2b0 takes its own cbz and returns with an empty vector. Ordinary counts
 * replay the four displaced words unchanged. Verify-first on the 4 words.
 * --------------------------------------------------------------------------- */
volatile uint64_t nx_ret_as517_cont;   /* -> libunity+0x75a2b0 */
volatile uint64_t nx_as517_resize;     /* -> libunity+0x7398a4 */
__attribute__((used)) static uint64_t nx_as517_hits;
__attribute__((used, noinline)) static void nx_as517_bad(uint64_t stream, uint64_t dst,
                                                         uint32_t count, uint64_t lr) {
  uint64_t n = ++nx_as517_hits;
  if (n > 8 && (n & 63u) != 0u) return;
  uint64_t cur = 0, lim = 0, f0 = 0, f1 = 0, f2 = 0, f3 = 0;
  nx_as401_rd(stream + 56, &cur);
  nx_as401_rd(stream + 72, &lim);
  nx_as401_rd(stream + 0x00, &f0); nx_as401_rd(stream + 0x08, &f1);
  nx_as401_rd(stream + 0x10, &f2); nx_as401_rd(stream + 0x18, &f3);
  debugPrintf("[as517] implausible u32-vector count #%llu count=0x%x (%u elems, %u MB) "
              "stream=0x%llx dst=0x%llx cur=0x%llx lim=0x%llx room=0x%llx lr=0x%llx -> empty\n",
              (unsigned long long)n, (unsigned)count, (unsigned)count,
              (unsigned)(((uint64_t)count * 4u) >> 20),
              (unsigned long long)stream, (unsigned long long)dst,
              (unsigned long long)cur, (unsigned long long)lim,
              (unsigned long long)(lim > cur ? lim - cur : 0),
              (unsigned long long)lr);
  debugPrintf("[as517] stream+00=0x%llx 0x%llx 0x10=0x%llx 0x18=0x%llx\n",
              (unsigned long long)f0, (unsigned long long)f1,
              (unsigned long long)f2, (unsigned long long)f3);
}
__attribute__((naked)) static void nx_tramp_as517(void) {
  __asm__ volatile(
    "mov w9, #0x00200000\n"              /* 2M elements = 8 MB of u32 */
    "cmp w8, w9\n"
    "b.ls 1f\n"
    "str wzr, [sp, #12]\n"                /* stock reloads count from here */
    "stp x30, x0, [sp, #-16]!\n"
    "mov x0, x19\n"                       /* stream */
    "mov x1, x20\n"                       /* destination vector */
    "mov w2, w8\n"                        /* count */
    "mov x3, x30\n"                       /* caller lr */
    "adrp x16, nx_as517_bad\n"
    "add x16, x16, :lo12:nx_as517_bad\n"
    "blr x16\n"
    "ldp x30, x0, [sp], #16\n"
    "b 2f\n"
    "1:\n"
    "sxtw x1, w8\n"                       /* displaced 0x75a2a0 */
    "mov x0, x20\n"                       /* displaced 0x75a2a4 */
    "mov w2, #1\n"                        /* displaced 0x75a2a8 */
    "stp x30, x0, [sp, #-16]!\n"
    "adrp x16, nx_as517_resize\n"
    "ldr x16, [x16, :lo12:nx_as517_resize]\n"
    "blr x16\n"                           /* displaced 0x75a2ac */
    "ldp x30, x0, [sp], #16\n"
    "2:\n"
    "adrp x16, nx_ret_as517_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_as517_cont]\n"
    "br x16\n"                            /* -> 0x75a2b0 ldr w8,[sp,#12]; cbz */
  );
}
#define NX_AS517_VA 0x75a2a0u
static void nx_as517_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x93407d01u, 0xaa1403e0u, 0x52800022u, 0x97ff7d7eu };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_AS517_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[as517] SKIP: u32-vector count read mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_as517_cont = ub + 0x75a2b0u;
  nx_as517_resize = ub + 0x7398a4u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_as517,
    (uint32_t)((uintptr_t)nx_tramp_as517 >> 32),
  };
  so_patch_code((void *)(ub + NX_AS517_VA), patch, sizeof patch);
  debugPrintf("[as517] hooked shared u32-vector count read @ %p -> tramp %p cont %p resize %p\n",
              (void *)(ub + NX_AS517_VA), (void *)nx_tramp_as517,
              (void *)nx_ret_as517_cont, (void *)nx_as517_resize);
}

/* ---------------------------------------------------------------------------
 * Build #527: hash-map grow with a garbage count after the asset stream
 * desynced (#526).
 *
 * runs/b526log (xdraw.log):
 *   [xd] faulting thread tid=1671 (Loading.PreloadManager)
 *   [xd] desc=0x101 pc=sdmc:/switch/aota/libunity.so+0x72eb00 far=0x20 esr=92000045
 *   [xd] lr=sdmc:/switch/aota/libunity.so+0x72ead8
 *   x0=0 x19=0x3c23d70a x20=0x4e77110448 x22=0
 * pc = libunity+0x72eb00 = `strh w10,[x9]` with x9 = x22*0x28 + [x20] + 0x20
 * (far=0x20 because the map's entries base [x20] was NULL after the 40 GB
 * grow failed with OOM).  0x72eaac is the shared 0x28-byte-entry map grow:
 *   0x72eaac str x30,[sp,#-48]! ; stp x22,x21 ; stp x20,x19 ;
 *   0x72eab8 ldp x22,x8,[x0,#16] ; ... ; 0x72eacc bl 0x72eb7c (grow)
 *   0x72ead8 str x19,[x20,#16] ; clear entries old..new
 * Caller 0xf3bd68 (`bl 0x72eaac`) reads a u32 count from its stream at
 * 0xf3bd44 and passes it as the new count (w2=1).  In #526 the desynced
 * stream gave count 0x3c23d70a (from the Resource stream text), the grow
 * failed, [x20] stayed NULL and the init loop wrote NULL+0x20.
 *
 * Guard at entry 0x72eaac: if new count > 2M entries (80 MB of 0x28 bytes)
 * log [ht527] and return without touching the map.  Callers reload [vec+16]
 * (old count, 0 here) and take their own cbz -> skip the entry loop.
 * Normal counts replay the four displaced words unchanged.
 * --------------------------------------------------------------------------- */
volatile uint64_t nx_ht527_cont;       /* -> libunity+0x72eabc */
__attribute__((used)) static unsigned nx_ht527_hits;
__attribute__((used, noinline)) int nx_ht527_grow(uint64_t map, uint64_t newcnt,
                                                        uint64_t lr) {
  if (newcnt <= 0x00200000ull) return 0;
  unsigned n = ++nx_ht527_hits;
  if (n > 8u && (n & 63u) != 0u) return 1;
  uint64_t base = 0, cnt = 0, cap = 0;
  if (map && nx365_readable((uintptr_t)map, 32)) {
    base = *(volatile uint64_t *)(uintptr_t)map;
    cnt  = *(volatile uint64_t *)(uintptr_t)(map + 16);
    cap  = *(volatile uint64_t *)(uintptr_t)(map + 24);
  }
  debugPrintf("[ht527] implausible hash-map grow #%u map=%p new=%llu base=%p count=%llu cap=%llu lr=%p -> skipped\n",
              n, (void *)(uintptr_t)map, (unsigned long long)newcnt,
              (void *)(uintptr_t)base, (unsigned long long)cnt,
              (unsigned long long)cap, (void *)(uintptr_t)lr);
  return 1;
}
__attribute__((naked)) static void nx_tramp_ht527(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "mov x2, x30\n"                      /* caller lr */
    "bl nx_ht527_grow\n"
    "mov w9, w0\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "cbnz w9, .Lht527_skip\n"
    "str x30, [sp, #-48]!\n"              /* displaced 0x72eaac */
    "stp x22, x21, [sp, #16]\n"           /* displaced 0x72eab0 */
    "stp x20, x19, [sp, #32]\n"           /* displaced 0x72eab4 */
    "ldp x22, x8, [x0, #16]\n"            /* displaced 0x72eab8 */
    "adrp x16, nx_ht527_cont\n"
    "ldr x16, [x16, :lo12:nx_ht527_cont]\n"
    "br x16\n"
    ".Lht527_skip:\n"
    "ret\n"
  );
}
#define NX_HT527_VA 0x72eaacu
static void nx_ht527_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf81d0ffeu, 0xa90157f6u, 0xa9024ff4u, 0xa9412016u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_HT527_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[ht527] SKIP: map-grow prologue mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ht527_cont = ub + 0x72eabcu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_ht527,
    (uint32_t)((uintptr_t)nx_tramp_ht527 >> 32),
  };
  so_patch_code((void *)(ub + NX_HT527_VA), patch, sizeof patch);
  debugPrintf("[ht527] hooked hash-map grow @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_HT527_VA), (void *)nx_tramp_ht527,
              (void *)nx_ht527_cont);
}

/* ---------------------------------------------------------------------------
 * Build #529: NULL-vtable virtual call in the PreloadManager finalize path
 * after the bad-mode desync (#528).
 *
 * runs/b528log (xdraw.log):
 *   [xd] faulting thread tid=2108 (Loading.PreloadManager)
 *   [xd] desc=0x101 pc=libunity.so+0xf85b6c far=0x20 esr=92000005
 *   [xd] lr=libunity.so+0xf85b60
 *   x0=0x40484e9a30 x8=0 x23/x24/x28=0x4048071840
 * pc = libunity+0xf85b6c = `ldr x8,[x8,#32]` after `ldr x8,[x0]`; [x0]
 * (the object's vtable) was 0.  0xf85b14 is the job finalize:
 *   0xf85b5c bl f84bb8 ; 0xf85b60 ldr x23,[sp,#8] ; ldr x0,[x23,#32]
 *   0xf85b68 ldr x8,[x0] ; 0xf85b6c ldr x8,[x8,#32] ; 0xf85b70 blr x8
 *   0xf85b74 mov w8,#1 ; str x20,[x23,#24] ; strb w22,[x23,#40] ; ...
 * The virtual call's return value is ignored (w8 is reloaded with #1 right
 * after), so when the object / vtable / method slot is NULL or not code,
 * log [pv529] and skip the call; the job is still marked done.
 * ------------------------------------------------------------------------- */
#define NX_PV529_VA 0xf85b60u
static void nx_rmw442_install_one(uintptr_t ub, uint32_t va, const uint32_t exp[4],
                                  void *tramp, const char *what);
volatile uint64_t nx_pv529_cont;       /* -> libunity+0xf85b74 */
typedef struct {
  unsigned calls, bad;
  uintptr_t job, obj, vt, vte, lr;
  int tid;
} nx_rec529_t;
__attribute__((used)) static nx_rec529_t nx_rec529;
__attribute__((used)) static unsigned nx_pv529_calls, nx_pv529_bad;
const void *nx_rec529_ptr(void) { return (const void *)&nx_rec529; }
extern int xd_exec_ok(uintptr_t addr);
extern int gettid_fake(void);
__attribute__((used, noinline)) int nx_pv529_check(uint64_t obj, uint64_t job,
                                                  uint64_t lr) {
  nx_pv529_calls++;
  uint64_t vt = 0, vte = 0;
  int ok = 0;
  if (obj && nx365_readable((uintptr_t)obj, 8)) {
    vt = *(volatile uint64_t *)(uintptr_t)obj;
    if (vt && nx365_readable((uintptr_t)vt, 0x28)) {
      vte = *(volatile uint64_t *)(uintptr_t)(vt + 0x20);
      if (xd_exec_ok((uintptr_t)vte)) ok = 1;
    }
  }
  if (!ok) {
    unsigned b = ++nx_pv529_bad;
    nx_rec529.calls = nx_pv529_calls; nx_rec529.bad = nx_pv529_bad;
    nx_rec529.job = job; nx_rec529.obj = obj; nx_rec529.vt = vt;
    nx_rec529.vte = vte; nx_rec529.lr = lr; nx_rec529.tid = gettid_fake();
    if (b <= 16u || (b & 63u) == 0u)
      debugPrintf("[pv529] bad vtable #%u job=%p obj=%p vt=%p vte=%p lr=%p tid=%d calls=%u bad=%u -> skip call\n",
                  b, (void *)(uintptr_t)job, (void *)(uintptr_t)obj,
                  (void *)(uintptr_t)vt, (void *)(uintptr_t)vte,
                  (void *)(uintptr_t)lr, gettid_fake(), nx_pv529_calls, b);
  }
  return ok;
}
__attribute__((naked)) static void nx_tramp_pv529(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "ldr x23, [sp, #104]\n"        /* displaced 0xf85b60: [caller sp+8] */
    "ldr x0, [x23, #32]\n"         /* displaced 0xf85b64 */
    "mov x1, x23\n"
    "mov x2, x30\n"
    "bl nx_pv529_check\n"
    "mov w9, w0\n"
    "cbnz w9, .Lpv529_call\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x30, [sp, #64]\n"
    "add sp, sp, #96\n"
    "adrp x16, nx_pv529_cont\n"
    "ldr x16, [x16, :lo12:nx_pv529_cont]\n"
    "br x16\n"
    ".Lpv529_call:\n"
    "ldr x0, [x23, #32]\n"          /* 0xf85b64 value: x0 = obj, not saved x0 */
    "ldr x8, [x0]\n"               /* displaced 0xf85b68 */
    "ldr x8, [x8, #32]\n"          /* displaced 0xf85b6c */
    "blr x8\n"                      /* displaced 0xf85b70 */
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x30, [sp, #64]\n"
    "add sp, sp, #96\n"
    "adrp x16, nx_pv529_cont\n"
    "ldr x16, [x16, :lo12:nx_pv529_cont]\n"
    "br x16\n"
  );
}
static void nx_pv529_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf94007f7u, 0xf94012e0u, 0xf9400008u, 0xf9401108u };
  nx_pv529_cont = ub + 0xf85b74u;
  nx_rmw442_install_one(ub, NX_PV529_VA, exp, (void *)nx_tramp_pv529, "pv529");
}

/* ---------------------------------------------------------------------------
 * Build #530: CustomRenderTextureManager::InitCustomRenderTextures shader
 * lookup returned NULL (runs/b529log xdraw.log):
 *   [xd] faulting thread tid=2260 (Unity Main Thread)
 *   [xd] desc=0x101 pc=libunity.so+0xe73e3c far=0 esr=92000005
 *   [xd] lr=libunity.so+0xe73e3c x20=0
 *   ins+0 = f9400288 ldr x8,[x20]   (inside libunity+0xe73e0c)
 * Caller libunity+0xd6a028 (function d69fec, strings show
 * ./Runtime/Graphics/CustomRenderTextureManager.cpp / InitCustomRenderTextures):
 *   bl e619d8  (look up shader "Hidden/BlitCopy" in the engine table)
 *   w1=0x3d; w2=0; bl e73e0c   <- x0 = lookup result
 * libunity+0xe73e0c saves x20=x0 then does `ldr x8,[x20]` at 0xe73e3c.
 * #529 ran in bad mode (406 serialization layout errors) and the lookup
 * returned NULL.  Guard the entry: when x0 is NULL, log [crt530] and return
 * 0; otherwise replay the four displaced words and continue at 0xe73e1c.
 * ------------------------------------------------------------------------- */
#define NX_CRT530_VA 0xe73e0cu
volatile uint64_t nx_crt530_cont;       /* -> libunity+0xe73e1c */
__attribute__((used)) static unsigned nx_crt530_hits;
__attribute__((used, noinline)) static void nx_crt530_null(uint64_t lr) {
  unsigned n = ++nx_crt530_hits;
  if (n <= 8u || (n & 63u) == 0u)
    debugPrintf("[crt530] shader lookup NULL -> skip e73e0c, return 0 (lr=%p #%u)\n",
                (void *)(uintptr_t)lr, n);
}
__attribute__((naked)) static void nx_tramp_crt530(void) {
  __asm__ volatile(
    "cbnz x0, .Lcrt530_ok\n"
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "mov x0, x30\n"
    "bl nx_crt530_null\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x30, [sp, #64]\n"
    "add sp, sp, #96\n"
    "mov x0, xzr\n"
    "ret\n"
    ".Lcrt530_ok:\n"
    "stp x30, x21, [sp, #-32]!\n"    /* displaced 0xe73e0c */
    "stp x20, x19, [sp, #16]\n"     /* displaced 0xe73e10 */
    "mov w19, w1\n"                  /* displaced 0xe73e14 */
    "mov x20, x0\n"                  /* displaced 0xe73e18 */
    "adrp x16, nx_crt530_cont\n"
    "ldr x16, [x16, :lo12:nx_crt530_cont]\n"
    "br x16\n"
  );
}
static void nx_crt530_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xa9be57feu, 0xa9014ff4u, 0x2a0103f3u, 0xaa0003f4u };
  nx_crt530_cont = ub + 0xe73e1cu;
  nx_rmw442_install_one(ub, NX_CRT530_VA, exp, (void *)nx_tramp_crt530, "crt530");
}

/* ---------------------------------------------------------------------------
 * Build #491: the same desynced-stream garbage count, at the 24-byte vector
 * reader (libunity+0xf3f85c).
 *
 * runs/b490log (xdraw.log):
 *   [xd] faulting thread tid=1864 (Loading.PreloadManager)
 *   [xd] desc=0x101 pc=aota_nx+0x943bc8 far=0 esr=92000045
 *   [xd] lr=libunity.so+0xf3f8b4
 *   [xd] x0=0 x1=0 x2=0x5e8000000
 * pc = aota_nx+0x943bc8 = memset+0x88 (`str q0,[x0]` with x0=0); lr is right
 * after `bl 0x73bb28` at 0xf3f8b0. 0xf3f85c reads a 4-byte count from its
 * stream (`ldr w8,[x8]` / `ldr w8,[sp,#12]`) then:
 *   0xf3f8a4: sxtw x1,w8; mov x0,x20; mov w2,#1; bl 0x73bb28
 * 0x73bb28 is the grow helper for 24-byte-element vectors. It stores the new
 * count, then tail-calls memset(base+old*24, 0, (new-old)*24). With the count
 * read as 0x3f000000 (1.06e9 elements -> 25 GB, x2=0x5e8000000), the grow fails
 * (base stays NULL) and memset(NULL) faults. Same trigger as #400/#401: a
 * `different serialization layout` object leaves the stream one object out of
 * step (248 such warnings in #490, plus 1 corrupted sharedassets0.assets).
 * #401's 0xf3b900 hook cannot see this site (different helper, 0x73bb28 vs
 * 0x5a31a8). Guard: counts >= 16M elements (384 MB of 24-byte items) are
 * treated as garbage -- log stream/dst/count, store 0 into the vector count
 * [x20+16] so the stock loop at 0xf3f8b4 (ldr x8,[x20,#16]; cbz) returns, and
 * skip the resize. Ordinary counts replay the four displaced words unchanged.
 * Verify-first: the four words at 0xf3f8a4 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_as491_cont;   /* -> libunity+0xf3f8b4 */
volatile uint64_t nx_as491_resize;     /* -> libunity+0x73bb28 */
__attribute__((used)) static uint64_t nx_as491_hits;
__attribute__((used, noinline)) static void nx_as491_bad(uint64_t stream, uint64_t dst,
                                                         uint32_t count, uint64_t lr) {
  uint64_t n = ++nx_as491_hits;
  if (n > 8 && (n & 63u) != 0u) return;
  uint64_t f0 = 0, f1 = 0, f2 = 0, f3 = 0, f4 = 0, f5 = 0, f6 = 0, f7 = 0;
  nx_as401_rd(stream + 0x00, &f0); nx_as401_rd(stream + 0x08, &f1);
  nx_as401_rd(stream + 0x10, &f2); nx_as401_rd(stream + 0x18, &f3);
  nx_as401_rd(stream + 0x20, &f4); nx_as401_rd(stream + 0x28, &f5);
  nx_as401_rd(stream + 0x30, &f6); nx_as401_rd(stream + 0x38, &f7);
  debugPrintf("[as491] implausible 24B-vector count #%llu count=0x%x (%u elems, %u MB) "
              "stream=0x%llx dst=0x%llx lr=0x%llx -> empty\n",
              (unsigned long long)n, (unsigned)count, (unsigned)count,
              (unsigned)(((uint64_t)count * 24u) >> 20),
              (unsigned long long)stream, (unsigned long long)dst,
              (unsigned long long)lr);
  debugPrintf("[as491] stream+00=0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n",
              (unsigned long long)f0, (unsigned long long)f1, (unsigned long long)f2,
              (unsigned long long)f3, (unsigned long long)f4, (unsigned long long)f5,
              (unsigned long long)f6, (unsigned long long)f7);
}
__attribute__((naked)) static void nx_tramp_as491(void) {
  __asm__ volatile(
    "mov w9, #0x01000000\n"              /* 16M elements = 384 MB of 24-byte items */
    "cmp w8, w9\n"
    "b.hs 2f\n"                           /* implausible count: do not resize */
    "sxtw x1, w8\n"                       /* displaced stock 0xf3f8a4 */
    "mov x0, x20\n"                       /* displaced stock 0xf3f8a8 */
    "mov w2, #1\n"                        /* displaced stock 0xf3f8ac */
    "stp x30, x0, [sp, #-16]!\n"
    "adrp x16, nx_as491_resize\n"
    "ldr x16, [x16, :lo12:nx_as491_resize]\n"
    "blr x16\n"                           /* displaced stock 0xf3f8b0 */
    "ldp x30, x0, [sp], #16\n"
    "b 3f\n"
    "2:\n"
    "str wzr, [x20, #16]\n"               /* vector stays empty; stock cbz returns */
    "stp x19, x30, [sp, #-16]!\n"
    "mov x0, x19\n"                       /* stream */
    "mov x1, x20\n"                       /* destination vector */
    "mov w2, w8\n"                        /* count */
    "mov x3, x30\n"                       /* caller lr */
    "adrp x16, nx_as491_bad\n"
    "add x16, x16, :lo12:nx_as491_bad\n"
    "blr x16\n"
    "ldp x19, x30, [sp], #16\n"
    "3:\n"
    "adrp x16, nx_ret_as491_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_as491_cont]\n"
    "br x16\n"                            /* -> 0xf3f8b4, ldr x8,[x20,#16]; cbz */
  );
}
#define NX_AS491_VA 0xf3f8a4u
static void nx_as491_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x93407d01u, 0xaa1403e0u, 0x52800022u, 0x97dff09eu };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_AS491_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[as491] SKIP: 24B-vector count read mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_as491_cont = ub + 0xf3f8b4u;
  nx_as491_resize = ub + 0x73bb28u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_as491,
    (uint32_t)((uintptr_t)nx_tramp_as491 >> 32),
  };
  so_patch_code((void *)(ub + NX_AS491_VA), patch, sizeof patch);
  debugPrintf("[as491] hooked 24B-vector count read @ %p -> tramp %p cont %p resize %p\n",
              (void *)(ub + NX_AS491_VA), (void *)nx_tramp_as491,
              (void *)nx_ret_as491_cont, (void *)nx_as491_resize);
}

/* ---------------------------------------------------------------------------
 * Build #420: a NULL array copy inside the stream reader (0xf3b7f0).
 *
 * runs/b419 (xdraw.log):
 *   [xd] faulting thread tid=1503
 *   [xd] desc=0x101 pc=0x18c906d9d0 far=0 esr=92000005
 *   [xd] lr=sdmc:/switch/aota/libunity.so+0xf3b8a4
 *   [xd] ins+0 0x18c906d9d0: a940342c   (ldp w12,w13,[x1] inside memcpy)
 *   [xd] x0=0x65e92d7020 x1=0 x2=0x1d19994 x8=0x746665
 * lr = 0xf3b8a4 is exactly the instruction after `bl memcpy` in the helper at
 * 0xf3b7f0, i.e. `bl 0x1690900` at 0xf3b8a0 (`ldr w8,[x19,#8]` / `ldr x1,[sp]`
 * / `lsl x2,x8,#2` / `bl memcpy`). So the engine asked memcpy to read 0x746665
 * * 4 = 30.5 MB from a NULL source into the object's vector.
 *
 * x1 is the array the sibling reader (0xf3b8bc, hooked as #401) just built in
 * the caller's 32-byte stream scratch; it came back empty, while `[x19+8]`
 * held a count that was never re-read into it. The log names the trigger in
 * plain words just before the fault:
 *   Unity: A scripted object (probably Rewired.Data.Mapping.HardwareJoystickMap?)
 *     has a different serialization layout when loading.
 *     (Read 1788 bytes but expected 4912 bytes)
 * i.e. the same desynced-stream family as #400/#401/#416, one object earlier:
 * the mismatch leaves the next read producing a count with no data.
 *
 * The #401 guard cannot see this site (different function, no shared tail), so
 * hook 0xf3b894: helper gets dst (x0, the pointer the resize call returned),
 * src (x1 = [sp]) and the count, and answers "skip" only when the count is
 * non-zero and either pointer is NULL -- the exact state that faults. The skip
 * path zeroes the object's count ([obj+8]) so nothing later walks the phantom
 * array, and jumps straight to 0xf3b8a4; ordinary copies replay the four
 * displaced words (the `bl` via blr, with x30 saved).
 * Verify-first: the four words at 0xf3b894 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_as420_cont;    /* -> libunity+0xf3b8a4 */
volatile uint64_t nx_as420_memcpy;      /* -> libunity+0x1690900 */
__attribute__((used)) static uint64_t nx_as420_hits;
__attribute__((used, noinline)) static int nx_as420_guard(uint64_t dst, uint64_t src,
                                                         uint64_t obj, uint32_t count) {
  if (!count || (dst && src)) return 0;
  uint64_t n = ++nx_as420_hits;
  if (obj) *(volatile uint32_t *)(obj + 8) = 0;   /* leave the array empty */
  if (n <= 8 || (n & 1015u) == 0u)
    debugPrintf("[as420] NULL array copy #%llu count=0x%x (%u elems, %u MB) dst=0x%llx "
                "src=0x%llx obj=0x%llx -> empty\n",
                (unsigned long long)n, (unsigned)count, (unsigned)count,
                (unsigned)(((uint64_t)count * 4u) >> 20),
                (unsigned long long)dst, (unsigned long long)src,
                (unsigned long long)obj);
  return 1;
}
__attribute__((naked)) static void nx_tramp_as420(void) {
  __asm__ volatile(
    "stp x0, x1, [sp, #-48]!\n"
    "stp x2, x3, [sp, #16]\n"
    "str x30, [sp, #32]\n"
    "ldr w3, [x19, #8]\n"                 /* count the stock instruction loads */
    "mov x2, x19\n"                       /* obj */
    /* #484: stock memcpy src is the caller's [sp] (loaded by displaced
     * 0xf3b898), NOT the stale x1 left by il2cpp_array_element_addr (x1 was
     * set to 0 at 0xf3b888 and never touched).  #483 showed src=0x0 on every
     * one of 1700+ hits.  Caller sp = our sp + 48 after the push below. */
    "ldr x9, [sp, #48]\n"
    "mov x1, x9\n"
    "adrp x16, nx_as420_guard\n"
    "add x16, x16, :lo12:nx_as420_guard\n"
    "blr x16\n"
    "cbnz w0, 1f\n"                       /* NULL with a non-zero count: skip */
    "ldp x2, x3, [sp, #16]\n"
    "ldr x30, [sp, #32]\n"
    "ldp x0, x1, [sp], #48\n"
    "ldr w8, [x19, #8]\n"                 /* displaced stock 0xf3b894 */
    "ldr x1, [sp]\n"                      /* displaced stock 0xf3b898 */
    "lsl x2, x8, #2\n"                    /* displaced stock 0xf3b89c */
    "stp x30, x16, [sp, #-16]!\n"
    "adrp x16, nx_as420_memcpy\n"
    "ldr x16, [x16, :lo12:nx_as420_memcpy]\n"
    "blr x16\n"                           /* displaced stock 0xf3b8a0 */
    "ldp x30, x16, [sp], #16\n"
    "b 2f\n"
    "1:\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldr x30, [sp, #32]\n"
    "ldp x0, x1, [sp], #48\n"
    "2:\n"
    "adrp x16, nx_ret_as420_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_as420_cont]\n"
    "br x16\n"                            /* -> 0xf3b8a4 */
  );
}
#define NX_AS420_VA 0xf3b894u
static void nx_as420_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xb9400a68u, 0xf94003e1u, 0xd37ef502u, 0x941d5418u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_AS420_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[as420] SKIP: NULL array copy site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_as420_cont = ub + 0xf3b8a4u;
  nx_as420_memcpy = ub + 0x1690900u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_as420,
    (uint32_t)((uintptr_t)nx_tramp_as420 >> 32),
  };
  so_patch_code((void *)(ub + NX_AS420_VA), patch, sizeof patch);
  debugPrintf("[as420] hooked NULL array copy @ %p -> tramp %p cont %p memcpy %p\n",
              (void *)(ub + NX_AS420_VA), (void *)nx_tramp_as420,
              (void *)nx_ret_as420_cont, (void *)nx_as420_memcpy);
}

/* ---------------------------------------------------------------------------
 * Build #427: a string assign built from a garbage length (0x583f38).
 *
 * runs/b426log (xdraw.log):
 *   [xd] desc=0x101 pc=sdmc:/switch/aota/libunity.so+0x583f50 far=0 esr=92000045
 *   [xd] lr=sdmc:/switch/aota/libunity.so+0x583f50
 *   [xd] ins-4 ...+0x583f4c: 9444326d   bl memcpy@plt
 *   [xd] ins+0 ...+0x583f50: 38356aff   strb wzr,[x23, x21]
 *   [xd] x20 00000000656d6167   ("game" -- a word of text, not a length)
 *   [xd] x21 0  x23 0
 * pc == lr because memcpy returned: the fault is the NUL write right after it.
 * x23 is the buffer the stock code allocated at 0x583f3c (`bl 0x122bb3c`) and
 * it is NULL, while x20 -- the length the caller asked for -- holds ASCII
 * "game". So the reader handed this string the 4 bytes it read from a stream
 * that is out of step; the allocation of 0x656d6167 bytes fails, and the stock
 * epilogue then writes a terminator through a NULL pointer.
 *
 * The desync itself is already named in the same log:
 *   Unity: A scripted object (probably Rewired.Data.Mapping.HardwareJoystickMap?)
 *     has a different serialization layout when loading.
 *     (Read 980 bytes but expected 5284 bytes)
 *   Unity: The file '.../sharedassets0.assets' is corrupted! [Position out of bounds!]
 * and the #401 guard right after it reads a count of 0x206e6f69 ("ion ").
 * #401/#416/#420 cover the array sites; this one is the string site, so the
 * same rule is applied here: a length that no string in this game can have, or
 * an allocation that returns NULL, leaves the destination string untouched
 * (`b 0x583ee8`, the stock epilogue that returns x19) instead of faulting.
 * Ordinary lengths replay the four displaced words, the `bl` via blr.
 * Verify-first: the four words at 0x583f38 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ss427_cont;    /* -> libunity+0x583f48 */
volatile uint64_t nx_ss427_nop;     /* -> libunity+0x583ee8 (mov x0,x19; epilogue) */
volatile uint64_t nx_ss427_alloc;   /* -> libunity+0x122bb3c */
__attribute__((used)) static uint64_t nx_ss427_hits;
__attribute__((used, noinline)) static void nx_ss427_bad(uint64_t str, uint64_t len,
                                                         unsigned why) {
  uint64_t n = ++nx_ss427_hits;
  if (n > 8 && (n & 63u)) return;
  debugPrintf("[ss427] %s #%llu len=0x%llx (%u MB) str=0x%llx -> string kept unchanged\n",
              why == 1u ? "implausible string length" : "string buffer alloc returned NULL",
              (unsigned long long)n, (unsigned long long)len, (unsigned)len,
              (unsigned long long)str);
}
__attribute__((naked)) static void nx_tramp_ss427(void) {
  __asm__ volatile(
    "csel x22, x19, x9, cc\n"            /* displaced stock 0x583f38 (flags live) */
    "stp x0, x1, [sp, #-64]!\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "movz w16, #0x400, lsl #16\n"        /* 64 MB: no string here is that long */
    "cmp x20, x16\n"
    "b.hs 2f\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x0, [sp]\n"
    "ldr x30, [sp, #48]\n"
    "adrp x16, nx_ss427_alloc\n"
    "ldr x16, [x16, :lo12:nx_ss427_alloc]\n"
    "blr x16\n"                          /* displaced stock 0x583f3c */
    "add sp, sp, #64\n"
    "cbz x0, 3f\n"
    "mov x1, x22\n"                      /* displaced stock 0x583f40 */
    "mov x2, x21\n"                      /* displaced stock 0x583f44 */
    "adrp x16, nx_ss427_cont\n"
    "ldr x16, [x16, :lo12:nx_ss427_cont]\n"
    "br x16\n"                           /* -> 0x583f48 (stock memcpy + NUL) */
    "2:\n"
    "add sp, sp, #64\n"
    "mov x0, x19\n"
    "mov x1, x20\n"
    "mov w2, #1\n"
    "adrp x16, nx_ss427_bad\n"
    "add x16, x16, :lo12:nx_ss427_bad\n"
    "blr x16\n"
    "b 4f\n"
    "3:\n"
    "mov x0, x19\n"
    "mov x1, x20\n"
    "mov w2, #2\n"
    "adrp x16, nx_ss427_bad\n"
    "add x16, x16, :lo12:nx_ss427_bad\n"
    "blr x16\n"
    "4:\n"
    "adrp x16, nx_ss427_nop\n"
    "ldr x16, [x16, :lo12:nx_ss427_nop]\n"
    "br x16\n"                           /* -> 0x583ee8, stock epilogue */
  );
}
#define NX_SS427_VA 0x583f38u
static void nx_ss427_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x9a893276u, 0x94329f00u, 0xaa1603e1u, 0xaa1503e2u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_SS427_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[ss427] SKIP: string assign site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ss427_cont = ub + 0x583f48u;
  nx_ss427_nop = ub + 0x583ee8u;
  nx_ss427_alloc = ub + 0x122bb3cu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_ss427,
    (uint32_t)((uintptr_t)nx_tramp_ss427 >> 32),
  };
  so_patch_code((void *)(ub + NX_SS427_VA), patch, sizeof patch);
  debugPrintf("[ss427] hooked string assign @ %p -> tramp %p cont %p nop %p alloc %p\n",
              (void *)(ub + NX_SS427_VA), (void *)nx_tramp_ss427,
              (void *)nx_ss427_cont, (void *)nx_ss427_nop, (void *)nx_ss427_alloc);
}

/* ---------------------------------------------------------------------------
 * Build #421: what does an object look like when its script class is NULL?
 *
 * #420 removed the last crash (the memcpy guard never fired and no fault
 * happened), but the run still ends in a black screen with 358x "different
 * serialization layout" and 732x "The referenced script (Unknown) on this
 * Behaviour is missing!". That second line is format 0x140fdc, printed by
 * 0xf600a0..0xf60154 when w20 == -7, and the name falls back to the literal
 * "Unknown" at 0x1b5065: the class slot [obj+0x10] exists but holds the
 * "missing" state. Every caller asks an object for its class through the leaf
 * at 0xf81384 (`ldr x8,[x0,#16]; cbz x8; ldr x0,[x8]; ret`), so logging the
 * first NULL answers is the cheapest way to tell a data problem (PPtr words in
 * the object) from a resolution problem (class table). The probe keeps the
 * stock behaviour exactly: NULL stays NULL, non-NULL still returns [slot].
 * Verify-first: the four words at 0xf81384 are compared before patching.
 * ------------------------------------------------------------------------- */
__attribute__((used)) static uint64_t nx_sc421_calls, nx_sc421_nulls;
__attribute__((used, noinline)) static void nx_sc421_probe(uint64_t obj, uint64_t cls,
                                                           uint64_t lr) {
  nx_sc421_calls++;
  if (cls) {
    if ((nx_sc421_calls & 4095u) == 0u)
      debugPrintf("[sc421] calls=%llu null=%llu\n",
                  (unsigned long long)nx_sc421_calls, (unsigned long long)nx_sc421_nulls);
    return;
  }
  uint64_t n = ++nx_sc421_nulls;
  if (n > 32u && (n & 255u) != 0u) return;
  uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0, w4 = 0, w5 = 0, w6 = 0, w7 = 0, w8 = 0;
  int ok = (obj && nx365_readable((uintptr_t)obj, 0x48));
  if (ok) {
    const volatile uint64_t *p = (const volatile uint64_t *)(uintptr_t)obj;
    w0 = p[0]; w1 = p[1]; w2 = p[2]; w3 = p[3]; w4 = p[4];
    w5 = p[5]; w6 = p[6]; w7 = p[7]; w8 = p[8];
  }
  debugPrintf("[sc421] NULL class #%llu obj=0x%llx lr=0x%llx readable=%d calls=%llu "
              "w=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",
              (unsigned long long)n, (unsigned long long)obj, (unsigned long long)lr, ok,
              (unsigned long long)nx_sc421_calls,
              (unsigned long long)w0, (unsigned long long)w1, (unsigned long long)w2,
              (unsigned long long)w3, (unsigned long long)w4, (unsigned long long)w5,
              (unsigned long long)w6, (unsigned long long)w7, (unsigned long long)w8);
}
__attribute__((naked)) static void nx_tramp_sc421(void) {
  __asm__ volatile(
    "stp x0, x1, [sp, #-32]!\n"
    "str x30, [sp, #16]\n"
    "ldr x1, [x0, #16]\n"                 /* the class slot, as stock loads it */
    "mov x2, x30\n"                       /* caller, to name the site */
    "adrp x16, nx_sc421_probe\n"
    "add x16, x16, :lo12:nx_sc421_probe\n"
    "blr x16\n"
    "ldr x30, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n"
    "ldr x8, [x0, #16]\n"                 /* displaced stock 0xf81384 */
    "cbz x8, 1f\n"                        /* displaced stock 0xf81388 */
    "ldr x0, [x8]\n"                      /* displaced stock 0xf8138c */
    "ret\n"                              /* displaced stock 0xf81390 */
    "1:\n"
    "mov x0, xzr\n"                       /* displaced stock 0xf81394 */
    "ret\n"
  );
}
#define NX_SC421_VA 0xf81384u
static void nx_sc421_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400808u, 0xb4000068u, 0xf9400100u, 0xd65f03c0u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_SC421_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[sc421] SKIP: class-getter mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_sc421,
    (uint32_t)((uintptr_t)nx_tramp_sc421 >> 32),
  };
  so_patch_code((void *)(ub + NX_SC421_VA), patch, sizeof patch);
  debugPrintf("[sc421] hooked class-getter @ %p -> tramp %p\n",
              (void *)(ub + NX_SC421_VA), (void *)nx_tramp_sc421);
}

/* ---------------------------------------------------------------------------
 * Build #315: the registry array still reaches the introsort at 0xc52ff8 with
 * NULL element pointers. Test #314 (xd.log) faulted at libunity+0xc507e8,
 * far=0x18, esr=0x92000005 -- `ldr w8,[x0,#24]` in the comparator with x0=0
 * and x1=0. The comparator is the introsort callback, and the sort passes the
 * ELEMENT VALUES (c53078 `ldr x1,[x24]`, c53080 `ldr x0,[x8,#8]`), so two
 * slots of the array were 0 while the loop at 0xc5040c had walked the array
 * without seeing one. Dropping them at the loop head (#313) is therefore not
 * enough: the array can hold NULLs the cursor never visits (count/capacity
 * resize, or slots cleared after the cursor passed).
 *
 * So this build compacts the whole array immediately before the sort: the
 * four words at 0xc506dc (nop / adr x3,<cmp> / mov x1,x21 / bl 0xc52ff8) are
 * replaced by the usual ldr/br trampoline, which
 *   - calls nx_msg315_presort(x29): clamps count to capacity, drops every NULL
 *     element in place, zeroes the vacated tail, writes the new count back;
 *   - reloads data/count, recomputes end = data + count*8, reloads the
 *     comparator address (0xc507e8) and calls the STOCK introsort;
 *   - resumes at 0xc506ec (the per-entry `str w9,[x13,#28]` index pass),
 *     which then also cannot dereference a NULL entry.
 * x20/x19 are already restored from the frame at 0xc506cc and stay untouched;
 * the C helper preserves the callee-saved registers and the trampoline uses
 * only x0-x3 and x16. The first call prints one line to debug.log (base,
 * capacity, count before/after, dropped NULLs, the first eight NULL indices
 * and what the #313 loop-head drop had seen); later calls only accumulate in
 * bss, which the snoop thread prints as `[msg315]`. */
typedef struct {
  uintptr_t calls;
  uintptr_t base;
  uintptr_t size_before;
  uintptr_t size_after;
  uintptr_t cap;
  uintptr_t nulls;       /* total NULL elements dropped before the sort */
  uintptr_t head_nulls;  /* msg311_r.nulls at the first call */
  uintptr_t head_hit;    /* msg311_r.hit   at the first call */
  uintptr_t idx[8];      /* first eight NULL indices of the first call */
  /* #364: what the array looks like around the NULL run, so the next log can
   * tell a page wipe (whole page zero) from slots that were never written. */
  uintptr_t drops311;    /* msg311_r.drops at the first call */
  uintptr_t first_nonnull; /* index of the first non-NULL entry (~0 = none) */
  uintptr_t nzpage;      /* non-zero BYTES in the 4 KB page holding the data */
  uintptr_t tail0;       /* the 8 bytes just past the element count */
  uintptr_t tail1;
} msg315_rec;
__attribute__((used)) msg315_rec msg315_r;
volatile uint64_t nx_ret_msg315_sort;   /* -> libunity+0xc52ff8 (introsort) */
volatile uint64_t nx_ret_msg315_cmp;    /* -> libunity+0xc507e8 (comparator) */
volatile uint64_t nx_ret_msg315_after;  /* -> libunity+0xc506ec (index pass) */

__attribute__((used, noinline)) static uintptr_t nx_msg315_presort(uintptr_t hdr) {
  if (!hdr) return 0;
  uintptr_t a   = *(volatile uintptr_t *)hdr;
  uintptr_t n   = *(volatile uintptr_t *)(hdr + 16);
  uintptr_t cap = *(volatile uintptr_t *)(hdr + 24);
  const int first = (msg315_r.calls == 0);
  msg315_r.calls++;
  if (first) {
    msg315_r.base = a;
    msg315_r.size_before = n;
    msg315_r.cap = cap;
    msg315_r.head_nulls = msg311_r.nulls;
    msg315_r.head_hit = msg311_r.hit;
    msg315_r.drops311 = msg311_r.drops;
    msg315_r.first_nonnull = ~(uintptr_t)0;
    msg315_r.nzpage = 0;
    msg315_r.tail0 = 0; msg315_r.tail1 = 0;
    for (int i = 0; i < 8; i++) msg315_r.idx[i] = ~(uintptr_t)0;
  }
  if (!a) { if (first) msg315_r.size_after = 0; return 0; }
  if (cap && n > cap) n = cap;          /* count may never exceed capacity */
  uintptr_t w = 0, dropped = 0;
  if (first) {
    /* #364: sample the page before anything is shifted. A completely zero page
     * means the mapping was re-committed underneath the array; a page with
     * data but zero slots means the entries were never written. */
    const uint8_t *pg = (const uint8_t *)(a & ~(uintptr_t)4095);
    uintptr_t nz = 0;
    for (size_t k = 0; k < 4096; k++) if (pg[k]) nz++;
    msg315_r.nzpage = nz;
    msg315_r.tail0 = *(volatile uintptr_t *)(a + 8u * n);
    msg315_r.tail1 = *(volatile uintptr_t *)(a + 8u * n + 8u);
  }
  for (uintptr_t i = 0; i < n; i++) {
    uintptr_t v = *(volatile uintptr_t *)(a + 8u * i);
    if (!v) {
      if (first && dropped < 8) msg315_r.idx[dropped] = i;
      dropped++;
      continue;
    }
    if (w != i) *(volatile uintptr_t *)(a + 8u * w) = v;
    if (first && w == 0) msg315_r.first_nonnull = i;
    w++;
  }
  for (uintptr_t i = w; i < n; i++) *(volatile uintptr_t *)(a + 8u * i) = 0;
  *(volatile uintptr_t *)(hdr + 16) = w;
  msg315_r.nulls += dropped;
  if (first) {
    msg315_r.size_after = w;
    debugPrintf("[msg315] pre-sort compact base=%p cap=%llu count=%llu->%llu nulls=%llu "
                "head_null=%llu head_hit=%llu idx=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                (void *)a, (unsigned long long)cap,
                (unsigned long long)msg315_r.size_before, (unsigned long long)w,
                (unsigned long long)dropped,
                (unsigned long long)msg311_r.nulls,
                (unsigned long long)msg311_r.hit,
                (unsigned long long)msg315_r.idx[0], (unsigned long long)msg315_r.idx[1],
                (unsigned long long)msg315_r.idx[2], (unsigned long long)msg315_r.idx[3],
                (unsigned long long)msg315_r.idx[4], (unsigned long long)msg315_r.idx[5],
                (unsigned long long)msg315_r.idx[6], (unsigned long long)msg315_r.idx[7]);
    debugPrintf("[msg364] registry shape: first_nonnull=%llu nz_page=%llu/4096 bytes "
                "drops311=%llu head_nulls=%llu past_count=%llx,%llx cap=%llu count=%llu\n",
                (unsigned long long)msg315_r.first_nonnull,
                (unsigned long long)msg315_r.nzpage,
                (unsigned long long)msg315_r.drops311,
                (unsigned long long)msg311_r.nulls,
                (unsigned long long)msg315_r.tail0,
                (unsigned long long)msg315_r.tail1,
                (unsigned long long)cap,
                (unsigned long long)n);
  }
  return w;
}

__attribute__((naked)) static void nx_tramp_msg315(void) {
  __asm__ volatile(
    "mov x0, x29\n"                     /* array header */
    "adrp x16, nx_msg315_presort\n"
    "add x16, x16, :lo12:nx_msg315_presort\n"
    "blr x16\n"
    "ldr x2, [x29, #16]\n"              /* count after compaction */
    "ldr x0, [x29]\n"                   /* data */
    "add x1, x0, x2, lsl #3\n"          /* end */
    "adrp x16, nx_ret_msg315_cmp\n"
    "ldr x3, [x16, :lo12:nx_ret_msg315_cmp]\n"
    "adrp x16, nx_ret_msg315_sort\n"
    "ldr x16, [x16, :lo12:nx_ret_msg315_sort]\n"
    "blr x16\n"                         /* displaced stock 0xc506e8 */
    "adrp x16, nx_ret_msg315_after\n"
    "ldr x16, [x16, :lo12:nx_ret_msg315_after]\n"
    "br x16\n"                          /* -> 0xc506ec */
  );
}

/* snoop thread only (plain fprintf on its own FILE*, never debugPrintf). */
void msg315_dump(FILE *f) {
  if (!f || !msg315_r.calls) return;
  fprintf(f, "[msg315] pre-sort calls=%llu base=0x%llx cap=%llu count=%llu->%llu "
             "nulls=%llu head_null=%llu head_hit=%llu idx=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
          (unsigned long long)msg315_r.calls,
          (unsigned long long)msg315_r.base,
          (unsigned long long)msg315_r.cap,
          (unsigned long long)msg315_r.size_before,
          (unsigned long long)msg315_r.size_after,
          (unsigned long long)msg315_r.nulls,
          (unsigned long long)msg315_r.head_nulls,
          (unsigned long long)msg315_r.head_hit,
          (unsigned long long)msg315_r.idx[0], (unsigned long long)msg315_r.idx[1],
          (unsigned long long)msg315_r.idx[2], (unsigned long long)msg315_r.idx[3],
          (unsigned long long)msg315_r.idx[4], (unsigned long long)msg315_r.idx[5],
          (unsigned long long)msg315_r.idx[6], (unsigned long long)msg315_r.idx[7]);
  fflush(f);
}

#define NX_MSG315_VA 0xc506dcu

static void nx_msg315_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd503201fu, 0x10000843u, 0xaa1503e1u, 0x94000a44u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_MSG315_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[msg315] SKIP: pre-sort mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_msg315_sort  = ub + 0xc52ff8u;
  nx_ret_msg315_cmp   = ub + 0xc507e8u;
  nx_ret_msg315_after = ub + 0xc506ecu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_msg315,
    (uint32_t)((uintptr_t)nx_tramp_msg315 >> 32),
  };
  so_patch_code((void *)(ub + NX_MSG315_VA), patch, sizeof patch);
  debugPrintf("[msg315] hooked pre-sort @ %p -> tramp %p sort %p cmp %p after %p\n",
              (void *)(ub + NX_MSG315_VA), (void *)nx_tramp_msg315,
              (void *)nx_ret_msg315_sort, (void *)nx_ret_msg315_cmp,
              (void *)nx_ret_msg315_after);
}

/* ---------------------------------------------------------------------------
 * Build #317: the #316 crash is a two-array element write with a negative
 * index on an empty (data == NULL) list.
 *
 *   tid=1239 (Unity Main Thread) pc=libunity+0xc43ec8 far=fffffffffffffff8
 *   esr=92000044, ins `str x22,[x8,w21,sxtw #3]` with x8 = [x20] = 0 and
 *   w21 = -1.  lr=+0xeab27c -> the tail branch at 0xc44210 into 0xc43e5c.
 *
 * 0xc43e5c is `set(list, idx, a, b)`: it stores a into list->data[idx] and b
 * into list->data2[idx], extending both arrays first when idx >= count.  With
 * idx = -1 the extension asks for 0 elements (idx+1), so it is a no-op, and
 * the stock code then stores at data[-1] -> NULL base - 8.  The index comes
 * from a global (0xc441f0: `ldr w1,[x21,#28]`, x21 = *(0x16e8160)); a -1 in
 * that table means "unset", which this call path does not expect during
 * il2cpp's metadata init right after global-metadata.dat is read.
 *
 * So this build hooks the function entry (verify-first: the four displaced
 * prologue words are compared before patching) and skips a call that cannot
 * be stored anywhere: idx < 0, or no backing array.  The stock path is
 * unchanged for every normal call (idx >= 0 with a live array).  The first
 * eight calls and the first skipped call are recorded in bss with NO I/O on
 * the hot path; the exception dump prints them (`[xd] msg317 ...`), so the
 * record survives even if debug.log's non-blocking lock is held at fault
 * time.  The four displaced words are replayed before resuming at 0xc43e6c,
 * so a normal call is byte-for-byte the stock prologue. */
typedef struct {
  uintptr_t calls;
  uintptr_t anom;          /* calls skipped (idx < 0 or data == NULL) */
  uintptr_t idx;           /* first skipped call */
  uintptr_t obj;
  uintptr_t a;
  uintptr_t b;
  uintptr_t caller;
  uintptr_t data;
  uintptr_t count;
  uintptr_t cap;
  uintptr_t data2;
  uintptr_t skip;
  uintptr_t ext;           /* #370: stock path taken with data == NULL (extension) */
  uintptr_t first_idx[8];  /* first eight calls: index ... */
  uintptr_t first_lr[8];   /* ... and return address */
  uintptr_t first_n;
} msg317_rec;
__attribute__((used)) msg317_rec msg317_r;
volatile uint64_t nx_ret_msg317_resume;   /* -> libunity+0xc43e6c (after prologue) */

/* Trampoline helper.  Runs on whatever thread calls set(): no I/O unless the
 * call is skipped (then one line, best-effort), and never dereferences obj
 * beyond its header. */
__attribute__((used, noinline)) static int nx_msg317_trace(uintptr_t obj, int64_t idx,
                                                           uintptr_t a, uintptr_t b,
                                                           uintptr_t caller) {
  uintptr_t data = 0, data2 = 0, count = 0, cap = 0;
  if (obj && (obj & 7u) == 0) {
    volatile uintptr_t *o = (volatile uintptr_t *)obj;
    data = o[0]; count = o[2]; cap = o[3]; data2 = o[4];
  }
  uintptr_t n = msg317_r.calls++;
  if (n < 8) {
    msg317_r.first_idx[n] = (uintptr_t)idx;
    msg317_r.first_lr[n] = caller;
    if (n + 1 > msg317_r.first_n) msg317_r.first_n = n + 1;
  }
  /* #370: idx >= 0 is ALWAYS the stock path, even with data == NULL.
   * Disassembly of 0xc43e5c proves why: when count(0) <= idx(23) the stock
   * code first calls reserve() on both arrays (0xc43ea4/0xc43ebc) and only
   * then stores (0xc43ec0), so a NULL data pointer there is the ordinary
   * first-use extension, not a bad store. #369 skipped 48 such calls and the
   * stored entry never existed. Only a NEGATIVE index is unstoreable: for
   * idx = -1 the count > idx test is true, so stock skips the extension and
   * stores at data[-1]. */
  if (idx >= 0) {
    if (!data) msg317_r.ext++;
    return 0;                                  /* stock path */
  }
  if (!msg317_r.anom) {
    msg317_r.idx = (uintptr_t)idx;
    msg317_r.obj = obj;
    msg317_r.a = a;
    msg317_r.b = b;
    msg317_r.caller = caller;
    msg317_r.data = data;
    msg317_r.count = count;
    msg317_r.cap = cap;
    msg317_r.data2 = data2;
    msg317_r.skip = 1;
    debugPrintf("[msg317] skip set obj=%p idx=%lld data=%p count=%llu cap=%llu data2=%p a=%p b=%p caller=+0x%llx\n",
                (void *)obj, (long long)idx, (void *)data,
                (unsigned long long)count, (unsigned long long)cap,
                (void *)data2, (void *)a, (void *)b, (unsigned long long)caller);
  }
  msg317_r.anom++;
  return 1;
}

__attribute__((naked)) static void nx_tramp_msg317(void) {
  __asm__ volatile(
    "sub sp, sp, #0x40\n"
    "str x30, [sp, #0]\n"
    "stp x0, x1, [sp, #8]\n"
    "stp x2, x3, [sp, #24]\n"
    "mov x4, x30\n"                     /* caller (lr already in x30 at entry) */
    "sxtw x1, w1\n"                     /* index is an int */
    "adrp x16, nx_msg317_trace\n"
    "add x16, x16, :lo12:nx_msg317_trace\n"
    "blr x16\n"
    "ldr x30, [sp, #0]\n"
    "ldp x0, x1, [sp, #8]\n"
    "ldp x2, x3, [sp, #24]\n"
    "add sp, sp, #0x40\n"
    "cbnz w0, .Lmsg317_skip\n"
    /* displaced stock prologue (0xc43e5c .. 0xc43e68) */
    "sub sp, sp, #0x40\n"
    "stp x30, x23, [sp, #16]\n"
    "stp x22, x21, [sp, #32]\n"
    "stp x20, x19, [sp, #48]\n"
    "adrp x16, nx_ret_msg317_resume\n"
    "ldr x16, [x16, :lo12:nx_ret_msg317_resume]\n"
    "br x16\n"                          /* -> 0xc43e6c */
    ".Lmsg317_skip:\n"
    "ret\n"                             /* store nothing: sp/lr are untouched */
  );
}

/* xd (lock-free writer) reads the record through this accessor. */
const void *nx_msg317_rec_ptr(void) { return (const void *)&msg317_r; }

/* #318: the surviving liveness channel (diag.c alive2) reports these without
 * knowing the record layout -- whether set() is being called at all, and how
 * many calls took the skip path. */
void nx_msg317_stats(uint64_t *calls, uint64_t *anom) {
  if (calls) *calls = (uint64_t)msg317_r.calls;
  if (anom)  *anom  = (uint64_t)msg317_r.anom;
}

#define NX_MSG317_VA 0xc43e5cu

static void nx_msg317_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd10103ffu, 0xa9015ffeu, 0xa90257f6u, 0xa9034ff4u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_MSG317_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[msg317] SKIP: set() entry mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_msg317_resume = ub + 0xc43e6cu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_msg317,
    (uint32_t)((uintptr_t)nx_tramp_msg317 >> 32),
  };
  so_patch_code((void *)(ub + NX_MSG317_VA), patch, sizeof patch);
  debugPrintf("[msg317] hooked set() @ %p -> tramp %p resume %p\n",
              (void *)(ub + NX_MSG317_VA), (void *)nx_tramp_msg317,
              (void *)nx_ret_msg317_resume);
}

/* ---------------------------------------------------------------------------
 * Build #370: libunity+0xf88a10 assumes its hash table has a bucket array.
 *
 * Test #369 (xdraw.log) faulted in the Unity main thread with
 *
 *   [xd] desc=0x101 pc=libunity.so+0xf88a14 far=0 esr=92000005
 *   [xd] lr=libunity.so+0xf9b834  x0=0x27c89b99d0  x8=0x27c89b95a8
 *   [xd] x9=0 x11=0  (sp=0x27c89b95a0, x19=0x27c89b9990)
 *
 * and the instruction at 0xf88a14 is `ldr x10,[x9]` where 0xf88a10 just did
 * `ldp x9,x11,[x0,#8]`: x9 = the table's bucket array, x11 = its element
 * index/count. Both are zero, i.e. the caller handed this lookup a table with
 * no storage at all. The caller is 0xf9b808, which builds the same three-word
 * table header (16 bytes from [x19+64], 8 bytes from [x19+80]) on the stack
 * and passes the live copy at [x19+64] as x0, so the object is a stack
 * temporary whose table at +0x40 was never given a bucket array.
 *
 * With no bucket array there is no entry to find, which is exactly what the
 * stock "not found" tail at 0xf88a5c answers (`stp xzr,xzr,[x8]`,
 * `str xzr,[x8,#16]`, ret; the caller then sees a zero record at [x19+72] and
 * returns through 0xf9b8c8). The guard answers that directly instead of
 * loading through NULL. Every table WITH storage keeps the stock path
 * instruction for instruction (the four displaced words are replayed before
 * resuming at 0xf88a20), and the hit counter is reported by the snoop dump, so
 * a silent, frequent hit would show up as `[es370]` instead of being hidden.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_es370_cont;   /* -> libunity+0xf88a20 */
__attribute__((used)) volatile uint64_t nx_es370_null;   /* empty-table lookups */
/* #383: the bucket-array pointer is not always NULL. In test #382 the table
 * header at [obj+64] was filled with the sixteen bytes of one of our own
 * arc381 stubs (word0 0x12800009, word1 0xa8c107e0), so [x0+8] held
 * 0xf000ef91a8c17bf0 -- code bytes read as a pointer. `cbnz` then went stock
 * and `ldr x10,[x9]` faulted (far=0xf000ef91a8c17bf0, esr=92000004). Treat an
 * implausible pointer the same way as a missing bucket array: answer the stock
 * "not found" tail, and name it once in the log so the next run says whether
 * the path still gets taken. */
__attribute__((used)) volatile uint64_t nx_es370_bad_n;
__attribute__((used, noinline)) static void nx_es370_bad(uint64_t ptr, uint64_t obj) {
  uint64_t n = ++nx_es370_bad_n;
  if (n <= 8 || (n & 255u) == 0)
    debugPrintf("[es370] unreadable bucket array #%llu ptr=0x%llx obj=0x%llx -> not found\n",
                (unsigned long long)n, (unsigned long long)ptr,
                (unsigned long long)obj);
}
__attribute__((naked)) static void nx_tramp_es370(void) {
  __asm__ volatile(
    "ldp x9, x11, [x0, #8]\n"          /* displaced stock 0xf88a10 */
    "cbz x9, .Les370_nf\n"
    "tst x9, #7\n"                     /* a bucket array is 8-byte aligned */
    "b.ne .Les370_bad\n"
    "lsr x10, x9, #39\n"               /* Switch user VA is 39-bit */
    "cbnz x10, .Les370_bad\n"
    "b .Les370_stock\n"
    ".Les370_nf:\n"
    "stp xzr, xzr, [x8]\n"             /* stock not-found tail 0xf88a5c */
    "str xzr, [x8, #16]\n"
    "adrp x6, nx_es370_null\n"
    "add x6, x6, :lo12:nx_es370_null\n"
    "ldr x9, [x6]\n"
    "add x9, x9, #1\n"
    "str x9, [x6]\n"
    "ret\n"
    ".Les370_bad:\n"
    "stp x0, x8, [sp, #-48]!\n"
    "stp x9, x11, [sp, #16]\n"
    "str x30, [sp, #32]\n"
    "mov x1, x0\n"
    "mov x0, x9\n"
    "adrp x16, nx_es370_bad\n"        /* #385: this IS the function, not a */
    "add x16, x16, :lo12:nx_es370_bad\n" /* pointer slot -- never ldr it: */
    "blr x16\n"                        /* loading [entry] gave 0x9136..ef85 */
                                       /* (the prologue) -> PC-align fault  */
    "ldr x30, [sp, #32]\n"
    "ldp x9, x11, [sp, #16]\n"
    "ldp x0, x8, [sp], #48\n"
    "b .Les370_nf\n"
    ".Les370_stock:\n"
    "ldr x10, [x9]\n"                  /* displaced stock 0xf88a14 */
    "add x12, x10, x11, lsl #5\n"      /* displaced stock 0xf88a18 */
    "lsl x11, x11, #5\n"               /* displaced stock 0xf88a1c */
    "adrp x16, nx_ret_es370_cont\n"
    "ldr x16, [x16, :lo12:nx_ret_es370_cont]\n"
    "br x16\n"                         /* -> 0xf88a20 */
  );
}
#define NX_ES370_VA 0xf88a10u
static void nx_es370_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xa940ac09u, 0xf940012au, 0x8b0b154cu, 0xd37be96bu };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_ES370_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[es370] SKIP: table lookup entry mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_es370_cont = ub + 0xf88a20u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_es370,
    (uint32_t)((uintptr_t)nx_tramp_es370 >> 32),
  };
  so_patch_code((void *)(ub + NX_ES370_VA), patch, sizeof patch);
  debugPrintf("[es370] hooked empty-table lookup @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_ES370_VA), (void *)nx_tramp_es370,
              (void *)nx_ret_es370_cont);
}

void es370_dump(FILE *f) {
  extern volatile uint64_t nx_es370_null;
  if (!f || !nx_es370_null) return;
  fprintf(f, "[es370] empty-table lookups=%llu\n",
          (unsigned long long)nx_es370_null);
  fflush(f);
}

/* ---------------------------------------------------------------------------
 * Build #372: the #371 crash is the pre-title queue crash from #336, now that
 * the message registry stays intact.
 *
 *   [xd] desc=0x100 pc=0x0 far=0 esr=82000005
 *   [xd] lr=libunity.so+0xf3fb80   (thread 745, created as the preload worker)
 *   x9 -> the 0x90-byte queue node, [x9+8]=0, and the whole node reads zero
 *
 * 0xf3fb78 is `ldr x8,[x9,#8]` and 0xf3fb7c is `blr x8`, inside the loop that
 * pops a node, advances the queue head by 0x90 and calls node+8 with the node
 * payload (x0=node+0x10, x1=&local). The node is entirely zero, so the
 * callback is simply absent; the stock code then calls address 0.
 *
 * A null callback means "nothing to run", which is what #368 did for the
 * message-list getter: record it and take the no-op path instead of jumping to
 * NULL. The head has already been advanced by the displaced instructions, so
 * dropping the call keeps the queue consistent. The record is printed live
 * (bounded) by the thread that hit it; the crash dump also shows the node and
 * the owning container if a later fault happens first. */
typedef struct {
  uint64_t hits;              /* null callbacks suppressed */
  uintptr_t node, q, begin, end, count;
  uintptr_t w[4];             /* first 32 bytes of the zero node */
  uint64_t first_lr;
  uint64_t site_mask;         /* which of the 16 dispatch copies were hit */
} q372_rec;
__attribute__((used)) static q372_rec q372_r;

__attribute__((used, noinline)) static void nx_q372_hit(uintptr_t node, uintptr_t q,
                                                       uintptr_t lr, uintptr_t site) {
  q372_r.hits++;
  if (site < 64u) q372_r.site_mask |= (1ull << site);
  if (q372_r.hits == 1) {
    q372_r.node = node;
    q372_r.q    = q;
    q372_r.first_lr = lr;
    for (int i = 0; i < 4; i++) {
      uintptr_t a = node + (uintptr_t)(i * 8);
      q372_r.w[i] = (a >= 0x1000) ? *(const uintptr_t *)a : 0;
    }
    if (q) {
      q372_r.begin = *(const uintptr_t *)(q + 8);
      q372_r.end   = *(const uintptr_t *)(q + 16);
      q372_r.count = *(const uintptr_t *)(q + 24);
    }
  }
  if (q372_r.hits <= 12 || (q372_r.hits & 4095ull) == 0ull) {
    extern int gettid_fake(void);
    uintptr_t lb = 0, le = 0, lc = 0;
    if (q && nx365_readable(q + 8, 24)) {
      lb = *(const uintptr_t *)(q + 8);
      le = *(const uintptr_t *)(q + 16);
      lc = *(const uintptr_t *)(q + 24);
    }
    debugPrintf("[q372] NULL cb #%llu site=%llu tid=%d node=%p q=%p live_begin=%p live_end=%p "
                "live_cnt=0x%llx first_begin=%p first_end=%p first_cnt=0x%llx "
                "w0=%llx w1=%llx w2=%llx w3=%llx lr=0x%llx\n",
                (unsigned long long)q372_r.hits, (unsigned long long)site,
                gettid_fake(), (void *)node, (void *)q,
                (void *)lb, (void *)le, (unsigned long long)lc,
                (void *)q372_r.begin, (void *)q372_r.end,
                (unsigned long long)q372_r.count,
                (unsigned long long)q372_r.w[0], (unsigned long long)q372_r.w[1],
                (unsigned long long)q372_r.w[2], (unsigned long long)q372_r.w[3],
                (unsigned long long)lr);
  }
}

/* Build #379: that drain loop is emitted SIXTEEN times in libunity (one per
 * container/job-list type, in pairs). #372 patched only the copy at 0xf3fb78,
 * so #378 ran the null-callback branch 12 times and then died in the copy at
 * 0xf4d66c:
 *
 *   [q372] NULL cb #1..12 node=0x78e1afcba0 q=0x78f7043740 ... lr=0x4400149b2c
 *   [xd] desc=0x100 pc=0x0 far=0 esr=82000005 lr=libunity.so+0xf4d674
 *   x9=0x78e578dc30 (node, all zero) x8=0 -> blr x8 -> pc 0
 *
 * Every copy shares an identical 16-byte tail (ldr [x9,#8] / blr x8 /
 * ldr [x19] / ldp [x8,#8]) and continues at site+0x10, so each site is patched
 * with the same veneer carrying its index in w16 into one shared trampoline
 * that does the skip and then re-executes the two displaced instructions. */
#define NX_Q_SITES 16
static const uint32_t nx_q_va[NX_Q_SITES] = {
  0x73c1c0u, 0x73c2a8u, 0xc1808cu, 0xc18174u, 0xc2209cu, 0xc22184u,
  0xf3fb78u, 0xf3fc60u, 0xf46bb4u, 0xf46c9cu, 0xf4d66cu, 0xf4d754u,
  0xf50b1cu, 0xf50c04u, 0xf5c3ecu, 0xf5c4d4u,
};
uint64_t nx_q_cont[NX_Q_SITES];   /* site + 0x10 */

__attribute__((used, naked)) void nx_tramp_q(void) {
  __asm__ volatile(
    "sub sp, sp, #16\n"
    "stp x16, x30, [sp]\n"              /* site index + frame lr */
    "ldr x8, [x9, #8]\n"               /* displaced site+0 */
    "cbnz x8, 1f\n"
    "mov x0, x9\n"                     /* node */
    "ldr x1, [x19]\n"                  /* container the loop passed in */
    "mov x2, x30\n"
    "mov x3, x16\n"                     /* which copy of the loop */
    "adrp x16, nx_q372_hit\n"
    "add x16, x16, :lo12:nx_q372_hit\n"
    "blr x16\n"
    "b 2f\n"
    "1:\n"
    "blr x8\n"                         /* the stock call, when it exists */
    "2:\n"
    "ldp x16, x30, [sp], #16\n"
    "ldr x8, [x19]\n"                  /* displaced site+8 */
    "ldp x9, x10, [x8, #8]\n"          /* displaced site+12 */
    "adrp x17, nx_q_cont\n"
    "add x17, x17, :lo12:nx_q_cont\n"
    "ldr x17, [x17, x16, lsl #3]\n"
    "br x17\n"                         /* -> site + 0x10 */
  );
}

#define NX_Q_STUB(n)                                                     \
  __attribute__((naked)) static void nx_qstub_##n(void) {                \
    __asm__ volatile("mov w16, #" #n "\n\tb nx_tramp_q\n");             \
  }
NX_Q_STUB(0);  NX_Q_STUB(1);  NX_Q_STUB(2);  NX_Q_STUB(3);
NX_Q_STUB(4);  NX_Q_STUB(5);  NX_Q_STUB(6);  NX_Q_STUB(7);
NX_Q_STUB(8);  NX_Q_STUB(9);  NX_Q_STUB(10); NX_Q_STUB(11);
NX_Q_STUB(12); NX_Q_STUB(13); NX_Q_STUB(14); NX_Q_STUB(15);
static void (*const nx_q_stub[NX_Q_SITES])(void) = {
  nx_qstub_0,  nx_qstub_1,  nx_qstub_2,  nx_qstub_3,
  nx_qstub_4,  nx_qstub_5,  nx_qstub_6,  nx_qstub_7,
  nx_qstub_8,  nx_qstub_9,  nx_qstub_10, nx_qstub_11,
  nx_qstub_12, nx_qstub_13, nx_qstub_14, nx_qstub_15,
};

static void nx_q372_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400528u, 0xd63f0100u, 0xf9400268u, 0xa940a909u };
  int hooked = 0, skipped = 0;
  for (int i = 0; i < NX_Q_SITES; i++) {
    uintptr_t va = nx_q_va[i];
    const volatile uint32_t *cur = (const volatile uint32_t *)(ub + va);
    if (cur[0] != exp[0] || cur[1] != exp[1] ||
        cur[2] != exp[2] || cur[3] != exp[3]) {
      debugPrintf("[q372] SKIP site #%d va=0x%x mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                  i, (unsigned)va, cur[0], cur[1], cur[2], cur[3]);
      skipped++;
      continue;
    }
    nx_q_cont[i] = ub + va + 0x10u;
    uint32_t patch[4] = {
      0x58000050u,  /* ldr x16, [pc, #8] */
      0xd61f0200u,  /* br x16 */
      (uint32_t)(uintptr_t)nx_q_stub[i],
      (uint32_t)((uintptr_t)nx_q_stub[i] >> 32),
    };
    so_patch_code((void *)(ub + va), patch, sizeof patch);
    hooked++;
  }
  debugPrintf("[q372] queue dispatch sites hooked=%d/%d skipped=%d (first @ %p)\n",
              hooked, NX_Q_SITES, skipped, (void *)(ub + nx_q_va[0]));
}

/* ---------------------------------------------------------------------------
 * Build #381: the #380 crash is ARCore, not fs.
 *
 * Test #380 (xdraw.log) faulted inside the ARCore early update:
 *
 *   [xd] desc=0x101 pc=libunity.so+0xf9b8dc far=0 esr=92000005
 *   [xd] lr=libunity.so+0x10d7a48   (return address of `bl 0xf9b8d8`)
 *   x0=x19=0x22f46f4980, x8=0, x9=0
 *
 * 0xf9b8d8 is one of three "mark list entry" helpers that all start with
 *   ldp x8, x9, [<obj>, #72]   ; x8 = container pointer, x9 = entry index
 *   ldr x8, [x8]              ; x8 = container->data      <-- far=0 here
 * and only then index the 0x20-byte entries. The object's container field is
 * NULL, i.e. that subsystem never got its list allocated.
 *
 * Why this is the ARCore path: the only caller of 0x10d7978 (the exception
 * raiser right above our frame, "Array" + ARCore strings) is 0xf48f80, the
 * first frame of the #380 dump, and the two functions that reference
 * "ARCoreManager::FireEarlyUpdate() failed to create a shared secondary main
 * thread GLES context for use with the multi-threaded renderer." are 0x73befc
 * and 0xc17e54 -- the very functions that host the #379 null-callback sites
 * 0x73c1c0 and 0xc1808c. So #379's "a null callback is a no-op" is correct and
 * it carried us past the callback into ARCore's own early update, which now
 * trips over the session state that never existed (there is no ARCore on
 * Switch; initializeGoogleAr already answers 0).
 *
 * A NULL container has no entry to mark, so the null branch re-executes
 * nothing and resumes after the displaced words -- exactly the stock
 * "nothing to do" outcome, without the deref. Every non-NULL container keeps
 * the stock behaviour instruction for instruction (the four displaced words
 * are copied into the stub verbatim).
 * ------------------------------------------------------------------------- */
typedef struct {
  uint64_t hits;
  uint64_t site_mask;
} arc381_rec;
__attribute__((used)) static arc381_rec arc381_r;

__attribute__((used, noinline)) static void nx_arc381_hit(uint32_t site) {
  arc381_r.hits++;
  if (site < 64u) arc381_r.site_mask |= (1ull << site);
  if (arc381_r.hits <= 8 || (arc381_r.hits & 255ull) == 0ull)
    debugPrintf("[arc381] NULL container #%llu site=%u -> entry not marked\n",
                (unsigned long long)arc381_r.hits, (unsigned)site);
}

#define NX_ARC381_SITES 3
uint64_t nx_arc381_cont[NX_ARC381_SITES];   /* after the displaced words */
uint64_t nx_arc381_skip[NX_ARC381_SITES];   /* NULL container: same place   */

/* W0 = `ldp x8,x9,[<obj>,#72]` verbatim from the site; W1..W3 = the three
 * words that follow it. x0/x1 are the caller's (0xf9b8ec tail-calls 0xf9b808
 * with x0 = the object, the strh variant stores w1), x30 is the caller's
 * return address -- all saved around the bounded log call.
 *
 * #400: these two saves are PUSHED x0,x1 first and x16,x30 second, so the
 * pops must run in reverse. #381 popped x0,x1 first, which put x16 (the
 * veneer's literal = this stub's own address) into x0 and the caller's x1
 * into x30. Site 1 then falls into the tail `b 0xf9b808` at 0xf9b8ec, so the
 * entry-mark worker was entered with obj = nx_arcstub381_1 -- exactly what
 * every [arcobj] hit since #386 printed (obj=0x39abe6d180 = stub 1, with
 * x30 = libunity+0x197c95, a .rodata string, because it was the caller's x1).
 * Site 2 ends in a bare `ret`, so the same swap returned to that string. */
#define NX_ARC381_STUB(n, noff, W0, W1, W2, W3)                               \
  __attribute__((used, naked)) static void nx_arcstub381_##n(void) {          \
    __asm__ volatile(                                                         \
      "stp x0, x1, [sp, #-16]!\n"                                            \
      "stp x16, x30, [sp, #-16]!\n"                                          \
      W0 "\n"                                                                \
      "cbnz x8, 1f\n"                                                        \
      "mov w0, #" #n "\n"                                                    \
      "adrp x16, nx_arc381_hit\n"                                            \
      "add x16, x16, :lo12:nx_arc381_hit\n"                                  \
      "blr x16\n"                                                            \
      "ldp x16, x30, [sp], #16\n"     /* #400: reverse of the push order */  \
      "ldp x0, x1, [sp], #16\n"                                              \
      "adrp x17, nx_arc381_skip\n"                                           \
      "add x17, x17, :lo12:nx_arc381_skip\n"                                 \
      "ldr x17, [x17, #" noff "]\n"                                          \
      "br x17\n"                                                             \
      "1:\n"                                                                 \
      W1 "\n" W2 "\n" W3 "\n"                                                \
      "ldp x16, x30, [sp], #16\n"     /* #400: x0/x30 used to be swapped */   \
      "ldp x0, x1, [sp], #16\n"                                              \
      "adrp x17, nx_arc381_cont\n"                                           \
      "add x17, x17, :lo12:nx_arc381_cont\n"                                 \
      "ldr x17, [x17, #" noff "]\n"                                          \
      "br x17\n"                                                             \
    );                                                                        \
  }
NX_ARC381_STUB(0, "0",  "ldp x8, x9, [x19, #72]", "ldr x8, [x8]",
               "add x8, x8, x9, lsl #5", "ldr w9, [x8, #20]")
NX_ARC381_STUB(1, "8",  "ldp x8, x9, [x0, #72]",  "ldr x8, [x8]",
               "add x8, x8, x9, lsl #5", "mov w9, #-1")
NX_ARC381_STUB(2, "16", "ldp x8, x9, [x0, #72]",  "ldr x8, [x8]",
               "lsl x9, x9, #5", "strh w1, [x8, x9]")
static void (*const nx_arc381_stub[NX_ARC381_SITES])(void) = {
  nx_arcstub381_0, nx_arcstub381_1, nx_arcstub381_2,
};

static void nx_arc381_install(uintptr_t ub) {
  static const uint32_t va[NX_ARC381_SITES] = { 0xf9b8b0u, 0xf9b8d8u, 0xf9b8f0u };
  static const uint32_t exp[NX_ARC381_SITES][4] = {
    { 0xa944a668u, 0xf9400108u, 0x8b091508u, 0xb9401509u },
    { 0xa944a408u, 0xf9400108u, 0x8b091508u, 0x12800009u },
    { 0xa944a408u, 0xf9400108u, 0xd37be929u, 0x78296901u },
  };
  /* resume after the four displaced words; the NULL branch resumes at the
   * same address for site 2 (the strh variant ends in a plain ret). */
  static const uint32_t cont[NX_ARC381_SITES] = { 0xf9b8c0u, 0xf9b8e8u, 0xf9b900u };
  static const uint32_t skip[NX_ARC381_SITES] = { 0xf9b8c8u, 0xf9b8ecu, 0xf9b900u };
  int hooked = 0, skipped = 0;
  for (int i = 0; i < NX_ARC381_SITES; i++) {
    const volatile uint32_t *cur = (const volatile uint32_t *)(ub + va[i]);
    if (cur[0] != exp[i][0] || cur[1] != exp[i][1] ||
        cur[2] != exp[i][2] || cur[3] != exp[i][3]) {
      debugPrintf("[arc381] SKIP site #%d va=0x%x mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                  i, (unsigned)va[i], cur[0], cur[1], cur[2], cur[3]);
      skipped++;
      continue;
    }
    nx_arc381_cont[i] = ub + cont[i];
    nx_arc381_skip[i] = ub + skip[i];
    uint32_t patch[4] = {
      0x58000050u,  /* ldr x16, [pc, #8] */
      0xd61f0200u,  /* br x16 */
      (uint32_t)(uintptr_t)nx_arc381_stub[i],
      (uint32_t)((uintptr_t)nx_arc381_stub[i] >> 32),
    };
    so_patch_code((void *)(ub + va[i]), patch, sizeof patch);
    hooked++;
  }
  debugPrintf("[arc381] ARCore entry-mark guards hooked=%d/%d skipped=%d (first @ %p)\n",
              hooked, NX_ARC381_SITES, skipped, (void *)(ub + va[0]));
}

/* ---------------------------------------------------------------------------
 * Build #386: the #385 crash is a game object pointer that IS one of our own
 * arc381 stubs.
 *
 * Test #385 (xdraw.log) faulted right after the es370 guard answered its first
 * "not found":
 *
 *   [es370] unreadable bucket array #1 ptr=0xf000ef91a8c17bf0 obj=0x120027fa50
 *   [xd] desc=0x101 pc=libunity.so+0xf9b83c far=000000120027fa50 esr=9200004f
 *   [xd] lr=libunity.so+0xf9b834  x19=000000120027fa10
 *
 * esr 0x9200004f = data abort, write, permission fault level 3, and the
 * instruction there is `str q0,[x19,#64]`, right after `bl 0xf88a10` (the es370
 * site). So x19 is the destination object, and 0x120027fa10 - the aota_nx base
 * from the creport ("Address ... (aota_nx + 0x9137d0)" -> 0x12001b1000) =
 * 0xcea10 = nx_arcstub381_1: .text. The game handed this function a CODE
 * address as an object, so the store hit the read-only code page.
 *
 * 0xf9b808 is the entry-mark worker itself -- it reads the object's table at
 * +0x40, looks it up through 0xf88a10, then stores the result back into
 * +64/+80, which is the very header the es370 guard just called unreadable.
 * Its callers are many, so this build answers the one question the logs cannot:
 * who passes a code address here. Objects landing within +-1 MB of
 * nx_arcstub381_0 are only ever our own image, whatever the ASLR base is; for
 * those the call is logged with its caller and turned into a no-op instead of
 * writing into .text. Every other object keeps the stock prologue instruction
 * for instruction, so a silent, frequent hit cannot hide.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ret_arcobj;        /* -> libunity+0xf9b818 */
__attribute__((used)) volatile uint64_t nx_arcobj_n;
/* #397: where the tail-call unwind found a real return address (see
 * nx_arcobj_bad); the helper also returns the number of bytes to drop. */
__attribute__((used)) volatile uint64_t nx_arcobj_pc;
/* #387: test #386 shows the guard itself is right and the RETURN is not:
 *
 *   [arcobj] object is our code #1 obj=0x457eafdad0 lr=0x759dddbc95 -> skipped
 *   [xd] desc=0x102 pc=libunity.so+0x197c95 far=000000759dddbc95 esr=8a000000
 *   [xd] lr=libunity.so+0x197c95
 *
 * The aota_nx base from the creport ("Address ... aota_nx + 0x913930" ->
 * 0x457ea2f000) turns obj into aota_nx+0xcead0 = nx_arcstub381_1, one of our
 * own guards. lr and pc are the same value, and 0x197c95 is inside libunity's
 * .rodata (od there reads "...data\0y\0key1\0..."): a string, not code, so the
 * fault is the alignment trap of a `ret` to a caller x30 that was never a
 * return address. The stock epilogue would `ldr x30,[sp,#64]` and return to
 * that same value, so the call arrives WITHOUT a link and the object cannot be
 * the thing the site expects.
 *
 * The stack still knows who did it: in the #386 dump SP+020 held
 * libunity+0x122ed78, the instruction after the `blr x8` virtual dispatch at
 * 0x122ed74, so the callers are recoverable. This build records them before
 * the bad `ret` can end the process: the caller's live argument registers and
 * the words above our save area, i.e. the frames that entered 0xf9b808.
 */
static uintptr_t nx_arcobj_ub;   /* #388: libunity base, to read its code */
/* #389: #388 proved the guard runs on the caller's stack (xdraw SP == the sp
 * our trampoline restores before its final ret) and that the ret goes to the
 * "y" string again. The stack words alone never showed a `b/bl 0xf9b808`
 * site, which fits a tail caller: a `b`/`br` leaves no return address, so the
 * caller's identity has to come from its live registers. x5..x29 are still
 * the caller's state at this point (we only touched x16/x17), so the
 * trampoline snapshots them into nx_arcobj_rg before calling us. */
__attribute__((used)) volatile uint64_t nx_arcobj_rg[23];
__attribute__((used, noinline)) static int nx_arcobj_bad(uint64_t obj, uint64_t lr,
                                                        const uint64_t *base,
                                                        uint64_t a1, uint64_t a2,
                                                        uint64_t a3, uint64_t a4) {
  uint64_t n = ++nx_arcobj_n;
  if (n > 4) return 0;          /* first four hits are the ones worth reading */
  uint64_t tp;
  __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tp));
  debugPrintf("[arcobj] object is our code #%llu obj=0x%llx lr=0x%llx "
              "x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx tp=0x%llx\n",
              (unsigned long long)n, (unsigned long long)obj,
              (unsigned long long)lr, (unsigned long long)a1,
              (unsigned long long)a2, (unsigned long long)a3,
              (unsigned long long)a4, (unsigned long long)tp);
  /* #388: the worker was entered at its entry (0xf9b808) with a caller x30
   * that is not code (in #386/#387: lr = libunity+0x197c95, the "y" string in
   * .rodata, a relocated pointer and the same value every run). A `bl` would
   * have left the caller's return address, so the call arrives through a
   * `b`/`br` and x30 was never a return address. The caller is still on the
   * stack: every return address V has its branch right before it at V-4, and
   * a branch into the worker shows as 0xf9b808 there. This run prints V and
   * the raw instruction at V-4 for each plausible word, so the branch (and
   * therefore the function that hands us a code address as an object) can be
   * named from the log without reading any unmapped memory. */
  const uintptr_t ub = nx_arcobj_ub;
  const uintptr_t hi = ub + 0x2000000u;   /* libunity .text is ~0x1100000 */
  const uintptr_t cs = (uintptr_t)(base + 6);   /* the caller's sp (== entry sp) */
  debugPrintf("[arcobj] caller regs x5=0x%llx x6=0x%llx x7=0x%llx x8=0x%llx "
              "x9=0x%llx x10=0x%llx\n",
              (unsigned long long)nx_arcobj_rg[0], (unsigned long long)nx_arcobj_rg[1],
              (unsigned long long)nx_arcobj_rg[2], (unsigned long long)nx_arcobj_rg[3],
              (unsigned long long)nx_arcobj_rg[4], (unsigned long long)nx_arcobj_rg[5]);
  debugPrintf("[arcobj] caller regs x11=0x%llx x12=0x%llx x13=0x%llx x14=0x%llx "
              "x15=0x%llx x18=0x%llx\n",
              (unsigned long long)nx_arcobj_rg[6], (unsigned long long)nx_arcobj_rg[7],
              (unsigned long long)nx_arcobj_rg[8], (unsigned long long)nx_arcobj_rg[9],
              (unsigned long long)nx_arcobj_rg[10], (unsigned long long)nx_arcobj_rg[11]);
  debugPrintf("[arcobj] caller regs x19=0x%llx x20=0x%llx x21=0x%llx x22=0x%llx "
              "x23=0x%llx x24=0x%llx\n",
              (unsigned long long)nx_arcobj_rg[12], (unsigned long long)nx_arcobj_rg[13],
              (unsigned long long)nx_arcobj_rg[14], (unsigned long long)nx_arcobj_rg[15],
              (unsigned long long)nx_arcobj_rg[16], (unsigned long long)nx_arcobj_rg[17]);
  debugPrintf("[arcobj] caller regs x25=0x%llx x26=0x%llx x27=0x%llx x28=0x%llx "
              "x29=0x%llx sp=0x%llx\n",
              (unsigned long long)nx_arcobj_rg[18], (unsigned long long)nx_arcobj_rg[19],
              (unsigned long long)nx_arcobj_rg[20], (unsigned long long)nx_arcobj_rg[21],
              (unsigned long long)nx_arcobj_rg[22], (unsigned long long)cs);
  /* #397: #396 proves the object is one of OUR guard stubs (obj=0x8e049030 =
   * aota_nx+0xcf030 = nx_arcstub381_1), so an engine slot now holds an address
   * of ours. The worker reads [obj] and [obj+0x40]/[obj+0x50], so those words
   * are printed too: they name which stub it is and what the engine would have
   * marked. They are inside our own .text, so this read is always mapped. */
  for (int i = -4; i < 12; i++)
    debugPrintf("[arcobj] obj%+03x = 0x%08x\n", 4 * i,
                *(const volatile uint32_t *)(uintptr_t)(obj + 4 * i));
  debugPrintf("[arcobj] obj+0x40 = 0x%llx obj+0x48 = 0x%llx obj+0x50 = 0x%llx\n",
              (unsigned long long)*(const uint64_t *)(uintptr_t)(obj + 0x40),
              (unsigned long long)*(const uint64_t *)(uintptr_t)(obj + 0x48),
              (unsigned long long)*(const uint64_t *)(uintptr_t)(obj + 0x50));
  for (int i = 0; i < 96; i++) {
    uint64_t v = base[6 + i];    /* caller's stack, above our six saved words */
    if ((v & 7u) != 0 || v < 0x100000ull || v > 0x8000000000ull) {
      /* #397: 0x...0001 words are everywhere on this stack (#396: the crash
       * target, the frame's x30 slot, the slot tables). Name the tagged value
       * behind every odd word so the family is visible in one log. */
      if (v & 1u) {
        uintptr_t u = (uintptr_t)(v & ~1ull);
        int in = (ub && u >= ub && u < ub + 0x1826000u);   /* libunity image */
        debugPrintf("[arcobj] caller stack+%03x = 0x%llx TAG -> 0x%llx%s\n",
                    8 * i, (unsigned long long)v, (unsigned long long)u,
                    in ? " libunity" : " outside");
      } else {
        debugPrintf("[arcobj] caller stack+%03x = 0x%llx\n", 8 * i,
                    (unsigned long long)v);
      }
      continue;
    }
    uint32_t ins = 0;
    int ours = (ub && v >= ub && v < hi);
    if (ours) ins = *(const volatile uint32_t *)(uintptr_t)(v - 4u);
    int call = ours && (((ins & 0xfc000000u) == 0x94000000u) ||
                        ((ins & 0xfffffc1fu) == 0xd63f0000u));
    debugPrintf("[arcobj] caller stack+%03x = 0x%llx ins-4=0x%08x%s%s\n",
                8 * i, (unsigned long long)v, ins, ours ? " libunity" : "",
                call ? " RET?" : "");
  }
  /* #389: the caller tail-jumped here, so its own x30 is whatever it left in
   * the register (this run: the "y" string). Its real return address is the
   * saved x30 in its frame: at [sp+0x20] in #388 that was
   * libunity+0x122ed78, the instruction after the `blr x8` at 0x122ed74, and
   * a frame that keeps x30 at +0x20 with a 0x30-byte frame is the usual
   * `stp x19,x20 / stp x21,x22 / str x30,[sp,#32]` layout. If that slot really
   * holds a libunity code address, resume there with the frame popped and
   * w0=0 ("call did not mark anything") instead of ret-ing into .rodata and
   * dying of PC alignment. Every value and the decision are logged first. */
  uint64_t r = *(const uint64_t *)(cs + 0x20);
  int ok = (ub && (r & 3u) == 0 && r >= ub && r < hi);
  uint32_t rins = ok ? *(const volatile uint32_t *)(uintptr_t)(r - 4u) : 0u;
  debugPrintf("[arcobj] resume candidate [sp+0x20]=0x%llx ins-4=0x%08x -> %s\n",
              (unsigned long long)r, rins,
              ok ? "single pop" : "plain ret");
  /* #397: #396 shows the single pop is wrong. The crash sp is exactly 0x60
   * above the sp our trampoline restored (0x1c6b02a6f0 + 0x60 = 0x1c6b02a750),
   * so the pop happened once here and once more in the resumed code's own
   * epilogue, and the x30 it loaded was 0x5ddca60001, the tagged pair
   * {1, ..0x5ddca600..} the arcobj dump already printed at [sp+0x30] -- not a
   * return address. x30 at entry (libunity+0x197c95) is tagged/unaligned too,
   * so neither `ret` nor one pop can name a real continuation.
   *
   * The caller chain is therefore a run of tail-entered frames, and the first
   * frame whose saved x30 really is a libunity code address (4-aligned, with a
   * bl/blr right before it) is the one that entered us with a link. Pop to
   * that frame's caller and resume there with w0=0 ("nothing was marked"),
   * which is the answer the stock worker would have given for an object with
   * no entry to mark. x19..x28 still hold the engine's own values because the
   * C helper preserves them, so only sp, x30 and w0 may change here. */
  uintptr_t fbase = 0;
  for (int i = 0; i < 96; i++) {
    uint64_t v = base[6 + i];
    if (!ub || v < ub || v >= hi || (v & 3u) != 0) continue;
    uint32_t ins = *(const volatile uint32_t *)(uintptr_t)(v - 4u);
    if (((ins & 0xfc000000u) == 0x94000000u) ||
        ((ins & 0xfffffc1fu) == 0xd63f0000u)) {
      fbase = cs + 8u * i;
      nx_arcobj_pc = v;
      break;
    }
  }
  if (fbase) {
    uint64_t delta = (uint64_t)(fbase + 0x30u - cs);
    debugPrintf("[arcobj] resume at 0x%llx (libunity+0x%x) after popping 0x%llx "
                "from sp=0x%llx (ins-4=0x%08x)\n",
                (unsigned long long)nx_arcobj_pc,
                (unsigned)(nx_arcobj_pc - ub),
                (unsigned long long)delta, (unsigned long long)cs,
                *(const volatile uint32_t *)(uintptr_t)(nx_arcobj_pc - 4u));
    return (int)delta;
  }
  debugPrintf("[arcobj] resume: no linked frame on the stack -> plain ret\n");
  return 0;
}
__attribute__((naked)) static void nx_tramp_arcobj(void) {
  __asm__ volatile(
    "stp x0, x30, [sp, #-16]!\n"
    "stp x1, x2, [sp, #-16]!\n"          /* #387: keep the live arguments */
    "stp x3, x4, [sp, #-16]!\n"
    "adrp x16, nx_arcstub381_0\n"
    "add x16, x16, :lo12:nx_arcstub381_0\n"
    "sub x17, x0, x16\n"
    "add x17, x17, #0x100000\n"          /* inside +-1 MB of our stubs? */
    "cmp x17, #0x200000\n"
    "b.hs .Larcobj_ok\n"
    "adrp x17, nx_arcobj_rg\n"             /* #389: caller's live registers */
    "add x17, x17, :lo12:nx_arcobj_rg\n"
    "stp x5, x6, [x17]\n"
    "stp x7, x8, [x17, #16]\n"
    "stp x9, x10, [x17, #32]\n"
    "stp x11, x12, [x17, #48]\n"
    "stp x13, x14, [x17, #64]\n"
    "stp x15, x18, [x17, #80]\n"
    "stp x19, x20, [x17, #96]\n"
    "stp x21, x22, [x17, #112]\n"
    "stp x23, x24, [x17, #128]\n"
    "stp x25, x26, [x17, #144]\n"
    "stp x27, x28, [x17, #160]\n"
    "str x29, [x17, #176]\n"
    "mov x2, sp\n"                        /* save area; caller sp = +0x30 */
    "mov x1, x30\n"                        /* the caller's x30, whatever it is */
    "ldr x3, [sp, #16]\n"                 /* caller x1 */
    "ldr x4, [sp, #24]\n"                 /* caller x2 */
    "ldr x5, [sp, #32]\n"                 /* caller x3 */
    "ldr x6, [sp, #40]\n"                 /* caller x4 */
    "adrp x16, nx_arcobj_bad\n"
    "add x16, x16, :lo12:nx_arcobj_bad\n"
    "blr x16\n"
    "mov w9, w0\n"                        /* resume at the caller's frame? */
    "ldp x3, x4, [sp], #16\n"
    "ldp x1, x2, [sp], #16\n"
    "ldp x0, x30, [sp], #16\n"
    "cbnz w9, 3f\n"
    "ret\n"                              /* nothing to mark on a code addr */
    "3:\n"                                /* #397: drop to the linked frame */
    "mov x17, sp\n"
    "sub x17, x17, #0x30\n"                /* #398: helper's delta starts at cs */
    "add x17, x17, x9\n"                  /* x9 = bytes the helper found */
    "mov sp, x17\n"
    "adrp x16, nx_arcobj_pc\n"
    "ldr x16, [x16, :lo12:nx_arcobj_pc]\n"
    "mov w0, wzr\n"
    "br x16\n"
    ".Larcobj_ok:\n"
    "ldp x3, x4, [sp], #16\n"
    "ldp x1, x2, [sp], #16\n"
    "ldp x0, x30, [sp], #16\n"
    "sub sp, sp, #0x60\n"                 /* displaced stock 0xf9b808 */
    "str x30, [sp, #64]\n"                /* displaced stock 0xf9b80c */
    "stp x20, x19, [sp, #80]\n"           /* displaced stock 0xf9b810 */
    "ldr x8, [x0, #80]\n"                  /* displaced stock 0xf9b814 */
    "adrp x16, nx_ret_arcobj\n"
    "ldr x16, [x16, :lo12:nx_ret_arcobj]\n"
    "br x16\n"                             /* -> 0xf9b818 */
  );
}
#define NX_ARCOBJ_VA 0xf9b808u
static void nx_arcobj_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd10183ffu, 0xf90023feu, 0xa9054ff4u, 0xf9402808u };
  const volatile uint32_t *cur = (const volatile uint32_t *)(ub + NX_ARCOBJ_VA);
  if (cur[0] != exp[0] || cur[1] != exp[1] ||
      cur[2] != exp[2] || cur[3] != exp[3]) {
    debugPrintf("[arcobj] SKIP: entry-mark worker mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_arcobj = ub + 0xf9b818u;
  nx_arcobj_ub = ub;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_arcobj,
    (uint32_t)((uintptr_t)nx_tramp_arcobj >> 32),
  };
  so_patch_code((void *)(ub + NX_ARCOBJ_VA), patch, sizeof patch);
  debugPrintf("[arcobj] hooked entry-mark worker @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_ARCOBJ_VA), (void *)nx_tramp_arcobj,
              (void *)nx_ret_arcobj);
}

/* ---------------------------------------------------------------------------
 * Build #415: #414 served all nine reserves (five window + four heap
 * fallback, budget 1024/1024) and still died in STOCK code, at the object
 * builder that turns a count into allocated storage:
 *
 *   [xd] desc=0x101 pc=libunity.so+0xf8c8a0 far=0 esr=92000045
 *   [xd] ins+0 = f900001f str xzr,[x0]      (x0 = 0, x19 = 0, x20 = 0x52)
 *   [xd] lr = libunity.so+0xf890d0         (= the call site 0xf890cc)
 *
 * 0xf88acc is the caller: `bl 0x122bbac` (MemoryManager::Allocate, size 0xb0,
 * align 8, count 82, file/line args) puts the result in x21 and then hands it
 * to 0xf890a8 as `this`. The value was NULL, so the first store of the builder
 * faulted. Nothing in the log explains the NULL: no `[oc413] ... budget`, no
 * `MAP_FAILED`, no `mem403` (so it is not our malloc), and the OC pool still had
 * 144 MB of its 416 MB free while the window commits all succeeded. So the
 * allocator that refused is inside libunity.
 *
 * This build does not pretend to know which one. It turns the crash into one
 * log line and lets the engine continue with a NULL storage pointer, which is
 * what Unity's own "allocation failed" path does: the log names the caller
 * (`lr` of 0xf88acc) and the count, so the next run says which object and which
 * allocator gave up. Verify-first: the four displaced words are compared before
 * the site is patched. */
__attribute__((used)) static volatile uint64_t nx_b415_alloc;   /* ub + 0x122bbac */
__attribute__((used)) static volatile uint64_t nx_b415_ctor;    /* ub + 0xf890a8  */
__attribute__((used)) static volatile uint64_t nx_b415_cont;    /* ub + 0xf88b0c  */
__attribute__((used, noinline)) static void nx_b415_hit(uint64_t lr, uint64_t count) {
  static unsigned n;
  n++;
  if (n <= 8 || (n & 255u) == 0u)
    debugPrintf("[b415] Allocate(176,8,count=%llu) -> NULL lr=0x%llx (n=%u) -> storage left NULL\n",
                (unsigned long long)count, (unsigned long long)lr, n);
}
__attribute__((naked)) static void nx_tramp_b415(void) {
  __asm__ volatile(
    "sub sp, sp, #0x50\n"
    "stp x0, x1, [sp, #0x00]\n"
    "stp x2, x3, [sp, #0x10]\n"
    "stp x4, x5, [sp, #0x20]\n"
    "str x30, [sp, #0x30]\n"
    "adrp x16, nx_b415_alloc\n"
    "ldr x16, [x16, :lo12:nx_b415_alloc]\n"
    "blr x16\n"                             /* displaced stock 0xf88afc */
    "cbnz x0, 1f\n"
    "ldr x1, [sp, #0x30]\n"                 /* caller of the builder */
    "mov x2, x19\n"                         /* element count */
    "adrp x16, nx_b415_hit\n"
    "add x16, x16, :lo12:nx_b415_hit\n"
    "blr x16\n"
    "mov x21, xzr\n"
    "add sp, sp, #0x50\n"
    "adrp x16, nx_b415_cont\n"
    "ldr x16, [x16, :lo12:nx_b415_cont]\n"
    "br x16\n"                             /* -> 0xf88b0c */
    "1:\n"
    "ldp x2, x3, [sp, #0x10]\n"
    "ldp x4, x5, [sp, #0x20]\n"
    "mov x21, x0\n"                         /* displaced stock 0xf88b04 */
    "and x1, x19, #0xffff\n"                /* displaced stock 0xf88b00 */
    "adrp x16, nx_b415_ctor\n"
    "ldr x16, [x16, :lo12:nx_b415_ctor]\n"
    "blr x16\n"                             /* displaced stock 0xf88b08 */
    "ldr x30, [sp, #0x30]\n"
    "add sp, sp, #0x50\n"
    "adrp x16, nx_b415_cont\n"
    "ldr x16, [x16, :lo12:nx_b415_cont]\n"
    "br x16\n"                             /* -> 0xf88b0c */
  );
}
#define NX_B415_VA 0xf88afcu
static void nx_b415_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x940a8c2cu, 0x92403e61u, 0xaa0003f5u, 0x94000168u };
  const volatile uint32_t *cur = (const volatile uint32_t *)(ub + NX_B415_VA);
  if (cur[0] != exp[0] || cur[1] != exp[1] ||
      cur[2] != exp[2] || cur[3] != exp[3]) {
    debugPrintf("[b415] SKIP: builder mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_b415_alloc = ub + 0x122bbacu;
  nx_b415_ctor  = ub + 0xf890a8u;
  nx_b415_cont  = ub + 0xf88b0cu;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_b415,
    (uint32_t)((uintptr_t)nx_tramp_b415 >> 32),
  };
  so_patch_code((void *)(ub + NX_B415_VA), patch, sizeof patch);
  debugPrintf("[b415] hooked object builder @ %p -> tramp %p cont %p (alloc %p ctor %p)\n",
              (void *)(ub + NX_B415_VA), (void *)nx_tramp_b415,
              (void *)(ub + 0xf88b0cu), (void *)(ub + 0x122bbacu),
              (void *)(ub + 0xf890a8u));
}

/* ---------------------------------------------------------------------------
 * Build #390: #389 removed the ret-to-.rodata crash (xdraw.log has no PC
 * alignment fault) and the run went on into the entry-mark caller. It then
 * faulted deeper, in stock code:
 *
 *   [xd] desc=0x101 pc=libunity.so+0x122ec9c far=0 esr=92000005
 *   [xd] lr=libunity.so+0x122c304 x19=0x11ec511760
 *   ins-12 ...+0x122ec94: f9401660  ldr x0,[x19,#40]
 *   ins-8  ...+0x122ec98: aa1403e1  mov x1,x20
 *   ins    ...+0x122ec9c: f9400008  ldr x8,[x0]     <-- far=0
 *   ins+4  ...+0x122eca0: f9401908  ldr x8,[x8,#48]
 *   ins+8  ...+0x122eca4: d63f0100  blr x8
 *
 * The object at [x19+0x28] is NULL, so `ldr x8,[x0]` reads address 0
 * (far=0, esr 0x92000005 = translation fault level 1, read). The loop above
 * already guards its element loads with `cbz x0` (0x122ec54), but this final
 * dispatch has no NULL test. Treat a NULL object as "nothing to dispatch"
 * (w0=0, the value a failing callback returns) and continue at 0x122eca8,
 * whose `tbz w0,#0` then takes the normal path. Non-NULL objects replay the
 * four displaced words and the stock `blr`, so every normal call is unchanged.
 * Verify-first: the four words are compared before the site is patched. */
typedef struct {
  uintptr_t hits;
} arcn_r;
__attribute__((used)) static arcn_r nx_arcnull_r;
__attribute__((used, noinline)) static void nx_arcnull_hit(uint64_t zero,
                                                         uint64_t obj) {
  (void)zero;
  uint64_t n = ++nx_arcnull_r.hits;
  if (n <= 4 || (n & 255u) == 0u)
    debugPrintf("[arcnull] NULL dispatch #%llu obj=0x%llx -> skipped\n",
                (unsigned long long)n, (unsigned long long)obj);
}
__attribute__((used)) static volatile uint64_t nx_arcnull_cont;
__attribute__((naked)) static void nx_tramp_arcnull(void) {
  __asm__ volatile(
    "ldr x0, [x19, #40]\n"
    "cbnz x0, 1f\n"
    "mov x0, xzr\n"
    "mov x1, x19\n"                        /* log the container, not the zero */
    "adrp x16, nx_arcnull_hit\n"
    "add x16, x16, :lo12:nx_arcnull_hit\n"
    "blr x16\n"
    "mov w0, wzr\n"                        /* nothing dispatched -> not taken */
    "b 2f\n"
    "1:\n"
    "mov x1, x20\n"                        /* displaced stock 0x122ec98 */
    "ldr x8, [x0]\n"                        /* displaced stock 0x122ec9c */
    "ldr x8, [x8, #48]\n"                   /* displaced stock 0x122eca0 */
    "blr x8\n"                             /* displaced stock 0x122eca4 */
    "2:\n"
    "adrp x16, nx_arcnull_cont\n"
    "ldr x16, [x16, :lo12:nx_arcnull_cont]\n"
    "br x16\n"                             /* -> 0x122eca8 */
  );
}
#define NX_ARCNULL_VA 0x122ec94u
static void nx_arcnull_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9401660u, 0xaa1403e1u, 0xf9400008u, 0xf9401908u };
  const volatile uint32_t *cur = (const volatile uint32_t *)(ub + NX_ARCNULL_VA);
  if (cur[0] != exp[0] || cur[1] != exp[1] ||
      cur[2] != exp[2] || cur[3] != exp[3]) {
    debugPrintf("[arcnull] SKIP: dispatch mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_arcnull_cont = ub + 0x122eca8u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_arcnull,
    (uint32_t)((uintptr_t)nx_tramp_arcnull >> 32),
  };
  so_patch_code((void *)(ub + NX_ARCNULL_VA), patch, sizeof patch);
  debugPrintf("[arcnull] hooked NULL-guarded dispatch @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_ARCNULL_VA), (void *)nx_tramp_arcnull,
              (void *)nx_arcnull_cont);
}

/* ---------------------------------------------------------------------------
 * Build #423: NULL lazy-init target in the object read callback (0xf3b50c).
 *
 * runs/b422 (xdraw.log, faulting thread tid=1521):
 *   [xd] desc=0x101 pc=libunity.so+0xf3b588 far=0x78 esr=92000005
 *   [xd] x19=0x6f4b6cf910 x20=0
 *   ins-4 ...+0xf3b584: f9400a74  ldr x20,[x19,#16]
 *   ins   ...+0xf3b588: 3941e288  ldrb w8,[x20,#120]      <-- far = 0x78
 *   ins+4 ...+0xf3b58c: 350001a8  cbnz w8, 0xf3b5c0
 *
 * 0xf3b50c is the read callback that the queue drain at 0xf3fb58 calls for
 * every 0x90-byte element. It takes a target from [x19+0x10] and treats it as
 * a lazily initialised object: read the byte flag at +120, and when the flag
 * is clear build an argument at sp+0x28, call 0xf97cf0/0xf35e8c, then set the
 * flag. A NULL target makes that flag read fault at 0x78.
 *
 * With a NULL target there is nothing to initialise and the sp+0x28 argument
 * cannot be built (stock never writes that slot on any other path), so the
 * read is abandoned: log the container and return through the stock epilogue
 * at 0xf3b5d8. A non-NULL target replays the four displaced words and
 * continues at 0xf3b594 exactly as stock.
 * Verify-first: the four words at 0xf3b584 are compared before patching. */
volatile uint64_t nx_ob423_cont;    /* -> libunity+0xf3b5c0 (init done) */
volatile uint64_t nx_ob423_cont2;   /* -> libunity+0xf3b594 (init path) */
volatile uint64_t nx_ob423_skip;    /* -> libunity+0xf3b5d8 (epilogue)  */
__attribute__((used)) static uint64_t nx_ob423_hits;
__attribute__((used, noinline)) static int nx_ob423_rd(uint64_t a, uint64_t *v) {
  MemoryInfo mi; u32 pi;
  if (!a || (a >> 39)) return 0;
  if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R)) return 0;
  *v = *(volatile uint64_t *)a;
  return 1;
}
__attribute__((used, noinline)) static void nx_ob423_null(uint64_t ctx,
                                                         uint64_t obj) {
  uint64_t n = ++nx_ob423_hits;
  uint64_t o0 = 0, o1 = 0, o2 = 0, o3 = 0;
  uint64_t c0 = 0, c1 = 0, c2 = 0, c3 = 0, c4 = 0, c5 = 0;
  if (n > 8 && (n & 63u) != 0u) return;
  nx_ob423_rd(obj + 0x00, &o0); nx_ob423_rd(obj + 0x08, &o1);
  nx_ob423_rd(obj + 0x10, &o2); nx_ob423_rd(obj + 0x18, &o3);
  nx_ob423_rd(ctx + 0x30, &c0); nx_ob423_rd(ctx + 0x38, &c1);
  nx_ob423_rd(ctx + 0x40, &c2); nx_ob423_rd(ctx + 0x48, &c3);
  nx_ob423_rd(ctx + 0x50, &c4); nx_ob423_rd(ctx + 0x58, &c5);
  debugPrintf("[ob423] NULL lazy-init target #%llu obj=0x%llx ctx=0x%llx "
              "-> object read abandoned\n",
              (unsigned long long)n, (unsigned long long)obj,
              (unsigned long long)ctx);
  debugPrintf("[ob423] obj+00=0x%llx +08=0x%llx +10=0x%llx +18=0x%llx "
              "ctx+30=0x%llx +38=0x%llx +40=0x%llx +48=0x%llx +50=0x%llx +58=0x%llx\n",
              (unsigned long long)o0, (unsigned long long)o1,
              (unsigned long long)o2, (unsigned long long)o3,
              (unsigned long long)c0, (unsigned long long)c1,
              (unsigned long long)c2, (unsigned long long)c3,
              (unsigned long long)c4, (unsigned long long)c5);
}
__attribute__((naked)) static void nx_tramp_ob423(void) {
  __asm__ volatile(
    "ldr x20, [x19, #16]\n"              /* displaced stock 0xf3b584 */
    "cbnz x20, 1f\n"
    "mov x0, x1\n"                       /* job context */
    "mov x1, x19\n"                      /* container   */
    "adrp x16, nx_ob423_null\n"
    "add x16, x16, :lo12:nx_ob423_null\n"
    "blr x16\n"
    "adrp x16, nx_ob423_skip\n"
    "ldr x16, [x16, :lo12:nx_ob423_skip]\n"
    "br x16\n"                           /* -> 0xf3b5d8, stock epilogue */
    "1:\n"
    "ldrb w8, [x20, #120]\n"             /* displaced stock 0xf3b588 */
    "cbnz w8, 2f\n"                       /* displaced stock 0xf3b58c */
    "add x8, sp, #0x28\n"                 /* displaced stock 0xf3b590 */
    "adrp x16, nx_ob423_cont2\n"
    "ldr x16, [x16, :lo12:nx_ob423_cont2]\n"
    "br x16\n"                           /* -> 0xf3b594 */
    "2:\n"
    "adrp x16, nx_ob423_cont\n"
    "ldr x16, [x16, :lo12:nx_ob423_cont]\n"
    "br x16\n"                           /* -> 0xf3b5c0 */
  );
}
#define NX_OB423_VA 0xf3b584u
static void nx_ob423_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400a74u, 0x3941e288u, 0x350001a8u,
                                   0x9100a3e8u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_OB423_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[ob423] SKIP: lazy-init read mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ob423_cont = ub + 0xf3b5c0u;
  nx_ob423_cont2 = ub + 0xf3b594u;
  nx_ob423_skip = ub + 0xf3b5d8u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_ob423,
    (uint32_t)((uintptr_t)nx_tramp_ob423 >> 32),
  };
  so_patch_code((void *)(ub + NX_OB423_VA), patch, sizeof patch);
  debugPrintf("[ob423] hooked NULL-guarded lazy init @ %p -> tramp %p "
              "cont %p skip %p\n",
              (void *)(ub + NX_OB423_VA), (void *)nx_tramp_ob423,
              (void *)nx_ob423_cont, (void *)nx_ob423_skip);
}

/* ---------------------------------------------------------------------------
 * Build #392: #391 faulted in the 512-slot scan, not at the dispatch itself.
 *
 *   [xd] desc=0x101 pc=libunity.so+0x122ecdc far=0xf90023fed101c42f esr=92000004
 *   [xd] x8=0xf90023fed101c3ff x19=0x7863e4c780 x0=0x7d03f9c408
 *   ins   ...+0x122ecc8: f8756ac0  ldr x0,[x22,x21]
 *   ins+4 ...+0x122eccc: f108041f  cmp x0,#0x201
 *   ins+8 ...+0x122ecd0: 540000c3  b.cc 0x122ece8
 *   ins+c ...+0x122ecd4: f9400008  ldr x8,[x0]
 *   ins+10 ...+0x122ecdc: f9401908 ldr x8,[x8,#48]
 *
 * x0 = 0x7d03f9c408 = libunity+0x110a408 = UnityPlayer.nativeInjectEvent
 * (the address the log's own [natives] lines name), so one slot of the array
 * at x19+0x220 holds a CODE address. x8 = [x0] is the function's first two
 * instructions (d101c3ff f90023fe) and [x8+0x30] then faults: far = that
 * value + 0x30. An object can never live inside libunity's image, so a
 * slot that points into libunity code is never a valid dispatch target:
 * skip it and continue the scan at 0x122ece8. Valid slots replay the stock
 * words exactly, so nothing changes for them.
 *
 * #391 also leaves the meaning of x19 unknown, so the first pass dumps the
 * object ([x19], +0x18, +0x28) and the tables at +0x1d0/+0x200/+0x220, naming
 * every value that lands in libunity after a known entry point
 * (unity_entrypoints.h). Each slot is 8 bytes; the scan covers 512 slots
 * (`add x21,x21,#8; cmp x21,#0x1000`), and its index is a byte offset.
 *
 * Build #393: #392 faulted at the trampoline's own replay word, not in a job.
 *
 *   [xd] desc=0x101 pc=0x247b748c7c far=0 esr=92000005
 *   [xd] lr=libunity.so+0x122ecc0 x19=0x247d53d7b0
 *   ins-4 ...+0xcec78: a8c17be0  ldp x0,x30,[sp],#16
 *   ins+0 ...+0xcec7c: f9400008  ldr x8,[x0]        <- far = 0
 *
 * aota_nx base = 0x247b67a000 (creport PC aota+0x91412c is the svcBreak in
 * nx_exception_dump.c, and .text vaddr 0 == NRO offset 0), so pc =
 * aota_nx+0xcec7c = nx_tramp_arclist+0x2c: the replay spelled `ldr x8,[x0]`
 * out after restoring x0 from the stack, i.e. the CALLER's x0, not the slot
 * value the displaced `ldr x0,[x22,x21]` loaded. Stock keeps x0 = the slot
 * from 0x122ecc8 through 0x122ece0, so the replay has to keep it too. The
 * log agrees: five [arclist] skip lines (slots 0..4 are libunity entry
 * points), then the first slot that is neither code nor a job (slot 5 =
 * 0x100000001 in the dump) entered the replay with x0 = 0.
 *
 * #393 fixes both ends: x0..x8 and x30 are saved around the helper, so the
 * replay restores the slot into x0 (the caller's registers are restored too),
 * and the helper also skips a slot whose address or vtable is not readable at
 * +0x30, because stock would dereference it as well. Slot 5 is the first one.
 *
 * Verify-first: the four displaced words are compared before the site is
 * patched, and the b.cc at 0x122ecd0 is emulated (its literal would point
 * into the trampoline). Logging is bounded: the dump runs once, skips print
 * for the first 8 hits and then every 1024th.
 * ------------------------------------------------------------------------- */
typedef struct { uint32_t off; const char *name; } nx_arcl_nm;
static const nx_arcl_nm nx_arcl_names[] = {
  { OFF_initJni,                 "initJni" },
  { OFF_nativeDone,              "nativeDone" },
  { OFF_nativeApplicationUnload, "nativeApplicationUnload" },
  { OFF_nativeRender,            "nativeRender" },
  { OFF_nativeInjectEvent,       "nativeInjectEvent" },
  { OFF_nativeUnitySendMessage,  "nativeUnitySendMessage" },
  { OFF_JNI_OnLoad,              "JNI_OnLoad" },
  { OFF_nativeProxyInvoke,       "nativeProxyInvoke" },
  { 0x122ebe0u,                  "entry-mark worker" },
  { 0x122ec94u,                  "NULL dispatch site" },
  { 0xf9b808u,                   "arcobj entry" },
};
/* libunity's image size from the #391 [mod] line (25.3 MB). A heap pointer
 * can never land inside it, and every code/data address of the library does. */
#define NX_ARCL_IMAGE 0x1826000u
static uintptr_t nx_arcl_ub;         /* libunity base, set at install */
static uintptr_t nx_arcl_n;          /* entries >= 0x201 seen by the guard */
static int       nx_arcl_dumped;     /* the structure dump already ran */
__attribute__((used, noinline)) static void nx_arcl_val(const char *tag,
                                                       unsigned slot,
                                                       uint64_t v) {
  if (nx_arcl_ub && v >= nx_arcl_ub &&
      v < nx_arcl_ub + (uintptr_t)NX_ARCL_IMAGE) {
    uintptr_t off = (uintptr_t)v - nx_arcl_ub;
    const char *nm = 0;
    for (unsigned i = 0; i < sizeof nx_arcl_names / sizeof nx_arcl_names[0]; i++)
      if (nx_arcl_names[i].off == (uint32_t)off) {
        nm = nx_arcl_names[i].name;
        break;
      }
    if (nm)
      debugPrintf("[arclist] %s[%02u] = 0x%llx libunity+0x%x (%s)\n",
                  tag, slot, (unsigned long long)v, (unsigned)off, nm);
    else
      debugPrintf("[arclist] %s[%02u] = 0x%llx libunity+0x%x\n",
                  tag, slot, (unsigned long long)v, (unsigned)off);
    return;
  }
  debugPrintf("[arclist] %s[%02u] = 0x%llx\n", tag, slot,
              (unsigned long long)v);
}
static void nx_arcl_dump(uint64_t obj, uint64_t idx) {
  debugPrintf("[arclist] dump obj=0x%llx idx=0x%llx [obj]=0x%llx "
              "[obj+0x18]=0x%llx [obj+0x28]=0x%llx\n",
              (unsigned long long)obj, (unsigned long long)idx,
              (unsigned long long)*(const uint64_t *)(uintptr_t)obj,
              (unsigned long long)*(const uint64_t *)(uintptr_t)(obj + 0x18),
              (unsigned long long)*(const uint64_t *)(uintptr_t)(obj + 0x28));
  for (unsigned i = 0; i < 16; i++)
    nx_arcl_val("+0x1d0", i,
                *(const uint64_t *)(uintptr_t)(obj + 0x1d0 + 8u * i));
  for (unsigned i = 0; i < 16; i++)
    nx_arcl_val("+0x200", i,
                *(const uint64_t *)(uintptr_t)(obj + 0x200 + 8u * i));
  for (unsigned i = 0; i < 16; i++)
    nx_arcl_val("+0x220", i,
                *(const uint64_t *)(uintptr_t)(obj + 0x220 + 8u * i));
}
/* Returns 1 when the slot must not be dispatched: a libunity code address, an
 * unmapped slot, or a slot whose vtable is not readable at +0x30. */
__attribute__((used, noinline)) static int nx_arcl_code(uint64_t val,
                                                        uint64_t obj,
                                                        uint64_t idx) {
  uint64_t n = ++nx_arcl_n;
  int skip = 0;
  int why = 0;                        /* 1 code, 2 slot, 3 vtable */
  if (nx_arcl_ub != 0 && val >= nx_arcl_ub &&
      val < nx_arcl_ub + (uintptr_t)NX_ARCL_IMAGE) {
    skip = 1;
    why = 1;
  } else {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, val)) || !(mi.perm & Perm_R) ||
        mi.size < (val - mi.addr) + 0x38u) {
      skip = 1;
      why = 2;
    } else {
      uint64_t vt = *(const uint64_t *)(uintptr_t)val;
      if (vt == 0 || R_FAILED(svcQueryMemory(&mi, &pi, vt)) ||
          !(mi.perm & Perm_R) || mi.size < (vt - mi.addr) + 0x38u) {
        skip = 1;
        why = 3;
      }
    }
  }
  if (skip && (n <= 8 || (n & 1023u) == 0u)) {
    if (why == 1)
      debugPrintf("[arclist] skip ptr=0x%llx idx=0x%llx slot=%llu obj=0x%llx hit=#%llu\n",
                  (unsigned long long)val, (unsigned long long)idx,
                  (unsigned long long)(idx >> 3), (unsigned long long)obj,
                  (unsigned long long)n);
    else
      debugPrintf("[arclist] unreadable why=%d ptr=0x%llx idx=0x%llx slot=%llu "
                  "obj=0x%llx hit=#%llu\n",
                  why, (unsigned long long)val, (unsigned long long)idx,
                  (unsigned long long)(idx >> 3), (unsigned long long)obj,
                  (unsigned long long)n);
  }
  if (!nx_arcl_dumped) {
    nx_arcl_dumped = 1;
    nx_arcl_dump(obj, idx);
  }
  return skip;
}
__attribute__((used)) static volatile uintptr_t nx_arcl_cont;  /* -> 0x122ecd8 */
__attribute__((used)) static volatile uintptr_t nx_arcl_next;  /* -> 0x122ece8 */
__attribute__((naked)) static void nx_tramp_arclist(void) {
  __asm__ volatile(
    "ldr x0, [x22, x21]\n"                 /* displaced stock 0x122ecc8 */
    "cmp x0, #0x201\n"                      /* displaced stock 0x122eccc */
    "b.cc 1f\n"                             /* displaced stock 0x122ecd0 */
    "stp x0, x30, [sp, #-16]!\n"            /* x0 = the slot, not the caller's */
    "stp x1, x2, [sp, #-16]!\n"
    "stp x3, x4, [sp, #-16]!\n"
    "stp x5, x6, [sp, #-16]!\n"
    "stp x7, x8, [sp, #-16]!\n"
    "mov x1, x19\n"                         /* the object, for the dump */
    "mov x2, x21\n"                         /* slot index (byte offset) */
    "adrp x16, nx_arcl_code\n"
    "add x16, x16, :lo12:nx_arcl_code\n"
    "blr x16\n"
    "mov w9, w0\n"
    "ldp x7, x8, [sp], #16\n"
    "ldp x5, x6, [sp], #16\n"
    "ldp x3, x4, [sp], #16\n"
    "ldp x1, x2, [sp], #16\n"
    "ldp x0, x30, [sp], #16\n"              /* x0 = the slot again */
    "cbnz w9, 1f\n"                         /* code / unreadable -> skip */
    "ldr x8, [x0]\n"                        /* displaced stock 0x122ecd4 */
    "adrp x16, nx_arcl_cont\n"
    "ldr x16, [x16, :lo12:nx_arcl_cont]\n"
    "br x16\n"                              /* -> 0x122ecd8 */
    "1:\n"
    "adrp x16, nx_arcl_next\n"
    "ldr x16, [x16, :lo12:nx_arcl_next]\n"
    "br x16\n"                              /* -> 0x122ece8 */
  );
}
#define NX_ARCLIST_VA 0x122ecc8u
static void nx_arclist_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf8756ac0u, 0xf108041fu, 0x540000c3u, 0xf9400008u };
  const volatile uint32_t *cur = (const volatile uint32_t *)(ub + NX_ARCLIST_VA);
  if (cur[0] != exp[0] || cur[1] != exp[1] ||
      cur[2] != exp[2] || cur[3] != exp[3]) {
    debugPrintf("[arclist] SKIP: slot scan mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_arcl_ub = ub;
  nx_arcl_cont = ub + 0x122ecd8u;
  nx_arcl_next = ub + 0x122ece8u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_arclist,
    (uint32_t)((uintptr_t)nx_tramp_arclist >> 32),
  };
  so_patch_code((void *)(ub + NX_ARCLIST_VA), patch, sizeof patch);
  debugPrintf("[arclist] hooked slot scan @ %p -> tramp %p cont 0x%llx next 0x%llx "
              "(512 slots, 8 bytes each)\n",
              (void *)(ub + NX_ARCLIST_VA), (void *)nx_tramp_arclist,
              (unsigned long long)nx_arcl_cont, (unsigned long long)nx_arcl_next);
}

/* ---------------------------------------------------------------------------
 * Build #364: the #363 crash is the same "unset message id" story at the GET
 * end, one function before the #317 set().
 *
 * Test #363 (xdraw.log) faulted after the #363 VA guard did its job (no
 * [mva363] line, and global-metadata.dat no longer lands on a live reserve):
 *
 *   [xd] faulting thread tid=1078
 *   [xd] desc=0x101 pc=sdmc:/switch/aota/libunity.so+0xc43dd8 far=fffffffffffffff8
 *        esr=92000004
 *   [xd] lr=sdmc:/switch/aota/libunity.so+0xc4e4e4
 *
 * 0xc43dd8 is `ldr x8,[x8,w2,sxtw #3]` in the leaf getter
 *
 *   0xc43dbc ldr  w9,[x0,#16]        ; element count
 *   0xc43dc0 ldr  x4,[x0,#64]        ; "not found" callback
 *   0xc43dc4 mov  x8,x0
 *   0xc43dc8 mov  x0,x1
 *   0xc43dcc cmp  w9,w2              ; count vs index
 *   0xc43dd0 b.le 0xc43de4           ; empty / out of range -> default
 *   0xc43dd4 ldr  x8,[x8]            ; data
 *   0xc43dd8 ldr  x8,[x8,w2,sxtw #3] ; <-- data[-1]
 *   0xc43ddc cmp  x8,#0 / csel x4,x4,x8,eq
 *   0xc43de4 mov  w1,w2 / mov x2,x3 / br x4
 *
 * The caller at 0xc4e4d4 loads the index from the object (`ldr w2,[x20,#28]`),
 * the same message-id field the #317 set() caller reads, and this run's dump
 * records 48 set() calls that ALL carried idx=-1. With count=0 and idx=-1 the
 * stock `count > idx` test is TRUE, so the getter dereferences data[-1] =
 * NULL-8: far=0xfffffffffffffff8, esr 0x92000004 (translation fault). A
 * negative index can never name an element, and a NULL data pointer has no
 * element either, so the trampoline sends both cases to the stock "not found"
 * path (0xc43de4, x4 untouched). Every valid index keeps the stock loads.
 *
 * Verify-first: the four displaced words are compared before anything is
 * written. The record lives in bss and is printed by the snoop thread only
 * ([msg364] calls=/neg=), so the hook itself stays I/O-free except for one
 * line on the first negative index. */
typedef struct {
  uintptr_t calls;    /* lookups routed through the guard */
  uintptr_t neg;      /* idx < 0 (or no data): sent to the default callback */
  intptr_t  first_idx;
  uintptr_t first_count;
  uintptr_t nulldef;  /* #368: default callback was NULL -> returned 0 instead */
  intptr_t  nd_idx;
  uintptr_t nd_count;
  uintptr_t nd_obj;
  uintptr_t badcb;    /* #377: callback is not code -> returned 0 instead */
  uintptr_t badcb_val;
} msg364_rec;
__attribute__((used)) msg364_rec msg364_r;
volatile uint64_t nx_ret_msg364_after;  /* -> libunity+0xc43ddc */
volatile uint64_t nx_ret_msg364_def;    /* -> libunity+0xc43de4 */

__attribute__((used, noinline)) static int nx_msg364_route(void *obj, int idx, int count) {
  const void *data = obj ? *(void *const *)obj : NULL;
  /* #368: the element itself can be NULL; stock's csel then falls back to the
   * default callback, which is the same NULL-branch the def path guards. */
  if (idx >= 0 && idx < count && data && ((void *const *)data)[idx]) return 0;
  msg364_r.calls++;
  if (!msg364_r.neg) {
    msg364_r.first_idx = idx;
    msg364_r.first_count = (uintptr_t)count;
    debugPrintf("[msg364] get(idx=%d) on a list with count=%d data=%p -> default path\n",
                idx, count, data);
  }
  msg364_r.neg++;
  return 1;
}

/* #368: #367 crashed with pc=0, esr=0x82000005 (instruction abort/far=0) and
 * lr=libunity+0xc4e4e4 -- the return address of the `bl 0xc43dbc` that this
 * guard hooks. Inside 0xc43dbc the only indirect branch after that call is the
 * tail call `br x4` at 0xc43dec, and the dump has x4=0, x9=0 (count), x1=-1:
 * the list has no elements AND its default callback field ([x0,#64]) is NULL,
 * so the stock "not found" path branched to address 0. Record it and answer
 * "not found" (x0=0) instead of jumping to NULL. The record is printed by the
 * snoop thread, so this path stays I/O-free. */
/* #377: a callback field is only branched to when it is really code. Test #376
 * (xdraw.log) faulted with esr=0x8a000000 (PC alignment), pc=libunity+0x110e3f
 * and far=x4=0x0f77682e3f -- both inside the string
 * "...UnityEngine.AndroidJavaObject..." -- right after this getter's
 * "idx<0 -> default" path loaded the callback from [list+64]. A rodata pointer
 * is not a callback: answer "not found" (x0=0) instead of jumping to it. */
extern int xd_exec_ok(uintptr_t addr);
__attribute__((used, noinline)) static int nx_msg364_defok(uintptr_t cb) {
  return xd_exec_ok(cb);
}

__attribute__((used, noinline)) static void nx_msg364_badcb(void *obj, int idx,
                                                           int count, uintptr_t cb) {
  if (!msg364_r.badcb) {
    msg364_r.nd_idx = idx;
    msg364_r.nd_count = (uintptr_t)count;
    msg364_r.nd_obj = (uintptr_t)obj;
    msg364_r.badcb_val = cb;
    debugPrintf("[msg364] default callback 0x%llx is not code (idx=%d count=%d) -> not found\n",
                (unsigned long long)cb, idx, count);
  }
  msg364_r.badcb++;
}

__attribute__((used, noinline)) static void nx_msg364_nulldef(void *obj, int idx, int count) {
  if (!msg364_r.nulldef) {
    msg364_r.nd_idx = idx;
    msg364_r.nd_count = (uintptr_t)count;
    msg364_r.nd_obj = (uintptr_t)obj;
  }
  msg364_r.nulldef++;
}

__attribute__((naked)) static void nx_tramp_msg364(void) {
  __asm__ volatile(
    /* x8 = list object, w9 = count, w2 = index, x4 = default callback. */
    "sub sp, sp, #0x60\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x8, [sp, #32]\n"
    "stp x9, x30, [sp, #48]\n"
    "mov x0, x8\n"
    "mov w1, w2\n"
    "mov w2, w9\n"
    "adrp x16, nx_msg364_route\n"
    "add x16, x16, :lo12:nx_msg364_route\n"
    "blr x16\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x8, [sp, #32]\n"
    "ldp x9, x30, [sp, #48]\n"
    "cbnz w0, .Lmsg364_def\n"
    /* #384: unwind the frame on the stock path ONLY. The def paths restore sp
     * themselves, so unwinding here as well made them read x30 from the
     * CALLER's frame and add another 0x60 -- test #383 (pc=0, lr=0, sp 0x60 too
     * high, right after the first [msg364] badcb line) was this, not the game. */
    "add sp, sp, #0x60\n"
    /* displaced stock 0xc43dd4..0xc43dd8 */
    "ldr x8, [x8]\n"
    "ldr x8, [x8, w2, sxtw #3]\n"
    "adrp x16, nx_ret_msg364_after\n"
    "ldr x16, [x16, :lo12:nx_ret_msg364_after]\n"
    "br x16\n"                          /* -> 0xc43ddc */
    ".Lmsg364_def:\n"
    /* #377: only branch to the callback when it is really code; a rodata
     * pointer here was a PC alignment fault in #376. */
    "ldr x4, [sp, #32]\n"
    "cbz x4, .Lmsg364_nulldef\n"
    "mov x0, x4\n"
    "bl nx_msg364_defok\n"
    "cbz w0, .Lmsg364_badcb\n"
    "b .Lmsg364_def_call\n"
    /* #368: no default callback means the stock tail call `br x4` leaves for
     * address 0. Answer "not found" instead (x0=0). */
    ".Lmsg364_nulldef:\n"
    "ldr x0, [sp, #40]\n"               /* list object */
    "ldr w1, [sp, #16]\n"               /* index */
    "ldr w2, [sp, #48]\n"               /* count */
    "adrp x16, nx_msg364_nulldef\n"
    "add x16, x16, :lo12:nx_msg364_nulldef\n"
    "blr x16\n"
    "mov x0, xzr\n"
    "ldr x30, [sp, #56]\n"
    "add sp, sp, #0x60\n"
    "ret\n"
    ".Lmsg364_def_call:\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x8, [sp, #32]\n"
    "ldp x9, x30, [sp, #48]\n"
    "add sp, sp, #0x60\n"
    "adrp x16, nx_ret_msg364_def\n"
    "ldr x16, [x16, :lo12:nx_ret_msg364_def]\n"
    "br x16\n"                          /* -> 0xc43de4, x4 still the default */
    ".Lmsg364_badcb:\n"
    "ldr x0, [sp, #40]\n"               /* list object */
    "ldr w1, [sp, #16]\n"               /* index */
    "ldr w2, [sp, #48]\n"               /* count */
    "ldr x3, [sp, #32]\n"               /* the non-code callback */
    "adrp x16, nx_msg364_badcb\n"
    "add x16, x16, :lo12:nx_msg364_badcb\n"
    "blr x16\n"
    "mov x0, xzr\n"
    "ldr x30, [sp, #56]\n"
    "add sp, sp, #0x60\n"
    "ret\n"                              /* "not found", nothing is called */
  );
}

void msg364_dump(FILE *f) {
  if (!f || (!msg364_r.calls && !msg364_r.neg && !msg364_r.nulldef &&
             !msg364_r.badcb)) return;
  fprintf(f, "[msg364] get-guard calls=%llu neg=%llu first_idx=%lld first_count=%llu\n",
          (unsigned long long)msg364_r.calls, (unsigned long long)msg364_r.neg,
          (long long)msg364_r.first_idx, (unsigned long long)msg364_r.first_count);
  fprintf(f, "[msg364] nulldef=%llu nd_idx=%lld nd_count=%llu nd_obj=0x%llx\n",
          (unsigned long long)msg364_r.nulldef, (long long)msg364_r.nd_idx,
          (unsigned long long)msg364_r.nd_count, (unsigned long long)msg364_r.nd_obj);
  fprintf(f, "[msg364] badcb=%llu val=0x%llx\n",
          (unsigned long long)msg364_r.badcb,
          (unsigned long long)msg364_r.badcb_val);
  fflush(f);
}

#define NX_MSG364_VA 0xc43dccu

static void nx_msg364_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x6b02013fu, 0x540000adu, 0xf9400108u, 0xf862d908u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_MSG364_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[msg364] SKIP: getter mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ret_msg364_after = ub + 0xc43ddcu;
  nx_ret_msg364_def   = ub + 0xc43de4u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_msg364,
    (uint32_t)((uintptr_t)nx_tramp_msg364 >> 32),
  };
  so_patch_code((void *)(ub + NX_MSG364_VA), patch, sizeof patch);
  debugPrintf("[msg364] hooked get() guard @ %p -> tramp %p after %p def %p\n",
              (void *)(ub + NX_MSG364_VA), (void *)nx_tramp_msg364,
              (void *)nx_ret_msg364_after, (void *)nx_ret_msg364_def);
}

/* ---------------------------------------------------------------------------
 * Build #322: the #320/#321 crash is a NULL internal-error shader.
 *
 * Test #321 reproduced #320 exactly (pc=libunity+0x11f2fd0, far=0x30, x0=0,
 * tid=3024 Unity Main Thread, identical stack), so it is deterministic, not the
 * boot-time log volume #321 was testing. 0x11f2fd0 is a two-word getter,
 * `ldr x0,[x0,#48]; ret` -- field 0x30 of `this` -- and its only caller in the
 * backtrace is 0xe72fcc:
 *
 *   e72fe0  add x0, x0, #0x30    ; lock the material's shader slot
 *   e72fe4  bl  0x7c4a50
 *   e72fe8  mov x20, x0
 *   e72fec  mov x21, x0
 *   e72ff0  cbnz x0, 0xe72ffc    ; slot already has an object -> use it
 *   e72ff4  bl  0x11f2ecc        ; else GetOrCreateInternalErrorShader()
 *   e72ff8  mov x21, x0
 *   e72ffc  mov x0, x21
 *   e73000  bl  0x11f2fd0        ; ldr x0,[x0,#48]   <-- faults on NULL
 *   e73004  cbz x0, 0xe7311c     ; Unity's OWN null check, one step too late
 *
 * 0x11f2ecc is the lazy internal-error shader: it packs the descriptor
 * {0x1b11e4, 27} and calls 0xe2f908. The three bytes at 0x1b11e4 are
 * "Internal-ErrorShader.shader" (27 chars), and `str x0,[x19,#1544]` caches the
 * result -- including a NULL. This run's log shows exactly that failure right
 * before the fault, in both crashing builds and in neither earlier one:
 *
 *   Unity: The resource Internal-ErrorShader.shader could not be loaded
 *          from the resource file!   (x3)
 *
 * So 0xe72fcc hands a NULL argument to the getter four bytes before the
 * instruction that would have coped with a NULL result. x0 == x21 at
 * 0xe72ffc on BOTH incoming paths (the cbnz path never touched either, and the
 * create path just did `mov x21, x0`), so the `mov x0, x21` can become the
 * missing check while the non-null path stays bit-for-bit identical:
 *
 *   cbz x21, 0xe7311c           ; 0xb4000915
 *
 * 0xe7311c is a plain epilogue (ldp x20,x19 / ldp x22,x21 / ldp x24,x23 /
 * ldr x30,[sp],#64 / ret) that returns x0 (still 0) -- the exact state the
 * stock `cbz x0,0xe7311c` produces when the shader is missing. Verify-first:
 * the three words at 0xe72ffc are compared before anything is written.
 *
 * This does not conjure the missing shader; it makes the engine take the
 * failure path it already implements instead of faulting on it. The next log
 * shows whether the run survives without that fallback -- and if it does not,
 * which site it reaches next.
 * ------------------------------------------------------------------------- */
/* ---------------------------------------------------------------------------
 * Build #438: why do #433/#435/#437 lose the builtin resources (20x
 * "Internal-ErrorShader.shader could not be loaded", 0x "Soft.psd"... src
 * no mscorlib-resources open) while #432/#434 do not?
 *
 * The #437 log shows the two runs execute the SAME calls up to that point
 * (diff of the debug stream: same base.apk offsets, same first bytes, same
 * brodcast, same apk reads) and then 0xe2f908 (the resource loader called by
 * GetOrCreateInternalErrorShader 0x11f2ecc) returns NULL right after
 * "Plugins: Couldn't open libswappywrapper".  Its first check is
 *
 *   e2f920  ldrb w8, [x0, #84]     ; x0 = [global 0x1796640] (resource mgr)
 *   e2f924  cbz  w8, 0xe2fa10      ; flag 0 -> return NULL at once
 *   e2f928  ldp  x8, x9, [x2]      ; resource name descriptor {ptr,len}
 *   e2f92c  mov  x19, x2
 *
 * In good runs the flag is 1 when the render loop asks; in bad runs the
 * resource loader thread (tid 33279 in #437) has not finished registering
 * the builtin resource file yet, the caller caches the NULL
 * (0x11f2f08 str x0,[x19,#1544]) and every material/scene falls back to the
 * missing-shader error.  So this build waits (bounded, 1 ms sleeps, max
 * 400 ms on the first zero, 20 ms afterwards) for [mgr+84] to turn 1 before
 * taking the stock zero path.  If it turns 1 the stock load runs and the
 * error cascade should disappear; if it never turns 1 the log says so and
 * the old path is taken unchanged.
 * Verify-first: the four words at 0xe2f920 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_rmw_cont;    /* -> libunity+0xe2f930 */
volatile uint64_t nx_rmw_zero;    /* -> libunity+0xe2fa10 (return NULL) */
__attribute__((used, noinline)) static void nx_rmw438_wait(uint64_t mgr, uint64_t lr) {
  static unsigned calls, turns, timed_out;
  unsigned n = ++calls;
  if (!mgr) {
    if (n <= 24u)
      debugPrintf("[rmw438] #%u mgr=NULL lr=%p\n", n, (void *)(uintptr_t)lr);
    return;
  }
  unsigned char b = *(volatile unsigned char *)(uintptr_t)(mgr + 84u);
  if (n <= 24u)
    debugPrintf("[rmw438] #%u mgr=%p flag=%u lr=%p\n", n, (void *)(uintptr_t)mgr, b,
                (void *)(uintptr_t)lr);
  if (b) return;
  unsigned limit = timed_out ? 20u : 400u;
  for (unsigned i = 0; i < limit; i++) {
    svcSleepThread(1000000ULL);
    b = *(volatile unsigned char *)(uintptr_t)(mgr + 84u);
    if (b) {
      turns++;
      debugPrintf("[rmw438] mgr=%p flag 0->1 after %u ms (#%u lr=%p turns=%u)\n",
                  (void *)(uintptr_t)mgr, i + 1u, n, (void *)(uintptr_t)lr, turns);
      return;
    }
  }
  timed_out = 1;
  if (n <= 32u || (n & 63u) == 0u)
    debugPrintf("[rmw438] STILL 0 after %u ms (#%u lr=%p) -> old path\n",
                limit, n, (void *)(uintptr_t)lr);
}
__attribute__((naked)) static void nx_tramp_rmw438(void) {
  __asm__ volatile(
    "sub sp, sp, #160\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "str x18, [sp, #144]\n"
    "str x30, [sp, #152]\n"
    "ldr x1, [sp, #152]\n"
    "bl nx_rmw438_wait\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x10, x11, [sp, #80]\n"
    "ldp x12, x13, [sp, #96]\n"
    "ldp x14, x15, [sp, #112]\n"
    "ldp x16, x17, [sp, #128]\n"
    "ldr x18, [sp, #144]\n"
    "ldr x30, [sp, #152]\n"
    "add sp, sp, #160\n"
    "cbz x0, 2f\n"
    "ldrb w8, [x0, #84]\n"              /* displaced 0xe2f920 */
    "cbnz w8, 1f\n"
    "2:\n"
    "adrp x16, nx_rmw_zero\n"
    "ldr x16, [x16, :lo12:nx_rmw_zero]\n"
    "br x16\n"                           /* -> 0xe2fa10 (return NULL) */
    "1:\n"
    "ldp x8, x9, [x2]\n"                 /* displaced 0xe2f928 */
    "mov x19, x2\n"                      /* displaced 0xe2f92c */
    "adrp x16, nx_rmw_cont\n"
    "ldr x16, [x16, :lo12:nx_rmw_cont]\n"
    "br x16\n"                           /* -> 0xe2f930 */
  );
}
#define NX_RMW438_VA 0xe2f920u
static void nx_rmw438_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x39415008u, 0x34000768u, 0xa9402448u, 0xaa0203f3u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_RMW438_VA + 4u * (uint32_t)i);
  if (cur[0] == 0x58000050u && cur[1] == 0xd61f0200u) {
    debugPrintf("[rmw438] hook @%p already applied -- ok\n", (void *)(ub + NX_RMW438_VA));
    return;
  }
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[rmw438] SKIP: site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_rmw_cont = ub + 0xe2f930u;
  nx_rmw_zero = ub + 0xe2fa10u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_rmw438,
    (uint32_t)((uintptr_t)nx_tramp_rmw438 >> 32),
  };
  so_patch_code((void *)(ub + NX_RMW438_VA), patch, sizeof patch);
  debugPrintf("[rmw438] hooked resource-loader flag check @ %p -> tramp %p cont %p zero %p\n",
              (void *)(ub + NX_RMW438_VA), (void *)nx_tramp_rmw438,
              (void *)nx_rmw_cont, (void *)nx_rmw_zero);
}

/* ---------------------------------------------------------------------------
 * Build #439: #438 showed the resource-manager ready flag is ALREADY 1 when
 * the loader fails (`[rmw438] #1..4 flag=1`) and the Internal-ErrorShader /
 * Soft.psd errors persist.  So the failure in 0xe2f908 is one of the checks
 * after the flag: e2f944 bl 0x84dcb8 -> res in x0; e2f950 w8=[res+16];
 * e2f954 ldp w9,w10,[x20+48]; e2f958 w8>>=21; e2f95c w8-=w9;
 * e2f960 cmp w8,w10; e2f964 b.cc e2fa14 (success).  Fall-through hits the
 * error path at 0xe2f968, the branch target of the flag-zero check too.
 * Hook 0xe2f968 (4 words adrp/add/add/mov) to log res, raw>>21, lo/hi,
 * x20, the descriptor on the caller stack and the name string, then replay
 * the 4 stock instructions and continue at 0xe2f978.
 * Verify-first: the four words at 0xe2f968 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_rmw439_str;   /* -> libunity+0x17923c (error fmt arg) */
volatile uint64_t nx_rmw439_cont;  /* -> libunity+0xe2f978 */
volatile uint64_t nx_rmw439_ub;    /* libunity runtime base (for #440 map dump) */
__attribute__((used, noinline)) static void nx_rmw439_fail(uint64_t res, uint64_t descp,
                                                          uint64_t x20, uint64_t sp0) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 32u && (k & 63u)) return;
  uint64_t dptr = 0, dlen = 0, sptr = 0, slen = 0, w9 = 0, w10 = 0, w8raw = 0;
  if (descp && nx365_readable(descp, 16)) {
    dptr = *(volatile uint64_t *)(uintptr_t)descp;
    dlen = *(volatile uint64_t *)(uintptr_t)(descp + 8);
  }
  if (nx365_readable(sp0 + 24, 16)) {
    sptr = *(volatile uint64_t *)(uintptr_t)(sp0 + 24);
    slen = *(volatile uint64_t *)(uintptr_t)(sp0 + 32);
  }
  if (res && nx365_readable(res + 16, 4))
    w8raw = *(volatile uint32_t *)(uintptr_t)(res + 16);
  if (x20 && nx365_readable(x20 + 48, 8)) {
    w9 = *(volatile uint32_t *)(uintptr_t)(x20 + 48);
    w10 = *(volatile uint32_t *)(uintptr_t)(x20 + 52);
  }
  uint64_t np = dptr ? dptr : sptr, nl = dptr ? dlen : slen;
  char nm[33]; int i = 0;
  if (np && nl && nx365_readable(np, nl < 64 ? nl : 64)) {
    unsigned lim = nl < 32 ? (unsigned)nl : 32u;
    for (; i < (int)lim; i++) {
      char c = ((const char *)(uintptr_t)np)[i];
      nm[i] = (c >= 32 && c < 127) ? c : '.';
    }
  }
  nm[i] = 0;
  unsigned r21 = (unsigned)(w8raw >> 21);
  int inr = (res && w10 && (uint32_t)(r21 - (uint32_t)w9) < (uint32_t)w10);
  debugPrintf("[rmw439] fail #%u res=%p w8=%u>>21=%u lo=%u hi=%u inrange=%d name=\"%s\" len=%llu x20=%p descp=%p stackdesc=%llx,%llx\n",
              k, (void *)(uintptr_t)res, (unsigned)w8raw, r21, (unsigned)w9, (unsigned)w10, inr,
              nm, (unsigned long long)nl, (void *)(uintptr_t)x20, (void *)(uintptr_t)descp,
              (unsigned long long)sptr, (unsigned long long)slen);
  /* Build #440: is the miss at the first lookup (mgr map, key==0) or at the
   * global map (key!=0)?  key = *(sp0+0x50) is the value 0xe2fa38 returned;
   * 0x84dcb8 returns 0 at once when that value is 0.  mcnt/gentry dump both
   * maps' sizes so the next build knows whether they were never filled or
   * just do not contain this key.  Layout from the disasm: mgr map
   * {base=[mgr], count=[mgr+16], entry=0x28}; global map controller at
   * [ub+0x16e7970] -> {buckets=[g], mask=[g+8]} (see 0x84dcb8 / 0x5930f4).
   * Verify-first: every read goes through nx365_readable. */
  uint64_t key = 0, mgr = 0, mbase = 0, mcnt = 0, gm = 0, gbase = 0, gmask = 0, gcnt = 0;
  uint64_t ub = nx_rmw439_ub;
  if (nx365_readable(sp0 + 0x50, 8))
    key = *(volatile uint64_t *)(uintptr_t)(sp0 + 0x50);
  if (ub && nx365_readable(ub + 0x1796640, 8)) {
    mgr = *(volatile uint64_t *)(uintptr_t)(ub + 0x1796640);
    if (mgr && nx365_readable(mgr, 24)) {
      mbase = *(volatile uint64_t *)(uintptr_t)mgr;
      mcnt = *(volatile uint64_t *)(uintptr_t)(mgr + 16);
    }
  }
  if (ub && nx365_readable(ub + 0x16e7970, 8)) {
    gm = *(volatile uint64_t *)(uintptr_t)(ub + 0x16e7970);
    if (gm && nx365_readable(gm, 24)) {
      gbase = *(volatile uint64_t *)(uintptr_t)gm;
      gmask = *(volatile uint64_t *)(uintptr_t)(gm + 8);
      gcnt = *(volatile uint64_t *)(uintptr_t)(gm + 16);
    }
  }
  debugPrintf("[rmw440] #%u key=%llx x1=%p mgr=%p mbase=%p mcnt=%llu gm=%p gbase=%p gmask=%llx gcnt=%llu\n",
              k, (unsigned long long)key, (void *)(uintptr_t)x20, (void *)(uintptr_t)mgr,
              (void *)(uintptr_t)mbase, (unsigned long long)mcnt, (void *)(uintptr_t)gm,
              (void *)(uintptr_t)gbase, (unsigned long long)gmask, (unsigned long long)gcnt);
  /* Build #448: #447 restored the mgr entries (e00 key=7e251050000000e) but
   * 0x84dcb8 still returns 0.  Probe the real hash map it searches: map =
   * [gm] = gbase; map fields {base=[map], mask=w[map+8], f16, f24}; buckets
   * are 24 bytes {tag, key, val}.  Scan all buckets for the lookup key so the
   * next log shows whether the key is missing, or present with a NULL value,
   * and whether the map is populated at all. */
  if (k <= 4u && gbase && nx365_readable(gbase, 32)) {
    uint64_t hbase = *(volatile uint64_t *)(uintptr_t)gbase;
    uint32_t hw = *(volatile uint32_t *)(uintptr_t)(gbase + 8);
    uint64_t f16 = *(volatile uint64_t *)(uintptr_t)(gbase + 16);
    uint64_t f24 = *(volatile uint64_t *)(uintptr_t)(gbase + 24);
    uint64_t hidx = ((uint32_t)key * 0x9e3779b1u) & (uint64_t)hw;
    debugPrintf("[rmw448] #%u map=%p hbase=%p hw=%x f16=%llx f24=%llx hidx=%llx\n", k,
                (void *)(uintptr_t)gbase, (void *)(uintptr_t)hbase, hw,
                (unsigned long long)f16, (unsigned long long)f24,
                (unsigned long long)hidx);
    if (hbase && hw && (hw & 7u) == 0u && hw <= 0x3ffff8u) {
      uint32_t nb = (hw >> 3) + 1u;
      unsigned occ = 0, hits = 0, hit_i = 0;
      uint64_t hit_val = 0;
      for (unsigned i = 0; i < nb; i++) {
        uint64_t ea = hbase + (uint64_t)i * 24u;
        if (!nx365_readable(ea, 24)) continue;
        uint32_t tag = *(volatile uint32_t *)(uintptr_t)ea;
        uint64_t ek = *(volatile uint64_t *)(uintptr_t)(ea + 8);
        uint64_t ev = *(volatile uint64_t *)(uintptr_t)(ea + 16);
        /* #449: the empty sentinel is tag=0xffffffff, key=0, val=0; the old
         * #448 test (tag || ek) counted every sentinel bucket as non-empty. */
        if (tag != 0xffffffffu) {
          if (occ < 4u)
            debugPrintf("[rmw448] b%u tag=%x key=%llx val=%llx\n", i, tag,
                        (unsigned long long)ek, (unsigned long long)ev);
          occ++;
          if (ek == key) {
            hits++;
            if (!hit_i) { hit_i = i + 1u; hit_val = ev; }
          }
        }
      }
      debugPrintf("[rmw448] #%u nb=%u occ=%u hits=%u hit_i=%u hit_val=%llx\n", k, nb,
                  occ, hits, hit_i, (unsigned long long)hit_val);
    }
  }
  if (mbase && mcnt && nx365_readable(mbase, 80)) {
    const volatile uint64_t *e = (const volatile uint64_t *)(uintptr_t)mbase;
    debugPrintf("[rmw440] entry0 %llx %llx %llx %llx %llx | entry1 %llx %llx %llx %llx %llx\n",
                (unsigned long long)e[0], (unsigned long long)e[1], (unsigned long long)e[2],
                (unsigned long long)e[3], (unsigned long long)e[4], (unsigned long long)e[5],
                (unsigned long long)e[6], (unsigned long long)e[7], (unsigned long long)e[8],
                (unsigned long long)e[9]);
  }
  /* Build #441: key==0 in every #440 fail.  Dump the whole mgr map (entries of
   * 40 bytes: {char *name, u64 objptr, u64 f16, u64 value24, u64 f32}; lower
   * bound is by strcmp(name) then [objptr+40] vs [x1+40]) so the next log
   * shows whether the failing name is missing, stored with value 0, or the
   * array order is broken (entry0 was all zero in #440).  Also dump x1's
   * fields and the target string.  Only for the first 2 failures. */
  if (k <= 2u && mbase && mcnt && mcnt <= 64u && nx365_readable(mbase, (uint64_t)mcnt * 40u)) {
    debugPrintf("[rmw441] #%u target=\"%s\" x1=%p x1q=%llx %llx %llx %llx %llx %llx %llx %llx\n",
                k, nm, (void *)(uintptr_t)x20,
                (unsigned long long)((x20 && nx365_readable(x20, 8)) ? *(volatile uint64_t *)(uintptr_t)x20 : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 8, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 8) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 16, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 16) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 24, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 24) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 32, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 32) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 40, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 40) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 48, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 48) : 0),
                (unsigned long long)((x20 && nx365_readable(x20 + 56, 8)) ? *(volatile uint64_t *)(uintptr_t)(x20 + 56) : 0));
    for (unsigned i = 0; i < (unsigned)mcnt; i++) {
      const volatile uint64_t *en = (const volatile uint64_t *)(uintptr_t)(mbase + (uint64_t)i * 40u);
      uint64_t nm0 = en[0], ob = en[1], v16 = en[2], v24 = en[3], v32 = en[4];
      char enm[33]; int j = 0;
      if (nm0 && nx365_readable(nm0, 1)) {
        unsigned lim = 0;
        while (lim < 32u && nx365_readable(nm0 + lim, 1)) {
          char c = ((const char *)(uintptr_t)nm0)[lim];
          if (!c) break;
          enm[j++] = (c >= 32 && c < 127) ? c : '.';
          lim++;
        }
      }
      enm[j] = 0;
      uint64_t o40 = 0;
      if (ob && nx365_readable(ob + 40, 4))
        o40 = *(volatile uint32_t *)(uintptr_t)(ob + 40);
      debugPrintf("[rmw441] e%02u name=\"%s\" nm=%llx obj=%llx obj40=%llx f16=%llx val24=%llx f32=%llx\n",
                  i, enm, (unsigned long long)nm0, (unsigned long long)ob,
                  (unsigned long long)o40, (unsigned long long)v16,
                  (unsigned long long)v24, (unsigned long long)v32);
    }
  }
}
__attribute__((naked)) static void nx_tramp_rmw439(void) {
  __asm__ volatile(
    "sub sp, sp, #160\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "str x18, [sp, #144]\n"
    "str x30, [sp, #152]\n"
    "mov x1, x19\n"
    "mov x2, x20\n"
    "add x3, sp, #160\n"
    "bl nx_rmw439_fail\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x10, x11, [sp, #80]\n"
    "ldp x12, x13, [sp, #96]\n"
    "ldp x14, x15, [sp, #112]\n"
    "ldp x16, x17, [sp, #128]\n"
    "ldr x18, [sp, #144]\n"
    "ldr x30, [sp, #152]\n"
    "add sp, sp, #160\n"
    "adrp x16, nx_rmw439_str\n"
    "ldr x0, [x16, :lo12:nx_rmw439_str]\n"
    "add x8, sp, #0x28\n"                  /* displaced 0xe2f970 */
    "mov x1, x19\n"                        /* displaced 0xe2f974 */
    "adrp x16, nx_rmw439_cont\n"
    "ldr x16, [x16, :lo12:nx_rmw439_cont]\n"
    "br x16\n"                             /* -> 0xe2f978 */
  );
}
#define NX_RMW439_VA 0xe2f968u
static void nx_rmw439_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd0ff9a40u, 0x9108f000u, 0x9100a3e8u, 0xaa1303e1u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_RMW439_VA + 4u * (uint32_t)i);
  if (cur[0] == 0x58000050u && cur[1] == 0xd61f0200u) {
    debugPrintf("[rmw439] hook @%p already applied -- ok\n", (void *)(ub + NX_RMW439_VA));
    return;
  }
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[rmw439] SKIP: site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_rmw439_str  = ub + 0x17923cu;
  nx_rmw439_cont = ub + 0xe2f978u;
  nx_rmw439_ub   = ub;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_rmw439,
    (uint32_t)((uintptr_t)nx_tramp_rmw439 >> 32),
  };
  so_patch_code((void *)(ub + NX_RMW439_VA), patch, sizeof patch);
  debugPrintf("[rmw439] hooked resource-loader fail path @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_RMW439_VA), (void *)nx_tramp_rmw439, (void *)nx_rmw439_cont);
}

/* ---------------------------------------------------------------------------
 * Build #442: #441 proved the mgr map is intact-but-short: 33 entries, sorted,
 * name "" at e00, and the 32 named entries are exactly registrations #65..#96
 * (0xe2ec24 registers 96 builtins, then tail-calls the sort/dedupe at 0xe2f728).
 * The 64 missing ones (Internal-ErrorShader, Soft.psd, ...) are the first 64
 * registrations.  Two candidates: the 0xe39b04 vector grow (memcpy of the old
 * 64 entries when append #65 doubles the buffer) loses them, or the
 * sort/dedupe removes them.  Log the vector right after that grow (0xe39bb0)
 * and right before the sort body (0xe2f760) to see which side has the zeros.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_rmw442_cont;   /* -> ub+0xe2f770 */
volatile uint64_t nx_rmw442_low;    /* -> ub+0xe2f7a8 */
volatile uint64_t nx_rmw442_bcont;  /* -> ub+0xe39bc0 */
volatile uint64_t nx_rmw442_ub;
volatile uint64_t nx_rmw445_cont;    /* -> ub+0xe39b14 */
__attribute__((used)) static uint64_t nx_rmw445_pre_n;   /* #445 */
/* #447: snapshot of the live entries taken in the pre-grow hook.  #446 proved
 * that by the time the post-grow hook runs, the realloc path has already
 * freed the old block and the allocator has overwritten the first entry's
 * name pointer (entry e00 name became "" -> Internal-ErrorShader lookup
 * failed -> NULL resource -> crash in libunity+0x11f4548).  Copy the bytes
 * BEFORE the realloc touches them. */
#define NX_RMW446_SNAP_BYTES 32768u
static uint64_t nx_rmw446_snap_mgr, nx_rmw446_snap_base, nx_rmw446_snap_bytes;
static uint8_t nx_rmw446_snap[NX_RMW446_SNAP_BYTES];

static void nx_rmw442_dump(const char *tag, uint64_t mgr, uint64_t base, uint64_t cnt) {
  static const unsigned idx[] = {0u,1u,2u,3u,31u,32u,33u,63u,64u,65u,95u};
  uint64_t cap = 0;
  if (mgr && nx365_readable(mgr + 24, 8)) cap = *(volatile uint64_t *)(uintptr_t)(mgr + 24);
  debugPrintf("[rmw443] %s mgr=%p base=%p cnt=%llu cap=%llu\n", tag, (void *)(uintptr_t)mgr,
              (void *)(uintptr_t)base, (unsigned long long)cnt, (unsigned long long)cap);
  if (!base) return;
  for (unsigned k = 0; k < sizeof idx / sizeof idx[0]; k++) {
    unsigned i = idx[k];
    if ((uint64_t)i >= cnt) break;
    uint64_t ea = base + (uint64_t)i * 40u;
    if (!nx365_readable(ea, 40)) {
      debugPrintf("[rmw443] e%02u unreadable @%p\n", i, (void *)(uintptr_t)ea);
      continue;
    }
    const volatile uint64_t *e = (const volatile uint64_t *)(uintptr_t)ea;
    uint64_t nm = e[0], ob = e[1], v16 = e[2], v24 = e[3], v32 = e[4];
    char s[33]; int j = 0;
    if (nm && nx365_readable(nm, 1)) {
      for (unsigned l = 0; l < 32u && nx365_readable(nm + l, 1); l++) {
        char c = ((const char *)(uintptr_t)nm)[l];
        if (!c) break;
        s[j++] = (c >= 32 && c < 127) ? c : '.';
      }
    }
    s[j] = 0;
    debugPrintf("[rmw443] e%02u name=\"%s\" nm=%llx obj=%llx v16=%llx v24=%llx v32=%llx\n",
                i, s, (unsigned long long)nm, (unsigned long long)ob,
                (unsigned long long)v16, (unsigned long long)v24, (unsigned long long)v32);
  }
}
__attribute__((used, noinline)) static void nx_rmw442_sort(uint64_t mgr, uint64_t cnt, uint64_t base) {
  nx_rmw442_dump("pre-sort", mgr, base, cnt);
}
/* #445: the #444 log shows the resource map losing ALL old entries on the
 * grow from base 0x44055c2db0 (cnt=2, entries valid) to 0x44055c2e80 (cnt=4,
 * all zero). Dump the old block right before the grow (hook 0xe39b04) and the
 * old + new blocks right after the realloc/memcpy (hook 0xe39bb0), plus the
 * 0x40 bytes before each base (engine heap header / size), so the next log
 * shows whether the old buffer was already zero before the grow or the copy
 * itself dropped it. */
static void nx_rmw445_hdr(const char *tag, uint64_t base) {
  if (!base || !nx365_readable(base - 0x40, 0x40)) return;
  const volatile uint64_t *h = (const volatile uint64_t *)(uintptr_t)(base - 0x40);
  debugPrintf("[rmw445] %s hdr@%p-0x40: %llx %llx %llx %llx %llx %llx %llx %llx\n",
              tag, (void *)(uintptr_t)base,
              (unsigned long long)h[0], (unsigned long long)h[1],
              (unsigned long long)h[2], (unsigned long long)h[3],
              (unsigned long long)h[4], (unsigned long long)h[5],
              (unsigned long long)h[6], (unsigned long long)h[7]);
}
__attribute__((used, noinline)) static void nx_rmw445_pre(uint64_t mgr) {
  uint64_t n = ++nx_rmw445_pre_n;
  if (!mgr || !nx365_readable(mgr, 32)) {
    debugPrintf("[rmw445] pre-grow #%llu mgr=0x%llx unreadable\n",
                (unsigned long long)n, (unsigned long long)mgr);
    return;
  }
  uint64_t base = *(volatile uint64_t *)(uintptr_t)mgr;
  uint64_t cnt  = *(volatile uint64_t *)(uintptr_t)(mgr + 16);
  uint64_t cap  = *(volatile uint64_t *)(uintptr_t)(mgr + 24);
  debugPrintf("[rmw445] pre-grow #%llu mgr=0x%llx base=0x%llx cnt=%llu capfield=0x%llx\n",
              (unsigned long long)n, (unsigned long long)mgr,
              (unsigned long long)base, (unsigned long long)cnt,
              (unsigned long long)cap);
  /* #447: snapshot the entries now, while the old buffer is still intact. */
  nx_rmw446_snap_bytes = 0;
  if (base && cnt > 0 && cnt <= NX_RMW446_SNAP_BYTES / 40u) {
    uint64_t bytes = cnt * 40u;
    if (nx365_readable(base, bytes)) {
      const volatile uint8_t *s = (const volatile uint8_t *)(uintptr_t)base;
      for (uint64_t i = 0; i < bytes; i++) nx_rmw446_snap[i] = s[i];
      nx_rmw446_snap_mgr = mgr;
      nx_rmw446_snap_base = base;
      nx_rmw446_snap_bytes = bytes;
    }
  }
  nx_rmw445_hdr("old", base);
  nx_rmw442_dump("pre-grow", mgr, base, cnt);
}
__attribute__((naked)) static void nx_tramp_rmw445_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "bl nx_rmw445_pre\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "ldr x8, [x0, #24]\n"           /* displaced stock 0xe39b04 */
    "ands x8, x8, #0xfffffffffffffffe\n"
    "csinc x1, x8, xzr, ne\n"
    "adrp x16, nx_rmw445_cont\n"
    "ldr x16, [x16, :lo12:nx_rmw445_cont]\n"
    "br x16\n"
  );
}
__attribute__((used, noinline)) static void nx_rmw442_grow(uint64_t mgr, uint64_t newbase) {
  uint64_t cnt = 0, oldbase = 0;
  if (mgr && nx365_readable(mgr + 16, 8)) {
    cnt = *(volatile uint64_t *)(uintptr_t)(mgr + 16);
    oldbase = *(volatile uint64_t *)(uintptr_t)mgr;
  }
  /* #447: restore the pre-grow snapshot over a moved buffer.  The old block
   * is already freed/clobbered here, so fall back to copying from it only if
   * no matching snapshot exists. */
  if (oldbase && newbase && oldbase != newbase && cnt > 0 && cnt < 100000u) {
    uint64_t bytes = cnt * 40u;
    if (nx365_readable(newbase, bytes)) {
      volatile uint8_t *d = (volatile uint8_t *)(uintptr_t)newbase;
      if (nx_rmw446_snap_bytes == bytes && nx_rmw446_snap_mgr == mgr &&
          nx_rmw446_snap_base == oldbase) {
        uint64_t diff = bytes;
        for (uint64_t i = 0; i < bytes; i++) {
          if (nx_rmw446_snap[i] != d[i]) { diff = i; break; }
        }
        if (diff < bytes) {
          for (uint64_t i = 0; i < bytes; i++) d[i] = nx_rmw446_snap[i];
          debugPrintf("[rmw447] restored snapshot grow mgr=0x%llx old=0x%llx new=0x%llx cnt=%llu bytes=%llu firstdiff=%llu\n",
                      (unsigned long long)mgr, (unsigned long long)oldbase,
                      (unsigned long long)newbase, (unsigned long long)cnt,
                      (unsigned long long)bytes, (unsigned long long)diff);
        }
        nx_rmw446_snap_bytes = 0;
      } else if (nx365_readable(oldbase, bytes)) {
        const volatile uint8_t *s = (const volatile uint8_t *)(uintptr_t)oldbase;
        uint64_t diff = bytes;
        for (uint64_t i = 0; i < bytes; i++) {
          if (s[i] != d[i]) { diff = i; break; }
        }
        if (diff < bytes) {
          if (newbase < oldbase) {
            for (uint64_t i = 0; i < bytes; i++) d[i] = s[i];
          } else {
            for (uint64_t i = bytes; i-- > 0; ) d[i] = s[i];
          }
          debugPrintf("[rmw446] repaired moved grow mgr=0x%llx old=0x%llx new=0x%llx cnt=%llu bytes=%llu firstdiff=%llu\n",
                      (unsigned long long)mgr, (unsigned long long)oldbase,
                      (unsigned long long)newbase, (unsigned long long)cnt,
                      (unsigned long long)bytes, (unsigned long long)diff);
        }
      }
    }
  }
  debugPrintf("[rmw445] post-grow mgr=0x%llx oldbase=0x%llx newbase=0x%llx cnt=%llu\n",
              (unsigned long long)mgr, (unsigned long long)oldbase,
              (unsigned long long)newbase, (unsigned long long)cnt);
  nx_rmw445_hdr("old", oldbase);
  nx_rmw445_hdr("new", newbase);
  nx_rmw442_dump("old-entries", mgr, oldbase, cnt);
  nx_rmw442_dump("post-grow", mgr, newbase, cnt);
}
__attribute__((naked)) static void nx_tramp_rmw442_sort(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x8, [sp, #64]\n"
    "str x30, [sp, #72]\n"
    "mov x0, x19\n"
    "mov x1, x22\n"
    "mov x2, x21\n"
    "bl nx_rmw442_sort\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldr x8, [sp, #64]\n"
    "ldr x30, [sp, #72]\n"
    "add sp, sp, #80\n"
    "mov w8, #0x28\n"
    "cmp x22, #0x80\n"
    "madd x20, x22, x8, x21\n"
    "adrp x16, nx_rmw442_low\n"
    "ldr x16, [x16, :lo12:nx_rmw442_low]\n"
    "adrp x17, nx_rmw442_cont\n"
    "ldr x17, [x17, :lo12:nx_rmw442_cont]\n"
    "cmp x22, #0x80\n"
    "csel x16, x16, x17, ls\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_rmw442_grow(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x8, [sp, #64]\n"
    "str x30, [sp, #72]\n"
    "mov x0, x19\n"
    "mov x1, x21\n"
    "bl nx_rmw442_grow\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldr x8, [sp, #64]\n"
    "ldr x30, [sp, #72]\n"
    "add sp, sp, #80\n"
    "lsl x8, x20, #1\n"
    "str x8, [x19, #24]\n"
    "str x21, [x19]\n"
    "ldp x20, x19, [sp, #16]\n"
    "adrp x16, nx_rmw442_bcont\n"
    "ldr x16, [x16, :lo12:nx_rmw442_bcont]\n"
    "br x16\n"
  );
}
#define NX_RMW442_SORT_VA 0xe2f760u
#define NX_RMW442_GROW_VA 0xe39bb0u
/* #443: 0xe39b60 is `b e39bb8`, the second exit of the grow routine. It lands
 * inside the 4-word patch at 0xe39bb0 (on the literal word), which crashed #442.
 * Redirect it to 0xe39bb0 so both exits go through the hook. */
#define NX_RMW443_GROWB_VA 0xe39b60u
#define NX_RMW445_PRE_VA 0xe39b04u
static void nx_rmw442_install_one(uintptr_t ub, uint32_t va, const uint32_t exp[4],
                                  void *tramp, const char *what) {
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + va + 4u * (uint32_t)i);
  if (cur[0] == 0x58000050u && cur[1] == 0xd61f0200u) {
    debugPrintf("[rmw443] hook %s @%p already applied -- ok\n", what, (void *)(ub + va));
    return;
  }
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[rmw443] SKIP %s: site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                what, cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)tramp,
    (uint32_t)((uintptr_t)tramp >> 32),
  };
  so_patch_code((void *)(ub + va), patch, sizeof patch);
  debugPrintf("[rmw443] hooked %s @%p -> tramp %p\n", what, (void *)(ub + va), tramp);
}
static void nx_rmw442_install(uintptr_t ub) {
  static const uint32_t exp_sort[4] = { 0x52800508u, 0xf10202dfu, 0x9b0856d4u, 0x540001edu };
  static const uint32_t exp_grow[4] = { 0xd37ffa88u, 0xf9000e68u, 0xf9000275u, 0xa9414ff4u };
  nx_rmw442_ub    = ub;
  nx_rmw442_cont  = ub + 0xe2f770u;
  nx_rmw442_low   = ub + 0xe2f7a8u;
  nx_rmw442_bcont = ub + 0xe39bc0u;
  nx_rmw445_cont  = ub + 0xe39b14u;
  nx_rmw442_install_one(ub, NX_RMW442_SORT_VA, exp_sort, (void *)nx_tramp_rmw442_sort, "pre-sort");
  nx_rmw442_install_one(ub, NX_RMW442_GROW_VA, exp_grow, (void *)nx_tramp_rmw442_grow, "post-grow");
  {
    static const uint32_t exp_pre[4] = { 0xf9400c08u, 0xf27ff908u, 0x9a9f1501u, 0x14000001u };
    nx_rmw442_install_one(ub, NX_RMW445_PRE_VA, exp_pre, (void *)nx_tramp_rmw445_pre, "pre-grow");
  }
  {
    uint32_t cur = *(volatile uint32_t *)(ub + NX_RMW443_GROWB_VA);
    if (cur == 0x14000016u) {          /* b e39bb8 */
      uint32_t nb = 0x14000014u;       /* b e39bb0 */
      if (so_patch_code((void *)(ub + NX_RMW443_GROWB_VA), &nb, sizeof nb) == 0)
        debugPrintf("[rmw443] grow alt branch @%p redirected to hook\n",
                    (void *)(ub + NX_RMW443_GROWB_VA));
      else
        debugPrintf("[rmw443] grow alt branch patch FAILED\n");
    } else if (cur == 0x14000014u) {
      debugPrintf("[rmw443] grow alt branch already redirected\n");
    } else {
      debugPrintf("[rmw443] SKIP grow alt branch: have 0x%08x\n", cur);
    }
  }
}

/* ---------------------------------------------------------------------------
 * Build #449/#450: #448 showed the global hash map is valid but completely
 * empty (65536 sentinel buckets tag=0xffffffff), so 0x84dcb8 misses and falls
 * back to c47600(key) -> f858f0(pm,key,-1).  f858f0 does f8571c (loaded-object
 * cache) then f859d4 (load by key), and f859d4 first calls
 * f95820([pm+0x80], key, &desc) and only on success calls f860c8(...).
 * Hook both call sites in f859d4, dump persistent-manager range fields.
 * #449 only logged the first 12 successful calls and the #449 log was cut
 * before the failing resource phase.  #450 logs the first 32 successes plus
 * every rejected key (w0 bit0 == 0) and every zero final result, so the next
 * log captures the failing key even when it is past call #12.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_rmw449_f95820;  /* -> ub+0xf95820 (lookup by key) */
volatile uint64_t nx_rmw449_cont1;   /* -> ub+0xf85ac8 */
volatile uint64_t nx_rmw449_cont2;   /* -> ub+0xf85b08 */
volatile uint64_t nx_rmw449_skip;    /* -> ub+0xf85ae8 */
__attribute__((used, noinline)) static void nx_rmw449_res(uint64_t w0, uint64_t pm,
                                                          uint64_t key, uint64_t d0,
                                                          uint64_t d1) {
  static unsigned n, nbad;
  if ((uint32_t)(key >> 32) != 0x07e25105u) return;
  unsigned k = ++n;
  unsigned bad = (w0 & 1u) ? 0u : 1u;
  if (bad) {
    unsigned b = ++nbad;
    if (b > 48u) return;
  } else if (k > 32u) {
    return;
  }
  uint64_t fm = 0, fb = 0, fmax = 0, fid = 0;
  if (pm && nx365_readable(pm + 0x80, 8)) {
    fm = *(volatile uint64_t *)(uintptr_t)(pm + 0x80);
    if (fm && nx365_readable(fm + 132, 12)) {
      fb   = *(volatile uint32_t *)(uintptr_t)(fm + 132);
      fmax = *(volatile uint32_t *)(uintptr_t)(fm + 136);
      fid  = *(volatile uint32_t *)(uintptr_t)(fm + 140);
    }
  }
  debugPrintf("[rmw450] res #%u key=%llx w0=%x bad=%u d0=%llx d1=%llx pm=%p fm=%p base=%llx max=%llx fid=%llx\n",
              k, (unsigned long long)key, (unsigned)(w0 & 0xffffffffu), bad,
              (unsigned long long)d0, (unsigned long long)d1,
              (void *)(uintptr_t)pm, (void *)(uintptr_t)fm,
              (unsigned long long)fb, (unsigned long long)fmax,
              (unsigned long long)fid);
}
__attribute__((used, noinline)) static void nx_rmw449_done(uint64_t res, uint64_t key,
                                                           uint64_t pm) {
  static unsigned n, nzero;
  if ((uint32_t)(key >> 32) != 0x07e25105u) return;
  unsigned k = ++n;
  if (!res) {
    unsigned z = ++nzero;
    if (z > 64u) return;
  } else if (k > 32u) {
    return;
  }
  debugPrintf("[rmw450] done #%u key=%llx res=%p pm=%p zero=%u\n", k,
              (unsigned long long)key, (void *)(uintptr_t)res,
              (void *)(uintptr_t)pm, res ? 0u : 1u);
}
__attribute__((naked)) static void nx_tramp_rmw449_res(void) {
  __asm__ volatile(
    "sub sp, sp, #32\n"
    "str x30, [sp, #0]\n"
    "adrp x16, nx_rmw449_f95820\n"
    "ldr x16, [x16, :lo12:nx_rmw449_f95820]\n"
    "blr x16\n"                       /* original f95820([pm+0x80], key, sp) */
    "str w0, [sp, #8]\n"
    "mov x1, x19\n"                   /* pm */
    "ldr x2, [sp, #56]\n"             /* key = caller sp+24 */
    "ldr x3, [sp, #32]\n"             /* desc d0 = caller sp+0 */
    "ldr x4, [sp, #40]\n"             /* desc d1 = caller sp+8 */
    "bl nx_rmw449_res\n"
    "ldr w0, [sp, #8]\n"
    "ldr x30, [sp, #0]\n"
    "add sp, sp, #32\n"
    "mov x23, xzr\n"                  /* displaced f85abc */
    "tbz w0, #0, 1f\n"                /* displaced f85ac0 */
    "ldr x1, [sp, #24]\n"             /* displaced f85ac4 */
    "adrp x16, nx_rmw449_cont1\n"
    "ldr x16, [x16, :lo12:nx_rmw449_cont1]\n"
    "br x16\n"                        /* -> f85ac8 */
    "1:\n"
    "adrp x16, nx_rmw449_skip\n"
    "ldr x16, [x16, :lo12:nx_rmw449_skip]\n"
    "br x16\n"                        /* -> f85ae8 */
  );
}
__attribute__((naked)) static void nx_tramp_rmw449_done(void) {
  __asm__ volatile(
    "sub sp, sp, #32\n"
    "str x30, [sp, #0]\n"
    "mov x0, x23\n"
    "ldr x1, [sp, #56]\n"             /* key = caller sp+24 */
    "mov x2, x19\n"                   /* pm */
    "bl nx_rmw449_done\n"
    "ldr x30, [sp, #0]\n"
    "add sp, sp, #32\n"
    "mov x0, x23\n"                   /* displaced f85af8 */
    "ldp x20, x19, [sp, #64]\n"       /* displaced f85afc */
    "ldp x22, x21, [sp, #48]\n"       /* displaced f85b00 */
    "ldr x30, [sp, #16]\n"            /* displaced f85b04 */
    "adrp x16, nx_rmw449_cont2\n"
    "ldr x16, [x16, :lo12:nx_rmw449_cont2]\n"
    "br x16\n"                        /* -> f85b08 */
  );
}
static void nx_rmw449_install(uintptr_t ub) {
  nx_rmw449_f95820 = ub + 0xf95820u;
  nx_rmw449_cont1  = ub + 0xf85ac8u;
  nx_rmw449_cont2  = ub + 0xf85b08u;
  nx_rmw449_skip   = ub + 0xf85ae8u;
  static const uint32_t exp_res[4] = { 0x94003f5au, 0xaa1f03f7u, 0x36000140u, 0xf9400fe1u };
  static const uint32_t exp_done[4] = { 0xaa1703e0u, 0xa9444ff4u, 0xa94357f6u, 0xf9400bfeu };
  nx_rmw442_install_one(ub, 0xf85ab8u, exp_res, (void *)nx_tramp_rmw449_res, "rmw449-res");
  nx_rmw442_install_one(ub, 0xf85af8u, exp_done, (void *)nx_tramp_rmw449_done, "rmw449-done");
}

#define NX_ERRS322_VA 0xe72ffcu

static void nx_errs322_install(uintptr_t ub) {
  static const uint32_t exp[3] = { 0xaa1503e0u, 0x940dfff4u, 0xb40008c0u };
  static const uint32_t guarded[3] = { 0xb4000915u, 0x940dfff4u, 0xb40008c0u };
  uint32_t cur[3];
  for (int i = 0; i < 3; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_ERRS322_VA + 4u * (uint32_t)i);
  if (memcmp(cur, guarded, sizeof cur) == 0) {
    debugPrintf("[errs322] guard @%p already applied -- ok\n",
                (void *)(ub + NX_ERRS322_VA));
    return;
  }
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[errs322] SKIP: mismatch (have 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2]);
    return;
  }
  uint32_t w = guarded[0];
  so_patch_code((void *)(ub + NX_ERRS322_VA), &w, sizeof w);
  debugPrintf("[errs322] guard @%p: cbz x21 -> 0x%x (no Internal-ErrorShader)\n",
              (void *)(ub + NX_ERRS322_VA), (unsigned)(ub + 0xe7311cu));
}

/* ---------------------------------------------------------------------------
 * Build #476: #475 got past the archive-name vector (restore #1 fired on
 * 0x594be4, all 6 names present, 0 layout/missing-script errors) and reached
 * the renderer's shader pass-list builder (0xdee4d0..0xdee528):
 *   [xd] faulting tid=1637 (Unity Main Thread) pc=nx_tramp_pass341+0x14
 *   far=0 esr=92000005 lr=libunity+0xdee528
 *   x0=0x7e80054e10 x8=0 x9=0, R20 shows "<Unnamed Pass 0>"
 * The #341 guard checked [obj+64] != 0, but here the pass-list struct is
 * non-NULL and its entry table [passlist+72] is NULL. Sibling getter at
 * 0xe90530 already returns 0 when [passlist+120]==0 (0xe9054c), so returning
 * 0 from this path is the stock "no pass" answer.
 * ------------------------------------------------------------------------- */
/* Build #501: #500 crashed at stock 0xe90510 (`ldr x0,[x8,#8]!`) with
 * x8=[obj+0x38]=2, far=0xa, same caller 0xdee524 / R20 "<Unnamed Pass 0>".
 * The #476 guard only sat on the second branch (0xe90518); the first branch
 * (`ldr x8,[obj,#56]; cbz x8; ldr x0,[x8,#8]!; ret`) trusted that field. Both
 * branches are now validated here, and the trampoline moves to the getter
 * entry 0xe90508 (only caller is 0xdee524). */
__attribute__((used, noinline)) static uint64_t nx_pass341_get(uint64_t obj) {
  static unsigned logged;
  if (!obj || !nx365_readable(obj, 88)) {
    if (logged++ < 6) debugPrintf("[pass341] bad obj %p -> 0\n", (void *)(uintptr_t)obj);
    return 0;
  }
  uint64_t a = *(volatile uint64_t *)(uintptr_t)(obj + 56);
  if (a) {
    if (nx365_readable(a, 16))
      return *(volatile uint64_t *)(uintptr_t)(a + 8);
    if (logged++ < 6) {
      uint64_t f30 = *(volatile uint64_t *)(uintptr_t)(obj + 0x30);
      uint64_t f38 = *(volatile uint64_t *)(uintptr_t)(obj + 0x38);
      uint64_t f40 = *(volatile uint64_t *)(uintptr_t)(obj + 0x40);
      uint64_t f48 = *(volatile uint64_t *)(uintptr_t)(obj + 0x48);
      uint64_t f50 = *(volatile uint64_t *)(uintptr_t)(obj + 0x50);
      uint64_t f58 = *(volatile uint64_t *)(uintptr_t)(obj + 0x58);
      debugPrintf("[pass341] bad p56=%p obj=%p f30=%llx %llx %llx %llx %llx %llx -> 0\n",
          (void *)(uintptr_t)a, (void *)(uintptr_t)obj,
          (unsigned long long)f30, (unsigned long long)f38,
          (unsigned long long)f40, (unsigned long long)f48,
          (unsigned long long)f50, (unsigned long long)f58);
    }
    return 0;
  }
  uint64_t pl = *(volatile uint64_t *)(uintptr_t)(obj + 64);
  if (!pl) return 0;
  if (!nx365_readable(pl, 128)) {
    if (logged++ < 6) debugPrintf("[pass341] unreadable passlist obj=%p pl=%p -> 0\n",
        (void *)(uintptr_t)obj, (void *)(uintptr_t)pl);
    return 0;
  }
  int32_t idx = *(volatile int32_t *)(uintptr_t)(obj + 80);
  uint64_t tab = *(volatile uint64_t *)(uintptr_t)(pl + 72);
  if (!tab) {
    if (logged++ < 6) debugPrintf("[pass341] NULL entry table obj=%p pl=%p idx=%d -> 0\n",
        (void *)(uintptr_t)obj, (void *)(uintptr_t)pl, (int)idx);
    return 0;
  }
  if (idx < 0 || !nx365_readable(tab + (uint64_t)idx * 8, 8)) {
    if (logged++ < 6) debugPrintf("[pass341] bad entry tab=%p idx=%d -> 0\n",
        (void *)(uintptr_t)tab, (int)idx);
    return 0;
  }
  return *(volatile uint64_t *)(uintptr_t)(tab + (uint64_t)idx * 8);
}

/* ---------------------------------------------------------------------------
 * Build #341: the #340 crash is the same missing-shader story one step further.
 *
 * Test #340 (log b340) is the first run that gets past the #339 OOM: newlib
 * reports 2800 MB, no [fb316] memalign FAILED, and the JavaVM hand-off is the
 * default. The engine then loads the courtroom scene (four header lines of the
 * render loop, sentinel frame=1 for ~3 minutes) and dies in the Unity Main
 * Thread's renderer with our own dump (xdraw.log):
 *
 *   faulting thread tid=2661
 *   desc=0x101 pc=libunity.so+0xe90520 far=0000000000000048 esr=92000005
 *   x8 0000000000000000   x0 00000051a007d090   lr=libunity+0xdee528
 *   ins+0  libunity.so+0xe90520: f9402508   ldr x8, [x8, #72]
 *
 * i.e. `ldr x8,[x0,#64]` (0xe90518) returned NULL and the very next live use
 * dereferences it at +0x48. The getter is a leaf:
 *
 *   e90508  ldr x8,[x0,#56] ; cbz x8,e90518 ; ldr x0,[x8,#8]! ; ret
 *   e90518  ldr x8,[x0,#64]              <-- NULL for this object
 *   e9051c  ldrsw x9,[x0,#80]
 *   e90520  ldr x8,[x8,#72]              <-- far=0x48
 *   e90524  add x8,x8,x9,lsl #3
 *   e90528  ldr x0,[x8]
 *   e9052c  ret
 *   e9054c  mov x0,xzr ; ret             <-- the NULL return the neighbours use
 *
 * The object being walked is a ShaderLab pass list: this run's dump shows
 * "<Unnamed Pass 0>" twice in x20's block, and the same boot prints
 *
 *   Unity: The resource Internal-ErrorShader.shader could not be loaded
 *          from the resource file!   (x3)
 *
 * before 606 "referenced script (Unknown)" behaviours and the fault -- the
 * exact resource failure #322 already guards at the material-shader site. Here
 * a shader whose pass list is NULL is walked instead.
 *
 * The stock sequence is replaced by the same 4-word ldr/br trampoline shape as
 * #120/#311/#315/#317. The trampoline re-executes the stock instructions and
 * returns 0 when the pass list is NULL, which is what 0xe9054c (the sibling
 * branch's own NULL return) hands back. Non-NULL behaviour is bit-identical.
 * Verify-first: the four stock words are compared before anything is written.
 * ------------------------------------------------------------------------- */
/* #503: #501/#502 kept the #500 asset data healthy up to frame-1 tidx=23 but
 * from #501 (entry hook at 0xe90508 calling C for every pass lookup) the
 * frame-1 PreloadManager read tidx=23 got 56/2364 and tidx=24 980/5284 again
 * (plus the poisoned-free storm and the newlib _malloc_r crash).  The only
 * source delta #500->#501 was this hook, so the hot first branch now stays in
 * asm (no C call, no syscall) exactly like stock; only the NULL pass list and
 * an implausible small pointer (the #500 crash was a=2) fall through to C. */
#define NX_PASS341_VA 0xe90508u /* Build #501: hook the getter entry (was 0xe90518) */

/* #506: #503's asm fast path (no C call on the p56!=0 branch) was the only
 * behaviour delta between good test #502 and the deterministic bad reads in
 * #503/#504/#505 (same type entry, same objects; only the pass getter hook
 * changed).  Restore the #502 trampoline that validates through C on every
 * call, so the log can tell whether the short-read mode follows that hook or
 * not. */
__attribute__((naked)) static void nx_tramp_pass341(void) {
  __asm__ volatile(
    "sub sp, sp, #16\n"
    "str x30, [sp]\n"
    "bl nx_pass341_get\n"
    "ldr x30, [sp]\n"
    "add sp, sp, #16\n"
    "ret\n"
  );
}

static void nx_pass341_install(uintptr_t ub) {
  /* 0xe90508: ldr x8,[x0,#56]; cbz x8,e90518; ldr x0,[x8,#8]!; ret */
  static const uint32_t exp[4] = { 0xf9401c08u, 0xb4000068u, 0xf8408d00u, 0xd65f03c0u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_PASS341_VA + 4u * (uint32_t)i);
  if (cur[0] == 0x58000050u && cur[1] == 0xd61f0200u) {
    debugPrintf("[pass341] guard @%p already applied -- ok\n",
                (void *)(ub + NX_PASS341_VA));
    return;
  }
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[pass341] SKIP: pass getter mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_pass341,
    (uint32_t)((uintptr_t)nx_tramp_pass341 >> 32),
  };
  so_patch_code((void *)(ub + NX_PASS341_VA), patch, sizeof patch);
  debugPrintf("[pass341] guard @%p -> tramp %p (getter entry 0xe90508, both paths validated)\n",
              (void *)(ub + NX_PASS341_VA), (void *)nx_tramp_pass341);
}

/* ---------------------------------------------------------------------------
 * Build #326: silence PlayerInitEngineGraphics' advisory "hardware" dialog.
 *
 * Test #324 finally showed what the black screen was waiting on: a JNI dialog
 * titled "Error" with the message "Your device does not match the hardware
 * requirements of this application." built from inside the first nativeRender.
 * The message is a single literal in libunity.so (vaddr 0xfff58) and the code
 * that passes it to the error reporter is one site, at 0x11088b8, inside
 * PlayerInitEngineGraphics:
 *
 *   11088a0  mov  w0, wzr
 *   11088a4  bl   0xe35d9c        ; w0 = GPU-supported?
 *   11088a8  tbnz w0, #0, 0x11088d4 ; supported: skip the dialog
 *   11088ac  "Error" / "Your device does not match ..." -> 0x1123b9c
 *   11088c8  bl   0x10e337c
 *   11088cc  add  x0, x0, #0x68
 *   11088d0  bl   0x10e72d4        ; build + show the dialog (blocks)
 *   11088d4  "PlayerInitEngineGraphics OK" -- the SAME continuation
 *
 * So Unity treats this check as advisory: both arms meet again at 0x11088d4 and
 * the engine prints "PlayerInitEngineGraphics OK" either way. Only the modal
 * dialog in between can stop it, and on this port it always does -- our Java
 * alert-dialog side hands back null, so nothing is displayed and the main
 * thread parks in a condition wait for a button that can never be pressed.
 *
 * The fix is therefore not a capability guess but the branch Unity itself takes
 * when the check passes: turn the conditional `tbnz` at 0x11088a8 into the
 * unconditional `b 0x11088d4`. Nothing else in the function changes and the
 * genuinely fatal "Unable to initialize the Unity Engine." path (0x11087a8) is
 * deliberately left alone. Verify-first: the exact stock word is checked
 * before anything is written.
 * ------------------------------------------------------------------------- */
#define NX_GPU326_VA 0x11088a8u

static void nx_gpu326_install(uintptr_t ub) {
  const uint32_t exp    = 0x37000160u;  /* tbnz w0, #0, 0x11088d4 */
  const uint32_t to     = 0x1400000bu;  /* b         0x11088d4    */
  volatile uint32_t *p = (volatile uint32_t *)(ub + NX_GPU326_VA);
  uint32_t cur = *p;
  if (cur == to) {
    debugPrintf("[gpu326] skip-dialog @%p already applied -- ok\n",
                (void *)(ub + NX_GPU326_VA));
    return;
  }
  if (cur != exp) {
    debugPrintf("[gpu326] SKIP: mismatch @%p (have 0x%08x want 0x%08x)\n",
                (void *)(ub + NX_GPU326_VA), cur, exp);
    return;
  }
  so_patch_code((void *)(ub + NX_GPU326_VA), &to, sizeof to);
  debugPrintf("[gpu326] hardware-check dialog skipped @%p: 0x%08x -> 0x%08x (b 0x%x)\n",
              (void *)(ub + NX_GPU326_VA), cur, to, (unsigned)(ub + 0x11088d4u));
}

/* ---------------------------------------------------------------------------
 * Build #437: NULL head entry in the OpenFile/file-queue worker (0xcedbd0).
 *
 * runs/b436log (xdraw.log):
 *   [xd] faulting thread tid=1085
 *   [xd] desc=0x101 pc=sdmc:/switch/aota/libunity.so+0xcedbd0 far=0x59 esr=92000005
 *   [xd] lr=sdmc:/switch/aota/libunity.so+0xcedba4 sp=...
 *   [xd] x20 0  x21 0x3c98005510  x22/x25 0x53c915ceb0
 *   [xd] SP+0a0: data=0x540c013320 0x4a902b003e count=0x2f cap2=0x80
 *
 * 0xcedb78 is called in a loop by 0xced994 (the thread thunk 0xced61c sits
 * behind the generic thread runner 0x1239610). It first calls 0xceda24, which
 * takes the object's pending list (object 0x3c98005510), splits it into the
 * two vectors on the caller's stack (x1/x2 of 0xcedb78) and appends each
 * element pointer; then 0xcedb78 picks the first non-empty vector (x25) and
 * processes its head element (x20). At 0xcedbcc it reads `[x20+0x59]`; here
 * x20 was 0, so the byte access faulted at far=0x59. The vector header says
 * count=47, capacity=64 and data=0x540c013320, and that data block reads back
 * all zeros -- the 47 elements were lost after the realloc grow, or the head
 * slot came back zero.
 *
 * The stock loop removes an element by memmove'ing the tail over the head and
 * decrementing count (see 0xcedc50). Do the same for a NULL head and return 1
 * so 0xced994 loops back for the rest of the list, instead of faulting.
 * A non-NULL head replays the four displaced words unchanged.
 * Verify-first: the four words at 0xcedbc4 are compared before patching.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ced437_cont;   /* -> libunity+0xcedbd4 (cbz w8, ...) */
volatile uint64_t nx_ced437_epi;    /* -> libunity+0xcee014 (mov w0,w19; epilogue) */
__attribute__((used)) static uint64_t nx_ced437_hits;
__attribute__((used, noinline)) static void nx_ced437_null(uint64_t vec) {
  uint64_t n = ++nx_ced437_hits;
  uint64_t *v = (uint64_t *)(uintptr_t)vec;
  uint64_t cnt = v[2], dat = v[0];
  uint64_t *d = (uint64_t *)(uintptr_t)dat;
  uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0, ql = 0, nz = 0;
  if (d && cnt > 0 && nx365_readable((uintptr_t)d, (size_t)((cnt > 256 ? 256 : cnt) * 8u))) {
    uint64_t lim = cnt > 256 ? 256 : cnt;
    for (uint64_t i = 0; i < lim; i++) if (d[i]) nz++;
    q0 = d[0];
    q1 = lim > 1 ? d[1] : 0;
    q2 = lim > 2 ? d[2] : 0;
    q3 = lim > 3 ? d[3] : 0;
    ql = d[lim - 1];
  }
  if (n <= 12)
    debugPrintf("[ced437] NULL head #%llu vec=0x%llx data=0x%llx count=%llu cap2=0x%llx nz=%llu headq=0x%llx,0x%llx,0x%llx,0x%llx last=0x%llx -> dropped\n",
                (unsigned long long)n, (unsigned long long)vec,
                (unsigned long long)dat, (unsigned long long)cnt,
                (unsigned long long)v[3], (unsigned long long)nz,
                (unsigned long long)q0, (unsigned long long)q1,
                (unsigned long long)q2, (unsigned long long)q3,
                (unsigned long long)ql);
  if (d && cnt > 0) {
    for (uint64_t i = 1; i < cnt; i++) d[i - 1] = d[i];
    v[2] = cnt - 1;
  }
}
__attribute__((naked)) static void nx_tramp_ced437(void) {
  __asm__ volatile(
    "ldr x8, [x25]\n"                   /* displaced stock 0xcedbc4 */
    "cbz x8, 3f\n"                      /* data pointer NULL -> stop list */
    "ldr x20, [x8]\n"                   /* displaced stock 0xcedbc8 */
    "cbnz x20, 1f\n"
    "stp x0, x1, [sp, #-96]!\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "mov x0, x25\n"
    "adrp x16, nx_ced437_null\n"
    "add x16, x16, :lo12:nx_ced437_null\n"
    "blr x16\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "adrp x16, nx_ced437_epi\n"
    "ldr x16, [x16, :lo12:nx_ced437_epi]\n"
    "br x16\n"                          /* return 1: w19 is already 1 */
    "1:\n"
    "add x8, x20, #0x59\n"              /* displaced stock 0xcedbcc */
    "ldarb w8, [x8]\n"                  /* displaced stock 0xcedbd0 */
    "adrp x16, nx_ced437_cont\n"
    "ldr x16, [x16, :lo12:nx_ced437_cont]\n"
    "br x16\n"                          /* -> 0xcedbd4 (cbz w8, ...) */
    "3:\n"
    "mov w19, #0\n"                      /* empty/invalid vector -> return 0 */
    "adrp x16, nx_ced437_epi\n"
    "ldr x16, [x16, :lo12:nx_ced437_epi]\n"
    "br x16\n"
  );
}
#define NX_CED437_VA 0xcedbc4u
/* ---------------------------------------------------------------------------
 * Build #444: the #443 log shows the file-queue worker finding 47 entries in
 * its vector and ALL of them zero (nx_ced437_null nz=...). The worker is the
 * only reader; 0xceda24 (splitter) fills the two stack vectors right before
 * 0xcedb78 reads the head. Dump both vectors immediately after the splitter
 * returns so the next log separates "splitter never stored" (all zero right
 * after the fill) from "stored valid, zeroed before the worker read".
 * Patch at 0xcedba0 (bl 0xceda24): trampoline replays the splitter call, dumps
 * vecA (x22) and vecB (x20), then replays the three displaced words
 * (ldr x9,[x22,#16]; ldr x8,[x20,#16]; orr x9,x9,x8) and resumes at 0xcedbb0.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ced444_split;   /* -> libunity+0xceda24 */
volatile uint64_t nx_ced444_cont;    /* -> libunity+0xcedbb0 */
__attribute__((used)) static uint64_t nx_ced444_dumps;
__attribute__((used, noinline)) static void nx_ced444_dump(uint64_t va, uint64_t vb) {
  uint64_t n = ++nx_ced444_dumps;
  if (n > 16) return;
  uint64_t *a = (uint64_t *)(uintptr_t)va, *b = (uint64_t *)(uintptr_t)vb;
  if (!a || !b) return;
  uint64_t ac = a[2], ad = a[0], bc = b[2], bd = b[0];
  if (ac == 0 && bc == 0) { nx_ced444_dumps--; return; }
  uint64_t anz = 0, bnz = 0, a0 = 0, al = 0, b0 = 0, bl_ = 0;
  if (ad && ac > 0 && nx365_readable((uintptr_t)ad, (size_t)((ac > 256 ? 256 : ac) * 8u))) {
    uint64_t lim = ac > 256 ? 256 : ac;
    for (uint64_t i = 0; i < lim; i++) if (((uint64_t *)(uintptr_t)ad)[i]) anz++;
    a0 = ((uint64_t *)(uintptr_t)ad)[0];
    al = ((uint64_t *)(uintptr_t)ad)[lim - 1];
  }
  if (bd && bc > 0 && nx365_readable((uintptr_t)bd, (size_t)((bc > 256 ? 256 : bc) * 8u))) {
    uint64_t lim = bc > 256 ? 256 : bc;
    for (uint64_t i = 0; i < lim; i++) if (((uint64_t *)(uintptr_t)bd)[i]) bnz++;
    b0 = ((uint64_t *)(uintptr_t)bd)[0];
    bl_ = ((uint64_t *)(uintptr_t)bd)[lim - 1];
  }
  debugPrintf("[ced444] post-split #%llu A=%llu/0x%llx@0x%llx nz=%llu q0=0x%llx ql=0x%llx | B=%llu/0x%llx@0x%llx nz=%llu q0=0x%llx ql=0x%llx\n",
              (unsigned long long)n,
              (unsigned long long)ac, (unsigned long long)a[3], (unsigned long long)ad,
              (unsigned long long)anz, (unsigned long long)a0, (unsigned long long)al,
              (unsigned long long)bc, (unsigned long long)b[3], (unsigned long long)bd,
              (unsigned long long)bnz, (unsigned long long)b0, (unsigned long long)bl_);
}
__attribute__((naked)) static void nx_tramp_ced444(void) {
  __asm__ volatile(
    "stp x0, x1, [sp, #-112]!\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "adrp x16, nx_ced444_split\n"
    "ldr x16, [x16, :lo12:nx_ced444_split]\n"
    "blr x16\n"                      /* original bl 0xceda24 */
    "mov x0, x22\n"
    "mov x1, x20\n"
    "adrp x16, nx_ced444_dump\n"
    "add x16, x16, :lo12:nx_ced444_dump\n"
    "blr x16\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #112\n"
    "ldr x9, [x22, #16]\n"           /* displaced stock 0xcedba4 */
    "ldr x8, [x20, #16]\n"           /* displaced stock 0xcedba8 */
    "orr x9, x9, x8\n"               /* displaced stock 0xcedbac */
    "adrp x16, nx_ced444_cont\n"
    "ldr x16, [x16, :lo12:nx_ced444_cont]\n"
    "br x16\n"
  );
}
#define NX_CED444_VA 0xcedba0u
static void nx_ced444_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x97ffffa1u, 0xf9400ac9u, 0xf9400a88u, 0xaa080129u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_CED444_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[ced444] SKIP: splitter site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ced444_split = ub + 0xceda24u;
  nx_ced444_cont  = ub + 0xcedbb0u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_ced444,
    (uint32_t)((uintptr_t)nx_tramp_ced444 >> 32),
  };
  so_patch_code((void *)(ub + NX_CED444_VA), patch, sizeof patch);
  debugPrintf("[ced444] hooked queue splitter @ %p -> tramp %p cont %p\n",
              (void *)(ub + NX_CED444_VA), (void *)nx_tramp_ced444,
              (void *)nx_ced444_cont);
}
static void nx_ced437_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9400328u, 0xf9400114u, 0x91016688u, 0x08dffd08u };
  uint32_t cur[4];
  for (int i = 0; i < 4; i++)
    cur[i] = *(volatile uint32_t *)(ub + NX_CED437_VA + 4u * (uint32_t)i);
  if (memcmp(cur, exp, sizeof cur) != 0) {
    debugPrintf("[ced437] SKIP: file-queue head site mismatch (have 0x%08x 0x%08x 0x%08x 0x%08x)\n",
                cur[0], cur[1], cur[2], cur[3]);
    return;
  }
  nx_ced437_cont = ub + 0xcedbd4u;
  nx_ced437_epi  = ub + 0xcee014u;
  uint32_t patch[4] = {
    0x58000050u,  /* ldr x16, [pc, #8] */
    0xd61f0200u,  /* br x16 */
    (uint32_t)(uintptr_t)nx_tramp_ced437,
    (uint32_t)((uintptr_t)nx_tramp_ced437 >> 32),
  };
  so_patch_code((void *)(ub + NX_CED437_VA), patch, sizeof patch);
  debugPrintf("[ced437] hooked file-queue head @ %p -> tramp %p cont %p epi %p\n",
              (void *)(ub + NX_CED437_VA), (void *)nx_tramp_ced437,
              (void *)nx_ced437_cont, (void *)nx_ced437_epi);
}

/* ---------------------------------------------------------------------------
 * Build #451: the #450 log shows the file-queue splitter vector losing its
 * first 32 pointers on a grow: split #3 A=16/0x20, then split #4
 * A=47/0x80@0x5108013320 with nz=15, q0=0 (entries 0..31 zero, 32..46 valid).
 * That is the same lost-copy-on-move family #445/#447 fixed for the resource
 * map: libunity+0xcef2d8 is the 8-byte-element vector grow; its bit0=0 path
 * calls the Unity allocator realloc at 0x122c048 and assumes old content is
 * preserved, but on this port a move inside one block returns a buffer whose
 * old bytes are gone. Snapshot count*8 bytes before the grow (hook
 * 0xcef2d8) and restore them over the new buffer when the base moved
 * (hook 0xcef370, reached by BOTH grow paths: 0xcef320 branches there and
 * 0xcef36c falls through). */
volatile uint64_t nx_fq451_cont1;   /* -> ub+0xcef2e8 */
volatile uint64_t nx_fq451_cont2;   /* unused (#452: trampoline now returns directly) */
#define NX_FQ451_SLOTS 4
#define NX_FQ451_BYTES 8192u
static uint64_t nx_fq451_used[NX_FQ451_SLOTS];
static uint64_t nx_fq451_vec[NX_FQ451_SLOTS];
static uint64_t nx_fq451_old[NX_FQ451_SLOTS];
static uint64_t nx_fq451_cnt[NX_FQ451_SLOTS];
static uint64_t nx_fq451_bytes[NX_FQ451_SLOTS];
static uint8_t nx_fq451_snap[NX_FQ451_SLOTS][NX_FQ451_BYTES];
static volatile int nx_fq451_lk;
static void nx_fq451_lock(void) {
  while (__atomic_exchange_n(&nx_fq451_lk, 1, __ATOMIC_ACQUIRE))
    while (__atomic_load_n(&nx_fq451_lk, __ATOMIC_RELAXED)) { }
}
static void nx_fq451_unlock(void) { __atomic_store_n(&nx_fq451_lk, 0, __ATOMIC_RELEASE); }
__attribute__((used, noinline)) static void nx_fq451_pre(uint64_t vec, uint64_t newcap) {
  static unsigned logged;
  if (!vec || !nx365_readable(vec, 32)) return;
  uint64_t base = *(volatile uint64_t *)(uintptr_t)vec;
  uint64_t cnt  = *(volatile uint64_t *)(uintptr_t)(vec + 16);
  uint64_t raw  = *(volatile uint64_t *)(uintptr_t)(vec + 24);
  if (!base || cnt == 0 || cnt > NX_FQ451_BYTES / 8u) return;
  uint64_t bytes = cnt * 8u;
  if (!nx365_readable(base, (size_t)bytes)) return;
  nx_fq451_lock();
  int slot = -1;
  for (int i = 0; i < NX_FQ451_SLOTS; i++) if (!nx_fq451_used[i]) { slot = i; break; }
  if (slot < 0) { nx_fq451_unlock(); return; }
  const volatile uint8_t *s = (const volatile uint8_t *)(uintptr_t)base;
  for (uint64_t i = 0; i < bytes; i++) nx_fq451_snap[slot][i] = s[i];
  nx_fq451_used[slot] = 1;
  nx_fq451_vec[slot] = vec;
  nx_fq451_old[slot] = base;
  nx_fq451_cnt[slot] = cnt;
  nx_fq451_bytes[slot] = bytes;
  nx_fq451_unlock();
  if (logged < 12) {
    logged++;
    debugPrintf("[fq451] pre grow #%u vec=0x%llx base=0x%llx cnt=%llu capraw=0x%llx newcap=%llu bytes=%llu\n",
                logged, (unsigned long long)vec, (unsigned long long)base,
                (unsigned long long)cnt, (unsigned long long)raw,
                (unsigned long long)newcap, (unsigned long long)bytes);
  }
}
__attribute__((used, noinline)) static void nx_fq451_post(uint64_t vec, uint64_t newbase) {
  static unsigned restored, logged;
  if (!vec || !nx365_readable(vec, 32)) return;
  uint64_t cnt = *(volatile uint64_t *)(uintptr_t)(vec + 16);
  nx_fq451_lock();
  int slot = -1;
  for (int i = 0; i < NX_FQ451_SLOTS; i++)
    if (nx_fq451_used[i] && nx_fq451_vec[i] == vec) { slot = i; break; }
  if (slot < 0) {
    nx_fq451_unlock();
    if (logged < 8) {
      logged++;
      debugPrintf("[fq451] post grow #%u vec=0x%llx new=0x%llx cnt=%llu no-slot\n",
                  logged, (unsigned long long)vec, (unsigned long long)newbase,
                  (unsigned long long)cnt);
    }
    return;
  }
  uint64_t old = nx_fq451_old[slot], bytes = nx_fq451_bytes[slot];
  int did = 0; uint64_t diff = bytes;
  if (old && newbase && old != newbase && bytes > 0 &&
      nx365_readable(newbase, (size_t)bytes)) {
    volatile uint8_t *d = (volatile uint8_t *)(uintptr_t)newbase;
    for (uint64_t i = 0; i < bytes; i++)
      if (nx_fq451_snap[slot][i] != d[i]) { diff = i; break; }
    if (diff < bytes) {
      for (uint64_t i = 0; i < bytes; i++) d[i] = nx_fq451_snap[slot][i];
      did = 1;
    }
  }
  nx_fq451_used[slot] = 0;
  nx_fq451_unlock();
  if (did) {
    restored++;
    if (restored <= 12)
      debugPrintf("[fq451] restored moved grow #%u vec=0x%llx old=0x%llx new=0x%llx cnt=%llu bytes=%llu firstdiff=%llu\n",
                  restored, (unsigned long long)vec, (unsigned long long)old,
                  (unsigned long long)newbase, (unsigned long long)cnt,
                  (unsigned long long)bytes, (unsigned long long)diff);
  } else if (logged < 12) {
    logged++;
    debugPrintf("[fq451] post grow #%u vec=0x%llx old=0x%llx new=0x%llx cnt=%llu bytes=%llu same-or-ok\n",
                logged, (unsigned long long)vec, (unsigned long long)old,
                (unsigned long long)newbase, (unsigned long long)cnt,
                (unsigned long long)bytes);
  }
}
__attribute__((naked)) static void nx_tramp_fq451_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "bl nx_fq451_pre\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "stp x30, x21, [sp, #-32]!\n"      /* displaced stock 0xcef2d8 */
    "stp x20, x19, [sp, #16]\n"        /* displaced stock 0xcef2dc */
    "ldrb w8, [x0, #24]\n"             /* displaced stock 0xcef2e0 */
    "mov x19, x0\n"                     /* displaced stock 0xcef2e4 */
    "adrp x16, nx_fq451_cont1\n"
    "ldr x16, [x16, :lo12:nx_fq451_cont1]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_fq451_post(void) {
  __asm__ volatile(
    "sub sp, sp, #32\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "mov x0, x19\n"
    "mov x1, x21\n"
    "bl nx_fq451_post\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n"
    "str x21, [x19]\n"                  /* displaced stock 0xcef370 */
    "ldp x20, x19, [sp, #16]\n"        /* displaced stock 0xcef374 */
    "ldp x30, x21, [sp], #32\n"        /* displaced stock 0xcef378 */
    "ret\n"                             /* stock 0xcef37c was overwritten by the hook; return here (#452) */
  );
}
#define NX_FQ451_PRE_VA  0xcef2d8u
#define NX_FQ451_POST_VA 0xcef370u
static void nx_fq451_install(uintptr_t ub) {
  static const uint32_t exp_pre[4]  = { 0xa9be57feu, 0xa9014ff4u, 0x39406008u, 0xaa0003f3u };
  static const uint32_t exp_post[4] = { 0xf9000275u, 0xa9414ff4u, 0xa8c257feu, 0xd65f03c0u };
  nx_fq451_cont1 = ub + 0xcef2e8u;
  nx_fq451_cont2 = 0;
  nx_rmw442_install_one(ub, NX_FQ451_PRE_VA, exp_pre, (void *)nx_tramp_fq451_pre, "fq451-pre");
  nx_rmw442_install_one(ub, NX_FQ451_POST_VA, exp_post, (void *)nx_tramp_fq451_post, "fq451-post");
}

/* ---------------------------------------------------------------------------
 * Build #474: same lost-copy-on-move family, now proven on the archive-name
 * vector. #473 log: the 40-byte String vector at pm+520 (grow 0x594be4) moved
 * 0x5918d82650 -> 0x5918d828c0 on its capfield 8 -> 16 grow via the Unity
 * realloc 0x122c048; after that the 3 long-name entries (fid 1/2/3 = 
 * "globalgamemanagers.assets", "Library/unity default resources",
 * "Resources/unity_builtin_extra") were all zero at lookup ([lay470] #2..#7
 * str=""), so every path fell back to the Data dir (fe463 w19=6), giving 358
 * "serialization layout" + 732 "referenced script (Unknown)" + 366 handlers
 * that never reach il2cpp ([api473] saw only UnityEngine classes). #471 (good
 * run) grew the same vector with the same move but kept the data, so it is
 * the same intermittent realloc-move loss #451 fixed for 0xcef2d8: snapshot
 * count*elem bytes before the grow and restore them over the new buffer when
 * it moved. Two instances are hooked (same 4-instruction grow template):
 *   0x594be4/0x594c80  40-byte String vector (archive names, tab pm+520)
 *   0x593de4/0x593e74   8-byte vector (map slots / pointer arrays)
 * ------------------------------------------------------------------------- */
#define NX_R474_SLOTS 4
#define NX_R474_BYTES 8192u
static uint64_t nx_r474_used[NX_R474_SLOTS];
static uint64_t nx_r474_vec[NX_R474_SLOTS];
static uint64_t nx_r474_old[NX_R474_SLOTS];
static uint64_t nx_r474_bytes[NX_R474_SLOTS];
static uint32_t nx_r474_elem[NX_R474_SLOTS];
static uint8_t nx_r474_snap[NX_R474_SLOTS][NX_R474_BYTES];
static volatile int nx_r474_lk;
static void nx_r474_lock(void) {
  while (__atomic_exchange_n(&nx_r474_lk, 1, __ATOMIC_ACQUIRE))
    while (__atomic_load_n(&nx_r474_lk, __ATOMIC_RELAXED)) { }
}
static void nx_r474_unlock(void) { __atomic_store_n(&nx_r474_lk, 0, __ATOMIC_RELEASE); }
__attribute__((used, noinline)) static void nx_r474_pre(uint64_t vec, uint64_t elem) {
  static unsigned logged, skipped, skipped2;
  if (!vec || !nx365_readable(vec, 32)) {
    if (skipped2++ < 4) debugPrintf("[r474] pre skip unreadable vec=%p elem=%u\n", (void *)(uintptr_t)vec, (unsigned)elem);
    return;
  }
  uint64_t base = *(volatile uint64_t *)(uintptr_t)vec;
  uint64_t cnt  = *(volatile uint64_t *)(uintptr_t)(vec + 16);
  if (!base || cnt == 0 || elem == 0 || cnt > NX_R474_BYTES / elem) {
    if (skipped2++ < 4) debugPrintf("[r474] pre skip vec=%p elem=%u base=%p cnt=%llu capfield=%llu\n",
        (void *)(uintptr_t)vec, (unsigned)elem, (void *)(uintptr_t)base,
        (unsigned long long)cnt, (unsigned long long)*(volatile uint64_t *)(uintptr_t)(vec + 24));
    return;
  }
  uint64_t bytes = cnt * elem;
  if (!nx365_readable(base, (size_t)bytes)) {
    if (skipped2++ < 4) debugPrintf("[r474] pre skip unreadable base vec=%p elem=%u base=%p cnt=%llu\n",
        (void *)(uintptr_t)vec, (unsigned)elem, (void *)(uintptr_t)base, (unsigned long long)cnt);
    return;
  }
  nx_r474_lock();
  int slot = -1;
  for (int i = 0; i < NX_R474_SLOTS; i++) if (!nx_r474_used[i]) { slot = i; break; }
  if (slot < 0) { nx_r474_unlock(); if (skipped++ < 4) debugPrintf("[r474] pre grow vec=%p elem=%u cnt=%llu NO SLOT\n", (void *)(uintptr_t)vec, (unsigned)elem, (unsigned long long)cnt); return; }
  const volatile uint8_t *s = (const volatile uint8_t *)(uintptr_t)base;
  for (uint64_t i = 0; i < bytes; i++) nx_r474_snap[slot][i] = s[i];
  nx_r474_used[slot] = 1;
  nx_r474_vec[slot] = vec;
  nx_r474_old[slot] = base;
  nx_r474_bytes[slot] = bytes;
  nx_r474_elem[slot] = (uint32_t)elem;
  nx_r474_unlock();
  if (logged < 8) {
    logged++;
    debugPrintf("[r474] pre grow #%u vec=%p elem=%u base=%p cnt=%llu bytes=%llu\n",
                logged, (void *)(uintptr_t)vec, (unsigned)elem,
                (void *)(uintptr_t)base, (unsigned long long)cnt,
                (unsigned long long)bytes);
  }
}
__attribute__((used, noinline)) static void nx_r474_post(uint64_t vec, uint64_t newbase) {
  static unsigned restored, logged;
  if (!vec) return;
  nx_r474_lock();
  int slot = -1;
  for (int i = 0; i < NX_R474_SLOTS; i++)
    if (nx_r474_used[i] && nx_r474_vec[i] == vec) { slot = i; break; }
  if (slot < 0) {
    nx_r474_unlock();
    if (logged < 6) { logged++; debugPrintf("[r474] post grow vec=%p new=%p no-slot\n", (void *)(uintptr_t)vec, (void *)(uintptr_t)newbase); }
    return;
  }
  uint64_t old = nx_r474_old[slot], bytes = nx_r474_bytes[slot];
  uint32_t elem = nx_r474_elem[slot];
  int did = 0; uint64_t diff = bytes;
  if (old && newbase && old != newbase && bytes > 0 &&
      nx365_readable(newbase, (size_t)bytes)) {
    volatile uint8_t *d = (volatile uint8_t *)(uintptr_t)newbase;
    for (uint64_t i = 0; i < bytes; i++)
      if (nx_r474_snap[slot][i] != d[i]) { diff = i; break; }
    if (diff < bytes) {
      for (uint64_t i = 0; i < bytes; i++) d[i] = nx_r474_snap[slot][i];
      did = 1;
    }
  }
  nx_r474_used[slot] = 0;
  nx_r474_unlock();
  if (did) {
    restored++;
    if (restored <= 12)
      debugPrintf("[r474] restored moved grow #%u vec=%p elem=%u old=%p new=%p bytes=%llu firstdiff=%llu\n",
                  restored, (void *)(uintptr_t)vec, (unsigned)elem,
                  (void *)(uintptr_t)old, (void *)(uintptr_t)newbase,
                  (unsigned long long)bytes, (unsigned long long)diff);
  } else if (logged < 10) {
    logged++;
    debugPrintf("[r474] post grow vec=%p elem=%u old=%p new=%p bytes=%llu same-or-ok\n",
                (void *)(uintptr_t)vec, (unsigned)elem,
                (void *)(uintptr_t)old, (void *)(uintptr_t)newbase,
                (unsigned long long)bytes);
  }
}
__attribute__((naked)) static void nx_tramp_r474_pre40(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "mov w1, #40\n"
    "bl nx_r474_pre\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "stp x30, x21, [sp, #-32]!\n"
    "stp x20, x19, [sp, #16]\n"
    "ldrb w8, [x0, #24]\n"
    "mov x19, x0\n"
    "adrp x16, nx_r474_cont40_pre\n"
    "ldr x16, [x16, :lo12:nx_r474_cont40_pre]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_r474_post40(void) {
  __asm__ volatile(
    "sub sp, sp, #32\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "mov x0, x19\n"
    "mov x1, x21\n"
    "bl nx_r474_post\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n"
    "str x21, [x19]\n"                  /* displaced 0x594c88 */
    "ldp x20, x19, [sp, #16]\n"        /* displaced 0x594c8c */
    "ldp x30, x21, [sp], #32\n"        /* displaced 0x594c90 */
    "ret\n"                             /* displaced 0x594c94 */
  );
}
__attribute__((naked)) static void nx_tramp_r474_pre8(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "mov w1, #8\n"
    "bl nx_r474_pre\n"
    "ldr x30, [sp, #80]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "stp x30, x21, [sp, #-32]!\n"
    "stp x20, x19, [sp, #16]\n"
    "ldrb w8, [x0, #24]\n"
    "mov x19, x0\n"
    "adrp x16, nx_r474_cont8_pre\n"
    "ldr x16, [x16, :lo12:nx_r474_cont8_pre]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_r474_post8(void) {
  __asm__ volatile(
    "sub sp, sp, #32\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "mov x0, x19\n"
    "mov x1, x21\n"
    "bl nx_r474_post\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n"
    "str x21, [x19]\n"                  /* displaced 0x593e7c */
    "ldp x20, x19, [sp, #16]\n"        /* displaced 0x593e80 */
    "ldp x30, x21, [sp], #32\n"        /* displaced 0x593e84 */
    "ret\n"                             /* displaced 0x593e88 */
  );
}
volatile uint64_t nx_r474_cont40_pre, nx_r474_cont8_pre;
static void nx_r474_install(uintptr_t ub) {
  static const uint32_t exp_pre[4]  = { 0xa9be57feu, 0xa9014ff4u, 0x39406008u, 0xaa0003f3u };
  static const uint32_t exp_post[4] = { 0xf9000275u, 0xa9414ff4u, 0xa8c257feu, 0xd65f03c0u };
  nx_r474_cont40_pre  = ub + 0x594bf4u;
  nx_r474_cont8_pre   = ub + 0x593df4u;
  /* #475: the post hook must sit on the join of both grow paths. The realloc
   * path jumps straight to 0x594c88 / 0x593e7c (b), skipping 0x594c80 /
   * 0x593e74; #474 patched 0x594c80/0x593e74 and put the veneer literal on
   * 0x594c88/0x593e7c, so the realloc path executed data (crash #474).
   * Displace the 4-word epilogue ending in ret instead. */
  nx_rmw442_install_one(ub, 0x594be4u, exp_pre, (void *)nx_tramp_r474_pre40, "r474-pre40");
  nx_rmw442_install_one(ub, 0x594c88u, exp_post, (void *)nx_tramp_r474_post40, "r474-post40");
  nx_rmw442_install_one(ub, 0x593de4u, exp_pre, (void *)nx_tramp_r474_pre8, "r474-pre8");
  nx_rmw442_install_one(ub, 0x593e7cu, exp_post, (void *)nx_tramp_r474_post8, "r474-post8");
}

/* ---------------------------------------------------------------------------
 * Build #453: string length read from a desynced asset stream (0x8054bc).
 *
 * runs/b452log (xdraw.log):
 *   [xd] desc=0x101 pc=sdmc:/switch/aota/libunity.so+0x5a3ebc far=0x656d6167
 *   [xd] ins+0 3833691f strb wzr, [x8, x19]
 *   [xd] x19 00000000656d6167  ("game")
 * Faulting thread tid 1427 = Loading.PreloadManager, stack ... 0xf3bbe4 ->
 * 0x8054c8 -> 0x5a3e54. 0x805478 is the stream string reader: it reads a
 * 4-byte length from [stream+56] and calls string resize 0x5a3e54(len). The
 * asset stream is already past its end here (cur = 0x29d8172890 >
 * end = 0x29d8140010, after the same layout-mismatch / "Position out of
 * bounds!" damage named in #427), so the 4 bytes are ASCII text and the
 * resize writes a NUL at [old_data + len] -> fault. Same rule as #427/#401:
 * a length that is negative, > 64 MB, or larger than the remaining stream
 * leaves the string empty and returns through the stock len==0 path instead
 * of faulting. Ordinary lengths replay the four displaced words (the `bl`
 * via blr) and continue at 0x8054cc.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_str453_resize;  /* -> libunity+0x5a3e54 */
__attribute__((used)) static uint64_t nx_str453_hits;
/* #455: [stream+56] is the buffered reader's cur pointer and [stream+72] is
 * only the END OF THE CURRENT BUFFER WINDOW, not the end of the file; the
 * copy (0xf9cc3c -> 0xe4aa48) refills the window when a read crosses it.
 * #454 log line 3434: len=0xa cur=0x361c025938 limit=0x361c025940 (8 bytes
 * left) was a normal string crossing the window edge, but the old
 * len > (limit-cur) test rejected it.  That skipped the copy, left cur
 * unadvanced, and the next reads took string bytes as lengths ("Jony",
 * "Axis", "14".."26") -> "file is corrupted! [Position out of bounds!]"
 * -> crash at 0xe60348.  #455 drops the window check and only rejects a
 * negative length or one above 64 MB. */
__attribute__((used, noinline)) static int nx_str453_bad(uint64_t obj, uint64_t stream,
                                                        int64_t len, uint32_t site) {
  uint64_t cur = 0, end = 0;
  if (stream && nx365_readable(stream + 56, 8))
    cur = *(volatile uint64_t *)(uintptr_t)(stream + 56);
  if (stream && nx365_readable(stream + 72, 8))
    end = *(volatile uint64_t *)(uintptr_t)(stream + 72);
  uint64_t avail = (cur < end) ? (end - cur) : 0;
  int bad = (len < 0) || ((uint64_t)len > 0x04000000ull);
  if (!bad) return 0;
  uint64_t n = ++nx_str453_hits;
  if (n <= 16 || (n & 255u) == 0)
    debugPrintf("[str453] implausible string site=%u len=0x%llx cur=0x%llx limit=0x%llx win=0x%llx stream=0x%llx obj=0x%llx -> empty\n",
                (unsigned)site, (unsigned long long)len, (unsigned long long)cur,
                (unsigned long long)end, (unsigned long long)avail,
                (unsigned long long)stream, (unsigned long long)obj);
  return 1;
}
/* #454: the same stream string reader exists at four spots in libunity
 * (0x740b84, 0x805478, 0x89a3dc, 0xa5dc1c), all with the same body:
 * sxtw x1,w8; mov x0,x20; bl 0x5a3e54; ldr w8,[sp,#12]; cbz w8. #453 covered
 * only 0x8054bc; the #453 log then faulted in the copy at 0x740bd0 with the
 * same garbage length 0x3f800000. Guard all four.
 */
#define NX_STR453_TRAMP(name, contvar, site)                                  \
  volatile uint64_t contvar;                                                  \
  __attribute__((naked)) static void name(void) {                             \
    __asm__ volatile(                                                         \
      "sub sp, sp, #80\n"                                                    \
      "stp x0, x1, [sp, #0]\n"                                                \
      "stp x2, x3, [sp, #16]\n"                                               \
      "stp x4, x5, [sp, #32]\n"                                               \
      "stp x6, x7, [sp, #48]\n"                                               \
      "stp x8, x30, [sp, #64]\n"                                              \
      "mov x0, x20\n"                                                         \
      "mov x1, x19\n"                                                         \
      "sxtw x2, w8\n"                                                         \
      "mov w3, #" #site "\n"                                                 \
      "bl nx_str453_bad\n"                                                    \
      "mov w9, w0\n"                                                          \
      "ldp x8, x30, [sp, #64]\n"                                              \
      "ldp x6, x7, [sp, #48]\n"                                               \
      "ldp x4, x5, [sp, #32]\n"                                               \
      "ldp x2, x3, [sp, #16]\n"                                               \
      "ldp x0, x1, [sp], #80\n"                                               \
      "cbnz w9, 1f\n"                                                         \
      "sxtw x1, w8\n"                                                         \
      "mov x0, x20\n"                                                         \
      "adrp x16, nx_str453_resize\n"                                          \
      "ldr x16, [x16, :lo12:nx_str453_resize]\n"                              \
      "blr x16\n"                                                             \
      "ldr w8, [sp, #12]\n"                                                   \
      "adrp x16, " #contvar "\n"                                             \
      "ldr x16, [x16, :lo12:" #contvar "]\n"                                 \
      "br x16\n"                                                              \
      "1:\n"                                                                  \
      "mov w8, wzr\n"                                                         \
      "mov x0, x20\n"                                                         \
      "adrp x16, " #contvar "\n"                                             \
      "ldr x16, [x16, :lo12:" #contvar "]\n"                                 \
      "br x16\n"                                                              \
    );                                                                        \
  }
NX_STR453_TRAMP(nx_tramp_str453_740, nx_str453_cont_740, 1)
NX_STR453_TRAMP(nx_tramp_str453_805, nx_str453_cont_805, 2)
NX_STR453_TRAMP(nx_tramp_str453_89a, nx_str453_cont_89a, 3)
NX_STR453_TRAMP(nx_tramp_str453_a5d, nx_str453_cont_a5d, 4)

/* Build #477: garbage array count from a desynced stream.
 * runs/b476log: crash at libil2cpp+0x2c3e15c (str x20,[x21,#24], x21=0)
 * inside il2cpp_array_new_specific (0x2c3e068) with length x20=0x79616c50
 * ("Play" ASCII), called from libunity 0x10d5b58 <- 0x73c4f8 <- 0xf3fc8c.
 * 0xf3fc8c reads a 4-byte count at the stream cursor [x0+56] and calls
 * 0x73c4f8(dest,count) to allocate the array. 0x79616c50 is the first 4
 * bytes of a text string in the stream, so the read is desynced. Hook
 * 0xf3fcd8 (mov x0,x20; bl 0x73c4f8; ldr x8,[x20]; stp xzr,xzr,[sp,#160]):
 * log the stream/cursor/bytes for implausible counts, clamp them to 0, and
 * log the first calls plus dump the stream struct to identify the object. */
volatile uint64_t nx_st477_fn;    /* -> libunity+0x73c4f8 */
volatile uint64_t nx_st477_cont;  /* -> libunity+0xf3fce8 */
__attribute__((used)) static uint64_t nx_st477_hits;
__attribute__((used)) static uint64_t nx_st477_calls;
__attribute__((used, noinline)) static uint32_t nx_st477_hook(uint64_t stream,
                                                             uint64_t dest,
                                                             uint32_t count) {
  uint64_t cur = 0, lim = 0;
  uint64_t n = ++nx_st477_calls;
  if (stream && nx365_readable(stream + 56, 8))
    cur = *(volatile uint64_t *)(uintptr_t)(stream + 56);
  if (stream && nx365_readable(stream + 72, 8))
    lim = *(volatile uint64_t *)(uintptr_t)(stream + 72);
  int bad = (count > 0x00200000u);
  if (!bad) {
    if (n <= 16u)
      debugPrintf("[st477] c#%llu count=%u stream=%p dest=%p cur=%p lim=%p\n",
                  (unsigned long long)n, count, (void *)(uintptr_t)stream,
                  (void *)(uintptr_t)dest, (void *)(uintptr_t)cur,
                  (void *)(uintptr_t)lim);
    return count;
  }
  uint64_t h = ++nx_st477_hits;
  if (h > 8u) return 0;
  debugPrintf("[st477] BAD#%llu c#%llu count=0x%x dest=%p stream=%p cur=%p lim=%p\n",
              (unsigned long long)h, (unsigned long long)n, count,
              (void *)(uintptr_t)dest, (void *)(uintptr_t)stream,
              (void *)(uintptr_t)cur, (void *)(uintptr_t)lim);
  if (stream && nx365_readable(stream, 128)) {
    volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)stream;
    debugPrintf("[st477] S+00 %llx %llx %llx %llx\n",
                (unsigned long long)q[0], (unsigned long long)q[1],
                (unsigned long long)q[2], (unsigned long long)q[3]);
    debugPrintf("[st477] S+20 %llx %llx %llx %llx\n",
                (unsigned long long)q[4], (unsigned long long)q[5],
                (unsigned long long)q[6], (unsigned long long)q[7]);
    debugPrintf("[st477] S+40 %llx %llx %llx %llx\n",
                (unsigned long long)q[8], (unsigned long long)q[9],
                (unsigned long long)q[10], (unsigned long long)q[11]);
    debugPrintf("[st477] S+60 %llx %llx %llx %llx\n",
                (unsigned long long)q[12], (unsigned long long)q[13],
                (unsigned long long)q[14], (unsigned long long)q[15]);
  }
  if (cur >= 4 && nx365_readable(cur - 4, 64)) {
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)(cur - 4);
    debugPrintf("[st477] B %08x %08x %08x %08x %08x %08x %08x %08x\n",
                p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
    debugPrintf("[st477] B %08x %08x %08x %08x %08x %08x %08x %08x\n",
                p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
  }
  if (dest && nx365_readable(dest, 32)) {
    volatile uint64_t *d = (volatile uint64_t *)(uintptr_t)dest;
    debugPrintf("[st477] D %llx %llx %llx %llx\n",
                (unsigned long long)d[0], (unsigned long long)d[1],
                (unsigned long long)d[2], (unsigned long long)d[3]);
  }
  return 0;
}
__attribute__((naked)) static void nx_tramp_st477(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "mov w2, w1\n"
    "mov x0, x19\n"
    "mov x1, x20\n"
    "bl nx_st477_hook\n"
    "mov w9, w0\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "mov w1, w9\n"
    "mov x0, x20\n"
    "adrp x16, nx_st477_fn\n"
    "ldr x16, [x16, :lo12:nx_st477_fn]\n"
    "blr x16\n"
    "ldr x8, [x20]\n"
    "stp xzr, xzr, [sp, #160]\n"
    "adrp x16, nx_st477_cont\n"
    "ldr x16, [x16, :lo12:nx_st477_cont]\n"
    "br x16\n"
  );
}
static void nx_st477_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xaa1403e0u, 0x97dff207u, 0xf9400288u, 0xa90a7fffu };
  nx_st477_fn = ub + 0x73c4f8u;
  nx_st477_cont = ub + 0xf3fce8u;
  nx_rmw442_install_one(ub, 0xf3fcd8u, exp, (void *)nx_tramp_st477, "st477");
}

/* Build #478: object data read comes back short, so the stream desyncs.
 * #477 log: libunity 0xf91b0c builds a FileReadStream at sp+0x38 for the
 * object (0xe4a6ec(reader, fileobj, off, size)), calls the virtual read at
 * 0xf91b2c, then compares real bytes (0xe4a898(reader)-off) with the
 * ObjectInfo size at 0xf91b44; on mismatch 0xf91b64 logs "Read X bytes but
 * expected Y" (X = bytes actually read).  First hit: ControllerDataFiles
 * off=0x1730630 size=2364 got=56, then every HardwareJoystickMap object
 * gets a short read, the stream desyncs ("gamepad/y", -1.0f, "eel" array
 * counts) and sharedassets0.assets is declared corrupted.  Log the reader
 * state before/after the read to see the block size / available bytes. */
volatile uint64_t nx_rd478_cont_a;
volatile uint64_t nx_rd478_cont_b;
extern volatile unsigned nx495_build_seq;
extern volatile int nx495_build_tid;
extern int gettid_fake(void);
__attribute__((used)) static unsigned nx_rd478_pre_n;
__attribute__((used)) static unsigned nx_rd478_post_n;
__attribute__((used)) static unsigned nx_rd478_bad_n;
volatile uint64_t nx_rd498_file;
__attribute__((used, noinline)) static void nx_rd478_pre(uint64_t file, uint64_t obj,
    uint64_t fileobj, uint64_t off, uint64_t osp, uint64_t ctx) {
  uint64_t size = 0;
  uint32_t tidx = 0;
  uint64_t off_early = 0;
  if (obj && nx365_readable(obj + 8, 16)) {
    off_early = *(volatile uint64_t *)(uintptr_t)(obj + 8);
    size = *(volatile uint32_t *)(uintptr_t)(obj + 16);
    tidx = *(volatile uint32_t *)(uintptr_t)(obj + 20);
  }
  /* #497: #496 read Bloom/Limitless/... (globalgamemanagers.assets, tidx 6..)
   * while their type entry still pointed at the base MonoBehaviour fallback
   * descriptor (libunity+0x16ef240) -> 52 of 164 bytes read, same desync as
   * #484-#492.  The #495 wait only fired when the builder had bumped since
   * the previous read, which back-to-back reads never see.  Now the read
   * checks the type entry's descriptor first and waits until it leaves the
   * fallback (bounded 1500 ms, once per file+tidx), and the #495 wait reacts
   * to any builder progress since the last wait (bounded total 8 s). */
  /* #498: since #497 we know the type entry e0 for tidx 6..19 stays the
   * fallback descriptor (libunity+0x16ef240) for the whole 1500 ms wait
   * (14/14 in #497), yet the reads after the wait came back complete (0
   * SHORT / 0 layout errors vs 24 / 59 in #496).  So the wait itself helped
   * but e0 never changes; log e0/e6/e7 before and after a shortened wait
   * (500 ms) once per file+tidx, and dump the type entry state for the
   * first 4 reads of every tidx to see when (if ever) it changes. */
  nx_rd498_file = file;
  uint64_t types = 0, e0 = 0, e6 = 0, e7 = 0;
  volatile uint64_t *te = 0;
  if (file && nx365_readable(file, 8))
    types = *(volatile uint64_t *)(uintptr_t)file;
  if (types && tidx < 65536u &&
      nx365_readable(types + (uint64_t)tidx * 0xe8u + 0x40, 8)) {
    te = (volatile uint64_t *)(uintptr_t)(types + (uint64_t)tidx * 0xe8u);
    e0 = te[0]; e6 = te[6]; e7 = te[7];
  }
  nx_rd498_prog++;
  {
    static unsigned pt498[64];
    if (tidx < 64u && pt498[tidx] < 4u) {
      pt498[tidx]++;
      debugPrintf("[rd498] pre tidx=%u off=0x%llx size=%llu e0=%llx e6=%llx e7=%llx tid=%d\n",
                  tidx, (unsigned long long)off_early,
                  (unsigned long long)size, (unsigned long long)e0,
                  (unsigned long long)e6, (unsigned long long)e7,
                  gettid_fake());
      extern void nx_api505_dump(const char *);
      nx_api505_dump("pre");
    }
  }
  {
    uintptr_t fb = (uintptr_t)unity_mod.load_virtbase + 0x16ef240u;
    if (e0 && e0 == (uint64_t)fb) {
      { extern void nx_api505_arm(void); nx_api505_arm(); }
      /* #504: dump the whole type entry once per tidx before the read; in a
       * good run this must be compared with the #503 TE2 dump of a bad read. */
      static uint64_t tep_seen;
      if (tidx < 64u && !(tep_seen & (1ull << tidx)) && te) {
        tep_seen |= (1ull << tidx);
        debugPrintf("[rd504] TEP tidx=%u q0..q14 %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                    tidx, (unsigned long long)te[0], (unsigned long long)te[1],
                    (unsigned long long)te[2], (unsigned long long)te[3],
                    (unsigned long long)te[4], (unsigned long long)te[5],
                    (unsigned long long)te[6], (unsigned long long)te[7],
                    (unsigned long long)te[8], (unsigned long long)te[9],
                    (unsigned long long)te[10], (unsigned long long)te[11],
                    (unsigned long long)te[12], (unsigned long long)te[13],
                    (unsigned long long)te[14]);
        debugPrintf("[rd504] TEP tidx=%u q15..q28 %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                    tidx, (unsigned long long)te[15], (unsigned long long)te[16],
                    (unsigned long long)te[17], (unsigned long long)te[18],
                    (unsigned long long)te[19], (unsigned long long)te[20],
                    (unsigned long long)te[21], (unsigned long long)te[22],
                    (unsigned long long)te[23], (unsigned long long)te[24],
                    (unsigned long long)te[25], (unsigned long long)te[26],
                    (unsigned long long)te[27], (unsigned long long)te[28]);
      }
      /* #499: #498 (500 ms wait) brought the short reads / layout warnings
       * back (24 SHORT, 316 layout; every read whose e0 was the fallback
       * descriptor came back short), while #497's 1500 ms waits had 0 SHORT
       * and 0 layout warnings for the 14 types it reached before the freeze
       * detector killed it.  So the wait length itself is the lever: back to
       * 1500 ms, and grow the wait table (64 -> 256) because #498 filled all
       * 64 slots before frame 1's PreloadManager reads (tidx 44..53 then had
       * no wait at all and went short).
       * #502 (log #501): frame 0's waits (main thread) were complete and frame-1 reads
       * tidx 21..22 fine, then PreloadManager tid=2390 read tidx=23
       * (ControllerDataFiles off=0x1730630 size=2364) got=56 and tidx=24
       * (size=5284) got=980 -- the old short-read pair.  The wait key was
       * only (file,tidx), so the frame-1 PreloadManager reads inherited the
       * frame-0 main-thread waits and skipped the 1500 ms wait.  #498 also
       * saw PreloadManager reads with no wait go short.  Key the wait by
       * (file,tidx,reading thread) so every thread waits once per fallback
       * type before its first read. */
      static struct { uint64_t file; uint32_t tidx; int tid; } wseen[512];
      static unsigned wn;
      int mytid = gettid_fake();
      int seen = 0;
      for (unsigned i = 0; i < wn; i++)
        if (wseen[i].file == file && wseen[i].tidx == tidx &&
            wseen[i].tid == mytid) { seen = 1; break; }
      if (!seen && wn < 512u) {
        wseen[wn].file = file; wseen[wn].tidx = tidx;
        wseen[wn].tid = mytid; wn++;
        int waited = 0;
        uint64_t e6a = e6;
        while (waited < 1500) {
          svcSleepThread(5000000ULL);
          waited += 5;
          if (!nx365_readable(types + (uint64_t)tidx * 0xe8u + 0x40, 8)) break;
          e0 = te[0]; e6 = te[6]; e7 = te[7];
          if (e0 != (uint64_t)fb) break;
        }
        if (wn <= 64u || (wn & 7u) == 0u)
          debugPrintf("[rd498] #%u fallback desc tidx=%u off=0x%llx tid=%d seq=%u btid=%d waited %d ms -> desc=0x%llx e6=%llx->%llx e7=%llx\n",
                      wn, tidx, (unsigned long long)off_early, mytid,
                      nx495_build_seq, nx495_build_tid, waited,
                      (unsigned long long)e0, (unsigned long long)e6a,
                      (unsigned long long)e6, (unsigned long long)e7);
        /* #529: once per file, count how many of the first 64 type entries
         * already have the +0x3c hash (e7 >> 32): good #527 had them filled
         * for the new file before the first object reads, bad #528 had 0. */
        {
          static uint64_t hseen[16];
          int known = 0;
          for (int i = 0; i < 16; i++) if (hseen[i] == file) { known = 1; break; }
          if (!known) {
            for (int i = 0; i < 16; i++) if (!hseen[i]) { hseen[i] = file; break; }
            unsigned hashed = 0, nent = 0;
            if (types) {
              for (unsigned t = 0; t < 64u; t++) {
                uintptr_t pe = (uintptr_t)types + (uint64_t)t * 0xe8u;
                if (!nx365_readable(pe + 0x38u, 8)) break;
                uint64_t q7 = *(volatile uint64_t *)(uintptr_t)(pe + 0x38u);
                nent++;
                if ((q7 >> 32) != 0) hashed++;
              }
            }
            debugPrintf("[rd529] file=%p tidx=%u e7=%llx hashed=%u/%u tid=%d\n",
                        (void *)(uintptr_t)file, tidx,
                        (unsigned long long)e7, hashed, nent, mytid);
          }
        }
      }
    }
    static unsigned s_done;
    static unsigned s_wait_n;
    static int wait_ms_total;
    unsigned s = nx495_build_seq;
    if (s != s_done && s != 0) {
      if (gettid_fake() != nx495_build_tid && wait_ms_total < 8000) {
        int quiet = 0, waited = 0;
        unsigned prev = s;
        while (quiet < 20 && waited < 600) {
          svcSleepThread(1000000ULL);
          waited++;
          s = nx495_build_seq;
          if (s != prev) { prev = s; quiet = 0; } else quiet++;
        }
        wait_ms_total += waited;
        s_done = s;
        if (s_wait_n++ < 16u)
          debugPrintf("[rd495] #%u waited %d ms for layout pass (seq=%u tid=%d btid=%d)\n",
                      s_wait_n, waited, s, gettid_fake(), nx495_build_tid);
      } else {
        s_done = s;
      }
    }
  }
  unsigned n = ++nx_rd478_pre_n;
  if (n > 80u) return;
  /* #481: the FileReadStream lives at sp+0x88 (= x24+0x38, x24=sp+0x50),
   * fields: +0 cur, +8 block, +16 blocklen, +24 provider, +32 blockidx,
   * +40 blockspan, +48 off, +56 end, +64 flag. */
  uint64_t ro = osp + 0x88;
  uint64_t r[12] = {0};
  if (nx365_readable(ro, 96)) {
    for (int i = 0; i < 12; i++)
      r[i] = *(volatile uint64_t *)(uintptr_t)(ro + 8 * i);
  }
  /* #483: dump the serialized type entry state for this object: e0 (file
   * type descriptor), e6/e7 (+0x30 runtime layout ptr / +0x38 state) and the
   * four hashes e1..e4.  Shows whether the failing types have no runtime
   * layout (e6=false) while the good ones do. */
  {
    uint64_t e0 = 0, e1 = 0, e2 = 0, e3 = 0, e4 = 0, e5 = 0, e6 = 0, e7 = 0;
    int er = 0;
    uint64_t types = 0;
    if (file && nx365_readable(file, 0x18))
      types = *(volatile uint64_t *)(uintptr_t)file;
    if (types && nx365_readable(types + (uint64_t)tidx * 0xe8u + 0x40, 8)) {
      uint64_t e = types + (uint64_t)tidx * 0xe8u;
      e0 = *(volatile uint64_t *)(uintptr_t)(e + 0);
      e1 = *(volatile uint64_t *)(uintptr_t)(e + 8);
      e2 = *(volatile uint64_t *)(uintptr_t)(e + 16);
      e3 = *(volatile uint64_t *)(uintptr_t)(e + 24);
      e4 = *(volatile uint64_t *)(uintptr_t)(e + 32);
      e5 = *(volatile uint64_t *)(uintptr_t)(e + 40);
      e6 = *(volatile uint64_t *)(uintptr_t)(e + 48);
      e7 = *(volatile uint64_t *)(uintptr_t)(e + 56);
      er = 1;
    }
    debugPrintf("[rd478] TE#%u tidx=%u er=%d e0=%llx e1=%llx e2=%llx e3=%llx e4=%llx e5=%llx e6=%llx e7=%llx\n",
                n, tidx, er, (unsigned long long)e0, (unsigned long long)e1,
                (unsigned long long)e2, (unsigned long long)e3,
                (unsigned long long)e4, (unsigned long long)e5,
                (unsigned long long)e6, (unsigned long long)e7);
  }
  debugPrintf("[rd478] pre#%u file=%p obj=%p off=0x%llx size=%llu tidx=%u fileobj=%p ctx=%p\n",
              n, (void *)(uintptr_t)file, (void *)(uintptr_t)obj,
              (unsigned long long)off, (unsigned long long)size, tidx,
              (void *)(uintptr_t)fileobj, (void *)(uintptr_t)ctx);
  debugPrintf("[rd478] FR cur=%llx blk=%llx blen=%llx prov=%llx idx=%llx span=%llx off=%llx end=%llx f64=%llx r9=%llx r10=%llx r11=%llx\n",
              (unsigned long long)r[0], (unsigned long long)r[1],
              (unsigned long long)r[2], (unsigned long long)r[3],
              (unsigned long long)r[4], (unsigned long long)r[5],
              (unsigned long long)r[6], (unsigned long long)r[7],
              (unsigned long long)r[8], (unsigned long long)r[9],
              (unsigned long long)r[10], (unsigned long long)r[11]);
  if (r[3] && nx365_readable(r[3], 64)) {
    volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)r[3];
    debugPrintf("[rd478] PV %llx %llx %llx %llx %llx %llx %llx %llx\n",
                (unsigned long long)q[0], (unsigned long long)q[1],
                (unsigned long long)q[2], (unsigned long long)q[3],
                (unsigned long long)q[4], (unsigned long long)q[5],
                (unsigned long long)q[6], (unsigned long long)q[7]);
  }
  if (n <= 4u) {
    if (fileobj && nx365_readable(fileobj, 64)) {
      volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)fileobj;
      debugPrintf("[rd478] FO %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3],
                  (unsigned long long)q[4], (unsigned long long)q[5],
                  (unsigned long long)q[6], (unsigned long long)q[7]);
    }
    if (ctx && nx365_readable(ctx, 64)) {
      volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)ctx;
      debugPrintf("[rd478] CTX %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3],
                  (unsigned long long)q[4], (unsigned long long)q[5],
                  (unsigned long long)q[6], (unsigned long long)q[7]);
    }
    if (file && nx365_readable(file, 96)) {
      volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)file;
      debugPrintf("[rd478] FILE %llx %llx %llx %llx %llx %llx\n",
                  (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3],
                  (unsigned long long)q[4], (unsigned long long)q[5]);
    }
  }
}
__attribute__((used, noinline)) static void nx_rd478_post(uint64_t pos, uint64_t start,
    uint64_t obj, uint64_t osp) {
  unsigned n = ++nx_rd478_post_n;
  uint64_t got = pos - start;
  uint64_t size = 0, off = 0;
  uint32_t tidx = 0;
  if (obj && nx365_readable(obj + 8, 16)) {
    off = *(volatile uint64_t *)(uintptr_t)(obj + 8);
    size = *(volatile uint32_t *)(uintptr_t)(obj + 16);
    tidx = *(volatile uint32_t *)(uintptr_t)(obj + 20);
  }
  nx_rd498_prog++;
  int bad = (got != size);
  {
    /* #504: type entry snapshot at post time for the first read of each
     * fallback type, good or bad, so a clean run yields the comparison data. */
    uint64_t ef = nx_rd498_file, tt2 = 0;
    if (ef && nx365_readable(ef, 8)) tt2 = *(volatile uint64_t *)(uintptr_t)ef;
    if (tidx < 64u && tt2 && size && got != size &&
        nx365_readable(tt2 + (uint64_t)tidx * 0xe8u, 232)) {
      /* already dumped as [rd503] TE2 below */
    } else if (tidx < 64u && tt2 && size && got == size) {
      static uint64_t teq_seen;
      volatile uint64_t *te2 = (volatile uint64_t *)(uintptr_t)(tt2 + (uint64_t)tidx * 0xe8u);
      if (!(teq_seen & (1ull << tidx)) && nx365_readable((uint64_t)(uintptr_t)te2, 232) &&
          te2[0] == (uint64_t)((uintptr_t)unity_mod.load_virtbase + 0x16ef240u)) {
        teq_seen |= (1ull << tidx);
        debugPrintf("[rd504] TEQ tidx=%u q0..q14 %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                    tidx, (unsigned long long)te2[0], (unsigned long long)te2[1],
                    (unsigned long long)te2[2], (unsigned long long)te2[3],
                    (unsigned long long)te2[4], (unsigned long long)te2[5],
                    (unsigned long long)te2[6], (unsigned long long)te2[7],
                    (unsigned long long)te2[8], (unsigned long long)te2[9],
                    (unsigned long long)te2[10], (unsigned long long)te2[11],
                    (unsigned long long)te2[12], (unsigned long long)te2[13],
                    (unsigned long long)te2[14]);
      }
    }
  }
  {
    static unsigned qt498[64];
    if (tidx < 64u && qt498[tidx] < 4u) {
      qt498[tidx]++;
      uint64_t e0 = 0, e6 = 0, f = nx_rd498_file, types = 0;
      if (f && nx365_readable(f, 8)) types = *(volatile uint64_t *)(uintptr_t)f;
      if (types && nx365_readable(types + (uint64_t)tidx * 0xe8u + 0x40, 8)) {
        volatile uint64_t *te = (volatile uint64_t *)(uintptr_t)(types + (uint64_t)tidx * 0xe8u);
        e0 = te[0]; e6 = te[6];
      }
      debugPrintf("[rd498] post tidx=%u off=0x%llx size=%llu got=%llu e0=%llx e6=%llx tid=%d\n",
                  tidx, (unsigned long long)off, (unsigned long long)size,
                  (unsigned long long)got, (unsigned long long)e0,
                  (unsigned long long)e6, gettid_fake());
      { extern void nx_api505_dump(const char *); nx_api505_dump("post"); }
    }
  }
  if (bad) {
    if (++nx_rd478_bad_n > 24u) return;
  } else if (n > 64u) {
    return;
  }
  debugPrintf("[rd478] %s#%u off=0x%llx size=%llu got=%llu pos=0x%llx tidx=%u tid=%d\n",
              bad ? "SHORT" : "ok", n, (unsigned long long)off,
              (unsigned long long)size, (unsigned long long)got,
              (unsigned long long)pos, tidx, bad ? gettid_fake() : 0);
  if (bad) {
    /* #497: builder state at the moment the short read was detected. */
    debugPrintf("[rd497] SHORT tidx=%u tid=%d seq=%u btid=%d\n",
                tidx, gettid_fake(), nx495_build_seq, nx495_build_tid);
    /* #503: full type entry (232 B) on a short read, to find the field that
     * differs between a good and a bad read of the same tidx. */
    uint64_t tf = nx_rd498_file, tt = 0;
    if (tf && nx365_readable(tf, 8)) tt = *(volatile uint64_t *)(uintptr_t)tf;
    if (tt && tidx < 65536u && nx365_readable(tt + (uint64_t)tidx * 0xe8u, 232)) {
      volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)(tt + (uint64_t)tidx * 0xe8u);
      debugPrintf("[rd503] TE2 tidx=%u q0..q14 %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  tidx, (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3],
                  (unsigned long long)q[4], (unsigned long long)q[5],
                  (unsigned long long)q[6], (unsigned long long)q[7],
                  (unsigned long long)q[8], (unsigned long long)q[9],
                  (unsigned long long)q[10], (unsigned long long)q[11],
                  (unsigned long long)q[12], (unsigned long long)q[13],
                  (unsigned long long)q[14]);
      debugPrintf("[rd503] TE2 tidx=%u q15..q28 %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  tidx, (unsigned long long)q[15], (unsigned long long)q[16],
                  (unsigned long long)q[17], (unsigned long long)q[18],
                  (unsigned long long)q[19], (unsigned long long)q[20],
                  (unsigned long long)q[21], (unsigned long long)q[22],
                  (unsigned long long)q[23], (unsigned long long)q[24],
                  (unsigned long long)q[25], (unsigned long long)q[26],
                  (unsigned long long)q[27], (unsigned long long)q[28]);
    }
  }
  if (bad || n <= 4u) {
    uint64_t ro = osp + 0x88;
    uint64_t r[12] = {0};
    if (nx365_readable(ro, 96)) {
      for (int i = 0; i < 12; i++)
        r[i] = *(volatile uint64_t *)(uintptr_t)(ro + 8 * i);
    }
    debugPrintf("[rd478] QR cur=%llx blk=%llx blen=%llx prov=%llx idx=%llx span=%llx off=%llx end=%llx f64=%llx r9=%llx r10=%llx r11=%llx\n",
                (unsigned long long)r[0], (unsigned long long)r[1],
                (unsigned long long)r[2], (unsigned long long)r[3],
                (unsigned long long)r[4], (unsigned long long)r[5],
                (unsigned long long)r[6], (unsigned long long)r[7],
                (unsigned long long)r[8], (unsigned long long)r[9],
                (unsigned long long)r[10], (unsigned long long)r[11]);
    if (r[3] && nx365_readable(r[3], 64)) {
      volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)r[3];
      debugPrintf("[rd478] QV %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3],
                  (unsigned long long)q[4], (unsigned long long)q[5],
                  (unsigned long long)q[6], (unsigned long long)q[7]);
    }
    /* #482: is the object data actually there, or are the stream bytes zero?
     * After e4a898 the stream cur points at the read end; start = cur - got. */
    if (r[0] && got && got < 0x100000u && r[0] >= got) {
      uint64_t dp = r[0] - got;
      if (nx365_readable(dp, 48)) {
        volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)dp;
        debugPrintf("[rd478] DATA ptr=%p got=%llu [%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x]\n",
                    (void *)(uintptr_t)dp, (unsigned long long)got,
                    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                    w[8], w[9], w[10], w[11]);
      }
    }
  }
}
__attribute__((naked)) static void nx_tramp_rd478_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "mov x0, x21\n"
    "mov x1, x22\n"
    "mov x2, x23\n"
    "mov x3, x25\n"
    "add x4, sp, #80\n"
    "mov x5, x19\n"
    "bl nx_rd478_pre\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "ldr x8, [x19]\n"
    "add x1, sp, #0x50\n"
    "mov x0, x19\n"
    "ldr x8, [x8, #136]\n"
    "adrp x16, nx_rd478_cont_a\n"
    "ldr x16, [x16, :lo12:nx_rd478_cont_a]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_rd478_post(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "mov x1, x25\n"
    "mov x2, x22\n"
    "add x3, sp, #80\n"
    "bl nx_rd478_post\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "ldr w1, [x22, #16]\n"
    "sub x2, x0, x25\n"
    "ldr x26, [sp, #16]\n"
    "cmp x2, x1\n"
    "adrp x16, nx_rd478_cont_b\n"
    "ldr x16, [x16, :lo12:nx_rd478_cont_b]\n"
    "br x16\n"
  );
}
static void nx_rd478_install(uintptr_t ub) {
  static const uint32_t exp_a[4] = { 0xf9400268u, 0x910143e1u, 0xaa1303e0u, 0xf9404508u };
  static const uint32_t exp_b[4] = { 0xb94012c1u, 0xcb190002u, 0xf9400bfau, 0xeb01005fu };
  nx_rd478_cont_a = ub + 0xf91b2cu;
  nx_rd478_cont_b = ub + 0xf91b48u;
  nx_rmw442_install_one(ub, 0xf91b1cu, exp_a, (void *)nx_tramp_rd478_pre, "rd478pre");
  nx_rmw442_install_one(ub, 0xf91b38u, exp_b, (void *)nx_tramp_rd478_post, "rd478post");
}

/* Build #479: Dictionary.Clear on a corrupt Dictionary.
 * Log 478: no layout warnings and all 10 logged object reads returned the
 * full size. Then the scene started script work and crashed on Unity Main
 * Thread at libil2cpp+0x4355610 (`ldr w2,[x0,#24]`, x0=0x100000000, far=18)
 * inside libil2cpp+0x43555f0 = shared-generic Dictionary<TKey,TValue>.Clear:
 * `if (count>=1) { Array.Clear(buckets,0,buckets.len);
 * Array.Clear(entries,0,count); count=0; freeList=-1; freeCount=0; }
 * version++`.  Here this=0x57624aee40 (heap), _buckets (this+16) was
 * 0x100000000. Caller is generated method libil2cpp+0x3d6afe0 reached from
 * libunity 0x10d4d78 (managed invoke) 0x2c3bc04. Pre 0x43555f0 logs `this`,
 * class name and the six Dictionary fields for the first 8 calls and every
 * suspicious one; if the buckets/entries cannot be cleared safely it
 * resets the dictionary to a valid empty state (buckets=entries=0, count=0,
 * freeList=-1, freeCount=0, version++) and skips the stock Clear so we can
 * see the next failure instead of dying at 0x4355610. */
volatile uint64_t nx_dc479_cont;   /* -> ib+0x4355600 */
__attribute__((used)) static unsigned nx_dc479_n;
__attribute__((used)) static unsigned nx_dc479_bad;
/* #480: snapshot of the last object seen by the #479/#480 hooks, kept in bss
 * so xdraw.log can print it when a fault hits before the 50 ms log flusher
 * writes the queued debug line (#479 lost its [dc479] line that way). */
typedef struct {
  uintptr_t calls, bad, obj, klass, buckets, entries, count, freelist, freecount, ver;
  uintptr_t l80, l88, l80_items, l88_items, l80_size, l88_size;
  uintptr_t vt67, vt69, vt67m, vt69m;
  uintptr_t cb_calls, cb_bad, cb_why;
  char cls[64];
} nx_rec479_t;
__attribute__((used)) static nx_rec479_t nx_rec479;
const void *nx_rec479_ptr(void) { return (const void *)&nx_rec479; }
static void nx_dc479_cstr(char *out, size_t cap, uint64_t p) {
  if (!out || cap == 0) return;
  out[0] = 0;
  if (!p) return;
  size_t i = 0;
  for (; i + 1 < cap; i++) {
    if (!nx365_readable(p + i, 1)) break;
    char c = *(volatile char *)(uintptr_t)(p + i);
    if (!c) break;
    out[i] = c;
  }
  out[i] = 0;
}
__attribute__((used, noinline)) static int nx_dc479_check(uint64_t obj) {
  unsigned n = ++nx_dc479_n;
  if (!obj || !nx365_readable(obj, 48)) {
    unsigned b = ++nx_dc479_bad;
    if (b <= 16u)
      debugPrintf("[dc479] BAD#%u n=%u this=%p unreadable -> skip\n",
                  b, n, (void *)(uintptr_t)obj);
    return 1;
  }
  uint64_t klass = *(volatile uint64_t *)(uintptr_t)obj;
  uint64_t buckets = *(volatile uint64_t *)(uintptr_t)(obj + 16);
  uint64_t entries = *(volatile uint64_t *)(uintptr_t)(obj + 24);
  uint32_t count = *(volatile uint32_t *)(uintptr_t)(obj + 32);
  int32_t freelist = *(volatile int32_t *)(uintptr_t)(obj + 36);
  uint32_t freecount = *(volatile uint32_t *)(uintptr_t)(obj + 40);
  uint32_t ver = *(volatile uint32_t *)(uintptr_t)(obj + 44);
  int bad = 0;
  uint32_t blen = 0, elen = 0;
  if (count != 0) {
    if (!buckets || !nx365_readable(buckets, 32)) bad = 1;
    else blen = *(volatile uint32_t *)(uintptr_t)(buckets + 24);
    if (!bad && (!entries || !nx365_readable(entries, 32))) bad = 2;
    else if (!bad) elen = *(volatile uint32_t *)(uintptr_t)(entries + 24);
    if (!bad && blen > 0x04000000u) bad = 3;
    if (!bad && count > 0x04000000u) bad = 4;
    if (!bad && count > elen) bad = 5;
    if (!bad) {
      /* buckets/entries readable at the header, but the arrays stock will
       * clear are large: check the first and last element pages. */
      if (!nx365_readable(buckets + 32, (size_t)blen * 4u)) bad = 6;
      else if (!nx365_readable(entries + 32, (size_t)elen * 4u)) bad = 7;
    }
  }
  char cls[96]; cls[0] = 0;
  if (klass && nx365_readable(klass, 32)) {
    char nm[48], ns[48];
    nx_dc479_cstr(nm, sizeof nm, *(volatile uint64_t *)(uintptr_t)(klass + 16));
    nx_dc479_cstr(ns, sizeof ns, *(volatile uint64_t *)(uintptr_t)(klass + 24));
    if (ns[0]) snprintf(cls, sizeof cls, "%s.%s", ns, nm);
    else snprintf(cls, sizeof cls, "%s", nm);
  }
  nx_rec479.calls = n;
  nx_rec479.bad = nx_dc479_bad;
  nx_rec479.obj = (uintptr_t)obj;
  nx_rec479.klass = (uintptr_t)klass;
  nx_rec479.buckets = (uintptr_t)buckets;
  nx_rec479.entries = (uintptr_t)entries;
  nx_rec479.count = count;
  nx_rec479.freelist = (uintptr_t)(intptr_t)freelist;
  nx_rec479.freecount = freecount;
  nx_rec479.ver = ver;
  for (int ci = 0; ci < 63; ci++) { nx_rec479.cls[ci] = cls[ci]; if (!cls[ci]) break; }
  nx_rec479.cls[63] = 0;
  if (bad) {
    unsigned b = ++nx_dc479_bad;
    if (b <= 16u) {
      debugPrintf("[dc479] BAD#%u n=%u why=%d this=%p klass=%p cls=\"%s\"\n",
                  b, n, bad, (void *)(uintptr_t)obj, (void *)(uintptr_t)klass, cls);
      debugPrintf("[dc479] BAD#%u fields buckets=%p blen=%u entries=%p elen=%u count=%u free=%d freecnt=%u ver=%u\n",
                  b, (void *)(uintptr_t)buckets, blen, (void *)(uintptr_t)entries,
                  elen, count, freelist, freecount, ver);
    }
    *(volatile uint64_t *)(uintptr_t)(obj + 16) = 0;
    *(volatile uint64_t *)(uintptr_t)(obj + 24) = 0;
    *(volatile uint32_t *)(uintptr_t)(obj + 32) = 0;
    *(volatile int32_t *)(uintptr_t)(obj + 36) = -1;
    *(volatile uint32_t *)(uintptr_t)(obj + 40) = 0;
    *(volatile uint32_t *)(uintptr_t)(obj + 44) = ver + 1u;
    return 1;
  }
  if (n <= 8u)
    debugPrintf("[dc479] #%u this=%p cls=\"%s\" buckets=%p entries=%p count=%u free=%d freecnt=%u ver=%u\n",
                n, (void *)(uintptr_t)obj, cls, (void *)(uintptr_t)buckets,
                (void *)(uintptr_t)entries, count, freelist, freecount, ver);
  return 0;
}
__attribute__((naked)) static void nx_tramp_dc479(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "bl nx_dc479_check\n"
    "mov w9, w0\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "cbnz w9, .Ldc479_skip\n"
    "str x30, [sp, #-32]!\n"
    "stp x20, x19, [sp, #16]\n"
    "ldr w20, [x0, #32]\n"
    "mov x19, x0\n"
    "adrp x16, nx_dc479_cont\n"
    "ldr x16, [x16, :lo12:nx_dc479_cont]\n"
    "br x16\n"
    ".Ldc479_skip:\n"
    "ret\n"
  );
}
static void nx_dc479_install(uintptr_t ib) {
  static const uint32_t exp[4] = { 0xf81e0ffeu, 0xa9014ff4u, 0xb9402014u, 0xaa0003f3u };
  nx_dc479_cont = ib + 0x4355600u;
  nx_rmw442_install_one(ib, 0x43555f0u, exp, (void *)nx_tramp_dc479, "dc479");
}

/* Build #480: guard the deserialization callback at libil2cpp+0x3d6afe0.
 * Log 479: our #479 Clear hook ran (the leftover vsnprintf bytes on the stack
 * hold our format tail "...freecnt=... ver=93"), the Clear call returned, and
 * the crash moved one step into the caller: pc=libil2cpp+0x3d6b014
 * `ldr w8,[x0,#24]` with x0=[x19+80]=0x89e0341900000074 far=+0x18, x19=this,
 * x1=MethodInfo of Dictionary.Clear (X1 dump: +0x20 = libil2cpp+0x43555f0).
 * Decoded 0x3d6afe0 (generic class, 0x40-byte frame): Clear(this); then
 * loop i < [this+80].size: key = List(this+80)[i] (0x36e2b6c: List helper,
 * rows are [list+16] items array, size [list+24], array length [items+24],
 * data [items+32+i*8]); virtual slot 67(this, key); List(this+88)[i]
 * (0x3592f90, 1-byte element list); virtual slot 69(this, bool); then
 * 0x4355458(this, r1, r2, mt) = shared Dictionary set_Item
 * (0x4355e98 reads +16 buckets/+24 entries/+44 version/+48 comparer).
 * So `this` is a Dictionary<TKey,TValue> subclass with two List fields at
 * +80/+88 that are not valid List pointers this run.
 * This hook validates them before the stock body runs: if either list or its
 * items array is not readable/sane it logs [cb480] BAD, saves the snapshot for
 * xdraw.log, and returns from the void callback instead of faulting; normal
 * calls replay the first 3 stock words and jump to 0x3d6aff0 (null this still
 * goes to stock's 0x3d6b0b0 throw path). */
volatile uint64_t nx_cb480_cont, nx_cb480_throw;
__attribute__((used)) static unsigned nx_cb480_logged;
static void nx_cb480_snapshot(uint64_t obj) {
  if (!obj || !nx365_readable(obj, 0xa0)) return;
  uint64_t klass = *(volatile uint64_t *)(uintptr_t)obj;
  uint64_t l80 = *(volatile uint64_t *)(uintptr_t)(obj + 80);
  uint64_t l88 = *(volatile uint64_t *)(uintptr_t)(obj + 88);
  nx_rec479.obj = (uintptr_t)obj;
  nx_rec479.klass = (uintptr_t)klass;
  nx_rec479.buckets = *(volatile uint64_t *)(uintptr_t)(obj + 16);
  nx_rec479.entries = *(volatile uint64_t *)(uintptr_t)(obj + 24);
  nx_rec479.count = *(volatile uint32_t *)(uintptr_t)(obj + 32);
  nx_rec479.freelist = (uintptr_t)(intptr_t)*(volatile int32_t *)(uintptr_t)(obj + 36);
  nx_rec479.freecount = *(volatile uint32_t *)(uintptr_t)(obj + 40);
  nx_rec479.ver = *(volatile uint32_t *)(uintptr_t)(obj + 44);
  nx_rec479.l80 = (uintptr_t)l80;
  nx_rec479.l88 = (uintptr_t)l88;
  nx_rec479.l80_items = nx_rec479.l80_size = 0;
  nx_rec479.l88_items = nx_rec479.l88_size = 0;
  if (l80 && nx365_readable(l80, 0x28)) {
    nx_rec479.l80_items = *(volatile uint64_t *)(uintptr_t)(l80 + 16);
    nx_rec479.l80_size = *(volatile uint32_t *)(uintptr_t)(l80 + 24);
  }
  if (l88 && nx365_readable(l88, 0x28)) {
    nx_rec479.l88_items = *(volatile uint64_t *)(uintptr_t)(l88 + 16);
    nx_rec479.l88_size = *(volatile uint32_t *)(uintptr_t)(l88 + 24);
  }
  nx_rec479.vt67 = nx_rec479.vt69 = nx_rec479.vt67m = nx_rec479.vt69m = 0;
  if (klass && nx365_readable(klass + 1112, 0x30)) {
    nx_rec479.vt67 = *(volatile uint64_t *)(uintptr_t)(klass + 1112);
    nx_rec479.vt67m = *(volatile uint64_t *)(uintptr_t)(klass + 1120);
    nx_rec479.vt69 = *(volatile uint64_t *)(uintptr_t)(klass + 1128);
    nx_rec479.vt69m = *(volatile uint64_t *)(uintptr_t)(klass + 1136);
  }
  char cls[64]; cls[0] = 0;
  if (klass && nx365_readable(klass, 32)) {
    char nm[24], ns[24];
    nx_dc479_cstr(nm, sizeof nm, *(volatile uint64_t *)(uintptr_t)(klass + 16));
    nx_dc479_cstr(ns, sizeof ns, *(volatile uint64_t *)(uintptr_t)(klass + 24));
    if (ns[0]) snprintf(cls, sizeof cls, "%s.%s", ns, nm);
    else snprintf(cls, sizeof cls, "%s", nm);
  }
  for (int ci = 0; ci < 63; ci++) { nx_rec479.cls[ci] = cls[ci]; if (!cls[ci]) break; }
  nx_rec479.cls[63] = 0;
}
static int nx_cb480_list_ok(uint64_t p, unsigned elem, uint32_t *size_out) {
  if (!p || (p & 7u) || !nx365_readable(p, 0x28)) return 0;
  uint64_t items = *(volatile uint64_t *)(uintptr_t)(p + 16);
  uint32_t size = *(volatile uint32_t *)(uintptr_t)(p + 24);
  if (size > 0x00400000u) return 0;
  if (!items || !nx365_readable(items, 0x28)) return 0;
  uint64_t ik = *(volatile uint64_t *)(uintptr_t)items;
  if (ik && !nx365_readable(ik, 0x40)) return 0;
  uint32_t alen = *(volatile uint32_t *)(uintptr_t)(items + 24);
  if (alen < size) return 0;
  if (size) {
    uint64_t bytes = (uint64_t)size * elem;
    if (bytes > 0x04000000ull) return 0;
    if (!nx365_readable(items + 32, (size_t)bytes)) return 0;
  }
  if (size_out) *size_out = size;
  return 1;
}
__attribute__((used, noinline)) static int nx_cb480_check(uint64_t obj) {
  unsigned n = ++nx_rec479.cb_calls;
  nx_rec479.cb_why = 0;
  if (!obj) return 0;                 /* stock throws NRE at 0x3d6b0b0 */
  if (!nx365_readable(obj, 0xa0)) {
    unsigned b = ++nx_rec479.cb_bad;
    nx_rec479.cb_why = 8;
    nx_rec479.obj = (uintptr_t)obj;
    if (b <= 16u)
      debugPrintf("[cb480] BAD#%u n=%u why=8 obj=%p unreadable\n", b, n, (void *)(uintptr_t)obj);
    return 1;
  }
  nx_cb480_snapshot(obj);
  uint64_t l80 = *(volatile uint64_t *)(uintptr_t)(obj + 80);
  uint64_t l88 = *(volatile uint64_t *)(uintptr_t)(obj + 88);
  uint32_t s1 = 0, s2 = 0;
  int ok1 = nx_cb480_list_ok(l80, 8, &s1);
  int ok2 = nx_cb480_list_ok(l88, 1, &s2);
  if (!ok1 || !ok2) {
    unsigned b = ++nx_rec479.cb_bad;
    nx_rec479.cb_why = (uintptr_t)(ok1 ? 2 : 1) | (uintptr_t)(ok2 ? 0 : 4);
    if (b <= 16u)
      debugPrintf("[cb480] BAD#%u n=%u why=%lu obj=%p cls=\"%s\" l80=%p ok80=%d l88=%p ok88=%d\n",
                  b, n, (unsigned long)nx_rec479.cb_why, (void *)(uintptr_t)obj,
                  nx_rec479.cls, (void *)(uintptr_t)l80, ok1, (void *)(uintptr_t)l88, ok2);
    return 1;
  }
  if (n <= 16u)
    debugPrintf("[cb480] #%u obj=%p cls=\"%s\" l80=%p size=%u l88=%p size=%u\n",
                n, (void *)(uintptr_t)obj, nx_rec479.cls,
                (void *)(uintptr_t)l80, s1, (void *)(uintptr_t)l88, s2);
  return 0;
}
__attribute__((naked)) static void nx_tramp_cb480(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x30, [sp, #64]\n"
    "bl nx_cb480_check\n"
    "mov w9, w0\n"
    "ldp x8, x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "cbnz w9, .Lcb480_skip\n"
    "str x30, [sp, #-48]!\n"
    "stp x22, x21, [sp, #16]\n"
    "stp x20, x19, [sp, #32]\n"
    "cbnz x0, .Lcb480_go\n"
    "adrp x16, nx_cb480_throw\n"
    "ldr x16, [x16, :lo12:nx_cb480_throw]\n"
    "br x16\n"
    ".Lcb480_go:\n"
    "adrp x16, nx_cb480_cont\n"
    "ldr x16, [x16, :lo12:nx_cb480_cont]\n"
    "br x16\n"
    ".Lcb480_skip:\n"
    "ret\n"
  );
}
static void nx_cb480_install(uintptr_t ib) {
  static const uint32_t exp[4] = { 0xf81d0ffeu, 0xa90157f6u, 0xa9024ff4u, 0xb4000620u };
  nx_cb480_cont = ib + 0x3d6aff0u;
  nx_cb480_throw = ib + 0x3d6b0b0u;
  nx_rmw442_install_one(ib, 0x3d6afe0u, exp, (void *)nx_tramp_cb480, "cb480");
}

/* ---------------------------------------------------------------------------
 * Build #514: bad-mode crash guard at libil2cpp+0x5bc5b6c.
 *
 * runs/b513log xdraw.log: tid 9501 Loading.PreloadManager, pc
 * libil2cpp+0x5bc5bbc, ins `ldp w2,w9,[x8,#24]`, x8=[x19+16]=0x270002c
 * (invalid), x19=0x7784487fb0.  Caller at +0x5bc5e70 does
 * x0=[x0+16]; if x0!=0 calls +0x5bc5b6c(x0) then sets [x19+32]=1.
 * Same deterministic fault in #498/#503/#504/#510.  Guard: if the argument
 * or its +16 pointer is unreadable, skip the body and return to the caller
 * (which still sets the flag), logging [bm514].  Normal path unchanged.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_bm514_cont, nx_bm514_x20;
__attribute__((used, noinline)) static int nx_bm514_check(uint64_t x0) {
  static unsigned n;
  uint64_t p = 0;
  int ok = 0;
  if (x0 && nx365_readable(x0 + 16, 8)) {
    p = *(volatile uint64_t *)(uintptr_t)(x0 + 16);
    if (p && nx365_readable(p + 16, 32)) ok = 1;
  }
  if (!ok) {
    unsigned k = ++n;
    if (k <= 24u || (k & 63u) == 0u)
      debugPrintf("[bm514] BAD#%u x0=%llx p=%llx -> skip cleanup\n",
                  k, (unsigned long long)x0, (unsigned long long)p);
    return 1;
  }
  return 0;
}
__attribute__((naked)) static void nx_tramp_bm514(void) {
  __asm__ volatile(
    "str x30, [sp, #-48]!\n"
    "stp x22, x21, [sp, #16]\n"
    "stp x20, x19, [sp, #32]\n"
    "mov x19, x0\n"
    "adrp x20, nx_bm514_x20\n"
    "ldr x20, [x20, :lo12:nx_bm514_x20]\n"
    "bl nx_bm514_check\n"
    "cbnz w0, 1f\n"
    "adrp x16, nx_bm514_cont\n"
    "ldr x16, [x16, :lo12:nx_bm514_cont]\n"
    "br x16\n"
    "1:\n"
    "ldp x20, x19, [sp, #32]\n"
    "ldp x22, x21, [sp, #16]\n"
    "ldr x30, [sp], #48\n"
    "ret\n"
  );
}
static void nx_bm514_install(uintptr_t ib) {
  static const uint32_t exp[4] = { 0xf81d0ffeu, 0xa90157f6u, 0xa9024ff4u, 0x90005814u };
  nx_bm514_cont = ib + 0x5bc5b80u;
  nx_bm514_x20  = ib + 0x66c5000u;
  nx_rmw442_install_one(ib, 0x5bc5b6cu, exp, (void *)nx_tramp_bm514, "bm514");
}

/* ---------------------------------------------------------------------------
 * Build #524: bad-mode OOM crash in the il2cpp GC scan loop.
 *
 * runs/b523log (xdraw.log, tid 1099 Unity Main Thread, stack rooted at
 * nativeInjectEvent):
 *   desc=0x101 pc=libil2cpp.so+0x2c56a40 far=0x42aadc00360d1778 esr=92000004
 *   ins+0 ldr x8,[x8]; x8=0x42aadc00360d1778, x10=[x23]=0x42aadc00360d1770,
 *   x23=0x600409e920, x21=0x6001952be0, old x8=0xffffffffffffffeb (-21).
 *
 * 0x2c56a30..0x2c56a44 is the tagged-pointer path of the scan loop:
 *   ldr x10,[x23]; cbz x10,skip; sub x8,x10,x8; sub x8,x8,#0xd;
 *   ldr x8,[x8]; cbnz x8,loop
 * With x8=-0x15 the computed address is [x23]+8 = 0x42aadc00360d1778, not a
 * 39-bit user address at all (Switch user VA is 0..0x7fffffffff), so the load
 * faults.  Same run: heap 2676/120 MB, 4 fallback blocks, two 105 MB
 * libil2cpp symbolication maps failed (memalign FAILED).
 *
 * Guard: at 0x2c56a3c compute the same address; if it is not a 39-bit user
 * address, log and take the exit stock takes when [x8]==0
 * (sub x21,x21,#0x10; b 0x2c56d78) instead of dereferencing it.  Canonical
 * addresses replay stock (ldr; zero -> skip exit, nonzero -> 0x2c56a10).
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_gc524_n;
volatile uint64_t nx_gc524_v[8];   /* ptr, base, obj, sp, x19, x20, lr */
volatile uint64_t nx_gc524_loop10, nx_gc524_loopd78;
__attribute__((used, noinline)) static void nx_gc524_bad(uint64_t ptr, uint64_t base,
                                                         uint64_t obj, uint64_t spv,
                                                         uint64_t x19, uint64_t x20,
                                                         uint64_t lr) {
  extern int gettid_fake(void);
  uint64_t n = ++nx_gc524_n;
  nx_gc524_v[0] = ptr;  nx_gc524_v[1] = base; nx_gc524_v[2] = obj;
  nx_gc524_v[3] = spv;  nx_gc524_v[4] = x19;  nx_gc524_v[5] = x20;
  nx_gc524_v[6] = lr;
  if (n <= 16u || (n & 255u) == 0u)
    debugPrintf("[gc524] BAD#%llu tid=%d ptr=%llx base=%llx obj=%llx sp=%llx x19=%llx x20=%llx lr=%llx -> skip mark entry\n",
                (unsigned long long)n, gettid_fake(),
                (unsigned long long)ptr, (unsigned long long)base,
                (unsigned long long)obj, (unsigned long long)spv,
                (unsigned long long)x19, (unsigned long long)x20,
                (unsigned long long)lr);
}
__attribute__((naked)) static void nx_tramp_gc524(void) {
  __asm__ volatile(
    "sub x8, x8, #0xd\n"
    "lsr x11, x8, #39\n"
    "cbnz x11, 1f\n"
    "ldr x8, [x8]\n"
    "cbz x8, 2f\n"
    "adrp x16, nx_gc524_loop10\n"
    "ldr x16, [x16, :lo12:nx_gc524_loop10]\n"
    "br x16\n"
    "2:\n"
    "sub x21, x21, #0x10\n"
    "adrp x16, nx_gc524_loopd78\n"
    "ldr x16, [x16, :lo12:nx_gc524_loopd78]\n"
    "br x16\n"
    "1:\n"
    "sub sp, sp, #0xb0\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "str x16, [sp, #128]\n"
    "str x17, [sp, #136]\n"
    "str x18, [sp, #144]\n"
    "str x30, [sp, #152]\n"
    "mov x0, x8\n"
    "mov x1, x10\n"
    "mov x2, x23\n"
    "mov x3, x21\n"
    "mov x4, x19\n"
    "mov x5, x20\n"
    "mov x6, x30\n"
    "bl nx_gc524_bad\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x10, x11, [sp, #80]\n"
    "ldp x12, x13, [sp, #96]\n"
    "ldp x14, x15, [sp, #112]\n"
    "ldr x16, [sp, #128]\n"
    "ldr x17, [sp, #136]\n"
    "ldr x18, [sp, #144]\n"
    "ldr x30, [sp, #152]\n"
    "add sp, sp, #0xb0\n"
    "sub x21, x21, #0x10\n"
    "adrp x16, nx_gc524_loopd78\n"
    "ldr x16, [x16, :lo12:nx_gc524_loopd78]\n"
    "br x16\n"
  );
}
static void nx_gc524_install(uintptr_t ib) {
  static const uint32_t exp[4] = { 0xd1003508u, 0xf9400108u, 0xb5fffe68u, 0xd10042b5u };
  nx_gc524_loop10  = ib + 0x2c56a10u;
  nx_gc524_loopd78 = ib + 0x2c56d78u;
  nx_rmw442_install_one(ib, 0x2c56a3cu, exp, (void *)nx_tramp_gc524, "gc524");
}

/* ---------------------------------------------------------------------------
 * Build #455: NULL pointer read in 0xe60258 (loaded resource object).
 *
 * runs/b454log (xdraw.log):
 *   [xd] desc=0x101 pc=libunity.so+0xe60348 far=0x12e esr=92000005
 *   x21 = 0x361c3d4d00 (the object just returned by [rmw450] done #21
 *         key=7e2510500000022), x19 = 0x361c3d9ac0
 *   [xd] ins-4  e60344  f9003bf3  str x19,[sp,#112]
 *   [xd] ins+0  e60348  3944b908  ldrb w8,[x8,#302]
 *   [x8] was loaded at 0xe60338 as [x21,#112]; it was 0, so the load
 *   faults at address 0x12e (302).  The faulting thread is the Unity Main
 *   Thread (tid 1750); the log says "unity_builtin_extra is corrupted!
 *   [Position out of bounds!]" right before, so the loaded object is
 *   incomplete.  Hook 0xe60338 (4 words) and replace the byte load: call
 *   nx_null455_byte(x21); if [x21+112] is NULL (or unreadable) return 0
 *   instead of faulting, then continue at 0xe6034c with w8 = byte.  Log
 *   [nul455] so the next run shows whether the base object is still bad.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_null455_cont;
__attribute__((used)) static uint64_t nx_null455_hits;
__attribute__((used, noinline)) static int nx_null455_byte(uint64_t obj) {
  uint64_t p = 0;
  if (obj && nx365_readable(obj + 112, 8))
    p = *(volatile uint64_t *)(uintptr_t)(obj + 112);
  if (p && nx365_readable(p + 302, 1))
    return (int)*(volatile uint8_t *)(uintptr_t)(p + 302);
  uint64_t n = ++nx_null455_hits;
  if (n <= 16 || (n & 255u) == 0)
    debugPrintf("[nul455] byte ptr NULL obj=0x%llx p=0x%llx -> 0\n",
                (unsigned long long)obj, (unsigned long long)p);
  return 0;
}
__attribute__((naked)) static void nx_tramp_null455(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x30, [sp, #64]\n"
    "mov x0, x21\n"
    "bl nx_null455_byte\n"
    "mov w9, w0\n"
    "ldr x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    /* replay the displaced words 0xe60338..0xe60344 minus the pointer load */
    "add x0, sp, #0x3a8\n"
    "add x1, x21, #0x3a0\n"
    "str x19, [sp, #112]\n"
    "mov w8, w9\n"
    "adrp x16, nx_null455_cont\n"
    "ldr x16, [x16, :lo12:nx_null455_cont]\n"
    "br x16\n"
  );
}
static void nx_null455_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xf9403aa8u, 0x910ea3e0u, 0x910e82a1u, 0xf9003bf3u };
  nx_null455_cont = ub + 0xe6034cu;
  nx_rmw442_install_one(ub, 0xe60338u, exp, (void *)nx_tramp_null455, "nul455");
}
/* ---------------------------------------------------------------------------
 * Build #458: archive-load diagnostics after f873c0 and why moving realloc
 * loses the copied bytes.
 *
 * #457 log ("black screen", bad-asset run like #455): resource-map vector is
 * intact ([rmw447] restored all grows), but 20 builtin loads fail
 * (Internal-ErrorShader/Soft.psd), 302 serialization-layout + 617 missing
 * scripts, 128 [ocfree], and rs457 shows fid=1/2/4 entries with arch=0 at
 * PRE-call time (f873c0 lazily opens them later, so that log cannot tell
 * whether the open failed).  Main thread waits normally on a pthread condvar
 * (NRO+0x91b72c = svcWaitProcessWideKeyAtomic); no crash, user stopped before
 * detector.  In healthy #456 the resource-map vector grew IN PLACE
 * (0x39c1515bb0 every grow); in #457 it MOVED inside the 64K page each grow
 * (0x41255c2db0..0x41255c4200) and the stock realloc path 0x122c048 left the
 * new buffer empty (only our #447 snapshot restore saved entries).
 *
 * Hooks:
 *  1) libunity+0xf853dc (after f873c0 returns entry x23/arch x0) logs
 *     [rs458pre] entry, arch, status [entry+24], aux [entry+16], path.
 *     Replays ldr x0,[x23]; mov x24,xzr; cbz x0,f85454; ldr w8,[x23,#24].
 *  2) libunity+0xf853f8 (after f91158 returns w0) logs [rs458] foundv,
 *     entry, arch, status, path, then replays the stock control flow:
 *     tbz w0,#0,f85450; ldr x9,[x23,#16]; cbz x9,f8547c; ldr x8,[x9].
 *  3) libunity+0x122eba4 (the memcpy inside the generic moving-realloc path
 *     122eaf4) logs [rea458] new, old, n (copy length) before memcpy; if a
 *     move really copies 0 bytes this names the cause of every other vector
 *     that loses data on a moving grow.
 * Diagnostic only; normal paths replay stock code.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_rs458_cont, nx_rs458_fail, nx_rs458_zero;
volatile uint64_t nx_rs456_cont;     /* legacy slot kept for other refs */
volatile uint64_t nx_rea458_cont, nx_rea458_memcpy;
__attribute__((used, noinline)) static void nx_rs458_pre(uint64_t ent, uint64_t path,
                                                          uint64_t caller) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 96u) return;
  uint64_t arch = 0; uint32_t st = 0; uint64_t aux = 0; int rok = 0;
  if (ent && nx365_readable(ent, 32)) {
    rok = 1;
    arch = *(volatile uint64_t *)(uintptr_t)ent;
    aux  = *(volatile uint64_t *)(uintptr_t)(ent + 16);
    st   = *(volatile uint32_t *)(uintptr_t)(ent + 24);
  }
  debugPrintf("[rs458pre] #%u ent=%p rok=%d arch=%p aux=%p st=%x path=%llx caller_off=%llx\n",
              k, (void *)(uintptr_t)ent, rok, (void *)(uintptr_t)arch,
              (void *)(uintptr_t)aux, st, (unsigned long long)path,
              (unsigned long long)(caller - (uint64_t)(uintptr_t)unity_mod.load_virtbase));
}
__attribute__((used, noinline)) static void nx_rs458_post(uint64_t found, uint64_t ent,
                                                          uint64_t path, uint64_t caller) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 96u) return;
  uint64_t arch = 0, aux = 0; uint32_t st = 0; int rok = 0;
  if (ent && nx365_readable(ent, 32)) {
    rok = 1;
    arch = *(volatile uint64_t *)(uintptr_t)ent;
    aux  = *(volatile uint64_t *)(uintptr_t)(ent + 16);
    st   = *(volatile uint32_t *)(uintptr_t)(ent + 24);
  }
  debugPrintf("[rs458] #%u foundv=%llu ent=%p rok=%d arch=%p aux=%p st=%x path=%llx caller_off=%llx\n",
              k, (unsigned long long)found, (void *)(uintptr_t)ent, rok,
              (void *)(uintptr_t)arch, (void *)(uintptr_t)aux, st,
              (unsigned long long)path,
              (unsigned long long)(caller - (uint64_t)(uintptr_t)unity_mod.load_virtbase));
}
__attribute__((used, noinline)) static void nx_rea458_entry(uint64_t newp, uint64_t oldp,
                                                            uint64_t n) {
  static unsigned k;
  if (newp == oldp || n == 0) {
    if (k < 96u)
      debugPrintf("[rea458] #%u MOVED new=%p old=%p copy_n=%llu %s\n",
                  ++k, (void *)(uintptr_t)newp, (void *)(uintptr_t)oldp,
                  (unsigned long long)n, n == 0 ? "ZERO-COPY" : "");
  } else if (k < 96u) {
    debugPrintf("[rea458] #%u moved new=%p old=%p copy_n=%llu\n", ++k,
                (void *)(uintptr_t)newp, (void *)(uintptr_t)oldp,
                (unsigned long long)n);
  }
}
__attribute__((naked)) static void nx_tramp_rs458_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x0, x23\n"                  /* x23 = entry from f873c0 */
    "mov x1, x22\n"                  /* x22 = pathID */
    "ldr x2, [sp, #64]\n"            /* saved caller lr of f8537c */
    "bl nx_rs458_pre\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "ldr x0, [x23]\n"                /* stock f853dc */
    "mov x24, xzr\n"                 /* stock f853e0 */
    "cbz x0, .Lrs458_pre_fail\n"     /* stock f853e4 -> f85454 */
    "ldr w8, [x23, #24]\n"           /* stock f853e8 */
    "adrp x16, nx_rs458_cont\n"
    "ldr x16, [x16, :lo12:nx_rs458_cont]\n"
    "br x16\n"
    ".Lrs458_pre_fail:\n"
    "adrp x16, nx_rs458_fail\n"
    "ldr x16, [x16, :lo12:nx_rs458_fail]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_rs458_post(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x1, x23\n"                  /* helper arg1 = entry */
    "mov x2, x22\n"                  /* helper arg2 = pathID */
    "ldr x3, [sp, #64]\n"            /* saved caller lr of f8537c */
    "bl nx_rs458_post\n"             /* x0 = foundv */
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "tst w0, #1\n"
    "b.eq .Lrs458_post_fail\n"       /* stock f853f8 tbz -> f85450 */
    "ldr x9, [x23, #16]\n"           /* stock f853fc */
    "cbz x9, .Lrs458_post_zero\n"    /* stock f85400 -> f8547c */
    "ldr x8, [x9]\n"                 /* stock f85404 */
    "adrp x16, nx_rs458_cont\n"
    "ldr x16, [x16, :lo12:nx_rs458_cont]\n"
    "br x16\n"                       /* -> f85408 */
    ".Lrs458_post_fail:\n"
    "adrp x16, nx_rs458_fail\n"
    "ldr x16, [x16, :lo12:nx_rs458_fail]\n"
    "br x16\n"                       /* -> f85450 */
    ".Lrs458_post_zero:\n"
    "adrp x16, nx_rs458_zero\n"
    "ldr x16, [x16, :lo12:nx_rs458_zero]\n"
    "br x16\n"                       /* -> f8547c */
  );
}
__attribute__((naked)) static void nx_tramp_rea458(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x0, x24\n"                  /* dst = new block */
    /* x1 already old block, x2 copy length */
    "bl nx_rea458_entry\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "mov x0, x24\n"                  /* stock 122eba4 */
    "adrp x16, nx_rea458_memcpy\n"
    "ldr x16, [x16, :lo12:nx_rea458_memcpy]\n"
    "blr x16\n"                      /* stock 122eba8 bl memcpy */
    "and x2, x21, #0xffff\n"         /* stock 122ebac */
    "mov x0, x23\n"                  /* stock 122ebb0 */
    "adrp x16, nx_rea458_cont\n"
    "ldr x16, [x16, :lo12:nx_rea458_cont]\n"
    "br x16\n"                       /* -> 122ebb4 */
  );
}
/* ---------------------------------------------------------------------------
 * Build #460: why the fid=2 archive never opens on bad runs.
 *
 * #459 log ("black screen", no creport, 0 OVERLAP, 0 corrupted): at lookup
 * #7 (fid=2, path=11) [rs458pre] sees ent=[entry] arch=0x0, and NO apk I/O
 * follows; every later lookup #23..#96 also has arch=0, so f853dc takes the
 * "no archive" fail branch -> 456 missing scripts, 203 layout errors,
 * 20 builtin resource fails.  In healthy #456 and in #458 the same #7 call
 * opens base.apk (30-byte read @ 610055383 + directory reads) and arch is
 * non-zero afterwards.  f873c0(pm, fid) returns slot at [pm+8]+fid*32 when
 * [slot] != 0; else allocates (0x178) a new archive object and opens it.
 *
 * Hooks (diagnostic only, all replay stock words):
 *  1) 0xf873c0 entry:  log pm, fid, slot, [slot] (was the slot already
 *     present before this call?).
 *  2) 0xf877b0 return: log slot, [slot], [slot+16], [slot+24] (arch/aux/status
 *     the caller is about to receive).
 * #461: the 0xf87670 status-6 hook is removed. Its 4-word patch covered
 * 0xf8767c, which is a real branch target (`cbz w0,0xf8767c` on the successful
 * open path); the literal word of the trampoline pointer executed there and
 * faulted (xdraw.log: pc/far libunity+0xf8767c, esr 0x02000000). The status
 * value is still visible in the return hook's st= field.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_arc460_cont, nx_arc460_ret_cont;
__attribute__((used, noinline)) static void nx_arc460_pre(uint64_t pm, uint64_t fid) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 160u && (k & 63u) != 0) return;
  uint64_t base = 0, slot = 0, s0 = 0; int rok = 0;
  if (pm && nx365_readable(pm + 8, 8))
    base = *(volatile uint64_t *)(uintptr_t)(pm + 8);
  if (base) {
    slot = base + (uint64_t)((int64_t)(int32_t)fid * 32);
    if (nx365_readable(slot, 32)) {
      rok = 1;
      s0 = *(volatile uint64_t *)(uintptr_t)slot;
    }
  }
  uint64_t vt = 0, m48 = 0;
  if (pm && nx365_readable(pm, 8)) {
    vt = *(volatile uint64_t *)(uintptr_t)pm;
    if (vt && nx365_readable(vt + 48, 8))
      m48 = *(volatile uint64_t *)(uintptr_t)(vt + 48);
  }
  debugPrintf("[arc460] #%u enter pm=%p fid=%d base=%p slot=%p rok=%d s0=%p vt=%p m48=%p\n",
              k, (void *)(uintptr_t)pm, (int)(int32_t)fid, (void *)(uintptr_t)base,
              (void *)(uintptr_t)slot, rok, (void *)(uintptr_t)s0,
              (void *)(uintptr_t)vt, (void *)(uintptr_t)m48);
}
__attribute__((used, noinline)) static void nx_arc460_ret(uint64_t slot) {
  static unsigned rn;
  unsigned rk = ++rn;
  if (rk > 160u && (rk & 1023u) != 0u) return;
  uint64_t a = 0, x = 0; uint32_t st = 0; int rok = 0;
  if (slot && nx365_readable(slot, 32)) {
    rok = 1;
    a  = *(volatile uint64_t *)(uintptr_t)slot;
    x  = *(volatile uint64_t *)(uintptr_t)(slot + 16);
    st = *(volatile uint32_t *)(uintptr_t)(slot + 24);
  }
  debugPrintf("[arc460] ret slot=%p rok=%d arch=%p aux=%p st=%x\n",
              (void *)(uintptr_t)slot, rok, (void *)(uintptr_t)a,
              (void *)(uintptr_t)x, st);
}
__attribute__((naked)) static void nx_tramp_arc460_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "bl nx_arc460_pre\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "sub sp, sp, #0x1b0\n"
    "stp x29, x30, [sp, #336]\n"
    "stp x28, x27, [sp, #352]\n"
    "stp x26, x25, [sp, #368]\n"
    "adrp x16, nx_arc460_cont\n"
    "ldr x16, [x16, :lo12:nx_arc460_cont]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_arc460_ret(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x0, x19\n"
    "bl nx_arc460_ret\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "mov x0, x19\n"
    "ldp x20, x19, [sp, #416]\n"
    "ldp x22, x21, [sp, #400]\n"
    "ldp x24, x23, [sp, #384]\n"
    "adrp x16, nx_arc460_ret_cont\n"
    "ldr x16, [x16, :lo12:nx_arc460_ret_cont]\n"
    "br x16\n"
  );
}
/* ---------------------------------------------------------------------------
 * Build #463: why does f8ec60 (file/archive open) return status 0 for fid=2?
 * #462 log: fid=0 open works (f8ec60 returns nonzero -> arch set); fid=2
 * f873c0 returns slot with arch=0, st=0 and NO base.apk I/O follows, so
 * f8ec60 (called at f87630) returned 0 before touching any file.  Log its
 * entry (archive obj, path string {ptr,len} at x1, x3) and its exit value
 * (w19 at f8f024) for the first 48 calls.
 * Diagnostic only: trampolines replay stock words and continue.
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_fe463_entry_cont, nx_fe463_ret_cont;
__attribute__((used, noinline)) static void nx_fe463_pre(uint64_t arc, uint64_t sv,
                                                         uint64_t a2, uint64_t a3) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 48u) return;
  char path[64];
  path[0] = 0;
  uint64_t sp = 0, sl = 0;
  if (sv && nx365_readable(sv, 16)) {
    sp = *(volatile uint64_t *)(uintptr_t)sv;
    sl = *(volatile uint64_t *)(uintptr_t)(sv + 8);
    uint64_t l = sl > 63u ? 63u : sl;
    if (sp && l && nx365_readable(sp, l)) {
      for (uint64_t i = 0; i < l; i++)
        path[i] = *(volatile char *)(uintptr_t)(sp + i);
      path[l] = 0;
    }
  }
  debugPrintf("[fe463] #%u enter arc=%p sv=%p sptr=%p slen=%llu x3=%llx '%s'\n",
              k, (void *)(uintptr_t)arc, (void *)(uintptr_t)sv,
              (void *)(uintptr_t)sp, (unsigned long long)sl,
              (unsigned long long)a3, path);
}
__attribute__((used, noinline)) static void nx_fe463_ret(uint64_t w19) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 48u) return;
  debugPrintf("[fe463] #%u ret w19=%d\n", k, (int)(int32_t)w19);
}
__attribute__((naked)) static void nx_tramp_fe463_pre(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x30, [sp, #64]\n"
    "bl nx_fe463_pre\n"
    "ldr x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "sub sp, sp, #0x160\n"
    "stp x29, x30, [sp, #256]\n"
    "stp x28, x27, [sp, #272]\n"
    "stp x26, x25, [sp, #288]\n"
    "stp x24, x23, [sp, #304]\n"
    "adrp x16, nx_fe463_entry_cont\n"
    "ldr x16, [x16, :lo12:nx_fe463_entry_cont]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_fe463_ret(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x30, [sp, #64]\n"
    "mov x0, x19\n"
    "bl nx_fe463_ret\n"
    "ldr x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "mov w0, w19\n"
    "ldp x20, x19, [sp, #336]\n"
    "ldp x22, x21, [sp, #320]\n"
    "ldp x24, x23, [sp, #304]\n"
    "adrp x16, nx_fe463_ret_cont\n"
    "ldr x16, [x16, :lo12:nx_fe463_ret_cont]\n"
    "br x16\n"
  );
}
static void nx_arc460_install(uintptr_t ub) {
  static const uint32_t exp_enter[4] = { 0xd106c3ffu, 0xa9157bfdu, 0xa9166ffcu, 0xa91767fau };
  static const uint32_t exp_ret[4]   = { 0xaa1303e0u, 0xa95a4ff4u, 0xa95957f6u, 0xa9585ff8u };
  static const uint32_t exp_fe[4]    = { 0xd10583ffu, 0xa9107bfdu, 0xa9116ffcu, 0xa91267fau };
  static const uint32_t exp_fer[4]   = { 0x2a1303e0u, 0xa9554ff4u, 0xa95457f6u, 0xa9535ff8u };
  nx_arc460_cont     = ub + 0xf873d0u;
  nx_arc460_ret_cont = ub + 0xf877c0u;
  nx_rmw442_install_one(ub, 0xf873c0u, exp_enter, (void *)nx_tramp_arc460_pre, "arc460-enter");
  nx_rmw442_install_one(ub, 0xf877b0u, exp_ret, (void *)nx_tramp_arc460_ret, "arc460-ret");
  nx_fe463_entry_cont = ub + 0xf8ec74u;
  nx_fe463_ret_cont   = ub + 0xf8f034u;
  nx_rmw442_install_one(ub, 0xf8ec60u, exp_fe, (void *)nx_tramp_fe463_pre, "fe463-enter");
  nx_rmw442_install_one(ub, 0xf8f024u, exp_fer, (void *)nx_tramp_fe463_ret, "fe463-ret");
}
/* #467: dump the ObjectInfo/data at the layout-mismatch warning helper
 * (libunity+0xf91bcc). Reads 56 vs expected 2364: decide whether the data at
 * the object offset is garbage or the runtime layout is short. */
volatile uint64_t nx_lay467_cont;
__attribute__((used, noinline)) static void nx_lay467_pre(uint64_t ty, uint64_t expect,
    uint64_t read, uint64_t reader, uint64_t obj, uint64_t x25, uint64_t file,
    uint64_t x23) {
  static unsigned n;
  static int once;
  unsigned k = ++n;
  if (k > 8u) return;
  uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0, t6 = 0, t7 = 0;
  if (ty && nx365_readable(ty, 0x40)) {
    t0 = *(volatile uint64_t *)(uintptr_t)ty;
    t1 = *(volatile uint64_t *)(uintptr_t)(ty + 8);
    t2 = *(volatile uint64_t *)(uintptr_t)(ty + 16);
    t3 = *(volatile uint64_t *)(uintptr_t)(ty + 24);
    t4 = *(volatile uint64_t *)(uintptr_t)(ty + 32);
    t5 = *(volatile uint64_t *)(uintptr_t)(ty + 40);
    t6 = *(volatile uint64_t *)(uintptr_t)(ty + 48);
    t7 = *(volatile uint64_t *)(uintptr_t)(ty + 56);
  }
  uint64_t off = 0, size = 0;
  uint32_t tidx = 0;
  if (obj && nx365_readable(obj + 8, 16)) {
    off = *(volatile uint64_t *)(uintptr_t)(obj + 8);
    size = *(volatile uint32_t *)(uintptr_t)(obj + 16);
    tidx = *(volatile uint32_t *)(uintptr_t)(obj + 20);
  }
  uint64_t f5 = 0, types = 0, fsize = 0;
  if (file && nx365_readable(file, 0x60)) {
    f5 = *(volatile uint64_t *)(uintptr_t)(file + 0x50);
    types = *(volatile uint64_t *)(uintptr_t)file;
    fsize = *(volatile uint64_t *)(uintptr_t)(file + 0x10);
  }
  if (!once) {
    once = 1;
    debugPrintf("[lay467] FILE %p:", (void *)(uintptr_t)file);
    if (file && nx365_readable(file, 0x60)) {
      for (int i = 0; i < 12; i++)
        debugPrintf(" %llx", (unsigned long long)*(volatile uint64_t *)(uintptr_t)(file + i * 8));
    }
    debugPrintf("\n");
    if (types && nx365_readable(types + tidx * 0xe8, 0xe8)) {
      uint64_t e = types + tidx * 0xe8;
      debugPrintf("[lay467] TYPEENT tidx=%u @%p:", tidx, (void *)(uintptr_t)e);
      for (int i = 0; i < 12; i++)
        debugPrintf(" %llx", (unsigned long long)*(volatile uint64_t *)(uintptr_t)(e + i * 8));
      debugPrintf("\n");
    } else {
      debugPrintf("[lay467] TYPEENT unreadable types=%p tidx=%u\n",
                  (void *)(uintptr_t)types, tidx);
    }
  }
  int r1 = 0, r2 = 0;
  uint32_t d1[8] = {0}, d2[8] = {0};
  uint64_t p1 = x23 + x25, p2 = x25;
  if (p1 && nx365_readable(p1, 32)) {
    r1 = 1;
    for (int i = 0; i < 8; i++) d1[i] = *(volatile uint32_t *)(uintptr_t)(p1 + i * 4);
  }
  if (p2 && nx365_readable(p2, 32)) {
    r2 = 1;
    for (int i = 0; i < 8; i++) d2[i] = *(volatile uint32_t *)(uintptr_t)(p2 + i * 4);
  }
  int full = p1 && size && nx365_readable(p1, (size_t)size);
  /* #485: name the type entry's runtime-layout pointer (+0x30) and dump the
   * layout object's first 4 qwords, so a fallback can be told from a short
   * layout. */
  uint64_t ent30 = 0, ent38 = 0, l0 = 0, l1 = 0, l2 = 0, l3 = 0;
  if (types && tidx < 65536u && nx365_readable(types + (uint64_t)tidx * 0xe8u + 0x30u, 16)) {
    ent30 = *(volatile uint64_t *)(uintptr_t)(types + (uint64_t)tidx * 0xe8u + 0x30u);
    ent38 = *(volatile uint64_t *)(uintptr_t)(types + (uint64_t)tidx * 0xe8u + 0x38u);
    if (ent30 && nx365_readable(ent30, 32)) {
      l0 = *(volatile uint64_t *)(uintptr_t)ent30;
      l1 = *(volatile uint64_t *)(uintptr_t)(ent30 + 8);
      l2 = *(volatile uint64_t *)(uintptr_t)(ent30 + 16);
      l3 = *(volatile uint64_t *)(uintptr_t)(ent30 + 24);
    }
  }
  /* #473: name the type descriptor that the reader fell back to. */
  char tname[40] = "?";
  if (ty && t1 && nx365_readable(t1, 1)) {
    size_t j = 0;
    for (; j < sizeof(tname) - 1; j++) {
      char c = *(volatile char *)(uintptr_t)(t1 + j);
      if (!c) break;
      tname[j] = (c >= 32 && c < 127) ? c : '.';
    }
    tname[j] = 0;
  }
  debugPrintf("[lay4672] #%u ty=%p tname=\"%s\" t=[%llx,%llx,%llx,%llx,%llx,%llx,%llx] ent30=%llx ent38=%llx lay=[%llx,%llx,%llx,%llx] exp=%llu read=%llu tidx=%u off=%llu size=%llu ftypes=%p f+50=%llx f+10=%llx x25=%llx x23=%llx p1=%p r1=%d full=%d d1=[%08x %08x %08x %08x %08x %08x %08x %08x] p2=%p r2=%d d2=[%08x %08x %08x %08x]\n",
              k, (void *)(uintptr_t)ty, tname,
              (unsigned long long)t0, (unsigned long long)t1,
              (unsigned long long)t2, (unsigned long long)t3,
              (unsigned long long)t4, (unsigned long long)t5,
              (unsigned long long)t6,
              (unsigned long long)ent30, (unsigned long long)ent38,
              (unsigned long long)l0, (unsigned long long)l1,
              (unsigned long long)l2, (unsigned long long)l3,
              (unsigned long long)expect, (unsigned long long)read, tidx,
              (unsigned long long)off, (unsigned long long)size,
              (void *)(uintptr_t)types, (unsigned long long)f5,
              (unsigned long long)fsize, (unsigned long long)x25,
              (unsigned long long)x23, (void *)(uintptr_t)p1, r1, full,
              d1[0], d1[1], d1[2], d1[3], d1[4], d1[5], d1[6], d1[7],
              (void *)(uintptr_t)p2, r2, d2[0], d2[1], d2[2], d2[3]);
}
__attribute__((naked)) static void nx_tramp_lay467(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x30, [sp, #64]\n"
    "mov x4, x22\n"
    "mov x5, x25\n"
    "mov x6, x21\n"
    "mov x7, x23\n"
    "bl nx_lay467_pre\n"
    "ldr x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "sub sp, sp, #0x120\n"
    "str x29, [sp, #224]\n"
    "stp x30, x23, [sp, #240]\n"
    "stp x22, x21, [sp, #256]\n"
    "adrp x16, nx_lay467_cont\n"
    "ldr x16, [x16, :lo12:nx_lay467_cont]\n"
    "br x16\n"
  );
}
static void nx_lay467_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd10483ffu, 0xf90073fdu, 0xa90f5ffeu, 0xa91057f6u };
  nx_lay467_cont = ub + 0xf91bdcu;
  nx_rmw442_install_one(ub, 0xf91bccu, exp, (void *)nx_tramp_lay467, "lay467");
}
/* #469: name/length of the file-path key and the resolved path used by
 * f873c0 (archive open for a fileID), at libunity+0xf875d4.  #468 showed all
 * resource fids except 0/4 open "/switch/aota/base.apk/assets/bin/Data/" and
 * fail with w19=6; log the key from the pm vtable (x1=fid) and the map result
 * to see whether the fid name or the path map is empty. */
volatile uint64_t nx_lay469_cont;
static void nx_lay469_str(char *out, size_t cap, uint64_t ptr, uint64_t len) {
  size_t j = 0;
  if (ptr && len && nx365_readable(ptr, (size_t)len)) {
    uint64_t l = len > 160u ? 160u : len;
    for (uint64_t i = 0; i < l; i++) {
      char c = *(volatile char *)(uintptr_t)(ptr + i);
      if (!c) break;
      if (j + 1 < cap) out[j++] = (c >= 32 && c < 127) ? c : '.';
    }
  }
  out[j] = 0;
}
__attribute__((used, noinline)) static void nx_lay469_pre(uint64_t csp) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 40u) return;
  uint64_t fid = 0;
  if (nx365_readable(csp + 172, 4)) fid = *(volatile uint32_t *)(uintptr_t)(csp + 172);
  uint64_t kptr = 0, klen = 0;
  if (nx365_readable(csp + 0x98, 16)) {
    kptr = *(volatile uint64_t *)(uintptr_t)(csp + 0x98);
    klen = *(volatile uint64_t *)(uintptr_t)(csp + 0xa0);
  }
  char key[100]; key[0] = 0;
  nx_lay469_str(key, sizeof key, kptr, klen);
  uint64_t rptr = 0, rlen = 0;
  if (nx365_readable(csp + 0xf8, 24)) {
    uint8_t fl = *(volatile uint8_t *)(uintptr_t)(csp + 0xf8);
    if (fl & 1u) {
      rptr = *(volatile uint64_t *)(uintptr_t)(csp + 0xf8);
      rlen = *(volatile uint64_t *)(uintptr_t)(csp + 0x100);
    } else {
      rptr = csp + 0xf9;
      rlen = (uint64_t)(fl >> 1);
    }
  }
  char res[100]; res[0] = 0;
  nx_lay469_str(res, sizeof res, rptr, rlen);
  debugPrintf("[lay469] #%u fid=%llu key=\"%s\" klen=%llu res=\"%s\" rlen=%llu\n",
              k, (unsigned long long)fid, key, (unsigned long long)klen,
              res, (unsigned long long)rlen);
}
__attribute__((naked)) static void nx_tramp_lay469(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x30, [sp, #64]\n"
    "add x0, sp, #80\n"
    "bl nx_lay469_pre\n"
    "ldr x30, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "ldrb w8, [sp, #279]\n"
    "ldr x9, [sp, #248]\n"
    "add x10, sp, #0xf8\n"
    "ldr x11, [sp, #264]\n"
    "adrp x16, nx_lay469_cont\n"
    "ldr x16, [x16, :lo12:nx_lay469_cont]\n"
    "br x16\n"
  );
}
static void nx_lay469_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0x39445fe8u, 0xf9407fe9u, 0x9103e3eau, 0xf94087ebu };
  nx_lay469_cont = ub + 0xf875e4u;
  nx_rmw442_install_one(ub, 0xf875d4u, exp, (void *)nx_tramp_lay469, "lay469");
}
/* #470: #469 showed the pm vtable+48 (f8d7a0) returns a 31-zero string for
 * fids 1/2/3 (valid names only for fid 0 and 4).  f8d7a0 copies the 40-byte
 * string at [pm+520] + fid*40 (flag byte +31: >=0x40 long -> ptr[0], len[16];
 * else short len = 31-flag, data inline).  Log that table entry per call and
 * every add-name call f8d614 (name arg x1, flag w2) to see if the names were
 * never registered or got zeroed later. */
static void nx_str40(char *out, size_t cap, uint64_t e) {
  out[0] = 0;
  if (!e || !nx365_readable(e, 40)) return;
  uint8_t fl = *(volatile uint8_t *)(uintptr_t)(e + 31);
  uint64_t ptr, len;
  if (fl >= 0x40u) {
    ptr = *(volatile uint64_t *)(uintptr_t)e;
    len = *(volatile uint64_t *)(uintptr_t)(e + 16);
  } else {
    ptr = e;
    len = (uint64_t)(31u - fl);
  }
  nx_lay469_str(out, cap, ptr, len);
}
static void nx_hex40(char *out, uint64_t e) {
  static const char hx[] = "0123456789abcdef";
  if (!e || !nx365_readable(e, 40)) { out[0] = 0; return; }
  for (int i = 0; i < 40; i++) {
    uint8_t b = *(volatile uint8_t *)(uintptr_t)(e + (uint64_t)i);
    out[i * 2] = hx[b >> 4];
    out[i * 2 + 1] = hx[b & 15];
  }
  out[80] = 0;
}
__attribute__((used, noinline)) static void nx_lay470_pre(uint64_t pm, uint64_t fid) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 16u) return;
  uint64_t tab = 0, c536 = 0, c544 = 0, slots = 0, n24 = 0;
  if (pm && nx365_readable(pm + 24, 8)) {
    slots = *(volatile uint64_t *)(uintptr_t)(pm + 8);
    n24 = *(volatile uint64_t *)(uintptr_t)(pm + 24);
  }
  if (pm && nx365_readable(pm + 544, 8)) {
    tab = *(volatile uint64_t *)(uintptr_t)(pm + 520);
    c536 = *(volatile uint64_t *)(uintptr_t)(pm + 536);
    c544 = *(volatile uint64_t *)(uintptr_t)(pm + 544);
  }
  uint64_t e = tab + fid * 40u;
  char nm[80]; nm[0] = 0;
  if (tab) nx_str40(nm, sizeof nm, e);
  static char hx[81]; hx[0] = 0;
  if (k <= 8u && tab) nx_hex40(hx, e);
  debugPrintf("[lay470] #%u pm=%p fid=%llu tab=%p c536=%llu c544=%llu slots=%p n24=%llu e=%p str=\"%s\" h=%s\n",
              k, (void *)(uintptr_t)pm, (unsigned long long)fid,
              (void *)(uintptr_t)tab, (unsigned long long)c536,
              (unsigned long long)c544, (void *)(uintptr_t)slots,
              (unsigned long long)n24, (void *)(uintptr_t)(tab ? e : 0),
              nm, hx);
}
/* #471: f8d7a0 gets the 40-byte string return slot in x8 (see f8d7b4
 * `mov x19, x8`, then `strh w9, [x19, #32]`).  #470 did not save x8 around
 * the helper call, so the first call wrote through an ASCII-scratch pointer
 * (far=0x3030303030303050).  Save/restore x8 (and x9-x15 are not live). */
__attribute__((naked)) static void nx_tramp_lay470(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x8, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "ldr x0, [sp, #0]\n"
    "ldr x1, [sp, #8]\n"
    "bl nx_lay470_pre\n"
    "ldr x30, [sp, #80]\n"
    "ldr x8, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "sub sp, sp, #0x50\n"
    "str x30, [sp, #48]\n"
    "stp x20, x19, [sp, #64]\n"
    "mrs x20, tpidr_el0\n"
    "adrp x16, nx_lay470_cont\n"
    "ldr x16, [x16, :lo12:nx_lay470_cont]\n"
    "br x16\n"
  );
}
volatile uint64_t nx_lay470_cont;
static void nx_lay470_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd10143ffu, 0xf9001bfeu, 0xa9044ff4u, 0xd53bd054u };
  nx_lay470_cont = ub + 0xf8d7b0u;
  nx_rmw442_install_one(ub, 0xf8d7a0u, exp, (void *)nx_tramp_lay470, "lay470");
}
__attribute__((used, noinline)) static void nx_lay470_add(uint64_t pm, uint64_t strp, uint64_t w2) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 64u) return;
  char nm[80]; nm[0] = 0;
  /* x1 at f8d614 is a std::string_view {ptr,len}: 7f8304 `ldp x1,x2,[x0]`. */
  uint64_t sp_ptr = 0, sp_len = 0;
  if (strp && nx365_readable(strp, 16)) {
    sp_ptr = *(volatile uint64_t *)(uintptr_t)strp;
    sp_len = *(volatile uint64_t *)(uintptr_t)(strp + 8);
    if (sp_len > 63u) sp_len = 63u;
    nx_lay469_str(nm, sizeof nm, sp_ptr, sp_len);
  }
  uint64_t tab = 0, c536 = 0, c544 = 0, slots = 0, n24 = 0;
  if (pm && nx365_readable(pm + 24, 8)) {
    slots = *(volatile uint64_t *)(uintptr_t)(pm + 8);
    n24 = *(volatile uint64_t *)(uintptr_t)(pm + 24);
  }
  if (pm && nx365_readable(pm + 544, 8)) {
    tab = *(volatile uint64_t *)(uintptr_t)(pm + 520);
    c536 = *(volatile uint64_t *)(uintptr_t)(pm + 536);
    c544 = *(volatile uint64_t *)(uintptr_t)(pm + 544);
  }
  debugPrintf("[lay470a] #%u pm=%p strp=%p sv=%p/%llu name=\"%s\" w2=%llu tab=%p c536=%llu c544=%llu slots=%p n24=%llu\n",
              k, (void *)(uintptr_t)pm, (void *)(uintptr_t)strp,
              (void *)(uintptr_t)sp_ptr, (unsigned long long)sp_len, nm,
              (unsigned long long)w2, (void *)(uintptr_t)tab,
              (unsigned long long)c536, (unsigned long long)c544,
              (void *)(uintptr_t)slots, (unsigned long long)n24);
}
__attribute__((naked)) static void nx_tramp_lay470_add(void) {
  __asm__ volatile(
    "sub sp, sp, #96\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "str x8, [sp, #64]\n"
    "str x30, [sp, #80]\n"
    "ldr x0, [sp, #0]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x2, [sp, #16]\n"
    "bl nx_lay470_add\n"
    "ldr x30, [sp, #80]\n"
    "ldr x8, [sp, #64]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #96\n"
    "sub sp, sp, #0x80\n"
    "str x30, [sp, #80]\n"
    "stp x22, x21, [sp, #96]\n"
    "stp x20, x19, [sp, #112]\n"
    "adrp x16, nx_lay470_add_cont\n"
    "ldr x16, [x16, :lo12:nx_lay470_add_cont]\n"
    "br x16\n"
  );
}
volatile uint64_t nx_lay470_add_cont;
static void nx_lay470_add_install(uintptr_t ub) {
  static const uint32_t exp[4] = { 0xd10203ffu, 0xf9002bfeu, 0xa90657f6u, 0xa9074ff4u };
  nx_lay470_add_cont = ub + 0xf8d624u;
  nx_rmw442_install_one(ub, 0xf8d614u, exp, (void *)nx_tramp_lay470_add, "lay470a");
}
/* ---------------------------------------------------------------------------
 * Build #506: trace the persistent-manager lookup that fails with
 * foundv=0 (caller f84830: fid=2 path=0x100000001/1) while good runs never
 * call it during the Bloom batch.  f846ac(pm,key,flags) does:
 *   f84c18(pm,key,flags) -> cached object?  if 0:
 *   f95820([pm+0x80], key, out) -> {fid,path}
 *   f8537c(pm, fid, path, flags) -> archive lookup (logged by rs458)
 * Log the key at entry, the cache result, and the {fid,path} that f95820
 * returns, with the preload-table range fields (+132/+136/+140).
 * ------------------------------------------------------------------------- */
volatile uint64_t nx_ly506_skip;
volatile uint64_t nx_ly506_cont_f8;
volatile uint64_t nx_ly506_cont_18;
volatile uint64_t nx_ly506_cont_ac;
volatile uint64_t nx_ly509_pk_cont;
__attribute__((used, noinline)) static void nx_ly506_entry(uint64_t pm, uint64_t key,
    uint64_t flags, uint64_t lr, uint64_t fp) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 160u && (k & 31u) != 0u) return;
  uint64_t tbl = 0, t132 = 0, t136 = 0, t140 = 0;
  if (pm && nx365_readable(pm + 0x80, 8)) {
    tbl = *(volatile uint64_t *)(uintptr_t)(pm + 0x80);
    if (tbl && nx365_readable(tbl + 132, 12)) {
      t132 = *(volatile uint32_t *)(uintptr_t)(tbl + 132);
      t136 = *(volatile uint32_t *)(uintptr_t)(tbl + 136);
      t140 = *(volatile uint32_t *)(uintptr_t)(tbl + 140);
    }
  }
  char sb[40]; int sl = 0;
  if (key && nx365_readable(key, 32)) {
    const unsigned char *p = (const unsigned char *)(uintptr_t)key;
    for (int i = 0; i < 31; i++) {
      unsigned char c = p[i];
      if (c >= 0x20 && c < 0x7f) sb[sl++] = (char)c;
      else break;
    }
  }
  sb[sl] = 0;
  /* #509: return address in the caller of f62ab0/f846ac (the reader that
   * asks for this key), from the frame pointer chain. */
  uint64_t c1 = 0, c2 = 0;
  if (fp && nx365_readable(fp, 16)) {
    uint64_t prev = *(volatile uint64_t *)(uintptr_t)fp;
    c1 = *(volatile uint64_t *)(uintptr_t)(fp + 8);
    if (prev && nx365_readable(prev, 16))
      c2 = *(volatile uint64_t *)(uintptr_t)(prev + 8);
  }
  debugPrintf("[ly506] #%u entry pm=%p key=%llx flags=%llx lr=%llx tbl=%p rng=%llx..%llx t140=%llx c1=%llx c2=%llx s=\"%s\"\n",
              k, (void *)(uintptr_t)pm, (unsigned long long)key,
              (unsigned long long)flags, (unsigned long long)lr,
              (void *)(uintptr_t)tbl, (unsigned long long)t132,
              (unsigned long long)t136, (unsigned long long)t140,
              (unsigned long long)c1, (unsigned long long)c2, sb);
}
__attribute__((naked)) static void nx_tramp_ly506_entry(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x29, x30, [sp, #48]\n"
    "mov x3, x30\n"
    "mov x4, x29\n"
    "ldr w2, [sp, #16]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x0, [sp, #0]\n"
    "bl nx_ly506_entry\n"
    "ldp x29, x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "sub sp, sp, #0x90\n"
    "stp x30, x25, [sp, #80]\n"
    "stp x24, x23, [sp, #96]\n"
    "stp x22, x21, [sp, #112]\n"
    "adrp x16, nx_ly506_cont_ac\n"
    "ldr x16, [x16, :lo12:nx_ly506_cont_ac]\n"
    "br x16\n"
  );
}
__attribute__((used, noinline)) static void nx_ly506_cache(uint64_t val, uint64_t key,
    uint64_t pm) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 160u && (k & 31u) != 0u) return;
  debugPrintf("[ly506] cache #%u key=%llx pm=%p -> %p\n", k,
              (unsigned long long)key, (void *)(uintptr_t)pm,
              (void *)(uintptr_t)val);
}
__attribute__((naked)) static void nx_tramp_ly506_cache(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x0, x0\n"
    "mov x1, x22\n"
    "mov x2, x19\n"
    "bl nx_ly506_cache\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "mov x23, x0\n"
    "cbnz x0, .Lly506_cskip\n"
    "ldr x0, [x19, #128]\n"
    "add x2, sp, #0x20\n"
    "adrp x16, nx_ly506_cont_f8\n"
    "ldr x16, [x16, :lo12:nx_ly506_cont_f8]\n"
    "br x16\n"
    ".Lly506_cskip:\n"
    "adrp x16, nx_ly506_skip\n"
    "ldr x16, [x16, :lo12:nx_ly506_skip]\n"
    "br x16\n"
  );
}
__attribute__((used, noinline)) static void nx_ly506_out(uint64_t orig_sp, uint64_t ret,
    uint64_t pm, uint64_t key, uint64_t flags, uint64_t *obj_out) {
  static unsigned n, nretry;
  unsigned k = ++n;
  *obj_out = 0;
  uint64_t fid = 0, mid = 0, path = 0;
  if (nx365_readable(orig_sp + 32, 16)) {
    fid = *(volatile uint32_t *)(uintptr_t)(orig_sp + 32);
    mid = *(volatile uint32_t *)(uintptr_t)(orig_sp + 36);
    path = *(volatile uint64_t *)(uintptr_t)(orig_sp + 40);
  }
  if (k <= 160u || (k & 31u) == 0u)
    debugPrintf("[ly506] out #%u ret=%llu fid=%llu mid=%llx path=%llx\n", k,
                (unsigned long long)ret, (unsigned long long)fid,
                (unsigned long long)mid, (unsigned long long)path);
  /* #511: #510 (bad mode, same as #503/#504) fails the very first
   * non-zero persistent-key lookup during the frame-0 Bloom read: key
   * 7e2510500002030 -> map result fid=2 path=0x100000001, then f8537c
   * lookup fails (foundv=0), Unity keeps the fallback MonoBehaviour layout
   * and the object read is short (52/164) -> 24 SHORT / 316 layout errors /
   * crash libil2cpp+0x5bc5bbc.  In good #509 the same key never reaches the
   * map lookup there: f84c18 already returns the cached object (later at
   * line 13460 -> 0x1014120100), and foundv=0 is zero for the whole run.
   * All bad results seen in #503/#504/#510 are path=0x100000001 or 1 with
   * fid=2.  Retry cache + map lookup for a short time: if the other loader
   * thread catches up, use the corrected location / cached object.  Stock
   * behaviour is kept when every retry still gives the same bad result. */
  if ((ret & 1) && (path == 1 || path == 0x100000001) && pm && key) {
    uint64_t ub = (uint64_t)(uintptr_t)unity_mod.load_virtbase;
    typedef uint64_t (*pm_fn)(uint64_t, uint64_t, uint64_t);
    pm_fn fcache = (pm_fn)(uintptr_t)(ub + 0xf84c18u);
    pm_fn fmap   = (pm_fn)(uintptr_t)(ub + 0xf95820u);
    if (nretry < 40u) {
      nretry++;
      uint64_t map = 0;
      if (nx365_readable(pm + 128, 8))
        map = *(volatile uint64_t *)(uintptr_t)(pm + 128);
      int logit = (nretry <= 8u || (nretry & 3u) == 0u);
      if (logit && map && nx365_readable(map + 104, 40))
        debugPrintf("[ly511] map #%u tbl=%llx p104=%llx n112=%llx w120=%llx lo132=%llx hi136=%llx loc140=%llx\n",
                    nretry, (unsigned long long)map,
                    (unsigned long long)*(volatile uint64_t *)(uintptr_t)(map + 104),
                    (unsigned long long)*(volatile uint32_t *)(uintptr_t)(map + 112),
                    (unsigned long long)*(volatile uint32_t *)(uintptr_t)(map + 120),
                    (unsigned long long)*(volatile uint32_t *)(uintptr_t)(map + 132),
                    (unsigned long long)*(volatile uint32_t *)(uintptr_t)(map + 136),
                    (unsigned long long)*(volatile uint32_t *)(uintptr_t)(map + 140));
      for (int a = 1; a <= 6; a++) {
        svcSleepThread(150000000ULL);
        uint64_t obj = fcache(pm, key, flags);
        if (obj) {
          *obj_out = obj;
          if (logit)
            debugPrintf("[ly511] retry #%u key=%llx a=%d CACHE obj=%llx\n",
                        nretry, (unsigned long long)key, a,
                        (unsigned long long)obj);
          *(volatile uint64_t *)(uintptr_t)(orig_sp + 40) = 0;
          return;
        }
        uint64_t t[2] = { ~0ull, 0 };
        uint64_t r = fmap(map, key, (uint64_t)(uintptr_t)t);
        if (logit)
          debugPrintf("[ly511] retry #%u key=%llx a=%d map r=%llu fid=%llx mid=%llx path=%llx\n",
                      nretry, (unsigned long long)key, a,
                      (unsigned long long)(r & 1),
                      (unsigned long long)(uint32_t)t[0],
                      (unsigned long long)(uint32_t)(t[0] >> 32),
                      (unsigned long long)t[1]);
        if ((r & 1) && t[1] != 1 && t[1] != 0x100000001) {
          *(volatile uint64_t *)(uintptr_t)(orig_sp + 32) = t[0];
          *(volatile uint64_t *)(uintptr_t)(orig_sp + 40) = t[1];
          return;
        }
      }
    }
  }
}
/* #509: f848b4(pm, m_FileID, rec*, out_key, flags) is the only place that
 * hands {fid, pathID} to f958e0 to get/allocate a persistent key. Log the
 * raw incoming pair so we can tell whether the bad {2,1} record comes from
 * the reader (m_FileID/m_PathID read from the file) or from the key map. */
__attribute__((used, noinline)) static void nx_ly509_pk(uint64_t pm, uint64_t w1,
    uint64_t x2, uint64_t flags, uint64_t lr) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 96u && (k & 31u) != 0u) return;
  uint64_t r0 = 0, r8 = 0;
  if (x2 && nx365_readable(x2, 16)) {
    r0 = *(volatile uint32_t *)(uintptr_t)x2;
    r8 = *(volatile uint64_t *)(uintptr_t)(x2 + 8);
  }
  debugPrintf("[ly509] pk #%u pm=%p w1=%llx rec0=%llx rec8=%llx flags=%llx lr=%llx\n",
              k, (void *)(uintptr_t)pm, (unsigned long long)w1,
              (unsigned long long)r0, (unsigned long long)r8,
              (unsigned long long)flags, (unsigned long long)lr);
}
__attribute__((naked)) static void nx_tramp_ly509_pk(void) {
  __asm__ volatile(
    "sub sp, sp, #64\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x29, x30, [sp, #48]\n"
    "mov x3, x4\n"
    "ldr x4, [sp, #56]\n"
    "ldr x2, [sp, #16]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x0, [sp, #0]\n"
    "bl nx_ly509_pk\n"
    "ldp x29, x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #64\n"
    "ldr x25, [x2, #8]\n"
    "ldr w26, [x2]\n"
    "mov x21, x3\n"
    "str w26, [sp, #28]\n"
    "adrp x16, nx_ly509_pk_cont\n"
    "ldr x16, [x16, :lo12:nx_ly509_pk_cont]\n"
    "br x16\n"
  );
}
__attribute__((naked)) static void nx_tramp_ly506_out(void) {
  __asm__ volatile(
    "mov x9, sp\n"
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x9, x30, [sp, #48]\n"
    "str xzr, [sp, #64]\n"
    "mov x0, x9\n"
    "ldr x1, [sp, #0]\n"
    "mov x2, x19\n"
    "mov x3, x22\n"
    "mov x4, x21\n"
    "add x5, sp, #64\n"
    "bl nx_ly506_out\n"
    "ldr x23, [sp, #64]\n"
    "ldr x30, [sp, #56]\n"
    "ldr x9, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "cbnz x23, .Lly506_ohit\n"
    "tst w0, #1\n"
    "b.eq .Lly506_oskip\n"
    "ldr w1, [sp, #32]\n"
    "ldr x2, [sp, #40]\n"
    "mov x0, x19\n"
    "adrp x16, nx_ly506_cont_18\n"
    "ldr x16, [x16, :lo12:nx_ly506_cont_18]\n"
    "br x16\n"
    ".Lly506_ohit:\n"
    "adrp x16, nx_ly506_skip\n"
    "ldr x16, [x16, :lo12:nx_ly506_skip]\n"
    "br x16\n"
    ".Lly506_oskip:\n"
    "adrp x16, nx_ly506_skip\n"
    "ldr x16, [x16, :lo12:nx_ly506_skip]\n"
    "br x16\n"
  );
}
/* #514: f848b4(pm, a1, rec*, out_key, flags) entry trace: log the incoming
 * {rec0, rec8} pair for every persistent-key intern so the bad {2,1} PPtr
 * source (object data vs key map) is visible in the next log. */
volatile uint64_t nx_pp514_cont;
__attribute__((used, noinline)) static void nx_pp514(uint64_t x0, uint64_t x1,
    uint64_t x2, uint64_t x3, uint64_t x4, uint64_t lr) {
  static unsigned n;
  unsigned k = ++n;
  if (k > 400u && (k & 15u) != 0u) return;
  uint64_t r0 = 0, r8 = 0;
  if (x2 && nx365_readable(x2, 16)) {
    r0 = *(volatile uint32_t *)(uintptr_t)x2;
    r8 = *(volatile uint64_t *)(uintptr_t)(x2 + 8);
  }
  debugPrintf("[pp514] #%u pm=%llx a1=%llx rec0=%llx rec8=%llx out=%llx fl=%llx lr=%llx\n",
              k, (unsigned long long)x0, (unsigned long long)x1,
              (unsigned long long)r0, (unsigned long long)r8,
              (unsigned long long)x3, (unsigned long long)x4,
              (unsigned long long)lr);
}
__attribute__((naked)) static void nx_tramp_pp514(void) {
  __asm__ volatile(
    "sub sp, sp, #80\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "str x30, [sp, #48]\n"
    "mov x5, x30\n"
    "ldr x0, [sp, #0]\n"
    "ldr x1, [sp, #8]\n"
    "ldr x2, [sp, #16]\n"
    "ldr x3, [sp, #24]\n"
    "ldr x4, [sp, #32]\n"
    "bl nx_pp514\n"
    "ldr x30, [sp, #48]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #80\n"
    "sub sp, sp, #0x60\n"
    "str x30, [sp, #16]\n"
    "stp x26, x25, [sp, #32]\n"
    "stp x24, x23, [sp, #48]\n"
    "adrp x16, nx_pp514_cont\n"
    "ldr x16, [x16, :lo12:nx_pp514_cont]\n"
    "br x16\n"
  );
}
static void nx_ly506_install(uintptr_t ub) {
  static const uint32_t exp_pp[4] = { 0xd10183ffu, 0xf9000bfeu, 0xa90267fau, 0xa9035ff8u };
  nx_pp514_cont = ub + 0xf848c4u; /* #515: b4+0x10 (c0 is high half of tramp literal) */
  nx_rmw442_install_one(ub, 0xf848b4u, exp_pp, (void *)nx_tramp_pp514, "pp514");
  static const uint32_t exp_ac[4] = { 0xd10243ffu, 0xa90567feu, 0xa9065ff8u, 0xa90757f6u };
  static const uint32_t exp_f8[4] = { 0xaa0003f7u, 0xb50002c0u, 0xf9404260u, 0x910083e2u };
  static const uint32_t exp_18[4] = { 0x360001e0u, 0xb94023e1u, 0xf94017e2u, 0xaa1303e0u };
  static const uint32_t exp_pk[4] = { 0xf9400459u, 0xb940005au, 0xaa0303f5u, 0xb9001ffau };
  nx_ly506_skip    = ub + 0xf84854u;
  nx_ly506_cont_ac = ub + 0xf846bcu;
  nx_ly506_cont_f8 = ub + 0xf84808u;
  nx_ly506_cont_18 = ub + 0xf84828u;
  nx_rmw442_install_one(ub, 0xf846acu, exp_ac, (void *)nx_tramp_ly506_entry, "ly506-entry");
  nx_rmw442_install_one(ub, 0xf847f8u, exp_f8, (void *)nx_tramp_ly506_cache, "ly506-cache");
  nx_rmw442_install_one(ub, 0xf84818u, exp_18, (void *)nx_tramp_ly506_out, "ly506-out");
  nx_ly509_pk_cont = ub + 0xf848dcu;
  nx_rmw442_install_one(ub, 0xf848ccu, exp_pk, (void *)nx_tramp_ly509_pk, "ly509-pk");
}
static void nx_rs456_install(uintptr_t ub) {
  static const uint32_t exp_pre[4]  = { 0xf9400000u, 0xaa1f03f8u, 0xb4000380u, 0xb9401ae8u };
  static const uint32_t exp_post[4] = { 0x360002c0u, 0xf9400ae9u, 0xb40003e9u, 0xf9400128u };
  static const uint32_t exp_rea[4]  = { 0xaa1803e0u, 0x94118756u, 0x92403ea2u, 0xaa1703e0u };
  nx_rs458_cont = ub + 0xf853ecu;
  nx_rs458_fail = ub + 0xf85454u;
  nx_rs458_zero = ub + 0xf8547cu;
  nx_rmw442_install_one(ub, 0xf853dcu, exp_pre, (void *)nx_tramp_rs458_pre, "rs458pre");
  nx_rmw442_install_one(ub, 0xf853f8u, exp_post, (void *)nx_tramp_rs458_post, "rs458");
  nx_rea458_cont = ub + 0x122ebb4u;
  nx_rea458_memcpy = ub + 0x1690900u;
  nx_rmw442_install_one(ub, 0x122eba4u, exp_rea, (void *)nx_tramp_rea458, "rea458");
  nx_arc460_install(ub);
}
static void nx_str453_install_one(uintptr_t ub, uint32_t va, uint32_t blword,
                                  void *tramp, volatile uint64_t *cont,
                                  const char *what) {
  uint32_t exp[4] = { 0x93407d01u, 0xaa1403e0u, blword, 0xb9400fe8u };
  *cont = ub + va + 0x10u;   /* cbz w8 */
  nx_rmw442_install_one(ub, va, exp, tramp, what);
}
static void nx_str453_install(uintptr_t ub) {
  nx_str453_resize = ub + 0x5a3e54u;
  nx_str453_install_one(ub, 0x740bc8u, 0x97f98ca1u,
                        (void *)nx_tramp_str453_740, &nx_str453_cont_740, "str454-740");
  nx_str453_install_one(ub, 0x8054bcu, 0x97f67a64u,
                        (void *)nx_tramp_str453_805, &nx_str453_cont_805, "str453-805");
  nx_str453_install_one(ub, 0x89a420u, 0x97f4268bu,
                        (void *)nx_tramp_str453_89a, &nx_str453_cont_89a, "str454-89a");
  nx_str453_install_one(ub, 0xa5dc60u, 0x97ed187bu,
                        (void *)nx_tramp_str453_a5d, &nx_str453_cont_a5d, "str454-a5d");
}

/* ---------------------------------------------------------------------------
 * In-memory libunity patch (ported from VLN's nx_patch_unity_regions): the SD
 * card now ships the STOCK libunity.so and the boot patches it after load,
 * instead of distributing a pre-modified binary. 23 instruction words, from a
 * signature-matched derivation against THIS build's libunity (Unity 2022.3.67f2,
 * see nx_patch_os.h): 21 sites relax the allocator's memory-region granularity
 * 256MB->64MB so the engine fits the so_loader address space on a 4GB Switch.
 * The reference's two extra "branch force" words were crash-era workarounds for
 * an upstream mesa bug that is now fixed, and are not carried over. Verify-first
 * like VLN: every original word must match before anything
 * is written; a fully pre-patched .so is detected and accepted; any other
 * mismatch leaves the binary untouched (different Unity build) with a loud log.
 * ------------------------------------------------------------------------- */
static int nx_patch_libunity(uintptr_t ub) {
  /* Deus Ex Go (Unity 2022.3.67f2): tables live in nx_patch_os.h.
   * VERIFY-FIRST like the original -- every {from} word must match before ANY
   * write; a fully pre-patched .so is accepted; any mismatch patches nothing. */
  const NxPatchWord *P = OS_PATCH_WORDS;
  const int N = OS_PATCH_WORDS_N;
  int stock = 0, patched = 0;
  for (int i = 0; i < N; i++) {
    uint32_t cur = *(volatile uint32_t *)(ub + P[i].off);
    if (cur == P[i].from) stock++;
    else if (cur == P[i].to) patched++;
    else {
      debugPrintf("[patch] libunity word mismatch @+0x%x: have 0x%08x want 0x%08x -> SKIP all (offset table may be off for this build)\n",
                  (unsigned)P[i].off, cur, P[i].from);
      return 0;
    }
  }
  if (patched == N) {
    debugPrintf("[patch] libunity already pre-patched (%d sites) -- ok\n", N);
  } else if (stock != N) {
    debugPrintf("[patch] libunity PARTIALLY patched (%d/%d) -> SKIP (won't mix builds)\n", patched, N);
    return 0;
  } else {
    for (int i = 0; i < N; i++)
      so_patch_code((void *)(ub + P[i].off), &P[i].to, sizeof P[i].to);
    debugPrintf("[patch] libunity region granularity 256MB->64MB patched (%d sites)\n", N);
  }
  /* Optional branch forces (only when you have located them; see nx_patch_os.h). */
  if (OS_BRANCH_FORCES_N > 0) {
    const NxPatchWord *B = OS_BRANCH_FORCES;
    for (int i = 0; i < OS_BRANCH_FORCES_N; i++) {
      uint32_t cur = *(volatile uint32_t *)(ub + B[i].off);
      if (cur == B[i].from) {
        so_patch_code((void *)(ub + B[i].off), &B[i].to, sizeof B[i].to);
        debugPrintf("[patch151] branch-force @+0x%x applied (was 0x%08x -> 0x%08x)\n",
                    (unsigned)B[i].off, cur, B[i].to);
      }
      else if (cur != B[i].to)
        debugPrintf("[patch] branch-force @+0x%x mismatch (have 0x%08x) -> skip\n",
                    (unsigned)B[i].off, cur);
    }
    debugPrintf("[patch] libunity branch forces applied (%d sites)\n", OS_BRANCH_FORCES_N);
  }
  /* Diagnostic patches (see nx_patch_os.h §1b). Verify-first, like the rest. */
  if (OS_DIAG_PATCHES_N > 0) {
    const NxPatchWord *D = OS_DIAG_PATCHES;
    for (int i = 0; i < OS_DIAG_PATCHES_N; i++) {
      uint32_t cur = *(volatile uint32_t *)(ub + D[i].off);
      if (cur == D[i].from) {
        so_patch_code((void *)(ub + D[i].off), &D[i].to, sizeof D[i].to);
        debugPrintf("[patch] DIAG skip @+0x%x applied (was 0x%08x)\n",
                    (unsigned)D[i].off, cur);
      } else if (cur == D[i].to) {
        debugPrintf("[patch] DIAG skip @+0x%x already applied -- ok\n",
                    (unsigned)D[i].off);
      } else {
        debugPrintf("[patch] DIAG skip @+0x%x mismatch (have 0x%08x want 0x%08x) -> skip\n",
                    (unsigned)D[i].off, cur, D[i].from);
      }
    }
  }
  /* Experimental atomic-lock bypass (2026-10-12). */
  if (OS_ATOMIC_PATCHES_N > 0) {
    const NxPatchWord *A = OS_ATOMIC_PATCHES;
    for (int i = 0; i < OS_ATOMIC_PATCHES_N; i++) {
      uint32_t cur = *(volatile uint32_t *)(ub + A[i].off);
      if (cur == A[i].from) {
        so_patch_code((void *)(ub + A[i].off), &A[i].to, sizeof A[i].to);
        debugPrintf("[patch] ATOMIC bypass @+0x%x applied (was 0x%08x)\n",
                    (unsigned)A[i].off, cur);
      } else if (cur == A[i].to) {
        debugPrintf("[patch] ATOMIC bypass @+0x%x already applied -- ok\n",
                    (unsigned)A[i].off);
      } else {
        debugPrintf("[patch] ATOMIC bypass @+0x%x mismatch (have 0x%08x want 0x%08x) -> skip\n",
                    (unsigned)A[i].off, cur, A[i].from);
      }
    }
  }
  /* Experimental wait-loop skip (2026-10-12). */
  if (OS_WAITSKIP_PATCHES_N > 0) {
    const NxPatchWord *W = OS_WAITSKIP_PATCHES;
    for (int i = 0; i < OS_WAITSKIP_PATCHES_N; i++) {
      uint32_t cur = *(volatile uint32_t *)(ub + W[i].off);
      if (cur == W[i].from) {
        so_patch_code((void *)(ub + W[i].off), &W[i].to, sizeof W[i].to);
        debugPrintf("[patch] WAITSKIP @+0x%x applied (was 0x%08x)\n",
                    (unsigned)W[i].off, cur);
      } else if (cur == W[i].to) {
        debugPrintf("[patch] WAITSKIP @+0x%x already applied -- ok\n",
                    (unsigned)W[i].off);
      } else {
        debugPrintf("[patch] WAITSKIP @+0x%x mismatch (have 0x%08x want 0x%08x) -> skip\n",
                    (unsigned)W[i].off, cur, W[i].from);
      }
    }
  }
  nx_jobcount_install(ub);   /* Build #120: hook job push/schedule/complete entries */
  nx_pat522_install(ub);     /* #522: fixed counters + e344c0 entry hook for frame-1 init loop */
  nx_guard155_install(ub);   /* Build #155: guard trampoline (AFTER branch forces) */
  nx_msg311_install(ub);     /* Build #311/#313: drop NULL message-registry entries */
  nx_msg315_install(ub);     /* Build #315: compact the array right before the sort */
  nx_msg317_install(ub);     /* Build #317: skip set() with idx<0 / no array */
  nx_msg364_install(ub);     /* Build #364: get() with idx<0 / no array -> default */
  nx_bs366_install(ub);      /* Build #366: NULL behaviour object is not dereferenced */
  nx_bs399_install(ub);      /* #399: negative script index in the layout bitmap */
  nx_as401_install(ub);      /* #401: 7 GB array count from a desynced stream */
  nx_as491_install(ub);      /* #491: 25 GB 24-byte-vector count from a desynced stream */
  nx_as420_install(ub);      /* #420: memcpy from a NULL array in 0xf3b7f0 */
  nx_as516_install(ub);      /* #516: clamp garbage u32-array count before array_new */
  nx_as517_install(ub);      /* #517: clamp garbage u32-vector count in shared reader 75a25c */
  nx_ht527_install(ub);      /* #527: skip 40 GB hash-map grow when the stream desynced */
  nx_pv529_install(ub);      /* #529: skip NULL-vtable virtual call in job finalize */
  nx_crt530_install(ub);     /* #530: NULL shader lookup in InitCustomRenderTextures */
  nx_sc421_install(ub);      /* #421: who asks for a class and gets NULL */
  nx_es370_install(ub);      /* Build #370: table with no bucket array = not found */
  nx_q372_install(ub);       /* #372/#379: a null queue callback is a no-op (all 16 copies) */
  nx_arc381_install(ub);     /* Build #381: ARCore entry-mark with a NULL container list */
  nx_arcobj_install(ub);     /* Build #386: a code address is not an object */
  nx_arcnull_install(ub);    /* Build #390: NULL dispatch in the job loop   */
  nx_ob423_install(ub);      /* #423: NULL lazy-init target in the reader   */
  nx_arclist_install(ub);    /* #392/#393: code / unreadable slot in the scan */
  nx_b415_install(ub);       /* #415: Allocate() returned NULL in the builder */
  nx_sz416_install(ub);      /* #416: NULL vector base before the memset */
  nx_ss427_install(ub);      /* #427: string assign from a garbage length */
  nx_ced437_install(ub);     /* #437: NULL head in the file-queue worker */
  nx_ced444_install(ub);     /* #444: dump queue vectors right after the splitter */
  nx_fq451_install(ub);      /* #451: restore file-queue vector entries lost on a moved grow */
  nx_r474_install(ub);       /* #474: restore archive-name / slots vectors lost on a moved grow */
  nx_str453_install(ub);     /* #453: garbage string length from a desynced stream */
  nx_st477_install(ub);      /* #477: garbage array count from a desynced stream */
  nx_rd478_install(ub);      /* #478: log short object-data reads that desync the stream */
  nx_dc479_install((uintptr_t)il2cpp_mod.load_virtbase); /* #479: Dictionary.Clear on a corrupt dict */
  nx_cb480_install((uintptr_t)il2cpp_mod.load_virtbase); /* #480: guard the deserialization callback that owns the dict */
  nx_bm514_install((uintptr_t)il2cpp_mod.load_virtbase); /* #514: guard bad-mode cleanup crash at il2cpp+0x5bc5b6c */
  nx_gc524_install((uintptr_t)il2cpp_mod.load_virtbase); /* #524: non-user address in il2cpp GC scan -> skip entry */
  nx_null455_install(ub);    /* #455: NULL byte ptr in resource object 0xe60258 */
  nx_rs456_install(ub);      /* #456: archive status / lookup in resource loader f8537c */
  nx_ly506_install(ub);      /* #506: key/cache/{fid,path} of the failing persistent lookup */
  nx_lay467_install(ub);     /* #467: dump ObjectInfo at layout-mismatch warning */
  nx_lay469_install(ub);     /* #469: fid path key and resolved path in f873c0 */
  nx_lay470_install(ub);     /* #470: archive name table entry per fid */
  nx_lay470_add_install(ub); /* #470: every add-name call f8d614 */
  nx_rmw438_install(ub);     /* Build #438: wait for resource-manager ready before error-shader load */
  nx_rmw439_install(ub);     /* Build #439: name why the resource loader still fails with flag=1 */
  nx_rmw442_install(ub);     /* Build #442: resource map before dedupe: grow vs sort */
  nx_rmw449_install(ub);     /* Build #449: why the persistent fallback returns 0 */
  nx_errs322_install(ub);    /* Build #322: take the null branch for a missing error shader */
  nx_pass341_install(ub);    /* Build #341: NULL shader pass list -> NULL, not far=0x48 */
  nx_gpu326_install(ub);     /* Build #326: skip the advisory hardware-check dialog */
  nx_jobsnoop_start();   /* Build #119: libunity is loaded; start the snoop */
  return 1;
}

/* ---------------------------------------------------------------------------
 * PvZ 62f1c1 first-boot il2cpp hacks. With the GC stop-the-world bridge fixed for
 * PvZ (libc_shim.c pthread_kill_gc now reads the correct suspend/restart/ack
 * globals), the Boehm GC works, so -- exactly like the VLN port -- we do NOT try to
 * disable it. An earlier attempt to il2cpp_gc_disable() mid-il2cpp_init deadlocked
 * on a GC lock held by a not-yet-running helper thread (verified on hardware: hung
 * right after set_mode, UnityMain parked in a futex lock). The GC now runs normally
 * and the bridge keeps its POSIX-signal stop-the-world from hanging. All this does
 * is redirect Time.get_* to our frame clock. Called once at boot, before the loop.
 * ------------------------------------------------------------------------- */
/* Shared by the Resources trace and the scene census. Kept outside both
 * feature guards so either can be disabled independently. */
/* Copy an Il2CppString's chars into a C buffer. Resource paths are ASCII; any
 * non-ASCII unit becomes '?' rather than being mangled into invalid UTF-8. */
__attribute__((unused)) static void nx_il2cpp_str(void *s, char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = 0;
  if (!s) { snprintf(out, cap, "<null>"); return; }
  const int32_t n = *(const int32_t *)((const char *)s + OS_STR_LEN_OFF);
  const uint16_t *c = (const uint16_t *)((const char *)s + OS_STR_CHARS_OFF);
  if (n < 0) { snprintf(out, cap, "<bad len %d>", (int)n); return; }
  size_t o = 0;
  for (int32_t i = 0; i < n && o + 1 < cap; i++)
    out[o++] = (c[i] >= 0x20 && c[i] < 0x7F) ? (char)c[i] : '?';
  out[o] = 0;
}

/* ---------------------------------------------------------------------------
 * Scene census -- see OS_SCENE_CENSUS_LIST in nx_patch_os.h for the
 * derivation, and for why this measures scene contents rather than the camera.
 * ------------------------------------------------------------------------- */
#if OS_HAVE_SCENE_CENSUS
typedef void *(*nx_findobjs_fn)(void *reflection_type, int include_inactive);
typedef void *(*nx_dom_get_fn)(void);
typedef void **(*nx_dom_asms_fn)(void *domain, size_t *count);
typedef void *(*nx_asm_image_fn)(void *assembly);
typedef void *(*nx_cls_from_name_fn)(void *image, const char *ns, const char *name);
typedef void *(*nx_cls_get_type_fn)(void *klass);
typedef void *(*nx_type_get_obj_fn)(void *type);
typedef void *(*nx_getname_fn)(void *obj);

/* Find a managed class by (namespace, name) across every loaded assembly.
 * Iterating beats naming the assembly: Canvas is in UnityEngine.UIModule,
 * Renderer in UnityEngine.CoreModule, and both could move on a version bump. */
static void *nx_find_class(const char *ns, const char *name) {
  static nx_dom_get_fn       dom_get;
  static nx_dom_asms_fn      dom_asms;
  static nx_asm_image_fn     asm_image;
  static nx_cls_from_name_fn cls_from_name;
  static int resolved;
  if (!resolved) {
    resolved = 1;
    dom_get       = (nx_dom_get_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_domain_get");
    dom_asms      = (nx_dom_asms_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_domain_get_assemblies");
    asm_image     = (nx_asm_image_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_assembly_get_image");
    cls_from_name = (nx_cls_from_name_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_class_from_name");
  }
  if (!dom_get || !dom_asms || !asm_image || !cls_from_name) return NULL;
  void *domain = dom_get();
  if (!domain) return NULL;
  size_t n = 0;
  void **asms = dom_asms(domain, &n);
  if (!asms) return NULL;
  for (size_t i = 0; i < n; i++) {
    void *img = asm_image(asms[i]);
    if (!img) continue;
    void *k = cls_from_name(img, ns, name);
    if (k) return k;
  }
  return NULL;
}

static void nx_scene_census(int frame) {
  static const int when[] = OS_CENSUS_FRAMES;
  static int done[sizeof(when) / sizeof(when[0])];
  int slot = -1;
  for (unsigned i = 0; i < sizeof(when) / sizeof(when[0]); i++)
    if (frame == when[i] && !done[i]) { slot = (int)i; break; }
  if (slot < 0) return;
  done[slot] = 1;

  const uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
  const uint32_t w = *(volatile uint32_t *)(b + OS_FINDOBJECTS_RVA);
  if (w != OS_WORD_FINDOBJ_STOCK) {
    debugPrintf("[census] SKIP: FindObjectsOfType @il2cpp+0x%x = 0x%08x, expected "
                "0x%08x -- offset wrong for this libil2cpp\n",
                (unsigned)OS_FINDOBJECTS_RVA, w, (unsigned)OS_WORD_FINDOBJ_STOCK);
    return;
  }
  static nx_cls_get_type_fn cls_get_type;
  static nx_type_get_obj_fn type_get_obj;
  if (!cls_get_type) {
    cls_get_type = (nx_cls_get_type_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_class_get_type");
    type_get_obj = (nx_type_get_obj_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_type_get_object");
  }
  if (!cls_get_type || !type_get_obj) {
    debugPrintf("[census] SKIP: il2cpp_class_get_type/type_get_object not exported\n");
    return;
  }
  const nx_findobjs_fn find = (nx_findobjs_fn)(b + OS_FINDOBJECTS_RVA);
  /* Object::get_name is optional garnish -- if its prologue does not verify we
   * still report the counts, which are the load-bearing part. */
  nx_getname_fn getname = NULL;
  if (*(volatile uint32_t *)(b + OS_OBJ_GET_NAME_RVA) == OS_WORD_GETNAME_STOCK)
    getname = (nx_getname_fn)(b + OS_OBJ_GET_NAME_RVA);

  char line[224];
  int o = snprintf(line, sizeof line, "[census] f%d", frame);
#define OS_CENSUS_ROW(ns, cls, label)                                            \
  do {                                                                             \
    void *k = nx_find_class(ns, cls);                                              \
    if (!k) { o += snprintf(line + o, sizeof line - o, " %s=?", label); break; }    \
    void *t = cls_get_type(k);                                                      \
    void *rt = t ? type_get_obj(t) : NULL;                                          \
    if (!rt) { o += snprintf(line + o, sizeof line - o, " %s=?", label); break; }   \
    /* includeInactive=1: an inactive canvas is the interesting case -- it means   \
     * the UI was built and then switched off, which is a different fault from     \
     * never having been built. */                                                 \
    void *arr = find(rt, 1);                                                        \
    int n = arr ? *(const int *)((const char *)arr + OS_IL2CPP_ARRAY_LEN) : -1;   \
    o += snprintf(line + o, sizeof line - o, " %s=%d", label, n);                   \
    /* Name the first instance. Which single Canvas exists matters more than the  \
     * fact that one does. */                                                      \
    if (getname && arr && n > 0) {                                                  \
      void *first = *(void *const *)((const char *)arr + OS_IL2CPP_ARRAY_DATA);   \
      if (first) {                                                                  \
        void *nm = getname(first);                                                  \
        char nb[64];                                                                \
        nx_il2cpp_str(nm, nb, sizeof nb);                                            \
        o += snprintf(line + o, sizeof line - o, "(\"%s\")", nb);                    \
      }                                                                             \
    }                                                                               \
  } while (0);
  OS_SCENE_CENSUS_LIST(OS_CENSUS_ROW)
#undef OS_CENSUS_ROW
  debugPrintf("%s  (incl. inactive)\n", line);
}
#else
static void nx_scene_census(int frame) { (void)frame; }
#endif

/* ---------------------------------------------------------------------------
 * #417: which assemblies does the managed side really have?
 *
 * Run #416 reached the first scene load and printed 333x "script unknown or not
 * yet loaded ... different serialization layout" plus 704x "The referenced
 * script on this Behaviour ... is missing", the same pair #393/#398/#403 saw.
 * Both messages mean one thing: MonoScript::GetClass() came back NULL for a
 * script Unity just deserialized. That is either (a) the managed image really
 * lacks the class, or (b) the asset bytes are read wrong.
 *
 * This probe answers (a) directly and only once: at frame 1, on the Unity main
 * thread, right BEFORE nativeRender is entered (the errors appear inside that
 * call), enumerate il2cpp's own assembly list and ask it for a class the game
 * owns. A missing/empty Assembly-CSharp, or classes=0 for an image, means the
 * asset reads are innocent. `il2cpp_image_get_class_count` and friends are
 * plain read-only queries, so nothing is mutated.
 * ------------------------------------------------------------------------- */
static void nx_asmprobe(int frame) {
  static int done;
  if (done || frame != 1) return;
  done = 1;
  typedef void        *(*dget_fn)(void);
  typedef void       **(*dasms_fn)(void *, size_t *);
  typedef void        *(*aimg_fn)(void *);
  typedef const char  *(*iname_fn)(void *);
  typedef size_t       (*icount_fn)(void *);
  typedef void        *(*cfrom_fn)(void *, const char *, const char *);
  dget_fn  dget  = (dget_fn) so_try_find_addr_rx(&il2cpp_mod, "il2cpp_domain_get");
  dasms_fn dasms = (dasms_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_domain_get_assemblies");
  aimg_fn  aimg  = (aimg_fn) so_try_find_addr_rx(&il2cpp_mod, "il2cpp_assembly_get_image");
  iname_fn iname = (iname_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_image_get_name");
  icount_fn icnt  = (icount_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_image_get_class_count");
  cfrom_fn cfrom = (cfrom_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_class_from_name");
  if (!dget || !dasms || !aimg || !iname || !icnt) {
    debugPrintf("[asm417] SKIP: il2cpp domain/image exports not found\n");
    return;
  }
  void *dom = dget();
  size_t n = 0;
  void **asms = dom ? dasms(dom, &n) : NULL;
  debugPrintf("[asm417] domain=%p assemblies=%zu list=%p cfrom=%p\n",
              dom, n, (void *)asms, (void *)cfrom);
  if (!asms) return;
  int hits = 0;
  for (size_t i = 0; i < n && i < 48; i++) {
    void *img = aimg(asms[i]);
    if (!img) { debugPrintf("[asm417] #%zu image=NULL\n", i); continue; }
    const char *nm = iname(img);
    debugPrintf("[asm417] #%zu \"%s\" classes=%zu\n", i, nm ? nm : "?", icnt(img));
    if (!cfrom || !nm) continue;
    if (cfrom(img, "Rewired.Data", "ControllerDataFiles")) {
      debugPrintf("[asm417] ControllerDataFiles FOUND in \"%s\"\n", nm);
      hits++;
    }
  }
  if (cfrom && !hits)
    debugPrintf("[asm417] ControllerDataFiles NOT FOUND in %zu assemblies\n", n);
}

/* ---------------------------------------------------------------------------
 * Managed-state probe. Asks the il2cpp runtime, once a second, whether a camera
 * and a scene actually exist -- see OS_MANAGED_PROBE_LIST in nx_patch_os.h
 * for the derivation and for how to read the output.
 *
 * This writes nothing. It reads each entry's prologue word to confirm the RVA
 * really is the lazy-icall thunk we think it is, and if so calls it. A wrong
 * offset logs and disables that entry rather than calling into whatever else
 * lives there.
 *
 * Two ordering constraints, both load-bearing:
 *   - Called only from the render loop, after nativeRender returns, so it runs
 *     on the Unity main thread. These icalls touch runtime state that is not
 *     safe to reach from the loader's other threads.
 *   - Not before frame 2. The thunks resolve themselves on first call
 *     (bl resolve_icall); calling one before the icall table is populated would
 *     fault. By the time a frame has been presented, it is populated.
 * ------------------------------------------------------------------------- */
#if OS_HAVE_MANAGED_PROBE
static void nx_managed_probe(int frame) {
  static struct { uint32_t off; const char *nm; char kind; void *fn; int bad; } pr[] = {
#define OS_PR_ROW(rva, nm, kind) { (uint32_t)(rva), nm, kind, NULL, 0 },
    OS_MANAGED_PROBE_LIST(OS_PR_ROW)
#undef OS_PR_ROW
  };
  static int64_t last[sizeof(pr) / sizeof(pr[0])];
  static int     have_last = 0, quiet = 0;

  if (frame < 2 || (frame % OS_PROBE_PERIOD_FRAMES) != 0) return;

  const uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
  int64_t now[sizeof(pr) / sizeof(pr[0])];
  int changed = 0, live = 0;

  for (unsigned i = 0; i < sizeof(pr) / sizeof(pr[0]); i++) {
    now[i] = -1;
    if (pr[i].bad) continue;
    if (!pr[i].fn) {                       /* verify-first, once */
      volatile uint32_t *pw = (volatile uint32_t *)(b + pr[i].off);
      if (*pw != OS_PROBE_VERIFY_WORD) {
        debugPrintf("[probe] SKIP %s @il2cpp+0x%x: 0x%08x, not the icall thunk "
                    "prologue -- offset wrong for this libil2cpp\n",
                    pr[i].nm, pr[i].off, *pw);
        pr[i].bad = 1;
        continue;
      }
      pr[i].fn = (void *)(b + pr[i].off);
    }
    switch (pr[i].kind) {
      case 'i': now[i] = (int64_t)((int (*)(void))pr[i].fn)(); break;
      case 'p': now[i] = ((void *(*)(void))pr[i].fn)() ? 1 : 0; break;
      /* timeScale returns in s0; scale by 1000 so it prints as an integer
       * without dragging float formatting into debugPrintf. */
      case 'f': now[i] = (int64_t)(((float (*)(void))pr[i].fn)() * 1000.0f); break;
      default:  break;
    }
    live++;
    if (!have_last || now[i] != last[i]) changed = 1;
  }
  if (!live) return;

  quiet += OS_PROBE_PERIOD_FRAMES;
  if (!changed && have_last && quiet < OS_PROBE_MAX_QUIET) return;
  quiet = 0;

  char line[192];   /* content is 5 short fields; leaves headroom for the suffix */
  int o = snprintf(line, sizeof line, "[probe] f%d", frame);
  for (unsigned i = 0; i < sizeof(pr) / sizeof(pr[0]) && o > 0 && o < (int)sizeof line; i++) {
    if (pr[i].bad) continue;
    if (pr[i].kind == 'p')
      o += snprintf(line + o, sizeof line - o, " %s=%s", pr[i].nm, now[i] ? "obj" : "NULL");
    else if (pr[i].kind == 'f')
      o += snprintf(line + o, sizeof line - o, " %s=%d.%03d", pr[i].nm,
                    (int)(now[i] / 1000), (int)(now[i] % 1000 < 0 ? -now[i] % 1000 : now[i] % 1000));
    else
      o += snprintf(line + o, sizeof line - o, " %s=%d", pr[i].nm, (int)now[i]);
  }
  debugPrintf("%s%s\n", line, changed && have_last ? "   <-- changed" : "");

  memcpy(last, now, sizeof now);
  have_last = 1;
}
#else
static void nx_managed_probe(int frame) { (void)frame; }
#endif

/* Shared by the frame-rate override and the Resources trace: libil2cpp's
 * exported by-name icall resolver, used to reach the ORIGINAL implementation
 * after a cache swap. */
typedef void *(*nx_resolve_icall_fn)(const char *sig);

/* ---------------------------------------------------------------------------
 * Frame-rate override.
 *
 * This title does NOT limit itself with Application.targetFrameRate. It limits
 * itself with QualitySettings.vSyncCount, chosen from a single bool in its own
 * settings model:
 *
 *   RecommendedPlatformSettings.runAt60   (bool, +0x29)
 *
 * PlatformSettings.ApplyRecommendedSettings (libil2cpp+0x5BA040) does:
 *
 *   +0x5ba230  mov  w9,#0x1e ; str w9,[sp,#0x28]   ; default 30, this is the
 *                                                  ; number it logs
 *   +0x5ba258  ldrb w8,[x8,#0x29]                  ; runAt60
 *   +0x5ba25c  cbz  w8,#0x5ba270                   ; false -> 30 path
 *   +0x5ba260  mov  w8,#0x3c                       ; 60
 *   +0x5ba264  mov  w0,#1                          ; vSyncCount = 1
 *   +0x5ba268  str  w8,[sp,#0x28]
 *   +0x5ba26c  b    #0x5ba274
 *   +0x5ba270  mov  w0,#2                          ; vSyncCount = 2  -> 30 fps
 *   +0x5ba274  ... QualitySettings.set_vSyncCount(w0)
 *
 * runAt60 is READ IN EXACTLY ONE PLACE in this whole binary -- that ldrb -- so
 * rewriting this one branch is equivalent to setting the field, with nothing
 * downstream left inconsistent. Verified by scanning both ApplyRecommended-
 * Settings and GenerateRecommendedSettings for any other access to +0x29.
 *
 * Why not the reference port's mechanism: it swapped an il2cpp icall cache slot
 * for Application::set_targetFrameRate. That needs both the per-icall thunk/cache
 * pair and an exported il2cpp_resolve_icall, and this build has neither (its
 * icall binding is metadata-driven -- see nx_patch_os.h section 6). It would also
 * be aimed at the wrong API: the game never touches targetFrameRate here.
 *
 * config.framerate now genuinely decides, in both directions:
 *   60 -> nop the branch, always take the 60 / vSyncCount=1 path
 *   30 -> make it unconditional, always take the 30 / vSyncCount=2 path
 * The second form matters because the device map could later say runAt60=true.
 *
 * Applied verify-first like every other patch, before the first frame, so it is
 * in place well before the first scene calls ApplyRecommendedSettings. The game
 * re-applies these settings on every level start; patching the code rather than
 * poking state means it sticks each time.
 * ------------------------------------------------------------------------- */
#if OS_HAVE_FPS_OVERRIDE
static void nx_install_fps_override(void) {
  const int want = (config.framerate == 30) ? 30 : 60;
  const uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
  volatile uint32_t *site = (volatile uint32_t *)(b + OS_OFF_FPS_RUNAT60_BRANCH);

  if (*site != OS_WORD_FPS_BRANCH_STOCK) {
    debugPrintf("[fps] SKIP: il2cpp+0x%x = 0x%08x, expected 0x%08x -- offset is "
                "wrong for this libil2cpp, leaving the game's own choice alone\n",
                (unsigned)OS_OFF_FPS_RUNAT60_BRANCH, *site,
                (unsigned)OS_WORD_FPS_BRANCH_STOCK);
    return;
  }
  uint32_t w = (want == 60) ? OS_WORD_FPS_FORCE60 : OS_WORD_FPS_FORCE30;
  so_patch_code((void *)(b + OS_OFF_FPS_RUNAT60_BRANCH), &w, sizeof w);
  debugPrintf("[fps] forcing %d fps: runAt60 branch @il2cpp+0x%x -> 0x%08x "
              "(vSyncCount=%d)\n", want, (unsigned)OS_OFF_FPS_RUNAT60_BRANCH,
              w, want == 60 ? 1 : 2);
}
#else
static void nx_install_fps_override(void) { }
#endif

/* ---- BetterStreamingAssets bypass -- see nx_patch_os.h section 9 -----------
 * Without this the game loops the main menu forever: BSA tries to index an APK
 * that does not exist, throws out of BoxGameStateManager.Awake(), and the
 * cascade ends in an incomplete PostFX framebuffer and a repeating intro anim.
 *
 * Installed right after the module loads and BEFORE the first frame -- Awake()
 * runs on frame 0 and is the first thing that touches BSA. */
#if OS_HAVE_BSA_BYPASS
static void nx_install_bsa_bypass(void) {
  const uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
  struct { uint32_t off, stock, want; const char *what; } sites[] = {
    { OS_OFF_BSA_INITIALIZE,  OS_WORD_BSA_INIT_STOCK, OS_WORD_BSA_INIT_RET,
      "Initialize -> ret" },
    { OS_OFF_BSA_SA_BRANCH_A, OS_WORD_BSA_SA_A_STOCK, OS_WORD_BSA_SA_A_FORCE,
      "LoadFileIntoByteArray -> File route" },
    { OS_OFF_BSA_SA_BRANCH_B, OS_WORD_BSA_SA_B_STOCK, OS_WORD_BSA_SA_B_FORCE,
      "DeserialisePlayerSlotFromFile -> File route" },
  };
  const unsigned n = sizeof sites / sizeof *sites;

  /* Verify ALL before writing ANY. A half-applied fix is worse than none here:
   * neutering Initialize() while leaving a reader on the BSA route means that
   * reader queries an index that was never built. */
  for (unsigned i = 0; i < n; i++) {
    volatile uint32_t *p = (volatile uint32_t *)(b + sites[i].off);
    if (*p != sites[i].stock) {
      debugPrintf("[bsa] SKIP: il2cpp+0x%x = 0x%08x, expected 0x%08x (%s) -- "
                  "offsets are wrong for this libil2cpp, leaving "
                  "BetterStreamingAssets alone\n",
                  sites[i].off, *p, sites[i].stock, sites[i].what);
      return;
    }
  }
  for (unsigned i = 0; i < n; i++) {
    uint32_t w = sites[i].want;
    so_patch_code((void *)(b + sites[i].off), &w, sizeof w);
    debugPrintf("[bsa] il2cpp+0x%x -> 0x%08x  (%s)\n",
                sites[i].off, w, sites[i].what);
  }
  debugPrintf("[bsa] StreamingAssets now read as plain files; "
              "BetterStreamingAssets.FileExists has no callers left\n");
}
#else
static void nx_install_bsa_bypass(void) { }
#endif

/* ---------------------------------------------------------------------------
 * Resources.Load trace -- see OS_RES_LOAD_* in nx_patch_os.h for the
 * derivation and for why this hooks by swapping an icall cache pointer rather
 * than splicing code.
 * ------------------------------------------------------------------------- */
#if OS_HAVE_RES_TRACE
typedef void *(*nx_res_load_fn)(void *path, void *type);
static nx_res_load_fn       g_res_load_orig;
static nx_resolve_icall_fn  g_res_resolve_icall;   /* checked at install time */
static void               **g_res_cache_slot;      /* so we can self-disarm    */
static unsigned             g_res_trace_n;

static void *nx_res_load_trace(void *path, void *type) {
  if (!g_res_load_orig) {
    /* First call: fetch the real icall the thunk would have resolved. */
    g_res_load_orig = (nx_res_load_fn)g_res_resolve_icall(OS_RES_LOAD_SIG);
    debugPrintf("[res] resolved real icall -> %p\n", (void *)g_res_load_orig);
    if (!g_res_load_orig) {
      /* SELF-DISARM. Without this, a failed resolve would make every
       * Resources.Load in the process return null for the rest of the run --
       * a tracer that manufactures the exact symptom it was added to diagnose,
       * and one that would read in the log as "Resources is broken". Put the
       * slot back to zero so the thunk resolves itself normally from the next
       * call on; only this single call is lost. */
      if (g_res_cache_slot) *g_res_cache_slot = NULL;
      debugPrintf("[res] *** resolve FAILED -- trace disarmed, thunk restored. "
                  "This one Load returns null; the rest are unaffected. "
                  "Do NOT read this as a Resources failure. ***\n");
      return NULL;
    }
  }
  void *r = g_res_load_orig(path, type);
  if (g_res_trace_n < OS_RES_TRACE_MAX) {
    g_res_trace_n++;
    char buf[192];
    nx_il2cpp_str(path, buf, sizeof buf);
    debugPrintf("[res] Load(\"%s\") -> %s\n", buf, r ? "ok" : "NULL");
    if (g_res_trace_n == OS_RES_TRACE_MAX)
      debugPrintf("[res] trace cap reached (%u); further loads not logged\n",
                  (unsigned)OS_RES_TRACE_MAX);
  }
  return r;
}

static void nx_install_res_trace(void) {
  const uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
  /* Verify-first: confirm the thunk still opens with its expected prologue
   * before trusting the cache-slot offset derived from it. A wrong offset here
   * would write a function pointer into arbitrary .bss. */
  const uint32_t w = *(volatile uint32_t *)(b + OS_RES_LOAD_THUNK);
  if (w != OS_WORD_RES_THUNK_STOCK) {
    debugPrintf("[res] SKIP trace: thunk @il2cpp+0x%x = 0x%08x, expected 0x%08x "
                "-- offset wrong for this libil2cpp\n",
                (unsigned)OS_RES_LOAD_THUNK, w,
                (unsigned)OS_WORD_RES_THUNK_STOCK);
    return;
  }
  /* Refuse to arm unless we can obtain the resolver we will need to call the
   * ORIGINAL icall through. Checking here rather than on first use means a
   * missing export leaves the game completely untouched instead of breaking
   * every Resources.Load at the worst possible moment. */
  g_res_resolve_icall =
      (nx_resolve_icall_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_resolve_icall");
  if (!g_res_resolve_icall) {
    debugPrintf("[res] SKIP trace: il2cpp_resolve_icall not exported -- cannot "
                "call through to the original, so not arming\n");
    return;
  }
  void **slot = (void **)(b + OS_RES_LOAD_CACHE);
  g_res_cache_slot = slot;
  /* If it has already resolved, keep what is there as the original and skip the
   * resolver entirely. Normally we install first and *slot is still null. */
  if (*slot && *slot != (void *)nx_res_load_trace)
    g_res_load_orig = (nx_res_load_fn)*slot;
  *slot = (void *)nx_res_load_trace;
  debugPrintf("[res] Resources.Load trace armed (cache il2cpp+0x%x, was %s)\n",
              (unsigned)OS_RES_LOAD_CACHE,
              g_res_load_orig ? "already resolved" : "unresolved");
}
#else
static void nx_install_res_trace(void) { }
#endif

static int g_boot_hacks_done = 0;
static void nx_boot_il2cpp_hacks(void) {
  if (g_boot_hacks_done) return;
  g_boot_hacks_done = 1;
  uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;

  /* Redirect the managed UnityEngine.Time getters at our frame clock. These are
   * libil2cpp RVAs -- game code -- derived and verified per nx_patch_os.h.
   * Verify-first: each getter's prologue must be the expected
   * `stp x30,x19,[sp,#-0x10]!` before we splice, so a wrong offset logs and
   * skips instead of corrupting whatever else lives there. */
#if OS_HAVE_TIME_HOOKS
  {
    static const struct { uint32_t off; void *fn; const char *nm; } th[] = {
#define OS_TH_ROW(rva, fn, nm) { (uint32_t)(rva), (void *)&fn, nm },
      OS_TIME_HOOK_LIST(OS_TH_ROW)
#undef OS_TH_ROW
    };
    unsigned done = 0;
    for (unsigned i = 0; i < sizeof(th) / sizeof(th[0]); i++) {
      volatile uint32_t *pw = (volatile uint32_t *)(b + th[i].off);
      if (*pw != OS_WORD_TIMEGET_STOCK) {
        debugPrintf("[time] SKIP %s @il2cpp+0x%x: 0x%08x, not `stp x30,x19` "
                    "-- offset wrong for this libil2cpp\n",
                    th[i].nm, th[i].off, *pw);
        continue;
      }
      uint32_t stub[4];
      stub[0] = 0x58000050u; stub[1] = 0xd61f0200u;   /* ldr x16,#8 ; br x16 */
      memcpy(&stub[2], &th[i].fn, 8);
      so_patch_code((void *)(b + th[i].off), stub, sizeof stub);
      debugPrintf("[time] hooked %s @il2cpp+0x%x\n", th[i].nm, th[i].off);
      done++;
    }
    so_flush_caches(&il2cpp_mod);   /* make the Time-hook code patches live */
    debugPrintf("[time] managed clock hooks installed (%u/%u: 6 Time.get_* + "
                "Application.get_internetReachability)\n",
                done, (unsigned)(sizeof(th) / sizeof(th[0])));
  }
#endif

#if OS_HAVE_SCREEN_HOOKS
  {
    static const struct { uint32_t off; void *fn; const char *nm; uint32_t want; } sh[] = {
#define OS_SH_ROW(rva, fn, nm, want) { (uint32_t)(rva), (void *)&fn, nm, (uint32_t)(want) },
      OS_SCREEN_HOOK_LIST(OS_SH_ROW)
#undef OS_SH_ROW
    };
    unsigned done = 0;
    for (unsigned i = 0; i < sizeof(sh) / sizeof(sh[0]); i++) {
      volatile uint32_t *pw = (volatile uint32_t *)(b + sh[i].off);
      if (*pw != sh[i].want) {
        debugPrintf("[screen] SKIP %s @il2cpp+0x%x: 0x%08x, want 0x%08x\n",
                    sh[i].nm, sh[i].off, *pw, sh[i].want);
        continue;
      }
      uint32_t stub[4];
      stub[0] = 0x58000050u; stub[1] = 0xd61f0200u;   /* ldr x16,#8 ; br x16 */
      memcpy(&stub[2], &sh[i].fn, 8);
      so_patch_code((void *)(b + sh[i].off), stub, sizeof stub);
      debugPrintf("[screen] hooked %s @il2cpp+0x%x\n", sh[i].nm, sh[i].off);
      done++;
    }
    so_flush_caches(&il2cpp_mod);
    debugPrintf("[screen] Screen/Display size hooks installed (%u/%u) -> %dx%d\n",
                done, (unsigned)(sizeof(sh) / sizeof(sh[0])),
                (int)nx_screen_width(), (int)nx_screen_height());
  }
#else
  (void)b;
  debugPrintf("[time] managed Time.get_* hooks DISABLED (OS_HAVE_TIME_HOOKS=0)\n");
#endif
}

/* ================= base.apk for the jar: archive reader [apk138] ==========
 * Addressables builds its bundle URLs as 'jar:file://<dataPath>!/assets/...'
 * and libunity's ArchiveStorageReader opens <dataPath> as a ZIP archive.
 * dataPath comes from getPackageCodePath(), which answered the game-root
 * DIRECTORY ("/switch/aota") -- a directory is not an archive, so the jar
 * mount had no archive at all, the archive part of every bundle URL
 * collapsed to empty ('jar:file://!/assets/...'), and the reader bailed
 * in-memory ("Unable to open archive file") without ever calling open().
 *
 * Fix: materialise a REAL zip in the game root -- base.apk, entries STORED
 * under their APK names ('assets/<rel>') -- built from the asset pack, and
 * let jni_fake.c answer getPackageCodePath() with its path. The engine's
 * own zip reader then serves the bundles. Built once (first boot of this
 * build); later boots reuse it. Written to a .tmp and renamed so a power
 * cut mid-build never leaves a truncated archive looking valid. */
static uint32_t apk_crc_table[256];
static int apk_crc_ready;
static uint32_t apk_crc32(uint32_t crc, const unsigned char *buf, size_t len) {
  if (!apk_crc_ready) {
    for (uint32_t n = 0; n < 256; n++) {
      uint32_t c = n;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      apk_crc_table[n] = c;
    }
    apk_crc_ready = 1;
  }
  crc = crc ^ 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++)
    crc = apk_crc_table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

static int apk_wr(FILE *f, const void *buf, size_t len, uint64_t *pos) {
  if (len && fwrite(buf, 1, len, f) != len) return 0;
  *pos += len;
  return 1;
}
static int apk_wr16(FILE *f, uint16_t v, uint64_t *pos) {
  unsigned char b[2] = { (unsigned char)v, (unsigned char)(v >> 8) };
  return apk_wr(f, b, 2, pos);
}
static int apk_wr32(FILE *f, uint32_t v, uint64_t *pos) {
  unsigned char b[4] = { (unsigned char)v, (unsigned char)(v >> 8),
                         (unsigned char)(v >> 16), (unsigned char)(v >> 24) };
  return apk_wr(f, b, 4, pos);
}

/* Measure one pack entry: size + CRC32, streamed (no giant allocation). */
static int apk_entry_stat(const char *rel, uint32_t *size_out,
                          uint32_t *crc_out) {
  char path[800];
  snprintf(path, sizeof path, "assets/%s", rel);
  int fd = asset_pack_open_path(path);
  if (fd < 0) return 0;
  static unsigned char buf[262144];
  uint32_t crc = 0;
  uint64_t total = 0;
  long n;
  while ((n = asset_pack_read_fd(fd, buf, sizeof buf)) > 0) {
    crc = apk_crc32(crc, buf, (size_t)n);
    total += (uint64_t)n;
  }
  asset_pack_close_fd(fd);
  if (n < 0 || total > 0xFFFFFF00ull) return 0;
  *size_out = (uint32_t)total;
  *crc_out = crc;
  return 1;
}

static int apk_entry_copy(FILE *out, const char *rel, uint64_t *pos) {
  char path[800];
  snprintf(path, sizeof path, "assets/%s", rel);
  int fd = asset_pack_open_path(path);
  if (fd < 0) return 0;
  static unsigned char buf[262144];
  long n;
  int ok = 1;
  while ((n = asset_pack_read_fd(fd, buf, sizeof buf)) > 0)
    if (!apk_wr(out, buf, (size_t)n, pos)) { ok = 0; break; }
  if (n < 0) ok = 0;
  asset_pack_close_fd(fd);
  return ok;
}

struct apk_cd_rec {
  uint32_t crc, size, offset;
  uint16_t name_len;
  char name[776];
};

static int base_apk_marker_ok(uint64_t pid) {
  FILE *f = fopen(game_path("base.apk.packid"), "rb");
  if (!f) return 0;
  char buf[64];
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = 0;
  char want[64];
  snprintf(want, sizeof want, "v467 %016llx\n", (unsigned long long)pid);
  return strcmp(buf, want) == 0;
}
static void base_apk_marker_write(uint64_t pid) {
  FILE *f = fopen(game_path("base.apk.packid"), "wb");
  if (!f) return;
  fprintf(f, "v467 %016llx\n", (unsigned long long)pid);
  fclose(f);
}
static void nx_build_base_apk(void) {
  struct stat st;
  if (!asset_pack_active()) {
    debugPrintf("[apk138] no asset pack -- skipped\n");
    return;
  }
  uint64_t pid = 0;
  int have_pid = asset_pack_pack_id(&pid);
  if (stat(game_path("base.apk"), &st) == 0 && st.st_size > 0) {
    if (have_pid && base_apk_marker_ok(pid)) {
      debugPrintf("[apk138] base.apk present (%lld bytes, pack_id %016llx ok)\n",
                  (long long)st.st_size, (unsigned long long)pid);
      return;
    }
    debugPrintf("[apk467] base.apk stale: size=%lld pack=%016llx marker_ok=%d -- rebuild\n",
                (long long)st.st_size, (unsigned long long)pid,
                have_pid ? base_apk_marker_ok(pid) : -1);
  }
  startup_status_update("Preparing game archive (first boot)");
  debugPrintf("[apk138] building base.apk from pack (%u entries)\n",
              (unsigned)asset_pack_entry_count());

  size_t count = asset_pack_entry_count();
  struct apk_cd_rec *cd = malloc(count ? count * sizeof *cd : sizeof *cd);
  if (!cd) { debugPrintf("[apk138] OOM collecting central directory\n"); return; }

  FILE *out = fopen(game_path("base.apk.tmp"), "wb");
  if (!out) {
    debugPrintf("[apk138] cannot create base.apk.tmp\n");
    free(cd);
    return;
  }

  uint64_t pos = 0;
  size_t used = 0, skipped = 0;
  int ok = 1;
  for (size_t i = 0; i < count && ok; i++) {
    const char *rel = asset_pack_entry_path(i);
    if (!rel || !*rel) { skipped++; continue; }
    char name[776];
    int nl = snprintf(name, sizeof name, "assets/%s", rel);
    if (nl < 0 || (size_t)nl >= sizeof name) { skipped++; continue; }
    uint32_t size = 0, crc = 0;
    if (!apk_entry_stat(rel, &size, &crc)) { skipped++; continue; }
    if (pos > 0xFFFFFF00ull) { ok = 0; break; }
    struct apk_cd_rec *r = &cd[used];
    r->crc = crc; r->size = size; r->offset = (uint32_t)pos;
    r->name_len = (uint16_t)nl;
    memcpy(r->name, name, (size_t)nl + 1);
    ok = apk_wr32(out, 0x04034b50u, &pos) && apk_wr16(out, 20, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr16(out, 0x5821, &pos) &&
         apk_wr32(out, crc, &pos) && apk_wr32(out, size, &pos) &&
         apk_wr32(out, size, &pos) && apk_wr16(out, (uint16_t)nl, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr(out, name, (size_t)nl, &pos) &&
         apk_entry_copy(out, rel, &pos);
    if (ok) used++;
  }
  uint64_t cd_start = pos;
  for (size_t i = 0; i < used && ok; i++) {
    struct apk_cd_rec *r = &cd[i];
    ok = apk_wr32(out, 0x02014b50u, &pos) && apk_wr16(out, 20, &pos) &&
         apk_wr16(out, 20, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0x5821, &pos) && apk_wr32(out, r->crc, &pos) &&
         apk_wr32(out, r->size, &pos) && apk_wr32(out, r->size, &pos) &&
         apk_wr16(out, r->name_len, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr32(out, 0, &pos) &&
         apk_wr32(out, r->offset, &pos) &&
         apk_wr(out, r->name, r->name_len, &pos);
  }
  uint64_t cd_size = pos - cd_start;
  if (ok)
    ok = apk_wr32(out, 0x06054b50u, &pos) && apk_wr16(out, 0, &pos) &&
         apk_wr16(out, 0, &pos) && apk_wr16(out, (uint16_t)used, &pos) &&
         apk_wr16(out, (uint16_t)used, &pos) &&
         apk_wr32(out, (uint32_t)cd_size, &pos) &&
         apk_wr32(out, (uint32_t)cd_start, &pos) && apk_wr16(out, 0, &pos);
  if (fclose(out) != 0) ok = 0;
  free(cd);
  if (!ok) {
    debugPrintf("[apk138] base.apk build FAILED -- removing partial file\n");
    remove(game_path("base.apk.tmp"));
    return;
  }
  rename(game_path("base.apk.tmp"), game_path("base.apk"));
  if (have_pid) base_apk_marker_write(pid);
  debugPrintf("[apk138] base.apk built: %u files, %llu bytes (%u skipped) pack=%016llx\n",
              (unsigned)used, (unsigned long long)pos, (unsigned)skipped,
              (unsigned long long)pid);
}

/* #269: read the game's per-thread id -- the value the lock word stores
 * as owner (TLS[tpidrro+0x1e4]; cf. the waiter220 spin tramp in
 * gpu_arena.c, which reads the same slot). Naked: mrs + load only, no
 * newlib. Static per file (three files define their own copy; a shared
 * non-static definition would collide at link). */
__attribute__((naked, used, noinline)) static unsigned game_tls_tid(void) {
  __asm__ volatile (
    "mrs x0, tpidrro_el0\n"
    "ldr w0, [x0, #0x1e4]\n"
    "ret\n"
  );
}

/* #307: boot stage markers go out on the lock-free probe channel
 * (nx_exception_dump.c), which syncs after every line, so the last stage in
 * debug.log/xd.log names the call that never returned. */
extern void xd_stage(const char *tag);

int main(int argc, char *argv[]) {
  /* #300: grab libnx's main-thread handle before the game's TLS setup
   * overwrites TLS[0x1e4] with its process-global id. */
  tag299_capture_main();
  /* First: work out which folder we live in. Everything else -- debug.log, the
   * config file, the modules, the assets -- hangs off this, so nothing may
   * touch a path before it runs. */
  game_root_resolve(argc, argv);
  /* #305: open the exception-dump channels and arm the dumper thread HERE, on a
   * healthy process. b304 lost its dump because the handler's own open() hit
   * the newlib heap rmutex the faulting thread still held (open -> malloc ->
   * rmutex -> libnx deadlock svcBreak, reported as result 0xCA8). */
  { extern void xd_log_init(void); xd_log_init(); }
  xd_stage("stage:xd-init-returned");
  /* #328: hand debug.log's fd to its own thread. Test #327's watchdog sampled
   * the main thread parked in fsdev_write -> svcSendSyncRequest (a log line to
   * SD) and the run never printed another line; from here on a producer only
   * memcpys into a RAM ring and returns. */
  { extern void log_init(void); log_init(); }
  /* #308: record this thread's id before any game thread exists. The vsync
   * counter bind accepts only waits made by this thread (test #307 bound the
   * il2cpp GC helper's idle futex and pulsed it 60x/s). */
  { extern void port_note_main_thread(void); port_note_main_thread(); }
  xd_stage("stage:main-thread-noted");
  /* Seed the two PlayerPrefs gates that keep Play Games / CloudSave dormant,
   * before anything can touch SharedPreferences. No-op if prefs.kv exists.
   * See playgames_stub.c for why this matters (it prevents a boot hang). */
  { extern void r3_seed_playerprefs(void); r3_seed_playerprefs(); }
  xd_stage("stage:r3-returned");
  /* Movie playback for the ending cutscenes. Records the root only -- no
   * threads, no GL, no ffmpeg work until the game actually asks. */
  os_video_init(DATA_ROOT);
  xd_stage("stage:video-returned");
  socketInitializeDefault();
  xd_stage("stage:socket-returned");
  debugPrintf("[boot] === aota_nx start ===\n");
  /* #207: start the raw-SVC heartbeat + poll thread HERE (log open, root
   * resolved, libnx initialized). #206 proved this site works; the thread
   * itself now prints nothing (ring buffer reported by the sweeper). */
  { extern void raw207_start(void); raw207_start(); }
  xd_stage("stage:raw207-returned");

  /* Load config.txt. When the file is missing, autogenerate a documented one
   * with the defaults; when it holds retired options -- screen_width,
   * screen_height and language among them now -- rewrite it without them so the
   * file on disk always matches what the port actually reads. */
  {
    int crc = read_config(game_path(CONFIG_NAME));
    if (crc != 0) {
      write_config(game_path(CONFIG_NAME));
      debugPrintf("[boot] %s config.txt\n", crc < 0 ? "created" : "rewrote");
    }
    debugPrintf("[boot] config: handheld=%dp docked=%dp framerate=%d\n",
                config.handheld_res, config.docked_res, config.framerate);
  }

  /* Extract the console's shared fonts and expose them where Unity's dynamic
   * font fallback looks. Must run before the modules load: libunity reads the
   * font config while building its fallback list, and an empty list is what
   * left Cyrillic/CJK blank. See nx_fonts.c. */
  nx_fonts_init(GAME_HOME);

  /* Build #349: the engine's SystemInfo probe (/proc/cpuinfo, /proc/meminfo,
   * /sys .../cpu/present|possible|cpufreq) read through our shim came back empty
   * on some boots -- "Cores = 1, Memory = 0mb" -- and those are exactly the
   * runs that then lost every builtin resource and MonoBehaviour and faulted in
   * libunity. Write those constant nodes as real files once here, before any
   * engine thread exists, so the probe uses the normal libc path. */
  synth349_prepare();

  /* Sweep Unity's case-sensitivity probe files: CASESENSITIVETEST<guid> strays
   * from older builds, plus the single hidden scratch the probe is redirected
   * to now (libc_shim.c casetest_redirect). */
  {
    DIR *dd = opendir(DATA_ROOT);
    int swept = 0;
    if (dd) {
      struct dirent *de;
      while ((de = readdir(dd))) {
        if (strncasecmp(de->d_name, "CASESENSITIVETEST", 17) == 0 ||
            strcmp(de->d_name, ".casetest") == 0) {
          char pth[320]; snprintf(pth, sizeof pth, "%s/%s", DATA_ROOT, de->d_name);
          if (unlink(pth) == 0) swept++;
        }
      }
      closedir(dd);
    }
    if (swept) debugPrintf("[boot] swept %d case-sensitivity probe file(s)\n", swept);
  }

  /* CWD fix (mirrors MMX enter_data_dir): title-override / hbloader leaves the
   * working dir at the .nro folder or the SD root, NOT the game dir. Unity &
   * il2cpp read many files through *relative* paths ("assets/bin/Data/...") and
   * our basename_fallback stats relative to cwd, so a wrong cwd silently yields
   * empty/missing reads -> NULL il2cpp classes. chdir into DATA_ROOT so every
   * relative read resolves under sdmc:/switch/aota. (Absolute "sdmc:/..."
   * reads are unaffected.) */
  {
    char cwd[256] = {0};
    getcwd(cwd, sizeof cwd);
    int rc = chdir(DATA_ROOT);
    char cwd2[256] = {0};
    getcwd(cwd2, sizeof cwd2);
    struct stat st;
    int reach_data   = stat("assets/bin/Data/data.unity3d", &st) == 0;
    int reach_meta   = stat("assets/bin/Data/Managed/Metadata/global-metadata.dat", &st) == 0;
    int reach_guid   = stat("assets/bin/Data/unity_app_guid", &st) == 0;
    debugPrintf("[boot] cwd was '%s' -> chdir(%s)=%d -> '%s'\n", cwd, DATA_ROOT, rc, cwd2);
    debugPrintf("[boot] reachable(rel): data.unity3d=%d metadata=%d unity_app_guid=%d\n",
                reach_data, reach_meta, reach_guid);
  }

  /* Force libunity to RE-EXTRACT il2cpp resources every boot. Observed: when
   * extraction is skipped (il2cpp/unity.ver present), il2cpp mmaps the extracted
   * global-metadata.dat and crashes in Class::Init(NULL); when extraction RUNS,
   * il2cpp uses the full source it reads for the copy and gets past that point.
   * The extracted copy is bad because our shim doesn't flush a writable
   * file-backed mmap back to disk, so it lands truncated. Removing the extracted
   * markers makes libunity redo the extraction each boot (uses the good source).
   * Proper fix = flush writable file-backed mmaps on munmap (tracked separately). */
  {
    /* Build #117: writable file-backed mmaps are now written back on munmap
     * (libc_shim.c wb_flush), so the extracted files persist intact and the
     * forced per-boot re-extract is disabled. If this ever regresses, the
     * symptom is a Class::Init crash when il2cpp mmaps truncated metadata;
     * re-enable the unlinks below to restore the old workaround. */
    debugPrintf("[boot] #117 mmap write-back active: extracted markers kept (no force re-extract)\n");
  }

  /* ---- asset preparation ------------------------------------------------
   * Order matters and each step is idempotent:
   *   1. adopt an existing pack, if the loose tree is already gone
   *   2. join Unity's .splitN chunks (loose installs only)
   *   3. validate -- fail by name here rather than as a black screen later
   *   4. delete Android packaging the port never reads
   *   5. build the pack, then drop the loose tree
   * Steps 2-5 only do work on the first boot after an install. */
  {
    struct stat loose;
    if (stat(game_path("assets/bin/Data/data.unity3d"), &loose) != 0 ||
        !S_ISREG(loose.st_mode))
      asset_pack_open_existing(DATA_ROOT);
  }

  if (!asset_pack_active()) {
    startup_status_begin("Preparing game data (first boot)");

    /* Reassemble Unity's 1MB .splitN chunks. The asset pack stores large
     * SerializedFiles chunked and expects libunity's AndroidSplitFile VFS (an
     * APK/AssetManager path) to stitch them; we serve plain files, so we join
     * them ourselves -- and it must happen before the pack is built, or the
     * pack would just contain the fragments. */
    startup_status_update("Joining split asset files");
    nx_join_asset_splits();
  }

  startup_status_update("Validating game data");
  check_data();

  if (!asset_pack_active()) {
    startup_status_update("Removing unused Android files");
    cleanup_android_files();

    startup_status_update("Optimizing game assets (first boot, several minutes)");
    debugPrintf("[pack] building asset pack from %s/assets\n", DATA_ROOT);
    if (!asset_pack_build(game_path("assets"), DATA_ROOT))
      fatal_error("Could not optimize the extracted assets.\n%s\n\n"
                  "The original files were kept, so you can\n"
                  "simply try again.", asset_pack_error());

    /* Only drop the loose tree once the pack is live and verified. */
    struct stat st;
    if (asset_pack_active() &&
        stat(game_path("assets/bin/Data/data.unity3d"), &st) == 0 &&
        S_ISREG(st.st_mode)) {
      startup_status_update("Removing unpacked asset files");
      remove_tree(game_path("assets"));
      create_asset_skeleton();
    }
    debugPrintf("[pack] optimization complete: %u entries\n",
                (unsigned)asset_pack_entry_count());
  } else {
    debugPrintf("[pack] using existing pack: %u entries\n",
                (unsigned)asset_pack_entry_count());
  }
  nx_build_base_apk();   /* [apk138] real zip for the jar: archive reader */
  startup_status_update("Starting the game");
  startup_status_end();

  check_syscalls();
  debugPrintf("[boot] syscalls ok\n");
  {
    extern char *fake_heap_start, *fake_heap_end;
    debugPrintf("[boot] mem layout: newlib=%u MB, mmap arena=%u MB @ %p\n",
                (unsigned)((fake_heap_end - fake_heap_start) / (1024 * 1024)),
                (unsigned)(g_mmap_arena_size / (1024 * 1024)), g_mmap_arena_base);
    debugPrintf("[heap] fake range %p..%p\n", (void *)fake_heap_start, (void *)fake_heap_end);
    /* THE line that says whether GFX_RESERVE_MB took effect. `free` must rise
     * from ~3 MB to roughly GFX_RESERVE_MB. Readable on a 720p boot, so the
     * reserve can be verified without going near the 1080p path. */
    debugPrintf("[heap] %s: heap %u MB, free for the graphics driver %u MB "
                "(GFX_RESERVE_MB=%u)%s\n",
                g_gfx_override ? "title override" : "own heap",
                g_gfx_heap_mb, g_gfx_free_mb, (unsigned)GFX_RESERVE_MB,
                g_gfx_free_mb + 16 < (unsigned)GFX_RESERVE_MB
                  ? "  <-- RESERVE DID NOT TAKE EFFECT" : "");
    if (g_gfx_base_moved)
      debugPrintf("[heap] shrink returned a different base -- restored, "
                  "reserve not applied\n");
    if (g_overcommit)
      debugPrintf("[boot] OVERCOMMIT on: heap shrunk to %u MB, freed %u MB physical; "
                  "arena reserved virtual @ %p (commit on demand)\n",
                  g_oc_heap_mb, g_oc_freed_mb, g_mmap_arena_base);
    else
      debugPrintf("[boot] OVERCOMMIT off (heap-backed): system_resource=%u MB "
                  "(svcMapPhysicalMemory needs >0; unsafe pool exhausted). map_hint=%d alias=%u MB\n",
                  (unsigned)(g_oc_sysres >> 20), g_oc_hint_map, g_oc_alias_mb);
  }

  /* Overcommit feasibility probe. Proper PROT_NONE overcommit on Switch needs a
   * physical-backing primitive (svcMapMemory in the stack region, or
   * svcMapPhysicalMemory in the alias region) plus a region large enough to hold
   * Unity's multi-GB reservations. MMX found svcMapMemory caps at ~2-3 pools (the
   * stack region is ~1GB). Log the region sizes + which mapping svc are granted so
   * we can size/choose the real overcommit (or rule it out) from real numbers. */
  {
    struct { const char *nm; int a, s; } R[] = {
      { "alias", InfoType_AliasRegionAddress, InfoType_AliasRegionSize },
      { "heap",  InfoType_HeapRegionAddress,  InfoType_HeapRegionSize  },
      { "stack", InfoType_StackRegionAddress, InfoType_StackRegionSize },
    };
    for (unsigned i = 0; i < 3; i++) {
      u64 a = 0, s = 0;
      svcGetInfo(&a, R[i].a, CUR_PROCESS_HANDLE, 0);
      svcGetInfo(&s, R[i].s, CUR_PROCESS_HANDLE, 0);
      debugPrintf("[probe] region %-5s base=0x%lx size=%u MB\n",
                  R[i].nm, (unsigned long)a, (unsigned)(s >> 20));
    }
    u64 tot = 0, used = 0;
    svcGetInfo(&tot,  InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    debugPrintf("[probe] mem total=%u MB used=%u MB free=%u MB\n",
                (unsigned)(tot >> 20), (unsigned)(used >> 20),
                (unsigned)((tot - used) >> 20));
    debugPrintf("[probe] svc hinted: MapPhysicalMemory(0x2c)=%d UnmapPhysical(0x2d)=%d "
                "MapMemory(0x24)=%d UnmapMemory(0x25)=%d\n",
                envIsSyscallHinted(0x2c), envIsSyscallHinted(0x2d),
                envIsSyscallHinted(0x24), envIsSyscallHinted(0x25));
  }

  /* Decisive probe: does svcMapMemory accept a dst in the (unmapped upper) HEAP
   * region? The stack region works but is only ~2GB (~8 regions). The heap region
   * is 8GB; its upper ~5GB sits unmapped above our heap. If svcMapMemory works
   * there too, we can host Unity's 256MB pools in ~7GB of backable address space
   * (~28 regions) without any libunity patching. Pure diagnostic: map 1 page,
   * verify the sentinel reads back, unmap. */
  {
    u64 hbase = 0, hsize = 0;
    svcGetInfo(&hbase, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&hsize, InfoType_HeapRegionSize,    CUR_PROCESS_HANDLE, 0);
    u64 probe = 0, a = hbase, end = hbase + hsize;
    while (a < end) {
      MemoryInfo mi; u32 pi;
      if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
      if (mi.addr + mi.size <= a) break;
      if (mi.type == MemType_Unmapped && mi.size >= MMAP_ARENA_ALIGN) {
        u64 al = (mi.addr + (MMAP_ARENA_ALIGN - 1)) & ~(MMAP_ARENA_ALIGN - 1);
        if (al + 0x1000 <= mi.addr + mi.size) { probe = al; break; }
      }
      a = mi.addr + mi.size;
    }
    if (probe) {
      void *src = memalign(0x1000, 0x1000);
      if (src) {
        *(volatile u32 *)src = 0xABCD1234;
        Result rc = svcMapMemory((void *)probe, src, 0x1000);
        if (R_SUCCEEDED(rc)) {
          u32 v = *(volatile u32 *)probe;
          Result u = svcUnmapMemory((void *)probe, src, 0x1000);
          debugPrintf("[heapprobe] heap-region svcMapMemory @ 0x%lx rc=0x%x read=0x%x unmap=0x%x WORKS=%d\n",
                      (unsigned long)probe, rc, v, u, v == 0xABCD1234);
          if (R_SUCCEEDED(u)) free(src);
        } else {
          debugPrintf("[heapprobe] heap-region svcMapMemory @ 0x%lx FAILED rc=0x%x\n",
                      (unsigned long)probe, rc);
          free(src);
        }
      }
    } else {
      debugPrintf("[heapprobe] no unmapped 256MB-aligned spot found in heap region\n");
    }
  }

  /* Arm the stack-region overcommit arena. The boot probe confirmed svcMapMemory
   * aliases heap pages into the stack region; Unity reserves ~2.8GB of PROT_NONE
   * pools but commits only ~80MB. Reserve a 1280MB stack-region window (cheap
   * address space) + a 256MB heap commit-pool; the OC arena (libc_shim.c) then
   * holds Unity's big reservations there and aliases pool pages in on mprotect.
   * Any failure leaves OC disabled and the engine runs on the heap-backed arena.
   * Build #124: oc_find_stack_window now stashes every usable hole and the loop
   * below arms them all as extra windows (see OC_EXTRA comment there). */
  {
    void *pool = NULL;
    size_t winsz = 0;
    void *win = oc_find_stack_window(OC_WINDOW_BYTES, &winsz);
    VirtmemReservation *rv = NULL;
    if (win && winsz) {
      virtmemLock();
      rv = virtmemAddReservation(win, winsz);   // keep libnx thread stacks out
      virtmemUnlock();
    }
    if (win && rv && winsz) {
      /* __real_memalign, NOT memalign: the wrapper routes any
       * (align >= 0x1000, size >= GPUA_MIN) request into the GPU arena, and this
       * request is both. The pool was therefore being carved out of the GPU
       * arena -- 896 of its 1152 MB -- which is why "arena 1017/1152" looked
       * like GPU pressure when real GPU buffers were only ~120 MB, and why
       * shrinking the pool by 384 MB dropped arena usage by exactly 384 MB.
       * It also poisoned g_gpu_live/bo-live, since the wrapper counts every
       * page-aligned allocation as a nouveau BO. */
      pool = __real_memalign(0x1000, OC_POOL_BYTES);
      if (pool && oc_arena_init(win, winsz, pool, OC_POOL_BYTES)) {
        debugPrintf("[oc] ARMED: window %u MB @ %p, pool %u MB @ %p, heap-backed arena %u MB "
                    "(total reserve %u MB)\n",
                    (unsigned)(winsz >> 20), win, (unsigned)(OC_POOL_BYTES >> 20), pool,
                    (unsigned)(g_mmap_arena_size >> 20),
                    (unsigned)((winsz + g_mmap_arena_size) >> 20));
        size_t total_win_va = winsz;
        for (int xi = 0; xi < g_oc_nextra; xi++) {
          virtmemLock();
          VirtmemReservation *rvx = virtmemAddReservation(g_oc_extra[xi], g_oc_extra_sz[xi]);
          virtmemUnlock();
          if (rvx && oc_arena_add_window(g_oc_extra[xi], g_oc_extra_sz[xi])) {
            total_win_va += g_oc_extra_sz[xi];
            debugPrintf("[oc] ARMED window %d: %u MB @ %p (total window VA %u MB)\n",
                        xi + 2, (unsigned)(g_oc_extra_sz[xi] >> 20), g_oc_extra[xi],
                        (unsigned)(total_win_va >> 20));
          }
        }
      }
      else
        debugPrintf("[oc] DISABLED: pool=%p init failed -> heap-backed only\n", pool);
    } else {
      debugPrintf("[oc] DISABLED: no usable stack hole (win=%p sz=%u MB rv=%p) -> heap-backed only\n",
                  win, (unsigned)(winsz >> 20), (void *)rv);
    }
  }

  /* Build #288: probe for a non-stack OC window (heap + alias regions already
   * reject aliasing; the stack region is maxed). Arms an extra window only if
   * the kernel accepts an alias test there; otherwise diagnostic only. */
  oc288_probe_nonstack_window();

  /* Build #403: one more VA-only window, in the alias region (see above). */
  oc403_alias_window();

  /* (Removed: an inherited ZOOKEEPER block that forced a PORTRAIT surface here
   * -- 1080x1920 docked / 720x1280 handheld. The Room Three is landscape, and
   * android_native_update_mode() below sets the real geometry from
   * config.handheld_res / config.docked_res. The block was dead in practice
   * because update_mode overwrote it, but it left screen_width/height holding
   * portrait values for anything that read them in between.) */

  SDL_SetMainReady();
  if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0)
    debugPrintf("SDL_Init failed: %s\n", SDL_GetError());

  /* (check_data() already ran during asset preparation above, before the pack
   * build -- validating there means a bad install is reported by name instead
   * of after several minutes of packing.) */

  /* load the three modules; libil2cpp resolves its engine calls against libunity
   * module-to-module during relocation. */
  debugPrintf("[boot] loading modules...\n");
  if (load_module(&main_mod,   LIB_MAIN)   < 0) fatal_error("Could not load %s", LIB_MAIN);
  debugPrintf("[boot] loaded libmain   @ virtbase %p\n", (void *)main_mod.load_virtbase);
  if (load_module(&unity_mod,  LIB_UNITY)  < 0) fatal_error("Could not load %s", LIB_UNITY);
  debugPrintf("[boot] loaded libunity  @ virtbase %p\n", (void *)unity_mod.load_virtbase);
  if (load_module(&il2cpp_mod, LIB_IL2CPP) < 0) fatal_error("Could not load %s", LIB_IL2CPP);
  debugPrintf("[boot] loaded libil2cpp @ virtbase %p\n", (void *)il2cpp_mod.load_virtbase);
  /* hand the il2cpp exec base to the GC stop-the-world bridge in libc_shim.c so
   * our pthread_kill can ack the Boehm GC's (undeliverable) suspend/restart
   * signals via its semaphore at il2cpp+0x3213828 (see nx_patch_os.h). */
  g_il2cpp_base = (uintptr_t)il2cpp_mod.load_virtbase;

  /* Only three modules are loaded: libmain, libunity, libil2cpp. The Room Three
   * ships no other native libraries -- its APK's lib/arm64-v8a/ holds exactly
   * those three, and its managed side declares no [DllImport] beyond __Internal.
   * (The reference port also had to stub out Firebase here; not applicable.) */
  so_finalize(&main_mod);   so_flush_caches(&main_mod);
  so_finalize(&unity_mod);  so_flush_caches(&unity_mod);
  /* Resolve the Java->Unity callback channel now that libunity is relocated.
   * Export-based, so nothing to derive -- see unity_sendmessage.h. */
  nx_sendmsg_init();
  so_finalize(&il2cpp_mod); so_flush_caches(&il2cpp_mod);
  debugPrintf("[boot] modules finalized + flushed (canary-patch disabled)\n");
  /* Build #156: log module bases once so any logged code address (canary
   * SMASH caller, crash PC/LR) maps to a module + file offset offline:
   * libunity vaddr = addr - unity base; wrapper offset = addr - main base
   * (the NRO's own segments; note the file carries a 16-byte prefix before
   * the "NRO0" header, so segment file offsets need care). */
  debugPrintf("[base] main=%p unity=%p il2cpp=%p\n",
              main_mod.load_virtbase, unity_mod.load_virtbase, il2cpp_mod.load_virtbase);
  /* #208: start the post-load reporter here (game already mapped). #207's
   * only ring report came before setmask; the sweeper then went silent, so
   * this thread is the post-load witness for ring + liveness poll. */
  { extern void live208_start(void); live208_start(); }

  /* Build #173/#175: guard mesa call sites in the wrapper's OWN .text.
   * #173's refcount site (allocator's bl -> ref helper; #174 corrected
   * the offset to NRO+0x2fd640) and #175's slab-allocator site are both
   * located by .text pattern-scan now (see gpu_arena.c), because
   * hardcoded mesa offsets go stale whenever wrapper code grows (the
   * #173 failure). Same so_patch_code path as the libunity patches,
   * verify-first inside. Runs here -- single-threaded, before
   * init_array -- so no thread can execute a site mid-patch. */
  ref173_arm();
  walk175_arm();
  free178_arm();
  mutex179_arm();
  lock272_arm();
  lock274_arm();
  lock292_arm();
  lock280_arm();
  mutex180_arm();
  signal181_arm();
  dispatch182_arm();
  worker183_arm();
  coremask184_arm();
  /* #195 REAL-THREAD PROBE: createthread185_arm() RE-ENABLED (it was
   * off since #186 only because it conflicts with bypass patch A).
   * With the bypass off, the real CreateThread path runs again and
   * its arguments are logged live under [createthread185]. */
  /* NOTE: waiter188_arm() deliberately BEFORE bypass186_arm() in #189:
   * bypass patch (B) turns the waiter+0xc8 bl into a b, which the relaxed
   * waiter check (requires a bl at +0xc8) rejects -- arming waiter188 after
   * bypass is what made #188 report 'site scan MISS'. waiter188 patches
   * only +0xe4/+0x10c, which bypass never touches, and bypass's own check
   * still passes on the coremask-patched waiter (coremask keeps +0xc8 a bl). */
  waiter188_arm();
  /* #195 REAL-THREAD PROBE: bypass186_arm() deliberately NOT called.
   * The bypass replaces the real CreateThread (patch A) and skips
   * StartThread (patch B); the #195 question -- does a real kernel
   * thread ever execute the worker entry -- needs the real path.
   * With the bypass off, the expected signature returns to pre-#187:
   * waiter lock event, flag check, syncwait park, no signal, unless
   * the real thread runs (then stage lines + [entry195] fire).
   * The #189 waiter-ordering note above is vacuous with the bypass
   * off (nothing redirects the waiter+0xc8 bl anymore). */
  createthread185_arm();
  /* #213: find the game TLS-setup fn and arm the entry wrapper (the
   * CreateThread hook substitutes the entry; the wrap itself is a no-op
   * unless the setup fn was found). */
  tls213_arm();
  entry195_arm();
  work217_arm();
  waiter219_arm();
  waiter220_arm();
  waiter221_arm();
  start251_arm();
  chain190_arm();
  spin191_arm();
  table192_arm();
  debugPrintf("[unlock231] main: calling arm\n");
  unlock231_arm();
  unlock235_arm();
  unlock277_arm();
  post237_arm();

  /* Patch libunity AFTER finalize/flush -- the same point every other libunity
   * patch below runs at. so_patch_code aliases the target pages via
   * svcMapProcessMemory, but the module's segments must be finalized (mapped
   * with their final RX perms and relocated) first; doing it right after
   * load_module faulted at boot (fbstub94: stock .so on SD, PC in the patch
   * path before finalize). */
  nx_patch_libunity((uintptr_t)unity_mod.load_virtbase);
  nx_jobsnoop_start();   /* Build #119: also here in case patching bailed early (guarded, starts once) */

  /* Build #100: fallback allocator for Unity's internal allocator.
   * REA analysis of the #99 crash (null deref at libunity.so+0xea8798 during
   * nativeRender frame 0): Unity's allocator at +0x122bbac returned null for
   * a 384-byte/tag-676 allocation, and Unity doesn't null-check before calling
   * the constructor. The 13 region-granularity patches don't touch the bucket
   * allocator, so this is likely heap exhaustion or a pool issue, not a patch
   * bug. This hook wraps the allocator: if it returns null, fall back to
   * system malloc. Defensive -- unblocks this and any future null-returns. */
  {
    uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
    /* The failing call site: bl 0x122bbac at +0xf9eac4. We patch it to call
     * our wrapper instead. */
    uintptr_t call_site = ub + 0xf9eac4;
    uintptr_t alloc_orig = ub + 0x122bbac;
    /* Store original for the wrapper */
    unity_alloc_orig_addr = alloc_orig;
    uintptr_t wrapper = (uintptr_t)unity_alloc_fallback;
    /* Verify the BL target is indeed 0x122bbac before patching */
    uint32_t bl_insn = *(volatile uint32_t *)call_site;
    int32_t bl_off = (int32_t)(bl_insn & 0x3ffffff);
    if (bl_off & 0x2000000) bl_off |= 0xfc000000;  /* sign-extend 26 bits */
    uintptr_t bl_target = call_site + ((int64_t)bl_off * 4);
    if (bl_target == alloc_orig) {
      int64_t new_off = ((int64_t)wrapper - (int64_t)call_site) / 4;
      if (new_off >= -0x2000000 && new_off < 0x2000000) {
        uint32_t new_bl = 0x94000000 | ((uint32_t)new_off & 0x3ffffff);
        so_patch_code((void *)call_site, &new_bl, sizeof(new_bl));
        debugPrintf("[alloc] hooked Unity allocator BL @+0xf9eac4 -> fallback wrapper\n");
      } else {
        debugPrintf("[alloc] wrapper too far for BL (offset %lld), hook skipped\n",
                    (long long)new_off);
      }
    } else {
      debugPrintf("[alloc] BL @+0xf9eac4 targets +0%x (not 0x122bbac), hook skipped\n",
                  (unsigned)(bl_target - ub));
    }
  }

  /* Unity 6: ChoreographerBase::Get() -> NULL (fingerprint-scanned).
   * Unity 6 blocks the frame loop on a Choreographer frame callback that no
   * Switch will ever deliver. Returning NULL makes the engine take its
   * no-choreographer path. Ported from cloverpit_nx. */
  /* 2026-10-12 Opsi A: replaced by the fake AChoreographer NDK shim
   * (unity_imports.c table). The fingerprint patch matched 0 words on
   * 6000.5.8f1 and was a no-op. */
  /* unity6_patch_choreographer(&unity_mod); */

  /* Force FMOD to use its native OpenSL ES output instead of Unity's Java
   * AudioTrack driver.
   *
   * Mechanism. Unity's AudioManager FMOD init calls FMOD::System::setOutput with
   * a requested FMOD_OUTPUTTYPE in w1, produced at +0x74c2e0 (`mov w1,w21`) --
   * derived for THIS build, see nx_patch_os.h. setOutput then walks the
   * registered output list and matches the requested constant against each
   * entry's type field:
   *     AudioTrack = 21 (0x15)   <- the default request; needs the JVM run loop
   *     OpenSL ES  = 22 (0x16)   <- callback-driven, self-driving via our shim
   * The selector immediately above the patch site is visible in the disassembly
   * as `cmp w0,#3 / mov w8,#0x15 / mov w9,#0x17 / csel / cmp w0,#2 /
   * mov w9,#0x16 / csel w21,w9,w8,eq`, so without the patch the Java AudioTrack
   * output is selected and, with no JVM consumer, stays silent.
   *
   * Fix: rewrite the requested type at the setOutput call site from
   * "mov w1,w21" to "movz w1,#22", so Unity asks FMOD for OPENSL. FMOD finds the
   * registered OpenSL output (type 22), inits it -> dlopen(libOpenSLES.so) ->
   * slCreateEngine (our opensles.c shim) -> the engine drives its own callback
   * buffer queue. No Java handshake, correct lifecycle. The registration path is
   * left untouched (both AudioTrack and OpenSL register normally with their real
   * type fields). 0x2A1503E1 (mov w1,w21) -> 0x528002C1 (movz w1,#0x16). */
  {
    uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
    uint32_t req_opensl = OS_WORD_FMOD_OPENSL; /* movz w1, #22 (FMOD_OUTPUTTYPE OPENSL) */
    /* Deus Ex Go 67f2 offset 0x74c2e0 (unique 4/4 signature match). Verify the
     * expected `mov w1,w21` before writing -- belt-and-suspenders, cannot corrupt. */
    if (*(volatile uint32_t *)(ub + OS_OFF_FMOD_OUTPUT) == OS_WORD_FMOD_STOCK) {
      so_patch_code((void *)(ub + OS_OFF_FMOD_OUTPUT), &req_opensl, sizeof req_opensl);
      debugPrintf("[fmod] output forced to OpenSL(22) @libunity+0x%x\n", OS_OFF_FMOD_OUTPUT);
    } else {
      debugPrintf("[fmod] SKIP force-OpenSL: +0x%x = 0x%08x, not `mov w1,w21` -- "
                  "libunity differs from expected 67f2 (see PORTING sec 3)\n",
                  OS_OFF_FMOD_OUTPUT, *(volatile uint32_t *)(ub + OS_OFF_FMOD_OUTPUT));
    }
    /* Frame-pacing (Swappy) force-disable. PvZ registers Swappy (9 JNI entrypoints);
     * its init brings up a Choreographer/vsync-driven thread pool that never completes
     * on Switch -- there is no Android Choreographer to deliver frame callbacks -- so
     * engine-init parks in a pthread_join at frame 0 (verified on hardware: UnityMain
     * state=join for 18s, workers hard-parked in Swappy's 0xd6xxxx wait). libunity+
     * 0x62d8a0 is the cached "is frame-pacing enabled?" getter: 13 call sites, each
     * `bl 0x62d8a0 ; tbz w0,#0,<skip>`. Forcing it to return 0 makes every site take
     * the disabled path -> plain eglSwapBuffers, no pacing threads, no join. This is
     * how the Zookeeper base already boots (it never enables Swappy). Verify-first:
     * patch only if the prologue is the expected `stp x30,x19,[sp,#-0x10]!`. */
    if (*(volatile uint32_t *)(ub + OS_OFF_PACING_GETTER) == OS_WORD_PACING_STOCK) {
      uint32_t off_pacing[2] = { 0x52800000u /* mov w0,#0 */, 0xD65F03C0u /* ret */ };
      so_patch_code((void *)(ub + OS_OFF_PACING_GETTER), off_pacing, sizeof off_pacing);
      debugPrintf("[pace] frame-pacing (Swappy) force-disabled @libunity+0x%x\n", OS_OFF_PACING_GETTER);
    } else {
      debugPrintf("[pace] SKIP Swappy-disable: +0x%x = 0x%08x, not `stp x30,x19` -- "
                  "libunity differs (see PORTING)\n", OS_OFF_PACING_GETTER,
                  *(volatile uint32_t *)(ub + OS_OFF_PACING_GETTER));
    }

    /* Neutralise FMOD's OpenSL buffer-geometry validation.
     *
     * After slCreateEngine succeeds, FMOD's OpenSL init validates the output
     * period against the DSP mixer buffer. It reads {sampleRate,
     * framesPerBuffer} from the AudioManager getProperty values (our jni_fake.c:
     * 48000 / 64) and fails with FMOD error 60 ("Error initializing output
     * device") if sampleRate == 0, OR framesPerBuffer == 0, OR
     * framesPerBuffer > (dspNumBuffers-1)*dspBufferLength even after one halving.
     * dspNumBuffers (w20) / dspBufferLength (w21) come from the game's BAKED
     * AudioSettings. If the baked buffer is degenerate (dspNumBuffers == 1 makes
     * the bound (1-1)*len = 0, which no positive period can satisfy) then
     * reporting a smaller framesPerBuffer cannot help, so we force the bound.
     *
     * The validation in THIS build (derived, see nx_patch_os.h):
     *   +0xdd5818  cbnz w8,+0xdd5828 / b +0xdd5850      <- sampleRate zero-guard
     *   +0xdd5824  cbz  w8,+0xdd5850                    <- (same, other path)
     *   +0xdd582c  cbz  w9,+0xdd5850                    <- framesPerBuffer guard
     *   +0xdd5830  sub w10,w20,#1 / mul w10,w10,w21     <- the bound
     *   +0xdd583c  b.ls +0xdd5848                       <- first check
     *   +0xdd5840  lsr w9,w9,#1 / str w9,[x19,#0x3f8]   <- one halving
     *   +0xdd584c  b.ls +0xdd585c                       <- terminal check (PATCHED)
     *
     * Patch the terminal compare-branch at +0xdd584c from `b.ls +0xdd585c`
     * (0x54000089) to an unconditional `b +0xdd585c` (0x14000004): the success
     * path always runs and builds the audio player from the sane
     * sampleRate/channels. The two zero-guards are left intact and pass (48000
     * and 64 are both non-zero). */
    uint32_t b_uncond = OS_WORD_BUFGEO_FORCE; /* b +0x10 (was b.ls) -- same local target */
    /* Deus Ex Go 67f2 offset 0xdd584c (unique 8-word signature match). Verify a real b.ls. */
    if (*(volatile uint32_t *)(ub + OS_OFF_FMOD_BUFGEO) == OS_WORD_BUFGEO_STOCK) {
      so_patch_code((void *)(ub + OS_OFF_FMOD_BUFGEO), &b_uncond, sizeof b_uncond);
      debugPrintf("[fmod] OpenSL buffer-geometry check bypassed @libunity+0x%x\n", OS_OFF_FMOD_BUFGEO);
    } else {
      debugPrintf("[fmod] SKIP buffer-geometry bypass: +0x%x = 0x%08x, not b.ls -- "
                  "libunity differs from expected 67f2 (see PORTING sec 3)\n",
                  OS_OFF_FMOD_BUFGEO, *(volatile uint32_t *)(ub + OS_OFF_FMOD_BUFGEO));
    }
  }


  /* Build #360/#361: SystemInfo's CPU topology is forced to the real homebrew
   * shape (3 cores 0-2, all "big", mask 0x7), instead of trusting Unity's own
   * classification of our synthetic /proc + /sys nodes.
   *
   * #360 was WRONG and its log test proves the real struct layout: it stored
   * x0 = 3 | 7<<32 and x1 = 0, and Unity then printed
   *     Unity: SystemInfo CPU = ARM64, Cores = 10, Memory = 512mb
   *     Unity: SystemInfo ARM big.LITTLE configuration: 3 big (mask: 0x0), 7 little (mask: 0x0)
   * i.e. low dword of x0 = bigCount, high dword of x0 = littleCount
   * (Cores = +0x123f900 = bigCount + littleCount = 10), and x1 = bigMask |
   * littleMask<<32 (both 0 here). With 10 worker threads whose affinity mask was
   * 0x0, asset loading went racing: 366x "referenced script ... is missing",
   * 358x "different serialization layout", 19x "Internal-ErrorShader.shader
   * could not be loaded", then a load of [x8 + w2*8] with w2 = -1 in
   * libunity+0xc43dd8 (virtual-method table lookup, x0 object's first field was
   * 0xffffffff80000000) -> data abort esr=0x92000004 far=0xfffffffffffffff8.
   * So #361 writes x0 = 3 (big) / 0 (little) and x1 = 0x7 (bigMask) / 0
   * (littleMask), which is exactly what test #352 and #358 printed when the
   * gatherer happened to classify correctly:
   *     Cores = 3, Memory = 512mb
   *     3 big (mask: 0x7), 0 little (mask: 0x0)
   *
   * Why #358 was not enough: #358 replaced the big.LITTLE *filter* word load at
   * +0x123f108 with `mov w9, #-1`, and test #359 had that patch applied
   * (`[cpu358] big.LITTLE mask filter disabled`) and still printed
   *     Unity: SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb
   *     Unity: SystemInfo ARM big.LITTLE configuration: 1 big (mask: 0x4)
   * -- so the filter was not the source; the per-core classification itself
   * came back one-core (0x4 = core 2 only) in that run and 0x7 in b358.
   *
   * Capstone-verified chain in this libunity (all offsets verified against
   * .rea_in/x/arm64-v8a/libunity.so):
   *   +0x1107944  "SystemInfo CPU = %s, Cores = %d, Memory = %dmb"
   *               w2 = bl +0x123f900 (cores), w3 = bl +0x123f5fc (memory mb)
   *   +0x123f900  pthread_once(+0x17dca40, init +0x123f718) then
   *               w0 = [0x17dc988] + [0x17dc990]      <- bigCount + littleCount
   *   +0x123f718  init: bl +0x123ef18 (gatherer), stp x0,x1,[0x17dc988]
   *               x0 = bigCount | littleCount<<32, x1 = bigMask | littleMask<<32
   *               (layout confirmed by the #360 log test, see above)
   *   +0x123ef18  gatherer ends by classifying (bl +0x123e8fc) and returning
   *               that pair through the #358 filter block at +0x123f104.
   * The gatherer's inputs are provably identical in the healthy and the broken
   * run -- test #359's own traces show fscanf reading cpu_capacity = 1024 and
   * cpuinfo_max_freq = 0 for cpu0, cpu1 AND cpu2, /proc/cpuinfo 543 B,
   * /sys/.../{present,possible} = "0-2", and sysconf(NPROCESSORS) = 3 -- yet the
   * packed pair differs between runs, so something the traces do not cover (the
   * struct is built once per process and its per-core "valid"/part fields come
   * from a /proc/cpuinfo parse) makes the classification nondeterministic.
   * Cores=1 also starves the job queue: b359 crashed at frame 1 in
   * libunity+0xe344c0 (NULL element in a resource list) with every MonoBehaviour
   * reported as "referenced script (Unknown)" -- the documented
   * Cores=1/Memory=0 failure mode of this port (#349).
   *
   * Fix: short-circuit the gatherer's return, not its inputs. At +0x123f104 the
   * five words that compute/apply the filter become
   *     mov  x0, #3                 ; bigCount    = 3, littleCount = 0
   *     mov  x1, #7                 ; bigMask     = 0x7 (cores 0,1,2),
   *                                 ; littleMask  = 0
   *     nop
   *     nop
   *     b    +0x123f144             ; straight to the return path
   * so both readers (+0x123f718's cache and every later getter) see 3 cores /
   * 0x7 no matter what the /proc + /sys parse produced. The struct build and the
   * per-core /sys reads still run unchanged (they are harmless), only the
   * answer is pinned. Verify-first: the site must still be the stock
   * `adrp x8, #0x16fc000`; #358's patched word is inside the range we rewrite.
   *
   * Memory is pinned the same way: +0x123f5fc is the getter the printf reads
   * (bl +0x1240934; ldr x8,[x0,#8]; lsr x0,x8,#0x14 => MB). It returned 0 in
   * b359 even though /proc/meminfo was read correctly (189 B, MemTotal 524288
   * kB), i.e. the same one-shot cached-struct defect. `mov w0,#512 ; ret`
   * matches what this port already publishes through sysconf(PHYS_PAGES) and
   * the synthetic meminfo. */
  {
    const uint32_t stock_spare = 0xF81F0FFEu;  /* str x30, [sp, #-0x10]!  @+0x123f5fc */
    const uint32_t stock_bl    = 0x940004CDu;  /* bl +0x1240934            @+0x123f600 */
    const uint32_t stock_adrp  = 0xB00025E8u;  /* adrp x8, #0x16fc000      @+0x123f104 */
    /* +0x123f104: force bigCount=3/little=0, bigMask=0x7/littleMask=0, return. */
    const uint32_t topo[5] = {
      0xD2800060u,   /* mov  x0, #3                ; 3 big, 0 little */
      0xD28000E1u,   /* mov  x1, #7                ; big mask 0x7   */
      0xD503201Fu,   /* nop                        */
      0xD503201Fu,   /* nop                        */
      0x1400000Cu,   /* b    +0x123f144            */
    };
    /* +0x123f5fc: systemMemorySize() -> 512 MB. */
    const uint32_t mem[2] = { 0x52804000u /* mov w0, #512 */, 0xD65F03C0u /* ret */ };
    uintptr_t ub    = (uintptr_t)unity_mod.load_virtbase;
    uintptr_t site  = ub + 0x123f104u;
    uintptr_t msite = ub + 0x123f5fcu;
    if (*(volatile uint32_t *)site == stock_adrp) {
      so_patch_code((void *)site, topo, sizeof topo);
      debugPrintf("[cpu361] topology pinned: 3 big (mask 0x7), 0 little @libunity+0x123f104\n");
    } else {
      debugPrintf("[cpu361] SKIP topology pin: +0x123f104 = 0x%08x, not `adrp x8,#0x16fc000`\n",
                  *(volatile uint32_t *)site);
    }
    if (*(volatile uint32_t *)msite == stock_spare &&
        *(volatile uint32_t *)(msite + 4) == stock_bl) {
      so_patch_code((void *)msite, mem, sizeof mem);
      debugPrintf("[cpu360] SystemInfo memory pinned: 512 MB @libunity+0x123f5fc\n");
    } else {
      debugPrintf("[cpu360] SKIP memory pin: +0x123f5fc = 0x%08x / 0x%08x, not the expected getter\n",
                  *(volatile uint32_t *)msite, *(volatile uint32_t *)(msite + 4));
    }
  }

  /* The main thread runs init_array + the engine lifecycle; give it its own
   * stable bionic TLS for the stack-protector guard (tpidr_el0+0x28). */
  static uint8_t main_tls[BIONIC_TLS_SIZE] __attribute__((aligned(16)));
  install_bionic_tls(main_tls);

  debugPrintf("[boot] running init arrays...\n");
  so_execute_init_array(&main_mod);
  so_execute_init_array(&unity_mod);
  so_execute_init_array(&il2cpp_mod);
  so_free_temp(&main_mod); so_free_temp(&unity_mod); so_free_temp(&il2cpp_mod);
  debugPrintf("[boot] init arrays done\n");

  /* fake JNI + our environment, then HID */
  jni_init();
  unity_environment_init(DATA_ROOT);
  android_native_update_mode();
  /* From here the EGL surface owns the display, so an on-screen fatal message is
   * no longer possible -- fatal_error() logs and exits instead of aborting
   * inside consoleInit(). See error.c. */
  fatal_error_display_busy(1);
  android_native_input_init();
  debugPrintf("[boot] jni + env + hid ready\n");

  /* [aud140] Preload FMOD NOW, through the same boot loader path as the
   * trio, while memory is plentiful. Build #139 loaded libfmod.so lazily
   * from dlopen_fake deep into runtime: the module loaded and resolved,
   * but so_execute_init_array then faulted reading the FIRST .init_array
   * entry (FAR = virtbase + 0x16BA98, a translation fault on a file-backed
   * page mid-image) -- the late load landed with a hole in it. Loading
   * here makes the later dlopen(/fmod) a dedupe hit. jni_init() has run,
   * so nx_dynload's JNI_OnLoad(fake_vm) call gets a working fake env. */
  debugPrintf("[aud140] preloading FMOD libraries...\n");
  nx_dynload("libfmod.so");
  nx_dynload("libfmodstudio.so");
  debugPrintf("[aud140] FMOD preload done\n");

  /* resolve UnityPlayer natives (load_virtbase + recovered offsets) */
  Unity_initJni                  = (fn_initJni) UNITY_RESOLVE(unity_mod, OFF_initJni);
  Unity_nativeRecreateGfxState   = (fn_gfxstate)UNITY_RESOLVE(unity_mod, OFF_nativeRecreateGfxState);
  Unity_nativeSendSurfaceChanged = (fn_v)       UNITY_RESOLVE(unity_mod, OFF_nativeSendSurfaceChangedEvent);
  Unity_nativeRender             = (fn_z)       UNITY_RESOLVE(unity_mod, OFF_nativeRender);
  Unity_nativeInjectEvent        = (fn_inject)  UNITY_RESOLVE(unity_mod, OFF_nativeInjectEvent);
  Unity_nativeResume             = (fn_v)       UNITY_RESOLVE(unity_mod, OFF_nativeResume);
  Unity_nativeFocusChanged       = (fn_vz)      UNITY_RESOLVE(unity_mod, OFF_nativeFocusChanged);
  Unity_nativeDone               = (fn_z)       UNITY_RESOLVE(unity_mod, OFF_nativeDone);
  Unity_nativeApplicationUnload  = (fn_v)       UNITY_RESOLVE(unity_mod, OFF_nativeApplicationUnload);
  debugPrintf("[boot] entry points resolved (initJni=%p render=%p)\n",
              (void *)Unity_initJni, (void *)Unity_nativeRender);

  /* re-assert the guard right before handing control to the engine, so no
   * intervening libnx/jni setup left tpidr in an unexpected state */
  install_bionic_tls(main_tls);

  /* drive the lifecycle the Java UnityPlayer would */
  extern void *fake_env, *fake_unityplayer_thiz, *fake_context_obj, *fake_surface_obj;
  extern void *fake_vm;

  /* Call libunity's real JNI_OnLoad(fake_vm) FIRST. It runs jni::Initialize(),
   * which caches the JavaVM into libunity's internal JNI manager; without this
   * ScopedJNI/LocalScope inside initJni get a NULL JNIEnv and crash. It also
   * AttachCurrentThread()s and RegisterNatives() for each subsystem (our fake
   * env handles FindClass/RegisterNatives as safe no-ops). */
  {
    typedef int (*fn_jnionload)(void *vm, void *reserved);
    fn_jnionload Unity_JNI_OnLoad = (fn_jnionload)UNITY_RESOLVE(unity_mod, OFF_JNI_OnLoad);
    debugPrintf("[boot] calling JNI_OnLoad(fake_vm)...\n");
    int jver = Unity_JNI_OnLoad(fake_vm, NULL);
    debugPrintf("[boot] JNI_OnLoad returned 0x%x\n", jver);
  }

  /* Register the JavaVM with the il2cpp runtime. il2cpp caches the VM in a
   * global it later checks; without it, il2cpp logs "Java VM not initialized"
   * and every managed AndroidJNI / AndroidJavaObject call (the Twitter SDK +
   * the SWIG-wrapped AppUtil module the first scene initializes) fails, hanging
   * scene load.
   *
   * We do NOT call libil2cpp's JNI_OnLoad: its first action is a log via
   * __android_log_print, whose GOT slot in libil2cpp is mis-bound (resolves to
   * a heap address -> Instruction Abort). Its only *essential* effects are two
   * global stores (verified by disassembling THIS PvZ 62f1c1 libil2cpp's
   * JNI_OnLoad @ 0x12ff760): cache the VM at il2cpp+0x2fff750, and store the JNI
   * handler fn-ptr (il2cpp+0x12ff7a4, which the reg-fn @0x1371358 writes) at
   * il2cpp+0x30007f8. Both land in this build's RW segment. Replicate the two
   * stores. Addresses derived in nx_patch_os.h. */
  {
    uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
    /* #337: the two stores below are now OPT-IN.
     *
     * Test #336 set them at the correct addresses for THIS libil2cpp for the
     * first time, and the engine crashed before the title screen:
     *     [xd] faulting thread tid=1738 (Loading.PreloadManager)
     *     [xd] desc=0x100 pc=0x0 far=0 esr=82000005   (instruction abort, a
     *          jump to NULL) at libunity+0xf3fb7c, LR libunity+0xf3fb80 --
     *          a `blr` of a callback slot that read back as zero.
     * Everything else #336 added (audio rate, resampler, InputDevice bridge)
     * is dormant at that point in boot -- FMOD's AudioDevice.init never ran
     * (no [aud143] line, no audout sink), while the JavaVM was already armed
     * 3000 log lines earlier, and "Java VM not initialized" is gone from the
     * log for the first time. #335, with the same engine but a VM the runtime
     * could not see, loaded to the title screen. So the VM hand-off is the
     * only #336 change that can own this crash, and it stays behind a flag
     * until we know which JNI hand-off it unlocks:
     *     create sdmc:/switch/aota/vm_on   -> registration ON  (test path)
     *     no file (default)               -> registration OFF (#335 boot)
     * The toggle keeps one NRO able to answer both questions in one boot. */
    /* #340: registration is ON by default. Test #339 ran with the flag file
     * present and logged "#339 InputDevice bridge ENABLED" +
     * "#337 il2cpp JavaVM ENABLED (vm_on present)", so the default build now
     * matches that configuration -- no file needed on the SD card. The file
     * sdmc:/switch/aota/vm_off takes it back to the #335 hand-off (VM not
     * visible to the runtime) for an A/B boot from the same .nro. */
    int vm_off = 0;
    { struct stat st;
      if (stat("sdmc:/switch/aota/vm_off", &st) == 0 || stat("vm_off", &st) == 0) vm_off = 1; }
    if (!vm_off) {
      *(void **)(b + OS_IL2CPP_VM_GLOBAL)   = fake_vm;
      *(void **)(b + OS_IL2CPP_HANDLER_PTR) = (void *)(b + OS_IL2CPP_HANDLER_FN);
      debugPrintf("[boot] #340 il2cpp JavaVM ENABLED (default; no vm_off): vm=%p handler=%p\n",
                  fake_vm, (void *)(b + OS_IL2CPP_HANDLER_FN));
    } else {
      debugPrintf("[boot] #340 il2cpp JavaVM DISABLED (vm_off present): Rewired/Unity input will "
                  "still report \"Java VM not initialized\"; delete sdmc:/switch/aota/vm_off to re-arm it\n");
    }
    nx_boot_il2cpp_hacks();   /* install Time.get_* hooks; GC handled by bridge */
    /* Must be armed here, not from the render loop: this title's first
     * Resources.Load calls happen during boot-scene script init, well before
     * frame 2. Installing into an unresolved cache slot is the expected case --
     * see the OS_RES_LOAD_* comment. */
    nx_install_res_trace();
    /* Same timing requirement as the Resources trace: the NRE this title throws
     * happens during boot-scene init, well before frame 1. */
    nx_install_nre_trace();
    nx_install_fps_override();
    nx_install_bsa_bypass();
  }

  debugPrintf("[boot] calling initJni...\n");
  Unity_initJni(fake_env, fake_unityplayer_thiz, fake_context_obj, 0, NULL);
  debugPrintf("[boot] initJni returned; nativeRecreateGfxState...\n");
  Unity_nativeRecreateGfxState(fake_env, fake_unityplayer_thiz, 0, fake_surface_obj);
  debugPrintf("[boot] gfx state created; sendSurfaceChanged...\n");
  Unity_nativeSendSurfaceChanged(fake_env, fake_unityplayer_thiz);
  debugPrintf("[boot] surface change sent; resuming + focusing player loop\n");

  /* CRITICAL: on Android the Unity player loop only advances Update/coroutines/
   * animation when the app is RESUMED and FOCUSED. The Java UnityPlayer drives
   * this from onResume()/onWindowFocusChanged(). We had been calling only
   * initJni + gfx + render, so the engine stayed paused: it loaded the boot
   * scene and ran Awake/Start once (hence Firebase init), then rendered a frozen
   * frame forever without ticking a single Update or coroutine -- which is why
   * StartInitializer.InitUpdate was never called. Issue the resume + focus
   * transitions the lifecycle normally would before the render loop. */
  Unity_nativeResume(fake_env, fake_unityplayer_thiz);
  Unity_nativeFocusChanged(fake_env, fake_unityplayer_thiz, 1 /* hasFocus */);

  /* GC off BEFORE the first frame -- see OS_DISABLE_IL2CPP_GC in
   * nx_patch_os.h. This point is deliberate: after surface setup (so the GC
   * has finished its own init and gc_disable will not block on a lock held by a
   * thread that has not started) and before the first nativeRender (so no
   * allocation-triggered collection can race us). */
#if OS_DISABLE_IL2CPP_GC
  {
    void (*gc_set_mode)(int) =
        (void (*)(int))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_gc_set_mode");
    void (*gc_disable)(void) =
        (void (*)(void))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_gc_disable");
    if (gc_set_mode) gc_set_mode(1);      /* 1 == manual */
    if (gc_disable)  gc_disable();
    debugPrintf("[gc] il2cpp GC DISABLED before frame 0 (set_mode=%s disable=%s); "
                "UnloadUnusedAssets will no longer stop the world\n",
                gc_set_mode ? "ok" : "ABSENT", gc_disable ? "ok" : "ABSENT");
  }
#else
  debugPrintf("[gc] il2cpp GC left enabled -- stop-the-world handled by the "
              "pthread_kill bridge in libc_shim.c\n");
#endif

  debugPrintf("[boot] resumed + focus=true; entering render loop\n");
  g_in_render_loop = 1; /* #260: vsync-bind gate (imports.c) opens now */
#if OS_HAVE_TIME_FIX
  nx_install_time_fix();   /* PvZ: hook Update + start clock thread BEFORE the first (blocking) nativeRender */
#endif
  /* Unity 6 vsync: start the counter bumping thread. The engine's WaitVSync()
   * blocks on a vsync counter that nothing on Switch advances. This thread
   * bumps it at ~60Hz once the counter address is bound (via vsync_bind_counter
   * when the vsync wait pattern is detected). Ported from cloverpit_nx. */
  vsync_start();

  diag_thread_register(NULL, 0);
  diag_set_name(NULL, "NX_UIMain");   // the thread that drives nativeRender
  /* #264: bracket Full RAM's pre-frame-0 park (test #263: the main thread
   * never reached the [render263] marker after diag_watchdog_start()).
   * This line proves diag_thread_register + diag_set_name returned. */
  debugPrintf("[render264] diag registered, starting watchdog\n");
  /* #269: identify the main thread's game TLS id (the lock-word owner
   * value). Test #268 parked the main thread in ArbitrateLock on a
   * mutex held by thread 33279; this line says whether 33279 IS the
   * main thread (self-deadlock) or someone else (holder-parked). */
  debugPrintf("[tls269] main gtid=%u\n", game_tls_tid());
  /* #270: lock-free record -- the debugPrintf above dropped in test #269 */
  gtid270_log("main", 0, game_tls_tid());
  /* #332: test #331's log stopped exactly here (before diag_watchdog_start's
   * first line reached the ring), so this window is bracketed with fsync'd
   * markers: the last one printed names the call that never returned. */
  xd_stage("stage:gtid-logged");
  /* Watchdog re-enabled (fbstub88) with the snapshot-ordering fix: stacks are
   * now walked while the target thread is PAUSED (the fbstub86 self-crash came
   * from resuming first and walking a live stack). 6s thresholds. Its job now:
   * catch the first-present hang and dump the thread blocked in eglSwapBuffers. */
  diag_watchdog_start();
  xd_stage("stage:watchdog-returned");
  /* #263: bracket Full RAM's pre-frame-0 park (test #262: the main thread
   * never reached nativeRender frame 0). This line proves the preamble
   * completed up to the loop. */
  debugPrintf("[render263] watchdog started, entering frame loop\n");
  /* [inp285] the input feed now runs on its own 60 Hz thread (started
   * here, after input init + inject resolve): at ~1 FPS the per-frame feed
   * polled at ~1 Hz and every tap ended before the next poll (test #284:
   * ZERO touch events injected all run). The feed call is removed from
   * the loop below. */
  android_native_start_feed_thread((uint8_t (*)(void*,void*,void*,int))Unity_nativeInjectEvent,
                                   fake_env, fake_unityplayer_thiz);
  xd_stage("stage:feed-returned");

  int frame = 0;
  /* #391: why the loop was left (0 = still running). Filled below. */
  int exit391_reason = 0;
  xd_stage("stage:loop-enter");
  while (appletMainLoop() && !jni_quit_requested) {
    diag_frame(frame);   // heartbeat: lets the watchdog see progress (or its absence)
    if (frame == 0) xd_stage("stage:frame-heartbeat");
    /* #300: the game's TLS setup rewrites TLS[0x1e4] on the main thread;
     * keep libnx's real handle in place so mutexLock's arbitration has a
     * valid owner handle. Bounded: the slot settles within a few frames. */
    if (frame < 600) tag299_fix_main();
    if (frame == 0) xd_stage("stage:tag299-returned");
    nx_time_tick();      // advance our managed-Time clock once per frame
    if (frame == 0) xd_stage("stage:time-returned");
    /* fbstub42: the engine clock is now fixed at its true source by the
     * TimeManager::Update entry hook (installed at boot, see nx_install_time_fix):
     * Update is re-driven each frame with newTime = GetTimeSinceStartup(), so all
     * deltaTime variants advance and the PreloadManager can integrate. No per-frame
     * field poking needed here. */
    android_native_update_mode();
    if (frame == 0) xd_stage("stage:updmode-returned");
    /* [inp285] the input feed runs on its own 60 Hz thread now (started
     * before the loop); the per-frame feed_hid call + the #263 frame-0
     * marker are removed -- the main thread no longer runs feed_hid. */
    /* Build #99: log nativeRender invocations. Build #98 showed 0 eglSwapBuffers
     * with main "running" -- we need to know if nativeRender is even being
     * called, and whether it returns or blocks. */
    /* #309: bracketing frame 0 on the LOCK-FREE channel too. Test #308's
     * debug.log lost its tail at the il2cpp start stall (a debugPrintf can be
     * dropped or wedged, and a hung process never flushes), so "did the call
     * even happen, did it return" was unanswerable from the log. xd_stage
     * writes and fsyncs its own fd, so these two lines survive a hang. */
    if (frame == 0) xd_stage("stage:render0-call");
    nx_asmprobe(frame);   /* #417: one-shot il2cpp assembly census, frame 1 */
    /* #424: switch the il2cpp API recorder to its scene-load budget here.
     * #423 showed every [api418] line was spent before this point, so the
     * recorder was silent while the missing-script errors were printed. */
    { extern void nx_api424_arm(void); if (frame == 1) nx_api424_arm(); }
    { extern void nx_api467_probe(void); if (frame == 1) nx_api467_probe(); }
    debugPrintf("[render] nativeRender frame=%d calling...\n", frame);
    int render_ret = Unity_nativeRender(fake_env, fake_unityplayer_thiz);
    if (frame == 0) xd_stage("stage:render0-returned");
    debugPrintf("[render] nativeRender frame=%d returned %d\n", frame, render_ret);
    { /* [fps139] render throughput, quantified: test #138 showed the 60Hz
       * pacing ticker (frame counter 600) far ahead of nativeRender
       * completions (~118) in the same window -- measure the real rate. */
      static uint64_t fps_t0;
      static int fps_n;
      struct timespec fps_ts;
      clock_gettime(CLOCK_MONOTONIC, &fps_ts);
      uint64_t fps_now = (uint64_t)fps_ts.tv_sec * 1000 +
                         (uint64_t)fps_ts.tv_nsec / 1000000;
      if (!fps_t0) fps_t0 = fps_now;
      if (++fps_n >= 300) {
        uint64_t dt = fps_now - fps_t0;
        debugPrintf("[fps139] %d frames in %llu ms = %.1f fps "
                    "(avg %.2f ms/frame)\n",
                    fps_n, (unsigned long long)dt,
                    dt ? fps_n * 1000.0 / (double)dt : 0.0,
                    dt ? (double)dt / fps_n : 0.0);
        fps_t0 = fps_now;
        fps_n = 0;
      }
    }
    if (!render_ret) { exit391_reason = 1; break; }   /* #391: engine wants out */
    if (frame == 0) {
      /* fbstub42: install the native engine-clock fix first thing. Drives
       * TimeManager::Update with a live newTime so deltaTime / m_Time advance for
       * native readers (PreloadManager), unblocking async scene loads. */
      /* nx_install_time_fix() moved before the render loop (installs too late here:
       * PvZ's first nativeRender blocks on the scene load and never returns). */
      /* Time.get_* hooks are installed at boot (nx_boot_il2cpp_hacks, right after
       * the JavaVM global is set). This call is a self-skipping backstop only. */
      nx_boot_il2cpp_hacks();
    }
    if (frame < 5 || (frame % 120) == 0) debugPrintf("[boot] frame %d rendered\n", frame);
    /* NOTE: The Room Three built a read-only SlotManager probe in here to chase
     * a stuck SELECT PROFILE screen. That is a symptom of ITS build, not a
     * known problem in this one, and its addresses do not carry over -- so the
     * probe is parked in tools/slot_probe_template.c with this game's field
     * layout already filled in, rather than shipped half-derived. Revive it
     * only if the profile screen actually misbehaves. */
    /* Ask the managed runtime what it thinks exists. Must be here, after
     * nativeRender returned: this is the Unity main thread. */
    nx_managed_probe(frame);
    /* Opens the send window and runs the one-shot channel self-test. Must be
     * here for the same reason as the probe: this is the Unity main thread. */
    nx_sendmsg_frame(frame);
    /* Runs twice, late, after every other diagnostic has been flushed -- see
     * the OS_SCENE_CENSUS_LIST comment on why the timing is deliberate. */
    nx_scene_census(frame);
    frame++;
  }

  /* Commit any sensitivity change made inside the last 3 seconds -- the pointer
   * normally debounces its own save, so quitting quickly after a D-pad tweak
   * would otherwise lose it. */
  /* Build #391: #390 left this loop with no fault at all -- no `[exit314]`
   * line, no `USER EXCEPTION`, no creport, and debug.log's last line is cut
   * mid-write (the flusher died with the process). Two paths leave the loop
   * silently: `nativeRender` returning 0, and the applet/JNI quit. Both end
   * in the silent shutdown right below, so name the reason here and fault on
   * it: Atmosphere's creport then records code=100+reason (1 = render
   * returned 0, 2 = applet loop ended, 3 = JNI finish/exitApp) and the
   * caller. Nothing changes for a normal exit -- this path is only ever
   * taken on the way out. */
  if (!exit391_reason)
    exit391_reason = jni_quit_requested ? 3 : 2;
  debugPrintf("[exit391] loop left reason=%d frame=%d jni_quit=%d -- faulting for creport #391\n",
              exit391_reason, frame, (int)jni_quit_requested);
  nx_diag_exit_fault(1, 100ul + (unsigned long)exit391_reason,
                     (unsigned long)(uintptr_t)__builtin_return_address(0));

  android_native_input_shutdown();

  Unity_nativeApplicationUnload(fake_env, fake_unityplayer_thiz);
  Unity_nativeDone(fake_env, fake_unityplayer_thiz);

  opensles_shutdown();
  SDL_Quit();
  socketExit();

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
