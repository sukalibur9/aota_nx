/* libc_shim.c -- bionic-compatible libc wrappers for libcrx.so + libc++_shared
 *
 * The Android engine and its C++ runtime are linked against bionic. Where the
 * bionic and newlib ABIs differ (struct layouts, flag values, missing
 * functions) we provide converting wrappers here; everything that matches is
 * passed straight through from imports.c. Online/IPC functionality (sockets,
 * fork/exec, dlopen of system libs) is dead on Switch and stubbed to fail
 * cleanly so the engine falls back to offline behaviour.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>  /* strncasecmp */
#include <math.h>
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <malloc.h>
#include "config.h"    /* GAME_HOME for the case-test scratch path */
#include "nx_fonts.h"   /* Switch shared fonts served as /system/fonts */
#include "vulkan_shim.h" /* Vulkan WSI translation (mesa-switch NVK) */
#include <wchar.h>
#include <wctype.h>
#include <time.h>
#include <sys/stat.h>
#include <switch.h>
#include <EGL/egl.h>     /* eglGetProcAddress: resolve the full GLES API for dlsym */

#include "config.h"
#include "util.h"
#include "error.h"
#include "imports.h"   /* dynlib_find_export (dlsym shim lookup) */
#include "nx_patch_os.h"  /* OS_GC_* -- derived Boehm-GC bridge globals */
#include "asset_pack.h"     /* packed-asset VFS: every read path below checks it first */
#include "so_util.h"
#include "libc_shim.h"
#include "android_native_unity.h"
#include "diag.h"
#include "vsync_fake.h"  /* Unity 6 vsync counter binding */

/* #380: the asset read cache is 6 MB (RC_NBLOCK * RC_BLOCK below). A file much
 * larger than that -- base.apk is 636 MB -- can never be helped by it, and the
 * miss path used to hold its lock across every 64K SD read. Kept here because
 * open_fake needs it long before the cache itself is defined. */
#define RC_MAX_BYTES (8u * 1024u * 1024u)

// ---------------------------------------------------------------------------
// fortify (_chk) wrappers: ignore the object-size argument
// ---------------------------------------------------------------------------

void *__memcpy_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) { (void)dstlen; return memcpy(dst, src, n); }
void *__memmove_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) { (void)dstlen; return memmove(dst, src, n); }
void *__memset_chk_fake(void *dst, int c, size_t n, size_t dstlen) { (void)dstlen; return memset(dst, c, n); }
char *__strcat_chk_fake(char *dst, const char *src, size_t dstlen) { (void)dstlen; return strcat(dst, src); }
char *__strchr_chk_fake(const char *s, int c, size_t slen) { (void)slen; return strchr(s, c); }
char *__strcpy_chk_fake(char *dst, const char *src, size_t dstlen) { (void)dstlen; return strcpy(dst, src); }
size_t __strlen_chk_fake(const char *s, size_t slen) { (void)slen; return strlen(s); }
char *__strncat_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) { (void)dstlen; return strncat(dst, src, n); }
char *__strncpy_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) { (void)dstlen; return strncpy(dst, src, n); }
char *__strncpy_chk2_fake(char *dst, const char *src, size_t n, size_t dstlen, size_t srclen) { (void)dstlen; (void)srclen; return strncpy(dst, src, n); }
char *__strrchr_chk_fake(const char *s, int c, size_t slen) { (void)slen; return strrchr(s, c); }
int __vsnprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, va_list va) { (void)flag; (void)slen; return vsnprintf(s, maxlen, fmt, va); }
int __vsprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, va_list va) { (void)flag; (void)slen; return vsprintf(s, fmt, va); }

int __snprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, ...) {
  (void)flag; (void)slen;
  va_list va; va_start(va, fmt);
  int r = vsnprintf(s, maxlen, fmt, va);
  va_end(va);
  return r;
}
int __sprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, ...) {
  (void)flag; (void)slen;
  va_list va; va_start(va, fmt);
  int r = vsprintf(s, fmt, va);
  va_end(va);
  return r;
}

// fortified read helpers ignore the buffer-size guard
int   __open_2_fake(const char *path, int flags) { return open_fake(path, flags); }
long  __read_chk_fake(int fd, void *buf, size_t count, size_t buflen) { (void)buflen; return read(fd, buf, count); }
long  __pread_chk_fake(int fd, void *buf, size_t count, long off, size_t buflen) {
  (void)buflen;
  long cur = lseek(fd, 0, SEEK_CUR);
  if (cur < 0 || lseek(fd, off, SEEK_SET) < 0) return -1;
  long r = read(fd, buf, count);
  lseek(fd, cur, SEEK_SET);
  return r;
}
void  __FD_SET_chk_fake(int fd, void *set, size_t setlen) { (void)setlen; if (set && fd >= 0 && fd < 1024) ((unsigned long *)set)[fd / (8 * sizeof(long))] |= (1ul << (fd % (8 * sizeof(long)))); }
int   __FD_ISSET_chk_fake(int fd, const void *set, size_t setlen) { (void)setlen; if (set && fd >= 0 && fd < 1024) return (((const unsigned long *)set)[fd / (8 * sizeof(long))] >> (fd % (8 * sizeof(long)))) & 1; return 0; }

// ---------------------------------------------------------------------------
// misc bionic functions
// ---------------------------------------------------------------------------

// Native twin of the android.os.Build.* JNI fields. libunity calls this to
// detect API level / ABI / device; returning "" (the old stub) made it
// mis-detect the platform. Hand back Switch-sane values for the keys engines
// actually query; everything else stays empty (= property unset, the normal
// Android case). Return value is the value length, per bionic contract.
int __system_property_get_fake(const char *name, char *value) {
  if (!value) return 0;
  const char *v = "";
  if (name) {
    if      (!strcmp(name, "ro.build.version.sdk"))        v = "33";
    else if (!strcmp(name, "ro.build.version.release"))    v = "13";
    else if (!strcmp(name, "ro.build.version.codename"))   v = "REL";
    else if (!strcmp(name, "ro.product.cpu.abi"))          v = "arm64-v8a";
    else if (!strcmp(name, "ro.product.cpu.abilist"))      v = "arm64-v8a";
    else if (!strcmp(name, "ro.product.cpu.abilist64"))    v = "arm64-v8a";
    else if (!strcmp(name, "ro.product.cpu.abi2"))         v = "";
    else if (!strcmp(name, "ro.product.model"))            v = "Switch";
    else if (!strcmp(name, "ro.product.manufacturer"))     v = "Nintendo";
    else if (!strcmp(name, "ro.product.brand"))            v = "Nintendo";
    else if (!strcmp(name, "ro.product.name"))             v = "Switch";
    else if (!strcmp(name, "ro.product.device"))           v = "Switch";
    else if (!strcmp(name, "ro.product.board"))            v = "nx";
    else if (!strcmp(name, "ro.hardware"))                 v = "nx";
    else if (!strcmp(name, "ro.board.platform"))           v = "nx";
    else if (!strcmp(name, "ro.build.fingerprint"))        v = "Nintendo/Switch/Switch:13/REL/10007:user/release-keys";
    else if (!strcmp(name, "ro.build.characteristics"))    v = "default";
    else if (!strcmp(name, "ro.build.type"))               v = "user";
    else if (!strcmp(name, "ro.build.tags"))               v = "release-keys";
    else if (!strcmp(name, "ro.debuggable"))               v = "0";
    else if (!strcmp(name, "ro.secure"))                   v = "1";
    else if (!strcmp(name, "ro.kernel.qemu"))              v = "0";
    else if (!strcmp(name, "ro.opengles.version"))         v = "196610"; /* GLES 3.2 */
    else if (!strcmp(name, "dalvik.vm.heapsize"))          v = "512m";
    else if (!strcmp(name, "persist.sys.timezone"))        v = "UTC";
  }
  size_t n = strlen(v);
  if (n > 91) n = 91;            /* PROP_VALUE_MAX-1 */
  memcpy(value, v, n); value[n] = '\0';
  return (int)n;
}
unsigned long getauxval_fake(unsigned long type) { (void)type; return 0; }

int gettid_fake(void) {
  u64 tid = 1;
  if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE)) && tid)
    return (int)(tid & 0x7fffffff);
  return 1;
}

/* Build #308: who is the main thread? The vsync-counter bind below used to
 * accept the FIRST futex wait after the render loop opened, whoever made it.
 * In test #307 that was the il2cpp GC helper idling (tid=8695, caller in
 * libil2cpp): the pacer then bumped a bogus u64 at that object's +0x58 and
 * pulsed it 60x/s while the real frame pacer wait stayed unbound. Only the
 * thread that calls nativeRender can be waiting for a frame to be presented,
 * so the bind is gated on it. main() records itself right after the log is
 * up, before any game thread exists. */
static u64 g_main_gtid = 0;

void port_note_main_thread(void) {
  u64 tid = 0;
  if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE)))
    g_main_gtid = tid;
}

int port_is_main_thread(void) {
  u64 tid = 0;
  if (!g_main_gtid) return 0;
  if (R_FAILED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) return 0;
  return tid == g_main_gtid;
}

#define ARM64_SYS_GETTID            178
#define ARM64_SYS_FUTEX             98
#define ARM64_SYS_SCHED_GETAFFINITY 123
#define ARM64_SYS_SCHED_SETAFFINITY 122
#define ARM64_SYS_PROCESS_VM_READV  270
#define ARM64_SYS_PROCESS_VM_WRITEV 271

/* Build #74: newlib malloc locking. newlib wraps heap ops (malloc/free/realloc)
 * in __malloc_lock/__malloc_unlock. libnx 4.9.0 (pinned by wrapper) predates
 * the malloc-lock wiring added in ~4.11, so the default is a no-op stub --
 * meaning Unity's 30+ threads (main, UnityMain, AsyncRead, workers) do
 * concurrent malloc/free WITHOUT locking, causing timing-sensitive heap
 * corruption. The Instruction Abort post-vkAcquireNextImageKHR (corrupted
 * function pointer/return address, different address each run) fits this.
 * We define the strong symbols with a recursive RMutex (newlib docs say the
 * lock can be taken re-entrantly). If libnx ever provides its own, the
 * linker picks the strong wrapper symbol. Safe no-op if locks turn out
 * to already be present (just adds a tiny overhead). */
static RMutex g_malloc_rmutex;
static int g_malloc_rmutex_init = 0;
void __malloc_lock(struct _reent *reent) {
    (void)reent;
    if (!g_malloc_rmutex_init) {
        rmutexInit(&g_malloc_rmutex);
        g_malloc_rmutex_init = 1;
    }
    rmutexLock(&g_malloc_rmutex);
}
void __malloc_unlock(struct _reent *reent) {
    (void)reent;
    rmutexUnlock(&g_malloc_rmutex);
}

// futex(2) emulation for the il2cpp runtime, which synchronizes its GC,
// thread pool and locks with raw futex.
//
// Design (build #91): per-address wait slots.
//
// Unity 6000.5.8f1 uses a "pulse" wake pattern: FUTEX_WAKE issued WITHOUT
// changing *uaddr (observed 4x in the build #88 hardware test). Correct Linux
// futex semantics require futex_wait to return 0 when woken even while
// *uaddr == val still holds.
//
// Build #89 tried exactly that -- break out of the wait when
// condvarWaitTimeout reported success ("signaled") instead of re-checking the
// value. It unblocked the main thread (Unity reached asset loading), but then
// the Switch froze hard (error 2162-0004, 10 s force-shutdown, log tail was
// binary garbage = heap corruption).
//
// Root cause of the #89 freeze: the condvar it waited on is shared by EVERY
// futex address hashing to the same bucket (FUTEX_WAKE wakes the whole
// bucket). A wake issued for address X therefore also released waiters parked
// on unrelated address Y with a false "success". Those threads proceeded past
// waits whose condition was never satisfied -- e.g. entered a mutex critical
// section while the owner still held it -- corrupting the heap until the
// kernel aborted the process. The value re-check that #88 relied on is the
// only thing that made bucket-wide wakes safe; #89 dropped it on the wake
// path, turning cross-address wakes into silent data races.
//
// The fix: never share a wait queue between different addresses. Each waiter
// attaches to a slot keyed by its EXACT uaddr; FUTEX_WAKE signals only the
// slot of the address being woken. A "signaled" wake therefore provably means
// YOUR address was pulsed, and returning 0 without a value re-check is then
// correct Linux semantics. Each slot carries a generation counter bumped by
// the waker while holding the slot mutex; the waiter captures the generation
// while holding the same mutex and then sleeps atomically on the slot
// condvar, so a wake can be neither lost nor misattributed. (Verified against
// libnx 4.9.0: condvarWaitTimeout requires the mutex held, returns it held,
// returns 0 on signal and a 0xEA01-valued error on timeout.)
//
// Safety nets kept from #90: waits are chunked (16 ms); over-long timeouts
// (e.g. Unity's 49-day "infinite" 0xFFFFFFFF ms) are capped at 100 ms and then
// fake-woken (return 0) so a genuinely lost pulse can never hang forever;
// short timeouts still return a real ETIMEDOUT.
#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_CMD_MASK    0x7f  // strip FUTEX_PRIVATE_FLAG(128)/CLOCK_REALTIME(256)

/* Build #289: the futex bookkeeping locks below are plain CAS spin locks, NOT
 * libnx Mutex. libnx mutexLock() publishes the owner's KERNEL HANDLE in the
 * mutex word and asks svcArbitrateLock to arbitrate; when that call fails
 * libnx runs svcBreak(BreakReason_Assert) -- a fatal user break, not a
 * recoverable error. Crash log 01794988221 is exactly that chain:
 *     PC  svcBreak        (libnx svc.s:234)
 *     LR  mutexLock       (libnx mutex.c:60, R_FAILED(svcArbitrateLock))
 *     ret futex_slot_find (libc_shim.c, &futex_tab_lock)
 *     ret vsync_thread_fn (vsync_fake.c:113)
 * The kernel refused to arbitrate against the handle stored in
 * futex_tab_lock, i.e. that word held the handle of a thread that no longer
 * exists (a game thread that went away while holding it). A CAS lock keeps no
 * owner handle, so the worst case is a spin -- never a process-killing break.
 * Spinning yields (svcSleepThread(0)) so the holder still gets the CPU: this
 * port must never rely on a millisecond timer sleep waking it up. */
typedef struct { volatile u32 v; } fx_lock_t;
static inline int fx_trylock(fx_lock_t *l) {
  u32 expected = 0;
  return (int)__atomic_compare_exchange_n(&l->v, &expected, 1u, 0,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void fx_unlock(fx_lock_t *l) {
  __atomic_store_n(&l->v, 0u, __ATOMIC_RELEASE);
}
static inline void fx_lock(fx_lock_t *l) {
  while (!fx_trylock(l)) svcSleepThread(0);
}

#define FUTEX_SLOTS 1024  // distinct futex addresses ever waited on; Unity uses dozens
typedef struct {
  uintptr_t uaddr;  // exact waited-on address; 0 = free slot (sticky once bound)
  u64 gen;          // bumped under m on every FUTEX_WAKE for uaddr
  int refcount;     // waiters currently attached
  unsigned fakewake; // #288: consecutive fake-wakes with no genuine pulse
  /* Build #430: the value the last waiter asked to be woken from, its tid and
   * how many FUTEX_WAKE calls ever reached this address. runs/b429 froze with
   * 25 threads asleep on 25 different words, every one of them holding
   * 0xFF80xxxx (a claimed job-queue lock, see libunity+0x121b77c), gen==0 (no
   * wake ever delivered) while 15 finished jobs waited in the queue ring
   * (head=0 tail=15). The pair exp/now separates the two possible causes:
   *   exp == now  -> genuine deadlock: the lock holder never released, so no
   *                  wake was ever owed;
   *   exp != now  -> our emulation lost the wake (the word changed and the
   *                  waiter was not told).
   * wakes==0 on a contended address says the producer never called futex
   * WAKE at all, which points at the engine, not the shim. */
  int wait_val;
  int wait_tid;
  unsigned wakes;
  fx_lock_t m;      // #289: CAS lock, was Mutex -- see the note above
  CondVar cv;       // signaled only for THIS uaddr
} futex_slot_t;
static futex_slot_t futex_slots[FUTEX_SLOTS];  // zero-init: all free
static fx_lock_t futex_tab_lock;                // #289: guards uaddr/refcount allocation

// Attach to the slot for uaddr, creating it if needed. Returns NULL only if
// every slot is in use (practically unreachable at 1024); the caller then
// uses the legacy bucket fallback (value-check only, no pulse break).
static futex_slot_t *futex_slot_acquire(volatile int32_t *uaddr) {
  futex_slot_t *s = NULL;
  /* Build #264: bounded try-lock instead of a blocking mutexLock. Test
   * #263 proved a futex waiter stops between the [futex] WAIT print and
   * the SLOT-WAIT print -- inside this acquire (or at the SLOT-WAIT print).
   * If futex_tab_lock is held by a wedged thread, a blocking lock hangs
   * forever; try-lock + yield lets us give up after ~1000 tries and fall
   * back to the bucket path (different locks) instead. The common case
   * (free lock) still acquires on the first try. */
  int locked = 0;
  for (int i = 0; i < 1000; i++) {
    if (fx_trylock(&futex_tab_lock)) { locked = 1; break; }
    svcSleepThread(0);  /* yield: let the holder run */
  }
  if (!locked) return NULL;  /* caller falls back to the bucket path */
  for (int i = 0; i < FUTEX_SLOTS; i++)
    if (futex_slots[i].uaddr == (uintptr_t)uaddr) { s = &futex_slots[i]; break; }
  if (!s)
    for (int i = 0; i < FUTEX_SLOTS; i++)
      if (futex_slots[i].uaddr == 0 && futex_slots[i].refcount == 0) {
        s = &futex_slots[i];
        s->uaddr = (uintptr_t)uaddr;
        s->gen = 0;  // safe: refcount==0 means no waiter can compare a stale gen
        break;
      }
  if (s) s->refcount++;
  fx_unlock(&futex_tab_lock);
  return s;
}

static void futex_slot_release(futex_slot_t *s) {
  fx_lock(&futex_tab_lock);
  s->refcount--;
  // uaddr stays bound (sticky): a later waiter reuses the slot and captures a
  // fresh gen, so there is no stale-generation hazard; a waker arriving while
  // no one waits still finds the slot and signals an empty condvar (harmless).
  fx_unlock(&futex_tab_lock);
}

// Find WITHOUT creating: the wake path must not allocate a slot for an
// address no one waits on (the pulse is then simply lost, as on Linux).
static futex_slot_t *futex_slot_find(volatile int32_t *uaddr) {
  futex_slot_t *s = NULL;
  fx_lock(&futex_tab_lock);
  for (int i = 0; i < FUTEX_SLOTS; i++)
    if (futex_slots[i].uaddr == (uintptr_t)uaddr) { s = &futex_slots[i]; break; }
  fx_unlock(&futex_tab_lock);
  return s;
}

/* Build #426: who is still waiting, and what the word holds now.
 *
 * runs/b425 froze with frame 1 inside nativeRender and no crash: snoop
 * counters and heap stopped moving, so no thread made progress. The last
 * debug lines are futex waits ([futex] WAIT tid=716 val=-8388607) and a
 * semaphore post loop from Loading.PreloadManager (tid=715). A wait whose
 * word already changed is a lost wakeup in this emulation, not a game bug,
 * and the log cannot tell those apart. This dump (snoop thread, every 5 s)
 * prints every slot with a live waiter: address, the value IN the word right
 * now, generation, waiter count and consecutive fake-wakes. A waiter whose
 * word no longer equals what it waited for should have been woken -- compare
 * [futex] WAIT val= with the printed val=. */
void futex_dump_slots(FILE *f) {
  if (!f) return;
  int shown = 0, total = 0;
  for (int i = 0; i < FUTEX_SLOTS && shown < 32; i++) {
    if (!futex_slots[i].uaddr || futex_slots[i].refcount <= 0) continue;
    total++;
    int32_t val = 0; int readable = 0;
    { MemoryInfo mi; u32 pi;
      if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, futex_slots[i].uaddr)) &&
          (mi.perm & Perm_R)) {
        val = *(volatile int32_t *)futex_slots[i].uaddr;
        readable = 1;
      } }
    if (readable)
      fprintf(f, "[fx426] ua=0x%llx val=%d exp=%d gen=%llu waiters=%d tid=%d wakes=%u fakewake=%u\n",
              (unsigned long long)futex_slots[i].uaddr, (int)val,
              futex_slots[i].wait_val,
              (unsigned long long)futex_slots[i].gen,
              futex_slots[i].refcount, futex_slots[i].wait_tid,
              futex_slots[i].wakes, futex_slots[i].fakewake);
    else
      fprintf(f, "[fx426] ua=0x%llx val=unreadable exp=%d gen=%llu waiters=%d tid=%d wakes=%u fakewake=%u\n",
              (unsigned long long)futex_slots[i].uaddr,
              futex_slots[i].wait_val,
              (unsigned long long)futex_slots[i].gen,
              futex_slots[i].refcount, futex_slots[i].wait_tid,
              futex_slots[i].wakes, futex_slots[i].fakewake);
    shown++;
  }
  fprintf(f, "[fx426] active=%d shown=%d\n", total, shown);
  fflush(f);
}

/* Build #288: how many consecutive fake-wakes on one address we tolerate
 * before reporting a real timeout instead of an invented "woken". 16 x 10 ms
 * = 160 ms: long enough that a merely delayed producer still wins the race,
 * short enough that a permanently undriven wait stops lying in under a
 * fifth of a second. */
#define FUTEX_ASSIST_LIMIT 16u
/* #519: assist count at which the one-shot deep stuck scan runs (~2.5 s). */
#define DIAG518_ASSIST 256u

/* ---------------------------------------------------------------------------
 * Build #419: name the producers a stuck waiter is missing.
 *
 * runs/b418 ended exactly like this (debug.log tail):
 *   [futex] TIMEOUT ua=0x134c005604 ... tid=1331 ... (req 4294967295ms, nobody produced)
 *   [futex] TIMEOUT ua=0x134c005604 ... tid=1331 ...
 *   [futex] FAKEWAKE ua=0x250b44ca80 ... tid=1333
 *   [futex] TIMEOUT ua=0x250b44ca80 ... tid=1333 ... (nobody produced)
 * then every channel went silent with frame 1 still inside nativeRender.
 * tid 1331 is Loading.AsyncRead and tid 1333 is Loading.PreloadManager, so the
 * first-scene load is what stops, and both stop on a futex nobody wakes.
 *
 * "nobody produced" only means nobody produced DURING the 160 ms the assists
 * covered, and the WAKE trace is rate-limited (first 100, then every 1024th),
 * so the log cannot say whether a late wake ever arrives. This table records
 * the addresses that escalated to a timeout; any FUTEX_WAKE on one of them is
 * then printed as [fxlate] no matter how far into the run it happens. */
#define FXSTUCK_MAX 8
typedef struct { void *ua; unsigned hits; } FxStuck;
static FxStuck g_fxstuck[FXSTUCK_MAX];

static void fxstuck_note(const void *ua) {
  for (int i = 0; i < FXSTUCK_MAX; i++) {
    void *cur = __atomic_load_n(&g_fxstuck[i].ua, __ATOMIC_ACQUIRE);
    if (cur == ua) {
      __atomic_fetch_add(&g_fxstuck[i].hits, 1u, __ATOMIC_RELAXED);
      return;
    }
    if (!cur) {
      void *expect = NULL;
      if (__atomic_compare_exchange_n(&g_fxstuck[i].ua, &expect, (void *)ua,
                                      0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
      if (expect == ua) return;      /* another thread recorded it first */
    }
  }
}

/* 1 (and bump the hit count) if this address already timed out at least once. */
static int fxstuck_hit(const void *ua) {
  for (int i = 0; i < FXSTUCK_MAX; i++) {
    if (__atomic_load_n(&g_fxstuck[i].ua, __ATOMIC_ACQUIRE) == ua) {
      __atomic_fetch_add(&g_fxstuck[i].hits, 1u, __ATOMIC_RELAXED);
      return 1;
    }
  }
  return 0;
}

/* Build #288: pulse a futex address from a DIFFERENT thread (currently the
 * vsync pacer, vsync_fake.c). This is what a FUTEX_WAKE does minus the
 * caller accounting: bump the slot generation under the slot mutex and wake
 * the slot condvar, so a waiter polling value+generation sees a genuine
 * pulse. Returns 1 if a waiter was attached, 0 otherwise (a pulse with no
 * waiter is simply lost, as on Linux).
 *
 * The slot mutex is taken with a BOUNDED try-lock: this runs on the pacer
 * thread, and parking it -- even briefly -- is what the whole #288 change is
 * about. A missed pulse here costs one frame, never a stalled pacer. */
int futex_pulse_addr(uintptr_t a) {
  futex_slot_t *s = futex_slot_find((volatile int32_t *)a);
  if (!s || s->refcount <= 0) return 0;
  int locked = 0;
  for (int i = 0; i < 200; i++) {
    if (fx_trylock(&s->m)) { locked = 1; break; }
    svcSleepThread(0);
  }
  if (!locked) return 0;
  s->gen++;
  s->fakewake = 0;         /* a real wake: the consecutive-timeout count resets */
  condvarWakeAll(&s->cv);
  fx_unlock(&s->m);
  return 1;
}

// Legacy bucket arrays -- kept ONLY for the slot-table-full fallback below.
/* Build #88: Increased from 256 to 4096 to reduce hash collisions.
 * REA analysis found cross-talk between unrelated futexes due to collisions. */
#define FUTEX_BUCKETS     4096

static Mutex   futex_lock[FUTEX_BUCKETS];   // libnx Mutex/CondVar are u32; 0 == ready
static CondVar futex_cond[FUTEX_BUCKETS];

// Fallback when the slot table is full: the build-#90 bucket wait,
// value-check only, no pulse break. Safe by construction (never returns
// success without *uaddr != val, except the 100 ms fake-wake safety net,
// same as #90).
// (fxown_* are defined just below; forward-declared for the fallback.)
static void fxown_spin(volatile int32_t *uaddr);
static void fxown_wake(volatile int32_t *uaddr);
extern unsigned g_in_render_loop; /* #262: main.c, 1 once the game enters the render loop */
static int nx_addr_readable(uintptr_t addr, size_t len); /* #262: defined below; guards the fxown owner read */
static long futex_wait_bucket_fallback(volatile int32_t *uaddr, int val, const struct timespec *to) {
  const unsigned h = (unsigned)(((uintptr_t)uaddr >> 4) & (FUTEX_BUCKETS - 1));
  long ret = 0;
  debugPrintf("[futex] SLOT-TABLE FULL, bucket fallback ua=%p (should never happen)\n",
              (void *)uaddr);
  mutexLock(&futex_lock[h]);
  if (*uaddr != val) {
    errno = EAGAIN; ret = -1;
  } else if (to) {
    const u64 ns = (u64)to->tv_sec * 1000000000ULL + (u64)to->tv_nsec;
    const u64 CAP = 16000000ULL;
    const u64 MAX_WAIT_NS = 100000000ULL;
    const u64 eff_ns = ns <= MAX_WAIT_NS ? ns : MAX_WAIT_NS;
    const int capped = ns > MAX_WAIT_NS;
    u64 waited = 0;
    int woken = 0;
    while (waited < eff_ns) {
      u64 chunk = eff_ns - waited;
      if (chunk > CAP) chunk = CAP;
      diag_futex_spin((const void *)uaddr); fxown_spin(uaddr);
      condvarWaitTimeout(&futex_cond[h], &futex_lock[h], chunk);
      if (*uaddr != val) { woken = 1; break; }
      waited += chunk;
    }
    if (!woken) {
      if (capped) {
        ret = 0;  // fake wake, same as #90
      } else {
        errno = ETIMEDOUT; ret = -1;
      }
    }
  } else {
    int spins = 0;
    while (*uaddr == val && spins < 6) {
      diag_futex_spin((const void *)uaddr); fxown_spin(uaddr);
      condvarWaitTimeout(&futex_cond[h], &futex_lock[h], 16000000ULL);
      spins++;
    }
    ret = 0;  // fake wake, same as #90
  }
  mutexUnlock(&futex_lock[h]);
  return ret;
}
#define FXOWN_N 64
static uintptr_t fxown_a[FXOWN_N];
static unsigned  fxown_c[FXOWN_N];
static fx_lock_t fxown_lk;   /* #289: CAS lock, was Mutex (same panic class) */
static int fxown_slot(uintptr_t a) {
  int victim = 0; unsigned lo = ~0u;
  for (int i = 0; i < FXOWN_N; i++) {
    if (fxown_a[i] == a) return i;
    if (fxown_c[i] < lo) { lo = fxown_c[i]; victim = i; }
  }
  fxown_a[victim] = a; fxown_c[victim] = 0; return victim;
}
static void fxown_spin(volatile int32_t *uaddr) {
  uintptr_t a = (uintptr_t)uaddr;
  if (a < 0x100000000ULL) return;             /* #518: include 9-digit VA ASLR layouts */
  fx_lock(&fxown_lk);
  int s = fxown_slot(a); unsigned c = ++fxown_c[s];
  fx_unlock(&fxown_lk);
  if (c == 300) {
    /* Unity 6000.5.8f1 mutex_lock (libunity.so+0x58a6dc) stores owner thread ID
     * at [mutex+64]. Dump it to identify who holds the mutex we're stuck on. */
    uint64_t owner = 0;
    /* #262: guard the owner read — a+64 may cross into an unmapped page. */
    if (nx_addr_readable(a + 64, sizeof(owner)))
      __builtin_memcpy(&owner, (const void *)(a + 64), sizeof(owner));
    debugPrintf("[fxown] STUCK ua=%p tid=%d val=%08x owner_tid=%llx (300 waits)\n",
                (void *)uaddr, gettid_fake(), (unsigned)*uaddr,
                (unsigned long long)owner);
  }
  /* #262: bind the vsync counter once the wait is proven stuck. The count
   * now comes from futex_impl entry (one per wait call, ~100ms each after
   * the poll fix below), so 300 calls is ~30s of spinning. The bind is
   * gated on the render loop (no boot-time mis-bind) and on the counter
   * still being unbound; vsync_bind_counter itself is idempotent. The
   * c>=300 form (not c==300) means a counter that passes 300 before the
   * render loop still binds on the next call once the game is there. */
  if (c >= 300 && g_in_render_loop && vsync_get_counter() == NULL) {
    /* Try to bind as vsync counter: if this is the Unity 6 vsync wait,
     * the counter is at mutex + 0x58. The vsync thread will start bumping it. */
    vsync_bind_counter(a);
  }
}
static void fxown_wake(volatile int32_t *uaddr) {
  uintptr_t a = (uintptr_t)uaddr;
  if (a < 0x2400000000ULL) return;
  unsigned c = 0;
  fx_lock(&fxown_lk);
  for (int i = 0; i < FXOWN_N; i++) if (fxown_a[i] == a) { c = fxown_c[i]; fxown_c[i] = 0; break; }
  fx_unlock(&fxown_lk);
  if (c >= 300)
    debugPrintf("[fxown] WAKE ua=%p by tid=%d (was stuck %u re-polls)\n", (void *)uaddr, gettid_fake(), c);
}

/* Build #266: lock-free fake-wake log. If g_log_lock is wedged (theory B
 * from test #265), the [futex] FAKEWAKE debugPrintf blocks forever and the
 * log can never prove the waiter cycled; this record uses raw open/write
 * syscalls only (no stdio FILE*, no malloc, no g_log_lock) so it works
 * from any thread, including game threads with garbage newlib reent
 * (fopen would dereference reent unconditionally; open/write touch it
 * only on failure, via errno). The file is opened once (O_APPEND) and
 * the fd kept; a "[wake266] boot" header separates boots. Open failure
 * is silent (fd stays -1, records skipped). */
static int futex266_wake_fd = -1;
static unsigned futex266_wake_recs = 0;
static void futex266_wake_log(volatile int32_t *uaddr, int32_t val, int infinite) {
  if (futex266_wake_fd < 0) {
    futex266_wake_fd = open("sdmc:/switch/aota/wake.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (futex266_wake_fd < 0) return;
    const char *hdr = "[wake266] boot\n";
    ssize_t hw = write(futex266_wake_fd, hdr, 15);
    (void)hw;
  }
  /* #288: RATE LIMIT. A parked waiter fake-wakes every 10 ms, and every
   * record is an SD-card write: the unbounded version made the logging itself
   * a bottleneck and buried the first, interesting cycles (wake.log from the
   * black-screen boot is thousands of identical lines). Keep the first 128
   * records, then one per 1024 (~2.4 lines/s per waiter). */
  if (futex266_wake_recs >= 128 && (futex266_wake_recs & 1023) != 0) {
    futex266_wake_recs++;
    return;
  }
  futex266_wake_recs++;
  /* Hand-format: "[wake266] FAKEWAKE ua=0x............ val=0x........ timed/infinite"
   * -- no sprintf (newlib reent), just hex digits. Buffer: 24 + 12 + 7 + 8
   * + 1 + 9 = 61 bytes max. */
  char buf[128];
  int n = 0;
  const char *pre = "[wake266] FAKEWAKE ua=0x";
  for (int i = 0; pre[i]; i++) buf[n++] = pre[i];
  uintptr_t a = (uintptr_t)uaddr;
  for (int i = 11; i >= 0; i--) {
    unsigned d = (unsigned)((a >> (i * 4)) & 0xF);
    buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
  }
  const char *mid = " val=0x";
  for (int i = 0; mid[i]; i++) buf[n++] = mid[i];
  uint32_t v = (uint32_t)val;
  for (int i = 7; i >= 0; i--) {
    unsigned d = (unsigned)((v >> (i * 4)) & 0xF);
    buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
  }
  buf[n++] = ' ';
  const char *tag = infinite ? "infinite\n" : "timed\n";
  for (int i = 0; tag[i]; i++) buf[n++] = tag[i];
  /* Single write: best-effort, ignore short/failed writes. */
  ssize_t w = write(futex266_wake_fd, buf, (size_t)n);
  (void)w;
}

/* #433: measure and throttle the futex poll spin.
 *
 * Test #432's crash report (the #432 detector faulted, so Atmosphere dumped
 * every thread) shows the wall is NOT a lost fs reply: 28 of 38 threads sit
 * exactly at `svcSleepThread` inside this poll loop (LR = the instruction
 * after the yield), while the Unity Main Thread is executing libunity
 * (libunity+0xe354c4, record copy under the mutex at +0x50) on top of a deep
 * il2cpp chain whose 64-frame stack signature is BYTE-IDENTICAL in all 9
 * snoop samples (40+ s). Nothing is blocked; the main thread is simply being
 * starved. Each parked waiter spends its whole 10 ms window (#287 cap) in a
 * tight yield loop, and [fx426] showed 26 such waiters with `wakes=0` and
 * `fakewake` > 200: 26 threads burning ~100% CPU on 3 cores, so the one
 * thread that must finish frame 1 gets ~1/9 of a core.
 *
 * So: keep the first polls as fast yields (a real wake must stay
 * microsecond-fast), but once the SAME address has fake-woken 32 times in a
 * row (>= 320 ms with no value change and no pulse) that wait is idle, not
 * latency-critical: sleep 1 ms per poll instead of yielding. `fakewake`
 * resets on every real wake (#288), so the escalation clears itself as soon
 * as anything actually produces. The wall-clock budget of the wait is
 * unchanged, so a missed wake still recovers exactly as before. */
#define FX433_SLOW_AFTER 32u
static volatile unsigned long g_fx433_poll;   /* poll iterations, all waiters */
static volatile unsigned long g_fx433_slow;   /* iterations that slept 1 ms  */
unsigned long fx433_poll_iterations(void) { return g_fx433_poll; }
unsigned long fx433_slow_iterations(void) { return g_fx433_slow; }
static void fx433_poll_delay(unsigned assists, volatile int32_t *uaddr) {
  g_fx433_poll++;
  if (assists < FX433_SLOW_AFTER) { svcSleepThread(0); return; }
  if (g_fx433_slow++ < 8)
    debugPrintf("[fx433] slow poll ua=%p tid=%d stuck=%u fake-wakes -> 1ms sleep\n",
                (void *)uaddr, gettid_fake(), assists);
  svcSleepThread(1000000ULL);
}

/* #508: the #507 stack scan pinned the frame-1 stall to one exact loop:
 * libunity+0x10c47bc (the loading-manager wait called from nativeRender via
 * 0x1108c88) polls a 1 ms futex on manager+0x220 until the manager's worker
 * thread (arg=manager, entry 0x1239610, tid 1758) posts completions; that
 * worker thread is parked forever on manager+0x80 (event wait 0x791c98).
 * The manager is the 0x10c25a8 singleton, 0x378 bytes.  Dump its state and
 * its two request lists (A: +0x328/+0x338, B: +0x348/+0x358) when main first
 * enters the 1 ms wait and again at sample #1024, so the next log says which
 * list/count is stuck and whether a request object is still queued. */
static uintptr_t g_mgr520 = 0;   /* #520: loading-manager object seen by main */
static u64 mgr508_r64(const unsigned char *b, u64 off) {
  u64 v = 0;
  __builtin_memcpy(&v, b + off, 8);
  return v;
}
static void mgr508_dump(uintptr_t mgr, const char *when) {
  if (!nx_addr_readable(mgr, 0x378)) {
    debugPrintf("[mgr508] %s mgr=%p unreadable\n", when, (void *)mgr);
    return;
  }
  unsigned char b[0x378];
  __builtin_memcpy(b, (const void *)mgr, sizeof b);
  static const u32 offs[] = {
    0x80,0x88,0x90,0x98,0xa0,0xc0,0x140,0x1d0,
    0x220,0x260,0x2a0,0x2e0,0x320,0x324,0x328,0x330,
    0x338,0x340,0x348,0x350,0x358,0x360,0x368,0x370,
  };
  debugPrintf("[mgr508] %s mgr=%p tid=%d\n", when, (void *)mgr, gettid_fake());
  for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i += 4) {
    debugPrintf("[mgr508] %s +%03x=%llx +%03x=%llx +%03x=%llx +%03x=%llx\n",
                when,
                offs[i], (unsigned long long)mgr508_r64(b, offs[i]),
                offs[i+1], (unsigned long long)mgr508_r64(b, offs[i+1]),
                offs[i+2], (unsigned long long)mgr508_r64(b, offs[i+2]),
                offs[i+3], (unsigned long long)mgr508_r64(b, offs[i+3]));
  }
  for (int li = 0; li < 2; li++) {
    const u64 op = li ? 0x348 : 0x328;
    const u64 oc = li ? 0x358 : 0x338;
    u64 lptr = mgr508_r64(b, op), lcnt = mgr508_r64(b, oc);
    debugPrintf("[mgr508] %s list%s ptr=%llx cnt=%llu\n", when, li ? "B" : "A",
                (unsigned long long)lptr, (unsigned long long)lcnt);
    if (!lptr || !lcnt) continue;
    u64 lim = lcnt > 4 ? 4 : lcnt;
    if (!nx_addr_readable((uintptr_t)lptr, (size_t)(lim * 8))) {
      debugPrintf("[mgr508] %s list%s array unreadable\n", when, li ? "B" : "A");
      continue;
    }
    for (u64 k = 0; k < lim; k++) {
      u64 item = 0;
      __builtin_memcpy(&item, (const void *)(uintptr_t)(lptr + 8 * k), 8);
      if (!item || !nx_addr_readable((uintptr_t)item, 0x68)) {
        debugPrintf("[mgr508] %s item%s[%llu]=%llx (unreadable)\n", when,
                    li ? "B" : "A", (unsigned long long)k, (unsigned long long)item);
        continue;
      }
      unsigned char ib[0x68];
      __builtin_memcpy(ib, (const void *)(uintptr_t)item, sizeof ib);
      debugPrintf("[mgr508] %s item%s[%llu]=%llx vt=%llx f08=%llx f30=%llx f40=%llx f48=%llx f50=%llx f58=%llx f60=%llx\n",
                  when, li ? "B" : "A", (unsigned long long)k, (unsigned long long)item,
                  (unsigned long long)mgr508_r64(ib, 0x00),
                  (unsigned long long)mgr508_r64(ib, 0x08),
                  (unsigned long long)mgr508_r64(ib, 0x30),
                  (unsigned long long)mgr508_r64(ib, 0x40),
                  (unsigned long long)mgr508_r64(ib, 0x48),
                  (unsigned long long)mgr508_r64(ib, 0x50),
                  (unsigned long long)mgr508_r64(ib, 0x58),
                  (unsigned long long)mgr508_r64(ib, 0x60));
    }
  }
}

void nx_mgr520_dump(const char *when) {
  if (g_mgr520) mgr508_dump(g_mgr520, when);
}

static long futex_impl(volatile int32_t *uaddr, int op, int val, const struct timespec *to) {
  const int cmd = op & FUTEX_CMD_MASK;
  if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
    /* #262: count this wait for the vsync bind (fxown_spin). Called here,
     * before slot acquire: no slot mutex is held yet, so the #96
     * lock-order hazard does not apply. One count per wait call. */
    fxown_spin(uaddr);
    /* #263: bind the vsync counter on the FIRST futex wait in the render
     * loop. Test #262: the Sphaira futex addresses (0x3421a720,
     * 0x3421a8f0) are below fxown_spin's 0x2400000000 filter, so the
     * 300-call bind can never fire there -- and the waiters never complete
     * a poll cycle anyway, so no count accumulates. The render-loop gate
     * replaces the address filter: by the render loop, a futex wait is
     * the frame pacer, not the job system. One-shot via the NULL check;
     * vsync_bind_counter is idempotent. */
    /* #308: main-thread gate (see port_is_main_thread) plus one bounded
     * evidence line per distinct attempt: address, value, timeout, caller and
     * the four u64 words at the address, so the next log shows whether this is
     * really Unity's {mutex, counter at +0x58} pair or another object. */
    if (g_in_render_loop && port_is_main_thread()) {
      static unsigned mlw_n = 0;
      static uintptr_t mlw_page = 0;
      if ((uintptr_t)uaddr != mlw_page) {
        mlw_page = (uintptr_t)uaddr;
        /* #507: name the mapping that holds the waited word (test #506 sat in
         * a 1 ms timeout loop on one address for 116 s; the mapping tells us
         * whether it is engine data, a stack or a file mapping). */
        MemoryInfo mi; u32 pi;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)uaddr)))
          debugPrintf("[map507] main wait ua=%p in base=%p size=0x%llx perm=%x type=%x tid=%d\n",
                      (void *)uaddr, (void *)mi.addr, (unsigned long long)mi.size,
                      (unsigned)mi.perm, (unsigned)mi.type, gettid_fake());
        else
          debugPrintf("[map507] main wait ua=%p query FAILED tid=%d\n",
                      (void *)uaddr, gettid_fake());
      }
      /* #508: main waits at manager+0x220 with a 1 ms timeout while the
       * loading manager has pending work; dump the manager object once on the
       * first such wait and once at sample #1024. */
      /* #509: the old mlw_n==0 test missed the first 1 ms wait when an
       * earlier main-thread wait had a different value/timeout. Use a flag. */
      static int mgr509_first = 0;
      if (val == 0 && to && to->tv_sec == 0 && to->tv_nsec == 1000000L &&
          (!mgr509_first || mlw_n == 1024)) {
        g_mgr520 = (uintptr_t)uaddr - 0x220;
        mgr508_dump(g_mgr520, mlw_n >= 1024 ? "sample1024" : "first1ms");
        mgr509_first = 1;
      }
      /* #520: the main thread spends all of frame 1 in this 1 ms wait loop
       * (115712 waits in #519) while PreloadManager waits forever on
       * manager+0x80. Scan the main thread's own stack once per address after
       * 300 waits, so the log names the engine function that polls here. */
      if (mlw_n >= 300) {
        static uintptr_t mainscan_ua = 0;
        if ((uintptr_t)uaddr != mainscan_ua) {
          mainscan_ua = (uintptr_t)uaddr;
          diag518_stuck((const void *)uaddr, val);
        }
      }
      if (mlw_n < 4 || (mlw_n & 1023) == 0) {
        u64 w[4] = { 0, 0, 0, 0 };
        if (nx_addr_readable((uintptr_t)uaddr, sizeof(w)))
          __builtin_memcpy(w, (const void *)uaddr, sizeof(w));
        u64 tn = 0;
        if (to) tn = (u64)to->tv_sec * 1000000000ULL + (u64)to->tv_nsec;
        debugPrintf("[vsync308] main render-loop wait #%u ua=%p val=%d timeout=%llums "
                    "caller=%p bound=%d words=%llx,%llx,%llx,%llx\n",
                    mlw_n, (void *)uaddr, val,
                    (unsigned long long)(tn / 1000000ULL),
                    __builtin_return_address(0), vsync_get_counter() != NULL,
                    (unsigned long long)w[0], (unsigned long long)w[1],
                    (unsigned long long)w[2], (unsigned long long)w[3]);
      }
      mlw_n++;
      if (vsync_get_counter() == NULL)
        vsync_bind_counter((uintptr_t)uaddr);
    }
    /* diagnostic: log each distinct waited-on address once (who waits for what) */
    {
      static uintptr_t seen_ua[128]; static int seen_n = 0;
      static fx_lock_t seen_lk;  /* #289: CAS lock, was Mutex */
      int seen = 0;
      fx_lock(&seen_lk);
      for (int i = 0; i < seen_n; i++) if (seen_ua[i] == (uintptr_t)uaddr) { seen = 1; break; }
      if (!seen && seen_n < 128) { seen_ua[seen_n++] = (uintptr_t)uaddr; }
      fx_unlock(&seen_lk);
      if (!seen) {
        u64 tns = 0;
        if (to) tns = (u64)to->tv_sec * 1000000000ULL + (u64)to->tv_nsec;
        /* Build #87: log caller address so we can identify which Unity
         * function is waiting on the futex (for REA analysis). */
        void *caller = __builtin_return_address(0);
        debugPrintf("[futex] WAIT ua=%p val=%d timeout=%llums tid=%d caller=%p\n",
                    (void *)uaddr, val, (unsigned long long)(tns / 1000000ULL),
                    gettid_fake(), caller);
      }
    }

    /* Build #91: per-address wait slot. The waiter holds the slot mutex from
     * the value check through the atomic sleep, and the waker must take the
     * same mutex to bump the generation and signal -- so a wake can neither
     * be lost nor delivered to the wrong address (the #89 freeze). */
    futex_slot_t *s = futex_slot_acquire(uaddr);
    if (!s) {
      /* #264: table lock contended (or table full) -- bucket fallback. */
      static int futex264_logged_fallback = 0;
      if (!futex264_logged_fallback) {
        futex264_logged_fallback = 1;
        debugPrintf("[futex264] table lock contended, bucket fallback ua=%p tid=%d\n",
                    (void *)uaddr, gettid_fake());
      }
      return futex_wait_bucket_fallback(uaddr, val, to);
    }

    /* Build #95: diagnostic slot logging. Build #94 showed a deterministic
     * lost-wake: main thread WAITs (infinite) on an address, 4x FUTEX_WAKE
     * to that exact address are all lost, and the waiter never even gets a
     * FAKEWAKE (never completes 6x16ms spins). Log which slot the waiter
     * attaches to and what the waker finds, to distinguish slot-mismatch
     * from waiter-stuck-before-condvar.
     * Build #106: track value changes at waited addresses. Log the current
     * *uaddr value on each WAIT (deduplicated) to see if threads wait for
     * a value change that never happens. */
    {
      int slot_idx = (int)(s - futex_slots);
      /* #430: remember what this waiter asked for, so [fx426] can compare it
       * with the word's current value. Plain stores: the slot is held here. */
      s->wait_val = val;
      s->wait_tid = gettid_fake();
      static const volatile int *last_logged_ua = NULL;
      static int last_logged_val = 0;
      /* #320: this trace was written for the black-screen deadlock hunt and
       * it is now pure cost -- test #319 filled 1.9 MB of debug.log with it
       * (18,918 lines, ~90% of the file) while the title screen ran at ~1 FPS.
       * Keep the evidence, lose the volume: the first 300 events, then every
       * 512th, so a new deadlock still shows up as a trend in the log. */
      static unsigned swait;
      const int cur_val = *uaddr;
      /* #321: test #320 crashed with frame=0 during Unity's built-in resource
       * load, before the audio sink was ever opened -- and every run that
       * booted (b317/b318/b319) produced this trace at full volume during
       * boot. Keep #320's volume cut only once the render loop is running;
       * the boot phase prints exactly as it did in the runs that worked, so
       * this build tests one variable: whether the boot-time trace volume
       * (and the timing it imposes) is what changed. */
      const int show = !g_in_render_loop ||
                       (swait < 300) || ((swait & 511) == 0);
      if (show && (uaddr != last_logged_ua || cur_val != last_logged_val)) {
        debugPrintf("[futex] SLOT-WAIT ua=%p slot=%d gen=%llu refcount=%d tid=%d caller=%p val=%d\n",
                    (void *)uaddr, slot_idx, (unsigned long long)s->gen,
                    s->refcount, gettid_fake(), __builtin_return_address(0), cur_val);
        last_logged_ua = uaddr;
        last_logged_val = cur_val;
      }
      swait++;
    }

    long ret = 0;
    fx_lock(&s->m);
    const u64 gen0 = s->gen;
    if (*uaddr != val) {
      errno = EAGAIN; ret = -1;
    } else if (to) {
      /* Timed wait, chunked so a missed wake still recovers, but honoring the
       * real deadline. Build #91 adds the pulse break: if OUR address was
       * woken (generation changed) we return 0 immediately even though
       * *uaddr == val -- correct Linux futex semantics for Unity's pulse
       * pattern. Safe now because the slot is keyed by exact address. */
      const u64 ns = (u64)to->tv_sec * 1000000000ULL + (u64)to->tv_nsec;
      /* Build #86: cap over-long waits (e.g. Unity's 49-day 0xFFFFFFFF ms
       * "infinite" timeout) at 100 ms, then fake-wake.
       * Build #287: cap is 10 ms. Test #286 proved the game is
       * synchronization-bound (FR main 84% in ArbitrateLock, SP main 98%
       * in WaitSync) while futex waiters cycle on this fake-wake cap --
       * the cap, not the poll (the poll is a yield spin with microsecond
       * latency), sets how fast a missed wake recovers. If FPS jumps,
       * the cap is on the critical path; if not, it is exonerated.
       * Wake-log volume grows ~10x; acceptable for one diagnostic run. */
      const u64 MAX_WAIT_NS = 10000000ULL;
      const u64 eff_ns = ns <= MAX_WAIT_NS ? ns : MAX_WAIT_NS;
      const int capped = ns > MAX_WAIT_NS;
      /* Build #262: POLL instead of condvarWaitTimeout. Test #261 proved the
       * game parks inside the first futex wait call (FAKEWAKE=0 after 10 min
       * despite the 100ms cap) — the exact #95 signature that #96's
       * single-wait redesign did not fix for this timed path (it still
       * chunked condvarWaitTimeout). Each 1ms step unlocks the slot mutex
       * (so a waker can bump the generation), sleeps, re-locks, and
       * re-checks the value and the generation. A generation change is the
       * pulse wake (#97 semantics: the waker always bumps gen under s->m
       * before signaling, so no wake is lost by polling). Wake latency is
       * at most one 1ms step. The FAKEWAKE/ETIMEDOUT logic below is
       * unchanged. */
      int done = 0;
      /* Build #266: YIELD instead of sleep. Test #265 proved the waiter
       * enters this loop (pre-poll fired) and never completes it
       * (FAKEWAKE=0 after 10 min despite the 100ms cap) -- the 1ms
       * svcSleepThread never returns, the same sleep-trap that stops the
       * snoop (5s), the watchdog (1s) and the sweeper, while #229's yield
       * loop ran thousands of iterations. Each step now yields
       * (svcSleepThread(0)) instead of sleeping, and the wait is bounded
       * by wall-clock ticks, NOT by counting steps: a yield takes
       * microseconds, so step-counting would fake-wake ~100x too fast and
       * flood the log. The unlock/lock per iteration is unchanged (one
       * variable: sleep -> yield). */
      const u64 t0 = armGetSystemTick();
      /* #263: one-shot pre-poll marker. Test #262 proved the waiters are
       * stuck inside their FIRST futex wait, past SLOT-WAIT, before
       * completing one poll cycle (FAKEWAKE=0). This line fires only after
       * mutexLock(&s->m) returned: present = the thread reached the poll
       * (suspects: svcSleepThread or descheduling); absent = stuck in the
       * slot mutex lock. */
      { static int futex263_logged_timed = 0;
        if (!futex263_logged_timed) {
          futex263_logged_timed = 1;
          debugPrintf("[futex263] pre-poll timed ua=%p tid=%d\n", (void *)uaddr, gettid_fake());
        } }
      while (!done && armTicksToNs(armGetSystemTick() - t0) < eff_ns) {
        fx_unlock(&s->m);
        /* #433: yield while this wait is fresh, sleep 1 ms once it is proven
         * idle (see fx433_poll_delay). Same 10 ms budget, same recovery. */
        fx433_poll_delay(s->fakewake, uaddr);
        fx_lock(&s->m);
        if (*uaddr != val) {
          done = 1;  /* standard wake: value changed */
          s->fakewake = 0;  /* #288: forward progress, not a timeout */
        } else if (s->gen != gen0) {
          /* Build #97 pulse: woken without a value change. */
          done = 1;
          s->fakewake = 0;  /* #288: genuine pulse -> real wake, count resets */
          /* Build #92: log 4-frame backtrace to identify the real Unity waiter.
           * __builtin_return_address(0) alone gives a stack artifact (0x127a57c);
           * we need the deeper call chain.
           * #288: rate-limited -- once the vsync pacer drives this wait the
           * pulse fires every frame, and an SD-card write per frame per
           * waiter is not affordable. */
          static unsigned pulse_log = 0;
          if (pulse_log < 32 || (pulse_log & 511) == 0) {
            void *c0 = __builtin_return_address(0);
            void *c1 = __builtin_return_address(1);
            void *c2 = __builtin_return_address(2);
            void *c3 = __builtin_return_address(3);
            debugPrintf("[futex] PULSE ua=%p val=%d tid=%d callers=%p,%p,%p,%p\n",
                        (void *)uaddr, val, gettid_fake(), c0, c1, c2, c3);
          }
          pulse_log++;
        }
        /* else: no wake yet -- re-poll */
      }
      if (!done) {
        if (capped) {
          /* Build #288: DISTINGUISH a real wake from a timeout. The first
           * FUTEX_ASSIST_LIMIT fake-wakes keep the pre-#288 behaviour
           * (return 0, "woken") because a caller that ignores futex return
           * codes must not be parked by a single lost pulse. After that the
           * wait has provably timed out this many times in a row on the same
           * address -- no value change, no pulse -- so report the timeout the
           * way Linux would (errno=ETIMEDOUT). Callers that re-check their
           * predicate lose nothing; callers with a timeout path finally get
           * control instead of silently re-waiting forever. */
          void *caller = __builtin_return_address(0);
          const unsigned assists = ++s->fakewake;
          /* config.h: 0 restores the pre-#288 always-succeed fake wake. */
          const unsigned assists_limit =
              OS_FUTEX_TIMEOUT_ESCALATE ? FUTEX_ASSIST_LIMIT : 0xFFFFFFFFu;
          /* #266: lock-free wake record BEFORE the debugPrintf. If
           * g_log_lock is wedged (theory B), the FAKEWAKE print below
           * blocks forever and the log can never prove the waiter cycled;
           * wake.log records it regardless. */
          futex266_wake_log(uaddr, val, 0);
          /* #291: rate-limited like PULSE. A parked waiter fake-wakes every
           * 10 ms; an unthrottled line per wake buried the boot tail of the
           * #289 log (165 KB of FAKEWAKE/SLOT-WAIT, the interesting last lines
           * pushed off the end). First 32 keeps the address/caller that has no
           * producer, then one per 256 (~25 lines/s across all waiters), and
           * the lock-free wake.log channel still records every one. */
          static unsigned fakewake_log = 0;
          if (assists <= assists_limit) {
            if (fakewake_log < 32 || (fakewake_log & 255) == 0)
              debugPrintf("[futex] FAKEWAKE ua=%p val=%d after ~10ms tid=%d caller=%p "
                          "(req %llums, assist %u/%u)\n",
                          (void *)uaddr, val, gettid_fake(), caller,
                          (unsigned long long)(ns / 1000000ULL),
                          assists, FUTEX_ASSIST_LIMIT);
            fakewake_log++;
            ret = 0;
          } else {
            /* #288: rate-limited like the other hot lines -- one line at the
             * transition (which names the address and caller that has no
             * producer) and then one per 1024 to keep the SD card quiet. */
            static unsigned timeout_log = 0;
            if (assists == FUTEX_ASSIST_LIMIT + 1 || (timeout_log & 1023) == 0)
              debugPrintf("[futex] TIMEOUT ua=%p val=%d after %u fake-wakes tid=%d caller=%p "
                          "(req %llums, nobody produced)\n",
                          (void *)uaddr, val, assists, gettid_fake(), caller,
                          (unsigned long long)(ns / 1000000ULL));
            timeout_log++;
            /* #419: remember the address so a late producer is named. */
            if (assists == FUTEX_ASSIST_LIMIT + 1) {
              fxstuck_note((const void *)uaddr);
              debugPrintf("[fxstuck] ua=%p val=%d tid=%d cycle=%llums callers=%p,%p,%p,%p\n",
                          (void *)uaddr, val, gettid_fake(),
                          (unsigned long long)(ns / 1000000ULL),
                          __builtin_return_address(0), __builtin_return_address(1),
                          __builtin_return_address(2), __builtin_return_address(3));
            }
            /* #519: #518 fired the deep scan at assist 17, which is only
             * 160 ms into a normal startup wait (GC helper during metadata
             * load) and crashed the waiter instead of helping. Wait until
             * the wait is proven long-stuck (~2.5 s) before scanning. */
            if (assists == DIAG518_ASSIST) {
              fxstuck_note((const void *)uaddr);
              debugPrintf("[fxstuck] ua=%p val=%d tid=%d long assist=%u callers=%p,%p,%p,%p\n",
                          (void *)uaddr, val, gettid_fake(), assists,
                          __builtin_return_address(0), __builtin_return_address(1),
                          __builtin_return_address(2), __builtin_return_address(3));
              diag518_stuck((const void *)uaddr, val);
            }
            errno = ETIMEDOUT; ret = -1;
          }
        } else {
          errno = ETIMEDOUT; ret = -1;
        }
      }
    } else {
      /* Infinite wait: 10ms pulse-aware poll (#287, was 100ms), then the fake-wake safety net.
       * Build #96 replaced the 6x16ms chunked loop with a single 100ms
       * condvar wait, believing the chunked re-entry was the trap — but
       * test #261 proved the park persists (FAKEWAKE=0 after 10 min), so
       * the trap is the condvar wait itself, not re-entry. Build #262
       * polls like the timed path: 1ms steps, unlock/sleep/relock, value
       * + generation re-checks. The gen comparison is the pulse wake
       * (#97 semantics); the PULSE log keeps its backtrace. */
      int done = 0;
      /* Build #266: yield instead of sleep, same as the timed path
       * (test #265: the 1ms sleep never returns; bound by wall-clock
       * ticks, not step counts). */
      const u64 t0i = armGetSystemTick();
      /* #263: one-shot pre-poll marker, infinite path (same reading as the
       * timed path: present = past mutexLock, absent = stuck in the lock). */
      { static int futex263_logged_inf = 0;
        if (!futex263_logged_inf) {
          futex263_logged_inf = 1;
          debugPrintf("[futex263] pre-poll infinite ua=%p tid=%d\n", (void *)uaddr, gettid_fake());
        } }
      while (!done && armTicksToNs(armGetSystemTick() - t0i) < 10000000ULL) {  /* #287: 100ms -> 10ms, same experiment as the timed path */
        fx_unlock(&s->m);
        /* #433: same throttle as the timed path (see fx433_poll_delay). */
        fx433_poll_delay(s->fakewake, uaddr);
        fx_lock(&s->m);
        if (*uaddr != val) {
          done = 1;
          s->fakewake = 0;  /* #288: forward progress, not a timeout */
        } else if (s->gen != gen0) {
          done = 1;
          s->fakewake = 0;  /* #288: genuine pulse -> real wake, count resets */
          /* Build #92: 4-frame backtrace for real waiter identification.
           * #288: rate-limited (see the timed path). */
          static unsigned pulse_log_i = 0;
          if (pulse_log_i < 32 || (pulse_log_i & 511) == 0) {
            void *c0 = __builtin_return_address(0);
            void *c1 = __builtin_return_address(1);
            void *c2 = __builtin_return_address(2);
            void *c3 = __builtin_return_address(3);
            debugPrintf("[futex] PULSE ua=%p val=%d tid=%d callers=%p,%p,%p,%p (infinite wait)\n",
                        (void *)uaddr, val, gettid_fake(), c0, c1, c2, c3);
          }
          pulse_log_i++;
        }
      }
      if (!done) {
        void *caller = __builtin_return_address(0);
        const unsigned assists = ++s->fakewake;
        /* config.h: 0 restores the pre-#288 always-succeed fake wake. */
        const unsigned assists_limit =
            OS_FUTEX_TIMEOUT_ESCALATE ? FUTEX_ASSIST_LIMIT : 0xFFFFFFFFu;
        /* #266: lock-free wake record BEFORE the debugPrintf (see the
         * timed path: if g_log_lock is wedged, this is the only record
         * that the waiter cycled). */
        futex266_wake_log(uaddr, val, 1);
        /* #291: rate-limited, same as the timed path above. */
        static unsigned fakewake_log_i = 0;
        if (assists <= assists_limit) {
          if (fakewake_log_i < 32 || (fakewake_log_i & 255) == 0)
            debugPrintf("[futex] FAKEWAKE ua=%p val=%d after ~10ms tid=%d caller=%p "
                        "(was infinite wait, assist %u/%u)\n",
                        (void *)uaddr, val, gettid_fake(), caller,
                        assists, FUTEX_ASSIST_LIMIT);
          fakewake_log_i++;
          ret = 0;  /* fake wake: one lost pulse must not park a caller forever */
        } else {
          /* #288: an infinite Linux wait is ended ONLY by a producer. This
           * many consecutive 10 ms windows with no value change and no wake
           * means nothing here will ever produce for this address -- the
           * black-screen livelock in wake.log (same address FAKEWAKE'd every
           * ~10 ms, forever). Surface a real timeout instead of spinning
           * silently: the caller's own timeout path gets control, and the
           * line names the address and caller that has no producer. */
          static unsigned timeout_log_i = 0;
          if (assists == FUTEX_ASSIST_LIMIT + 1 || (timeout_log_i & 1023) == 0)
            debugPrintf("[futex] TIMEOUT ua=%p val=%d after %u fake-wakes tid=%d caller=%p "
                        "(infinite wait, no producer)\n",
                        (void *)uaddr, val, assists, gettid_fake(), caller);
          timeout_log_i++;
          /* #419: remember the address so a late producer is named. */
          if (assists == FUTEX_ASSIST_LIMIT + 1) {
            fxstuck_note((const void *)uaddr);
            debugPrintf("[fxstuck] ua=%p val=%d tid=%d cycle=inf callers=%p,%p,%p,%p\n",
                        (void *)uaddr, val, gettid_fake(),
                        __builtin_return_address(0), __builtin_return_address(1),
                        __builtin_return_address(2), __builtin_return_address(3));
          }
          /* #519: scan only a wait that is proven long-stuck (see timed path). */
          if (assists == DIAG518_ASSIST) {
            fxstuck_note((const void *)uaddr);
            debugPrintf("[fxstuck] ua=%p val=%d tid=%d long assist=%u callers=%p,%p,%p,%p\n",
                        (void *)uaddr, val, gettid_fake(), assists,
                        __builtin_return_address(0), __builtin_return_address(1),
                        __builtin_return_address(2), __builtin_return_address(3));
            diag518_stuck((const void *)uaddr, val);
          }
          errno = ETIMEDOUT; ret = -1;
        }
      }
    }
    fx_unlock(&s->m);
    futex_slot_release(s);
    return ret;
  }
  if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
    /* Build #112: enhanced wake logging to diagnose worker starvation.
     * #111 proved main waits on a semaphore never posted; workers idle in
     * futex waits. Log ALL wakes (not just first 60) with caller to see if
     * Unity ever tries to wake workers. */
    {
      static int wake_logged = 0;
      wake_logged++;
      /* #320: same volume problem as SLOT-WAIT (this one had no cap at all and
       * printed for every wake to an address with waiters -- 3,000+ lines in
       * test #319). First 100, then every 1024th. */
      futex_slot_t *chk = futex_slot_find(uaddr);
      if (!g_in_render_loop || wake_logged <= 100 || (wake_logged & 1023) == 0) {
        debugPrintf("[futex] WAKE#%d ua=%p n=%d tid=%d caller=%p %s\n",
                    wake_logged, (void *)uaddr, val, gettid_fake(),
                    __builtin_return_address(0),
                    (chk && chk->refcount > 0) ? "[HAS-WAITERS]" : "[no-waiters]");
      }
    }
    /* #419: an address that already timed out at least once is the one the
     * black screen is waiting on -- print every wake for it, bypassing the
     * rate limit above. */
    if (fxstuck_hit((const void *)uaddr))
      debugPrintf("[fxlate] wake ua=%p n=%d tid=%d caller=%p (address had timed out)\n",
                  (void *)uaddr, val, gettid_fake(), __builtin_return_address(0));
    fxown_wake(uaddr);
    /* Build #91: signal ONLY the slot of this exact address, bumping its
     * generation under the slot mutex so no waiter can miss it or mistake
     * another address's wake for its own.
     * Build #95: diagnostic - log what the waker finds. */
    futex_slot_t *s = futex_slot_find(uaddr);
    if (s) {
      int slot_idx = (int)(s - futex_slots);
      fx_lock(&s->m);
      u64 gen_before = s->gen;
      s->gen++;
      s->wakes++;       /* #430: a wake really reached this address */
      s->fakewake = 0;  /* #288: a real wake clears the consecutive-timeout count */
      condvarWakeAll(&s->cv);
      fx_unlock(&s->m);
      /* #320: gate this too -- it printed on every single wake in test #319
       * (3,000+ lines, all for one address). First 200, then every 512th. */
      static unsigned swake;
      if (!g_in_render_loop || swake < 200 || (swake & 511) == 0)
        debugPrintf("[futex] SLOT-WAKE ua=%p slot=%d gen %llu->%llu refcount=%d tid=%d\n",
                    (void *)uaddr, slot_idx,
                    (unsigned long long)gen_before, (unsigned long long)s->gen,
                    s->refcount, gettid_fake());
      swake++;
    } else {
      debugPrintf("[futex] SLOT-WAKE-MISS ua=%p (no slot bound) tid=%d\n",
                  (void *)uaddr, gettid_fake());
    }
    /* else: nobody waiting on this address -- pulse lost, same as Linux. */
    return val > 0 ? val : 0; // approximate count woken
  }
  errno = ENOSYS;
  return -1;
}
/* newlib has no <sys/uio.h>; the kernel iovec layout is just {ptr, len}. */
struct nx_iovec { void *iov_base; size_t iov_len; };

/* Validate that [addr, addr+len) is mapped and readable via svcQueryMemory, so a
 * self process_vm_readv can copy safely instead of risking a fault. */
static int nx_addr_readable(uintptr_t addr, size_t len) {
  uintptr_t a = addr, end = addr + len;
  while (a < end) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) return 0;
    if (mi.type == 0) return 0;                 /* MemType_Unmapped */
    if ((mi.perm & Perm_R) == 0) return 0;      /* not readable */
    uintptr_t be = (uintptr_t)mi.addr + mi.size;
    if (be <= a) return 0;
    a = be;
  }
  return 1;
}

/* Shared engine for process_vm_readv/writev, used by BOTH the syscall()
 * route below and the direct libc-symbol fakes (build #123). Self memory
 * copy used as a fault-safe read/write probe: validate each source range
 * with svcQueryMemory, then copy the readable parts. */
static ssize_t nx_process_vm_xfer(int writing, const struct nx_iovec *liov,
                                  unsigned long lcnt,
                                  const struct nx_iovec *riov,
                                  unsigned long rcnt, const char *tag,
                                  void *caller) {
  static int dbg_sys = 0, dbg_dir = 0;
  int *dbg = (tag[0] == 'v') ? &dbg_dir : &dbg_sys;
  if (*dbg < 5) {
    (*dbg)++;
    debugPrintf("[%s] %s lcnt=%lu rcnt=%lu remote0=%p rlen0=%zu caller=%p\n",
                tag, writing ? "vm_writev" : "vm_readv", lcnt, rcnt,
                rcnt ? riov[0].iov_base : NULL, rcnt ? riov[0].iov_len : 0,
                caller);
  }
  ssize_t total = 0;
  unsigned long li = 0, ri = 0; size_t lo = 0, ro = 0;
  while (li < lcnt && ri < rcnt) {
    char *lp = (char *)liov[li].iov_base + lo;
    char *rp = (char *)riov[ri].iov_base + ro;
    size_t lrem = liov[li].iov_len - lo, rrem = riov[ri].iov_len - ro;
    size_t n = lrem < rrem ? lrem : rrem;
    char *probe = writing ? lp : rp;   /* the side being read-from must be readable */
    if (!nx_addr_readable((uintptr_t)probe, n)) {
      if (total == 0) { errno = EFAULT; return -1; }
      return total;
    }
    if (writing) memcpy(rp, lp, n); else memcpy(lp, rp, n);
    total += (ssize_t)n; lo += n; ro += n;
    if (lo == liov[li].iov_len) { li++; lo = 0; }
    if (ro == riov[ri].iov_len) { ri++; ro = 0; }
  }
  return total;
}

long syscall_fake(long number, ...) {
  { /* #358: is this route used at all? libunity imports syscall() and its
     * big.LITTLE probe (libunity+0x110755c..0x11075b4) asks for 123/122, but
     * no run has ever logged a syscall() line from us, so trace the entry. */
    static int n = 0;
    if (n < 24) { n++; debugPrintf("[sys358] #%d number=%ld\n", n, number); }
  }
  switch (number) {
    case ARM64_SYS_GETTID: return gettid_fake();
    case ARM64_SYS_SCHED_GETAFFINITY: {
      /* #358: the engine's CPU probe calls syscall(__NR_sched_getaffinity,
       * tid, 128, cpu_set_t*). Unhandled it fell through to ENOSYS below, which
       * the engine treats as "probe failed" and turns into mask -1; answering it
       * with the same 0x7 that sched_getaffinity_fake() publishes keeps the
       * detection successful and deterministic instead. */
      va_list va; va_start(va, number);
      const long pid  = va_arg(va, long);
      const size_t sz = va_arg(va, size_t);
      void *mask      = va_arg(va, void *);
      va_end(va);
      return sched_getaffinity_fake((int)pid, sz, mask);
    }
    case ARM64_SYS_FUTEX: {
      va_list va; va_start(va, number);
      volatile int32_t *uaddr = va_arg(va, volatile int32_t *);
      const int op  = va_arg(va, int);
      const int val = va_arg(va, int);
      const struct timespec *to = va_arg(va, const struct timespec *);
      va_end(va);
      return futex_impl(uaddr, op, val, to);
    }
    case ARM64_SYS_SCHED_SETAFFINITY:
      return 0; // affinity hints are advisory; pretend success
    case ARM64_SYS_PROCESS_VM_READV:
    case ARM64_SYS_PROCESS_VM_WRITEV: {
      /* Stubbing this to ENOSYS made the caller spin once per frame (a
       * process_vm_readv flood), wedging the boot path. */
      va_list va; va_start(va, number);
      long pid                   = va_arg(va, long); (void)pid;
      const struct nx_iovec *liov   = va_arg(va, const struct nx_iovec *);
      unsigned long lcnt         = va_arg(va, unsigned long);
      const struct nx_iovec *riov   = va_arg(va, const struct nx_iovec *);
      unsigned long rcnt         = va_arg(va, unsigned long);
      va_end(va);
      char tag[16];
      snprintf(tag, sizeof tag, "sys%ld", number);
      return nx_process_vm_xfer(number == ARM64_SYS_PROCESS_VM_WRITEV,
                                liov, lcnt, riov, rcnt, tag,
                                __builtin_return_address(0));
    }
  }
  debugPrintf("libc: syscall(%ld) -> ENOSYS\n", number);
  errno = ENOSYS;
  return -1;
}

/* Build #123: libunity also imports process_vm_readv as a DIRECT libc
 * symbol. In build #122 that import was unresolved, so the loader poisoned
 * its GOT slot with the slot's own offset (0x16eaf38) and the first call --
 * from libunity+0x1253e04, right after frame 0 -- jumped to the poison and
 * died (instruction abort, pc == 0x16eaf38). These fakes give the loader a
 * real target with the same validated self-copy semantics as the syscall
 * route. pid is the caller's own getpid() (our getpid_fake), i.e. self. */
long process_vm_readv_fake(int pid, const void *liov, unsigned long lcnt,
                           const void *riov, unsigned long rcnt,
                           unsigned long flags) {
  (void)pid; (void)flags;
  return nx_process_vm_xfer(0, (const struct nx_iovec *)liov, lcnt,
                            (const struct nx_iovec *)riov, rcnt,
                            "vm123", __builtin_return_address(0));
}
long process_vm_writev_fake(int pid, const void *liov, unsigned long lcnt,
                            const void *riov, unsigned long rcnt,
                            unsigned long flags) {
  (void)pid; (void)flags;
  return nx_process_vm_xfer(1, (const struct nx_iovec *)liov, lcnt,
                            (const struct nx_iovec *)riov, rcnt,
                            "vm123", __builtin_return_address(0));
}

/* GNU strerror_r (returns the message pointer), unlike the XSI variant
 * already registered as strerror_r_fake. Unresolved in BOTH libunity and
 * libil2cpp in the #122 log -- same poison trap, disarmed. */
char *gnu_strerror_r_fake(int errnum, char *buf, size_t buflen) {
  const char *s = strerror(errnum);
  if (!buf || buflen == 0) return (char *)s;
  strncpy(buf, s, buflen - 1);
  buf[buflen - 1] = 0;
  return buf;
}

/* Bionic's 64-bit stdio entry points; newlib's off_t is already 64-bit
 * here, so these forward to ftello/fseeko (the same functions the table
 * already registers under their plain names). */
long long ftello64_fake(void *f) { return (long long)ftello((FILE *)f); }
int fseeko64_fake(void *f, long long off, int whence) {
  return fseeko((FILE *)f, (off_t)off, whence);
}

void sincosf_fake(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }
int sched_get_priority_max_fake(int policy) { (void)policy; return 0; }
int sched_get_priority_min_fake(int policy) { (void)policy; return 0; }
void android_set_abort_message_fake(const char *msg) { debugPrintf("abort message: %s\n", msg ? msg : "(null)"); }
size_t __ctype_get_mb_cur_max_fake(void) { return 1; }
int __register_atfork_fake(void) { return 0; }
int __cxa_thread_atexit_impl_fake(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }

/* #302: bionic's bits/sysconf.h assigns
 *     _SC_NPROCESSORS_CONF 96+1 (97)
 *     _SC_NPROCESSORS_ONLN 96+2 (98)
 *     _SC_PHYS_PAGES       96+3 (99)
 *     _SC_AVPHYS_PAGES     96+4 (100)
 * These used to be declared 96/97/98 here -- off by one. A query for ONLN
 * (98) therefore landed on the PHYS_PAGES arm and reported 131072 "cores",
 * and PHYS_PAGES (99) fell through to -1. b301's log records the damage:
 *     Unity: SystemInfo CPU = ARM64, Cores = 0, Memory = 0mb
 *     Unity: SystemInfo ARM big.LITTLE configuration: 0 big (0x0), 0 little (0x0)
 * with 26 job workers spawned anyway and the main thread later reading a NULL
 * name out of Unity's message cache. Every plausible constant (bionic, glibc
 * and the old alias 96) is answered below so no header can silently fall
 * through again; anything still unhandled is logged once. */
#define BIONIC_SC_PAGESIZE 39
#define BIONIC_SC_PAGE_SIZE 40
#define BIONIC_SC_NPROCESSORS_CONF 97
#define BIONIC_SC_NPROCESSORS_ONLN 98
#define BIONIC_SC_PHYS_PAGES 99
#define BIONIC_SC_AVPHYS_PAGES 100
/* glibc values, in case the engine's headers are not the NDK's */
#define LINUX_SC_PAGESIZE 30
#define LINUX_SC_NPROCESSORS_CONF 83
#define LINUX_SC_NPROCESSORS_ONLN 84
#define LINUX_SC_PHYS_PAGES 85
#define LINUX_SC_AVPHYS_PAGES 86

/* #356: the /proc and /sys twins are REAL files now (#349), so their content
 * reaches the engine through newlib's stdio/devoptab -- none of our shim code
 * sees it. Every broken run since #344 still prints
 *     Unity: SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb
 * (healthy: 3 cores / 512mb) together with the real kernel affinity mask
 * 0x4 instead of the 0x7 sched_getaffinity_fake() publishes, which says the
 * engine's probe did NOT take any of the inputs we control. Rather than guess
 * a sixth time, trace the three inputs: every read of a twin node (bytes and
 * text), every sched_getaffinity() call, and every sysconf() query. */
typedef struct { int fd; char name[44]; } TwinSlot;
static TwinSlot g_twin[8];
static int g_twin_n = 0;
static int g_twin_logs = 0;
static void twin_track(int fd, const char *path) {
  if (fd < 0) return;
  int i;
  for (i = 0; i < g_twin_n; i++) if (g_twin[i].fd == fd) break;
  if (i == g_twin_n) { if (g_twin_n >= 8) return; g_twin_n++; }
  g_twin[i].fd = fd;
  /* keep only the tail of the path: it is the part that identifies the node */
  const char *nm = path ? path : "?";
  size_t l = strlen(nm);
  if (l > sizeof(g_twin[i].name) - 1) nm += l - (sizeof(g_twin[i].name) - 1);
  snprintf(g_twin[i].name, sizeof(g_twin[i].name), "%s", nm);
}
static const char *twin_name(int fd) {
  if (fd < 0) return "?";
  for (int i = 0; i < g_twin_n; i++) if (g_twin[i].fd == fd) return g_twin[i].name;
  return "?";
}
static int twin_is(int fd) {
  if (fd < 0) return 0;
  for (int i = 0; i < g_twin_n; i++) if (g_twin[i].fd == fd) return 1;
  return 0;
}
static void twin_log(const char *op, int fd, long req, long got, const void *buf) {
  if (g_twin_logs >= 240) return;
  g_twin_logs++;
  char pre[41]; size_t k = 0;
  const unsigned char *p = (const unsigned char *)buf;
  if (p && got > 0)
    for (; k < 40 && k < (size_t)got; k++) pre[k] = (p[k] >= 32 && p[k] < 127) ? (char)p[k] : '.';
  pre[k] = 0;
  debugPrintf("[proc356] %s fd=%d req=%ld got=%ld '%s' %s\n", op, fd, req, got, pre, twin_name(fd));
}
static int is_fake_file(const void *f);   /* defined with the stdio wrappers below */
/* #356 follow-up: the numbers libunity pulls OUT of these nodes with fscanf().
 * The text is proven correct (#356 logged the exact 543 B cpuinfo and 189 B
 * meminfo), so the only remaining place a wrong value can appear is here. */
int fscanf_fake(FILE *f, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  void *arg0 = NULL;
  const int intfmt = fmt && fmt[0] == '%' && (fmt[1] == 'd' || fmt[1] == 'u' || fmt[1] == 'i');
  if (intfmt) { va_list ac; va_copy(ac, ap); arg0 = va_arg(ac, void *); va_end(ac); }
  int ret = is_fake_file(f) ? 0 : vfscanf(f, fmt, ap);
  va_end(ap);
  int fd = f ? fileno(f) : -1;
  if (twin_is(fd))
    debugPrintf("[scan357] fscanf fd=%d fmt='%s' -> %d%s%d '%s'\n", fd, fmt ? fmt : "?", ret,
                (intfmt && arg0 && ret > 0) ? " value=" : " value=-",
                (intfmt && arg0) ? *(int *)arg0 : 0, twin_name(fd));
  return ret;
}

/* #304: bionic sched_getaffinity(pid, cpusetsize, mask). This used to be
 * z_stub0 in the import table: it returned 0 (success) and never touched the
 * mask, so the engine's core detection read whatever was in that buffer and
 * b303 logged
 *     Unity: SystemInfo ARM big.LITTLE configuration: 1 big (mask: 0x4), 0 little
 * -- one usable CPU on a 3-core homebrew budget, while sysconf(ONLN) correctly
 * answered 3. libnx hands homebrew cores 0-2, so publish exactly that and
 * accept (never reject) pin requests: an affinity call that fails can make the
 * job system drop workers. */
int sched_getaffinity_fake(int pid, size_t cpusetsize, void *mask) {
  if (!mask || cpusetsize == 0) { errno = EINVAL; return -1; }
  memset(mask, 0, cpusetsize);
  uint64_t m = 0x7ull;                       /* cores 0,1,2 */
  memcpy(mask, &m, cpusetsize < sizeof m ? cpusetsize : sizeof m);
  { /* #356: does the engine ask at all, and is this the mask it uses? */
    static int n = 0;
    if (n < 8) { n++; debugPrintf("[aff356] #%d pid=%d size=%zu -> 0x%llx\n",
                                 n, pid, cpusetsize, (unsigned long long)m); }
  }
  return 0;
}
int sched_setaffinity_fake(int pid, size_t cpusetsize, const void *mask) {
  (void)pid; (void)cpusetsize; (void)mask;
  return 0;                                  /* honour nothing, fail nothing */
}

static long sysconf_fake_impl(int name) {
  switch (name) {
    case BIONIC_SC_PAGESIZE:
    case BIONIC_SC_PAGE_SIZE:
    case LINUX_SC_PAGESIZE:
    case 29:
      return 0x1000;
    /* 96 is the old (wrong) alias this port used for CONF; keep answering it
     * so a stale caller still gets a sane core count instead of -1. */
    case BIONIC_SC_NPROCESSORS_CONF:
    case BIONIC_SC_NPROCESSORS_ONLN:
    case LINUX_SC_NPROCESSORS_CONF:
    case LINUX_SC_NPROCESSORS_ONLN:
    case 96: {
      static int logged = 0;
      if (!logged) { logged = 1; debugPrintf("[sysconf] NPROCESSORS query name=%d -> 3\n", name); }
      return 3;
    }
    // Report 512 MB (matches synthetic /proc/meminfo MemTotal) to make Unity's
    // DynamicHeap reserve fewer 256MB regions; real backing (arena/OC) holds more.
    case BIONIC_SC_PHYS_PAGES:
    case LINUX_SC_PHYS_PAGES: return (512ll * 1024 * 1024) / 0x1000;
    case BIONIC_SC_AVPHYS_PAGES:
    case LINUX_SC_AVPHYS_PAGES: return (393ll * 1024 * 1024) / 0x1000;
    default: {
      static int unseen = 0;
      if (unseen < 8) { unseen++; debugPrintf("[sysconf] UNHANDLED name=%d -> -1\n", name); }
      return -1;
    }
  }
}
/* #356: trace every query (the values Unity's SystemInfo prints come from
 * here: PHYS_PAGES == "Memory", NPROCESSORS == "Cores"), so a broken run says
 * whether the engine asked at all and what it was told. */
long sysconf_fake(int name) {
  long r = sysconf_fake_impl(name);
  static int n = 0;
  if (n < 24) { n++; debugPrintf("[sysconf356] name=%d -> %ld\n", name, r); }
  return r;
}
long pathconf_fake(const char *path, int name) { (void)path; (void)name; return -1; }

// ---------------------------------------------------------------------------
// open() flag translation (bionic/linux -> newlib)
// ---------------------------------------------------------------------------

#define LINUX_O_CREAT  0100
#define LINUX_O_EXCL   0200
#define LINUX_O_TRUNC  01000
#define LINUX_O_APPEND 02000

static int convert_open_flags(int flags) {
  int out = flags & 3;
  if (flags & LINUX_O_CREAT)  out |= O_CREAT;
  if (flags & LINUX_O_EXCL)   out |= O_EXCL;
  if (flags & LINUX_O_TRUNC)  out |= O_TRUNC;
  if (flags & LINUX_O_APPEND) out |= O_APPEND;
  return out;
}

// The engine addresses asset packs as "<packdir>/<file>.mvgl" but we ship the
// data flat in the game dir. If a read path with a subdirectory is missing,
// fall back to just its basename in the cwd (the game dir). Reads only -- never
// redirect a write -- and only when the basename actually exists.
static int basename_fallback(const char *path, char *out, size_t outsz) {
  const char *slash = strrchr(path, '/');
  if (!slash || !slash[1]) return 0;   // no subdir component to strip
  struct stat st;
  snprintf(out, outsz, "%s", slash + 1); // basename, resolved against the cwd
  return stat(out, &st) == 0;
}

// Create one directory, skipping paths newlib's mkdir() can't handle safely.
// A bare "device:" path (e.g. "sdmc:") makes newlib resolve to a device root
// with an empty in-device path and dereference a NULL devoptab -- a Data Abort
// reading devoptab->mkdir_r at +0x68. Refuse those (and null/empty).
static int safe_mkdir(const char *p) {
  if (!p || !*p) { errno = EINVAL; return -1; }
  const char *colon = strchr(p, ':');
  if (colon) {                       // has a "device:" prefix
    const char *in = colon + 1;      // the path inside the device
    while (*in == '/') in++;
    if (!*in) { errno = EEXIST; return 0; }  // "sdmc:" / "sdmc:/" -> root, skip
    // A single top-level component ("sdmc:/switch") also null-derefs newlib's
    // devoptab. Such dirs (the homebrew mount point) always pre-exist already.
    if (!strchr(in, '/')) { errno = EEXIST; return 0; }
  }
  return mkdir(p, 0777);
}

// mkdir -p: create `dir` and every missing parent. Save data lives in subdirs
// the engine only mkdir()s one level at a time, so a deeper missing parent left
// the whole chain (and the save write) failing.
//
// We must NOT try to create the game root or any ancestor of it ("sdmc:",
// "sdmc:/switch", "sdmc:/switch/aota"): they already exist, they aren't
// ours, and newlib's mkdir() of a *top-level* path (one component under the
// device, e.g. "sdmc:/switch") null-derefs its devoptab -> Data Abort at the
// mkdir_r slot (+0x68). So begin the parent walk *after* GAME_HOME.
static void mkdir_p_dir(const char *dir) {
  if (!dir || !*dir) return;
  char tmp[512];
  if (snprintf(tmp, sizeof(tmp), "%s", dir) <= 0) return;
  size_t skip;
  const size_t glen = strlen(GAME_HOME);
  if (strncmp(tmp, GAME_HOME, glen) == 0 && (tmp[glen] == '/' || tmp[glen] == '\0')) {
    skip = glen;                                  // only create *under* the game root
  } else {
    const char *colon = strchr(tmp, ':');         // unknown base: at least skip "device:"
    skip = colon ? (size_t)(colon + 1 - tmp) : 0;
  }
  for (char *p = tmp + skip + 1; *p; p++)
    if (*p == '/') { *p = '\0'; safe_mkdir(tmp); *p = '/'; }
  if (tmp[skip]) safe_mkdir(tmp);
}
// create the parent directory chain of a file path
static void mkdir_parents(const char *filepath) {
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s", filepath);
  char *last = strrchr(tmp, '/');
  if (!last || last == tmp) return;
  *last = '\0';
  mkdir_p_dir(tmp);
}

// mkdir wrapper: create the full chain and treat "already exists" as success
int mkdir_fake(const char *path, unsigned mode) {
  (void)mode;
  if (!path || !*path) { errno = EINVAL; return -1; }
  mkdir_p_dir(path);
  diag_fs_enter("mkdir", path);
  int r = safe_mkdir(path);
  diag_fs_leave();
  if (r != 0 && errno == EEXIST) r = 0;
  return r;
}

int g_watch_fd = -1;   /* main archive fd: trace its reads/seeks to debug header load */
void watch_dump(const char *tag, int fd, long a, long b, const void *buf, long got) {
  if (fd != g_watch_fd) return;
  char h[64]; int n = (got > 16 ? 16 : (got < 0 ? 0 : (int)got));
  int p = 0; for (int i = 0; i < n; i++) p += snprintf(h + p, sizeof(h) - p, "%02x ", ((const unsigned char *)buf)[i]);
  h[p] = 0;
  debugPrintf("[io] %s fd=%d a=%ld b=%ld -> %ld  [%s]\n", tag, fd, a, b, got, h);
}

/* ---------------- #314: base.apk trace ---------------- */
/* Build #395: the engine opens base.apk many times at once (b361: 34 opens,
 * 9 live numbers, and it reads assets on several of them), but #314 only
 * remembered the first TWO numbers. Every other reader's reads were invisible,
 * so a wrong-offset read would never show up in a log. Keep every live number
 * instead (reused on close). */
#define APK314_FDS 24
static int g_apk_fd[APK314_FDS];
static int g_apk_fd_init;
static unsigned g_apk_ops;
int apk314_is(int fd) {
  if (fd < 0) return 0;
  for (int i = 0; i < APK314_FDS; i++) if (g_apk_fd[i] == fd) return 1;
  return 0;
}
static unsigned apk395_tid(void) {
  return (unsigned)(uintptr_t)threadGetCurHandle();
}
void apk314_mark(int fd) {
  if (fd < 0) return;
  if (!g_apk_fd_init) {
    for (int i = 0; i < APK314_FDS; i++) g_apk_fd[i] = -1;
    g_apk_fd_init = 1;
  }
  for (int i = 0; i < APK314_FDS; i++)
    if (g_apk_fd[i] < 0) { g_apk_fd[i] = fd; break; }
  g_apk_ops = 0;
  debugPrintf("[apk314] watching fd=%d (base.apk)\n", fd);
}
void apk314_clear(int fd) {
  for (int i = 0; i < APK314_FDS; i++) if (g_apk_fd[i] == fd) g_apk_fd[i] = -1;
}
/* #395: name the bytes a base.apk read returned, so the next log says WHAT the
 * engine read (UnityFS archive header, zip local header, JSON) and from which
 * offset -- not just how many bytes. Bounded; only for real reads. */
void apk395_bytes(int fd, long long a, long long n, const void *buf, long got) {
  static unsigned shown;
  if (!apk314_is(fd) || got < 4096 || shown >= 160) return;
  const unsigned char *b = (const unsigned char *)buf;
  shown++;
  debugPrintf("[apk395] fd=%d tid=%u off=%lld n=%lld got=%ld bytes=%02x%02x%02x%02x%02x%02x%02x%02x\n",
              fd, apk395_tid(), a, n, got, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
}
/* Print the request BEFORE it is served, so a block inside fsdev leaves the
 * unfinished request as the last line in the log. First 96 ops fully, then
 * every 32nd -- a zip parse is a handful of ops, a bundle read is thousands. */
int apk314_begin(const char *op, int fd, long long a, long long n) {
  unsigned k = g_apk_ops++;
  int loud = (k < 96) || ((k & 31u) == 0);
  if (loud) debugPrintf("[apk314] #%u %s fd=%d tid=%u a=%lld n=%lld ...\n", k, op, fd, apk395_tid(), a, n);
  return loud;
}
void apk314_done(int loud, const char *op, int fd, long long r) {
  if (loud || r < 0)
    debugPrintf("[apk314] %s fd=%d -> %lld%s\n", op, fd, r, r < 0 ? "  *** ERR ***" : "");
}

/* ---------------- #345: memory-backed synthetic /proc and /sys ----------------
 * open() of a synthetic node used to write the content into .synth<path> and
 * reopen it. That file was shared and truncated on every open, so two engine
 * threads opening /proc/cpuinfo (or /proc/meminfo, or /proc/self/maps) at the
 * same moment saw each other's partial file. Build #344 hit it: it logged
 * "SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb" where every healthy run
 * logs 3 cores / 512 MB -- and exactly the runs that reported 1 core / 0 MB
 * (b337vm, b340, b344) are the runs whose scene load then failed to bind
 * hundreds of MonoBehaviours and finally faulted inside libunity. Keep the
 * bytes in memory, per descriptor: no shared file, no truncation, and no SD
 * round-trip for a /proc/self/maps that Unity opens dozens of times a load. */
#define SYNTH_FD_BASE  0x50000000
#define SYNTH_FD_COUNT 64
/* Build #349: the descriptor NUMBER now carries an owner generation, so close()
 * can only ever release the buffer of the open() that produced that exact fd.
 * The table used to be keyed by a client-chosen fd number that named only the
 * slot, so a late or duplicate close() freed the bytes of whatever open() had
 * taken the slot since -- the engine then read an EMPTY /proc node. That is the
 * one defect that fits #348 exactly: it handed over 543 B of cpuinfo and 189 B
 * of meminfo on the same descriptors as the healthy #347, yet printed
 *     Unity: SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb
 * and every run with that line (b337vm, b340, b344, b346, b348) then lost its
 * builtin resources and Addressables load and faulted inside libunity, while
 * every run without it (b335, b341, b342, b345, b347) reached the title screen. */
#define SYNTH_FD_GENS  8192
#define SYNTH_FD_SPAN  (SYNTH_FD_COUNT * SYNTH_FD_GENS)
typedef struct {
  int used; unsigned gen; char *data; size_t size; size_t pos;
} SynthFd;
static SynthFd g_synth_fds[SYNTH_FD_COUNT];
static unsigned g_synth_gen;             /* next owner generation handed out */
/* Build #347: CAS lock, NOT a libnx Mutex. The note above futex_slot_t (#289)
 * already proved what a Mutex used as a shim lock does here: it keeps a thread
 * handle, the kernel refuses to arbitrate against a handle whose thread no
 * longer exists, and the critical section then runs unprotected -- a silent
 * race, not a panic. #346 lost exactly that race: it logged
 *     Unity: SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb
 * (every healthy run: "Cores = 3, Memory = 512mb") while two open() calls for
 * /proc/cpuinfo were both handed the SAME synthetic fd 0x50000000. One slot
 * with two owners means the first close() frees the bytes the other thread is
 * still reading, so the engine sees an empty file and falls back to the single
 * core libnx reports (mask 0x4). #345's own comment names this failure as the
 * one that makes Unity bind hundreds of MonoBehaviours to nothing and then
 * fault inside libunity -- which is where #346 died. */
static fx_lock_t g_synth_lock;           /* zero-init == unlocked */

int synth_fd_is(int fd) {
  return fd >= SYNTH_FD_BASE && fd < SYNTH_FD_BASE + SYNTH_FD_SPAN;
}
static int synth_fd_slot(int fd) { return (fd - SYNTH_FD_BASE) % SYNTH_FD_COUNT; }
static unsigned synth_fd_owner(int fd) {
  return (unsigned)((fd - SYNTH_FD_BASE) / SYNTH_FD_COUNT);
}
/* #349: the live descriptor for `fd`, or NULL when that number belongs to a
 * closed owner or to a slot that has been reused since. Caller holds the lock. */
static SynthFd *synth_fd_get(int fd) {
  SynthFd *f = &g_synth_fds[synth_fd_slot(fd)];
  return (f->used && f->gen == synth_fd_owner(fd)) ? f : NULL;
}

static int synth_fd_add(char *data, size_t size) {
  if (!data) return -1;
  int fd = -1;
  fx_lock(&g_synth_lock);
  int slot = -1;
  for (int i = 0; i < SYNTH_FD_COUNT; i++)
    if (!g_synth_fds[i].used) { slot = i; break; }
  if (slot >= 0) {
    /* #349: every open gets its own generation, so no later open() can inherit
     * this fd number and no stale close() can free this buffer. */
    unsigned gen = g_synth_gen++ % SYNTH_FD_GENS;
    SynthFd *f = &g_synth_fds[slot];
    f->used = 1; f->gen = gen; f->data = data; f->size = size; f->pos = 0;
    fd = SYNTH_FD_BASE + (int)gen * SYNTH_FD_COUNT + slot;
  }
  fx_unlock(&g_synth_lock);
  if (fd < 0) {
    free(data);
    debugPrintf("[synth345] fd table full, open refused\n");
    errno = EMFILE;
  }
  return fd;
}

long synth_fd_read(int fd, void *buf, size_t count) {
  if (!synth_fd_is(fd)) { errno = EBADF; return -1; }
  fx_lock(&g_synth_lock);
  SynthFd *f = synth_fd_get(fd);
  if (!f) { fx_unlock(&g_synth_lock); errno = EBADF; return -1; }
  size_t available = f->size - f->pos;
  if (count > available) count = available;
  if (count) memcpy(buf, f->data + f->pos, count);
  f->pos += count;
  /* #347: the small /proc and /sys nodes this build reads (cpuinfo, meminfo,
   * cpu/present) are all under 4 KB; maps (16 KB) and urandom (64 KB) are not,
   * so this stays at a handful of lines per boot. A 0-byte read here is the
   * engine asking at EOF, not a truncation -- which is what makes the next
   * log decisive for "Cores = 1": it proves whether the 3-processor text was
   * handed over and how much of it the engine consumed. */
  if (!count && f->size && f->size < 4096)
    debugPrintf("[proc347] EOF read fd=%d pos=%zu of=%zu\n", fd, f->pos, f->size);
  fx_unlock(&g_synth_lock);
  return (long)count;
}

long synth_fd_pread(int fd, void *buf, size_t count, uint64_t off) {
  if (!synth_fd_is(fd)) { errno = EBADF; return -1; }
  fx_lock(&g_synth_lock);
  SynthFd *f = synth_fd_get(fd);
  if (!f) { fx_unlock(&g_synth_lock); errno = EBADF; return -1; }
  size_t available = off < f->size ? f->size - (size_t)off : 0;
  if (count > available) count = available;
  if (count) memcpy(buf, f->data + off, count);
  fx_unlock(&g_synth_lock);
  return (long)count;
}

long synth_fd_lseek(int fd, long off, int whence) {
  if (!synth_fd_is(fd)) { errno = EBADF; return -1; }
  fx_lock(&g_synth_lock);
  SynthFd *f = synth_fd_get(fd);
  if (!f) { fx_unlock(&g_synth_lock); errno = EBADF; return -1; }
  int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)f->pos :
                 whence == SEEK_END ? (int64_t)f->size : -1;
  if (base < 0 || (off < 0 && base < -off)) {
    fx_unlock(&g_synth_lock);
    errno = EINVAL;
    return -1;
  }
  f->pos = (size_t)(base + off);
  long result = (long)f->pos;
  fx_unlock(&g_synth_lock);
  return result;
}

int synth_fd_size(int fd, uint64_t *size) {
  if (!synth_fd_is(fd)) return 0;
  fx_lock(&g_synth_lock);
  SynthFd *f = synth_fd_get(fd);
  int used = f != NULL;
  if (used && size) *size = f->size;
  fx_unlock(&g_synth_lock);
  return used;
}

int synth_fd_close(int fd) {
  if (!synth_fd_is(fd)) { errno = EBADF; return -1; }
  fx_lock(&g_synth_lock);
  SynthFd *f = synth_fd_get(fd);
  if (!f) {
    /* #349: a close() for an fd whose owner is gone (or whose number was reused
     * by a newer open) must NOT touch the slot -- that is what used to blank a
     * live /proc node under its reader. */
    fx_unlock(&g_synth_lock);
    debugPrintf("[proc349] stale close fd=%d ignored (slot has another owner)\n", fd);
    errno = EBADF;
    return -1;
  }
  char *data = f->data;
  memset(f, 0, sizeof(*f));
  fx_unlock(&g_synth_lock);
  free(data);
  return 0;
}

/* #349 forward declarations (definitions live next to fopen_fake, which is the
 * first point where nx_fopen_locked() is available). */
static int synth349_local(const char *path, char *out, size_t n);
static int synth349_open_real(const char *path);
static FILE *synth349_fopen_real(const char *path, const char *mode);
void synth349_prepare(void);

/* ---------------------------------------------------------------------------
 * Build #462: per-thread file position shadow for real (non-synthetic) fds.
 *
 * Test #461: `[apk314] #128 read fd=13 tid=4981174 a=627345002 n=107221` ->
 * `[pp429] plain-position contention 1: two readers on one fd` -> then 118x
 * `The file '.../assets/bin/Data/level0' is corrupted!` and
 * `Mismatched serialization ... (Read -5936 bytes ...)`.
 *
 * base.apk (fd 13, 636 MB) is too big for the read cache, so every read takes
 * the plain path, and the engine hands the SAME fd to more than one loader
 * thread.  Each thread does lseek(fd, off) then read(fd).  #429 made our own
 * lseek+read loops exclusive (plainpos_lock), but read_fake took its offset
 * from lseek(fd, 0, SEEK_CUR) and then read from whatever the kernel position
 * was after waiting for the lock -- another thread's lseek had moved it.  The
 * bytes then come from the wrong offset (corrupt level0 / wrong script bytes).
 *
 * The engine's lseek never needs the kernel position if we keep a per-(thread,
 * fd) shadow: z_lseek updates the shadow, read_fake reads from the shadow
 * offset (seeking the kernel descriptor to THAT offset under plainpos_lock),
 * and the kernel position is only ever touched by our own locked plain reads.
 * ------------------------------------------------------------------------- */
#define FDPOS_MAX   64
#define FDPOS_SLOTS 96
typedef struct { int tid; int fd; uint32_t gen; uint64_t pos; uint8_t ok; } FdPos;
static FdPos g_fdpos[FDPOS_SLOTS];
static uint32_t g_fdpos_gen[FDPOS_MAX];
static fx_lock_t g_fdpos_lock;
static volatile unsigned g_fdpos_armlog;

void fdpos_reset(int fd) {
  if (fd < 0 || fd >= FDPOS_MAX) return;
  fx_lock(&g_fdpos_lock);
  g_fdpos_gen[fd]++;
  for (int i = 0; i < FDPOS_SLOTS; i++)
    if (g_fdpos[i].fd == fd) g_fdpos[i].ok = 0;
  fx_unlock(&g_fdpos_lock);
}
/* #466: the position belongs to the OPEN FILE DESCRIPTION, not to the
 * thread.  #462 keyed it by (tid, fd), but the engine hands one base.apk fd
 * between loader threads and expects the next thread to continue where the
 * previous thread stopped (b465 reads #72/#74: 615215305+183866 then
 * 615399171).  A per-thread shadow gave the second thread its own stale
 * offset -> wrong bytes -> sharedassets0.assets layout mismatch. */
static FdPos *fdpos_find_locked(int fd) {
  uint32_t gen = g_fdpos_gen[fd];
  for (int i = 0; i < FDPOS_SLOTS; i++)
    if (g_fdpos[i].ok && g_fdpos[i].fd == fd &&
        g_fdpos[i].gen == gen) return &g_fdpos[i];
  return NULL;
}
static int fdpos_get(int fd, uint64_t *pos) {
  if (fd < 0 || fd >= FDPOS_MAX) return 0;
  int ok = 0;
  fx_lock(&g_fdpos_lock);
  FdPos *e = fdpos_find_locked(fd);
  if (e) { *pos = e->pos; ok = 1; }
  fx_unlock(&g_fdpos_lock);
  return ok;
}
static void fdpos_set(int fd, uint64_t pos) {
  if (fd < 0 || fd >= FDPOS_MAX) return;
  int tid = gettid_fake();
  fx_lock(&g_fdpos_lock);
  FdPos *e = fdpos_find_locked(fd);
  if (!e) {
    for (int i = 0; i < FDPOS_SLOTS; i++) if (!g_fdpos[i].ok) {
      e = &g_fdpos[i]; break;
    }
    if (e) {
      e->ok = 1; e->tid = tid; e->fd = fd;
      e->gen = g_fdpos_gen[fd]; e->pos = pos;
      unsigned k = __atomic_add_fetch(&g_fdpos_armlog, 1, __ATOMIC_RELAXED);
      fx_unlock(&g_fdpos_lock);
      if (k <= 24)
        debugPrintf("[fdpos] arm #%u fd=%d tid=%d pos=%llu\n", k, fd, tid,
                    (unsigned long long)pos);
      return;
    }
  }
  if (e) e->pos = pos;
  fx_unlock(&g_fdpos_lock);
}
/* returns 1 if the shadow handled the seek (no kernel lseek performed) */
static int fdpos_lseek(int fd, long off, int whence, long *out) {
  if (fd < 0 || fd >= FDPOS_MAX) return 0;
  if (whence != SEEK_SET && whence != SEEK_CUR) return 0;
  fx_lock(&g_fdpos_lock);
  FdPos *e = fdpos_find_locked(fd);
  if (!e) { fx_unlock(&g_fdpos_lock); return 0; }
  int64_t np = (whence == SEEK_SET) ? (int64_t)off : (int64_t)e->pos + (int64_t)off;
  if (np < 0) { *out = -1; }
  else { e->pos = (uint64_t)np; *out = (long)np; }
  fx_unlock(&g_fdpos_lock);
  return 1;
}

/* lseek for arm64: off_t is already 64-bit, so this also services lseek64.
 * lseek64 was previously stubbed to return 0 (no seek) -- that made libunity's
 * archive reader see the main archive as empty/mis-positioned ("Unable to read
 * header from archive file"), since it lseek64(SEEK_END)s to size the file. */
long z_lseek(int fd, long off, int whence) {
  if (synth_fd_is(fd)) return synth_fd_lseek(fd, off, whence);
  if (asset_pack_fd_is(fd)) return asset_pack_lseek_fd(fd, off, whence);
  diag_in_fs(1);   /* #327: lseek is an fs request too */
  long r;
  if (!fdpos_lseek(fd, off, whence, &r)) {
    r = lseek(fd, off, whence);
    if (r >= 0) fdpos_set(fd, (uint64_t)r);   /* #462: arm/refresh shadow */
  }
  diag_in_fs(0);
  if (fd == g_watch_fd) debugPrintf("[io] lseek fd=%d off=%ld whence=%d -> %ld\n", fd, off, whence, r);
  if (apk314_is(fd)) {   /* #359: same volume cut as apk314_begin (769 lines in 24 s) */
    static unsigned nl359;
    unsigned k = nl359++;
    if (k < 160 || (k & 63u) == 0)
      debugPrintf("[apk314] lseek fd=%d off=%ld whence=%d -> %ld (n=%u)\n", fd, off, whence, r, k);
  }
  return r;
}

static const char *synthetic_proc(const char *path);  /* defined below */

// Serve /proc and /sys reads that arrive through raw open() (e.g.
// /proc/self/maps, which the engine opens to enumerate memory mappings).
// newlib's open() can't be memory-backed, so materialize the synthetic content
// into a small file under the game dir and hand back a real fd. Returns an fd,
// or -1 if `path` isn't a node we synthesize (caller proceeds normally).
static int synth_proc_open(const char *path) {
  if (!path) return -1;
  if (strncmp(path, "/proc/", 6) && strncmp(path, "/sys/", 5)) return -1;
  if (!strcmp(path, "/proc/self/maps") || !strcmp(path, "/proc/self/smaps")) {
    char *data = malloc(16384);
    if (!data) return -1;
    int len = so_dump_maps(data, 16384);
    return synth_fd_add(data, len > 0 ? (size_t)len : 0);   /* #345: no .synth file */
  }
  const char *s = synthetic_proc(path);
  if (!s) return -1;                                       // not /proc or /sys
  size_t len = strlen(s);
  char *data = malloc(len ? len : 1);
  if (!data) return -1;
  memcpy(data, s, len);
  int fd = synth_fd_add(data, len);
  /* #347: name the node, the fd it was handed and the byte count. Six such
   * lines per boot, and they make "Cores = 1" unambiguous next run: they say
   * whether the engine was given the 3-processor text and on which fd. */
  if (fd >= 0 && (strstr(path, "cpuinfo") || strstr(path, "meminfo") ||
                  strstr(path, "/cpu/")))
    debugPrintf("[proc347] open %s -> fd %d, %zu B\n", path, fd, len);
  return fd;
}

/* Unity probes filesystem case-sensitivity on every boot: it creates
 * CASESENSITIVETEST<guid> (O_CREAT|O_EXCL) in the data root, re-opens it under
 * a different case, and never cleans up -- a fresh GUID name each launch, so
 * junk accumulates on the SD card. Redirect every such name (any case, any
 * guid) onto ONE fixed hidden scratch file. Different-case probes then hit the
 * same file, which is precisely the case-INSENSITIVE answer FAT gives anyway,
 * and main.c sweeps the scratch (plus any strays from older builds) at boot. */
static const char *casetest_redirect(const char *path) {
  const char *b = strrchr(path, '/');
  b = b ? b + 1 : path;
  if (strncasecmp(b, "CASESENSITIVETEST", 17) == 0)
    return game_path(".casetest");
  return path;
}

/* #365: the il2cpp metadata mapping, so its first word (the 0xFAB11BAF magic)
 * can be re-checked long after the map. A change means the reserve handed that
 * VA out again -- the #362 "referenced script (Unknown)" cascade. */
static uintptr_t g_md365_fd = ~(uintptr_t)0;
static uintptr_t g_md365_base, g_md365_len;
uintptr_t nx_md365_base(void) { return g_md365_base; }
uintptr_t nx_md365_len(void) { return g_md365_len; }

/* Build #366: the #365 probe keyed on the fd captured at open() and never
 * fired -- the engine dups the fd (`[io] dup(13) -> 14`) before mapping, so
 * `md=0x0 magic=00000000` in reg365.log said nothing about the metadata. The
 * metadata is now recognised by its exact length, and its content is hashed
 * (FNV-1a 64) at the moment it is read. The expected value is the hash of the
 * packaged 15,167,624-byte global-metadata.dat, so a MISMATCH here means the
 * bytes il2cpp parses are not the shipped metadata -- a partially written
 * extraction or a runtime clobber -- and that is the only known way to reach
 * "every Behaviour's script is Unknown". */
#define NX366_META_BYTES 15167624u
#define NX366_META_FNV   0x4b2768a77992cedbull
static uint8_t  *g_md366_base;
static size_t    g_md366_len;
static uint64_t  g_md366_fnv;
static int       g_md366_ready;
uintptr_t nx_md366_base(void) { return (uintptr_t)g_md366_base; }
size_t    nx_md366_len(void)  { return g_md366_len; }
int       nx_md366_ready(void){ return g_md366_ready; }
uint64_t  nx_md366_fnv(void)  { return g_md366_fnv; }
static uint64_t md366_fnv1a(const uint8_t *p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
  return h;
}

void rc_mark(int fd, int on);                    /* asset read cache (defined below) */
long rc_pread_pub(int fd, void *buf, size_t count, unsigned long long off);

/* Build #394: remember the path each descriptor was opened with, so a
 * file-backed mmap can copy the file through a PRIVATE descriptor instead of
 * lseek+read on the engine's own fd. mmap() never touches the file position on
 * Android; our RAM copy does, and the engine shares one descriptor between
 * several loaders (the #354 note in the read cache). #393's log maps the 23.5 MB
 * asset file with fd=15 while other loaders read that same number, and every
 * serialized object then comes back 32 bytes long ("Read 32 bytes but expected
 * 528 bytes", 136x). A private open keeps the engine's position untouched. */
#define FDPATH_MAX 64
static char g_fdpath[FDPATH_MAX][192];
static void fdpath_set(int fd, const char *path) {
  if (fd < 0 || fd >= FDPATH_MAX) return;
  const char *p = path ? path : "";
  size_t n = strlen(p);
  if (n >= sizeof g_fdpath[0]) n = sizeof g_fdpath[0] - 1;
  memcpy(g_fdpath[fd], p, n);
  g_fdpath[fd][n] = 0;
}
int open_fake(const char *path, int flags, ...) {
  path = nx_fonts_resolve(path);   /* Switch system fonts as /system/fonts */
  path = casetest_redirect(path);
  int mode = 0666;
  if (flags & LINUX_O_CREAT) { va_list va; va_start(va, flags); mode = va_arg(va, int); va_end(va); }
  const int cvt = convert_open_flags(flags);
  const int writing = (flags & 3) != 0 || (flags & LINUX_O_CREAT);
  if (!writing) {
    // /dev/urandom + /dev/random: Switch has no /dev node, but Mono/.NET (RNG
    // seeds, Guid.NewGuid, hashtable randomization) and asset crypto open these.
    // A failing open (-1) leaves those paths without entropy and can stall the
    // scene/asset load. Materialize a buffer of real CSPRNG bytes (libnx
    // randomGet) into a file and hand back a real fd so read() just works.
    if (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random")) {
      /* #345: same shared-file race as the /proc nodes -- two threads opening
       * /dev/urandom truncated one buffer under the other. Each open gets its
       * own entropy buffer now. */
      char *rbuf = malloc(65536);
      int rfd = -1;
      if (rbuf) { randomGet(rbuf, 65536); rfd = synth_fd_add(rbuf, 65536); }
      debugPrintf("[io] open(%s,0x%x) -> %d [urandom]\n", path, flags, rfd);
      return rfd;
    }
    // #349: the small constant nodes are real files this boot; serve them down
    // the normal libc path so every reader (open/read/lseek/fstat) agrees.
    int r349 = synth349_open_real(path);
    if (r349 >= 0) return r349;
    // synthetic /proc, /sys (incl. self/maps)
    int sfd = synth_proc_open(path);
    if (sfd >= 0) { debugPrintf("[io] open(%s,0x%x) -> %d [synthetic]\n", path, flags, sfd); return sfd; }
  }
  if (!writing) {
    /* Packed assets win over the filesystem: after the first boot the loose
     * tree is gone and this is the only place the data exists. */
    int packed_fd = asset_pack_open_path(path);
    if (packed_fd >= 0) {
      debugPrintf("[io] open(%s,0x%x) -> %d [pack]\n", path, flags, packed_fd);
      return packed_fd;
    }
  }
  /* #367: the real open() is an fsdev IPC; never let the watchdog pause us in
   * it (#304). The path is recorded so a dump names the request in flight. */
  diag_fs_enter("open", path);
  int fd = open(path, cvt, mode);
  diag_fs_leave();
  if (fd < 0 && writing) {
    // save files: the target subdir may not exist yet -- create it and retry
    mkdir_parents(path);
    diag_fs_enter("open", path);
    fd = open(path, cvt, mode);
    diag_fs_leave();
  }
  if (fd < 0 && (flags & 3) == 0 && !(flags & LINUX_O_CREAT)) {
    char alt[320];
    if (basename_fallback(path, alt, sizeof(alt))) {
      diag_fs_enter("open", alt);
      fd = open(alt, cvt, mode);
      diag_fs_leave();
    }
  }
  if (fd >= 0) {
    /* #365: remember the il2cpp metadata fd so mmap_fake can name that one
     * mapping and the snoop thread can re-check its magic later. */
    if (path && strstr(path, "global-metadata.dat"))
      g_md365_fd = (uintptr_t)fd;
    fdpath_set(fd, path);                 /* #394: for private file-map copies */
    fdpos_reset(fd);                      /* #462: new open = clean position */
    rc_mark(fd, ((flags & 3) == 0));      /* cache read-only files only */
    { const char *b = strrchr(path ? path : "", '/');
      if (b && !strcmp(b, "/base.apk")) {
        apk314_mark(fd);
        /* #462: who opens base.apk (archive out of the resource path)? */
        debugPrintf("[apk462] open base.apk fd=%d caller=%p tid=%d\n", fd,
                    __builtin_return_address(0), gettid_fake());
      } }
    struct stat _st;
    if (fstat(fd, &_st) == 0) {
      /* #380: keep the read cache off files larger than it can ever hold. */
      if (_st.st_size > (off_t)RC_MAX_BYTES) rc_mark(fd, 0);
      debugPrintf("[io] open(%s,0x%x) -> %d size=%lld\n", path, flags, fd, (long long)_st.st_size);
    }
    else
      debugPrintf("[io] open(%s,0x%x) -> %d size=?\n", path, flags, fd);
#if TRACE_BUNDLE_IO
    if (strstr(path, "data.unity3d")) { g_watch_fd = fd; debugPrintf("[io] >>> watching fd=%d (data.unity3d)\n", fd); }
#endif
  } else {
    debugPrintf("[io] open(%s,0x%x) -> %d\n", path, flags, fd);
  }
  return fd;
}
int openat_fake(int dirfd, const char *path, int flags, ...) {
  (void)dirfd;
  int mode = 0666;
  if (flags & LINUX_O_CREAT) { va_list va; va_start(va, flags); mode = va_arg(va, int); va_end(va); }
  // Delegate to open_fake so /dev/urandom, synthetic /proc + /sys, save-dir
  // creation and basename fallback all apply (some libc paths route open->openat).
  return open_fake(path, flags, mode);
}
int unlinkat_fake(int dirfd, const char *path, int flags) { (void)dirfd; (void)flags; return unlink(path); }

// ---------------------------------------------------------------------------
// struct stat conversion (bionic aarch64 layout)
// ---------------------------------------------------------------------------

struct bionic_timespec { int64_t tv_sec; int64_t tv_nsec; };
struct bionic_stat {
  uint64_t st_dev; uint64_t st_ino; uint32_t st_mode; uint32_t st_nlink;
  uint32_t st_uid; uint32_t st_gid; uint64_t st_rdev; uint64_t __pad1;
  int64_t st_size; int32_t st_blksize; int32_t __pad2; int64_t st_blocks;
  struct bionic_timespec st_atim; struct bionic_timespec st_mtim; struct bionic_timespec st_ctim;
  uint32_t __unused4; uint32_t __unused5;
};

static void convert_stat(const struct stat *in, struct bionic_stat *out) {
  memset(out, 0, sizeof(*out));
  out->st_dev = in->st_dev; out->st_ino = in->st_ino; out->st_mode = in->st_mode;
  out->st_nlink = in->st_nlink; out->st_uid = in->st_uid; out->st_gid = in->st_gid;
  out->st_rdev = in->st_rdev; out->st_size = in->st_size; out->st_blksize = in->st_blksize;
  out->st_blocks = in->st_blocks;
  out->st_atim.tv_sec = in->st_atime; out->st_mtim.tv_sec = in->st_mtime; out->st_ctim.tv_sec = in->st_ctime;
}

int stat_fake(const char *path, struct bionic_stat *st) {
  path = nx_fonts_resolve(path);   /* Switch system fonts as /system/fonts */
  path = casetest_redirect(path);
  {
    /* #349: a constant /proc or /sys node now has a real twin file; stat() must
     * see it (the engine sizes a file before reading it). */
    char local[320];
    struct stat r349st;
    if (synth349_local(path, local, sizeof local)) {
      diag_fs_enter("stat", local);
      int r349 = stat(local, &r349st);
      diag_fs_leave();
      if (r349 == 0) {
        convert_stat(&r349st, st);
        return 0;
      }
    }
  }
  {
    uint64_t psz, pino; int pdir;
    if (asset_pack_stat_path_info(path, &psz, &pino, &pdir)) {
      struct stat real;
      memset(&real, 0, sizeof real);
      real.st_mode = pdir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
      real.st_size = (off_t)psz;
      real.st_ino  = (ino_t)pino;
      real.st_nlink = 1;
      real.st_blksize = 4096;
      real.st_blocks = (blkcnt_t)((psz + 511) / 512);
      convert_stat(&real, st);
      return 0;
    }
  }
  struct stat real;
  /* #367: stat() reaches fsdev_stat -> fsFsOpenCommon -> svcSendSyncRequest.
   * A pause inside that IPC is the #304 wedge, and b366 lost exactly there. */
  diag_fs_enter("stat", path);
  int r = stat(path, &real);
  diag_fs_leave();
  if (r != 0) {
    char alt[320];
    if (basename_fallback(path, alt, sizeof(alt))) {
      diag_fs_enter("stat", alt);
      r = stat(alt, &real);
      diag_fs_leave();
    }
  }
  if (r == 0) convert_stat(&real, st);
  return r;
}
int fstat_fake(int fd, struct bionic_stat *st) {
  {
    uint64_t ssz;
    if (synth_fd_size(fd, &ssz)) {          /* #345: memory-backed /proc, /sys */
      struct stat real;
      memset(&real, 0, sizeof real);
      real.st_mode = S_IFREG | 0444;
      real.st_size = (off_t)ssz;
      real.st_ino  = (ino_t)(0x5359000000000000ULL | (uint64_t)fd);
      real.st_nlink = 1;
      real.st_blksize = 4096;
      real.st_blocks = (blkcnt_t)((ssz + 511) / 512);
      convert_stat(&real, st);
      return 0;
    }
  }
  {
    uint64_t psz, pino; int pdir;
    if (asset_pack_fstat_fd(fd, &psz, &pino, &pdir)) {
      struct stat real;
      memset(&real, 0, sizeof real);
      real.st_mode = pdir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
      real.st_size = (off_t)psz;
      real.st_ino  = (ino_t)pino;
      real.st_nlink = 1;
      real.st_blksize = 4096;
      real.st_blocks = (blkcnt_t)((psz + 511) / 512);
      convert_stat(&real, st);
      return 0;
    }
  }
  struct stat real; const int r = fstat(fd, &real);
  if (r == 0) convert_stat(&real, st);
  return r;
}
int lstat_fake(const char *path, struct bionic_stat *st) { return stat_fake(path, st); }

// ---------------------------------------------------------------------------
// dirent conversion (bionic dirent64 layout)
// ---------------------------------------------------------------------------

struct bionic_dirent {
  uint64_t d_ino; int64_t d_off; uint16_t d_reclen; uint8_t d_type; char d_name[256];
};

void *opendir_fake(const char *path) {
  path = nx_fonts_resolve(path);   /* Switch system fonts as /system/fonts */
  void *pd = asset_pack_opendir_path(path);
  if (pd) return pd;
  diag_fs_enter("opendir", path);
  pd = (void *)opendir(path);
  diag_fs_leave();
  return pd;
}
int closedir_fake(void *dirp) {
  if (asset_pack_dir_is(dirp)) return asset_pack_closedir_path(dirp);
  return closedir((DIR *)dirp);
}
void *readdir_fake(void *dirp) {
  static struct bionic_dirent out; // not thread-safe (matches bionic readdir)
  if (asset_pack_dir_is(dirp)) {
    memset(&out, 0, sizeof(out));
    const char *nm = asset_pack_readdir_path(dirp, &out.d_type, &out.d_ino);
    if (!nm) return NULL;
    out.d_reclen = sizeof(out);
    snprintf(out.d_name, sizeof(out.d_name), "%s", nm);
    return &out;
  }
  struct dirent *e = readdir((DIR *)dirp);
  if (!e) return NULL;
  memset(&out, 0, sizeof(out));
  out.d_ino = e->d_ino;
  out.d_reclen = sizeof(out);
  out.d_type = e->d_type;
  snprintf(out.d_name, sizeof(out.d_name), "%s", e->d_name);
  return &out;
}

// ---------------------------------------------------------------------------
// locale: ignore the locale argument and use the C-locale versions
// ---------------------------------------------------------------------------

void *newlocale_fake(int mask, const char *locale, void *base) { (void)mask; (void)locale; (void)base; return (void *)1; }
void freelocale_fake(void *loc) { (void)loc; }
void *uselocale_fake(void *loc) { (void)loc; return (void *)1; }

#define WRAP_ISW_L(fn) int fn##_l_fake(int wc, void *loc) { (void)loc; return fn(wc); }
WRAP_ISW_L(iswalpha) WRAP_ISW_L(iswblank) WRAP_ISW_L(iswcntrl) WRAP_ISW_L(iswdigit)
WRAP_ISW_L(iswlower) WRAP_ISW_L(iswprint) WRAP_ISW_L(iswpunct) WRAP_ISW_L(iswspace)
WRAP_ISW_L(iswupper) WRAP_ISW_L(iswxdigit) WRAP_ISW_L(towlower) WRAP_ISW_L(towupper)

int strcoll_l_fake(const char *a, const char *b, void *loc) { (void)loc; return strcoll(a, b); }
size_t strxfrm_l_fake(char *dst, const char *src, size_t n, void *loc) { (void)loc; return strxfrm(dst, src, n); }
size_t strftime_l_fake(char *s, size_t max, const char *fmt, const void *tm, void *loc) { (void)loc; return strftime(s, max, fmt, (const struct tm *)tm); }
long double strtold_l_fake(const char *s, char **end, void *loc) { (void)loc; return strtold(s, end); }
long long strtoll_l_fake(const char *s, char **end, int base, void *loc) { (void)loc; return strtoll(s, end, base); }
unsigned long long strtoull_l_fake(const char *s, char **end, int base, void *loc) { (void)loc; return strtoull(s, end, base); }
int wcscoll_l_fake(const wchar_t *a, const wchar_t *b, void *loc) { (void)loc; return wcscoll(a, b); }
size_t wcsxfrm_l_fake(wchar_t *dst, const wchar_t *src, size_t n, void *loc) { (void)loc; return wcsxfrm(dst, src, n); }

size_t mbsnrtowcs_fake(wchar_t *dst, const char **src, size_t nms, size_t len, void *ps) {
  (void)ps;
  size_t i = 0; const char *s = *src;
  while (i < nms && s[i] && (!dst || i < len)) { if (dst) dst[i] = (unsigned char)s[i]; i++; }
  if (dst && i < len) { dst[i] = 0; *src = NULL; }
  return i;
}
size_t wcsnrtombs_fake(char *dst, const wchar_t **src, size_t nwc, size_t len, void *ps) {
  (void)ps;
  size_t i = 0; const wchar_t *s = *src;
  while (i < nwc && s[i] && (!dst || i < len)) { if (dst) dst[i] = (char)s[i]; i++; }
  if (dst && i < len) { dst[i] = 0; *src = NULL; }
  return i;
}

// ---------------------------------------------------------------------------
// memory
// ---------------------------------------------------------------------------

int posix_memalign_fake(void **out, size_t align, size_t size) {
  void *p = memalign(align, size);
  if (!p) return ENOMEM;
  *out = p;
  return 0;
}

// --- anonymous mmap arena (page-granular; supports sub-range munmap) ----------
//
// Switch has no mmap. Unity reserves big *256MB-aligned* pools by over-mmapping a
// larger region then munmapping the unaligned head/tail to keep an aligned middle.
// A plain malloc/free-per-mmap frees the WHOLE block when the head is trimmed (the
// trim's addr == the registered base) and the kept aligned middle is then reused
// out from under the engine -> the TLSF allocator's free block reads back zeroed
// (next_free == NULL) and faults. So we manage a dedicated arena (carved 256MB-
// aligned in __libnx_initheap) with a per-page used-bitmap: mmap = find a free run
// of pages and mark them; munmap = clear exactly the pages of the sub-range. Big
// requests are handed back 256MB-aligned so Unity only ever trims the tail.
// File-backed maps (Unity streams BGM/SE this way) are served from the same arena.
// ------------------------------------------------------------------------------
extern void  *g_mmap_arena_base;   // set by __libnx_initheap (main.c)
extern size_t g_mmap_arena_size;
extern int    g_overcommit;        // 1 = alias-region on-demand commit
extern u64    g_alias_base, g_alias_size;

#define BIONIC_MAP_ANONYMOUS 0x20
#define BIONIC_MAP_FIXED     0x10
#define MMAP_PAGE       0x1000u
#define MMAP_BIG_ALIGN  MMAP_ARENA_ALIGN
/* Alignment Baselib_Memory_AllocatePages asks for after the libunity "region granularity
 * 256MB->64MB" patch. A reservation then looks like mmap(size + 64MB - 4KB). */
#ifndef MMAP_UNITY_ALIGN
#define MMAP_UNITY_ALIGN ((size_t)64 * 1024 * 1024)
#endif
/* Pages Unity keeps out of an over-map of `len` bytes: len = size + align - PAGE with
 * align == MMAP_UNITY_ALIGN. Any other length is NOT treated as an over-map (we then
 * assume the caller keeps all of it), so the "tail slot" trick below can never hand out
 * a slot that is smaller than what Unity will really use. */
static size_t mmap_overmap_kept_pages(size_t need_pages, size_t len) {
  const size_t ua = MMAP_UNITY_ALIGN / MMAP_PAGE;
  if (((len + MMAP_PAGE) % MMAP_UNITY_ALIGN) == 0 && len + MMAP_PAGE >= 2 * MMAP_UNITY_ALIGN) {
    /* #404: one 64 MB alignment unit of slack is not enough. #402 and #403 both
     * kept 256 MB of REAL memory for every 320 MB PROT_NONE reserve: #403
     * served 6 from the OC windows and spilled 3 to mmap_fallback, i.e. 768 MB
     * of newlib gone before the first scene, and the run then stopped dead on
     * the 105 MB libil2cpp.so file map ([mmap] 102 MB -> 0x0, heap 1647 MB with
     * ~33 MB free). Two units drop the kept block to 192 MB, rounded UP to the
     * 64 MB alignment so an OC window still packs three per 640 MB hole
     * (#403: 640/576/512/64 MB holes -> 8 slots instead of 6, so only one
     * reserve spills and that one now costs 192 MB instead of 256 MB).
     * The 128 MB phantom tail is never committed by this engine: every
     * [oc371] commit in runs/b402 and runs/b403 is a <= 1 MB run inside the
     * first ~80 MB of a reserve. */
    /* #405: #404 kept 192 MB and the run reached the engine's first scene, but
     * it then took a data abort INSIDE a reserve's own last 16 bytes:
     *     [xd] pc=0x729f953a1c (memcpy+0x1DC, ldp x8,x9,[x4,#-32])
     *          far=0x5dfbfffff0 esr=0x92000006  (translation fault, level 2)
     * 0x5dfbfffff0 is 16 bytes before 0x5dfc000000, and that is the END of the
     * 192 MB kept block reserved at 0x5df0000000 -- whose only committed part
     * was the 64 MB at its base ([oc371] #9 mprotect-rw len=67108864). The
     * engine copied ~464 bytes that ended at the boundary, so it read the tail
     * of a block we had promised but not backed. 1 unit of alignment slack
     * (kept 256) hides this only by luck; 2 units move the boundary onto a VA
     * the engine demonstrably reads. The kept split stays -- it is what got
     * #404 past the map that stopped #403 -- but oc_alloc_locked now commits a
     * 1 MB tail guard (OC_TAIL_GUARD_BYTES) for every slot it hands out, so a
     * boundary-crossing access reads zero pages instead of unmapped VA (which
     * is what Android would have given it). */
    /* #406: reserve exactly what Unity keeps. The wrapper length is
     *     len = size + ua - PAGE          (size = the block Unity will use)
     * so the real block is need_pages - ua/PAGE + 1 pages. #404/#405 kept
     * TWO units less (192 MB of a 256 MB block), which made consecutive
     * reserves OVERLAP by 64 MB: block N+1 was placed on block N's phantom
     * tail while Unity still believed it owned the whole 256 MB. #405 then
     * freed a pointer inside that overlap and read a page header the other
     * block had overwritten:
     *     [xd] pc=libunity.so+0x168c40c  ldxr x0,[x1]
     *          far=0x63b7ac8d60 esr=92000005
     * (Unity's allocator treats [ptr & ~0x3fff] as a page header and indexes
     * a 0x140-byte slot table from it; the header read back as 0x1C010AA0).
     * Aliased VA can never be made safe -- two live blocks would hand out
     * the same pages twice -- so the reservation now covers the real block
     * and blocks tile at `ua` instead of overlapping. */
    size_t keep = need_pages > ua ? need_pages - ua + 1 : 0;
    keep = ((keep + ua - 1) / ua) * ua;
    if (keep >= ua && keep < need_pages) return keep;
    return need_pages;
  }
  return need_pages;
}
#define MMAP_BIG_THRESH ((size_t)64 * 1024 * 1024)
#define BIONIC_PROT_NONE 0x0
#define BIONIC_PROT_READ  0x1
#define BIONIC_PROT_WRITE 0x2
#define BIONIC_MADV_DONTNEED 4

static uint8_t *mmap_arena;    // 256MB-aligned usable base (published last)
static size_t   mmap_usable;   // usable bytes
static size_t   mmap_pages;    // usable / page
static uint8_t *mmap_used;     // 1 byte/page bitmap: reserved (address space)
static uint8_t *mmap_committed;// 1 byte/page bitmap: physically committed (overcommit only)
static size_t   g_committed_pages;   // running count of committed pages
static size_t   g_commit_peak;       // high-water mark (pages)
static Mutex    g_mmap_lock;   // zero-init == valid unlocked libnx mutex

// --- overcommit commit/decommit (caller holds g_mmap_lock) -------------------
// svcMapPhysicalMemory zero-fills and draws from the freed physical limit; it
// FAILS on already-mapped pages, so we only ever commit pages we track as
// uncommitted, in contiguous runs. Out-of-physical is logged, not fatal.
static void arena_commit_locked(size_t first, size_t cnt) {
  size_t i = 0;
  while (i < cnt) {
    if (mmap_committed[first + i]) { i++; continue; }
    size_t run = 0;
    while (i + run < cnt && !mmap_committed[first + i + run]) run++;
    u64 a = (u64)(uintptr_t)(mmap_arena + (first + i) * MMAP_PAGE);
    Result rc = svcMapPhysicalMemory((void *)a, (u64)run * MMAP_PAGE);
    if (R_SUCCEEDED(rc)) {
      for (size_t k = 0; k < run; k++) mmap_committed[first + i + k] = 1;
      g_committed_pages += run;
      if (g_committed_pages > g_commit_peak) {
        size_t prev = g_commit_peak;
        g_commit_peak = g_committed_pages;
        if ((g_commit_peak >> 16) != (prev >> 16))   // new 256MB high-water mark
          debugPrintf("[mmap] committed peak %u MB (live %u MB)\n",
                      (unsigned)((g_commit_peak * MMAP_PAGE) >> 20),
                      (unsigned)((g_committed_pages * MMAP_PAGE) >> 20));
      }
    } else {
      debugPrintf("[mmap] COMMIT FAIL %u KB @ 0x%lx rc=0x%x (committed %u MB peak %u MB)\n",
                  (unsigned)((run * MMAP_PAGE) >> 10), (unsigned long)a, rc,
                  (unsigned)((g_committed_pages * MMAP_PAGE) >> 20),
                  (unsigned)((g_commit_peak * MMAP_PAGE) >> 20));
    }
    i += run ? run : 1;
  }
}

static void arena_decommit_locked(size_t first, size_t cnt) {
  size_t i = 0;
  while (i < cnt) {
    if (!mmap_committed[first + i]) { i++; continue; }
    size_t run = 0;
    while (i + run < cnt && mmap_committed[first + i + run]) run++;
    u64 a = (u64)(uintptr_t)(mmap_arena + (first + i) * MMAP_PAGE);
    if (R_SUCCEEDED(svcUnmapPhysicalMemory((void *)a, (u64)run * MMAP_PAGE))) {
      for (size_t k = 0; k < run; k++) mmap_committed[first + i + k] = 0;
      g_committed_pages -= run;
    }
    i += run ? run : 1;
  }
}

// translate [addr,addr+len) to a clamped page range within the arena; returns 0 if
// outside the arena (e.g. a newlib-fallback pointer), else 1 with *first/*cnt set.
static int arena_page_range(void *addr, size_t len, size_t *first, size_t *cnt) {
  if (!mmap_arena || (uint8_t *)addr < mmap_arena) return 0;
  size_t off = (uint8_t *)addr - mmap_arena;
  if (off >= mmap_usable) return 0;
  size_t f = off / MMAP_PAGE;
  size_t c = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (f + c > mmap_pages) c = mmap_pages - f;
  *first = f; *cnt = c;
  return 1;
}

// commit [addr,len) on demand (mprotect RW / anon mmap). no-op if not overcommit.
static void arena_commit_range(void *addr, size_t len) {
  if (!g_overcommit) return;
  size_t first, cnt;
  mutexLock(&g_mmap_lock);
  if (arena_page_range(addr, len, &first, &cnt)) arena_commit_locked(first, cnt);
  mutexUnlock(&g_mmap_lock);
}

// decommit [addr,len) (mprotect PROT_NONE / munmap). reclaims physical. Safe
// because re-use of a decommitted page goes through mprotect(RW) -> recommit.
static void arena_decommit_range(void *addr, size_t len) {
  if (!g_overcommit) return;
  size_t first, cnt;
  mutexLock(&g_mmap_lock);
  if (arena_page_range(addr, len, &first, &cnt)) arena_decommit_locked(first, cnt);
  mutexUnlock(&g_mmap_lock);
}

// madvise(MADV_DONTNEED): zero the committed pages but KEEP them committed. The
// Switch has no fault handler, so decommitting here would crash if the engine
// re-touches without an intervening mprotect(RW) (allowed on Linux). Zeroing
// preserves the "reads back as zero after DONTNEED" contract safely.
static void arena_dontneed_range(void *addr, size_t len) {
  if (!g_overcommit) return;
  size_t first, cnt;
  mutexLock(&g_mmap_lock);
  if (arena_page_range(addr, len, &first, &cnt)) {
    for (size_t i = 0; i < cnt; ) {
      if (!mmap_committed[first + i]) { i++; continue; }
      size_t run = 0;
      while (i + run < cnt && mmap_committed[first + i + run]) run++;
      memset(mmap_arena + (first + i) * MMAP_PAGE, 0, run * MMAP_PAGE);
      i += run;
    }
  }
  mutexUnlock(&g_mmap_lock);
}

// ===========================================================================
// Stack-region overcommit (OC) arena.
// Boot probe established: svcMapMemory can alias heap pages into the STACK
// region (the alias region is rejected, kernel err 0xdc01), and Unity reserves
// ~2.8GB of PROT_NONE blocks while committing only ~80MB via mprotect(RW) with
// ZERO decommits. So we satisfy the big PROT_NONE reservations from a cheap
// stack-region address window and alias a small bump-allocated heap commit-pool
// in on mprotect(RW). Tried BEFORE the heap-backed arena for big anon PROT_NONE
// maps; anything else (and overflow when the window fills) falls through to the
// heap-backed arena, so if OC setup fails the engine runs exactly as before.
// Because decommits are never observed, the pool is a no-reclaim bump allocator.
// ===========================================================================
#define OC_NWIN 6   /* was 2: extra stack-region holes can be added with oc_arena_add_window() */
#define OC_NOSRC 0xFFFFFFFFu
typedef struct {
  uint8_t  *base;               // window base (64MB-aligned)
  size_t    pages;              // size in pages
  uint8_t  *used;               // 1/page: reserved by an mmap
  uint8_t  *committed;          // 1/page: physically backed via svcMapMemory
  uint32_t *srcpg;              // 1/page: which pool page backs it (OC_NOSRC = none)
} OcWin;
static OcWin    oc_win[OC_NWIN];
static int      oc_nwin;        // 0 => OC disabled
static uint8_t *oc_pool;        // shared commit-pool base (heap, page-aligned)
static size_t   oc_pool_pages;  // pool capacity in pages
static size_t   oc_pool_bump;   // next never-used pool page (bump)
static uint32_t *oc_pool_next;  // free-list links, one per pool page
static uint32_t oc_pool_freehead = OC_NOSRC;   // recycled pool pages
static size_t   oc_pool_freecnt;
static size_t   oc_live_pages;  // committed pages (diagnostic)

// Called once from main() after the newlib heap exists. window = a reserved
// stack-region range; pool = a heap buffer. Returns 1 if OC is armed.
static int oc_add_window_locked(void *window, size_t bytes) {
  if (oc_nwin >= OC_NWIN || !window || !bytes) return 0;
  size_t wp = bytes / MMAP_PAGE;
  uint8_t *u = (uint8_t *)calloc(wp, 1);
  uint8_t *c = (uint8_t *)calloc(wp, 1);
  uint32_t *sp = (uint32_t *)malloc(wp * sizeof(uint32_t));
  if (!u || !c || !sp) { free(u); free(c); free(sp); return 0; }
  for (size_t k = 0; k < wp; k++) sp[k] = OC_NOSRC;
  oc_win[oc_nwin].base = (uint8_t *)window; oc_win[oc_nwin].pages = wp;
  oc_win[oc_nwin].used = u; oc_win[oc_nwin].committed = c;
  oc_win[oc_nwin].srcpg = sp;
  oc_nwin++;
  return 1;
}
int oc_arena_init(void *window, size_t window_bytes, void *pool, size_t pool_bytes) {
  if (!window || !pool || !window_bytes || !pool_bytes) return 0;
  mutexLock(&g_mmap_lock);
  int ok = oc_add_window_locked(window, window_bytes);
  if (ok) {
    oc_pool = (uint8_t *)pool; oc_pool_pages = pool_bytes / MMAP_PAGE;
    oc_pool_bump = 0; oc_live_pages = 0;
    oc_pool_next = (uint32_t *)malloc(oc_pool_pages * sizeof(uint32_t));
    oc_pool_freehead = OC_NOSRC; oc_pool_freecnt = 0;
    if (!oc_pool_next) ok = 0;   /* recycling is mandatory: without it the pool leaks */
  }
  mutexUnlock(&g_mmap_lock);
  return ok;
}
int oc_arena_add_window(void *window, size_t window_bytes) {   /* second hole */
  mutexLock(&g_mmap_lock);
  int ok = (oc_nwin > 0) && oc_add_window_locked(window, window_bytes);
  mutexUnlock(&g_mmap_lock);
  return ok;
}

static OcWin *oc_win_of(void *addr) {
  for (int w = 0; w < oc_nwin; w++)
    if ((uint8_t *)addr >= oc_win[w].base &&
        (uint8_t *)addr <  oc_win[w].base + oc_win[w].pages * MMAP_PAGE)
      return &oc_win[w];
  return NULL;
}
static int oc_contains(void *addr) { return oc_win_of(addr) != NULL; }

/* Build #157/#158: public managed-mmap-membership test for __wrap_free
 * (gpu_arena.c). The name is kept from #157; the predicate now covers
 * BOTH wrapper-managed mmap regions, because test #157 proved the same
 * crash on the second one: the frame-0 fullram crash is free() of a
 * managed-mmap pointer (region+0x10 -- OC window 0x47cc000010 in tests
 * #156, heap-backed mmap_arena 0x7984000010 in test #157 after "OC
 * window full"): newlib's chunk walk reads the region's asset bytes at
 * chunk+8 as a "size" (0x1000000f0000003e, seen 7x) and faults on the
 * wild next chunk. The GPU-arena guard in __wrap_free cannot catch
 * this -- it checks arena ownership, not mmap regions -- so the free
 * path needs its own managed-mmap test.
 * Lock-free by design: __wrap_free runs under unknown lock states --
 * oc_add_window_locked's own failure path calls free() while holding
 * g_mmap_lock, so taking that lock here could deadlock. The window
 * table is append-only with oc_nwin published last (each entry is
 * fully filled before the increment), so a lock-free scan sees only
 * complete entries; at worst it misses a window added concurrently,
 * which only falls back to today's behavior. The mmap_arena pair is
 * likewise safe: mmap_arena_init_locked publishes mmap_usable before
 * mmap_arena, so a non-NULL base implies the size is already set. */
static int fb_owned_region(void *addr);   /* #335: mmap_fallback block test */

int oc_ptr_is_oc(void *addr) {
  if (!addr) return 0;
  if (oc_contains(addr)) return 1;
  if (mmap_arena && (uint8_t *)addr >= mmap_arena &&
      (uint8_t *)addr < mmap_arena + mmap_usable) return 1;
  /* Build #335: mmap_fallback serves Baselib reserves with memalign() from the
   * newlib heap, so a fallback block IS a newlib chunk -- but every managed
   * allocation carved out of it is an INTERIOR pointer. Test #334 died in
   * newlib's chunk walk freeing 0x55b81551f0, 1.4 MB inside the 256 MB fallback
   * block created by "[mmap] fallback 327676 KB -> 0x55b8000000": the bytes at
   * p-8 are payload (head 0xc02, bit1 set), so _free_r computed the next chunk
   * as 0x55b8155de2 and faulted reading 0x00210055b8155dea (esr 0x92000004).
   * Treat a fallback block like the other managed regions: leak, never feed
   * newlib a pointer that is not its own chunk. */
  return fb_owned_region(addr);
}

/* Build #126: phantom tails. An over-map request (320 MB for a 256 MB block)
 * is now served by reserving ONLY the pages the game keeps; the alignment
 * slack behind the kept block is recorded here instead of consuming window
 * VA. Baselib munmaps that slack immediately after the reserve; when the
 * trim arrives, oc_free_locked/mprotect_fake match it against this table
 * and treat it as a no-op, so the trim can never clear bitmap pages of a
 * newer reservation that reused the slack VA in the meantime. Entries are
 * dropped when their trim is consumed; a full table falls back to the old
 * full-length reservation for that request. */
#define OC_PHANTOM_MAX 32
static struct { uint8_t *base; size_t len; } oc_phantom_tab[OC_PHANTOM_MAX];
static int oc_phantom_add(uint8_t *base, size_t len) {
  for (int i = 0; i < OC_PHANTOM_MAX; i++)
    if (!oc_phantom_tab[i].len) {
      oc_phantom_tab[i].base = base; oc_phantom_tab[i].len = len;
      debugPrintf("[oc126] phantom tail %p +%zu MB (slot %d)\n",
                  (void *)base, len >> 20, i);
      return 1;
    }
  return 0;
}
/* 1 if [addr, addr+len) is (the bulk of) a live phantom tail. Baselib's
 * tail trim starts one page before our phantom span (its kept block is one
 * page shorter than the wrapper's kept count) and ends at most at the
 * span end. With consume=1 the entry is dropped once the trim reaches the
 * span end. A munmap swallowed by this match can only ever leak VA (if a
 * newer reservation had reused the slack), never free a live page. */
static int oc_phantom_match(void *addr, size_t len, int consume) {
  uint8_t *a = (uint8_t *)addr, *e = a + len;
  for (int i = 0; i < OC_PHANTOM_MAX; i++) {
    if (!oc_phantom_tab[i].len) continue;
    uint8_t *pb = oc_phantom_tab[i].base, *pe = pb + oc_phantom_tab[i].len;
    if (a >= pb - MMAP_PAGE && a < pe && e <= pe) {
      if (consume && e >= pe - MMAP_PAGE) oc_phantom_tab[i].len = 0;
      return 1;
    }
  }
  return 0;
}

/* Build #288: big-mmap census (Unity Dynamic Heap class: anon PROT_NONE,
 * length >= MMAP_BIG_THRESH). Lossless atomic counters -- the mmap path runs
 * on several threads; reported once at the first oc125 alloc fail, next to
 * the window map. */
static unsigned g_c288_req, g_c288_oc, g_c288_arena, g_c288_fb, g_c288_null;

/* Build #413: budget for over-map reserves served from the heap fallback when no
 * OC window has a 256 MB slot left (see the [oc413] block in mmap_fake). 1024 MB
 * = four 256 MB blocks on top of the five to six the windows hold, and it keeps
 * the newlib heap below the ~1.8 GB point where #402's fallback ran dry.
 * #414: the budget is charged the REAL block size (256 MB), not the request
 * length (319 MB). #413 charged `length >> 20`, so three fallbacks used 957 MB
 * and the fourth -- the 9th 256 MB reserve of the run -- was refused at
 * 957/1024 MB even though only 768 MB of heap were really held. Unity then
 * printed "System out of memory!" at 256B and faulted at libunity+0xcedaa0.
 * #413 demand was 9 x 256 MB reserves + 3 x 64 MB: 5+3 served, the 9th failed.
 * #425: 1024 -> 1280 MB (five 256 MB blocks). #424 asked for TEN 256 MB reserves
 * (5 window + 4 fallback = 1024 MB, budget exactly full), so the 10th got
 * `[oc413] ... over heap-fallback budget (1024/1024 MB) -> MAP_FAILED` and Unity
 * printed "Could not allocate memory: System out of memory!" at 176 B and then
 * wrote through a NULL storage pointer. The budget was the only thing that
 * refused: newlib's arena was at `heap=1833/13 MB` with ~950 MB of brk room left
 * below the 2800 MB fake_heap_end, so a fifth 256 MB block (real heap pages) is
 * affordable. Keep the cap at 5 blocks and watch `brk-room` in the [oc413] line:
 * if it drops near zero, the fallback must go back down, not up. */
#ifndef OC413_FALLBACK_MAX_MB
#define OC413_FALLBACK_MAX_MB 1280u
#endif
static unsigned g_oc413_fb_blocks, g_oc413_fb_mb;

static int c288_qual(size_t length, int prot, int flags) {
  return length >= MMAP_BIG_THRESH && (flags & BIONIC_MAP_ANONYMOUS) &&
         prot == BIONIC_PROT_NONE;
}

/* ---------------------------------------------------------------------------
 * Build #371: who zeroes the registry?
 *
 * #370 (reg365.log) shows the message registry losing a PREFIX while it is
 * being filled: count=48 with 32 leading NULLs, then count=68 with 64 leading
 * NULLs -- entries appended between those samples survive, so a page holding
 * live pointers was written with zeros twice. Its array is inside an OC
 * window (0x4158231010 in the "[mmap] 319 MB -> [OC reserve]" block), and no
 * log in runs/ has a single "[mmap] MAP_FIXED" line, so mmap_fake's
 * `memset(addr,0,length)` on the FIXED path never runs.
 *
 * Every remaining zeroing site is here, in the OC arena:
 *   - oc_map_fresh_locked memsets each page it maps via svcMapMemory;
 *   - oc_decommit_locked really unmaps pages on mprotect(PROT_NONE), so a
 *     later re-commit starts from zeros (Linux' PROT_NONE keeps contents);
 *   - oc_free_locked decommits a munmap'ed block before clearing its bits.
 * This logs those events (bounded) and flags any that touch the registry data
 * range the sampler in main.c publishes in nx371_reg_base/nx371_reg_len.
 * ------------------------------------------------------------------------- */
extern volatile uintptr_t nx371_reg_base, nx371_reg_len;
static uintptr_t oc371_reg(void) { return (uintptr_t)nx371_reg_base; }
static int oc371_hits_reg(uintptr_t a, size_t n) {
  uintptr_t r = oc371_reg();
  size_t rl = (size_t)nx371_reg_len;
  if (!r || !n) return 0;
  if (rl < 8) rl = 8;
  return a < r + rl && a + n > r;
}
static void oc371_event(const char *tag, uintptr_t a, size_t n, unsigned prot,
                        void *caller) {
  static unsigned ev_n = 0;
  static unsigned skipped = 0;
  if (ev_n >= 240) {
    if (skipped++ < 1) debugPrintf("[oc371] event log full (240 lines) -- further events dropped\n");
    return;
  }
  ev_n++;
  debugPrintf("[oc371] #%u %s addr=0x%llx len=%zu prot=0x%x caller=%p reg=0x%llx%s\n",
              ev_n, tag, (unsigned long long)a, n, prot, caller,
              (unsigned long long)oc371_reg(),
              oc371_hits_reg(a, n) ? "  ** REGISTRY **" : "");
}

/* gpu_arena.c: heap headroom (287) + top m145 caller (288) for the census line. */
extern void mem287_heap_mb(unsigned *used_mb, unsigned *free_mb);
extern void mem340_heap_detail(unsigned *ordblks, unsigned *keepcost_kb);   /* #340 */
extern uintptr_t mem288_top_caller(unsigned *n, unsigned *live_mb, unsigned *max1_mb);

// Reserve address space in the OC window. Mirrors mmap_arena_alloc_locked's
// 256MB-aligned tail-overflow so Unity's 511MB over-map nets one 256MB slot.
// caller holds g_mmap_lock.
static int oc_commit_locked(void *addr, size_t len);   /* #405: defined below */

/* Build #405: pages at the tail of a reservation that are committed up front.
 * The engine commits 64 MB regions lazily (mprotect-rw), so every page past
 * the region it actually asked for is unbacked VA -- but a memcpy that ends on
 * the block boundary reads the last bytes of the block anyway (#404: 464 bytes
 * ending at 0x5dfc000000, fault at 0x5dfbfffff0). One page would cover that
 * fault; 1 MB covers any chunk size the engine uses for its boundary copies at
 * a cost of at most 1 MB per reserve. Returns pages that could not be backed. */
#ifndef OC_TAIL_GUARD_BYTES
#define OC_TAIL_GUARD_BYTES ((size_t)1 << 20)
#endif
static int oc_tail_guard_locked(OcWin *W, size_t first, size_t pages) {
  size_t g = OC_TAIL_GUARD_BYTES / MMAP_PAGE;
  if (!g) return 0;
  if (g > pages) g = pages;
  size_t at = first + pages - g;
  int failed = oc_commit_locked(W->base + at * MMAP_PAGE, g * MMAP_PAGE);
  static unsigned n = 0;
  if (n < 24) {
    n++;
    debugPrintf("[oc405] tail guard %u KB @ %p..%p of a %u MB block %s\n",
                (unsigned)((g * MMAP_PAGE) >> 10), W->base + at * MMAP_PAGE,
                W->base + (first + pages) * MMAP_PAGE,
                (unsigned)((pages * MMAP_PAGE) >> 20), failed ? "FAILED" : "ok");
  }
  return failed;
}

static void *oc_alloc_locked(size_t len, size_t *got) {
  *got = 0;
  size_t need = (len + MMAP_PAGE - 1) / MMAP_PAGE; if (!need) need = 1;
  const size_t step = MMAP_BIG_ALIGN / MMAP_PAGE;
  /* 2026-10-14: was `need > step ? need - step : need` (assumed a 256MB alignment slack, so a
   * 319MB over-map "kept" only 64MB and a 100MB tail hole was accepted for a 256MB block). */
  size_t kept = mmap_overmap_kept_pages(need, len);
  /* Build #126: for an over-map-signature request, pass 1 reserves only the
   * kept pages (320 MB request -> 256 MB reserved); the 64 MB slack becomes
   * a phantom tail (see above). Non-over-map requests are unchanged. */
  size_t p1_need = (kept < need) ? kept : need;
  for (int w = 0; w < oc_nwin; w++) {                          // pass 1
    OcWin *W = &oc_win[w];
    for (size_t i = 0; i + p1_need <= W->pages; i += step) {
      size_t run = 0; while (run < p1_need && !W->used[i + run]) run++;
      if (run == p1_need) {
        /* #405: never hand out a block whose last bytes are unmapped VA. */
        if (oc_tail_guard_locked(W, i, p1_need)) continue;
        if (p1_need < need &&
            !oc_phantom_add(W->base + (i + p1_need) * MMAP_PAGE,
                            (need - p1_need) * MMAP_PAGE)) {
          /* phantom table full: reserve the full over-map the old way */
          if (i + need > W->pages) continue;
          size_t frun = 0; while (frun < need && !W->used[i + frun]) frun++;
          if (frun < need) continue;
          if (oc_tail_guard_locked(W, i, need)) continue;
          for (size_t k = 0; k < need; k++) W->used[i + k] = 1;
          *got = need * MMAP_PAGE; return W->base + i * MMAP_PAGE;
        }
        for (size_t k = 0; k < p1_need; k++) W->used[i + k] = 1;
        *got = p1_need * MMAP_PAGE; return W->base + i * MMAP_PAGE;      }
    }
  }
  for (int w = 0; w < oc_nwin; w++) {                          // pass 2: tail slot
    OcWin *W = &oc_win[w];
    for (size_t i = 0; i < W->pages; i += step) {
      if (i + need <= W->pages) continue;
      size_t avail = W->pages - i; if (avail < kept) continue;
      size_t run = 0; while (run < avail && !W->used[i + run]) run++;
      if (run == avail) {
        if (oc_tail_guard_locked(W, i, avail)) continue;   /* #405 */
        for (size_t k = 0; k < avail; k++) W->used[i + k] = 1;
        *got = avail * MMAP_PAGE; return W->base + i * MMAP_PAGE;
      }
    }
  }
  /* Build #125 diagnostic: on failure, dump per-window used + largest free
   * run so a log shows whether "full" means truly reserved out or merely
   * fragmented below the 320 MB over-map contiguity this caller needs. */
  {
    static unsigned alloc_fail_n = 0;
    if (alloc_fail_n++ < 24) {
      char buf[512]; int o = 0;
      size_t tot_used = 0;
      o += snprintf(buf + o, sizeof(buf) - o,
                    "[oc125] alloc fail #%u %zu MB:", alloc_fail_n,
                    (need * MMAP_PAGE) >> 20);
      for (int w = 0; w < oc_nwin && o < (int)sizeof(buf) - 64; w++) {
        OcWin *W = &oc_win[w];
        size_t u = 0, best = 0, cur = 0;
        for (size_t i = 0; i < W->pages; i++) {
          if (W->used[i]) { u++; cur = 0; }
          else { cur++; if (cur > best) best = cur; }
        }
        tot_used += u;
        o += snprintf(buf + o, sizeof(buf) - o,
                      " w%d used %zu/%zu MB maxrun %zu MB |",
                      w, (u * MMAP_PAGE) >> 20, (W->pages * MMAP_PAGE) >> 20,
                      (best * MMAP_PAGE) >> 20);
      }
      debugPrintf("%s reserved-total %zu MB committed %zu MB\n", buf,
                  (tot_used * MMAP_PAGE) >> 20,
                  (oc_live_pages * MMAP_PAGE) >> 20);
      if (alloc_fail_n == 1) {
        /* [census288] First alloc fail: report the big-mmap census + heap +
         * top caller next to the window map, so the failure's context sits
         * in one place. (alloc_fail_n was already incremented above.) */
        unsigned hu = 0, hf = 0, tn = 0, tl = 0, tm = 0;
        mem287_heap_mb(&hu, &hf);
        uintptr_t tc = mem288_top_caller(&tn, &tl, &tm);
        debugPrintf("[census288] big-mmap req=%u oc=%u arena=%u fb=%u null=%u | heap=%u/%u MB topcaller=%p n=%u live=%u MB max1=%u MB\n",
                    __atomic_load_n(&g_c288_req, __ATOMIC_RELAXED),
                    __atomic_load_n(&g_c288_oc, __ATOMIC_RELAXED),
                    __atomic_load_n(&g_c288_arena, __ATOMIC_RELAXED),
                    __atomic_load_n(&g_c288_fb, __ATOMIC_RELAXED),
                    __atomic_load_n(&g_c288_null, __ATOMIC_RELAXED),
                    hu, hf, (void *)tc, tn, tl, tm);
      }
    }
  }
  return NULL;
}

/* Build #130: map [first, first+run) of window W from fresh bump-pool pages.
 * Test #129 crashed because a svcMapMemory failure here was logged and then
 * IGNORED -- the mprotect that asked for the commit still returned success,
 * so the engine wrote into unmapped VA and took a data abort on first touch
 * (dst=0x2c001000, run=1565 pages, rc=0xd401 InvalidSize; the first such
 * failure in any recorded boot). A failed run is now split and retried, so
 * a range-level rejection can still place every placeable page; a page
 * that fails on its own is counted in *failed (its pool page is leaked,
 * never offered for a different destination) and the caller fails the
 * mprotect with ENOMEM instead of leaving the range silently unbacked.
 * The failing dst/src/rc and the kernel state of the destination are
 * logged so a recurrence names the real precondition. Returns pages
 * mapped. Caller holds g_mmap_lock. */
static size_t oc_map_fresh_locked(OcWin *W, size_t first, size_t run, size_t *failed) {
  if (!run) return 0;
  if (oc_pool_bump + run > oc_pool_pages) { *failed += run; return 0; }
  uint32_t srcpg = (uint32_t)oc_pool_bump;
  void *dst = W->base + first * MMAP_PAGE;
  void *src = oc_pool + (size_t)srcpg * MMAP_PAGE;
  Result rc = svcMapMemory(dst, src, (u64)run * MMAP_PAGE);
  if (R_FAILED(rc)) {
    static unsigned fail_n = 0;
    if (fail_n < 8) {
      MemoryInfo mi; u32 pi;
      Result qrc = svcQueryMemory(&mi, &pi, (u64)(uintptr_t)dst);
      debugPrintf("[oc130] svcMapMemory FAIL dst=%p src=%p run=%zu rc=0x%x | query rc=0x%x type=0x%x span=%llu MB (fail #%u)\n",
                  dst, src, run, rc, qrc, mi.type,
                  (unsigned long long)(mi.size >> 20), fail_n + 1);
    }
    fail_n++;
    if (run == 1) {
      *failed += 1;
      oc_pool_bump++;   /* leak the source page: never offer it elsewhere */
      return 0;
    }
    size_t half = run / 2;
    return oc_map_fresh_locked(W, first, half, failed) +
           oc_map_fresh_locked(W, first + half, run - half, failed);
  }
  memset(dst, 0, run * MMAP_PAGE);   // freshly committed anon must read as zero
  /* #371: this memset is the only place a whole OC page range is cleared. */
  oc371_event("freshmemset", (uintptr_t)dst, run * MMAP_PAGE, 0, NULL);
  for (size_t k = 0; k < run; k++) {
    W->committed[first + k] = 1;
    W->srcpg[first + k] = srcpg + (uint32_t)k;
  }
  oc_pool_bump += run;
  oc_live_pages += run;
  if (((oc_live_pages * MMAP_PAGE) >> 24) != (((oc_live_pages - run) * MMAP_PAGE) >> 24))
    debugPrintf("[oc] committed %zu MB (pool %zu/%zu MB, recycled %zu MB free)\n",
                (oc_live_pages * MMAP_PAGE) >> 20,
                (oc_pool_bump * MMAP_PAGE) >> 20, (oc_pool_pages * MMAP_PAGE) >> 20,
                (oc_pool_freecnt * MMAP_PAGE) >> 20);
  return run;
}

// Commit [addr,len): alias contiguous bump-pool runs into the reserved OC range
// via svcMapMemory (which remaps the pool source away -- we only access via the
// OC address). Already-committed pages are skipped. Build #130: returns the
// number of pages that could NOT be committed (0 = full success); the old
// void version swallowed both svcMapMemory failures and pool exhaustion.
// caller holds g_mmap_lock.
static int oc_commit_locked(void *addr, size_t len) {
  OcWin *W = oc_win_of(addr);
  if (!W) return 0;
  size_t first = ((uint8_t *)addr - W->base) / MMAP_PAGE;
  size_t cnt   = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (first + cnt > W->pages) cnt = W->pages - first;
  /* #371: a commit range that is already committed is skipped page by page,
   * so it cannot zero live data; log it anyway because the accounted state is
   * what a later decommit/re-commit decision depends on. */
  { size_t part = 0;
    for (size_t k = 0; k < cnt; k++) if (W->committed[first + k]) part++;
    if (part && (part == cnt || oc371_hits_reg((uintptr_t)addr, len)))
      oc371_event(part == cnt ? "commit-all-live" : "commit-partly-live",
                  (uintptr_t)addr, len, (unsigned)part, NULL);
  }
  size_t failed = 0;
  size_t i = 0;
  while (i < cnt) {
    if (W->committed[first + i]) { i++; continue; }
    size_t run = 0;
    while (i + run < cnt && !W->committed[first + i + run]) run++;
    if (oc_pool_bump + run > oc_pool_pages && oc_pool_freecnt == 0) {
      /* not enough never-used pages and nothing recycled */
      debugPrintf("[oc] commit-pool EXHAUSTED: need %zu pages, %zu bump + %zu free "
                  "(live %zu MB)\n", run, oc_pool_pages - oc_pool_bump,
                  oc_pool_freecnt, (oc_live_pages * MMAP_PAGE) >> 20);
      failed += run;
      break;
    }
    if (run == 1 && oc_pool_freehead != OC_NOSRC) {
      /* recycled page: sources are not contiguous, one at a time (as before) */
      uint32_t srcpg = oc_pool_freehead;
      oc_pool_freehead = oc_pool_next[srcpg];
      oc_pool_freecnt--;
      void *dst = W->base + (first + i) * MMAP_PAGE;
      void *src = oc_pool + (size_t)srcpg * MMAP_PAGE;
      Result rc = svcMapMemory(dst, src, (u64)MMAP_PAGE);
      if (R_FAILED(rc)) {
        debugPrintf("[oc130] svcMapMemory FAIL (recycled) dst=%p src=%p rc=0x%x\n",
                    dst, src, rc);
        oc_pool_next[srcpg] = oc_pool_freehead; oc_pool_freehead = srcpg; oc_pool_freecnt++;
        failed++;
        i++;
        continue;
      }
      memset(dst, 0, MMAP_PAGE);
      W->committed[first + i] = 1;
      W->srcpg[first + i] = srcpg;
      oc_live_pages++;
      i++;
      continue;
    }
    if (oc_pool_bump + run > oc_pool_pages) {
      /* bump fits only part of the run (recycled pages exist but the old
       * one-at-a-time degradation no longer applies to a multi-page run):
       * map what fits and count the rest as failed. */
      size_t fit = oc_pool_pages - oc_pool_bump;
      if (fit) oc_map_fresh_locked(W, first + i, fit, &failed);
      failed += run - fit;
      i += run;
      continue;
    }
    oc_map_fresh_locked(W, first + i, run, &failed);
    i += run;
  }
  return (int)failed;
}

// munmap of an OC range: reclaim only UNCOMMITTED pages (the tail-overflow slack
// Unity trims after each over-map). Committed pages stay reserved+mapped (a small
// bounded leak) so a later reservation can't collide with a live alias.
/* Unmap committed pages and hand their pool pages back for reuse. */
static void oc_decommit_locked(void *addr, size_t len) {
  OcWin *W = oc_win_of(addr);
  if (!W || !oc_pool_next) return;
  /* #371: discards the page contents (Linux PROT_NONE would keep them). */
  oc371_event("decommit", (uintptr_t)addr, len, 0, NULL);
  size_t off   = (size_t)((uint8_t *)addr - W->base);
  size_t first = (off + MMAP_PAGE - 1) / MMAP_PAGE;   /* partial head page stays */
  size_t lastx = (off + len) / MMAP_PAGE;
  if (lastx > W->pages) lastx = W->pages;
  size_t i = first;
  while (i < lastx) {
    if (!W->committed[i]) { i++; continue; }
    size_t run = 1;                                   /* batch contiguous dst+src */
    while (i + run < lastx && W->committed[i + run] &&
           W->srcpg[i + run] == W->srcpg[i] + run) run++;
    void *dst = W->base + i * MMAP_PAGE;
    void *src = oc_pool + (size_t)W->srcpg[i] * MMAP_PAGE;
    Result urc = svcUnmapMemory(dst, src, (u64)run * MMAP_PAGE);
    if (R_SUCCEEDED(urc)) {
      for (size_t k = 0; k < run; k++) {
        uint32_t sp = W->srcpg[i + k];
        oc_pool_next[sp] = oc_pool_freehead; oc_pool_freehead = sp; oc_pool_freecnt++;
        W->committed[i + k] = 0; W->srcpg[i + k] = OC_NOSRC;
        if (oc_live_pages) oc_live_pages--;
      }
    } else {
      /* Build #125 diagnostic: decommit failures were silently swallowed --
       * a failed unmap leaves the pages committed AND the VA reserved
       * forever, which is one candidate mechanism for the reserve churn
       * OOM seen in tests #123/#124. Log the first few verbatim. */
      static unsigned unmap_fail_n = 0;
      if (unmap_fail_n++ < 12)
        debugPrintf("[oc125] svcUnmapMemory FAIL dst=%p src=%p run=%zu pages rc=0x%x (fail #%u)\n",
                    dst, src, run, urc, unmap_fail_n);
    }
    i += run;
  }
}
/* Build #125 diagnostic counters: does the game actually release its kept
 * 256 MB blocks via munmap, and does oc_free hand the VA back? */
static size_t   g_oc125_freed_pages  = 0;   /* VA pages returned to free pool */
static size_t   g_oc125_zombie_pages = 0;   /* pages still committed post-free */
static unsigned g_oc125_free_calls   = 0;
static void oc_free_locked(void *addr, size_t len) {
  /* Build #126: a munmap that is a phantom tail trim is a no-op -- the VA
   * was never bitmap-reserved, and clearing bits here could free pages of
   * a newer reservation that reused the slack. */
  if (oc_phantom_match(addr, len, 1)) {
    static unsigned ph_n = 0;
    if (ph_n++ < 12)
      debugPrintf("[oc126] phantom trim no-op %p +%zu KB\n", addr, len >> 10);
    return;
  }
  OcWin *W = oc_win_of(addr);
  if (!W) return;
  size_t first = ((uint8_t *)addr - W->base) / MMAP_PAGE;
  size_t cnt   = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (first + cnt > W->pages) cnt = W->pages - first;
  size_t was_used = 0, was_comm = 0;
  /* #371: a munmap of an OC range hands committed pages back to the pool. */
  oc371_event("munmap-oc", (uintptr_t)addr, len, 0, NULL);
  for (size_t i = 0; i < cnt; i++) {
    if (W->used[first + i]) was_used++;
    if (W->committed[first + i]) was_comm++;
  }
  oc_decommit_locked(addr, cnt * MMAP_PAGE);   /* recycle the backing pages */
  for (size_t i = 0; i < cnt; i++)
    if (!W->committed[first + i]) W->used[first + i] = 0;
  size_t still_used = 0, still_comm = 0;
  for (size_t i = 0; i < cnt; i++) {
    if (W->used[first + i]) still_used++;
    if (W->committed[first + i]) still_comm++;
  }
  size_t freed = was_used - still_used;
  g_oc125_freed_pages  += freed;
  g_oc125_zombie_pages += still_comm;
  g_oc125_free_calls++;
  if (still_comm || (g_oc125_free_calls % 16) == 0)
    debugPrintf("[oc125] free #%u %p +%zu MB: was-committed %zu MB, freed %zu MB, "
                "zombie +%zu MB (cum freed %zu MB, cum zombie %zu MB)\n",
                g_oc125_free_calls, addr, (cnt * MMAP_PAGE) >> 20,
                (was_comm * MMAP_PAGE) >> 20, (freed * MMAP_PAGE) >> 20,
                (still_comm * MMAP_PAGE) >> 20,
                (g_oc125_freed_pages * MMAP_PAGE) >> 20,
                (g_oc125_zombie_pages * MMAP_PAGE) >> 20);
}

// caller holds g_mmap_lock
static void mmap_arena_init_locked(void) {
  if (mmap_arena) return;
  /* Build #291: the dedicated arena is disabled (MMAP_ARENA_RESERVE 0 in
   * config.h -- the census proved it serves NOTHING, arena=0 in #289/#290).
   * Do NOT fall through to the 768 MB memalign fallback below: that would
   * spend ~1 GB of newlib heap to replace a 64 MB arena. Leave the arena
   * disabled (mmap_arena NULL, mmap_pages 0); mmap_arena_alloc_locked then
   * returns NULL for every request and mmap_fake routes it to
   * mmap_fallback (newlib memalign per request, table 4096 entries).
   * The fallback branch below is kept intact for a one-line re-enable. */
  if (!g_mmap_arena_base) return;
  uint8_t *base; size_t usable;
  if (g_mmap_arena_base) {
    base   = (uint8_t *)g_mmap_arena_base;   // dedicated, already 256MB-aligned
    usable = g_mmap_arena_size;
  } else {
    // fallback (small heap / applet): memalign a modest arena (< 2GB newlib limit)
    const size_t want = (size_t)768 * 1024 * 1024 + MMAP_BIG_ALIGN;
    uint8_t *raw = memalign(MMAP_PAGE, want);
    if (!raw) fatal_error("mmap arena alloc (%u MB) failed", (unsigned)(want >> 20));
    base   = (uint8_t *)(((uintptr_t)raw + (MMAP_BIG_ALIGN - 1)) & ~(MMAP_BIG_ALIGN - 1));
    usable = (size_t)768 * 1024 * 1024;
  }
  size_t pages  = usable / MMAP_PAGE;
  uint8_t *used = (uint8_t *)calloc(pages, 1);
  if (!used) fatal_error("mmap bitmap alloc failed");
  if (g_overcommit) {
    mmap_committed = (uint8_t *)calloc(pages, 1);
    if (!mmap_committed) fatal_error("mmap commit-bitmap alloc failed");
  }
  mmap_usable = usable; mmap_pages = pages; mmap_used = used;
  mmap_arena  = base;   // publish last (alloc/free key off this)
  debugPrintf("[mmap] arena: %u MB %s at %p\n", (unsigned)(usable >> 20),
              g_overcommit ? "virtual (alias, on-demand commit)" : "256MB-aligned heap-backed",
              base);
}

// caller holds g_mmap_lock.
// Returns the mapped base and writes the number of bytes ACTUALLY reserved
// (in-arena) to *got. For big alignment over-maps (Unity reserves block+align,
// then munmaps the unaligned head/tail), the request is much larger than the
// ~256MB block Unity actually keeps. Normally we reserve the whole over-map and
// let the tail-munmap give it back. But for the LAST 256MB slot the full over-map
// runs past the arena end, so a plain "need contiguous pages" search fails even
// though the kept block fits. In that case we reserve only [slot, arena_end) -- the
// kept block lives there; Unity's tail-munmap targets addresses beyond our arena
// and is a harmless no-op. This removes the transient peak so each block costs
// exactly its 256MB slot (floor(arena/256MB) blocks fit, no 2x headroom needed).
/* Build #289: mmap-arena spill census. Counts arena-sized requests (length <=
 * the arena) that the arena could not serve -- the demand the 192->64 MB arena
 * shrink pushes onto the newlib fallback. Big requests (> arena size) never
 * counted: they could not have fit even in an empty arena. Read by
 * mmap289_arena_stats() for the [mem150] line. */
static unsigned long g_c289_arena_spill;
static void *mmap_arena_alloc_locked(size_t len, size_t *got) {
  size_t need = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (!need) need = 1;
  if (len >= MMAP_BIG_THRESH) {
    const size_t step = MMAP_BIG_ALIGN / MMAP_PAGE;   // 256MB in pages
    size_t kept = mmap_overmap_kept_pages(need, len); // pages Unity actually keeps (see above)
    // pass 1: full over-map fits within the arena (normal case for all but the last slot)
    for (size_t i = 0; i + need <= mmap_pages; i += step) {
      size_t run = 0;
      while (run < need && !mmap_used[i + run]) run++;
      if (run == need) {
        for (size_t k = 0; k < need; k++) mmap_used[i + k] = 1;
        *got = need * MMAP_PAGE;
        return mmap_arena + i * MMAP_PAGE;
      }
    }
    // pass 2: tail slot -- the over-map would spill past the arena end, but the kept
    // block fits in [slot, arena_end). Reserve only that; the spill is trimmed away.
    for (size_t i = 0; i < mmap_pages; i += step) {
      if (i + need <= mmap_pages) continue;          // handled by pass 1
      size_t avail = mmap_pages - i;
      if (avail < kept) continue;                    // kept block wouldn't fit
      size_t run = 0;
      while (run < avail && !mmap_used[i + run]) run++;
      if (run == avail) {
        for (size_t k = 0; k < avail; k++) mmap_used[i + k] = 1;
        *got = avail * MMAP_PAGE;                     // only the in-arena portion
        return mmap_arena + i * MMAP_PAGE;
      }
    }
  } else {
    for (size_t i = 0; i + need <= mmap_pages; ) {
      size_t run = 0;
      while (run < need && !mmap_used[i + run]) run++;
      if (run == need) {
        for (size_t k = 0; k < need; k++) mmap_used[i + k] = 1;
        *got = need * MMAP_PAGE;
        return mmap_arena + i * MMAP_PAGE;
      }
      i += run + 1;
    }
  }
  *got = 0;
  return NULL;
}

static void mmap_arena_free(void *addr, size_t len) {
  if (!mmap_arena || (uint8_t *)addr < mmap_arena) return;
  size_t off = (uint8_t *)addr - mmap_arena;
  if (off >= mmap_usable) return;
  size_t first = off / MMAP_PAGE;
  size_t cnt   = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  mutexLock(&g_mmap_lock);
  for (size_t k = 0; k < cnt && first + k < mmap_pages; k++)
    mmap_used[first + k] = 0;
  mutexUnlock(&g_mmap_lock);
}

/* Build #289: mmap-arena usage snapshot for the [mem150] line (gpu_arena.c).
 * Counts reserved pages in the bitmap under g_mmap_lock; takes no other lock,
 * so mem150_gather must call it BEFORE taking gpua_lock/g_m145_lk (the
 * one-time calloc in mmap_arena_init_locked already nests g_m145_lk inside
 * g_mmap_lock -- the reverse nesting here would invert the order). */
void mmap289_arena_stats(unsigned *used_mb, unsigned *free_mb, unsigned *spill) {
  size_t used_pages = 0, total_pages = 0;
  mutexLock(&g_mmap_lock);
  if (mmap_used) {
    total_pages = mmap_pages;
    for (size_t i = 0; i < mmap_pages; i++) if (mmap_used[i]) used_pages++;
  }
  mutexUnlock(&g_mmap_lock);
  if (used_mb) *used_mb = (unsigned)((used_pages * MMAP_PAGE) >> 20);
  if (free_mb) *free_mb = (unsigned)(((total_pages - used_pages) * MMAP_PAGE) >> 20);
  if (spill) *spill = (unsigned)__atomic_load_n(&g_c289_arena_spill, __ATOMIC_RELAXED);
}

// ---------------------------------------------------------------------------
// Heap-backed fallback maps -- last resort when the OC windows and the arena are
// both full.
//
// 2026-10-14 FIX.  The old version handed each mmap to memalign() and free()d the
// WHOLE block on the first munmap whose address equalled the block base.  That is
// exactly what Baselib_Memory_AllocatePages does to every aligned reservation:
//     p = mmap(size + align - 4KB);   a = AlignUp(p, align);
//     munmap(p, a - p);               <- HEAD trim, addr == base  => whole block freed
//     munmap(a + size, tail);         <- TAIL trim
// Unity kept [a, a+size) while newlib handed the same bytes out again.  In debug.log
// four "fallback" maps (319/319/127/127 MB) all came back as 0x9469d6000, i.e. four
// Unity allocators owned the same region: zeroed TLSF free-list links and vtable
// pointers (the crashes at libunity+0x124400c / +0x1244014 / +0x122b004), and later a
// circular block list the main thread walks forever (libunity+0x122b1fc..0x122b218,
// "no frame progress").
//
// Rules now:
//  * a block stays allocated until EVERY page of it has been munmap'ed (page bitmap);
//  * big maps (>= MMAP_BIG_THRESH) are MMAP_UNITY_ALIGN-aligned, so Baselib has no head
//    to trim;
//  * a munmap'ed tail is handed back to newlib (realloc shrink, in place) so a 256MB
//    reservation only costs what Unity really keeps;
//  * MAP_FIXED on a fallback range is served in place.
// ---------------------------------------------------------------------------
#define MMAP_FALLBACK_MAX 4096
#ifndef MMAP_FB_SHRINK
#define MMAP_FB_SHRINK 0                      /* 2026-10-14: disabled for build #52.
                                                 realloc-shrink moved the block on hardware
                                                 (fatal in build #51 log). Keep the tail
                                                 allocated; wastes some RAM but safe. */
#endif
#define MMAP_FB_SHRINK_MIN ((size_t)1024 * 1024)   /* ignore smaller tails */

typedef struct {
  uint8_t  *ptr;    /* block start == address returned to the caller (memalign result) */
  size_t    len;    /* bytes still owned (page multiple; shrinks when a tail is released) */
  size_t    live;   /* pages not yet munmap'ed */
  uint32_t *dead;   /* 1 bit/page, set = munmap'ed; allocated at the first partial munmap */
} FbBlock;
static FbBlock g_fb[MMAP_FALLBACK_MAX];
static int     g_fb_n = 0;

/* Build #335: lock-free membership test for __wrap_free (oc_ptr_is_oc).
 * mmap_fallback fills a slot completely before publishing it in g_fb_n, so a
 * reader that loads g_fb_n once never inspects a half-written entry; a miss
 * just falls back to the previous behaviour. No lock: __wrap_free can run with
 * g_fb_lock held (mmap_fallback's own failure paths free while holding it). */
static int fb_owned_region(void *addr) {
  uintptr_t a = (uintptr_t)addr;
  int n = __atomic_load_n(&g_fb_n, __ATOMIC_ACQUIRE);
  for (int i = 0; i < n; i++) {
    uintptr_t b = (uintptr_t)g_fb[i].ptr;
    size_t l = g_fb[i].len;
    if (b && l && a >= b && a < b + l) return 1;
  }
  return 0;
}
static size_t  g_fb_bytes = 0;
static size_t  g_fb_peak = 0;
static Mutex   g_fb_lock;

/* Build #339: identical read-only file maps share their pages.
 * Test #338 (InputDevice bridge on) reached frame 205 and then died in ENOMEM on
 * two 52 MB maps. Its fallback ledger never shrank (blocks 34..42, 1241 -> 1505
 * MB) while showing sdmc:/switch/aota/libunity.so mapped SIX times (23556 KB
 * each) and sdmc:/switch/aota/libil2cpp.so TWICE (105115 KB each) -- always
 * PROT_READ, offset 0, length == file size. That is 360 MB of the same file
 * bytes held in RAM at once. Hand out the same pages for an identical
 * (dev, ino, offset, length) read-only file map and free them when the last
 * owner munmaps. */
#define FB_SHARE_MAX 24
#define FB_SHARE_MIN ((size_t)4 * 1024 * 1024)
typedef struct { uint8_t *ptr; uint64_t dev, ino, pathh; long off; size_t len; int refs; } FbShare;
static FbShare g_share[FB_SHARE_MAX];
static int     g_share_off;   /* set after a partial munmap on a shared block */

/* Build #395: (dev, ino) is NOT an identity on this port. fstat() of an fsdev
 * file reports st_dev=0 and st_ino=0 (see #394's own log:
 *   "[mmap] share hit 23556 KB dev=0 ino=0 off=0 -> 0x3d5e371000"),
 * so two DIFFERENT files of the same length and offset looked identical to
 * #339's share test and the second one silently got the first one's pages.
 * The opened path is the only identity we hold, so a mapping is shared only
 * when both maps come from descriptors whose recorded path hashes match (and a
 * descriptor with no recorded path is never shared). */
static uint64_t pathh395(int fd) {
  if (fd < 0 || fd >= FDPATH_MAX || !g_fdpath[fd][0]) return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  for (const unsigned char *p = (const unsigned char *)g_fdpath[fd]; *p; p++) {
    h ^= (uint64_t)*p; h *= 0x100000001b3ull;
  }
  return h ? h : 1;
}

/* caller holds g_fb_lock (or is single-threaded boot code). */
static FbShare *share_find(uint64_t dev, uint64_t ino, uint64_t pathh, long off, size_t len) {
  if (!pathh) return NULL;
  for (int i = 0; i < FB_SHARE_MAX; i++)
    if (g_share[i].ptr && g_share[i].refs > 0 && g_share[i].dev == dev &&
        g_share[i].ino == ino && g_share[i].pathh == pathh &&
        g_share[i].off == off && g_share[i].len == len)
      return &g_share[i];
  return NULL;
}
static FbShare *share_find_ptr(const void *p) {
  for (int i = 0; i < FB_SHARE_MAX; i++)
    if (g_share[i].ptr == p && g_share[i].refs > 0) return &g_share[i];
  return NULL;
}
static void share_add_locked(uint8_t *p, uint64_t dev, uint64_t ino, uint64_t pathh,
                             long off, size_t len) {
  if (!pathh) return;                    /* no recorded path: not shareable */
  for (int i = 0; i < FB_SHARE_MAX; i++)
    if (!g_share[i].ptr) {
      g_share[i].ptr = p; g_share[i].dev = dev; g_share[i].ino = ino;
      g_share[i].pathh = pathh;
      g_share[i].off = off; g_share[i].len = len; g_share[i].refs = 1;
      return;
    }
  debugPrintf("[mmap] share table full (%d): %p not shareable\n", FB_SHARE_MAX, p);
}

static inline int fb_dead_get(const FbBlock *b, size_t pg) {
  return b->dead && ((b->dead[pg >> 5] >> (pg & 31)) & 1u);
}

static void fb_phantom_release_range(uint8_t *p, size_t len);   /* #459 */

// caller holds g_fb_lock. Frees block i (entry is replaced by the last one).
static void fb_release_locked(int i) {
  FbBlock *b = &g_fb[i];
  fb_phantom_release_range((uint8_t *)b->ptr, b->len);   /* #459 */
  g_fb_bytes -= b->len;
  free(b->dead);
  free(b->ptr);
  *b = g_fb[--g_fb_n];
}

#if MMAP_FB_SHRINK
// caller holds g_fb_lock. If the block's last pages have all been munmap'ed, give
// them back to newlib. realloc() to a smaller size never moves a chunk in newlib;
// should it ever return another pointer the caller's addresses would be stale, so
// that is fatal instead of silent corruption.
static void fb_shrink_tail_locked(FbBlock *b) {
  size_t total = b->len / MMAP_PAGE, t = 0;
  while (t < total && fb_dead_get(b, total - 1 - t)) t++;
  if (t * MMAP_PAGE < MMAP_FB_SHRINK_MIN || t >= total) return;
  size_t newlen = (total - t) * MMAP_PAGE;
  uint8_t *np = (uint8_t *)realloc(b->ptr, newlen);
  if (!np) return;                                   /* shrink refused: keep the block as is */
  if (np != b->ptr) fatal_error("mmap fallback: realloc(%p, shrink) moved to %p", (void *)b->ptr, (void *)np);
  g_fb_bytes -= b->len - newlen;
  b->len = newlen;
}
#endif

// Account for munmap(addr, length) on any fallback block it touches. Returns 1 if the
// range touched a fallback block (the part inside it is consumed), else 0.
static int fb_munmap(void *addr, size_t length) {
  uintptr_t a0 = (uintptr_t)addr, a1 = a0 + length;
  if (a1 < a0) a1 = UINTPTR_MAX;
  int hit = 0;
  mutexLock(&g_fb_lock);
  for (int i = 0; i < g_fb_n; ) {
    FbBlock *b = &g_fb[i];
    uintptr_t bs = (uintptr_t)b->ptr, be = bs + b->len;
    if (a1 <= bs || a0 >= be) { i++; continue; }
    hit = 1;
    uintptr_t s = a0 > bs ? a0 : bs, e = a1 < be ? a1 : be;
    size_t total = b->len / MMAP_PAGE;
    size_t p0 = (s - bs) / MMAP_PAGE;
    size_t p1 = (e - bs + MMAP_PAGE - 1) / MMAP_PAGE;
    if (p1 > total) p1 = total;
    if (p0 == 0 && p1 >= total) {                    /* the whole block is gone */
      /* #339: a shared mapping stays in RAM until its last owner lets go. */
      FbShare *sh = share_find_ptr(b->ptr);
      if (sh && sh->refs > 1) {
        sh->refs--;
        debugPrintf("[mmap] share keep %p (%d owners left)\n", (void *)b->ptr, sh->refs);
        i++;
        continue;
      }
      if (sh) { sh->ptr = NULL; sh->refs = 0; }
      fb_release_locked(i);
      continue;                                      /* slot i now holds another block */
    }
    if (share_find_ptr(b->ptr)) {
      g_share_off = 1;
      debugPrintf("[mmap] share: PARTIAL munmap %p +%u KB -- sharing disabled\n",
                  (void *)b->ptr, (unsigned)(length >> 10));
    }
    if (!b->dead) {
      b->dead = (uint32_t *)calloc((total + 31) / 32, sizeof(uint32_t));
      if (!b->dead) {                                /* cannot track it: leak, never free early */
        debugPrintf("[mmap] fb: no memory for page map of %p; partial munmap ignored\n", (void *)b->ptr);
        i++; continue;
      }
    }
    for (size_t pg = p0; pg < p1; pg++) {
      if (!fb_dead_get(b, pg)) { b->dead[pg >> 5] |= 1u << (pg & 31); b->live--; }
    }
    static unsigned part_n = 0;
    if (part_n < 24)
      debugPrintf("[mmap] fb: munmap %p +%u KB inside block %p (%u KB): %zu/%zu pages live\n",
                  addr, (unsigned)(length >> 10), (void *)b->ptr, (unsigned)(b->len >> 10), b->live, total);
    part_n++;
    if (b->live == 0) { fb_release_locked(i); continue; }
#if MMAP_FB_SHRINK
    fb_shrink_tail_locked(b);
#endif
    i++;
  }
  mutexUnlock(&g_fb_lock);
  return hit;
}

// MAP_FIXED|MAP_ANONYMOUS inside a fallback block: re-map in place (zero-filled when
// readable), as bionic would. Returns 1 if the range was inside a block.
static int fb_fixed(void *addr, size_t length, int prot) {
  uintptr_t a0 = (uintptr_t)addr, a1 = a0 + length;
  int hit = 0;
  mutexLock(&g_fb_lock);
  for (int i = 0; i < g_fb_n; i++) {
    FbBlock *b = &g_fb[i];
    uintptr_t bs = (uintptr_t)b->ptr, be = bs + b->len;
    if (a0 < bs || a1 > be) continue;               /* must lie completely inside */
    hit = 1;
    size_t p0 = (a0 - bs) / MMAP_PAGE, p1 = (a1 - bs + MMAP_PAGE - 1) / MMAP_PAGE;
    for (size_t pg = p0; pg < p1; pg++)
      if (fb_dead_get(b, pg)) { b->dead[pg >> 5] &= ~(1u << (pg & 31)); b->live++; }
    break;
  }
  mutexUnlock(&g_fb_lock);
  if (hit && prot != BIONIC_PROT_NONE) memset(addr, 0, length);
  return hit;
}

/* Build #129: phantom tails for the heap-backed fallback, mirroring the OC
 * phantom table (#126). Tests #128 (two boots) died at the fatal edge of this
 * fallback: Unity's ~2.8 GB of PROT_NONE reserves exceed the lazy VA (stack
 * windows + 192 MB arena), the spillover reserves were memalign'ed at FULL
 * length (319 MB of real heap each, 4 blocks = 1279 MB), the heap ran dry,
 * and the next reserve returned NULL into a path Unity dereferences
 * (Loading.PreloadManager, libunity+0xf8c8a0 -- same site as test #124).
 * An over-map reserve served here now allocates only the pages Unity keeps
 * (256 MB); the 64 MB alignment slack becomes a phantom tail, exactly as in
 * the OC path. The tail trim, when it arrives, is swallowed by
 * munmap_fake/mmap_fake via fb_phantom_match and can never touch a later
 * allocation that reused the slack VA. A full table leaves the tail
 * unrecorded; every consumer path still guards by range, so an unrecorded
 * trim degrades to a VA no-op. */
#define FB_PHANTOM_MAX 32
static struct { uint8_t *base; size_t len; uint64_t snap[4]; } fb_phantom_tab[FB_PHANTOM_MAX];
static int fb_phantom_add(uint8_t *base, size_t len) {
  for (int i = 0; i < FB_PHANTOM_MAX; i++)
    if (!fb_phantom_tab[i].len) {
      fb_phantom_tab[i].base = base;
      for (int k = 0; k < 4; k++)   /* #513: snapshot the first 32 bytes */
        fb_phantom_tab[i].snap[k] = __atomic_load_n(&((volatile uint64_t *)base)[k], __ATOMIC_RELAXED);
      __atomic_store_n(&fb_phantom_tab[i].len, len, __ATOMIC_RELEASE);   /* #363 */
      debugPrintf("[fb129] phantom tail %p +%zu MB (slot %d)\n",
                  (void *)base, len >> 20, i);
      return 1;
    }
  return 0;
}
/* #513: watch the first 32 bytes of every live phantom tail. #512 crashed in
 * _malloc_r's split path (set_foot store) with a chunk at 0x55c4000000 -- the
 * very start of block #1's phantom (base + 128 MB) -- whose size field held a
 * Unity heap pointer (0x55c181c0e8), not a newlib size. No mprotect reached
 * the phantom ([mp493] = 0), so something wrote there directly. Report every
 * change (old -> new) with the wrapper site that observed it, so the log
 * shows when and where the smashing starts. */
void fb_phantom_watch(const char *site) {
  static volatile int busy = 0;
  static unsigned long changes = 0;
  if (busy) return;
  busy = 1;
  for (int i = 0; i < FB_PHANTOM_MAX; i++) {
    size_t l = __atomic_load_n(&fb_phantom_tab[i].len, __ATOMIC_ACQUIRE);
    uint8_t *b = fb_phantom_tab[i].base;
    if (!l || !b) continue;
    uint64_t now[4];
    for (int k = 0; k < 4; k++)
      now[k] = __atomic_load_n(&((volatile uint64_t *)b)[k], __ATOMIC_RELAXED);
    int diff = 0;
    for (int k = 0; k < 4; k++)
      if (now[k] != fb_phantom_tab[i].snap[k]) diff = 1;
    if (!diff) continue;
    unsigned long n = ++changes;
    if (n <= 256ul)
      debugPrintf("[phw513] #%lu slot=%d base=%p seen at %s: "
                  "%016llx %016llx %016llx %016llx -> %016llx %016llx %016llx %016llx\n",
                  n, i, (void *)b, site,
                  (unsigned long long)fb_phantom_tab[i].snap[0],
                  (unsigned long long)fb_phantom_tab[i].snap[1],
                  (unsigned long long)fb_phantom_tab[i].snap[2],
                  (unsigned long long)fb_phantom_tab[i].snap[3],
                  (unsigned long long)now[0], (unsigned long long)now[1],
                  (unsigned long long)now[2], (unsigned long long)now[3]);
    for (int k = 0; k < 4; k++) fb_phantom_tab[i].snap[k] = now[k];
  }
  busy = 0;
}
/* 1 if [addr, addr+len) is (the bulk of) a live phantom tail; same matching
 * rules as oc_phantom_match (the trim starts at most one page early and
 * ends at most at the span end; consume drops the entry at the span end). */
static int fb_phantom_match(void *addr, size_t len, int consume) {
  uint8_t *a = (uint8_t *)addr, *e = a + len;
  for (int i = 0; i < FB_PHANTOM_MAX; i++) {
    if (!fb_phantom_tab[i].len) continue;
    uint8_t *pb = fb_phantom_tab[i].base, *pe = pb + fb_phantom_tab[i].len;
    if (a >= pb - MMAP_PAGE && a < pe && e <= pe) {
      /* #459: do NOT drop the entry on the engine's tail trim. #458 showed
       * four [mmap] !!! OVERLAP lines: each slot-0 phantom tail was dropped
       * by a trim and then newlib/mmap_fallback handed the same VA out again
       * (23 MB libunity.so at 0x5b822ae000 inside tail 0x5b80000000, 26 MB at
       * 0x5b9605d000 inside tail 0x5b94000000, ...), right before the first
       * sharedassets "Position out of bounds!" and the PreloadManager crash.
       * The owning fallback block is still live (fb_munmap never freed it),
       * so the tail stays excluded until fb_release_locked() frees the block. */
      static unsigned trim_n = 0;
      if (consume && trim_n++ < 16)
        debugPrintf("[ph459] trim match base=%p +%u MB (kept excluded) caller=%p\n",
                    (void *)pb, (unsigned)(fb_phantom_tab[i].len >> 20),
                    __builtin_return_address(0));
      return 1;
    }
  }
  return 0;
}
/* #459: drop phantom entries that belong to a fallback block being freed. */
static void fb_phantom_release_range(uint8_t *p, size_t len) {
  uint8_t *e = p + len;
  for (int i = 0; i < FB_PHANTOM_MAX; i++) {
    size_t l = __atomic_load_n(&fb_phantom_tab[i].len, __ATOMIC_ACQUIRE);
    uint8_t *pb = fb_phantom_tab[i].base;
    if (!l || !pb) continue;
    if (pb >= p && pb < e) {
      __atomic_store_n(&fb_phantom_tab[i].len, (size_t)0, __ATOMIC_RELEASE);
      debugPrintf("[ph459] release tail %p +%zu MB (owner freed)\n", (void *)pb, l >> 20);
    }
  }
}

/* ---------------------------------------------------------------------------
 * Build #363: VA-alias guard.
 *
 * Test #362 (xd.log) died the documented "every script is Unknown" death, and
 * debug.log showed why:
 *     [mmap] fallback 14816 KB -> 0x79cc001000  anon=0 fd=13   (global-metadata.dat)
 *     [mmap] !!! OVERLAP: new fallback [0x79cc001000,0x79cce79000)
 *              intersects live fallback [0x79bc000000,0x79cffff000)
 * The 320 MB PROT_NONE reserve that owns 0x79bc000000 was served kept-only
 * (#129): 256 MB of real heap for [0x79bc000000,0x79cc000000) plus a 63 MB
 * "phantom" tail at 0x79cc000000 that is only VA promised to the engine and
 * never backed (`[fb129] phantom tail 0x79cc000000 +63 MB`). Newlib stays free
 * to hand that tail out again -- and it did, to the 14.8 MB il2cpp metadata map
 * (4 KB into the tail). The engine believes it owns the whole 320 MB reserve,
 * so the first commit/MAP_FIXED into its tail overwrites the metadata: every
 * MonoBehaviour then resolves to "Unknown" (470x in #362), the resource lists
 * come back with NULL elements and the engine dies at libunity+0xe344c0 on
 * frame 1. Test #361, where the metadata map landed outside every reserve,
 * booted to the title screen.
 *
 * So no newlib allocation may land inside a live fallback block or inside a
 * phantom tail. The test is deliberately lock-free: it is called from
 * __wrap_memalign/__wrap_malloc, which can run with g_fb_lock already held.
 * g_fb_n is published atomically (#335) and a phantom slot's base is written
 * before its length, which is now stored with release semantics. */
int mva_aliases(const void *p, size_t len) {
  uintptr_t s = (uintptr_t)p, e = s + len;
  if (!p || !len) return 0;
  int n = __atomic_load_n(&g_fb_n, __ATOMIC_ACQUIRE);
  for (int i = 0; i < n && i < MMAP_FALLBACK_MAX; i++) {
    uintptr_t b = (uintptr_t)g_fb[i].ptr;
    size_t l = __atomic_load_n(&g_fb[i].len, __ATOMIC_ACQUIRE);
    if (b && l && s < b + l && e > b) return 1;
  }
  for (int i = 0; i < FB_PHANTOM_MAX; i++) {
    size_t l = __atomic_load_n(&fb_phantom_tab[i].len, __ATOMIC_ACQUIRE);
    uintptr_t b = (uintptr_t)fb_phantom_tab[i].base;
    if (b && l && s < b + l && e > b) return 1;
  }
  return 0;
}

static void *mmap_fallback(size_t length, int prot, int flags, int fd, long offset, const void *caller) {
  const size_t len = (length + MMAP_PAGE - 1) & ~(size_t)(MMAP_PAGE - 1);
  /* #404: stage trace for the maps that fail/stall. #403 ended inside this
   * function for the 105 MB libil2cpp.so map without printing any of its later
   * lines, so the next run has to say which stage was reached. Bounded. */
  const int t404 = (length >= ((size_t)8 << 20));
  static unsigned t404_n = 0;
  if (t404 && t404_n < 24) {
    t404_n++;
    debugPrintf("[mm404] enter %u KB prot=0x%x anon=%d fd=%d off=0x%lx\n",
                (unsigned)(length >> 10), prot, !!(flags & BIONIC_MAP_ANONYMOUS),
                fd, offset);
  }
  /* Build #129: kept-only allocation for Baselib over-map reserves (see the
   * phantom table above). PROT_NONE anon reserves only -- RW maps and file
   * maps may use their full length and are unchanged. */
  size_t alloc = len;
  size_t kept_block = 0;   /* #493: real block Unity keeps (0 = not an over-map) */
  if (prot == BIONIC_PROT_NONE && (flags & BIONIC_MAP_ANONYMOUS) && fd < 0) {
    size_t needp = (length + MMAP_PAGE - 1) / MMAP_PAGE;
    size_t keptp = mmap_overmap_kept_pages(needp, length);
    if (keptp < needp) {
      const size_t onep = MMAP_UNITY_ALIGN / MMAP_PAGE;
      kept_block = keptp * MMAP_PAGE;
      /* #493: keep only one alignment unit (64 MB) of real heap and turn the
       * rest of the engine block plus the wrapper slack into guarded phantom
       * spans (see fb_phantom_add below); backing the full 256 MB from newlib
       * burned 192 MB of heap per block (#492 OOM).
       *
       * #512: test #511 disproved "only ONE mprotect-rw at base". Line 15849:
       *   [mp493] mprotect inside fallback PHANTOM tail 0x5d68000000 len=65536 KB prot=0x3
       * -- the engine committed the SECOND 64 MB unit of fallback block #1
       * (base 0x5d64000000) and wrote Unity objects there (128x
       * [chunk161] POISONED free in 0x5d6800xxxx..0x5d681dxxxx, caller
       * libunity+0x73d874). That VA is inside the newlib heap arena (newlib had
       * even handed out a 1 MB allocation at 0x5d68001000 via [mva363] LAST
       * RESORT), so the engine's writes smashed newlib's free-list/chunk
       * headers; the next memalign in fallback #4 died in _malloc_r+0x23c
       * walking a large bin whose link was NULL (x1=0, far=0x8).
       * Keep TWO alignment units (128 MB) per heap-fallback over-map block so
       * the observed second unit is real, owned memory and the phantom starts
       * at +128 MB (mva_aliases also keeps newlib out of that 128 MB). */
      /* #513: #512 kept 128 MB (two units) and the run still died in
       * _malloc_r: the chunk header at the start of the phantom (block #1
       * base 0x55bc000000 + 128 MB = 0x55c4000000) had been overwritten with
       * a Unity heap pointer (0x55c181c0e8) although no mprotect ever touched
       * the phantom ([mp493] = 0). The engine wrote at +128 MB, exactly where
       * newlib's next chunk header sits. Back the WHOLE engine block
       * (kept_block = 256 MB) from newlib again, so every byte the engine can
       * write inside its block belongs to our single chunk; only the 64 MB
       * alignment slack stays phantom (the engine trims it at once, [ph459]). */
      (void)onep;
      alloc = kept_block;
      static unsigned fb513_n = 0;
      if (fb513_n++ < 16u)
        debugPrintf("[fb513] fallback over-map %u KB: keep full %u MB engine block "
                    "(phantom %u MB slack) lr=%p\n",
                    (unsigned)(length >> 10), (unsigned)(alloc >> 20),
                    (unsigned)((len - alloc) >> 20), caller);
    }
  }
  /* #339: an identical read-only file map gets the same pages (see g_share).
   * #395: "identical" now needs the same recorded PATH as well, because
   * fstat() reports dev=0 ino=0 on this port (see pathh395). */
  uint64_t sdev = 0, sino = 0, spath = 0;
  int shareable = 0;
  if (fd >= 0 && !(flags & BIONIC_MAP_ANONYMOUS) && prot == BIONIC_PROT_READ &&
      length >= FB_SHARE_MIN) {
    /* #404: NO fstat() on this path. fstat_fake() falls through to the real
     * fstat(), i.e. an fs IPC (fsFileGetSize), and this thread must never park
     * in one: #403's very last log line is this map --
     *     [mmap] file req 105115 KB fd=15 ... libil2cpp.so
     *     [mmap] 102 MB (prot=0x1 anon=0) -> 0x0  [reserved 0 MB]
     * -- and then every channel went silent, with no [fb316]/[mem403] line, so
     * the fallback never reached its allocation: it stopped between entering
     * and memalign(), and the only fs IPC in that window is this fstat().
     * This port reports st_dev=0/st_ino=0 for every file (#395), so the path
     * hash alone is the share identity -- the fstat() bought nothing. */
    spath = pathh395(fd);
    shareable = (spath != 0);
  }
  if (shareable && !g_share_off) {
    mutexLock(&g_fb_lock);
    FbShare *sh = share_find(sdev, sino, spath, offset, len);
    if (sh) {
      sh->refs++;
      void *hp = sh->ptr;
      int refs = sh->refs;
      mutexUnlock(&g_fb_lock);
      debugPrintf("[mmap] share hit %u KB dev=%llu ino=%llu path=%08llx name=%s off=%ld -> %p (owners %d)\n",
                  (unsigned)(length >> 10), (unsigned long long)sdev,
                  (unsigned long long)sino, (unsigned long long)(spath & 0xffffffffu),
                  (fd >= 0 && fd < FDPATH_MAX && g_fdpath[fd][0]) ? g_fdpath[fd] : "?",
                  offset, hp, refs);
      return hp;
    }
    mutexUnlock(&g_fb_lock);
  }

  void *q = NULL;
  int aligned = 0;
  if (alloc >= MMAP_BIG_THRESH) {       /* Baselib aligns these -> hand out an aligned base */
    q = memalign(MMAP_UNITY_ALIGN, alloc);
    aligned = (q != NULL);
  }
  if (!q) q = memalign(MMAP_PAGE, alloc);
  if (!q) {
    /* #316: never fail silently -- an unserved big reserve is what the engine
     * NULL-derefs a few instructions later, so name the size and the heap
     * state in one line. */
    unsigned hu = 0, hf = 0, hob = 0, hkc = 0;
    static unsigned fb_fail_n = 0;
    unsigned fi = ++fb_fail_n;
    mem287_heap_mb(&hu, &hf);
    mem340_heap_detail(&hob, &hkc);
    if (fi <= 12u || (fi & 63u) == 0u)
      debugPrintf("[fb316] memalign FAILED: %u KB (alloc %u KB) heap %u/%u MB, free-chunks %u "
                  "top-chunk %u KB, blocks %d/%u MB, lr=%p (#%u)\n",
                  (unsigned)(length >> 10), (unsigned)(alloc >> 10), hu, hf, hob, hkc,
                  g_fb_n, (unsigned)(g_fb_bytes >> 20), caller, fi);
    return NULL;
  }
  /* #363: refuse a block that sits on VA a live fallback block or a phantom
   * tail already claims (see mva_aliases above). Growing the request by 2 MB
   * per retry moves the chunk somewhere new; after six tries the last
   * candidate is used anyway, because failing here is worse than aliasing. */
  if (alloc >= ((size_t)1024 * 1024) && mva_aliases(q, alloc)) {
    /* #369: the #363 retry freed each candidate before asking again, so newlib
     * handed the SAME base back on every try -- growing the request does not
     * move the start of the free chunk -- and after six attempts the last one
     * was still aliased and got used anyway. Log #368 is the proof:
     *   [mmap] !!! OVERLAP: new fallback [0x71b0001000,0x71b1702100)
     *       intersects live fallback [0x71a0000000,0x71b3fff000)
     * i.e. a 23 MB read-only map of libunity.so was written (mmap_fallback reads
     * the file into the new chunk) straight over the 63 MB phantom tail of a
     * live 320 MB engine reserve, inside frame 1 and BEFORE the first
     * "referenced script (Unknown)". Holding each rejected chunk instead of
     * freeing it forces the next candidates out of different free chunks, so
     * the retry finally walks the free list. The held chunks are released once
     * a clean candidate is in hand. */
    void *best = q; size_t best_alloc = alloc;
    int best_aligned = aligned, placed = 0;
    void *held[8]; int nheld = 0;
    for (int k = 1; k <= 7; k++) {
      size_t want = alloc + ((size_t)k << 21);
      void *nq = NULL; int na = 0;
      if (want >= MMAP_BIG_THRESH) { nq = memalign(MMAP_UNITY_ALIGN, want); na = (nq != NULL); }
      if (!nq) { nq = memalign(MMAP_PAGE, want); na = 0; }
      if (!nq) break;
      if (mva_aliases(nq, want)) {
        if (nheld < 8) held[nheld++] = nq;   /* keep it: free() re-issues this VA */
        else free(nq);
        static unsigned hold_n = 0;
        if (hold_n++ < 12)
          debugPrintf("[mva369] hold %p (%u KB): sits on a live reserve or phantom tail\n",
                      nq, (unsigned)(want >> 10));
        continue;
      }
      best = nq; best_alloc = want; best_aligned = na; placed = 1;
      break;
    }
    for (int i = 0; i < nheld; i++) free(held[i]);   /* only after `best` is held */
    if (best != q) free(q);
    q = best; alloc = best_alloc; aligned = best_aligned;
    static unsigned mva_n = 0, mva_last_n = 0;
    if (placed) {
      if (mva_n++ < 12)
        debugPrintf("[mva369] fallback %u KB was on an aliased range -- re-placed at %p (%u KB) lr=%p\n",
                    (unsigned)(length >> 10), q, (unsigned)(alloc >> 10), caller);
    } else {
      /* #489: this LAST RESORT line was hidden behind the 12-line cap whenever
       * many re-placements had already happened, yet it is the one that says an
       * OVERLAP is coming. Always name the first 32 and every 64th. */
      unsigned n = ++mva_last_n;
      if (n <= 32u || (n & 63u) == 0u)
        debugPrintf("[mva369] fallback %u KB LAST RESORT still aliased at %p (%u KB) lr=%p (n=%u)\n",
                    (unsigned)(length >> 10), q, (unsigned)(alloc >> 10), caller, n);
    }
  }
  if (t404 && t404_n <= 24)
    debugPrintf("[mm404] alloc asked %u KB -> %u KB @ %p (align %d)\n",
                (unsigned)(length >> 10), (unsigned)(alloc >> 10), q, aligned);
  if (alloc < len) {
    int pok;
    if (kept_block > alloc) {
      /* #493: two guarded spans: the unused tail of the engine's real block
       * [q+alloc, q+kept_block) (never trimmed, must stay off-limits until the
       * block is freed) and the alignment slack [q+kept_block, q+len) (Unity
       * trims it right away; fb_phantom_match keeps it recorded anyway). */
      pok = fb_phantom_add((uint8_t *)q + alloc, kept_block - alloc);
      if (pok && kept_block < len)
        pok = fb_phantom_add((uint8_t *)q + kept_block, len - kept_block);
    } else {
      pok = fb_phantom_add((uint8_t *)q + alloc, len - alloc);
    }
    if (pok)
      debugPrintf("[fb129] kept-only fallback: %u KB request -> %u KB allocated (+%u MB phantom)\n",
                  (unsigned)(length >> 10), (unsigned)(alloc >> 10),
                  (unsigned)((len - alloc) >> 20));
    else
      debugPrintf("[fb129] phantom table full: %p tail +%zu MB unrecorded\n",
                  q, (len - alloc) >> 20);
  }
  long got = 0;
  if (flags & BIONIC_MAP_ANONYMOUS) {
    /* 2026-10-12: DIAG sentinel REMOVED. The 0xAB fill was causing Unity to
     * treat uninitialized structs as initialized (non-NULL garbage pointers).
     * Anonymous mmap is already zero-filled by the kernel; keep it zero. */
    /* #459: in #458 the log ends at "[fb129] kept-only fallback" for reserve
     * #5 and the next line "[mmap] fallback ..." never appears; thread 1303
     * (Loading.PreloadManager) was the one asking. Name the stages so the
     * next log tells whether the crash is inside this 256 MB memset. */
    if (t404 && t404_n <= 24)
      debugPrintf("[mm459] pre-memset q=%p alloc=%u KB\n", q, (unsigned)(alloc >> 10));
    memset(q, 0x00, alloc);
    if (t404 && t404_n <= 24)
      debugPrintf("[mm459] post-memset q=%p\n", q);
  } else {
    if (fd >= 0) {
      long cur = lseek(fd, 0, SEEK_CUR);
      if (lseek(fd, offset, SEEK_SET) >= 0)
        while ((size_t)got < length) { long r = read(fd, (char *)q + got, length - got); if (r <= 0) break; got += r; }
      if (cur >= 0) lseek(fd, cur, SEEK_SET);
      /* #396: name the copy and say whether the file was SHORT. A map that asks
       * for more than the file holds gets zeros past EOF, and every reader of
       * that mapping then deserializes zero bytes ("Read 32 bytes but expected
       * 528 bytes"). Bounded: always when short, otherwise the first 32. */
      if ((size_t)got < len || got < (long)length) {
        static unsigned short_n = 0;
        if (short_n++ < 32)
          debugPrintf("[mmap396] copy fd=%d path=%s off=0x%lx ask=%u KB got=%ld%s\n",
                      fd, (fd < FDPATH_MAX && g_fdpath[fd][0]) ? g_fdpath[fd] : "?",
                      offset, (unsigned)(length >> 10), got,
                      (size_t)got < length ? "  *** SHORT ***" : "");
      }
    }
    if ((size_t)got < len) memset((char *)q + got, 0, len - got);
  }
  mutexLock(&g_fb_lock);
  int tracked = 0;
  if (g_fb_n < MMAP_FALLBACK_MAX) {
    /* #335: fill the slot FIRST, publish it second -- fb_owned_region() reads
     * the table without g_fb_lock from __wrap_free. */
    FbBlock *b = &g_fb[g_fb_n];
    b->ptr = (uint8_t *)q; b->live = alloc / MMAP_PAGE; b->dead = NULL;
    __atomic_store_n(&b->len, alloc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_n, g_fb_n + 1, __ATOMIC_RELEASE);
    g_fb_bytes += alloc;
    if (g_fb_bytes > g_fb_peak) g_fb_peak = g_fb_bytes;
    tracked = 1;
    if (shareable) {
      static unsigned share_new_n = 0;
      if (share_new_n++ < 32)
        debugPrintf("[mmap396] share new %u KB path=%08llx name=%s off=%ld -> %p\n",
                    (unsigned)(length >> 10), (unsigned long long)(spath & 0xffffffffu),
                    (fd >= 0 && fd < FDPATH_MAX && g_fdpath[fd][0]) ? g_fdpath[fd] : "?",
                    offset, q);
      share_add_locked((uint8_t *)q, sdev, sino, spath, offset, len);
    }
  }
  const size_t total = g_fb_bytes;
  const int nblk = g_fb_n;
  mutexUnlock(&g_fb_lock);
  if (!tracked)
    debugPrintf("[mmap] fb: block table full (%d) -- %p will never be released\n", MMAP_FALLBACK_MAX, q);
  /* [aud342] FMOD's Master.bank is 54,536,224 B and #341 logs a 53,772 KB
   * anonymous fallback immediately before
   *     [FMOD] loadFromWeb ... result = ERR_MEMORY
   * so this line now carries the app's free physical memory at the moment the
   * bank allocation happens. If free is below ~54 MB here, ERR_MEMORY is the
   * second (FMOD-owned) copy failing, not a bad download: the jar entry is in
   * base.apk (the 40 pack entries include Master.bank). */
  unsigned fm = 0;
  {
    u64 tot = 0, used = 0;
    if (R_SUCCEEDED(svcGetInfo(&tot, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        tot > used)
      fm = (unsigned)((tot - used) >> 20);
  }
  if (fd >= 0 && (uintptr_t)fd == g_md365_fd) {
    g_md365_base = (uintptr_t)q; g_md365_len = len;
    const uint32_t *mw = (const uint32_t *)q;
    debugPrintf("[md365] metadata mapped base=%p len=%zu magic=%08x %08x %08x %08x\n",
                q, len, mw[0], mw[1], mw[2], mw[3]);
  }
  /* #366: the metadata is identified by size, not by fd (the engine dup()s it).
   * #369: il2cpp asks for the PAGE-ROUNDED length (15,171,584 for the
   * 15,167,624-byte file), so the exact equality below never matched and this
   * whole probe was dead: no [md366] line in #366/#367/#368. Accept the round
   * up and hash the bytes actually read (got == the file size). */
  if (fd >= 0 && !(flags & BIONIC_MAP_ANONYMOUS) && length >= (size_t)NX366_META_BYTES &&
      length - (size_t)NX366_META_BYTES < MMAP_PAGE) {
    const uint32_t *mw = (const uint32_t *)q;
    uint64_t h = ((size_t)got == (size_t)NX366_META_BYTES) ?
                 md366_fnv1a((const uint8_t *)q, (size_t)got) : 0ull;
    g_md366_base = (uint8_t *)q; g_md366_len = (size_t)got; g_md366_fnv = h;
    g_md366_ready = 1;
    debugPrintf("[md366] metadata base=%p len=%ld magic=%08x ver=%u strings=%08x "
                "fnv=%016llx expect=%016llx %s\n",
                q, got, mw[0], mw[1], mw[2], (unsigned long long)h,
                (unsigned long long)NX366_META_FNV,
                (h == (uint64_t)NX366_META_FNV) ? "MATCH" : "MISMATCH");
  }
  if (t404 && t404_n <= 24)
    debugPrintf("[mm404] done %u KB -> %p got=%ld\n",
                (unsigned)(length >> 10), q, got);
    {
    static unsigned fb_small_n = 0, fb_all_n = 0;
    unsigned ai = ++fb_all_n;
    int small = (length < ((size_t)512 << 10));
    if (small) fb_small_n++;
    if (!small || fb_small_n <= 8u || (fb_small_n & 127u) == 0u)
      debugPrintf("[mmap] fallback %u KB -> %p  anon=%d fd=%d off=0x%lx got=%ld aligned=%d (blocks %d, total %u MB, free=%u MB) #%u/%u\n",
                  (unsigned)(length >> 10), q, !!(flags & BIONIC_MAP_ANONYMOUS), fd, offset, got, aligned,
                  nblk, (unsigned)(total >> 20), fm, fb_small_n, ai);
  }
  return q;
}

// ---------------------------------------------------------------------------
// Address-space ledger (diagnostic only, no behaviour change).
// Mirrors what Unity believes is mapped (maps >= 1 MB). A new map that overlaps a
// live one is the signature of the aliasing bug fixed above, whichever allocator (OC
// window, arena or fallback) handed it out -- it is reported once per occurrence in
// debug.log as "[mmap] !!! OVERLAP".
// ---------------------------------------------------------------------------
#ifndef MMAP_LEDGER
#define MMAP_LEDGER 1
#endif
#define MMAP_LEDGER_MIN ((size_t)1024 * 1024)
#define MMAP_LEDGER_MAX 512
typedef struct { uintptr_t s, e; const char *src; } LedRange;
static LedRange g_led[MMAP_LEDGER_MAX];
static int      g_led_n;
static unsigned g_led_overlaps, g_led_dropped;
static Mutex    g_led_lock;

static void ledger_add(const void *p, size_t len, const char *src) {
#if MMAP_LEDGER
  if (len < MMAP_LEDGER_MIN) return;
  uintptr_t s = (uintptr_t)p, e = s + len;
  mutexLock(&g_led_lock);
  for (int i = 0; i < g_led_n; i++) {
    /* #364: a shared file map (#339 share hit) returns a pointer that is already
     * in the ledger; re-adding the identical range reported itself as an
     * OVERLAP and drowned the real signal (712 lines for libunity.so in #363). */
    if (s == g_led[i].s && e == g_led[i].e && src == g_led[i].src) {
      mutexUnlock(&g_led_lock);
      return;
    }
    if (s < g_led[i].e && e > g_led[i].s) {
      g_led_overlaps++;
      if (g_led_overlaps <= 16)
        debugPrintf("[mmap] !!! OVERLAP: new %s [%p,%p) intersects live %s [%p,%p)\n",
                    src, (void *)s, (void *)e, g_led[i].src, (void *)g_led[i].s, (void *)g_led[i].e);
    }
  }
  if (g_led_n < MMAP_LEDGER_MAX) { g_led[g_led_n].s = s; g_led[g_led_n].e = e; g_led[g_led_n].src = src; g_led_n++; }
  else g_led_dropped++;
  mutexUnlock(&g_led_lock);
#else
  (void)p; (void)len; (void)src;
#endif
}

static void ledger_del(const void *p, size_t len) {
#if MMAP_LEDGER
  uintptr_t s = (uintptr_t)p, e = s + len;
  if (e < s) e = UINTPTR_MAX;
  mutexLock(&g_led_lock);
  for (int i = 0; i < g_led_n; ) {
    LedRange *r = &g_led[i];
    if (e <= r->s || s >= r->e) { i++; continue; }
    if (s <= r->s && e >= r->e) { *r = g_led[--g_led_n]; continue; }      /* fully covered */
    if (s <= r->s) { r->s = e; i++; continue; }                            /* head cut */
    if (e >= r->e) { r->e = s; i++; continue; }                            /* tail cut */
    if (g_led_n < MMAP_LEDGER_MAX) {                                       /* hole: split */
      g_led[g_led_n].s = e; g_led[g_led_n].e = r->e; g_led[g_led_n].src = r->src; g_led_n++;
    } else g_led_dropped++;
    r->e = s; i++;
  }
  mutexUnlock(&g_led_lock);
#else
  (void)p; (void)len;
#endif
}

// One-line memory summary for the watchdog dump / boot log. Declare it in libc_shim.h
// (`void mmap_dump_stats(void);`) and call it from the [wd] stall dump.
void mmap_dump_stats(void) {
  size_t oc_used = 0, oc_comm = 0, oc_tot = 0, ar_used = 0, ar_tot = 0;
  int ok = mutexTryLock(&g_mmap_lock);
  if (ok) {
    for (int w = 0; w < oc_nwin; w++) {
      oc_tot += oc_win[w].pages;
      for (size_t i = 0; i < oc_win[w].pages; i++) { oc_used += oc_win[w].used[i]; oc_comm += oc_win[w].committed[i]; }
    }
    if (mmap_used) { ar_tot = mmap_pages; for (size_t i = 0; i < mmap_pages; i++) ar_used += mmap_used[i]; }
    mutexUnlock(&g_mmap_lock);
  }
  mutexLock(&g_fb_lock);
  int fbn = g_fb_n; size_t fbb = g_fb_bytes, fbp = g_fb_peak;
  mutexUnlock(&g_fb_lock);
  struct mallinfo mi = mallinfo();
  debugPrintf("[mmapstat] OC reserved %zu/%zu MB committed %zu MB%s | arena %zu/%zu MB | fallback %d blocks %zu MB (peak %zu MB)"
              " | ledger %d ranges, %u overlaps | newlib used %u MB free %u MB\n",
              (oc_used * MMAP_PAGE) >> 20, (oc_tot * MMAP_PAGE) >> 20, (oc_comm * MMAP_PAGE) >> 20, ok ? "" : " (busy)",
              (ar_used * MMAP_PAGE) >> 20, (ar_tot * MMAP_PAGE) >> 20, fbn, fbb >> 20, fbp >> 20,
              g_led_n, g_led_overlaps, (unsigned)((unsigned)mi.uordblks >> 20), (unsigned)((unsigned)mi.fordblks >> 20));
}

/* Build #117: forward decls -- the wb registry lives by munmap_fake below,
 * but mmap_fake (above it in this file) registers writable file maps. */
static void wb_register(void *addr, size_t len, int fd, long off);
static void wb_flush(void *addr, size_t length);

/* Build #394: copy a mapped file range WITHOUT moving the engine's file
 * position. The copy runs on a private descriptor opened from the path the
 * engine used (g_fdpath), so a loader reading that same fd in another thread
 * cannot see our lseek. Only when the path is unknown does it fall back to the
 * old in-place lseek+read (position saved and restored). */
int  open_fake(const char *path, int flags, ...);   /* #394: forward for the copy */
int  close_fake(int fd);
static long file_copy_private(int fd, void *dst, size_t len, long off) {
  long got = 0;
  int rfd = -1;
  if (fd >= 0 && fd < FDPATH_MAX && g_fdpath[fd][0])
    rfd = open_fake(g_fdpath[fd], 0);
  if (rfd >= 0) {
    if (lseek(rfd, off, SEEK_SET) >= 0)
      while ((size_t)got < len) {
        long r = read(rfd, (char *)dst + got, len - (size_t)got);
        if (r <= 0) break;
        got += (size_t)r;
      }
    close_fake(rfd);
    debugPrintf("[mm394] map copy fd=%d via private fd=%d off=0x%lx len=%zu got=%ld%s\n",
                fd, rfd, off, len, got,
                (size_t)got < len ? "  *** SHORT ***" : "");
  } else {
    long cur = lseek(fd, 0, SEEK_CUR);
    if (lseek(fd, off, SEEK_SET) >= 0)
      while ((size_t)got < len) {
        long r = read(fd, (char *)dst + got, len - (size_t)got);
        if (r <= 0) break;
        got += (size_t)r;
      }
    if (cur >= 0) lseek(fd, cur, SEEK_SET);
    debugPrintf("[mm394] map copy fd=%d IN PLACE off=0x%lx len=%zu got=%ld (no path) "
                "*** SHARED POSITION ***\n",
                fd, off, len, got);
  }
  return got;
}

void *mmap_fake(void *addr, size_t length, int prot, int flags, int fd, long offset) {
  (void)addr; (void)prot;
  if (length == 0) length = 1;
  fb_phantom_watch("mmap");   /* #513 */

  /* #490: name the call site of big RW anonymous maps. #489 showed a 16 MB RW
   * anon map repeated 23040 times (13 served, then `[fb316] memalign FAILED`)
   * right before the allocation-NULL crash, and nothing said whether the loop
   * lives in libunity (asset retry / dynamic heap) or libil2cpp (GC expand).
   * `lr` is the return address inside the caller library. */
  if (!(flags & BIONIC_MAP_FIXED) && prot != BIONIC_PROT_NONE &&
      (flags & BIONIC_MAP_ANONYMOUS) && length >= ((size_t)4 << 20)) {
    static struct { void *lr; unsigned n; } rwt[8];
    static unsigned rw_more;
    const void *lr = __builtin_return_address(0);
    int i, slot = -1;
    for (i = 0; i < 8; i++) {
      if (rwt[i].lr == lr) { slot = i; break; }
      if (!rwt[i].lr && slot < 0) slot = i;
    }
    if (slot >= 0) {
      unsigned n = ++rwt[slot].n;
      if (n == 1u)
        rwt[slot].lr = (void *)lr;
      if (n <= 2u || (n & 63u) == 0u)
        debugPrintf("[rwmap490] %u KB anon RW lr=%p n=%u\n",
                    (unsigned)(length >> 10), lr, n);
    } else {
      unsigned n = ++rw_more;
      if (n <= 8u || (n & 63u) == 0u)
        debugPrintf("[rwmap490] %u KB anon RW lr=%p other n=%u\n",
                    (unsigned)(length >> 10), lr, n);
    }
  }

  /* #331: name a large file map BEFORE any arena work or the file read, so the
   * last line of a run that dies inside the map (global-metadata.dat is 15 MB
   * and is mapped right after its open+dup) says whether it was attempted. */
  if (!(flags & BIONIC_MAP_ANONYMOUS) && fd >= 0 && length >= (size_t)(1u << 20))
    debugPrintf("[mmap] file req %u KB fd=%d off=0x%lx prot=0x%x path=%s c=%p\n",
                (unsigned)(length >> 10), fd, offset, prot,
                (fd < FDPATH_MAX && g_fdpath[fd][0]) ? g_fdpath[fd] : "?",
                __builtin_return_address(0));

  if ((flags & BIONIC_MAP_FIXED) && addr && (flags & BIONIC_MAP_ANONYMOUS)) {
    static unsigned fixed_n = 0;
    /* Build #126: MAP_FIXED inside a phantom tail: nothing is reserved
     * there; never commit/memset over a possible reuser of the slack. */
    if (oc_contains(addr) && oc_phantom_match(addr, length, 0)) return addr;
    /* Build #129: same for a heap-backed fallback phantom tail. */
    if (fb_phantom_match(addr, length, 0)) return addr;
    if (oc_contains(addr)) {
      mutexLock(&g_mmap_lock);
      int oc_failed = 0;
      if (prot != BIONIC_PROT_NONE) oc_failed = oc_commit_locked(addr, length);
      else                          oc_decommit_locked(addr, length);  /* recycle */
      mutexUnlock(&g_mmap_lock);
      if (oc_failed) {
        /* Build #130: never present an unbacked FIXED range as mapped --
         * the memset below would fault inside the wrapper, and the caller
         * would write into unmapped VA. Fail like a real mmap instead. */
        debugPrintf("[oc130] MAP_FIXED commit failed for %d pages @ %p -- returning MAP_FAILED\n",
                    oc_failed, addr);
        errno = ENOMEM; return (void *)-1;
      }
      if (prot != BIONIC_PROT_NONE)
        memset(addr, 0, length);          /* FIXED anon: whole range reads zero */
      if (fixed_n < 3)
        debugPrintf("[mmap] MAP_FIXED %s %u KB @ %p (OC)\n",
                    prot == BIONIC_PROT_NONE ? "decommit" : "commit",
                    (unsigned)(length >> 10), addr);
      fixed_n++;
      return addr;                        /* bionic: FIXED returns addr */
    }
    if (g_mmap_arena_base &&
        (uint8_t *)addr >= (uint8_t *)g_mmap_arena_base &&
        (uint8_t *)addr + length <= (uint8_t *)g_mmap_arena_base + g_mmap_arena_size) {
      if (prot != BIONIC_PROT_NONE) memset(addr, 0, length);   /* arena is committed */
      if (fixed_n < 3)
        debugPrintf("[mmap] MAP_FIXED %u KB @ %p (arena) -> in place\n", (unsigned)(length >> 10), addr);
      fixed_n++;
      return addr;
    }
    if (fb_fixed(addr, length, prot)) {      /* heap-backed fallback block: in place */
      if (fixed_n < 3)
        debugPrintf("[mmap] MAP_FIXED %u KB @ %p (fallback) -> in place\n", (unsigned)(length >> 10), addr);
      fixed_n++;
      return addr;
    }
    debugPrintf("[mmap] MAP_FIXED %u KB @ %p prot=0x%x UNOWNED -> legacy path\n",
                (unsigned)(length >> 10), addr, prot);
  }

  /* Build #288: big-mmap census (Unity Dynamic Heap class). Counted for every
   * qualifying request, whichever path serves it; reported at the first
   * oc125 alloc fail. */
  const int c288q = c288_qual(length, prot, flags);
  if (c288q) __atomic_add_fetch(&g_c288_req, 1, __ATOMIC_RELAXED);
  int c413q = 0;   /* #413: this request was charged to the heap-fallback budget */

  // Big anonymous PROT_NONE reservations -> stack-region OC arena: cheap address
  // space now, physical aliased in on the later mprotect(RW). On a full window we
  // fall through to the heap-backed arena below (no behaviour change there).
  if (oc_nwin && length >= MMAP_BIG_THRESH &&
      (flags & BIONIC_MAP_ANONYMOUS) && prot == BIONIC_PROT_NONE) {
    size_t ocres = 0;
    mutexLock(&g_mmap_lock);
    void *op = oc_alloc_locked(length, &ocres);
    mutexUnlock(&g_mmap_lock);
    if (op) {
      __atomic_add_fetch(&g_c288_oc, 1, __ATOMIC_RELAXED);   /* #288 census */
      /* #412: name the caller. Every big over-map reserve is one 256 MB block
       * of the engine's Dynamic Heap, and the only way left to make the demand
       * fit the armed windows is to know WHICH libunity call site asks for it
       * (the bucket one comes from the AssetManager path in initJni, the growth
       * ones from the job/scene loader). `lr` is the instruction after the call
       * into this shim, so `lr - [mod] libunity.so virtbase` is its VA in
       * libunity.so. */
      debugPrintf("[mmap] %u MB (prot=0x0 anon=1) -> %p  [OC reserve %u MB] lr=%p\n",
                  (unsigned)(length >> 20), op, (unsigned)(ocres >> 20),
                  __builtin_return_address(0));
      ledger_add(op, ocres < length ? ocres : length, "oc");
      return op;   // reserved-only; committed lazily via mprotect_fake
    }
    /* #413: an over-map reserve (len = size + ua - PAGE) that no OC window can
     * hold now goes to the heap-backed fallback under a budget.
     *
     * #412 measured the ceiling of the window-only strategy: the layout armed
     * 1472 + 128 + 128 + 64 MB, so window 0 held exactly five 256 MB blocks
     * (1280/1472, 192 MB left -- 64 MB short of a sixth), the next reserve got
     * `[oc406] no window slot ... MAP_FAILED`, and Unity walked its NULL-writer
     * OOM path one second into frame 0 (`pc=libunity+0x122962c`, `str wzr,[x0,#16]`,
     * x0=0, far=0x10). #411 died the same way later only because its layout gave
     * six slots (832 + 832 MB). The stack region has ~1792 MB of armable VA and
     * floor(hole/256) slots is 5..6 by ASLR luck, while the engine's Dynamic
     * Heap keeps growing past six 256 MB blocks, so window VA alone can never
     * cover the demand.
     * #406 refused this fallback because the kept-only block promises its tail
     * through svcMapPhysicalMemory, which this process cannot obtain. That does
     * not apply to the plain fallback: it backs the whole kept block with real
     * newlib pages (`[fb129] phantom tail` covers only the alignment slack), and
     * the heap here is a 2960 MB claim with ~570 MB in use, so newlib serves a
     * few blocks from its untouched top. Cap the total so a run can never eat
     * the heap the engine needs later: over budget -> MAP_FAILED as before. */
    if (((length + MMAP_PAGE) % MMAP_UNITY_ALIGN) == 0 &&
        length + MMAP_PAGE >= 2 * MMAP_UNITY_ALIGN) {
      unsigned mb413 = (unsigned)(length >> 20);
      /* #414: the engine block is `length + PAGE - MMAP_UNITY_ALIGN` bytes
       * ([fb129] 327676 KB request -> 256 MB block). #513: the heap-fallback
       * path backs the whole engine block again ([fb513]), so charge the full
       * block to the budget (cap 1280 MB -> up to five blocks). */
      unsigned mb413_block = (unsigned)
          ((length + MMAP_PAGE - MMAP_UNITY_ALIGN + ((size_t)1 << 20) - 1) >> 20);
      if (mb413_block < 1u) mb413_block = 1u;
      unsigned mb413_real = mb413_block;
      unsigned used413 = __atomic_load_n(&g_oc413_fb_mb, __ATOMIC_RELAXED);
      if (used413 + mb413_real > (unsigned)OC413_FALLBACK_MAX_MB) {
        debugPrintf("[oc413] over-map %u MB over heap-fallback budget (%u/%u MB) -> MAP_FAILED lr=%p\n",
                    mb413, used413, (unsigned)OC413_FALLBACK_MAX_MB,
                    __builtin_return_address(0));
        errno = ENOMEM; return (void *)-1;
      }
      __atomic_add_fetch(&g_oc413_fb_mb, mb413_real, __ATOMIC_RELAXED);
      unsigned n413 = __atomic_add_fetch(&g_oc413_fb_blocks, 1, __ATOMIC_RELAXED);
      {
        extern char *fake_heap_end;   /* main.c: end of the newlib arena */
        const uintptr_t brk425 = (uintptr_t)sbrk(0);
        const unsigned long room425 = (fake_heap_end && brk425)
            ? (unsigned long)(((uintptr_t)fake_heap_end - brk425) >> 20) : 0ul;
        debugPrintf("[oc413] no window slot for %u MB over-map -> heap fallback #%u "
                    "(budget %u/%u MB, kept %u of %u MB block, brk-room %lu MB) lr=%p\n", mb413, n413,
                    used413 + mb413_real, (unsigned)OC413_FALLBACK_MAX_MB, mb413_real,
                    mb413_block, room425, __builtin_return_address(0));
      }
      c413q = mb413_real;
    } else {
      debugPrintf("[mmap] OC window full for %u MB -> heap-backed arena\n",
                  (unsigned)(length >> 20));
    }
  }

  size_t reserved = 0;
  mutexLock(&g_mmap_lock);
  mmap_arena_init_locked();
  void *p = mmap_arena_alloc_locked(length, &reserved);
  mutexUnlock(&g_mmap_lock);
  if (!p && length <= g_mmap_arena_size)
    __atomic_add_fetch(&g_c289_arena_spill, 1, __ATOMIC_RELAXED);   /* #289 arena spill */
  if (length >= MMAP_BIG_THRESH)
    debugPrintf("[mmap] %u MB (prot=0x%x anon=%d) -> %p  [reserved %u MB]\n",
                (unsigned)(length >> 20), prot, !!(flags & BIONIC_MAP_ANONYMOUS), p,
                (unsigned)(reserved >> 20));
  /* A file-backed map must be contiguous and fully readable. When the arena can
   * only give a tail-overflow reservation (reserved < length) we'd read just
   * `fill` bytes and leave the tail unfilled -- silently truncating the file in
   * RAM. For global-metadata.dat that nulls out System.Object (Class::Init NULL).
   * Hand any short-reserved file map to newlib, which backs the whole length. */
  if (p && !(flags & BIONIC_MAP_ANONYMOUS) && fd >= 0 && reserved < length) {
    mutexLock(&g_mmap_lock);
    mmap_arena_free(p, length);
    mutexUnlock(&g_mmap_lock);
    debugPrintf("[mmap] file fd=%d len=%zu: arena tail-overflow (reserved=%zu) -> newlib\n",
                fd, length, reserved);
    p = NULL;
  }
  if (!p) {
    // Arena exhausted (Unity's 9 pools fill it). Route the request to newlib's free
    // heap regardless of size -- il2cpp's resource-extraction maps can exceed 64MB,
    // and rejecting them is what NULL-derefs the engine. Only a genuinely huge map
    // (> newlib free) will fail, and we log that distinctly.
    void *q = mmap_fallback(length, prot, flags, fd, offset, __builtin_return_address(0));
    if (q) {
      if (c288q) __atomic_add_fetch(&g_c288_fb, 1, __ATOMIC_RELAXED);   /* #288 census */
      ledger_add(q, length, "fallback");
      if (!(flags & BIONIC_MAP_ANONYMOUS) && fd >= 0 && (prot & BIONIC_PROT_WRITE))
        wb_register(q, length, fd, offset);
      return q;
    }
    if (c288q) __atomic_add_fetch(&g_c288_null, 1, __ATOMIC_RELAXED);   /* #288 census */
    if (c413q) {   /* #413/#414: give the budget back -- nothing was served */
      __atomic_sub_fetch(&g_oc413_fb_mb, (unsigned)c413q, __ATOMIC_RELAXED);
      __atomic_sub_fetch(&g_oc413_fb_blocks, 1, __ATOMIC_RELAXED);
      debugPrintf("[oc413] heap fallback FAILED for %u MB -> budget released (%u/%u MB)\n",
                  (unsigned)(length >> 20),
                  __atomic_load_n(&g_oc413_fb_mb, __ATOMIC_RELAXED),
                  (unsigned)OC413_FALLBACK_MAX_MB);
    }
    {
      static unsigned af_n = 0;
      unsigned an = ++af_n;
      if (an <= 12u || (an & 63u) == 0u)
        debugPrintf("[mmap] arena FULL and newlib fallback FAILED for %u MB (out of RAM) (#%u)\n",
                    (unsigned)(length >> 20), an);
    }
    errno = ENOMEM; return (void *)-1;
  }

  /* #288 census: reached only with p non-NULL, i.e. arena-served. */
  if (c288q) __atomic_add_fetch(&g_c288_arena, 1, __ATOMIC_RELAXED);

  // Never touch beyond what we actually reserved in-arena (tail over-maps reserve
  // less than the requested length; the spill lives past the arena and is trimmed).
  size_t fill = length < reserved ? length : reserved;
  ledger_add(p, fill, "arena");

  if (g_overcommit) {
    // PROT_NONE reservation: address space only, no physical -- the whole point.
    // The engine commits the sub-ranges it uses later via mprotect(RW).
    if (prot == BIONIC_PROT_NONE) return p;
    // Otherwise commit now (anon RW, file maps): svcMapPhysicalMemory zero-fills,
    // so anon needs no memset; file maps read their contents over the zeros.
    arena_commit_range(p, fill);
    if (!(flags & BIONIC_MAP_ANONYMOUS) && fd >= 0) {
      file_copy_private(fd, p, fill, offset);   /* #394: private fd, no position theft */
      if (prot & BIONIC_PROT_WRITE) wb_register(p, fill, fd, offset);
    }
    return p;
  }

  if (flags & BIONIC_MAP_ANONYMOUS) {
    memset(p, 0, fill);   // anonymous memory must read back as zero
  } else {
    // File-backed mapping: pull [offset, offset+fill) into RAM (no real mmap).
    // #394: through a private fd when the path is known (see file_copy_private).
    long got = 0;
    if (fd >= 0) got = file_copy_private(fd, p, fill, offset);
    if ((size_t)got < fill) memset((char *)p + got, 0, fill - (size_t)got);
    if (fd >= 0)
      debugPrintf("[mmap] file map fd=%d len=%zu reserved=%zu fill=%zu got=%ld%s\n",
                  fd, length, reserved, fill, got,
                  ((size_t)got < length) ? "  *** TRUNCATED ***" : "");
    if (fd >= 0 && (prot & BIONIC_PROT_WRITE)) wb_register(p, fill, fd, offset);
  }
  return p;
}

/* Build #117: writable file-backed mmap write-back. Our mmap is a RAM copy:
 * file bytes are read in at mmap time and writes to the mapping never reach
 * the file, so files produced through a writable mapping (il2cpp's extracted
 * global-metadata.dat) land truncated on disk -- the reason main.c used to
 * force a full re-extract every boot. Track writable file maps and write
 * their contents back on munmap so the extracted files persist intact. */
#define WB_MAX 64
typedef struct { void *addr; size_t len; int fd; long off; int duped; } WbMap;
static WbMap g_wb[WB_MAX];
static int g_wb_n = 0;

static void wb_register(void *addr, size_t len, int fd, long off) {
  int d = dup(fd);
  mutexLock(&g_mmap_lock);
  if (g_wb_n < WB_MAX) {
    WbMap *w = &g_wb[g_wb_n++];
    w->addr = addr; w->len = len; w->fd = (d >= 0 ? d : fd);
    w->off = off; w->duped = (d >= 0);
    debugPrintf("[mmap] wb-track %p len=%zu fd=%d off=%ld\n", addr, len, w->fd, off);
  } else {
    if (d >= 0) close(d);
    debugPrintf("[mmap] wb table FULL: %p not tracked (no write-back)\n", addr);
  }
  mutexUnlock(&g_mmap_lock);
}

static void wb_flush(void *addr, size_t length) {
  for (;;) {
    WbMap w; int found = 0;
    mutexLock(&g_mmap_lock);
    for (int i = 0; i < g_wb_n; i++) {
      uint8_t *a0 = (uint8_t *)g_wb[i].addr, *a1 = a0 + g_wb[i].len;
      uint8_t *b0 = (uint8_t *)addr,        *b1 = b0 + length;
      if (b0 < a1 && b1 > a0) { w = g_wb[i]; found = 1; break; }
    }
    mutexUnlock(&g_mmap_lock);
    if (!found) return;
    uint8_t *rs = (uint8_t *)w.addr, *re = rs + w.len;
    uint8_t *us = (uint8_t *)addr,   *ue = us + length;
    uint8_t *s = us > rs ? us : rs;
    uint8_t *e = ue < re ? ue : re;
    long foff = w.off + (long)(s - rs);
    size_t n = (size_t)(e - s), done = 0;
    if (lseek(w.fd, foff, SEEK_SET) >= 0)
      while (done < n) { long r = write(w.fd, s + done, n - done); if (r <= 0) break; done += (size_t)r; }
    debugPrintf("[mmap] wb-flush %p +%zu -> fd=%d off=%ld wrote=%zu%s\n",
                (void *)s, n, w.fd, foff, done, done < n ? "  *** SHORT ***" : "");
    if (us <= rs && ue >= re) {
      /* fully unmapped: drop the record */
      mutexLock(&g_mmap_lock);
      for (int i = 0; i < g_wb_n; i++)
        if (g_wb[i].addr == w.addr && g_wb[i].len == w.len) {
          if (g_wb[i].duped) close(g_wb[i].fd);
          g_wb[i] = g_wb[--g_wb_n];
          break;
        }
      mutexUnlock(&g_mmap_lock);
    } else {
      return;  /* partial munmap: keep the record for the rest */
    }
  }
}

int munmap_fake(void *addr, size_t length) {
  fb_phantom_watch("munmap");   /* #513 */
  /* Build #129: a fallback phantom-tail trim is a no-op -- the VA was never
   * allocated, and letting it reach the per-block accounting could free
   * pages of a newer allocation that reused the slack in the meantime. */
  if (fb_phantom_match(addr, length, 1)) return 0;
  wb_flush(addr, length);   /* Build #117: persist writable file maps first */
  /* Heap-backed fallback block(s): per-page accounting. A HEAD/TAIL trim of an aligned
   * reservation (Baselib_Memory_AllocatePages) must NOT free the block -- the middle is
   * still live (see the FIX note above mmap_fallback). */
  ledger_del(addr, length);
  if (fb_munmap(addr, length)) return 0;
  if (oc_contains(addr)) {                   // stack-region OC reservation
    mutexLock(&g_mmap_lock);
    oc_free_locked(addr, length);
    mutexUnlock(&g_mmap_lock);
    return 0;
  }
  arena_decommit_range(addr, length);       // reclaim physical (overcommit only)
  mmap_arena_free(addr, length);            // unreserve address space
  return 0;
}

// In overcommit mode mprotect drives commit/decommit: RW/R commits physical at
// the alias address, PROT_NONE decommits it (safe -- reuse re-mprotects to RW).
// In heap-backed mode the arena is always RW so this is a no-op.
int mprotect_fake(void *addr, size_t len, int prot) {
  fb_phantom_watch("mprotect");   /* #513 */
  /* Diagnostic (fires even heap-backed): measure Unity's commit pattern so we can
   * confirm it commits PROT_NONE reservations via mprotect(RW) and size the
   * overcommit commit-pool. Tracks cumulative RW-commit vs PROT_NONE-decommit
   * bytes that fall inside the mmap arena (= Unity's live committed footprint). */
  {
    static size_t rw_b = 0, none_b = 0;
    static unsigned rw_n = 0, none_n = 0, oth_n = 0;
    int in_arena = g_mmap_arena_base &&
                   (uint8_t *)addr >= (uint8_t *)g_mmap_arena_base &&
                   (uint8_t *)addr <  (uint8_t *)g_mmap_arena_base + g_mmap_arena_size;
    if (prot == BIONIC_PROT_NONE)       { none_n++; if (in_arena) none_b += len; }
    else if (prot & BIONIC_PROT_WRITE)  { rw_n++;   if (in_arena) rw_b   += len; }
    else                                  oth_n++;
    if (TRACE_MPROT && (len >= 4u * 1024 * 1024 || ((rw_n + none_n) & 0x7F) == 0))
      debugPrintf("[mprot] addr=%p len=%zuKB prot=0x%x arena=%d | RW %u/%zuMB NONE %u/%zuMB oth %u  net=%zdMB\n",
                  addr, len >> 10, prot, in_arena, rw_n, rw_b >> 20, none_n, none_b >> 20, oth_n,
                  (ssize_t)(rw_b - none_b) >> 20);
  }
  /* #492: mprotect on a heap-backed fallback block. #491: the four 320 MB
   * reserves that did not fit the OC windows became 256 MB newlib blocks
   * (1024 MB of heap), while every OC-hosted reserve only ever received one
   * 64 MB mprotect-rw at its base ([oc371] #5..#18). mprotect on fallback
   * blocks was a silent no-op, so log the real commit pattern here: if these
   * blocks also only get their first 64 MB protected, #493 can stop spending
   * the full 256 MB heap on each of them. */
  {
    size_t off = 0, blen = 0;
    int bi = -1;
    {
      int nfb = __atomic_load_n(&g_fb_n, __ATOMIC_ACQUIRE);
      for (int i = 0; i < nfb && i < MMAP_FALLBACK_MAX; i++) {
        uint8_t *b = g_fb[i].ptr;
        size_t l = __atomic_load_n(&g_fb[i].len, __ATOMIC_ACQUIRE);
        if (b && l && (uint8_t *)addr >= b && (uint8_t *)addr < b + l) {
          bi = i; off = (size_t)((uint8_t *)addr - b); blen = l; break;
        }
      }
    }
    if (bi >= 0) {
      static unsigned mp492_n = 0;
      static size_t mp492_max[MMAP_FALLBACK_MAX];
      unsigned n = ++mp492_n;
      int show = (n <= 48u || (n & 127u) == 0u);
      if (show)
        debugPrintf("[mp492] #%u block=%d +%u KB len=%u KB prot=0x%x (block %u MB) lr=%p\n",
                    n, bi, (unsigned)(off >> 10), (unsigned)(len >> 10), (unsigned)prot,
                    (unsigned)(blen >> 20), __builtin_return_address(0));
      if (bi < MMAP_FALLBACK_MAX && off + len > mp492_max[bi]) {
        mp492_max[bi] = off + len;
        if (show)
          debugPrintf("[mp492] block=%d highest protected now %u KB of %u KB\n",
                      bi, (unsigned)(mp492_max[bi] >> 10), (unsigned)(blen >> 10));
      }
    } else if (fb_phantom_match(addr, len, 0)) {
      /* #493: a mprotect beyond the 64 MB kept part of a fallback over-map
       * block lands in the guarded phantom span -- log it so the next run
       * shows if Unity ever needs more than the first 64 MB of a block. */
      static unsigned mp493_n = 0;
      if (mp493_n++ < 16u)
        debugPrintf("[mp493] mprotect inside fallback PHANTOM tail %p len=%zu KB prot=0x%x lr=%p\n",
                    addr, len >> 10, (unsigned)prot, __builtin_return_address(0));
    }
  }
  /* Build #126: protection changes inside a phantom tail are no-ops --
   * nothing is bitmap-reserved there, and committing would alias pool
   * pages over whatever reservation later reused the slack. */
  if (oc_contains(addr) && oc_phantom_match(addr, len, 0)) return 0;
  if (oc_contains(addr)) {
    // OC reservation being committed/decommitted. PROT_NONE releases the backing
    // pool page for reuse (see oc_decommit_locked); RW commits it.
    {
      /* #371: caller is the engine here (mprotect_fake is exported to it), so
       * this line names the libunity code that asks for the protect change. */
      oc371_event(prot == BIONIC_PROT_NONE ? "mprotect-none" : "mprotect-rw",
                  (uintptr_t)addr, len, (unsigned)prot, __builtin_return_address(0));
      mutexLock(&g_mmap_lock);
      if (prot == BIONIC_PROT_NONE) oc_decommit_locked(addr, len);   /* recycle */
      else if (oc_commit_locked(addr, len)) {
        mutexUnlock(&g_mmap_lock);
        /* Build #130: a commit that could not be backed must fail the
         * mprotect (Linux semantics) so the allocator's own error path
         * engages, instead of the previous silent success that left the
         * range unmapped and crashed on first touch (test #129). */
        errno = ENOMEM;
        return -1;
      }
      mutexUnlock(&g_mmap_lock);
    }
    return 0;
  }
  if (!g_overcommit) return 0;
  if (prot == BIONIC_PROT_NONE) arena_decommit_range(addr, len);
  else                          arena_commit_range(addr, len);
  return 0;
}
// madvise(MADV_DONTNEED): overcommit zeroes-but-keeps (see arena_dontneed_range);
// heap-backed leaves pages as-is (always RW-backed).
int madvise_fake(void *addr, size_t len, int advice) {
  if (g_overcommit && advice == BIONIC_MADV_DONTNEED) arena_dontneed_range(addr, len);
  return 0;
}

// ---------------------------------------------------------------------------
// filesystem odds and ends
// ---------------------------------------------------------------------------

char *realpath_fake(const char *path, char *resolved) {
  if (!path) return NULL;          /* POSIX: realpath(NULL,..) is an error, not a crash */
  if (!resolved) resolved = malloc(0x1000);
  strcpy(resolved, path);
  return resolved;
}
int strerror_r_fake(int err, char *buf, size_t len) { snprintf(buf, len, "%s", strerror(err)); return 0; }
int statvfs_fake(const char *path, void *buf) { (void)path; memset(buf, 0, 0x70); return 0; }
int statfs_fake(const char *path, void *buf) { (void)path; memset(buf, 0, 0x78); return 0; }

// Synthetic /proc and /sys files. Unity reads /proc/meminfo (MemTotal) to size
// its allocator reservations and /proc/cpuinfo + /sys cpu range to count cores
// for the job system. We report ~1 GB (NOT the real ~3 GB) so the engine's big
// 256MB-block dynamic-heap reservations stay within our mmap arena -- the arena
// is the real backing and has headroom, but Unity must not try to reserve 3 GB
// of address space up front. 3 cores (homebrew gets 0-2).
static const char *synthetic_proc(const char *path) {
  if (!path) return NULL;
  if (!strcmp(path, "/proc/meminfo"))
    return "MemTotal:        524288 kB\n"
           "MemFree:         393216 kB\n"
           "MemAvailable:    393216 kB\n"
           "Buffers:              0 kB\n"
           "Cached:               0 kB\n"
           "SwapTotal:            0 kB\n"
           "SwapFree:             0 kB\n";
  /* #302: one blank-line-separated block per core, in the real Android shape.
   * The old single block (three bare "processor" lines followed by one shared
   * Features block) is not what a Linux cpuinfo looks like, and b301's engine
   * printed "Cores = 0" / "0 big, 0 little" right after reading this file. */
  if (!strcmp(path, "/proc/cpuinfo"))
    return "processor\t: 0\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\n"
           "CPU architecture: 8\n"
           "CPU variant\t: 0x0\n"
           "CPU part\t: 0xd03\n"
           "CPU revision\t: 4\n"
           "\n"
           "processor\t: 1\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\n"
           "CPU architecture: 8\n"
           "CPU variant\t: 0x0\n"
           "CPU part\t: 0xd03\n"
           "CPU revision\t: 4\n"
           "\n"
           "processor\t: 2\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\n"
           "CPU architecture: 8\n"
           "CPU variant\t: 0x0\n"
           "CPU part\t: 0xd03\n"
           "CPU revision\t: 4\n"
           "\n";
  if (strstr(path, "cpu_capacity")) return "1024\n";
  if (strstr(path, "cpuinfo_max_freq") || strstr(path, "scaling_max_freq")) return "1785000\n";
  if (strstr(path, "cpuinfo_min_freq") || strstr(path, "scaling_min_freq")) return "1020000\n";
  if (strstr(path, "/cpu/possible") || strstr(path, "/cpu/present") || strstr(path, "/cpu/online"))
    return "0-2\n";
  if (!strncmp(path, "/proc/", 6) || !strncmp(path, "/sys/", 5)) return ""; // empty for the rest
  return NULL;
}

// ---------------------------------------------------------------------------
// Locked open/close. newlib's FILE table is shared process-wide, and the engine
// opens and closes bundle files from several worker threads at once. Anything
// ELSE in the port that touches that table -- nx_pointer writing pointer.cfg
// from the render thread, for one -- has to serialise against them, so both
// sides funnel through this one mutex. fopen/fclose are SD round-trips measured
// in milliseconds, so the lock costs nothing measurable.
//
// Exported (see the declarations in android_native_unity.c) for non-engine
// callers; fopen_fake/fclose_fake below are the engine's own entry points.
// ---------------------------------------------------------------------------
/* Build #347: same defect as g_synth_lock above, on the other half of the
 * /proc path. /proc/meminfo is read through fopen(), and the meminfo text is
 * handed to fmemopen() under this lock -- so a Mutex left owned by a dead
 * thread let two fopen() calls share one strdup'ed buffer, and #346 then
 * reported "Memory = 0mb" (i.e. it read no MemTotal at all) even though it had
 * just fetched the 512 MB text. A CAS lock cannot be left owned. */
static fx_lock_t g_stdio_lock;   /* zero-init == unlocked */

FILE *nx_fopen_locked(const char *path, const char *mode) {
  fx_lock(&g_stdio_lock);
  FILE *f = fopen(path, mode);
  fx_unlock(&g_stdio_lock);
  return f;
}

int nx_fclose_locked(FILE *f) {
  fx_lock(&g_stdio_lock);
  int r = fclose(f);
  fx_unlock(&g_stdio_lock);
  return r;
}

static FILE *fmemopen_locked(void *buf, size_t n, const char *mode) {
  fx_lock(&g_stdio_lock);
  FILE *f = fmemopen(buf, n, mode);
  fx_unlock(&g_stdio_lock);
  return f;
}

/* ---------------- #349: the constant /proc and /sys nodes as REAL files ----
 * #348 handed the engine 543 B of /proc/cpuinfo and 189 B of /proc/meminfo on
 * the very same descriptors as the healthy #347 -- and still printed
 *     Unity: SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb
 * (healthy runs: 3 cores / 512mb). Every run with that line (b337vm, b340,
 * b344, b346, b348) lost its Internal-ErrorShader/Soft.psd builtin resources,
 * never started Addressables, bound 439-732 MonoBehaviours to "script unknown"
 * and finally faulted in libunity+0xc4e4ac reading a table with an index of
 * -64 (x10 = 0x07fffffe after `lsr w10, w8, #5` with w8 = -64). Every run
 * without it (b335, b341, b342, b345, b347) reached the title screen. So the
 * bytes the engine asked for did not arrive intact, whichever consumer path
 * inside our shim lost them. Stop serving these nodes through the shim: write
 * each small constant node ONCE per boot as its own real file and let the
 * engine's open/read/lseek/fstat/fopen/fgets all see the same file. Files are
 * written only when missing or the wrong length, so nothing truncates under a
 * concurrent reader (the #344 failure); /proc/self/maps stays in memory -- it
 * is 16 KB, it changes per call, and the engine opens it dozens of times per
 * load. The in-memory path remains as the fallback when the SD write fails.
 * ------------------------------------------------------------------------- */
#define SYNTH349_DIR ".proc349"

static int synth349_local(const char *path, char *out, size_t n) {
  if (!path) return 0;
  if (strncmp(path, "/proc/", 6) && strncmp(path, "/sys/", 5)) return 0;
  if (!strcmp(path, "/proc/self/maps") || !strcmp(path, "/proc/self/smaps")) return 0;
  char name[224]; size_t j = 0;
  for (size_t i = 0; path[i] && j + 1 < sizeof name; i++) {
    char c = path[i];
    if (c == '/') { if (j == 0) continue; c = '_'; }
    name[j++] = c;
  }
  name[j] = '\0';
  snprintf(out, n, "%s/%s", game_path(SYNTH349_DIR), name);
  return 1;
}

/* #349: access() goes through imports.c's access_impl(), which stats the REAL
 * path -- so it must agree with open() about these nodes or the engine would
 * skip a file it can actually read. */
int synth349_exists(const char *path) {
  char local[320];
  struct stat st;
  return synth349_local(path, local, sizeof local) && stat(local, &st) == 0;
}

static int synth349_open_real(const char *path) {
  char local[320];
  if (!synth349_local(path, local, sizeof local)) return -1;
  int fd = open(local, O_RDONLY, 0);
  if (fd < 0) return -1;
  debugPrintf("[proc349] open %s -> fd %d [real file %s]\n", path, fd, local);
  /* #356: this open bypasses open_fake(), so it never bumped the read cache's
   * generation for this fd number. rc_cacheable[fd] and every block cached for
   * the PREVIOUS file on that number survived, and a read here could be served
   * from them (#355 only fixed the generation compare, not the missing bump).
   * Drop them and keep these tiny nodes out of the cache entirely. */
  rc_mark(fd, 0);
  twin_track(fd, path);
  { struct stat sts;                              /* #357: prove the bytes on disk */
    if (fstat(fd, &sts) == 0)
      debugPrintf("[size357] %s fd=%d size=%lld\n", path, fd, (long long)sts.st_size); }
  return fd;
}

static FILE *synth349_fopen_real(const char *path, const char *mode) {
  char local[320];
  if (!synth349_local(path, local, sizeof local)) return NULL;
  FILE *f = nx_fopen_locked(local, mode);
  if (!f) return NULL;
  int fd = fileno(f);
  debugPrintf("[proc349] fopen %s -> %s [real file fd %d]\n", path, local, fd);
  rc_mark(fd, 0);      /* #356: same stale-cache hole as the raw open above */
  twin_track(fd, path);
  { struct stat sts;                              /* #357: prove the bytes on disk */
    if (fstat(fd, &sts) == 0)
      debugPrintf("[size357] fopen %s fd=%d size=%lld\n", path, fd, (long long)sts.st_size); }
  return f;
}

/* #349: write (or keep) the real twin of every small constant node. Called
 * once from main before any engine thread exists, so no reader can see a
 * half-written file; a later boot keeps the files when the length matches. */
void synth349_prepare(void) {
  static const char *const nodes[] = {
    "/proc/cpuinfo", "/proc/meminfo",
    "/sys/devices/system/cpu/present",
    "/sys/devices/system/cpu/possible",
    "/sys/devices/system/cpu/online",
    "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq",
    "/sys/devices/system/cpu/cpu1/cpufreq/cpuinfo_max_freq",
    "/sys/devices/system/cpu/cpu2/cpufreq/cpuinfo_max_freq",
    "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq",
    "/sys/devices/system/cpu/cpu1/cpufreq/cpuinfo_min_freq",
    "/sys/devices/system/cpu/cpu2/cpufreq/cpuinfo_min_freq",
    "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq",
    "/sys/devices/system/cpu/cpu1/cpufreq/scaling_max_freq",
    "/sys/devices/system/cpu/cpu2/cpufreq/scaling_max_freq",
    "/sys/devices/system/cpu/cpu0/cpu_capacity",
    "/sys/devices/system/cpu/cpu1/cpu_capacity",
    "/sys/devices/system/cpu/cpu2/cpu_capacity",
  };
  char dir[320];
  snprintf(dir, sizeof dir, "%s", game_path(SYNTH349_DIR));
  mkdir_p_dir(dir);
  int wrote = 0, kept = 0, failed = 0;
  for (unsigned i = 0; i < sizeof nodes / sizeof nodes[0]; i++) {
    const char *text = synthetic_proc(nodes[i]);
    if (!text || !*text) continue;
    size_t len = strlen(text);
    char local[320];
    if (!synth349_local(nodes[i], local, sizeof local)) continue;
    struct stat st;
    if (stat(local, &st) == 0 && (size_t)st.st_size == len) { kept++; continue; }
    int fd = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { failed++; continue; }
    size_t done = 0;
    while (done < len) {
      ssize_t w = write(fd, text + done, len - done);
      if (w <= 0) break;
      done += (size_t)w;
    }
    close(fd);
    if (done == len) wrote++; else failed++;
  }
  debugPrintf("[proc349] constant /proc + /sys nodes: %d written into %s, %d kept, %d failed\n",
              wrote, dir, kept, failed);
}

// a buffered fopen for the big .mvgl archives: the engine issues many small
// reads/seeks and the fsdev round-trips dominate without a large buffer.
FILE *fopen_fake(const char *path, const char *mode) {
  path = nx_fonts_resolve(path);   /* Switch system fonts as /system/fonts */
  path = casetest_redirect(path);
  { FILE *r349 = synth349_fopen_real(path, mode);   /* #349: cpuinfo/meminfo */
    if (r349) return r349; }
  const char *synth = synthetic_proc(path);
  if (synth) {
    size_t n = strlen(synth);
    FILE *sf = fmemopen_locked((void *)strdup(synth), n ? n : 1, "r");
    /* #347: the fopen half of the /proc path (meminfo arrives here). */
    if (strstr(path, "meminfo") || strstr(path, "cpuinfo"))
      debugPrintf("[proc347] fopen %s -> %s, %zu B\n", path, sf ? "fmemopen" : "FAILED", n);
    return sf;
  }
  const int writing = strpbrk(mode, "wa+") != NULL;
  if (!writing) {
    void *data = NULL; size_t size = 0;
    if (asset_pack_read_all_path(path, &data, &size)) {
      FILE *pf = fmemopen_locked(data, size ? size : 1, "r");
      if (pf) { debugPrintf("[io] fopen(%s,%s) -> %p [pack]\n", path, mode, (void *)pf); return pf; }
      free(data);
    }
  }
  FILE *f = nx_fopen_locked(path, mode);
  if (!f && writing) {            // save file: create the subdir and retry
    mkdir_parents(path);
    f = nx_fopen_locked(path, mode);
  }
  if (!f && !writing && strchr(mode, 'r')) {
    char alt[320];
    if (basename_fallback(path, alt, sizeof(alt)))
      f = nx_fopen_locked(alt, mode);
  }
  if (!f)
    return NULL;
  debugPrintf("[io] fopen(%s,%s) -> %p\n", path, mode, (void *)f);
  if (strchr(mode, 'r')) {
    const char *ext = strrchr(path, '.');
    if (ext && strcasecmp(ext, ".mvgl") == 0)
      setvbuf(f, NULL, _IOFBF, 256 * 1024);
  }
  return f;
}

// ---------------------------------------------------------------------------
// stdio over the fake bionic __sF (stdin/stdout/stderr). libc++_shared wires
// std::cout/cerr/cin to &__sF[1]/[2]/[0]; these wrappers absorb writes to those
// fake FILEs and forward everything else to newlib.
// ---------------------------------------------------------------------------

uint8_t fake_sF[3][0x100]; // referenced by imports.c (__sF / std{in,out,err})

static int is_fake_file(const void *f) {
  const uint8_t *p = f;
  const uint8_t *base = (const uint8_t *)fake_sF;
  return p >= base && p < base + sizeof(fake_sF);
}

size_t fwrite_fake(const void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f)) {
#if DEBUG_LOG
    static char buf[0x400];
    const size_t total = size * n < sizeof(buf) - 1 ? size * n : sizeof(buf) - 1;
    memcpy(buf, ptr, total); buf[total] = '\0';
    debugPrintf("stdio: %s", buf);
#endif
    return n;
  }
  return fwrite(ptr, size, n, f);
}
size_t fread_fake(void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f)) return 0;
  size_t r = fread(ptr, size, n, f);
  { int fd = fileno(f);                            /* #356: twin-node trace */
    if (twin_is(fd)) twin_log("fread", fd, (long)(size * n), (long)(r * size), ptr); }
  return r;
}
int fputc_fake(int c, FILE *f) { if (is_fake_file(f)) return c; return fputc(c, f); }
int fputs_fake(const char *s, FILE *f) { if (is_fake_file(f)) { debugPrintf("stdio: %s", s); return 0; } return fputs(s, f); }
int fflush_fake(FILE *f) { if (is_fake_file(f) || f == NULL) return 0; return fflush(f); }
int fclose_fake(FILE *f) { if (is_fake_file(f)) return 0; return nx_fclose_locked(f); }
int ferror_fake(FILE *f) { if (is_fake_file(f)) return 0; return ferror(f); }
int feof_fake(FILE *f) { if (is_fake_file(f)) return 1; return feof(f); }
int fileno_fake(FILE *f) { if (is_fake_file(f)) return ((const uint8_t *)f - &fake_sF[0][0]) / 0x100; return fileno(f); }
int fseek_fake(FILE *f, long off, int whence) { if (is_fake_file(f)) return -1; return fseek(f, off, whence); }
long ftell_fake(FILE *f) { if (is_fake_file(f)) return -1; return ftell(f); }
int getc_fake(FILE *f) { if (is_fake_file(f)) return -1; return getc(f); }
int fgetc_fake(FILE *f) { if (is_fake_file(f)) return -1; return fgetc(f); }
char *fgets_fake(char *s, int n, FILE *f) {
  if (is_fake_file(f)) return NULL;
  char *r = fgets(s, n, f);
  { int fd = fileno(f);                            /* #357: does libunity read lines? */
    if (twin_is(fd)) debugPrintf("[line357] fgets fd=%d n=%d -> %s '%s' %s\n",
                                 fd, n, r ? "line" : "EOF", r ? r : "", twin_name(fd)); }
  return r;
}
int ungetc_fake(int c, FILE *f) { if (is_fake_file(f)) return -1; return ungetc(c, f); }
void setbuf_fake(FILE *f, char *buf) { if (is_fake_file(f)) return; setbuf(f, buf); }

int fprintf_fake(FILE *f, const char *fmt, ...) {
  va_list va; va_start(va, fmt);
  int ret;
  if (is_fake_file(f)) {
#if DEBUG_LOG
    static char buf[0x400];
    ret = vsnprintf(buf, sizeof(buf), fmt, va);
    debugPrintf("stdio: %s", buf);
#else
    ret = 0;
#endif
  } else {
    ret = vfprintf(f, fmt, va);
  }
  va_end(va);
  return ret;
}
int vfprintf_fake(FILE *f, const char *fmt, va_list va) {
  if (is_fake_file(f)) {
#if DEBUG_LOG
    static char buf[0x400];
    int ret = vsnprintf(buf, sizeof(buf), fmt, va);
    debugPrintf("stdio: %s", buf);
    return ret;
#else
    return 0;
#endif
  }
  return vfprintf(f, fmt, va);
}

// ---------------------------------------------------------------------------
// fd routing: the native_app_glue command pipe lives in the fake-fd layer
// (android_native.c). Real files (small fds from open()) pass through to newlib.
// ---------------------------------------------------------------------------

/* ---------------- asset read cache ---------------- */
#define RC_BLOCK   (64u * 1024)
#define RC_NBLOCK  96u                  /* 96 * 64K = 6 MB (#350: was 384/24 MB) */
#define RC_MAXFD   64
/* #380: files larger than RC_MAX_BYTES (defined above, near the includes) are
 * not cached: run #379's dump left a 571237-byte read of base.apk (636,721,763
 * B against this 6 MB cache) as the only reader that never produced a byte, and
 * the miss path held rc_lock across each of its 64K SD reads. */
/* Build #355: the tag carries the fd's open GENERATION. (fd, blk) alone is not
 * an identity: open() hands the same small number straight back after a close,
 * so a block cached for the previous file on that number matched the new file's
 * tag and rc_pread served its bytes as a HIT. Every open bumps the counter and
 * drops the fd's blocks, so a reused number can never match an old tag. */
typedef struct { int fd; uint64_t blk; uint32_t len; uint32_t gen; } RcTag;
static RcTag    rc_tag[RC_NBLOCK];
static uint32_t rc_gen[RC_MAXFD];
static uint8_t *rc_data;
/* Build #354: CAS lock, NOT a libnx Mutex. This cache is entered from every
 * thread the engine reads files on, and a libnx Mutex publishes the owner's
 * kernel handle: once the thread that last locked it has exited, libnx cannot
 * arbitrate and the critical section runs unprotected (the defect #289 and
 * #347 already fixed elsewhere in this file). Lost arbitration here returns
 * stale or empty blocks -- #353 read /proc/cpuinfo through this cache and
 * logged "SystemInfo CPU = ARM64, Cores = 1, Memory = 0mb" (healthy: Cores = 3,
 * Memory = 512mb), then failed to bind every MonoBehaviour in the scene and
 * faulted at libunity+0xe344c0. The same cache also serves the asset reads, so
 * a lost block there is "The resource Internal-ErrorShader.shader could not be
 * loaded from the resource file!". */
static fx_lock_t rc_lock;
/* Build #429: one lock for every fallback that has to use the DESCRIPTOR's own
 * file position (lseek+read) on a file too big to cache, e.g. base.apk (fd 13,
 * 636 MB). #428's debug.log shows two loader threads (tid 4784571 and 4981174)
 * reading fd=13 at the same time, and both paths loop `read()` on the SHARED
 * position: fsdev short-reads, so a 709250-byte read is many iterations, and
 * another thread's lseek (= its own pread) lands between them. The bytes then
 * come from the wrong offset -- exactly "Read 32 bytes but expected 528" plus
 * every "referenced script ... missing". b361 never hit it because base.apk was
 * still cached and served positionally under rc_lock. The engine's own
 * lseek+read pairs cannot be serialised from here, but every sequence WE run
 * can, so two of our readers can no longer steal each other's position. */
static fx_lock_t plainpos_lock;
static volatile unsigned plainpos_contend;
/* #429: count the times two threads wanted the position at once -- that is the
 * exact condition that corrupted the asset bytes, so the log must say it. */
void plainpos_enter(void) {
  if (!fx_trylock(&plainpos_lock)) {
    unsigned c = __atomic_add_fetch(&plainpos_contend, 1, __ATOMIC_RELAXED);
    if ((c & 31u) == 1u)
      debugPrintf("[pp429] plain-position contention %u: two readers on one fd\n", c);
    fx_lock(&plainpos_lock);
  }
}
void plainpos_leave(void) { fx_unlock(&plainpos_lock); }
static int      rc_state;               /* 0=untried 1=ready -1=disabled */
static uint8_t  rc_cacheable[RC_MAXFD];
static unsigned long rc_hits, rc_fills;
void rc_mark(int fd, int on) {           /* called from open_fake/close_fake */
  if (fd < 0 || fd >= RC_MAXFD) return;
  fx_lock(&rc_lock);
  rc_cacheable[fd] = on ? 1 : 0;
  rc_gen[fd]++;                          /* #355: new generation for this number */
  if (rc_state == 1)                     /* fd numbers get reused: drop stale blocks */
    for (unsigned i = 0; i < RC_NBLOCK; i++) if (rc_tag[i].fd == fd) rc_tag[i].fd = -1;
  fx_unlock(&rc_lock);
}
static void rc_init(void) {
  if (rc_state) return;
  fx_lock(&rc_lock);
  if (!rc_state) {
    rc_data = (uint8_t *)malloc((size_t)RC_NBLOCK * RC_BLOCK);
    if (rc_data) {
      for (unsigned i = 0; i < RC_NBLOCK; i++) rc_tag[i].fd = -1;
      rc_state = 1;
      debugPrintf("[rc] asset read cache armed: %u blocks x %u KB = %u MB\n",
                  RC_NBLOCK, RC_BLOCK >> 10, (RC_NBLOCK * RC_BLOCK) >> 20);
    } else {
      rc_state = -1;
      debugPrintf("[rc] asset read cache DISABLED (alloc failed)\n");
    }
  }
  fx_unlock(&rc_lock);
}
/* Serve `count` bytes at absolute `off`. Returns bytes served, or -1 to say
 * "not cacheable, caller should do it the plain way". */
static long rc_pread(int fd, void *buf, size_t count, uint64_t off) {
  /* Pack handles carry their own cache, and their fds are outside the rc_*
   * table's range assumptions -- serve them directly. */
  if (synth_fd_is(fd)) return synth_fd_pread(fd, buf, count, (uint64_t)off);
  if (asset_pack_fd_is(fd)) return asset_pack_pread_fd(fd, buf, count, (long)off);
  if (fd < 0 || fd >= RC_MAXFD) return -1;
  rc_init();
  if (rc_state != 1 || !rc_cacheable[fd] || count == 0) return -1;
  size_t done = 0;
  /* #380: bounded try-lock, never a blocking one. A blocking fx_lock here spins
   * on svcSleepThread(0) with no way out, so one reader inside a slow SD read
   * parks every other reader in the process -- a black screen that no log can
   * explain (the wait is userspace, not a syscall). If the lock is busy the
   * caller simply reads plainly: correct bytes, just uncached. */
  int locked = 0;
  for (int i = 0; i < 1000; i++) {
    if (fx_trylock(&rc_lock)) { locked = 1; break; }
    svcSleepThread(0);
  }
  if (!locked) return -1;
  diag_in_fs(1);   /* #327: the watchdog must not pause us inside these reads */
  while (done < count) {
    uint64_t abs = off + done;
    uint64_t blk = abs / RC_BLOCK;
    unsigned idx = (unsigned)(((blk * 2654435761ull) ^ (unsigned)fd) % RC_NBLOCK);
    uint8_t *slot = rc_data + (size_t)idx * RC_BLOCK;
    uint32_t gen = rc_gen[fd];            /* #355: also part of the identity */
    if (rc_tag[idx].fd != fd || rc_tag[idx].blk != blk ||
        rc_tag[idx].gen != gen) {                           /* miss -> fill one block */
      /* #354: fill with the caller's file position saved and restored, under
       * the lock. The old code left the fd parked at the end of the block it
       * had just cached; with two threads holding the same descriptor (the
       * engine hands the same archive fd to several loaders) that position is
       * shared state and the next reader picked up the other thread's offset. */
      long saved = lseek(fd, 0, SEEK_CUR);
      if (lseek(fd, (long)(blk * RC_BLOCK), SEEK_SET) < 0) break;
      /* #380: name the fill in the thread's fs fields, so a dump says which
       * file and block a stuck SD read was serving (run #379 could only say
       * "stat '/switch/aota'", which was the waiter, not the holder). */
      char rop[32];
      snprintf(rop, sizeof rop, "rcfill fd=%d", fd);
      diag_fs_enter(rop, "64K block");
      size_t got = 0;
      while (got < RC_BLOCK) {
        long r = read(fd, slot + got, RC_BLOCK - got);
        if (r <= 0) break;
        got += (size_t)r;
      }
      diag_fs_leave();
      if (saved >= 0) lseek(fd, saved, SEEK_SET);
      rc_tag[idx].fd = fd; rc_tag[idx].blk = blk; rc_tag[idx].len = (uint32_t)got;
      rc_tag[idx].gen = gen;
      rc_fills++;
    } else rc_hits++;
    uint32_t blen  = rc_tag[idx].len;
    uint32_t inblk = (uint32_t)(abs - blk * RC_BLOCK);
    if (inblk >= blen) break;                    /* EOF inside this block */
    size_t n = blen - inblk;
    if (n > count - done) n = count - done;
    memcpy((char *)buf + done, slot + inblk, n);
    done += n;
    if (blen < RC_BLOCK) break;                  /* short block == EOF */
  }
  if (0)
    debugPrintf("[rc] hits=%lu fills=%lu\n", rc_hits, rc_fills);
  diag_in_fs(0);
  fx_unlock(&rc_lock);
  return (long)done;
}

long rc_pread_pub(int fd, void *buf, size_t count, unsigned long long off) {
  return rc_pread(fd, buf, count, (uint64_t)off);
}
long read_fake(int fd, void *buf, size_t count) {
  if (synth_fd_is(fd)) return synth_fd_read(fd, buf, count);
  if (asset_pack_fd_is(fd)) return asset_pack_read_fd(fd, buf, count);
  if (fakefd_is_fake(fd)) return fakefd_read(fd, buf, count);
  /* fsdev can return fewer bytes than requested for a large read; il2cpp's
   * global-metadata.dat loader (and others) assume a single read() fills the
   * buffer. Loop until `count` is satisfied or we hit EOF/error so the metadata
   * is never silently truncated (a short read leaves System.Object et al.
   * unresolvable -> Class::Init(NULL)). */
  /* #462: position comes from the per-thread shadow, NEVER from the kernel
   * position after another thread may have moved it. */
  uint64_t shpos = 0;
  long cur = -1;
  int have_pos = 0;
  if (fdpos_get(fd, &shpos)) { cur = (long)shpos; have_pos = 1; }
  else {
    cur = lseek(fd, 0, SEEK_CUR);
    if (cur >= 0) { shpos = (uint64_t)cur; have_pos = 1; fdpos_set(fd, shpos); }
  }
  if (have_pos && cur >= 0) {   /* cached path: explicit offset */
    int tr = apk314_is(fd) ? apk314_begin("read", fd, cur, (long long)count) : 0;
    long got = rc_pread(fd, buf, count, (uint64_t)cur);
    if (tr) apk314_done(tr, "read", fd, got);
    if (got >= 0) {
      fdpos_set(fd, shpos + (uint64_t)got);
      if (twin_is(fd)) twin_log("read", fd, (long)count, got, buf);      /* #356 */
      apk395_bytes(fd, cur, (long long)count, buf, got);                  /* #395 */
      return got;
    }
  }
  size_t total = 0;
  int tr = apk314_is(fd) ? apk314_begin("read*", fd, (long long)-1, (long long)count) : 0;
  /* #380: name the request in the thread's fs fields (see imports.c). */
  {
    char rop[32];
    snprintf(rop, sizeof rop, "read fd=%d", fd);
    diag_fs_enter(rop, "plain read");
  }
  /* #429/#462: hold the position for the WHOLE loop, and seek to THIS thread's
   * offset under the lock (the kernel position is shared with other readers). */
  plainpos_enter();
  if (have_pos && cur >= 0) (void)lseek(fd, cur, SEEK_SET);
  while (total < count) {
    long r = read(fd, (char *)buf + total, count - total);
    if (r < 0) { if (total) break; plainpos_leave(); diag_fs_leave(); return -1; }
    if (r == 0) break; /* EOF */
    total += (size_t)r;
  }
  plainpos_leave();
  if (have_pos && cur >= 0) fdpos_set(fd, (uint64_t)cur + (uint64_t)total);
  diag_fs_leave();
  if (tr) apk314_done(tr, "read*", fd, (long long)total);
  apk395_bytes(fd, cur, (long long)count, buf, (long)total);               /* #395/#467 */
  if (twin_is(fd)) twin_log("read*", fd, (long)count, (long)total, buf);  /* #356 */
  if (count >= (1u << 20))
    debugPrintf("[io] read(fd=%d, %zu) -> %zu%s\n", fd, count, total,
                total < count ? "  *** SHORT READ ***" : "");
  watch_dump("read", fd, (long)count, 0, buf, (long)total);
  return (long)total;
}
long write_fake(int fd, const void *buf, size_t count) {
  if (fakefd_is_fake(fd)) return fakefd_write(fd, buf, count);
  /* Build #115: trace real-fd writes. Unity's write-all loop (libunity
   * 0x113dc2c) blocked forever inside fsdev_write in runs #113/#114.
   * Log BEFORE and AFTER: if a write blocks, the last [wr] line has no
   * matching result line and names the exact fd+count. */
  debugPrintf("[wr] fd=%d count=%zu ...\n", fd, count);
  diag_in_fs(1);   /* #327: never pause a thread mid fs write (#304) */
  long r = write(fd, buf, count);
  diag_in_fs(0);
  debugPrintf("[wr] fd=%d -> %ld\n", fd, r);
  return r;
}
int close_fake(int fd) {
  fdpos_reset(fd);                      /* #462: fd numbers get reused */
  if (fd >= 0 && fd < FDPATH_MAX) g_fdpath[fd][0] = 0;   /* #394: fd numbers get reused */
  if (synth_fd_is(fd)) return synth_fd_close(fd);
  if (asset_pack_fd_is(fd)) return asset_pack_close_fd(fd);
  if (apk314_is(fd)) { debugPrintf("[apk314] close fd=%d\n", fd); apk314_clear(fd); }
  rc_mark(fd, 0);                          /* fd numbers are reused: drop its blocks */
  if (fd == g_watch_fd) { debugPrintf("[io] <<< close watched fd=%d\n", fd); g_watch_fd = -1; }
  if (fakefd_is_fake(fd)) return fakefd_close(fd);
  return close(fd);
}
int pipe_fake(int fds[2]) { return fakefd_pipe(fds); }
int poll_fake(void *fds, unsigned long nfds, int timeout) { (void)fds; (void)nfds; (void)timeout; return 0; }
int select_fake(int n, void *r, void *w, void *e, void *t) { (void)n; (void)r; (void)w; (void)e; (void)t; return 0; }

// ---------------------------------------------------------------------------
// networking: online play (Mobage / Silicon Studio servers) is dead. Stub the
// socket layer so connections fail and the engine stays in offline mode.
// ---------------------------------------------------------------------------

int socket_fake(int d, int t, int p) { (void)d; (void)t; (void)p; errno = EAFNOSUPPORT; return -1; }
int connect_fake(int s, const void *a, unsigned l) { (void)s; (void)a; (void)l; errno = ECONNREFUSED; return -1; }
int bind_fake(int s, const void *a, unsigned l) { (void)s; (void)a; (void)l; errno = EACCES; return -1; }
int listen_fake(int s, int b) { (void)s; (void)b; return -1; }
int accept_fake(int s, void *a, void *l) { (void)s; (void)a; (void)l; errno = EINVAL; return -1; }
long send_fake(int s, const void *b, size_t l, int f) { (void)s; (void)b; (void)l; (void)f; errno = EPIPE; return -1; }
long recv_fake(int s, void *b, size_t l, int f) { (void)s; (void)b; (void)l; (void)f; return 0; }
long sendto_fake(int s, const void *b, size_t l, int f, const void *a, unsigned al) { (void)s; (void)b; (void)l; (void)f; (void)a; (void)al; errno = EPIPE; return -1; }
long recvfrom_fake(int s, void *b, size_t l, int f, void *a, void *al) { (void)s; (void)b; (void)l; (void)f; (void)a; (void)al; return 0; }
int shutdown_fake(int s, int how) { (void)s; (void)how; return 0; }
int setsockopt_fake(int s, int lv, int n, const void *v, unsigned l) { (void)s; (void)lv; (void)n; (void)v; (void)l; return 0; }
int getsockopt_fake(int s, int lv, int n, void *v, void *l) { (void)s; (void)lv; (void)n; (void)v; (void)l; return -1; }
int getsockname_fake(int s, void *a, void *l) { (void)s; (void)a; (void)l; return -1; }
int getpeername_fake(int s, void *a, void *l) { (void)s; (void)a; (void)l; return -1; }
int getaddrinfo_fake(const char *node, const char *svc, const void *hints, void **res) { (void)node; (void)svc; (void)hints; if (res) *res = NULL; return -2 /* EAI_NONAME */; }
void freeaddrinfo_fake(void *res) { (void)res; }
int getnameinfo_fake(const void *a, unsigned al, char *h, unsigned hl, char *s, unsigned sl, int f) { (void)a; (void)al; (void)f; if (h && hl) h[0] = 0; if (s && sl) s[0] = 0; return -1; }
int gethostname_fake(char *name, size_t len) { if (name && len) snprintf(name, len, "switch"); return 0; }
void *getservbyname_fake(const char *n, const char *p) { (void)n; (void)p; return NULL; }
unsigned if_nametoindex_fake(const char *n) { (void)n; return 0; }
char *if_indextoname_fake(unsigned i, char *buf) { (void)i; if (buf) buf[0] = 0; return buf; }
static volatile int g_h_errno = 0;
int *__get_h_errno_fake(void) { return (int *)&g_h_errno; }

// ---------------------------------------------------------------------------
// process control: fork/exec/etc. are unavailable; report failure.
// ---------------------------------------------------------------------------

int fork_fake(void) { errno = ENOSYS; return -1; }
int execvp_fake(const char *f, char *const argv[]) { (void)f; (void)argv; errno = ENOSYS; return -1; }
int waitpid_fake(int pid, int *status, int opts) { (void)pid; (void)opts; if (status) *status = 0; errno = ECHILD; return -1; }
int kill_fake(int pid, int sig) { (void)pid; (void)sig; return 0; }
int getpid_fake(void) { return 1; }
int sched_yield_fake(void) { svcSleepThread(0); return 0; }
/* Build #110: usleep wrapper to diagnose main-thread spin-wait. The #107
 * watchdog showed main parked in usleep()->svcSleepThread() for 3+ minutes,
 * called from libil2cpp.so. Log the usec argument and caller to see the
 * sleep pattern (spin-wait with usleep(0)? long sleep?). */
int usleep_fake(unsigned int usec) {
  /* Only log from the main thread to avoid spam; workers don't hit this. */
  static __thread int log_count = 0;
  if (log_count < 50) {
    log_count++;
    debugPrintf("[sleep] usleep(%u) caller=%p tid=%d\n",
                usec, __builtin_return_address(0), gettid_fake());
  }
  return usleep(usec);
}
// bionic struct passwd layout (pw_dir at +0x20, as the engine derefs).
struct bionic_passwd {
  char *pw_name;     /* 0x00 */
  char *pw_passwd;   /* 0x08 */
  uint32_t pw_uid;   /* 0x10 */
  uint32_t pw_gid;   /* 0x14 */
  char *pw_gecos;    /* 0x18 */
  char *pw_dir;      /* 0x20 */
  char *pw_shell;    /* 0x28 */
};
void *getpwuid_fake(int uid) {
  (void)uid;
  static struct bionic_passwd pw;
  static char nm[] = "switch", sh[] = "/bin/sh", empty[] = "";
  /* pw_dir points straight at the resolved game root: it is a char[] with
   * static storage, so no copy is needed and it stays correct if the root is
   * ever re-resolved. (It cannot be a `char dir[] = GAME_HOME` initialiser
   * any more -- GAME_HOME is a runtime value, not a literal.) */
  pw.pw_name = nm; pw.pw_passwd = empty; pw.pw_uid = 0; pw.pw_gid = 0;
  pw.pw_gecos = empty; pw.pw_dir = g_game_root; pw.pw_shell = sh;
  return &pw;
}

// Unity computes its home/cache dir via getenv("HOME") (then getpwuid fallback).
// Serve the writable game root for HOME/TMPDIR; delegate everything else to newlib.
const char *managed_path(const char *p) {
  if (!p) return p;
  const char *c = strchr(p, ':');
  return (c && c[1] == '/') ? c + 1 : p;     // "sdmc:/switch/.." -> "/switch/.."
}
char *getenv_fake(const char *name) {
  if (name) {
    if (!strcmp(name, "HOME"))   return (char *)managed_path(GAME_HOME);
    if (!strcmp(name, "TMPDIR")) return (char *)managed_path(GAME_HOME);
  }
  return getenv(name);
}
// Report a Unix-rooted cwd ("/switch/aota", no "sdmc:") so managed Path
// APIs don't treat it as relative in Path.Combine. newlib's *internal* cwd is
// unchanged, so relative file resolution still works via the default device.
char *getcwd_fake(char *buf, size_t size) {
  char *r = getcwd(buf, size);
  if (!r) return r;
  const char *c = strchr(r, ':');
  if (c && c[1] == '/') memmove(r, c + 1, strlen(c + 1) + 1);  // drop "sdmc:"
  return r;
}
int getrusage_fake(int who, void *usage) { (void)who; if (usage) memset(usage, 0, 144); return 0; }

// ---------------------------------------------------------------------------
// dlopen/dlsym over the already-loaded modules (no real dynamic loading).
// dlsym lets the engine look up its own exports / our shims.
// ---------------------------------------------------------------------------

void *nx_dynload(const char *soname);   /* main.c [aud139] */

void *dlopen_fake(const char *name, int flags) {
  (void)flags;
  debugPrintf("dlopen(%s)\n", name ? name : "(self)");
  /* Build #82: return NULL for libswappywrapper to make Unity disable Swappy
   * gracefully. The binary patch to force-disable Swappy doesn't apply to
   * Unity 6000.5.8f1 (offset mismatch), and the stub causes a crash. */
  if (name && strstr(name, "swappy")) {
    debugPrintf("dlopen(%s) -> NULL [swappy-disabled]\n", name);
    return NULL;
  }
  /* [aud140] System / shim libraries are never files in the game root --
   * don't even try to load them (build #139's log filled with pointless
   * "[aud139] not loadable" lines for libc.so, libvulkan.so, libGLESv2.so
   * on every boot). Their symbols come from the shim table as before. */
  if (name) {
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    static const char *const syslibs[] = {
      "libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so",
      "libGLESv2.so", "libGLESv3.so", "libEGL.so", "libvulkan.so",
      "libandroid.so", "libOpenSLES.so", "libaaudio.so",
      "libjnigraphics.so", "libmediandk.so", "libnativewindow.so",
      "libstdc++.so",
    };
    for (unsigned i = 0; i < sizeof syslibs / sizeof *syslibs; i++)
      if (!strcmp(base, syslibs[i])) return (void *)0x1;
  }
  /* [aud139] Really load game libraries that ship in the game root
   * (libfmod.so, libfmodstudio.so). Until now every dlopen returned the
   * dummy handle 0x1 and dlsym_fake searched only the three preloaded
   * modules, so FMOD's whole FMOD5_* surface resolved NULL: FMODUnity's
   * first P/Invoke (FMOD5_Memory_GetStats) threw EntryPointNotFound-
   * Exception, RuntimeManager init failed, and the game was totally
   * silent. nx_dynload() so_loads the file so its exports join
   * so_resolve_external's search list. Names arrive in several shapes
   * ("/fmod", "fmod", "libfmod.so"); normalise to the on-disk soname.
   * Anything without a matching file in the root keeps the old dummy
   * handle (libaaudio.so & friends are served from the shim table). */
  if (name && name[0]) {
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    char soname[128];
    if (!strncmp(base, "lib", 3))
      snprintf(soname, sizeof soname, "%s", base);
    else
      snprintf(soname, sizeof soname, "lib%s", base);
    size_t L = strlen(soname);
    if (L < 3 || strcmp(soname + L - 3, ".so") != 0) {
      if (L + 3 < sizeof soname) strcat(soname, ".so");
    }
    void *h = nx_dynload(soname);
    if (h) {
      debugPrintf("dlopen(%s) -> %p [aud139 %s]\n", name, h, soname);
      return h;
    }
  }
  return (void *)0x1;
}
int dlclose_fake(void *h) { (void)h; return 0; }
const char *dlerror_fake(void) { return NULL; }

/* Build #79: log glGetString to see what Unity queries after eglMakeCurrent.
 * Unity likely checks GL_VERSION, GL_RENDERER, GL_EXTENSIONS. If mesa doesn't
 * provide what Unity expects, it may abort (the User Break we're seeing). */
static const unsigned char* (*real_glGetString)(unsigned int name) = NULL;
static const unsigned char* glGetString_log(unsigned int name) {
  if (!real_glGetString) {
    real_glGetString = (const unsigned char* (*)(unsigned int))eglGetProcAddress("glGetString");
  }
  const unsigned char* r = real_glGetString ? real_glGetString(name) : (const unsigned char*)"";
  const char* nstr = "UNKNOWN";
  if (name == 0x1F00) nstr = "GL_VENDOR";
  else if (name == 0x1F01) nstr = "GL_RENDERER";
  else if (name == 0x1F02) nstr = "GL_VERSION";
  else if (name == 0x1F03) nstr = "GL_EXTENSIONS";
  else if (name == 0x8B8C) nstr = "GL_SHADING_LANGUAGE_VERSION";
  debugPrintf("[gl] glGetString(%s=0x%x) -> \"%s\"\n", nstr, name, r ? (const char*)r : "(null)");
  return r;
}

/* Build #81: Swappy stub. Unity dlopen()s libswappywrapper and dlsym()s
 * UnitySwappyWrapperInit. If we return NULL, Unity may not handle it and
 * crash with null deref later (seen at libunity.so+0x11038d8, far=0xe8).
 * Provide a dummy init that returns a non-null handle. */
/* #418 (nx_il2cpp_api.c): logs/traces the il2cpp_* pointers libunity dlsym()s. */
void *nx_api418_track(const char *symbol, void *real);

static void* UnitySwappyWrapperInit_stub(void) {
  debugPrintf("[swappy] UnitySwappyWrapperInit_stub called -> dummy handle\n");
  return (void*)0x5CA1AB1E;
}

void *dlsym_fake(void *handle, const char *symbol) {
  (void)handle;
  if (!symbol) return NULL;
  /* 1) a real export from a loaded module (il2cpp/unity/main) */
  void *p = so_resolve_external(symbol);
  if (p) {
    /* #418: libunity reaches il2cpp only through this dlsym() (it imports no
     * il2cpp_* symbol at all), so the MonoScript class lookup happens through
     * the pointers handed out here. nx_il2cpp_api.c logs each resolution and
     * wraps the class-resolution calls. */
    if (!strncmp(symbol, "il2cpp_", 7)) return nx_api418_track(symbol, p);
    return p;
  }
  /* 2) one of our libc/GLES/EGL shims (the engine dlopen()s libGLESv2.so etc.
   *    and dlsym()s glGetString/glGetIntegerv, which are shims, not exports) */
  uintptr_t shim = dynlib_find_export(symbol);
  if (shim) { debugPrintf("dlsym(%s) -> %p [shim]\n", symbol, (void *)shim); return (void *)shim; }
  /* (The reference port had a Firebase SWIG stub resolver here. The Room Three
   *  ships no Firebase at all -- confirmed against global-metadata.dat, which
   *  contains no Firebase class literals and no FirebaseCpp P/Invoke names --
   *  so the whole path is gone rather than left as a dead branch.) */
  /* 3) the full GLES/EGL API (~150 entry points) lives in mesa, beyond our
   *    static table -- resolve any gl or egl symbol via eglGetProcAddress.
   *    Build #79: intercept glGetString for logging (Unity queries version/caps). */
  if (!strncmp(symbol, "gl", 2) || !strncmp(symbol, "egl", 3)) {
    if (strcmp(symbol, "glGetString") == 0) {
      debugPrintf("dlsym(%s) -> %p [gl-log-wrapper]\n", symbol, (void*)glGetString_log);
      return (void*)glGetString_log;
    }
    p = (void *)eglGetProcAddress(symbol);
    if (p) { debugPrintf("dlsym(%s) -> %p [egl]\n", symbol, p); return p; }
  }
  /* Build #81: Swappy stub - Unity expects libswappywrapper */
  if (strcmp(symbol, "UnitySwappyWrapperInit") == 0) {
    debugPrintf("dlsym(%s) -> %p [swappy-stub]\n", symbol, (void*)UnitySwappyWrapperInit_stub);
    return (void*)UnitySwappyWrapperInit_stub;
  }
  /* 4) Vulkan WSI translation (mesa-switch NVK): Unity (Android build) asks
   *    for VK_KHR_android_surface / vkCreateAndroidSurfaceKHR, but NVK
   *    provides VK_NN_vi_surface / vkCreateViSurfaceNN. The shim translates.
   *    (Requires libvulkan.a from mesa-switch SDK linked into the NRO.) */
  if (vulkan_shim_is_vulkan_symbol(symbol)) {
    p = vulkan_shim_resolve(symbol);
    if (p) { debugPrintf("dlsym(%s) -> %p [vulkan-shim]\n", symbol, p); return p; }
    /* Not handled by shim: honest NULL. */
  }
  debugPrintf("dlsym(%s) -> NULL\n", symbol);
  return NULL;
}

// ---------------------------------------------------------------------------
// pthread extras: rwlocks, semaphores, timed locks
// ---------------------------------------------------------------------------

typedef struct { RwLock lock; } FakeRwLock;

static FakeRwLock *get_rwlock(void **storage) {
  if (!*storage) { FakeRwLock *l = calloc(1, sizeof(*l)); rwlockInit(&l->lock); *storage = l; }
  return *storage;
}
int pthread_rwlock_rdlock_fake(void **rw) { RwLock *l=&get_rwlock(rw)->lock; diag_wait_enter(DIAG_W_RWLOCK,l); rwlockReadLock(l); diag_wait_exit(); return 0; }
int pthread_rwlock_wrlock_fake(void **rw) { RwLock *l=&get_rwlock(rw)->lock; diag_wait_enter(DIAG_W_RWLOCK,l); rwlockWriteLock(l); diag_wait_exit(); return 0; }
int pthread_rwlock_unlock_fake(void **rw) {
  FakeRwLock *l = get_rwlock(rw);
  if (rwlockIsWriteLockHeldByCurrentThread(&l->lock)) rwlockWriteUnlock(&l->lock);
  else rwlockReadUnlock(&l->lock);
  return 0;
}

typedef struct { Semaphore sem; } FakeSem;
int sem_init_fake(void **s, int pshared, unsigned int value) { (void)pshared; FakeSem *fs = calloc(1, sizeof(*fs)); semaphoreInit(&fs->sem, value); *s = fs; return 0; }
int sem_destroy_fake(void **s) { if (s && *s) { free(*s); *s = NULL; } return 0; }
int sem_post_fake(void **s) {
  /* Build #111: log sem_post to see if the semaphore main waits on ever gets signaled. */
  static int post_log_count = 0;
  if (s && *s) {
    if (post_log_count < 300) {   /* #301: 30 was too few to see every sem */
      post_log_count++;
      debugPrintf("[sem] post sem=%p count_before=%lld tid=%d caller=%p\n",
                  (void*)*s, (long long)((FakeSem *)*s)->sem.count,
                  gettid_fake(), __builtin_return_address(0));
    }
    semaphoreSignal(&((FakeSem *)*s)->sem);
  }
  return 0;
}
int sem_wait_fake(void **s) {
  if (s && *s) {
    Semaphore *sm=&((FakeSem *)*s)->sem;
    /* #301: name every semaphore waiter. Run #300's final stall dump shows
     * T1129 and T1133 parked in sem_wait with the 49-day "infinite"
     * timeout (0x31bbea7740, 0x31bc20b600) and T1130/T1131 for 80s/73s
     * (0x31bc540f40, 0x31bc6e3ac0) while the only sem the log shows being
     * posted is 0x31b969c240 -- i.e. those four were never posted in the
     * whole run. Logging the waiter (address, count, tid, caller) makes it
     * possible to say whether the producer posts a DIFFERENT object or
     * never runs at all. First wait per distinct address, then 1 per 1024. */
    static void *seen[64]; static int seen_n = 0; static unsigned calls = 0;
    int idx = -1;
    for (int i = 0; i < seen_n; i++) if (seen[i] == (void *)sm) { idx = i; break; }
    int fresh = 0;
    if (idx < 0 && seen_n < 64) { seen[idx = seen_n++] = (void *)sm; fresh = 1; }
    if (fresh || (calls & 1023) == 0)
      debugPrintf("[sem301] wait sem=%p count=%lld tid=%d caller=%p%s\n",
                  (void *)sm, (long long)sm->count, gettid_fake(),
                  __builtin_return_address(0), fresh ? " [new]" : "");
    calls++;
    diag_wait_enter(DIAG_W_SEM,sm);
    semaphoreWait(sm);
    diag_wait_exit();
  }
  return 0;
}
int sem_trywait_fake(void **s) { if (s && *s && semaphoreTryWait(&((FakeSem *)*s)->sem)) return 0; errno = EAGAIN; return -1; }
int sem_getvalue_fake(void **s, int *val) {
  /* Build #111: log sem_getvalue to identify which semaphore main polls in its spin-wait loop. */
  static int getvalue_log_count = 0;
  int v = 0;
  if (s && *s) v = (int)((FakeSem *)*s)->sem.count;
  if (val) *val = v;
  if (getvalue_log_count < 30) {
    getvalue_log_count++;
    debugPrintf("[sem] getvalue sem=%p val=%d tid=%d caller=%p\n",
                s && *s ? (void*)*s : NULL, v,
                gettid_fake(), __builtin_return_address(0));
  }
  /* Build #113/#116: deadlock breaker. If main is stuck polling the
   * job-completion semaphore (libil2cpp job wait loop) and it never gets
   * posted, fake a post after many polls to unblock. Build #113 fired once
   * (unblocked flag) and main just hung on the NEXT wait; build #116 re-arms
   * after every fire so main keeps marching wait-to-wait -- this maps how
   * many sequential job waits block boot and whether anything lies beyond. */
  {
    static void *stuck_sem = NULL;
    static int poll_count = 0;
    static int fire_count = 0;
    if (s && *s && v == 0) {
      if (*s != stuck_sem) { stuck_sem = *s; poll_count = 0; }
      poll_count++;
      /* After ~5000 polls (~15 sec of usleep(3000)), fake unblock, re-arm. */
      if (poll_count >= 5000) {
        fire_count++;
        debugPrintf("[sem] >>> DEADLOCK BREAKER #%d: faking post to stuck sem %p after %d polls <<<\n",
                    fire_count, (void*)*s, poll_count);
        semaphoreSignal(&((FakeSem *)*s)->sem);
        /* Update the value that caller will see */
        v = (int)((FakeSem *)*s)->sem.count;
        if (val) *val = v;
        poll_count = 0;
      }
    } else {
      poll_count = 0;
    }
  }
  return 0;
}
// no native timed wait on libnx Semaphore; poll with a short backoff to the
// deadline. The engine uses it as a yield-with-timeout in its task scheduler.
int sem_timedwait_fake(void **s, const struct timespec *abs) {
  (void)abs;
  for (int i = 0; i < 1000; i++) {
    if (sem_trywait_fake(s) == 0) return 0;
    svcSleepThread(1000000ull); // 1 ms
  }
  errno = ETIMEDOUT;
  return -1;
}

/* --- Boehm GC stop-the-world bridge -------------------------------------
 * il2cpp's Boehm GC stops the world by sending every other thread a suspend
 * signal via pthread_kill; each target's signal handler sem_posts an ack and
 * parks in sigsuspend, and GC_stop_world / GC_start_world sem_wait on those
 * acks. POSIX signals are never delivered on Switch (pthread_kill is a no-op),
 * so the acks never arrive and the first collection hangs forever inside
 * GC_stop_world -- the verified boot wall.
 *
 * sem_post/sem_wait themselves work here (real libnx Semaphore underneath), so
 * we make pthread_kill itself post the ack that the never-delivered handler
 * would have posted. Every thread the GC suspends is already parked in our own
 * shim (idle worker / background waits), so not literally suspending them is
 * fine for the brief mark window.
 *
 * Build #122: the offsets below were RE-DERIVED for THIS libil2cpp
 * (capstone + FDE verified; report: aota_analysis/libil2cpp_jobs_analysis.md).
 * The previous values came from the template donor's libil2cpp and never
 * matched this binary -- the bridge compared pthread_kill's signal against
 * garbage and never fired once in builds <= #121 (zero sem_post process-wide
 * in every hardware log). Verified layout for this game:
 *   retry flag       = *(int*)(il2cpp + 0x66b23d8)  (.data, init 1;
 *                        GC_RETRY_SIGNALS env can clear it; our getenv
 *                        returns NULL so it stays on)
 *   suspend signal   = *(int*)(il2cpp + 0x66b23dc)  (.data, lazy -1 -> 30,
 *                        set by the stop-world initializer 0x2c5c3d0)
 *   restart signal   = *(int*)(il2cpp + 0x66b23e0)  (.data, lazy -1 -> 24)
 *   ack semaphore    =  (void**)(il2cpp + 0x68def70) (.bss sem_t; the GC
 *                        sem_init's it through our sem_init_fake, which
 *                        stores a FakeSem* there)
 * Protocol mirror of the real handler (0x2c5bf20): on suspend it posts the
 * ack once, then parks in sigsuspend; on wake (retry flag on) it posts the
 * ack AGAIN -- the restart ack that GC_start_world's wait consumes. So the
 * bridge posts on BOTH signals, the restart post gated on the retry flag,
 * exactly like the binary. Before GC init the signal globals read -1 (never
 * match a real signal) and the ack-sem storage is NULL (sem_post_fake
 * no-ops), so this is inert until the GC is actually up. */
uintptr_t g_il2cpp_base = 0;

/* Derived for THIS libil2cpp -- see nx_patch_os.h for the evidence. */
#define GC_SUSPEND_SIG_OFF OS_GC_SUSPEND_SIG_OFF
#define GC_RESTART_SIG_OFF OS_GC_RESTART_SIG_OFF
#define GC_RETRY_FLAG_OFF  OS_GC_RETRY_FLAG_OFF
#define GC_ACK_SEM_OFF     OS_GC_ACK_SEM_OFF

int pthread_kill_gc(pthread_t t, int sig) {
  uintptr_t b = g_il2cpp_base;
  if (b && sig > 0) {
    int suspend_sig = *(volatile int *)(b + GC_SUSPEND_SIG_OFF);
    int restart_sig = *(volatile int *)(b + GC_RESTART_SIG_OFF);
    void **ack_sem  = (void **)(b + GC_ACK_SEM_OFF);
    if (suspend_sig > 0 && sig == suspend_sig) {
      /* stop-the-world: post the suspend ack the handler would have posted */
      static unsigned cnt_s = 0;
      cnt_s++;
      if (cnt_s <= 4 || (cnt_s % 64) == 0)
        debugPrintf("[gc122] suspend kill #%u sig=%d target=%p ack_storage=%p sem=%p\n",
                    cnt_s, sig, (void *)t, (void *)ack_sem,
                    ack_sem ? *ack_sem : NULL);
      sem_post_fake(ack_sem);
      return 0;
    }
    if (restart_sig > 0 && sig == restart_sig) {
      /* start-the-world: the woken handler posts a restart ack iff the
       * retry flag is on (and GC_start_world only waits for it then) */
      static unsigned cnt_r = 0;
      cnt_r++;
      int retry = *(volatile int *)(b + GC_RETRY_FLAG_OFF);
      if (cnt_r <= 4 || (cnt_r % 64) == 0)
        debugPrintf("[gc122] restart kill #%u sig=%d target=%p retry=%d\n",
                    cnt_r, sig, (void *)t, retry);
      if (retry) sem_post_fake(ack_sem);
      return 0;
    }
  }
  return 0;   /* any other signal: no-op, as before */
}
