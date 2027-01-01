/* diag.h -- thread registry + stall watchdog for the frame-1 black-hang hunt.
 *
 * Purpose: a parked thread prints nothing, so we make the hang self-report.
 * Every thread that can block forever publishes a "wait beacon" (what kind of
 * wait, on which object, since when) into a small registry. An independent
 * libnx watchdog thread (NOT routed through the pthread shim we are debugging)
 * notices when frame progress stops and dumps every thread's state to the log.
 *
 * Overhead is near-zero on the happy path: a wait beacon is a few volatile
 * stores, and nothing is logged until a stall is actually detected.
 *
 * This software may be modified and distributed under the terms of the MIT
 * license. See the LICENSE file for details.
 */
#ifndef DIAG_H
#define DIAG_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>   /* #402: diag402_dump(FILE *) */

#ifdef __cplusplus
extern "C" {
#endif

/* wait kinds, kept in sync with diag_wait_kind_name() in diag.c */
enum {
  DIAG_W_NONE = 0,
  DIAG_W_COND,        /* pthread_cond_wait / timedwait                       */
  DIAG_W_JOIN,        /* pthread_join                                        */
  DIAG_W_SEM,         /* sem_wait / semaphoreWait                            */
  DIAG_W_MUTEX,       /* contended pthread_mutex_lock (uncontended skips it) */
  DIAG_W_RWLOCK,      /* rwlock read/write lock                              */
  DIAG_W_FUTEX,       /* infinite FUTEX_WAIT (re-poll spin)                  */
};

/* Called from the thread that is about to run engine code. `entry` is the
 * guest entry fn (for labelling), is_main_engine marks the first engine thread
 * (android_main). Safe to call once per thread; sets this thread's TLS slot. */
void diag_thread_register(const void *entry, int is_main_engine);
void diag_thread_unregister(void);

/* Record a human name for the current thread (from pthread_setname_np/prctl).
 * If `target` is non-NULL it is a host pthread_t to match; NULL means "self". */
void diag_set_name(void *target_pthread, const char *name);

/* Wait beacons. enter() publishes (kind,obj,now); exit() clears. Cheap. */
void diag_wait_enter(int kind, const void *obj);
void diag_wait_exit(void);

/* Liveness counter for the futex re-poll path: a thread spinning here is alive
 * (value never satisfied), distinct from a hard-parked cond/sem/join. */
void diag_futex_spin(const void *obj);

/* Main render loop calls this once per frame so the watchdog can see progress.
 * `frame` is the current frame index (recorded for the dump header). */
void diag_frame(int frame);

/* Last frame index reported by diag_frame(). Read by the sentinel heartbeat so
 * its liveness lines distinguish "wedged" (alive but frame frozen) from
 * "process gone" (no lines at all). */
int diag_frame_now(void);

/* Spawn the watchdog. Idempotent. Call once after boot, before the loop. */
void diag_watchdog_start(void);

/* Build #285: sample every registered thread's PC into `buf` as a compact
 * comma-separated "name:pc" list (truncated at `n`). Called from the snoop
 * thread every 5s; the list goes on the snoop line (snoop.log). */
void diag_sample_all_pcs(char *buf, size_t n);

/* Build #327: mark the current thread as sitting inside an fs request (the
 * read cache's read/lseek, or a write). The watchdog must never PAUSE such a
 * thread: interrupting an in-flight fs IPC request leaves the FS service
 * waiting forever and jams every later write in the process (#304). With this
 * flag the watchdog can tell "running userspace code" (safe to sample) from
 * "running inside fsdev" (never touch). Cheap: one TLS store. */
void diag_in_fs(int on);

/* Build #367: the same "never pause this thread" window for fs calls that the
 * libc shim performs on the caller's behalf (open, stat, opendir, mkdir). #366
 * froze because open()/stat() reach fsdev through a path the #327 flag never
 * covered: the watchdog paused the main thread inside the fs IPC and no fs call
 * completed afterwards. Enter/leave also record the path, so a dump names the
 * request that was in flight. Counted, so nesting is safe. */
void diag_fs_enter(const char *op, const char *path);
void diag_fs_leave(void);

/* Build #298: sample the HOLDER thread's PC for a mutex the caller has been
 * waiting on. Finds the holder in the thread registry by its tpidrro_el0
 * (recorded at registration), pauses it briefly, reads its context, resumes
 * it. Returns 1 and fills *out_pc/*out_lr on success, 0 on failure (holder
 * not registered, holder == caller, or context read failed). Lock-free
 * (never takes the registry lock -- called from the lock fn's slow path). */
int diag_sample_holder_pc(uintptr_t holder_tp, uint64_t *out_pc, uint64_t *out_lr);

/* Build #287: the current thread's registered name ("Unity Main Thread",
 * "NX_UIMain", ...), or "?" if the thread never registered. For
 * diagnostic log lines that must identify the waiter (e.g. [cond] WAIT).
 * Never returns NULL. */
const char *diag_self_name(void);

/* Build #402: dump the main thread's call chain without pausing it (see the
 * long comment in diag.c). Writes [stk402] lines to `f`; called from the snoop
 * thread, the only channel that still writes after the stdio/fs path wedges. */
void diag402_dump(FILE *f);

/* Build #426: remember every intercepted thread stack (buf..top) so the snoop
 * thread can scan all of them for return addresses at a stall, and print them.
 * See the long comment in diag.c. */
void diag426_add_stack(void *buf, void *top);
void diag426_dump(FILE *f);

/* Build #432: the snoop thread -- the only channel that survived #430/#431 --
 * dumps every thread's context and stack without ever pausing one (#304), and
 * then faults on purpose so Atmosphere's creport lists all threads. */
void diag432_dump_all(FILE *f);
/* #434: live pc of the Unity Main Thread (pause only while no thread is in fs). */
void diag434_live_pc(FILE *f);
void diag432_fault(unsigned long why);

/* Build #518: called from the futex wait when an address escalates to a
 * stuck/timeout wait. Logs the waiting thread's active return addresses and
 * the words around the futex so the missing producer can be named. */
void diag518_stuck(const void *ua, int val);

/* Build #329: set by the wedge catcher just before it faults on purpose, so the
 * exception handler skips its fs-based dump and re-raises straight away. The
 * resulting Atmosphere creport (written by another process) is the only dump
 * that survives a dead fs session. */
extern volatile int g_wedge_break;

/* Build #378: fault on the engine's exit/abort path so Atmosphere's creport
 * records the caller (registers + stack) instead of the process vanishing with
 * nothing in any log. why: 1=exit 2=_exit 3=abort. Never returns. */
void nx_diag_exit_fault(unsigned long why, unsigned long code,
                        unsigned long caller);

#ifdef __cplusplus
}
#endif

#endif /* DIAG_H */
