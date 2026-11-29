/* unity_input.c -- fake MotionEvent / KeyEvent backing nativeInjectEvent.
 * See unity_input.h for the method surface (taken from libunity.so) and wiring.
 * Style mirrors unity_jni.c. Host-compilable plain C (no libnx). */

#include <string.h>
#include <time.h>
#include "unity_input.h"

struct FakeID { uint32_t tag; char cls[96]; char name[64]; char sig[160]; };

enum { UI_TAG = 0x55494531 /*'UIE1'*/, KIND_MOTION, KIND_KEY };

typedef struct {
  uint32_t tag; int kind;
  int   action;                 /* raw action (masked | ptrindex<<8)        */
  int   count;
  int   ids[UI_MAX_POINTERS];
  float xs [UI_MAX_POINTERS];
  float ys [UI_MAX_POINTERS];
  int   keycode;                /* KeyEvent                                 */
  int   source;                 /* [inp144] AINPUT_SOURCE_* per event       */
  int   device;                 /* [inp144] getDeviceId: 0 touch/kbd, 1 pad */
  int   buttons;                /* [348] getButtonState (mouse)             */
  float axes[UI_AXIS_COUNT];    /* [inp144] joystick axes (getAxisValue)    */
  int64_t time_ms;
} UEvent;

/* single reused handle -- injection is synchronous */
static UEvent g_ev;

/* [351] One event's lifetime == one constructor call. nativeInjectEvent asks
 * IsInstanceOf(event, KeyEventClass) first and, only if that answers false,
 * IsInstanceOf(event, MotionEventClass). Counting the questions between two
 * constructors is therefore enough to tell the two calls apart -- see
 * input_isinstance(). */
static unsigned g_ev_seq;

/* ---- touch diagnostics (see unity_input.h) ---- */
int (*input_log_fn)(char *fmt, ...) = 0;
int   input_log_budget = 0;
#define ILOG(...) do { if (input_log_fn && input_log_budget > 0) { \
                         input_log_budget--; input_log_fn(__VA_ARGS__); } } while (0)

static int64_t now_ms(void){
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
  return (int64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}
static int  has(const char *s,const char *sub){ return strstr(s,sub)!=NULL; }
static int  is_ev(void *p,int kind){ UEvent*e=p; return e && e->tag==UI_TAG && e->kind==kind; }

/* ---- constructors ------------------------------------------------------- */
void *unity_motionevent(int action,int count,const int *ids,const float *xs,const float *ys){
  UEvent *e=&g_ev; memset(e,0,sizeof *e); g_ev_seq++;
  e->tag=UI_TAG; e->kind=KIND_MOTION; e->action=action; e->time_ms=now_ms();
  e->source=AINPUT_SOURCE_TOUCHSCREEN; e->device=0;
  if (count>UI_MAX_POINTERS) count=UI_MAX_POINTERS;
  e->count=count;
  for (int i=0;i<count;i++){ e->ids[i]=ids?ids[i]:i; e->xs[i]=xs?xs[i]:0; e->ys[i]=ys?ys[i]:0; }
  return e;
}
void *unity_keyevent(int action,int keycode){
  return unity_keyevent_ex(action, keycode, AINPUT_SOURCE_KEYBOARD, 0);
}
void *unity_keyevent_ex(int action,int keycode,int source,int device){
  UEvent *e=&g_ev; memset(e,0,sizeof *e); g_ev_seq++;
  e->tag=UI_TAG; e->kind=KIND_KEY; e->action=action; e->keycode=keycode; e->time_ms=now_ms();
  e->source=source; e->device=device;
  return e;
}
/* [348] SOURCE_MOUSE motion event. Mirror of what Android hands Unity when a
 * mouse moves/clicks over the view: one pointer, absolute view coordinates,
 * and getButtonState() carrying BUTTON_PRIMARY while the button is held. */
void *unity_mouseevent(int action,float x,float y,int buttons){
  UEvent *e=&g_ev; memset(e,0,sizeof *e); g_ev_seq++;
  e->tag=UI_TAG; e->kind=KIND_MOTION; e->action=action; e->time_ms=now_ms();
  e->source=AINPUT_SOURCE_MOUSE; e->device=0; e->buttons=buttons;
  e->count=1; e->ids[0]=0; e->xs[0]=x; e->ys[0]=y;
  e->axes[UI_AXIS_X]=x; e->axes[UI_AXIS_Y]=y;
  return e;
}
/* [inp144] Joystick motion event. Real Android gamepads report one pointer
 * whose coords mirror the left stick, plus the full axis set; mirror that so
 * engines reading sticks via getX/getY see the same values as getAxisValue. */
void *unity_joystick_event(const float *axes){
  UEvent *e=&g_ev; memset(e,0,sizeof *e); g_ev_seq++;
  e->tag=UI_TAG; e->kind=KIND_MOTION; e->action=AMOTION_ACTION_MOVE; e->time_ms=now_ms();
  e->source=AINPUT_SOURCE_JOYSTICK; e->device=1;
  if (axes) memcpy(e->axes, axes, sizeof e->axes);
  e->count=1; e->ids[0]=0;
  e->xs[0]=e->axes[UI_AXIS_X]; e->ys[0]=e->axes[UI_AXIS_Y];
  return e;
}

/* MotionEvent.obtain(MotionEvent src): Android's copy factory. nativeInjectEvent
 * copies our injected event into one IT owns and reads that copy *after* inject
 * returns (across frames), so we must hand back a real, separate UEvent copy --
 * not g_ev, which the next frame overwrites. A small ring keeps several in-flight
 * copies alive until the engine finishes reading them. */
/* Sized 32, not 16: the pointer layer can now emit several events in one frame
 * (a POINTER_DOWN, a batched MOVE and a POINTER_UP can all land together with
 * multitouch), so a 16-slot ring would recycle a copy after only four or five
 * frames instead of sixteen. 32 UEvents is a few KB. */
static UEvent   g_ev_copies[32];
static unsigned g_ev_copy_i;
void *unity_motionevent_obtain(void *src){
  UEvent *s = src;
  if (!s || s->tag!=UI_TAG) {                    /* not ours -> passthrough     */
    ILOG("    [in.o] obtain(%p) PASSTHROUGH -- source is not a UEvent; every "
         "getter on the result will answer 0\n", src);
    return src;
  }
  UEvent *d = &g_ev_copies[g_ev_copy_i++ & 31];
  *d = *s;
  ILOG("    [in.o] obtain(%p) -> copy %p  kind=%d action=0x%x count=%d\n",
       src, (void *)d, d->kind, d->action, d->count);
  return d;
}

/* ---- ownership ---------------------------------------------------------- */
int input_owns_class(const char *cls){
  return has(cls,"view/MotionEvent") || has(cls,"view/KeyEvent") ||
         has(cls,"view/InputEvent");
}
/* Route by receiver, not class name: GetObjectClass() on our event handle
 * reports java/lang/Object (jni_fake only special-cases Bitmap), so class-name
 * routing misses every getter the engine resolves via GetObjectClass(event).
 * The tag is unique to our UEvent handle, so this is exact. */
int input_owns_recv(const void *recv){
  const UEvent *e = recv; return e && e->tag==UI_TAG;
}
/* [inp362] android.view.InputEvent.getDevice() -- libunity asks the EVENT which
 * InputDevice produced it, once per injected event and BEFORE getDeviceId()
 * (libunity 0x12946e8 resolves android/view/InputEvent.getDevice
 * ()Landroid/view/InputDevice;). #361 logged 653 of those calls, all answered
 * with the phone device 0 (sources=0x1103, keyboard|touchscreen), while the
 * events themselves carried device 1 and SOURCE_GAMEPAD -- so every pad key and
 * every SOURCE_JOYSTICK motion event was attributed to the panel and never
 * became a joystick input. Answer with the id the event was built with. */
int input_event_device(const void *recv){
  const UEvent *e = recv;
  return (e && e->tag==UI_TAG) ? e->device : 0;
}
/* For instanceof classification by nativeInjectEvent: true if our handle is a
 * MotionEvent (vs KeyEvent). Caller must have checked input_owns_recv first. */
int input_recv_is_motion(const void *recv){
  const UEvent *e = recv; return e && e->tag==UI_TAG && e->kind==KIND_MOTION;
}

/* ---- [351] event classification ------------------------------------------
 * Test #350 named the last blocker: on every injected MOUSE MotionEvent the
 * engine read getRepeatCount/getEventTime/getMetaState/getKeyCode -- KeyEvent
 * only methods -- and nativeInjectEvent returned 0 for all 913 of them. So the
 * engine was running its KeyEvent handler on our motion events.
 *
 * Why: nativeInjectEvent classifies with IsInstanceOf(event, KeyEventClass)
 * FIRST (0x110a494 -> 0x110a510, cache at 0x17e54f8) and only asks
 * IsInstanceOf(event, MotionEventClass) (0x110a594, cache at 0x17e5698) when
 * that answers false. Both cached classes are opaque here: #350's log shows
 * IsInstanceOf being asked about a handle whose name is 'UnityPlayer', and
 * android/view/KeyEvent + android/view/MotionEvent are never interned, so the
 * answer can never be keyed on the class NAME.
 *
 * It can be keyed on the question ORDER instead, which is fixed and provable:
 * between two event constructions the engine asks about KeyEvent first. So for
 * a motion event answer NO to the first question and YES after that, and for a
 * key event answer YES to the first (the handler it leads to is the right one).
 * A real class name, if the engine ever hands one over, still wins. */
unsigned input_event_seq(void){ return g_ev_seq; }

int input_isinstance(void *obj, const char *cls_name, void *clazz, int *probe_no){
  (void)clazz;
  const UEvent *e = obj;
  const int motion = (e && e->tag==UI_TAG && e->kind==KIND_MOTION);

  static unsigned probe_seq;
  static int      probe_n;
  if (probe_seq != g_ev_seq){ probe_seq = g_ev_seq; probe_n = 0; }
  probe_n++;
  if (probe_no) *probe_no = probe_n;

  if (cls_name && strstr(cls_name,"MotionEvent")) return motion;
  if (cls_name && strstr(cls_name,"KeyEvent"))    return motion ? 0 : 1;

  return motion ? (probe_n >= 2) : (probe_n == 1);
}

/* getX/getY/getPressure/... come as ()F or (I)F -- pull the pointer index when
 * the signature carries one. */
static int ptr_index(const struct FakeID *id, va_list va){
  if (strstr(id->sig,"(I)")) { int idx=va_arg(va,int); return idx; }
  return 0;
}

/* ---- int / long getters ------------------------------------------------- */
static uint64_t input_dispatch_int_inner(void *recv, const void *id_, va_list va);

uint64_t input_dispatch_int(void *recv, const void *id_, va_list va){
  const struct FakeID *id = id_;
  const UEvent *e = recv;
  const uint64_t r = input_dispatch_int_inner(recv, id_, va);
  /* Print the ANSWER, not just the question. The previous revision of this
   * trace logged the method name before the tag guard, which proved the
   * handler was entered but left open whether the receiver was a real UEvent
   * and what it returned -- exactly the two things that mattered. */
  ILOG("    [in.i] %-16s -> %lld   (cls=%s recv=%p tag=%s kind=%d)\n",
       id->name, (long long)r, id->cls, recv,
       (e && e->tag==UI_TAG) ? "OK" : "BAD",
       (e && e->tag==UI_TAG) ? e->kind : -1);
  return r;
}

static uint64_t input_dispatch_int_inner(void *recv, const void *id_, va_list va){
  const struct FakeID *id = id_;
  UEvent *e = recv; const char *m=id->name;
  if (!e || e->tag!=UI_TAG) return 0;

  /* shared InputEvent base */
  if (has(m,"getDeviceId")) return (uint64_t)e->device;   /* [inp144] per-event */
  if (has(m,"getSource"))   return (uint64_t)e->source;   /* [inp144] per-event */
  if (has(m,"getEventTime")||has(m,"getDownTime")) return (uint64_t)e->time_ms; /* long */
  if (has(m,"getMetaState")) return 0;
  if (has(m,"getFlags"))     return 0;

  if (e->kind==KIND_MOTION){
    if (has(m,"getActionMasked")) return (uint64_t)(e->action & AMOTION_ACTION_MASK);
    if (has(m,"getActionIndex"))  return (uint64_t)((e->action>>AMOTION_ACTION_PTR_IDX_SHIFT)&0xff);
    if (has(m,"getAction"))       return (uint64_t)e->action;
    if (has(m,"getPointerCount")) return (uint64_t)e->count;
    if (has(m,"getPointerId")){ int i=va_arg(va,int); return (uint64_t)((i>=0&&i<e->count)?e->ids[i]:0); }
    if (has(m,"getToolType"))     return (e->source==AINPUT_SOURCE_MOUSE)
                                        ? AMOTION_TOOL_TYPE_MOUSE
                                        : AMOTION_TOOL_TYPE_FINGER;
    if (has(m,"getButtonState"))  return (uint64_t)e->buttons;   /* [348] */
    if (has(m,"getHistorySize"))  return 0;     /* no batched history -> engine skips getHistorical* */
    return 0;
  }
  /* KeyEvent */
  if (has(m,"getKeyCode"))     return (uint64_t)e->keycode;
  if (has(m,"getAction"))      return (uint64_t)e->action;
  if (has(m,"getRepeatCount")) return 0;
  if (has(m,"getUnicodeChar")||has(m,"GetUnicodeChar")) return 0;
  return 0;
}

/* ---- float getters ------------------------------------------------------ */
static float input_dispatch_float_inner(void *recv, const void *id_, va_list va);

float input_dispatch_float(void *recv, const void *id_, va_list va){ const struct FakeID *id = id_;
  UEvent *e = recv; const char *m=id->name;
  /* [348] log the ANSWER as well: whether the engine reads getX/getY (and what
   * it gets) is the difference between "touch reaches Unity" and "it does not". */
  { const float rv = input_dispatch_float_inner(recv, id_, va);
    ILOG("    [in.f] %-16s -> %.1f  (cls=%s src=0x%x act=0x%x n=%d)\n", m,
         (double)rv, id->cls, (e && e->tag==UI_TAG) ? e->source : 0,
         (e && e->tag==UI_TAG) ? e->action : 0,
         (e && e->tag==UI_TAG) ? e->count : -1);
    return rv; }
}

static float input_dispatch_float_inner(void *recv, const void *id_, va_list va){
  const struct FakeID *id = id_;
  UEvent *e = recv; const char *m=id->name;
  if (!e || e->tag!=UI_TAG || e->kind!=KIND_MOTION) return 0.0f;
  /* [inp144] getAxisValue(I)F -- the gamepad read path. Must be intercepted
   * before the pointer-index logic below: its int argument is an AXIS id
   * (0..47), not a pointer index, and must not be clamped to the pointer
   * count. */
  if (has(m,"getAxisValue")) { int a = ptr_index(id, va);
    return (a>=0 && a<UI_AXIS_COUNT) ? e->axes[a] : 0.0f; }
  int i = ptr_index(id, va);
  if (i<0 || i>=e->count) i=0;
  if (has(m,"getRawX")||(has(m,"getX"))) return e->count? e->xs[i] : 0.0f;
  if (has(m,"getRawY")||(has(m,"getY"))) return e->count? e->ys[i] : 0.0f;
  if (has(m,"getPressure"))   return 1.0f;
  if (has(m,"getSize"))       return 0.1f;
  if (has(m,"getOrientation"))return 0.0f;
  return 0.0f;
}
