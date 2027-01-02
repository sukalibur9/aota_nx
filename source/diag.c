/* diag.c -- see diag.h. Frame-1 black-hang instrumentation.
 *
 * This software may be modified and distributed under the terms of the MIT
 * license. See the LICENSE file for details.
 */
#define _GNU_SOURCE
#include <switch.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>   /* aligned_alloc/free for the #265 heap-lock probe */
#include <stdarg.h>
#include <stdint.h>
#include <fcntl.h>    /* #290: open() for the lossless wd290.log */
#include <unistd.h>   /* #290: write() for the lossless wd290.log */

#include "diag.h"
#include "util.h"   /* debugPrintf */
#include "so_util.h" /* so_find_module_by_addr for backtrace symbolication */

/* #332: fsync'd stage markers (see nx_exception_dump.c). xd_stage writes the
 * newlib fds as well; xd_stage_raw only the pre-opened FsFile, so it is safe
 * from a thread that runs while the main thread may be wedged. */
extern void xd_stage(const char *tag);
extern void xd_stage_raw(const char *tag);

/* #378 RAM-only lifebeats, one per witness thread (defined here, bumped in the
 * loops below, read only by the stall catcher). */
volatile u64 g_lb_catcher, g_lb_sentinel, g_lb_alive2, g_lb_wd;

/* #431: one RAM stage word per witness thread, so the snoop thread -- the only
 * channel that survived the #430 freeze (debug.log stopped mid-line, wd290
 * after dump #3, sentinel after n=25, alive.log empty) -- can say WHERE each
 * of them stopped instead of only that its file went quiet. Values: 10 = just
 * woke from its sleep, 11 = entered a write/scan, 12 = returned from it,
 * 13 = about to fault (catcher), 20/21 = inside a raw fs write and returned. */
volatile unsigned g_st431_cat, g_st431_sent, g_st431_alive, g_st431_wd;

void diag431_beacons(char *b, size_t n) {
  if (!b || !n) return;
  snprintf(b, n, "lb=%llu/%llu/%llu/%llu st=%u,%u,%u,%u",
           (unsigned long long)g_lb_catcher,
           (unsigned long long)g_lb_sentinel,
           (unsigned long long)g_lb_alive2,
           (unsigned long long)g_lb_wd,
           g_st431_cat, g_st431_sent, g_st431_alive, g_st431_wd);
}

/* ------------------------------------------------------------------ tunables */
#define DIAG_MAX_THREADS   96
#define DIAG_POLL_NS       (1000ull * 1000ull * 1000ull)   /* watchdog tick: 1s */
#define DIAG_STALL_NS      (6000ull * 1000ull * 1000ull)   /* declare stall: 6s  */
#define DIAG_REDUMP_NS     (6000ull * 1000ull * 1000ull)   /* re-dump cadence    */
/* #291: periodic snapshots. Test #290 (build #289) proved the progress
 * heartbeat is blind to the boot park: g_last_progress is only refreshed
 * BETWEEN nativeRender calls, so while frame 0 runs for minutes the stall
 * timer does fire -- yet debug.log held no [wd] STALL at all, while the
 * frame-0 park left the log mid-nativeRender. Whatever silences the dump
 * (wedged poll sleep, dropped line, dump path) must not also hide the
 * thread table, so take a bounded series of UNCONDITIONAL snapshots in the
 * first minute. Six dumps at 10s intervals: their presence proves the
 * watchdog thread runs and shows where frame 0 sits; their ABSENCE is just
 * as informative (the watchdog never got scheduled). */
#define DIAG_STATE_NS      (2000ull * 1000ull * 1000ull)   /* snapshot cadence   */
#define DIAG_STATE_DUMPS   10
/* #292: test #291 answered "did the watchdog thread start?" -- wd290.log holds
 * exactly one line, "[wd291] watchdog thread running", and then NOTHING, not
 * even the first STATE #1 at 10 s. Either the first 1 s poll sleep never
 * returned or the whole process (every thread, including this one) stopped at
 * the same moment debug.log did. Three markers settle it without guessing:
 *   [wd292] awake n=..        printed right after each poll sleep returns
 *                             -> a frozen n means the sleep never returns;
 *   [wd] snap <name>: pause   printed before svcSetThreadActivity, so a dump
 *                             that hangs names the exact thread it hung on;
 *   [s292] alive n=..         an independent sentinel thread on its own file
 *                             -> silence there means a process-wide freeze,
 *                             not a watchdog-only problem.
 * First snapshot at 2 s instead of 10 s: the process died inside the first
 * seconds of the render loop, earlier than any 10 s cadence could observe. */

typedef struct {
  volatile int          in_use;
  uint64_t              tid;            /* svcGetThreadId — matches crash reports */
  Handle                handle;         /* real thread handle for svcGetThreadContext3 */
  uintptr_t             tp;             /* #298: this thread's tpidrro_el0, captured
                                         * at registration -- the key that maps a
                                         * mutex holder (holder_tp from the lock
                                         * path) to its thread for PC sampling */
  pthread_t             pth;            /* host handle, for setname target match  */
  char                  name[32];
  const void           *entry;
  int                   is_main_engine;
  /* live wait beacon */
  volatile int          wait_kind;
  volatile const void  *wait_obj;
  volatile uint64_t     wait_since;     /* tick (raw) when current wait began     */
  /* liveness counters */
  volatile uint64_t     waits_total;
  volatile uint64_t     wakes_total;
  volatile uint64_t     futex_spins;
  volatile uint64_t     last_active;    /* tick of last beacon activity           */
  int                   stack_idx;      /* #518: g_thr426 index of this stack, -1  */
  volatile int          in_fs;          /* #327: inside an fs request right now   */
  /* Build #367: the same protection for the fs calls that go through the libc
   * shim (open/stat/opendir/mkdir). #366 was lost to this: the watchdog saw the
   * main thread "not in fs" while it sat in fsdev_stat -> fsFsOpenCommon ->
   * svcSendSyncRequest, paused it there (#304), and from that moment no fs call
   * in the process completed again. The shim names the call it is inside, so a
   * dump also shows WHICH path was in flight. */
  volatile int          fs_depth;       /* >0: inside a shim fs call              */
  char                  fs_op[20];
  char                  fs_path[200];
} DiagThread;

static DiagThread       g_threads[DIAG_MAX_THREADS];
static Mutex            g_reg_lock;     /* zero-init libnx Mutex == unlocked       */
static __thread DiagThread *self;       /* this thread's slot (host TLS)           */

/* #329: set right before the wedge catcher faults on purpose. The exception
 * handler checks it and skips its own (fs-based) dump so Atmosphere's creport
 * writes the report -- the only dump channel that still works once the FS
 * session is wedged. */
volatile int g_wedge_break;

static volatile int      g_dump_periodic;   /* #291: header text selector      */
static volatile int      g_frame = -1;
static volatile uint64_t g_last_progress;   /* tick of last diag_frame()           */
static volatile int      g_wd_started;
static Thread            g_wd_thread;

/* ------------------------------------------------------------------ helpers */
static inline uint64_t now_tick(void) { return armGetSystemTick(); }
static inline uint64_t tick_to_ns(uint64_t t) { return armTicksToNs(t); }

static const char *wait_kind_name(int k) {
  switch (k) {
    case DIAG_W_COND:   return "cond_wait";
    case DIAG_W_JOIN:   return "join";
    case DIAG_W_SEM:    return "sem_wait";
    case DIAG_W_MUTEX:  return "mutex_lock";
    case DIAG_W_RWLOCK: return "rwlock";
    case DIAG_W_FUTEX:  return "futex_spin";
    default:            return "running";
  }
}

static DiagThread *slot_alloc(void) {
  mutexLock(&g_reg_lock);
  DiagThread *t = NULL;
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use) { t = &g_threads[i]; break; }
  }
  if (t) {
    memset(t, 0, sizeof(*t));
    t->in_use = 1;
    t->pth = pthread_self();
    t->handle = threadGetCurHandle();   /* real handle, usable from the watchdog */
    __asm__ volatile ("mrs %0, tpidrro_el0" : "=r" (t->tp));  /* #298: holder-PC key */
    uint64_t tid = 0;
    if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) t->tid = tid;
    t->last_active = now_tick();
  }
  mutexUnlock(&g_reg_lock);
  return t;
}

/* Return this thread's slot, lazily allocating one if it ran code we didn't
 * trampoline (e.g. the process main thread). Never returns NULL unless the
 * registry is full (then beacons silently no-op). */
static DiagThread *diag_self(void) {
  if (self) return self;
  DiagThread *t = slot_alloc();
  if (t && t->name[0] == 0) {
    /* default label until a real name arrives */
    snprintf(t->name, sizeof(t->name), "T%llu", (unsigned long long)t->tid);
  }
  self = t;
  return t;
}

/* ------------------------------------------------------------------ public */
static int diag426_find_stack(uintptr_t sp);
void diag_thread_register(const void *entry, int is_main_engine) {
  DiagThread *t = diag_self();
  if (!t) return;
  t->entry = entry;
  t->is_main_engine = is_main_engine;
  { uintptr_t sp = 0;
    __asm__ volatile ("mov %0, sp" : "=r" (sp));
    t->stack_idx = diag426_find_stack(sp); }
  if (is_main_engine && t->name[0] == 'T')   /* keep until Unity renames it */
    snprintf(t->name, sizeof(t->name), "engine_main");
}

void diag_thread_unregister(void) {
  if (!self) return;
  mutexLock(&g_reg_lock);
  self->in_use = 0;
  mutexUnlock(&g_reg_lock);
  self = NULL;
}

/* Build #287: the current thread's registered name for diagnostic log
 * lines that must identify the waiter (e.g. [cond] WAIT). diag_self()
 * lazily allocates a slot (default name "T<tid>"), so the only NULL
 * case is a full registry -- then "?". Never returns NULL. */
const char *diag_self_name(void) {
  DiagThread *t = diag_self();
  if (!t || !t->name[0]) return "?";
  return t->name;
}

/* Build #285: periodic PC sampler for the ~1 FPS lag hunt. The watchdog only
 * dumps on stalls (6s without frame progress), but at ~1 FPS frames keep
 * advancing, so the watchdog never fires and no thread PC is ever seen. This
 * samples every registered thread's PC (pause, read, resume -- the same
 * ordering as snapshot_thread) into a compact comma-separated "name:pc" list
 * the snoop thread appends to its 5s line (snoop.log, lossless). A hotspot
 * shows up as the same PC across samples; a parked thread shows a constant
 * PC; a working thread's PC moves. Handles+names are copied under the
 * registry lock and sampled outside it, so a thread registering or
 * unregistering mid-sample cannot corrupt the read. Threads whose context
 * read fails are skipped silently (a dead handle, or a thread exiting). */
void diag_sample_all_pcs(char *buf, size_t n) {
  struct { Handle h; int parked; char name[32]; } snap[DIAG_MAX_THREADS];
  int count = 0;
  mutexLock(&g_reg_lock);
  for (int i = 0; i < DIAG_MAX_THREADS && count < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use) continue;
    snap[count].h = g_threads[i].handle;
    /* #304: same rule as snapshot_thread -- sampling a RUNNING thread means
     * pausing it, and pausing one that sits in an fs IPC request wedges the FS
     * service for the whole process. Only parked threads are sampled. */
    snap[count].parked = (g_threads[i].wait_kind != DIAG_W_NONE);
    memcpy(snap[count].name, g_threads[i].name, sizeof snap[count].name);
    snap[count].name[sizeof snap[count].name - 1] = 0;
    count++;
  }
  mutexUnlock(&g_reg_lock);
  size_t used = 0;
  if (n) buf[0] = 0;
  for (int i = 0; i < count; i++) {
    if (!snap[i].h || snap[i].h == threadGetCurHandle() || !snap[i].parked) continue;
    ThreadContext ctx;
    Result pr = svcSetThreadActivity(snap[i].h, ThreadActivity_Paused);
    Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&ctx, snap[i].h) : pr;
    if (R_SUCCEEDED(pr)) svcSetThreadActivity(snap[i].h, ThreadActivity_Runnable);
    if (R_FAILED(gr)) continue;
    int w = snprintf(buf + used, n - used, "%s%s:%llx",
                     used ? "," : "", snap[i].name[0] ? snap[i].name : "?",
                     (unsigned long long)ctx.pc.x);
    if (w < 0 || (size_t)w >= n - used) break;
    used += (size_t)w;
  }
}

/* Build #298: sample the HOLDER thread's PC for a mutex the caller has been
 * waiting on. The #297 test showed a cross-thread stall (FR: worker waits on
 * main; SP: main waits on worker) where the holder never releases -- but the
 * logs cannot say WHERE the holder is stuck. This finds the holder in the
 * thread registry by its tpidrro_el0 (recorded at registration in slot_alloc),
 * pauses it briefly, reads its context, and resumes it (the same
 * pause/read/resume pattern as diag_sample_all_pcs above).
 *
 * Called from lock292_log, which runs on the WAITING thread inside the lock
 * fn's slow path -- so this must NEVER take g_reg_lock (the holder might be
 * holding it during registration, which would deadlock the waiter on top of
 * the game mutex it already waits for). The registry scan is lock-free: a
 * torn read of a slot being registered/unregistered can only yield a stale
 * handle (context read fails, we report failure) or a wrong tp match (we
 * sample the wrong thread's PC -- a diagnostic error, not a crash). The
 * registry is effectively static after init, so this is safe in practice.
 *
 * NOTE on tp identity: ThreadContext.tpidr is TPIDR_EL0 (the read/write
 * bionic TLS pointer), NOT TPIDRRO_EL0 (the kernel TLS base that holder_tp
 * / waiter_tp carry). The two registers hold DIFFERENT values, so the
 * context's tpidr can NOT be used to match the holder -- hence the tp field
 * captured at registration. Returns 1 and fills *out_pc/*out_lr on success,
 * 0 on failure (holder not registered, holder == caller -- pausing self
 * would deadlock -- or the context read failed). */
int diag_sample_holder_pc(uintptr_t holder_tp, uint64_t *out_pc, uint64_t *out_lr) {
  uintptr_t self_tp;
  __asm__ volatile ("mrs %0, tpidrro_el0" : "=r" (self_tp));
  if (!holder_tp || holder_tp == self_tp) return 0;  /* no holder, or holder is us */
  Handle h = 0;
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use) continue;
    if (g_threads[i].tp != holder_tp) continue;
    /* #304: only a holder parked in a shim may be paused; pausing one that is
     * running (e.g. inside fsdev_write) kills every later SD write. */
    if (g_threads[i].wait_kind == DIAG_W_NONE) return 0;
    h = g_threads[i].handle;
    break;
  }
  if (!h || h == threadGetCurHandle()) return 0;
  ThreadContext ctx;
  Result pr = svcSetThreadActivity(h, ThreadActivity_Paused);
  Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&ctx, h) : pr;
  if (R_SUCCEEDED(pr)) svcSetThreadActivity(h, ThreadActivity_Runnable);
  if (R_FAILED(gr)) return 0;
  *out_pc = ctx.pc.x;
  *out_lr = ctx.lr;
  return 1;
}

void diag_set_name(void *target_pthread, const char *name) {
  if (!name) return;
  DiagThread *t = NULL;
  if (target_pthread) {
    pthread_t want = (pthread_t)target_pthread;
    mutexLock(&g_reg_lock);
    for (int i = 0; i < DIAG_MAX_THREADS; i++) {
      if (g_threads[i].in_use && pthread_equal(g_threads[i].pth, want)) { t = &g_threads[i]; break; }
    }
    mutexUnlock(&g_reg_lock);
  }
  if (!t) t = diag_self();   /* PR_SET_NAME / self-naming case */
  if (!t) return;
  strncpy(t->name, name, sizeof(t->name) - 1);
  t->name[sizeof(t->name) - 1] = 0;
}

void diag_wait_enter(int kind, const void *obj) {
  DiagThread *t = diag_self();
  if (!t) return;
  t->wait_kind  = kind;
  t->wait_obj   = obj;
  t->wait_since = now_tick();
  t->waits_total++;
  t->last_active = t->wait_since;
}

void diag_wait_exit(void) {
  DiagThread *t = self;          /* exit without a prior enter is harmless */
  if (!t) return;
  t->wait_kind = DIAG_W_NONE;
  t->wait_obj  = NULL;
  t->wakes_total++;
  t->last_active = now_tick();
}

/* Build #327: see diag.h. Deliberately lock-free and NULL-safe: this runs
 * inside the fs call path, so it must never take the registry lock (that would
 * deadlock the very writes the watchdog is trying to protect). */
void diag_in_fs(int on) {
  DiagThread *t = self;
  if (t) t->in_fs = on ? 1 : 0;
}

/* Build #367: see diag.h. Nesting is counted so a helper that opens a file
 * inside another fs call cannot clear the flag early. */
void diag_fs_enter(const char *op, const char *path) {
  DiagThread *t = self;
  if (!t) return;
  snprintf(t->fs_op, sizeof t->fs_op, "%s", op ? op : "?");
  snprintf(t->fs_path, sizeof t->fs_path, "%s", path ? path : "?");
  t->fs_depth++;
}
void diag_fs_leave(void) {
  DiagThread *t = self;
  if (!t || t->fs_depth <= 0) return;
  if (--t->fs_depth == 0) { t->fs_op[0] = 0; t->fs_path[0] = 0; }
}

void diag_futex_spin(const void *obj) {
  DiagThread *t = diag_self();
  if (!t) return;
  /* publish as a futex wait but keep counting spins so the watchdog can tell
   * "alive but never satisfied" from "hard-parked". Reset wait_since only on
   * the transition *into* a futex wait (or onto a different uaddr), so the
   * dumped "parked secs" measures the current spin episode. */
  int was_futex = (t->wait_kind == DIAG_W_FUTEX && t->wait_obj == obj);
  t->wait_kind  = DIAG_W_FUTEX;
  t->wait_obj   = obj;
  uint64_t now = now_tick();
  if (!was_futex) t->wait_since = now;
  t->futex_spins++;
  t->last_active = now;
}

void diag_frame(int frame) {
  g_frame = frame;
  g_last_progress = now_tick();
}

/* ------------------------------------------------------------------ watchdog */
static uint64_t prev_waits[DIAG_MAX_THREADS];
static uint64_t prev_wakes[DIAG_MAX_THREADS];
static uint64_t prev_spins[DIAG_MAX_THREADS];

/* ---- CPU-context snapshot: see *where in libunity/il2cpp* a thread is wedged.
 * The shim beacons only show which sync primitive a thread sits in; when the
 * hang is inside native engine code (our case: main thread parked inside
 * Unity_nativeRender), this backtrace is what actually pinpoints it. */

/* Our own NRO code region, resolved once via svcQueryMemory on a local fn. */
static uint64_t g_nro_base, g_nro_size;
/* Set per-thread by snapshot_thread: enable the stack scan only for the main /
 * loader threads so the dump stays readable. */
static int g_scan_stack;
static void nro_range_init(void) {
  MemoryInfo mi; u32 pi;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&nro_range_init)) && mi.size) {
    g_nro_base = mi.addr; g_nro_size = mi.size;
  }
}
/* Write a symbolicated label for `addr` into buf: "libX+0xoff" / "NRO+0xoff"
 * / raw absolute. */
static void resolve_addr(char *buf, size_t n, uint64_t addr) {
  so_module *m = so_find_module_by_addr((const void *)(uintptr_t)addr);
  if (m) {
    /* m->name is the full sdmc path; the leading dirs are identical for every
     * loaded .so, so a fixed-width truncation makes libunity and libil2cpp
     * indistinguishable. Print the basename instead. */
    const char *base = m->name, *p;
    for (p = m->name; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    snprintf(buf, n, "%.20s+0x%llx", base,   /* bound %s: resolve_addr buffers are 40B */
             (unsigned long long)(addr - (uint64_t)(uintptr_t)m->load_virtbase));
  } else if (g_nro_size && addr >= g_nro_base && addr < g_nro_base + g_nro_size) {
    snprintf(buf, n, "NRO+0x%llx", (unsigned long long)(addr - g_nro_base));
  } else {
    snprintf(buf, n, "0x%llx", (unsigned long long)addr);
  }
}

/* Buffered dump: everything collected while a thread is PAUSED is written here
 * and printed only AFTER the thread is resumed. Calling debugPrintf while the
 * target is paused deadlocks if the target owns the log mutex (it usually does
 * during boot, when every thread logs constantly) -- that was the fbstub88
 * whole-process freeze. Collect lock-free, resume, then log. */
/* ------------------------------------------------------------------ #290
 * Lossless watchdog dump (wd290.log). Test #289 proved the debug.log lock
 * wedges when the game parks (~50s): ZERO [wd] STALL lines, ZERO [mem150]
 * lines in both modes, while the lossless channels (snoop/wake/gtid) kept
 * working. The watchdog dump is the ONLY observable that identifies the
 * park's mutex (main thread PC + X0/X1/X2: X1 = mutex address, X0 = owner
 * handle; plus the thread table's wait_obj), so it must survive the wedge.
 * wd290_log mirrors every dump_threads line to sdmc:/switch/aota/wd290.log
 * via raw open()/write() (same discipline as wake.log: no stdio FILE*, no
 * malloc, no g_log_lock -- works from the watchdog thread even with a
 * wedged log lock). The debugPrintf call is kept for the live log. The
 * watchdog thread is the sole writer; the fd is opened lazily on first use.
 * wd290_write_raw mirrors the snapshot_thread buffer (already formatted). */
static int wd290_fd = -1;
static void wd290_open(void) {
  if (wd290_fd >= 0) return;
  wd290_fd = open("sdmc:/switch/aota/wd290.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (wd290_fd < 0) return;
  const char *hdr = "[wd290] boot\n";
  ssize_t hw = write(wd290_fd, hdr, 13);
  (void)hw;
}
static void wd290_log(const char *fmt, ...) {
  char buf[2048];
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
  /* #303: no debugPrintf mirror. The watchdog must not touch stdio: if it
   * blocks on the stdio lock while a thread is paused, the whole process stops
   * (b302 did exactly that). wd290.log is written with the same raw fd/log
   * discipline as wake.log, so nothing is lost -- only the duplicate is. */
  wd290_open();
  if (wd290_fd < 0) return;
  g_st431_wd = 20;               /* #431: inside the raw fs write */
  ssize_t w = write(wd290_fd, buf, (size_t)n);
  g_st431_wd = 21;               /* #431: it returned */
  (void)w;
}
static void wd290_write_raw(const char *buf, size_t len) {
  if (!buf || !len) return;
  wd290_open();
  if (wd290_fd < 0) return;
  ssize_t w = write(wd290_fd, buf, len);
  (void)w;
}

static char   g_dump_buf[16384];
static size_t g_dump_len;
static void dump_emit(const char *fmt, ...) {
  if (g_dump_len >= sizeof g_dump_buf - 1) return;
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(g_dump_buf + g_dump_len, sizeof g_dump_buf - g_dump_len, fmt, ap);
  va_end(ap);
  if (n > 0) {
    g_dump_len += (size_t)n;
    if (g_dump_len > sizeof g_dump_buf - 1) g_dump_len = sizeof g_dump_buf - 1;
  }
}

/* #374: is `pc` (or the instruction just before/after it) an `svc #0`?
 * Layout-independent, so it survives every text-size change; a libnx svc stub
 * is `movz x8, #n; svc #0; ret`, and a thread paused in one is inside the
 * kernel, not inside our wrapper logic. */
static int d374_in_svc(uint64_t pc) {
  for (int d = -1; d <= 1; d++) {
    uint64_t a = pc + (uint64_t)(4 * d);
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R)) continue;
    if (*(const uint32_t *)(uintptr_t)a == 0xd4000001u) return 1;
  }
  return 0;
}

static void dump_thread_context(const char *name, const ThreadContext *ctx) {
  char a[40], b[40];
  resolve_addr(a, sizeof a, ctx->pc.x);
  resolve_addr(b, sizeof b, ctx->lr);
  dump_emit("[wd]   %s  PC=%s  LR=%s\n", name, a, b);
  /* Build #107: if the main thread is parked inside OUR wrapper (NRO) during a
   * stall, that's the smoking gun -- Unity called into our shim and never came
   * back. Make it unmissable.
   * Build #374: an NRO PC in the svc stubs is NOT that -- it is a thread waiting
   * on the kernel (sleep/IPC), which is exactly what a healthy frame looks like
   * too. #373's dump #1 read PC=svcSendSyncRequest and printed "shim hang",
   * which sent this hunt after our own sync code while the thread was simply
   * inside an fs request. Detect the `svc #0` opcode instead of guessing from
   * the address so the banner stops lying. */
  if ((strstr(name, "Main") || strstr(name, "main")) &&
      g_nro_size && ctx->pc.x >= g_nro_base && ctx->pc.x < g_nro_base + g_nro_size) {
    if (d374_in_svc(ctx->pc.x))
      dump_emit("[wd]   >>> MAIN THREAD IN A SYSCALL (svc) at %s -- kernel wait/IPC, NOT a shim hang <<<\n", a);
    else
      dump_emit("[wd]   >>> MAIN THREAD PARKED IN WRAPPER CODE (%s) -- shim hang, not Unity <<<\n", a);
  }
  dump_emit("[wd]     SP=0x%llx FP=0x%llx X0=0x%llx X1=0x%llx X2=0x%llx\n",
              (unsigned long long)ctx->sp, (unsigned long long)ctx->fp,
              (unsigned long long)ctx->cpu_gprs[0].x,
              (unsigned long long)ctx->cpu_gprs[1].x,
              (unsigned long long)ctx->cpu_gprs[2].x);
  /* For a thread parked in svcArbitrateLock, X1 is typically the mutex address
   * and X0 the owner's thread-handle tag -> identifies who holds the lock. */
  /* Clean backtrace via the frame-pointer (x29) chain: [fp]=caller fp, [fp+8]=lr.
   * Bound every dereference to the thread's mapped stack so a wild fp can't fault
   * the watchdog itself. */
  uint64_t slo = 0, shi = 0;
  { MemoryInfo mi; u32 pi;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx->sp)) && mi.size) { slo = mi.addr; shi = mi.addr + mi.size; } }
  uint64_t fp = ctx->fp;
  for (int depth = 0; depth < 32 && (fp & 7) == 0; depth++) {
    if (slo) { if (fp < slo || fp + 16 > shi) break; }     /* stay in mapped stack */
    else if (fp < 0x1000) break;                            /* query failed: loose guard */
    if (!slo) {   /* stack query failed: verify fp is mapped before dereferencing */
      MemoryInfo fmi; u32 fpi;
      if (R_FAILED(svcQueryMemory(&fmi, &fpi, fp)) || !(fmi.perm & Perm_R)
          || fp + 16 > fmi.addr + fmi.size) break; }
    const uint64_t nextfp = ((const uint64_t *)(uintptr_t)fp)[0];
    const uint64_t lr     = ((const uint64_t *)(uintptr_t)fp)[1];
    if (!lr) break;
    char s[40]; resolve_addr(s, sizeof s, lr);
    dump_emit("[wd]     bt[%d] %s\n", depth, s);
    if (nextfp <= fp) break;   /* fp must climb up the stack */
    fp = nextfp;
  }
  /* Unity's hand-written wait stubs clobber the FP chain, so the bt[] above
   * often dead-ends in our glue. Raw-scan the top of the stack for any slot that
   * points into libunity / libil2cpp code -- those are return addresses the FP
   * walk missed, and they reveal what the thread is actually wedged inside.
   * Caller gates this (main/loader threads only) to keep the log readable. */
  if (g_scan_stack && slo) {
    uint64_t sp = ctx->sp & ~7ull;
    if (sp < slo) sp = slo;
    uint64_t top = sp + 0x2000;            /* ~1024 slots is plenty for the active frames */
    if (top > shi) top = shi;
    int printed = 0;
    for (uint64_t addr = sp; addr + 8 <= top && printed < 24; addr += 8) {
      uint64_t v = ((const uint64_t *)(uintptr_t)addr)[0];
      so_module *m = so_find_module_by_addr((const void *)(uintptr_t)v);
      if (!m) continue;
      if (!strstr(m->name, "unity") && !strstr(m->name, "il2cpp")) continue;  /* skip glue/main */
      /* A real return address points to the instruction *after* a call, so the
       * 4 bytes at v-4 must be BL (0b100101 imm26) or BLR (0xD63F0000 mask).
       * Without this check the scan reports jump-table targets, vtable pointers
       * and stale frames -- all of which look like code addresses but are NOT on
       * the live call chain. This filter is what makes the backtrace trustworthy. */
      { MemoryInfo pmi; u32 ppi;   /* v-4 may be an unmapped prev page -> probe safely */
        if (R_FAILED(svcQueryMemory(&pmi, &ppi, v - 4)) || !(pmi.perm & Perm_R)) continue; }
      uint32_t prev = ((const uint32_t *)(uintptr_t)(v - 4))[0];
      int is_bl  = (prev & 0xFC000000u) == 0x94000000u;
      int is_blr = (prev & 0xFFFFFC1Fu) == 0xD63F0000u;
      if (!is_bl && !is_blr) continue;
      char s[48]; resolve_addr(s, sizeof s, v);
      dump_emit("[wd]     ret@0x%-4llx %s%s\n", (unsigned long long)(addr - sp), s,
                  is_blr ? " (via blr)" : "");
      printed++;
    }
  }
}

/* ------------------------------------------------------------------ #432
 * The snoop thread is the ONE channel that outlived every freeze (#430: 120
 * cycles over ~10 min; #431: 141 cycles while every other channel stopped at
 * cycle 2). The #431 stage words prove why the others are useless here: they
 * are not blocked in a write -- sentinel and alive2 both sit at stage 12
 * ("write returned") with their lifebeat frozen, the watchdog at 21 and the
 * catcher at 10, i.e. all four stopped being scheduled within ~5-7 s, long
 * before any of them could fault. So the stall catcher can never produce the
 * creport that lists every thread's PC.
 *
 * Therefore THIS thread does the job. It reads every thread's context and
 * stack with svcGetThreadContext3 ONLY -- no svcSetThreadActivity anywhere, so
 * it can never repeat #304's mistake (pausing a thread inside an fs IPC wedges
 * fsdev for the rest of the process). A thread still running simply has no
 * context to report; that is stated, never forced. When main.c sees the same
 * signature for several cycles it writes this dump to snoop.log, flushes it,
 * and then faults on purpose: Atmosphere's creport is a separate process with
 * its own fs session, so it reports PC + stack for EVERY thread even when our
 * fs path is dead.
 */
static int d432_is_ret(uint64_t v) {
  if (!v) return 0;
  { MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(v - 4))) || !(mi.perm & Perm_R)) return 0; }
  uint32_t prev = ((const uint32_t *)(uintptr_t)(v - 4))[0];
  return ((prev & 0xFC000000u) == 0x94000000u) ||
         ((prev & 0xFFFFFC1Fu) == 0xD63F0000u);
}

void diag432_dump_all(FILE *f) {
  if (!f) return;
  fprintf(f, "[d432] ---- every thread, pause-free (#304) ----\n");
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use || !g_threads[i].handle) continue;
    if (g_threads[i].handle == threadGetCurHandle()) continue;
    char nm[32];
    memcpy(nm, g_threads[i].name, sizeof nm); nm[sizeof nm - 1] = 0;
    ThreadContext c;
    Result gr = svcGetThreadContext3(&c, g_threads[i].handle);
    if (R_FAILED(gr)) {
      fprintf(f, "[d432] %-24s tid=%llu kind=%s fs=%d%d(%.16s'%.48s'): "
                 "no ctx rc=0x%x (still running)\n",
              nm[0] ? nm : "?", (unsigned long long)g_threads[i].tid,
              wait_kind_name(g_threads[i].wait_kind),
              g_threads[i].in_fs, g_threads[i].fs_depth,
              g_threads[i].fs_op, g_threads[i].fs_path, gr);
      continue;
    }
    /* ThreadContext spells pc/sp/lr as one-word members in this libnx; the
     * cast keeps this right whichever shape the installed header uses. */
    uint64_t cpc = *(const uint64_t *)(const void *)&c.pc;
    uint64_t clr = *(const uint64_t *)(const void *)&c.lr;
    uint64_t csp = *(const uint64_t *)(const void *)&c.sp;
    { char sp[48], sl[48];
      resolve_addr(sp, sizeof sp, cpc);
      resolve_addr(sl, sizeof sl, clr);
      fprintf(f, "[d432] %-24s tid=%llu kind=%s pc=%s lr=%s sp=%llx\n",
              nm[0] ? nm : "?", (unsigned long long)g_threads[i].tid,
              wait_kind_name(g_threads[i].wait_kind), sp, sl,
              (unsigned long long)csp); }
    int printed = 0;
    for (uint64_t a = csp; printed < 10 && a < csp + 0x4000ull; a += 8) {
      { MemoryInfo mi; u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R)) break; }
      uint64_t v = ((const uint64_t *)(uintptr_t)a)[0];
      if (!d432_is_ret(v)) continue;
      char r[48]; resolve_addr(r, sizeof r, v);
      fprintf(f, "[d432]     ret@+0x%-5llx %s\n",
              (unsigned long long)(a - csp), r);
      printed++;
    }
  }
  fflush(f);
}

/* ------------------------------------------------------------------ #434
 * A LIVE pc for the Unity Main Thread -- the one thing no log has ever had.
 *
 * Test #432 and #433 faulted with the #432 detector and both creports report
 * the SAME pc (libunity+0xe344c4), the same FP/LR and the same X0..X28 for the
 * Unity Main Thread, even though the two builds differ in the futex poll. Two
 * independent runs cannot land on the same instruction with the same heap
 * pointer, so a creport's thread report for a thread that is still RUNNING is a
 * stale kernel-saved context, not a live sample (only the crashed thread is
 * live). Every "main thread is inside libunity+0xe344c4" reading since #432 is
 * therefore unproven.
 *
 * #374 forbids pausing the main thread because a pause taken inside an fs IPC
 * request wedges fsdev (#304), and #373 did pause inside fs. The judgement it
 * used (`in_fs`/`fs_depth`, filled by the fs shim) is good when it is asked for
 * the WHOLE registry: if no thread at all is inside an fs request at that
 * instant, a pause cannot interrupt one. So: check every thread, pause the main
 * thread only then, copy pc/lr/sp/fp/x0/x1/x19/x20 into locals, RESUME, and log
 * afterwards (never I/O inside the paused window, #303). Three samples 150 ms
 * apart settle "moving" vs "stuck": a live loop advances the pc, a converged
 * wall repeats it. */
static int d434_fs_busy(void) {
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use) continue;
    if (g_threads[i].in_fs || g_threads[i].fs_depth > 0) return i + 1;
  }
  return 0;
}

void diag434_live_pc(FILE *f) {
  if (!f) return;
  int idx = -1;
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use || !g_threads[i].handle) continue;
    if (!strstr(g_threads[i].name, "Main")) continue;
    idx = i;
    break;
  }
  if (idx < 0) { fprintf(f, "[d434] no Main thread in the registry\n"); return; }
  DiagThread *t = &g_threads[idx];
  /* #496: check fs BEFORE any write or pause: a pause inside an fs IPC wedges
   * fsdev (#304).  #495's freeze dump had every thread fs=00('') at FROZEN,
   * so this check passes there.  One sample only (the thread has been frozen
   * for 60 s already; a second pause adds risk without adding information). */
  int busy = 0;
  for (int tries = 0; tries < 40; tries++) {
    busy = d434_fs_busy();
    if (!busy) break;
    svcSleepThread(25000000ull);
  }
  if (busy) {
    fprintf(f, "[d434] live sample SKIPPED: '%s' is inside an fs request "
               "(in_fs=%d depth=%d) -- a pause there wedges fsdev (#304)\n",
            g_threads[busy - 1].name, g_threads[busy - 1].in_fs,
            g_threads[busy - 1].fs_depth);
    fflush(f);
    return;
  }
  fflush(f);   /* prior lines on disk before the thread is stopped */
  uint64_t pc = 0, lr = 0, sp = 0, fp = 0;
  uint64_t rg[8] = {0};
  uint64_t cand[32]; uint64_t cat[32]; int cn = 0;
  ThreadContext c;
  Result pr = svcSetThreadActivity(t->handle, ThreadActivity_Paused);
  Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&c, t->handle) : pr;
  if (R_SUCCEEDED(gr)) {
    pc = c.pc.x; lr = c.lr; sp = c.sp; fp = c.fp;
    rg[0] = c.cpu_gprs[0].x; rg[1] = c.cpu_gprs[1].x;
    rg[2] = c.cpu_gprs[2].x; rg[3] = c.cpu_gprs[3].x;
    rg[4] = c.cpu_gprs[4].x; rg[5] = c.cpu_gprs[5].x;
    rg[6] = c.cpu_gprs[8].x; rg[7] = c.cpu_gprs[19].x;
    /* #496: with the thread stopped, SP is exact, so scan the live stack
     * upward from SP for return addresses (bl/blr filter) into locals while
     * paused (memory reads only, no I/O, #303). */
    uint64_t a0 = (sp + 7) & ~7ull;
    for (uint64_t a = a0; a < a0 + 0x4000ull && cn < 32; a += 8) {
      MemoryInfo mi; u32 pi;
      if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)a)) || !(mi.perm & Perm_R)) break;
      uint64_t v = *(const uint64_t *)(uintptr_t)a;
      if (v < 0x1000 || (v & 3)) continue;
      if (!so_find_module_by_addr((const void *)(uintptr_t)v)) continue;
      { MemoryInfo pmi; u32 ppi;
        if (R_FAILED(svcQueryMemory(&pmi, &ppi, v - 4)) || !(pmi.perm & Perm_R)) continue; }
      uint32_t prev = *(const uint32_t *)(uintptr_t)(v - 4);
      int is_bl  = (prev & 0xFC000000u) == 0x94000000u;
      int is_blr = (prev & 0xFFFFFC1Fu) == 0xD63F0000u;
      if (!is_bl && !is_blr) continue;
      cand[cn] = v; cat[cn] = a - a0; cn++;
    }
  }
  if (R_SUCCEEDED(pr)) svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
  fprintf(f, "[d434] ---- live sample of %s ----\n", t->name[0] ? t->name : "?");
  if (R_FAILED(gr)) {
    fprintf(f, "[d434] live pause/read failed pause=0x%x read=0x%x\n", pr, gr);
    fflush(f);
    return;
  }
  { char a[48], b[48];
    resolve_addr(a, sizeof a, pc);
    resolve_addr(b, sizeof b, lr);
    fprintf(f, "[d434] live pc=%s lr=%s sp=%llx fp=%llx\n",
            a, b, (unsigned long long)sp, (unsigned long long)fp); }
  fprintf(f, "[d434] live x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx x8=%llx x19=%llx\n",
          (unsigned long long)rg[0], (unsigned long long)rg[1],
          (unsigned long long)rg[2], (unsigned long long)rg[3],
          (unsigned long long)rg[4], (unsigned long long)rg[5],
          (unsigned long long)rg[6], (unsigned long long)rg[7]);
  { for (int i = 0; i < cn; i++) {
      char r[48];
      resolve_addr(r, sizeof r, cand[i]);
      fprintf(f, "[d434] live stk+0x%05llx %s\n",
              (unsigned long long)cat[i], r);
    } }
  fflush(f);
  /* #435: one single-shot sample for the managed loader thread, with its fp
   * chain. It runs the same managed code path as the main thread, so the pair
   * tells whether the wall is one thread or the whole engine. */
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use || !g_threads[i].handle) continue;
    if (!strstr(g_threads[i].name, "Preload")) continue;
    if (d434_fs_busy()) { fprintf(f, "[d434] loader sample SKIPPED (fs busy)\n"); break; }
    uint64_t pc = 0, lr = 0, sp = 0, fp = 0;
    uint64_t fchain[8]; int fcn = 0;
    ThreadContext c;
    Result pr = svcSetThreadActivity(g_threads[i].handle, ThreadActivity_Paused);
    Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&c, g_threads[i].handle) : pr;
    if (R_SUCCEEDED(gr)) {
      pc = c.pc.x; lr = c.lr; sp = c.sp; fp = c.fp;
      uint64_t fpv = fp;
      while (fcn < 8 && fpv && (fpv & 7u) == 0) {
        MemoryInfo mi; u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(fpv + 8))) || !(mi.perm & Perm_R)) break;
        uint64_t prev = ((const uint64_t *)(uintptr_t)fpv)[0];
        fchain[fcn++] = ((const uint64_t *)(uintptr_t)fpv)[1];
        if (prev <= fpv) break;
        fpv = prev;
      }
    }
    if (R_SUCCEEDED(pr)) svcSetThreadActivity(g_threads[i].handle, ThreadActivity_Runnable);
    if (R_FAILED(gr)) { fprintf(f, "[d434] loader %s no ctx rc=0x%x\n", g_threads[i].name, gr); break; }
    { char a[48], b[48];
      resolve_addr(a, sizeof a, pc);
      resolve_addr(b, sizeof b, lr);
      fprintf(f, "[d434] loader %s pc=%s lr=%s sp=%llx fp=%llx\n",
              g_threads[i].name, a, b, (unsigned long long)sp, (unsigned long long)fp); }
    for (int k = 0; k < fcn; k++) {
      char r[48];
      resolve_addr(r, sizeof r, fchain[k]);
      fprintf(f, "[d434] loader   fpchain %d lr=%s\n", k, r);
    }
    break;
  }
  fflush(f);
}

/* Fault ON PURPOSE from the snoop thread, after its dump is flushed. No fs
 * write happens here (g_wedge_break makes the exception handler re-raise at
 * once, #329): creport is the only thing that survives a dead fs path. */
void diag432_fault(unsigned long why) {
  g_wedge_break = 1;
  __asm__ volatile ("mov x0, %0\n\tmov x6, xzr\n\tstr xzr, [x6]\n\t"
                    :: "r"(0x30343221ul | ((why & 0xfful) << 8))
                    : "x0", "x6", "memory");
  for (;;) svcSleepThread(1000000000ULL);
}

/* Pause just long enough to snapshot, RESUME before printing (so the watchdog
 * can't deadlock on a stdio/heap lock the paused thread was holding). */
static void snapshot_thread(DiagThread *t) {
  if (!t->handle || t->handle == threadGetCurHandle()) return;
  /* Only the main render/UI thread and the async loaders matter for the swap/load
   * hang; the ~30 idle Job.Worker/GC threads just slow the dump so it can't re-fire
   * on the real wedge. Skip their context entirely (they're in the summary table). */
    int want = (strstr(t->name, "Main") || strstr(t->name, "Preload") ||
              strstr(t->name, "AsyncRead"));
  /* #303: engine helper threads (AssetGarbageCollectorHelper 1560 in b302) are
   * table-only now. Pausing one wedged the freeze probe itself: it held the
   * libnx fs mutex mid-SD-write, and the watchdog's next write never returned. */
  if (!want) return;
  /* #304: NEVER pause a thread that is running arbitrary code. b303 paused
   * Unity Main Thread exactly once -- inside fsdev_write (PC=NRO+0x907ec0
   * svcSendSyncRequest, LR into serviceDispatchImpl) -- and from that moment on
   * no SD write in the process ever completed again. Interrupting an fs IPC
   * request leaves the FS service holding that session, so every later write
   * blocks forever. Keep that rule for every thread; #327 adds the one bit of
   * state it needs (in_fs) so the MAIN thread can finally be sampled. */

  /* #323/#327: the main thread is the one whose location a frame-0 stall never
   * showed. Read its context WITHOUT pausing first: a thread parked in a
   * syscall (futex/condvar) is not running and svcGetThreadContext3 answers for
   * it. A failed read means it is executing userspace code -- and that is
   * exactly the case worth sampling. #327 makes that pause safe: it is taken
   * ONLY when the thread is not inside an fs request (diag_in_fs), the ctx is
   * read in the paused window, the thread is RESUMED before anything is
   * written, and the whole thing happens at most once per dump. Without the
   * pause the run stays blind (b326: frame 0, xd.log stops at render0-call, and
   * no channel can say where the main thread went). The raw mirror is written
   * BEFORE debugPrintf, so a wedged stdio lock cannot eat the record. */
  if (strstr(t->name, "Main")) {
    ThreadContext mctx;
    Result mgr = svcGetThreadContext3(&mctx, t->handle);
    g_dump_len = 0; g_dump_buf[0] = 0;
    if (R_FAILED(mgr) && (t->in_fs || t->fs_depth > 0)) {
      if (t->fs_depth > 0 && t->fs_path[0])
        dump_emit("[wd327] snap %s: RUNNING inside fs %s '%s' -- NOT paused "
                  "(a pause there wedges fsdev, #304)\n",
                  t->name[0] ? t->name : "?", t->fs_op, t->fs_path);
      else
        dump_emit("[wd327] snap %s: RUNNING inside an fs request -- NOT paused "
                  "(a pause there wedges fsdev, #304)\n", t->name[0] ? t->name : "?");
    } else if (R_FAILED(mgr) && t->wait_kind == DIAG_W_NONE) {
      /* #374: NEVER pause the main thread here. #304 forbids pausing a thread
       * inside an fs IPC request (it leaves the FS service holding that
       * session, and every later SD write blocks forever), and #373 proved the
       * in_fs/f-test cannot be trusted for the main thread: dump #1 of test
       * #373 paused it with PC=svcSendSyncRequest, LR=fsFileWrite+0xf4 -- a
       * pause inside fs, exactly the case #304 forbids. The log then died
       * mid-run. A pause-free read only answers for a thread the kernel has
       * already stopped, so for a running main thread the honest answer is
       * "no context"; the leg is left out instead of poisoning the run. */
      dump_emit("[wd374] snap %s: RUNNING userspace/or in fs -- NOT paused "
                "(#304: a pause inside fs wedges fsdev)\n", t->name[0] ? t->name : "?");
    } else if (R_FAILED(mgr)) {
      Result pr = svcSetThreadActivity(t->handle, ThreadActivity_Paused);
      Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&mctx, t->handle) : pr;
      if (R_SUCCEEDED(pr)) svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
      if (R_SUCCEEDED(gr)) {
        dump_emit("[wd327] snap %s: paused for a context read (not in fs), "
                  "resumed\n", t->name[0] ? t->name : "?");
        g_scan_stack = 1;
        dump_thread_context(t->name[0] ? t->name : "?", &mctx);
        g_scan_stack = 0;
      } else {
        dump_emit("[wd327] snap %s: pause/read failed pause=0x%x read=0x%x\n",
                  t->name[0] ? t->name : "?", pr, gr);
      }
    } else {
      dump_emit("[wd] snap %s: context read WITHOUT pausing (parked in a syscall)\n",
                t->name[0] ? t->name : "?");
      g_scan_stack = 1;
      dump_thread_context(t->name[0] ? t->name : "?", &mctx);
      g_scan_stack = 0;
    }
    wd290_write_raw(g_dump_buf, g_dump_len);
    debugPrintf("%s", g_dump_buf);
    return;
  }

  /* Build #373: the frame-1 stall's loader threads are ALIVE, not parked, so
   * #304's "parked threads only" rule left them with no PC at all (#372: the
   * Loading.PreloadManager row had d_spin=136 and no context line, so nothing
   * in the log said where frame 1 was stuck). Read the context WITHOUT pausing
   * first: a thread sitting in a syscall -- our futex poll sleeps in
   * svcSleepThread -- answers svcGetThreadContext3 while it is stopped that
   * way, which costs the game nothing and cannot wedge fsdev. Only if that
   * read fails is the thread executing userspace code, and then #304/#327 still
   * forbid a pause while it is inside an fs request. */
  {
    ThreadContext c0;
    if (R_SUCCEEDED(svcGetThreadContext3(&c0, t->handle))) {
      g_dump_len = 0; g_dump_buf[0] = 0;
      dump_emit("[wd373] snap %s: context read WITHOUT pausing (stopped in a "
                "syscall)\n", t->name[0] ? t->name : "?");
      g_scan_stack = 1;
      dump_thread_context(t->name[0] ? t->name : "?", &c0);
      g_scan_stack = 0;
      wd290_write_raw(g_dump_buf, g_dump_len);
      debugPrintf("%s", g_dump_buf);
      return;
    }
    if (t->in_fs || t->fs_depth > 0) {
      wd290_log("[wd373] snap %s: RUNNING inside fs %s '%s' -- NOT paused "
                "(a pause there wedges fsdev, #304)\n",
                t->name[0] ? t->name : "?", t->fs_op, t->fs_path);
      return;
    }
    if (t->wait_kind == DIAG_W_NONE) {
      wd290_log("[wd373] snap %s: RUNNING userspace, not in a shim wait -- "
                "NOT paused\n", t->name[0] ? t->name : "?");
      return;
    }
  }
  /* Parked in our own sync shim: safe to pause and read while stopped. */

  ThreadContext ctx;
  /* #292: if the dump hangs, the last marker names the thread it hung on. */
  wd290_log("[wd] snap %s tid=%llu: pause...\n", t->name[0] ? t->name : "?",
            (unsigned long long)t->tid);
  Result pr = svcSetThreadActivity(t->handle, ThreadActivity_Paused);
  /* #303: NOTHING may be logged between pause and resume. b302 froze exactly
   * here -- the previous build logged "paused rc=..." from inside the paused
   * window, and that write needs the libnx fs mutex which the paused thread was
   * holding, so the watchdog blocked forever with the game suspended behind it.
   * Everything below is buffered and reaches the SD card only after the thread
   * is running again. */
  Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&ctx, t->handle) : pr;
  if (R_FAILED(gr)) {
    if (R_SUCCEEDED(pr)) svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
    wd290_log("[wd]   %-16s (snapshot failed rc=0x%x)\n", t->name, gr);
    return;
  }
  /* Collect while PAUSED (consistent stack), but into the buffer only -- no
   * logging until the thread is resumed (see dump_emit above). */
  g_dump_len = 0; g_dump_buf[0] = 0;
  dump_emit("[wd] snap %s: paused rc=0x%x, ctx read while stopped\n",
            t->name[0] ? t->name : "?", pr);
  g_scan_stack = 1;
  dump_thread_context(t->name[0] ? t->name : "?", &ctx);
  g_scan_stack = 0;
  if (R_SUCCEEDED(pr)) svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
  debugPrintf("%s", g_dump_buf);
  wd290_write_raw(g_dump_buf, g_dump_len);   /* #290: lossless copy */
}

static void dump_threads(int episode, uint64_t now) {
  uint64_t stalled_ns = tick_to_ns(now - g_last_progress);
  if (g_dump_periodic)
    wd290_log("\n[wd] ===== STATE #%d : periodic snapshot, no frame progress for "
              "%llu.%llus (last frame=%d) =====\n",
              episode, (unsigned long long)(stalled_ns / 1000000000ull),
              (unsigned long long)((stalled_ns % 1000000000ull) / 100000000ull), g_frame);
  else
    wd290_log("\n[wd] ===== STALL #%d : no frame progress for %llu.%llus (last frame=%d) =====\n",
              episode, (unsigned long long)(stalled_ns / 1000000000ull),
              (unsigned long long)((stalled_ns % 1000000000ull) / 100000000ull), g_frame);
  {
    extern volatile u64 g_swap_enter_tick;   /* armed by egl_SwapBuffers_log (imports.c) */
    u64 t = g_swap_enter_tick;
    if (t) {
      u64 ms = armTicksToNs(armGetSystemTick() - t) / 1000000ull;
      wd290_log("[wd] eglSwapBuffers IN FLIGHT for %llu ms (the present is blocked)\n",
                  (unsigned long long)ms);
    }
  }
  {
    extern volatile u64 g_swap_enter_tick;   /* armed by egl_SwapBuffers_log (imports.c) */
    u64 t = g_swap_enter_tick;
    if (t) {
      u64 ms = armTicksToNs(armGetSystemTick() - t) / 1000000ull;
      wd290_log("[wd] >>> a thread is INSIDE eglSwapBuffers right now, for %llu ms <<<\n",
                  (unsigned long long)ms);
    }
  }
  wd290_log("[wd] %-16s %-10s %-11s %-18s %7s  d_wait d_wake d_spin\n",
              "name", "tid", "state", "wait_obj", "secs");
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    DiagThread *t = &g_threads[i];
    if (!t->in_use) continue;
    int kind = t->wait_kind;
    uint64_t since = t->wait_since;
    uint64_t parked_ns = (kind != DIAG_W_NONE && since) ? tick_to_ns(now - since) : 0;
    uint64_t dwait = t->waits_total - prev_waits[i];
    uint64_t dwake = t->wakes_total - prev_wakes[i];
    uint64_t dspin = t->futex_spins - prev_spins[i];
    prev_waits[i] = t->waits_total;
    prev_wakes[i] = t->wakes_total;
    prev_spins[i] = t->futex_spins;
    wd290_log("[wd] %-16s %-10llu %-11s 0x%-16llx %3llu.%llu  %6llu %6llu %6llu%s\n",
                t->name[0] ? t->name : "?",
                (unsigned long long)t->tid,
                wait_kind_name(kind),
                (unsigned long long)(uintptr_t)t->wait_obj,
                (unsigned long long)(parked_ns / 1000000000ull),
                (unsigned long long)((parked_ns % 1000000000ull) / 100000000ull),
                (unsigned long long)dwait, (unsigned long long)dwake,
                (unsigned long long)dspin,
                t->is_main_engine ? "  <engine_main>" : "");
  }
  wd290_log("[wd] legend: d_* = delta since previous dump (0/0/0 == hard-parked; "
              "d_spin>0 == alive on futex; d_wait>d_wake == entered a wait it hasn't left)\n");
  /* native backtrace: where each thread is wedged inside libunity/il2cpp/NRO */
  wd290_log("[wd] --- thread CPU contexts (parked threads only, see #304) ---\n");
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (g_threads[i].in_use) snapshot_thread(&g_threads[i]);
  }
  wd290_log("[wd] ===== end of dump #%d =====\n", episode);
  wd290_log("\n");
}

static void watchdog_main(void *unused) {
  (void)unused;
  int episode = 0;
  uint64_t last_dump = 0;
  int state_dumps = 0;
  uint64_t start = now_tick();
  /* prime so we don't false-trigger before the first frame */
  if (g_last_progress == 0) g_last_progress = now_tick();
  /* #291: prove the thread itself got scheduled, before it ever sleeps. */
  wd290_log("[wd291] watchdog thread running (state snapshots every %llus, max %d)\n",
            (unsigned long long)(DIAG_STATE_NS / 1000000000ull), DIAG_STATE_DUMPS);
  /* #333: test #332's xdraw.log has stage:sentinel-start (a raw write from the
   * sentinel) but no stage:wd-awake, so the sentinel was alive up to its 500 ms
   * line while the watchdog produced nothing after its boot line. Bracket the
   * ONLY thing between them -- the first poll sleep -- on the raw channel. */
  xd_stage_raw("stage:wd-loop-enter");
  int loops = 0;
  for (;;) {
    svcSleepThread(DIAG_POLL_NS);
    uint64_t now = now_tick();
    /* #292: proof the poll sleep returns. n stuck at 1 == the sleep never
     * came back; n climbing while nothing else logs == the game wedged but the
     * scheduler (and this thread) is alive. */
    loops++;
    g_lb_wd++;
    g_st431_wd = 10;             /* #431: the poll sleep returned */
    /* #332: the poll sleep returned -> this thread is scheduled. Raw channel:
     * test #331's wd290.log stopped after its boot line, which could equally
     * mean "thread never ran again" or "fsdev write was never committed". */
    if (loops <= 8) xd_stage_raw("stage:wd-awake");
    if (loops <= 8 || (loops % 30) == 0) {
      extern volatile unsigned nx495_build_seq, nx_rd498_prog;
      wd290_log("[wd292] awake n=%d frame=%d idle_ms=%llu build=%u rd498=%u\n", loops, g_frame,
                (unsigned long long)(tick_to_ns(now - g_last_progress) / 1000000ull),
                (unsigned)nx495_build_seq, (unsigned)nx_rd498_prog);
    }
    /* #291: unconditional early snapshots -- see DIAG_STATE_NS. */
    if (state_dumps < DIAG_STATE_DUMPS &&
        tick_to_ns(now - start) >= (uint64_t)(state_dumps + 1) * DIAG_STATE_NS) {
      state_dumps++;
      g_dump_periodic = 1;
      dump_threads(state_dumps, now);
      g_dump_periodic = 0;
      last_dump = now;
      continue;
    }
    uint64_t idle = now - g_last_progress;
    if (tick_to_ns(idle) >= DIAG_STALL_NS) {
      if (last_dump == 0 || tick_to_ns(now - last_dump) >= DIAG_REDUMP_NS) {
        dump_threads(++episode, now);
        last_dump = now;
      }
    } else {
      /* progress resumed: reset so a later stall dumps fresh */
      last_dump = 0;
    }
  }
}

/* #330 stall catcher (corrects #329).
 * #329 watched log_flush_seq() to decide whether the process had stopped. That
 * was wrong: the flusher bumps log_flush_seq() on every 1 s fsync tick whether
 * or not there is new data, so the "frozen" test could never be true and the
 * catcher never fired -- which is why test #329 produced no crash report even
 * though its log tail ends at a 319 MB allocation inside Unity's memory
 * manager (frame 0, ~1 s before the end of the run) and no channel said
 * anything afterwards.
 * The honest liveness counter is the PRODUCERS': log_ring_queued() only moves
 * when a thread actually logs something. A frozen producer counter plus
 * frame <= 0 means no thread in the process is doing observable work, no
 * matter whether the cause is an unanswered fs request or a userspace hang.
 * 45 s of that FAULTS on purpose with the state in x0-x5, so Atmosphere's
 * crash reporter -- a separate process with its own fs session -- lists every
 * thread's PC and stack. Gated to frame <= 0 and disarmed for good once the
 * first frame renders, so a slow loading screen is never turned into a crash. */
/* #378: RAM-only lifebeats. Every witness thread bumps one of these on each
 * iteration; nobody reads them except this catcher. In #377 all six log
 * channels (debug, snoop, wd290, sentinel, alive, xdraw) stopped within the
 * same second at ~7 s into frame 1 and no creport was produced, so the run
 * could not tell "every writer is blocked in a dead fs session" (process
 * alive) from "the process ended" (nothing left to write). Encoding the
 * counters into the fault registers makes the creport answer it: a frozen
 * frame with climbing catcher/sentinel ticks means the process was alive. */
/* #402: the main-stack candidates ride in x11..x14 (+ count in x15) without
 * spending asm operands on them -- gcc cannot place 15 "r" operands here
 * ('asm operand has impossible constraints'). Filled right before the fault. */
static volatile uint64_t g_wedge402[5];

__attribute__((noinline)) static void wedge330_fault(unsigned long magic,
    unsigned long idle_ms, unsigned long flush_seq, unsigned long frame,
    unsigned long queued, unsigned long dropped,
    unsigned long lb_catcher, unsigned long lb_sentinel,
    unsigned long lb_alive2, unsigned long lb_wd) {
  /* x0 magic "329!" | x1 idle ms | x2 flush seq | x3 frame | x4 queued |
   * x5 dropped lines | x7 catcher ticks | x8 sentinel ticks | x9 alive2 ticks |
   * x10 watchdog ticks (#378) | x11..x14 the four outermost return addresses
   * found on the main thread's stack and x15 how many the scan kept (#402).
   * A store to address 0 is a translation fault:
   * the kernel reports it, our handler re-raises it as a panic, creport writes
   * the file -- including every register and every thread's PC. */
  __asm__ volatile (
      "mov x0, %0\n\tmov x1, %1\n\tmov x2, %2\n\tmov x3, %3\n\t"
      "mov x4, %4\n\tmov x5, %5\n\t"
      "mov x7, %6\n\tmov x8, %7\n\tmov x9, %8\n\tmov x10, %9\n\t"
      "adrp x6, g_wedge402\n\tadd x6, x6, :lo12:g_wedge402\n\t"
      "ldp x11, x12, [x6]\n\t"
      "ldp x13, x14, [x6, #16]\n\t"
      "ldr x15, [x6, #32]\n\t"
      "mov x6, xzr\n\tstr xzr, [x6]\n\t"
      :: "r"(magic), "r"(idle_ms), "r"(flush_seq), "r"(frame),
         "r"(queued), "r"(dropped),
         "r"(lb_catcher), "r"(lb_sentinel), "r"(lb_alive2), "r"(lb_wd)
      : "x0", "x1", "x2", "x3", "x4", "x5", "x6",
        "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
        "memory");
  /* Unreachable unless address 0 happens to be mapped. */
  svcBreak(BreakReason_Panic, 0, 0);
  for (;;) svcSleepThread(1000000000ULL);
}

/* #378: every silent process end is invisible to this port. #377 stopped all
 * six log channels at once with no fault and no creport, and `[exit314]` lines
 * cannot settle it either: that line is queued in RAM, so if the fs session is
 * what died, the exit wrote nothing, so "engine called exit" and "process
 * died" look the same. Fault ON the exit
 * path instead: creport then carries the calling thread's registers and stack,
 * which names whoever ended the process and why. `why` 1=exit 2=_exit 3=abort. */
void nx_diag_exit_fault(unsigned long why, unsigned long code,
                        unsigned long caller) {
  g_wedge_break = 1;               /* handler: no fs dump, break now */
  __asm__ volatile (
      "mov x0, %0\n\tmov x1, %1\n\tmov x2, %2\n\tmov x6, xzr\n\t"
      "str xzr, [x6]\n\t"
      :: "r"(0x30333421ul | (why << 8)), "r"(code), "r"(caller)
      : "x0", "x1", "x2", "x6", "memory");
  for (;;) svcSleepThread(1000000000ULL);
}

/* ------------------------------------------------------------------ #402
 * Pause-free main-thread stack scan.
 *
 * Every run since #390 ends the same way: frame 1 never returns, the worker
 * threads park, every log channel goes quiet within ~7 s and -- because this
 * catcher's own debugPrintf blocks on the wedged stdio/fs path (#289) -- no
 * creport is produced either. So nothing in the log says WHERE the main thread
 * is, and svcGetThreadContext3 only answers for a thread the kernel has
 * stopped. Pausing the main thread is forbidden (#304: a pause inside an fs IPC
 * wedges fsdev for the rest of the process).
 *
 * The stack, however, can be read without touching the thread at all.
 * main_stack_note() records the main thread's stack range from
 * diag_watchdog_start(), which runs ON that thread, and stk402_scan() walks the
 * range for words that point at code whose preceding instruction is a real
 * bl/blr -- the same filter dump_thread_context uses, so jump-table pointers
 * and stale data do not flood the log. Candidates are collected HIGH address
 * -> low (#494). Test #493 showed why: the old low->high scan filled its
 * 64-candidate cap with leftover stack words BELOW the current SP (creport
 * main SP was at d=0x1430, every printed candidate at d>=0x17f8), so the live
 * frames near the top were never reached. Walking from the stack top down
 * hits the outermost (certainly live) frames first and only reaches stale
 * data after the current SP, which is past the cap for any normal chain.
 */
typedef struct { uint64_t v; uint64_t at; } diag402_cand;
/* #507: 64 candidates ran out at d=0x1630 (5.6 KB) in test #506: the frame-1
 * chain now has more than 64 live frames (il2cpp recursion), so the scan never
 * reached the innermost frames (the 1 ms futex wait loop).  Raise the cap so
 * the full live chain reaches snoop.log. */
#define DIAG402_MAX 512
static uint64_t g_mstk_lo, g_mstk_hi;
static diag402_cand g_stk402[DIAG402_MAX];
static int g_stk402_n;
static int g_stk422_skip;   /* #422: candidates whose v-4 page is unmapped */

static void main_stack_note(void) {
  uintptr_t here = (uintptr_t)&here;
  MemoryInfo mi; u32 pi;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)here)) && mi.size) {
    g_mstk_lo = mi.addr;
    g_mstk_hi = mi.addr + mi.size;
  }
}

static int st519_readable(uintptr_t p, size_t n);   /* #528: defined in the #426 section */

static int stk402_scan(void) {
  g_stk402_n = 0;
  g_stk422_skip = 0;
  if (!g_mstk_lo || g_mstk_hi <= g_mstk_lo + 0x1000) return 0;
  uint64_t lo = (g_mstk_lo + 7) & ~7ull;
  uint64_t hi = g_mstk_hi & ~7ull;
  /* Only the top 1 MB: the scan runs every 5 s on the snoop thread and this
   * thread never sleeps deeper than that (every frame-1 chain seen so far is
   * within a few hundred KB of the stack top). */
  if (hi - lo > 0x100000ull) lo = hi - 0x100000ull;
  /* #494: stack grows down, so walk from the top (hi) downward: the first
   * candidates are the live outermost frames above the current SP. */
  for (uint64_t a = hi; a > lo && g_stk402_n < DIAG402_MAX; ) {
    a -= 8;
    /* #528: stack ranges can contain unmapped pages (#527 faulted in
     * diag426_dump at 0x18c3ae8000 inside its 256 KB stack buffer). Check
     * before every read; on a hole jump to the page below it. */
    if (!st519_readable((uintptr_t)a, 8)) {
      uint64_t pg = a & ~0xfffull;
      if (pg == 0) break;
      a = pg;
      continue;
    }
    uint64_t v = *(const uint64_t *)(uintptr_t)a;
    if (v < 0x1000 || (v & 3)) continue;
    if (!so_find_module_by_addr((const void *)(uintptr_t)v)) continue;
    /* v-4 may be on the page just BELOW the module (#422: a stack slot that
     * equals a module's load base made this read fault the scanner). Probe it
     * exactly like dump_thread_context does before dereferencing. */
    { MemoryInfo pmi; u32 ppi;
      if (R_FAILED(svcQueryMemory(&pmi, &ppi, v - 4)) || !(pmi.perm & Perm_R)) {
        g_stk422_skip++;
        continue;
      } }
    uint32_t prev = *(const uint32_t *)(uintptr_t)(v - 4);
    int is_bl  = (prev & 0xFC000000u) == 0x94000000u;
    int is_blr = (prev & 0xFFFFFC1Fu) == 0xD63F0000u;
    if (!is_bl && !is_blr) continue;
    g_stk402[g_stk402_n].v  = v;
    g_stk402[g_stk402_n].at = a;
    g_stk402_n++;
  }
  return g_stk402_n;
}

/* Raw-file friendly dump for the snoop thread (the only channel that keeps
 * writing after the stdio/fs path wedges). */
void diag402_dump(FILE *f) {
  if (!f) return;
  int n = stk402_scan();
  fprintf(f, "[stk402] stack=0x%llx..0x%llx top=0x%llx cands=%d skip422=%d\n",
          (unsigned long long)g_mstk_lo, (unsigned long long)g_mstk_hi,
          (unsigned long long)g_mstk_hi, n, g_stk422_skip);
  for (int i = 0; i < n; i++) {
    char s[40];
    resolve_addr(s, sizeof s, g_stk402[i].v);
    fprintf(f, "[stk402]   #%02d d=0x%05llx %s\n", i,
            (unsigned long long)(g_mstk_hi - g_stk402[i].at), s);
  }
}

/* ------------------------------------------------------------------ #426
 * Every engine thread's stack, scanned without pausing anyone.
 *
 * runs/b425 froze with frame 1 still inside nativeRender: the whole process
 * stopped (snoop counters frozen, heap 1920/82 MB) and only the snoop thread
 * kept writing. The main-thread scan (#402) says the main thread sits in a
 * deep libil2cpp chain, but not what the other 25 threads wait on, so the
 * deadlock cannot be named. Each intercepted CreateThread gets its own 256 KB
 * buffer (gpu_arena.c, #268), so its stack range is known at create time.
 * Here we remember each range and, on the snoop thread, walk it for return
 * addresses exactly like stk402_scan. Printed innermost first: for a parked
 * thread that is the call that is not returning, i.e. the wait it sleeps in.
 */
#define DIAG426_MAX 40
static struct { void *buf; uintptr_t top; } g_thr426[DIAG426_MAX];
static unsigned g_thr426_n;

static int diag426_find_stack(uintptr_t sp) {
  for (unsigned i = 0; i < g_thr426_n; i++) {
    uintptr_t lo = (uintptr_t)g_thr426[i].buf, hi = g_thr426[i].top;
    if (sp > lo && sp <= hi) return (int)i;
  }
  return -1;
}

void diag426_add_stack(void *buf, void *top) {
  if (!buf || !top || g_thr426_n >= DIAG426_MAX) return;
  g_thr426[g_thr426_n].buf = buf;
  g_thr426[g_thr426_n].top = (uintptr_t)top;
  g_thr426_n++;
}

/* #519: check that [p, p+n) is readable without faulting. The stack scan
 * below must never touch an unmapped page: #518 faulted at 0x4cdad79000, one
 * page past the waiting thread's stack top (buf=0x4cdad38000..0x4cdad78000). */
static int st519_readable(uintptr_t p, size_t n) {
  while (n) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)p))) return 0;
    if (!(mi.perm & Perm_R)) return 0;
    uintptr_t end = (uintptr_t)mi.addr + mi.size;
    if (end <= p) return 0;
    size_t chunk = end - p;
    if (chunk > n) chunk = n;
    p += chunk; n -= chunk;
  }
  return 1;
}

/* #518: dump the calling thread's own active return addresses and the
 * words around a futex that escalated to a stuck wait. Called from the wait
 * path itself (so the caller frames are the live engine chain). */
extern int gettid_fake(void);
void diag518_stuck(const void *ua, int val) {
  uintptr_t a = (uintptr_t)ua;
  static uintptr_t seen[64];
  static int seen_n;
  int dup = 0;
  for (int i = 0; i < seen_n; i++) if (seen[i] == a) dup = 1;
  /* #520: #519's total cap of 24 was used up by the idle startup workers
   * (18593..18616), so the 25th stuck address -- Loading.PreloadManager at
   * manager+0x80 in frame 1 -- was skipped and never scanned. Only skip a
   * duplicate address; when the table is full still scan with an empty slot. */
  if (dup) return;
  if (seen_n < 64) seen[seen_n++] = a;
  const char *nm = diag_self_name();
  { MemoryInfo mi; u32 pi;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)a)))
      debugPrintf("[st518] ua=%p val=%d tid=%d name=%s map base=%p size=0x%llx perm=%x type=%x\n",
                  (void *)a, val, gettid_fake(), nm,
                  (void *)mi.addr, (unsigned long long)mi.size,
                  (unsigned)mi.perm, (unsigned)mi.type);
    else
      debugPrintf("[st518] ua=%p val=%d tid=%d name=%s query FAILED\n",
                  (void *)a, val, gettid_fake(), nm);
  }
  for (int blk = 0; blk < 2; blk++) {
    uintptr_t base = a - 0x40u + (uintptr_t)blk * 0x40u;
    char buf[256]; size_t off = 0;
    off += (size_t)snprintf(buf + off, sizeof buf - off, "[st518] obj%c%p:",
                            blk ? '+' : '-', (void *)base);
    for (int i = 0; i < 8; i++) {
      uint64_t v = 0;
      uintptr_t p = base + 8u * (uintptr_t)i;
      MemoryInfo mi; u32 pi;
      if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)p)) && (mi.perm & Perm_R) &&
          p + 8 <= (uintptr_t)mi.addr + mi.size)
        v = *(volatile uint64_t *)p;
      off += (size_t)snprintf(buf + off, sizeof buf - off, " %llx", (unsigned long long)v);
    }
    debugPrintf("%s\n", buf);
  }
  /* Active return addresses just above our own SP (the live frames that led
   * into this futex wait), resolved to module+offset. */
  uintptr_t sp = 0;
  __asm__ volatile ("mov %0, sp" : "=r" (sp));
  uintptr_t s0 = sp & ~7ull;
  uintptr_t stop = s0 + 0x4000u;
  { int si = diag426_find_stack(s0);
    if (si >= 0 && (uintptr_t)g_thr426[si].top > s0 &&
        (uintptr_t)g_thr426[si].top < stop)
      stop = (uintptr_t)g_thr426[si].top & ~7ull; }
  debugPrintf("[st518] stack scan sp=%p stop=%p\n", (void *)s0, (void *)stop);
  int shown = 0;
  for (uintptr_t q = s0; q < stop && shown < 24; q += 8) {
    if (!st519_readable(q, 8)) { debugPrintf("[st518] stack scan unreadable @ %p -> stop\n", (void *)q); break; }
    uint64_t v = *(volatile uint64_t *)q;
    if (v < 0x1000 || (v & 3)) continue;
    if (!so_find_module_by_addr((const void *)(uintptr_t)v)) continue;
    MemoryInfo pmi; u32 ppi;
    if (R_FAILED(svcQueryMemory(&pmi, &ppi, v - 4)) || !(pmi.perm & Perm_R)) continue;
    if (!st519_readable((uintptr_t)(v - 4), 4)) continue;
    uint32_t prev = *(volatile uint32_t *)(uintptr_t)(v - 4);
    int is_bl  = (prev & 0xFC000000u) == 0x94000000u;
    int is_blr = (prev & 0xFFFFFC1Fu) == 0xD63F0000u;
    if (!is_bl && !is_blr) continue;
    char s[48]; resolve_addr(s, sizeof s, v);
    debugPrintf("[st518] bt #%d d=0x%llx %s%s\n", shown,
                (unsigned long long)(q - s0), s, is_blr ? " (blr)" : "");
    shown++;
  }
}

void diag426_dump(FILE *f) {
  if (!f) return;
  fprintf(f, "[thr426] stacks=%u\n", g_thr426_n);
  for (unsigned s = 0; s < g_thr426_n; s++) {
    uintptr_t top = g_thr426[s].top & ~7ull;
    uintptr_t lo = (uintptr_t)g_thr426[s].buf;
    if (!lo || top <= lo + 0x1000) continue;
    if (top - lo > 0x40000ull) lo = top - 0x40000ull;   /* 256 KB buffer */
    char tname[40]; tname[0] = 0;
    for (int i = 0; i < DIAG_MAX_THREADS; i++) {
      if (!g_threads[i].in_use || g_threads[i].stack_idx != (int)s) continue;
      snprintf(tname, sizeof tname, "%s", g_threads[i].name[0] ? g_threads[i].name : "?");
      break;
    }
    fprintf(f, "[thr426] s%02u name=%s\n", s, tname[0] ? tname : "?");
    int shown = 0;
    for (uintptr_t a = lo; a + 8 <= top && shown < 16; ) {
      /* #528: skip unmapped pages inside a registered stack (see #527). */
      if (!st519_readable(a, 8)) {
        uintptr_t nx = (a & ~0xfffull) + 0x1000ull;
        if (nx <= a) break;
        a = nx;
        continue;
      }
      uint64_t v = *(const uint64_t *)a;
      if (v < 0x1000 || (v & 3)) { a += 8; continue; }
      if (!so_find_module_by_addr((const void *)(uintptr_t)v)) { a += 8; continue; }
      { MemoryInfo pmi; u32 ppi;
        if (R_FAILED(svcQueryMemory(&pmi, &ppi, v - 4)) || !(pmi.perm & Perm_R))
          { a += 8; continue; } }
      uint32_t prev = *(const uint32_t *)(uintptr_t)(v - 4);
      int is_bl  = (prev & 0xFC000000u) == 0x94000000u;
      int is_blr = (prev & 0xFFFFFC1Fu) == 0xD63F0000u;
      if (!is_bl && !is_blr) { a += 8; continue; }
      { char nm[40];
        resolve_addr(nm, sizeof nm, v);
        fprintf(f, "[thr426] s%02u #%d d=0x%05llx %s\n", s, shown,
                (unsigned long long)(top - a), nm); }
      shown++;
      a += 8;
    }
    if (!shown) fprintf(f, "[thr426] s%02u buf=0x%llx top=0x%llx no-frames\n",
                        s, (unsigned long long)(uintptr_t)g_thr426[s].buf,
                        (unsigned long long)top);
  }
  fflush(f);
}

extern volatile unsigned nx495_build_seq;
extern volatile unsigned nx_rd498_prog;
static void wedge330_main(void *unused) {
  (void)unused;
  uint64_t last_change = now_tick();
  unsigned long last_queued = log_ring_queued();
  /* #375: frame progress and SD-flush progress, tracked separately from the
   * producer counter. Test #374 showed why the producer counter alone is not a
   * liveness test: the futex/timer traces keep feeding the ring while the game
   * is stuck, so `q != last_queued` stayed true forever and this catcher never
   * fired -- and the run ended with every channel (debug, snoop, sentinel, wd,
   * xdraw) going silent at the same instant, i.e. the fs data path died, not
   * the producers. A frame that does not advance, or a flusher tick that never
   * completes, is what actually means "this process is not making progress". */
  int last_frame = g_frame;
  uint64_t last_frame_change = now_tick();
  unsigned long long last_flush = log_flush_seq();
  uint64_t last_flush_change = now_tick();
  unsigned long long last_prog498 = (unsigned long long)nx495_build_seq |
                                    ((unsigned long long)nx_rd498_prog << 32);
  uint64_t last_prog498_change = now_tick();
  for (;;) {
    svcSleepThread(250ull * 1000ull * 1000ull);
    g_lb_catcher++;
    g_st431_cat = 10;            /* #431: the poll sleep returned */
    int fr = g_frame;
    /* #374: frame 1, not frame 0, is where the black screen lives (#370-#373 all
     * stop with frame=1 and nativeRender frame=1 never returning). Disarming on
     * the first returned frame made this catcher miss every one of them, so a
     * stalled frame 1 produced no creport and no per-thread PC. Keep it armed
     * until frame 2 has returned: a stall at frame 1 then faults after 15 s and
     * Atmosphere's crash reporter -- a separate process with its own fs session
     * -- lists every thread's PC and stack even when our fs log is dead. */
    if (fr >= 2) {                   /* frame 2 rendered: disarmed for good */
      for (;;) svcSleepThread(1000000000ULL);
    }
    unsigned long q = log_ring_queued();
    if (q != last_queued) {          /* a thread logged: producers put data in */
      last_change = now_tick();
      last_queued = q;
    }
    if (fr != last_frame) {          /* the render loop returned a frame */
      last_frame = fr;
      last_frame_change = now_tick();
    }
    { /* the flusher completes a write at least once a second while fs is up */
      unsigned long long fs = log_flush_seq();
      if (fs != last_flush) {
        last_flush = fs;
        last_flush_change = now_tick();
      }
    }
    { /* #498: main-thread progress = il2cpp layout calls + object reads. */
      unsigned long long pg = (unsigned long long)nx495_build_seq |
                              ((unsigned long long)nx_rd498_prog << 32);
      if (pg != last_prog498) { last_prog498 = pg; last_prog498_change = now_tick(); }
    }
    uint64_t idle = now_tick() - last_change;
    uint64_t frame_idle = now_tick() - last_frame_change;
    uint64_t flush_idle = now_tick() - last_flush_change;
    uint64_t prog_idle = now_tick() - last_prog498_change;
    /* #333: 45 s -> 15 s. Tests #329-#332 all produced NO crash report even
     * though this catcher fires after 45 s of complete silence: the frames
     * that would have told us where every thread sits never existed because
     * the run was over (or reset) first. 15 s is still far longer than any
     * legitimate frame-0 stall and short enough to be reached while the user
     * is still looking at the black screen. */
    /* #375: NO I/O BEFORE THE FAULT. #374 armed a raw `stage:wedge-fire` write
     * here, and when the fs session is the thing that died that write never
     * returns: the catcher hangs one line before the fault, so the run again
     * produced no creport. The fault itself must be the first thing that
     * happens. Triggers, all measured on state the catcher reads from RAM:
     *   - no frame progress for 30 s  (Unity's loop is not returning)
     *   - flusher silent for 12 s     (the fs/SD data path is dead)
     *   - producers silent for 45 s   (nothing in the process is doing work) */
    /* #378: #377 ended its logs ~1.2 s into frame 1 and produced no creport,
     * so the old 12 s fs-silence / 30 s frame-silence gates were never
     * reached: whatever happened, happened first. The flusher completes a
     * write every second while fs is healthy (it is silent during a 20 s
     * asset load only if it is BLOCKED), so 5 s of fs silence is already a
     * hard "the fs path is gone" signal, not a slow-load false positive. */
    /* #382: #381 proved those windows were far too short. Test #381 reached
     * frame 1 and the first scene load ("Screen Fade", "Enums", the
     * Internal-ErrorShader fallback) and then this catcher fired while
     * Loading.PreloadManager was still WAITING inside fs (d_wait=932, i.e.
     * actively reading). The creport in that zip shows the break address is
     * our own svcBreak (aota_nx+0x9136f0), so #381 did NOT crash: it was
     * killed here, mid-load. A first scene on SD can legitimately take a
     * minute or more, so the windows are now wide enough that only a real
     * wedge trips them, and the wait is visible in the log meanwhile. */
    int trigger = 0;
    /* #402: 45 s of frame silence AND 30 s of producer silence. The producer
     * half keeps a legitimately slow first-scene load (which logs fs reads)
     * from being killed: in #401 nothing logged at all after ~7 s, so the pair
     * only trips on a real wedge -- and it now trips twice as fast as #382's
     * 120 s, i.e. while the user is still looking at the black screen. */
    /* #510: #509 proved frame 1 was still loading when this catcher fired.
     * Our own 1500 ms fallback-type wait (nx_rd478_pre) makes frame 0 take
     * ~2 min (78 waits) and frame 1 ~2 min (72 waits); at 116 s the loader
     * finally woke main ([fxown] WAKE ... by tid=2291) and main resumed
     * (PhysicsCore2DModule class lookups, prefs, thread create), then ran
     * ~60 s with no debug line and the old 30/45 s gates broke it. Widen all
     * windows so a genuinely slow load can finish; a real wedge still trips.
     * (see AGENTS.md #509) */
    if (tick_to_ns(flush_idle) >= 90000000000ull) trigger = 2;
    else if (tick_to_ns(frame_idle) >= 150000000000ull &&
             tick_to_ns(idle) >= 75000000000ull) trigger = 1;
    else if (tick_to_ns(idle) >= 180000000000ull) trigger = 3;
    /* #497: #496 stayed in frame 1 for 30 min while producers kept logging
     * (futex/alloc spam), so idle never grew and this catcher never fired --
     * and the snoop thread wedged mid-write, so its own detector never
     * fired either.  A frame-1 state that lasts 90 s is a wall whatever the
     * producers do; fault so Atmosphere's creport shows every thread. */
    /* #498: #497's 90 s trigger-4 did not fire because the snoop freeze
     * detector faulted first while main was still doing layout/read work.
     * Require the main-thread progress counters to be flat for 30 s too. */
    else if (tick_to_ns(frame_idle) >= 240000000000ull && fr <= 1 &&
             tick_to_ns(prog_idle) >= 60000000000ull) trigger = 4;
    /* #402: the old "still busy" debugPrintf is GONE. Test #401 produced no
     * creport at all, and the only I/O this catcher ever did was that line:
     * once the stdio/fs path wedges (#289) the write never returns, so the
     * thread that exists to fault was parked one line before its own fault.
     * RAM-only scan instead -- it cannot block, and its result rides in the
     * creport registers (x11..x15). */
    if (!trigger && tick_to_ns(frame_idle) >= 5000000000ull &&
        (g_lb_catcher % 8u) == 0u)
      { g_st431_cat = 11; stk402_scan(); g_st431_cat = 12; }
    if (trigger) {
      g_st431_cat = 13;          /* #431: faulting now */
      int sn = stk402_scan();
      /* #494: scan is top-down, so g_stk402[0..3] are the 4 outermost LIVE frames. */
      for (int k = 0; k < 4; k++)
        g_wedge402[k] = (k < sn) ? g_stk402[k].v : 0;
      g_wedge402[4] = (uint64_t)sn;
      g_wedge_break = 1;             /* handler: no fs dump, break now */
      wedge330_fault(0x30333321ul | ((unsigned long)trigger << 8),
                     (unsigned long)(tick_to_ns(frame_idle) / 1000000ull),
                     log_flush_seq(), (unsigned long)fr,
                     q, log_dropped_lines(),
                     g_lb_catcher, g_lb_sentinel, g_lb_alive2, g_lb_wd);
    }
  }
}

/* #292 sentinel: an independent thread whose only job is to prove process
 * liveness. It never touches the log lock, the futex shims or diag state, so
 * its file going quiet means EVERYTHING stopped -- not just the watchdog. */
int diag_frame_now(void) { return g_frame; }

/* Build #373: the sentinel outlives the watchdog (it takes no log lock and no
 * diag lock), so give it the one thing #372's logs could not answer: WHERE the
 * main and preload threads are while frame 1 never returns. Context is read
 * WITHOUT pausing (see snapshot_thread); a failing read is reported as "busy",
 * never forced with svcSetThreadActivity, so this witness cannot wedge fsdev. */
static int d373_pc(const char *needle, uint64_t *pc, uint64_t *lr) {
  for (int i = 0; i < DIAG_MAX_THREADS; i++) {
    if (!g_threads[i].in_use || !g_threads[i].handle) continue;
    if (g_threads[i].handle == threadGetCurHandle()) continue;
    if (!needle || !strstr(g_threads[i].name, needle)) continue;
    ThreadContext c;
    if (R_FAILED(svcGetThreadContext3(&c, g_threads[i].handle))) return 0;
    *pc = c.pc.x; *lr = c.lr;
    return 1;
  }
  return 0;
}

static void sentinel_main(void *unused) {
  (void)unused;
  xd_stage_raw("stage:sentinel-start");   /* #332: raw, flushed, before any sleep */
  int fd = open("sdmc:/switch/aota/sentinel.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (fd < 0) return;
  ssize_t w0 = write(fd, "[s292] boot\n", 12); (void)w0;
  /* [b312] 250 ms instead of 1 s, and the frame index with it. Test #311's
   * sentinel stopped after `boot` and the watchdog after one 1 s tick, so the
   * run either died or wedged within a second of frame 0 -- which of the two
   * cannot be told apart from the log, because debugPrintf DROPS lines when
   * g_log_lock is contended (util.c #267). The frame counter separates them:
   * alive n climbing with frame frozen == wedged; alive stopping == the
   * process is gone. */
  for (int n = 1; n <= 2400; n++) {
    svcSleepThread(250ull * 1000ull * 1000ull);
    g_lb_sentinel++;
    g_st431_sent = 10;           /* #431: the sleep returned */
    char buf[160];
    uint64_t mpc = 0, mlr = 0, ppc = 0, plr = 0;
    int mok = d373_pc("Main", &mpc, &mlr);
    int pok = d373_pc("Preload", &ppc, &plr);
    int len = snprintf(buf, sizeof buf,
                       "[s292] alive n=%d frame=%d main=%s%llx/%llx "
                       "pre=%s%llx/%llx\n",
                       n, diag_frame_now(),
                       mok ? "" : "busy,",
                       (unsigned long long)mpc, (unsigned long long)mlr,
                       pok ? "" : "busy,",
                       (unsigned long long)ppc, (unsigned long long)plr);
    if (len > 0) {
      g_st431_sent = 11;         /* #431: inside the sentinel write */
      ssize_t w = write(fd, buf, (size_t)len);
      g_st431_sent = 12;         /* #431: it returned */
      (void)w;
    }
  }
  close(fd);
}

/* Build #318: the #292 sentinel writes through newlib/fsdev -- the same fs
 * session behind every other log line. Test #317 went black with debug.log,
 * wd290.log AND sentinel.log all stopping within ~250 ms of each other, so
 * either the process ended (nothing left to write) or that fs session wedged
 * (every later write blocks forever); the logs cannot tell the two apart.
 * This third witness opens its own FsFile (a separate fs IPC session: no
 * newlib, no fsdev, no g_log_lock, no registry lock) and keeps ticking, which
 * separates the cases:
 *   alive.log keeps growing -> process alive, the fsdev/log path wedged
 *   alive.log stops too     -> the process itself is gone
 * It also carries the main engine thread's wait beacon and the #317 hook
 * counters (calls/anomalies), so a surviving channel still names the state. */
void nx_msg317_stats(uint64_t *calls, uint64_t *anom);   /* main.c */

static void alive2_main(void *unused) {
  (void)unused;
  /* #360: back to the shared fsdev filesystem. #359 gave this witness its own
   * session (fsOpenSdCardFileSystem) and test #359 showed it bought nothing:
   * the log flusher's session open failed outright (`[log359] own SD session
   * unavailable`) and this one's first write came back rc=0x307202 (an fs
   * service error), so alive.log stayed 0 bytes again -- while the extra sdmc
   * session was live exactly while Unity parsed /proc and /sys at boot (that
   * run's SystemInfo came back Cores=1 / Memory=0 / mask 0x4). One fs client,
   * as in b358, and say WHY the witness died if it does. */
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) { debugPrintf("[a318] no sdmc filesystem (alive.log unavailable)\n"); return; }
  (void)fsFsCreateFile(fs, "/switch/aota/alive.log", 0, 0);   /* EEXIST is fine */
  FsFile f;
  if (R_FAILED(fsFsOpenFile(fs, "/switch/aota/alive.log", FsOpenMode_Write, &f))) {
    debugPrintf("[a318] alive.log open FAILED\n");
    return;
  }
  (void)fsFileSetSize(&f, 0);
  s64 off = 0;
  for (int n = 1; n <= 2400; n++) {
    svcSleepThread(250ull * 1000ull * 1000ull);
    g_lb_alive2++;
    g_st431_alive = 10;          /* #431: the sleep returned */
    uint64_t mtid = 0, mwait = 0;
    int mkind = -1;
    for (int i = 0; i < DIAG_MAX_THREADS; i++) {
      if (g_threads[i].in_use && g_threads[i].is_main_engine) {
        mtid  = g_threads[i].tid;
        mkind = g_threads[i].wait_kind;
        mwait = (uint64_t)(uintptr_t)g_threads[i].wait_obj;
        break;
      }
    }
    uint64_t c317 = 0, a317 = 0;
    nx_msg317_stats(&c317, &a317);
    char buf[176];
    int len = snprintf(buf, sizeof buf,
                       "[a318] n=%d frame=%d idle_ms=%llu main=%llu/%s/0x%llx c317=%llu/%llu\n",
                       n, diag_frame_now(),
                       (unsigned long long)(tick_to_ns(now_tick() - g_last_progress) / 1000000ull),
                       (unsigned long long)mtid, wait_kind_name(mkind),
                       (unsigned long long)mwait,
                       (unsigned long long)c317, (unsigned long long)a317);
    if (len <= 0) continue;
    g_st431_alive = 11;          /* #431: inside fsFileWrite */
    Result wr = fsFileWrite(&f, off, buf, (size_t)len, FsWriteOption_Flush);
    g_st431_alive = 12;          /* #431: it returned */
    if (R_FAILED(wr)) {
      if (n == 1) debugPrintf("[a318] alive.log write FAILED rc=0x%x\n", wr);
      return;
    }
    off += len;
  }
  fsFileClose(&f);
}

void diag_watchdog_start(void) {
  if (g_wd_started) return;
  g_wd_started = 1;
  main_stack_note();   /* #402: runs on the main thread -- its stack range */
  nro_range_init();
  if (g_last_progress == 0) g_last_progress = now_tick();
  /* Build #265: probe the two userspace locks libnx threadCreate takes
   * before calling it. Test #264 proved the main thread stops between
   * [wd264] and the armed/FAILED print -- inside threadCreate (stack alloc
   * = heap lock, virtmemLock, svcMapMemory, svcCreateThread), in
   * threadStart, or in the armed print's g_log_lock. Each probe brackets
   * one suspect; the last probe line printed names the held lock. A
   * missing first probe line means g_log_lock was already wedged.
   * NOTE: aligned_alloc is deliberate -- it is exactly what
   * __libnx_aligned_alloc calls, and unlike malloc/memalign it is NOT
   * linker-wrapped by this codebase, so the probe tests the plain newlib
   * heap lock threadCreate's stack alloc takes. */
  /* #332: test #331 stopped after [tls269] and BEFORE the frame-0 render call
   * (xdraw.log has no stage:render0-call), i.e. inside this function: thread
   * creation/stack allocation or one of the new witnesses. The markers below
   * bracket every step on the fsync'd channel, so the next log names the call
   * that never returns instead of only "somewhere in diag_watchdog_start". */
  debugPrintf("[wd265] probing heap lock\n");
  xd_stage("stage:wd-heap-probe");
  void *wd_probe = aligned_alloc(0x1000, 0x4000);
  if (wd_probe) free(wd_probe);
  debugPrintf("[wd265] heap lock free\n");
  xd_stage("stage:wd-heap-ok");
  debugPrintf("[wd265] probing virtmem lock\n");
  virtmemLock();
  virtmemUnlock();
  debugPrintf("[wd265] virtmem lock free\n");
  xd_stage("stage:wd-virtmem-ok");
  /* libnx thread: deliberately NOT via the pthread shim under test.
   * 16 KiB stack, priority 0x2C (same band as main), default core. */
  debugPrintf("[wd265] creating watchdog thread\n");
  Result rc = threadCreate(&g_wd_thread, watchdog_main, NULL, NULL, 0x4000, 0x2C, -2);
  debugPrintf("[wd265] threadCreate returned rc=0x%x\n", rc);
  xd_stage("stage:wd-created");
  Result start_rc = R_SUCCEEDED(rc) ? threadStart(&g_wd_thread) : rc;
  xd_stage("stage:wd-started");
  if (R_SUCCEEDED(start_rc))
    debugPrintf("[wd] watchdog armed (stall=%llus, poll=1s)\n",
                (unsigned long long)(DIAG_STALL_NS / 1000000000ull));
  else
    debugPrintf("[wd] watchdog FAILED to start rc=0x%x\n", start_rc);
  /* #292: second, independent liveness witness (own file, own thread). */
  { static Thread s_thr;
    xd_stage("stage:sentinel-create");
    Result src = threadCreate(&s_thr, sentinel_main, NULL, NULL, 0x4000, 0x2C, -2);
    debugPrintf("[wd292] sentinel threadCreate rc=0x%x\n", src);
    xd_stage("stage:sentinel-created");
    if (R_SUCCEEDED(src)) debugPrintf("[wd292] sentinel start rc=0x%x\n", threadStart(&s_thr));
    xd_stage("stage:sentinel-started"); }
  /* #330: frame-0 stall catcher -> Atmosphere's creport (fs-independent dump). */
  { static Thread w_thr;
    xd_stage("stage:wedge-create");
    Result wrc = threadCreate(&w_thr, wedge330_main, NULL, NULL, 0x4000, 0x2C, -2);
    debugPrintf("[wd330] stall catcher threadCreate rc=0x%x\n", wrc);
    xd_stage("stage:wedge-created");
    if (R_SUCCEEDED(wrc))
      debugPrintf("[wd330] stall catcher start rc=0x%x (faults after 45s with no \
frame progress AND 30s of producer silence, or 60s of fs silence; it does NO \
I/O before the fault, #402)\n", threadStart(&w_thr));
    xd_stage("stage:wedge-started"); }
  /* #318: third, session-independent witness (see alive2_main). */
  { static Thread a_thr;
    xd_stage("stage:alive2-create");
    Result arc = threadCreate(&a_thr, alive2_main, NULL, NULL, 0x4000, 0x2C, -2);
    debugPrintf("[a318] alive2 threadCreate rc=0x%x\n", arc);
    if (R_SUCCEEDED(arc)) debugPrintf("[a318] alive2 start rc=0x%x\n", threadStart(&a_thr));
    xd_stage("stage:alive2-started"); }
  xd_stage("stage:watchdog-returned");
}
