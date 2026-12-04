/* jni_fake.c -- fake JNI environment for the MVGL engine (libcrx.so)
 *
 
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "jni_fake.h"
#include "data.h"
#include "text2bitmap.h"
#include "os_video.h"
#include "unity_sendmessage.h"
#include "movie_player.h"
#include "editbox.h"
#include "android_native_unity.h"
#include "jni_unimpl.h"
#include "libc_shim.h"   /* managed_path: device-less paths for managed code */
#include "so_util.h"     /* so_module: libunity base for the #136 bridge check */
#include "opensles.h"    /* audio_fmod_open/write: FMOD native-audio output sink */

#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

typedef uint64_t juint;

void fmod_audio_start(void); // defined below; launched from FMODAudioDevice.start()

// ---------------------------------------------------------------------------
// fake object model
// ---------------------------------------------------------------------------

enum {
  TAG_OBJECT = 0x4f424a31, // 'OBJ1'  heap object (freeable)
  TAG_STRING = 0x53545231, // 'STR1'
  TAG_OBJARR = 0x4f415231, // 'OAR1'
  TAG_PRIARR = 0x50415231, // 'PAR1'
  TAG_ID     = 0x4d494431, // 'MID1'  pooled, never freed
  TAG_CLASS  = 0x434c5331, // 'CLS1'  pooled, never freed
  // text2bitmap.h BITMAP_TAG ('BMP1') is also handled by free_ref
};

typedef struct { uint32_t tag; char label[64]; } FakeObject;
typedef struct { uint32_t tag; char *utf; } FakeString;
typedef struct { uint32_t tag; int len; void **items; } FakeObjArray;
typedef struct { uint32_t tag; int len; int elem_size; void *data; } FakePriArray;
typedef struct { uint32_t tag; char cls[96]; char name[64]; char sig[160]; int is_static; } FakeID;

/* Safely read a jstring argument. Verifies the tag first, because a jvalue[]
 * slot can hold anything and this is reached from a hook where a wrong guess
 * would dereference a small integer. Returns NULL for anything that is not one
 * of our strings. */
/* [inp344] Argument slots are not trustworthy. On the JNI Call*MethodA paths
 * the arg is a jvalue[] and j_CallObjectMethodA forwards to the variadic form
 * with no varargs, so va_arg() reads whatever was left on the stack. #343 died
 * exactly there: getSystemService's String slot held the stack bytes of
 * "content" (far=0x656e742f00000000, esr=0x92000004, translation fault) and the
 * tag read faulted at source/jni_fake.c:66. Reject anything that cannot be a
 * Switch user-space pointer before dereferencing it. */
static int jni_ptr_sane(const void *p) {
  uintptr_t v = (uintptr_t)p;
  return v >= 0x10000ull && v < 0x10000000000ull;
}
static const char *jni_utf_of(void *obj) {
  if (!jni_ptr_sane(obj)) return 0;
  if (*(uint32_t *)obj != TAG_STRING) return 0;
  return ((FakeString *)obj)->utf;
}
typedef struct { uint32_t tag; char name[96]; } FakeClass;

/* ---- app identity ---------------------------------------------------------
 * Reported to game code through PackageInfo / ApplicationInfo / Build.VERSION.
 * Defined up here because act_object() reads APP_VERSION_NAME long before the
 * field-access section that used to hold these.
 *
 * The version pair WAS a placeholder ("1.0.0"/45) and this title DOES gate on
 * it -- the remote version check on the title screen. They now live in config.h
 * with the full explanation. GAME_PACKAGE (config.h) IS this game's real
 * package and is not a placeholder.
 * -------------------------------------------------------------------------- */
/* APP_VERSION_NAME / APP_VERSION_CODE now live in config.h -- see the block
 * there for why "1.0.0" caused the "your game version is out of date" popup to
 * loop on the title screen. */
#define NX_SDK_INT       33   /* Android 13 -- clears any minSdk gate */

volatile int jni_quit_requested = 0;

// ---------------------------------------------------------------------------
// local reference registry (matches the engine's Push/PopLocalFrame brackets)
// ---------------------------------------------------------------------------

#define MAX_LOCALS 1048576
#define MAX_FRAMES 64
static void *locals[MAX_LOCALS];
static int locals_top = 0;
static int frames[MAX_FRAMES];
static int frame_top = 0;
static Mutex locals_lock;

static void *reg_local(void *ref) {
  if (ref) {
    mutexLock(&locals_lock);
    if (locals_top < MAX_LOCALS)
      locals[locals_top++] = ref;
    mutexUnlock(&locals_lock);
  }
  return ref;
}

// interned-string pool: the engine re-creates the same constant strings (class
// names, the activity name) constantly; pool them by content so repeats don't
// fill the local-ref table. Pooled strings are never reg_local'd, and free_ref
// skips them (range check below).
#define MAX_ISTR 512
static FakeString istr_pool[MAX_ISTR];
static int istr_count = 0;

static void free_ref(void *ref) {
  if (!ref)
    return;
  if ((char *)ref >= (char *)istr_pool && (char *)ref < (char *)&istr_pool[MAX_ISTR])
    return;  // interned string -- pooled, never freed
  switch (*(uint32_t *)ref) {
    case TAG_STRING: { FakeString *s = ref; free(s->utf); free(s); break; }
    case TAG_PRIARR: { FakePriArray *a = ref; free(a->data); free(a); break; }
    case TAG_OBJARR: { FakeObjArray *a = ref; free(a->items); free(a); break; }
    case TAG_OBJECT: free(ref); break;
    case BITMAP_TAG: text2bitmap_free((FakeBitmap *)ref); break;
    default: break; // TAG_ID / TAG_CLASS are pooled
  }
}

static void delete_local(void *ref) {
  if (!ref)
    return;
  mutexLock(&locals_lock);
  for (int i = locals_top - 1; i >= 0; i--) {
    if (locals[i] == ref) {
      locals[i] = locals[--locals_top];
      free_ref(ref);
      break;
    }
  }
  mutexUnlock(&locals_lock);
}

// ---------------------------------------------------------------------------
// object constructors
// ---------------------------------------------------------------------------

// Intern objects by label -- one pooled object per class (TAG_CLASS so free_ref()
// leaves it alone, never reg_local'd) -- so the engine's frequent NewObject calls
// don't fill the local-ref table. Safe: our objects are opaque, stateless handles
// dispatched by method class, not by identity.
#define MAX_IOBJ 128
static FakeObject iobj_pool[MAX_IOBJ];
static int iobj_count = 0;
void *jni_make_object(const char *label) {
  const char *l = (label && label[0]) ? label : "obj";
  mutexLock(&locals_lock);
  void *r = NULL;
  for (int i = 0; i < iobj_count; i++)
    if (!strcmp(iobj_pool[i].label, l)) { r = &iobj_pool[i]; break; }
  if (!r) {
    if (iobj_count >= MAX_IOBJ) r = &iobj_pool[0];
    else {
      FakeObject *o = &iobj_pool[iobj_count++];
      o->tag = TAG_CLASS;             // pooled: free_ref() ignores TAG_CLASS
      strncpy(o->label, l, sizeof(o->label) - 1);
      r = o;
    }
  }
  mutexUnlock(&locals_lock);
  return r;
}

void *jni_make_string(const char *utf) {
  const char *u = utf ? utf : "";
  mutexLock(&locals_lock);
  for (int i = 0; i < istr_count; i++)            // repeats reuse the pooled string
    if (!strcmp(istr_pool[i].utf, u)) { void *r = &istr_pool[i]; mutexUnlock(&locals_lock); return r; }
  if (istr_count < MAX_ISTR) {
    FakeString *s = &istr_pool[istr_count++];
    s->tag = TAG_STRING;
    s->utf = strdup(u);
    mutexUnlock(&locals_lock);
    return s;                                      // pooled, not reg_local'd
  }
  mutexUnlock(&locals_lock);
  FakeString *s = calloc(1, sizeof(*s));           // pool full: one-off local string
  s->tag = TAG_STRING;
  s->utf = strdup(u);
  return reg_local(s);
}

static void *make_pri_array_adopt(void *data, int len, int elem_size) {
  FakePriArray *a = calloc(1, sizeof(*a));
  a->tag = TAG_PRIARR;
  a->len = len;
  a->elem_size = elem_size;
  a->data = data;
  return reg_local(a);
}

static const char *obj_str(void *jstr) {
  FakeString *s = jstr;
  if (s && s->tag == TAG_STRING)
    return s->utf;
  return "";
}

// UTF-16 code-unit count of a modified-UTF-8 string (Java String.length()).
// ASCII -> byte count; astral planes count as a surrogate pair. Used by both
// GetStringLength and the String.length() upcall handler.
static juint utf16_len(const char *str) {
  const unsigned char *p = (const unsigned char *)(str ? str : "");
  juint n = 0;
  while (*p) {
    const unsigned char c = *p;
    juint adv; uint32_t cp;
    if (c < 0x80)      { cp = c;        adv = 1; }
    else if (c < 0xE0) { cp = c & 0x1F; adv = 2; }
    else if (c < 0xF0) { cp = c & 0x0F; adv = 3; }
    else               { cp = c & 0x07; adv = 4; }
    for (juint k = 1; k < adv; k++) {
      if (!p[k]) { adv = k; break; }
      cp = (cp << 6) | (p[k] & 0x3F);
    }
    n += (cp >= 0x10000) ? 2u : 1u;
    p += adv;
  }
  return n;
}

// register a text2bitmap result in the local table so the engine's recycle /
// DeleteLocalRef frees it
static void *reg_bitmap(FakeBitmap *b) { return reg_local(b); }

// ---------------------------------------------------------------------------
// interned classes + singletons
// ---------------------------------------------------------------------------

#define MAX_CLASSES 128
static FakeClass class_pool[MAX_CLASSES];
static int class_count = 0;

static void *intern_class(const char *name) {
  for (int i = 0; i < class_count; i++)
    if (!strcmp(class_pool[i].name, name))
      return &class_pool[i];
  if (class_count >= MAX_CLASSES) {
    debugPrintf("JNI: *** class pool exhausted at '%s' -> collapsing to '%s' "
                "(distinct classes break instanceof!)\n", name, class_pool[0].name);
    return &class_pool[0];
  }
  FakeClass *c = &class_pool[class_count++];
  c->tag = TAG_CLASS;
  strncpy(c->name, name, sizeof(c->name) - 1);
  debugPrintf("JNI class: %s\n", c->name);
  return c;
}

static const char *class_name_of(void *cls) {
  FakeClass *c = cls;
  return (c && c->tag == TAG_CLASS) ? c->name : "";
}

static FakeObject *g_activity_obj = NULL;   // the MyNativeActivity instance
static FakeObject *g_asset_mgr = NULL;      // android.content.res.AssetManager

void *jni_make_activity_object(void) {
  if (!g_activity_obj) {
    g_activity_obj = calloc(1, sizeof(*g_activity_obj));
    g_activity_obj->tag = TAG_CLASS; // pooled (never freed)
    strcpy(g_activity_obj->label, "MyNativeActivity");
  }
  return g_activity_obj;
}

static void *get_asset_manager_obj(void) {
  if (!g_asset_mgr) {
    g_asset_mgr = calloc(1, sizeof(*g_asset_mgr));
    g_asset_mgr->tag = TAG_CLASS;
    strcpy(g_asset_mgr->label, "AssetManager");
  }
  return g_asset_mgr;
}

// The engine fetches the ClassLoader every frame; hand back a cached singleton
// (pooled, never reg_local'd) so it doesn't fill the local-ref table.
static FakeObject *g_classloader = NULL;
static void *get_classloader_obj(void) {
  if (!g_classloader) {
    g_classloader = calloc(1, sizeof(*g_classloader));
    g_classloader->tag = TAG_CLASS;
    strcpy(g_classloader->label, "ClassLoader");
  }
  return g_classloader;
}

// ---------------------------------------------------------------------------
// method/field ID pool (class-aware)
// ---------------------------------------------------------------------------

#define MAX_IDS 512
static FakeID id_pool[MAX_IDS];
static int id_count = 0;

/* Read a class name back out of whatever FindClass handed the engine. Both
 * FakeClass (TAG_CLASS pool) and the interned FakeObject form carry a name, and
 * ReflectionHelper hands us one of them as its first argument. */
static const char *fake_class_name(void *jcls) {
  if (!jcls) return NULL;
  uint32_t tag = *(uint32_t *)jcls;
  if (tag == TAG_CLASS) return ((FakeClass *)jcls)->name;
  if (tag == TAG_OBJECT) return ((FakeObject *)jcls)->label;
  return NULL;
}

static FakeID *get_id(const char *cls, const char *name, const char *sig, int is_static) {
  for (int i = 0; i < id_count; i++)
    if (!strcmp(id_pool[i].name, name) && !strcmp(id_pool[i].sig, sig) &&
        !strcmp(id_pool[i].cls, cls) && id_pool[i].is_static == is_static)
      return &id_pool[i];
  if (id_count >= MAX_IDS) {
    debugPrintf("JNI: id pool exhausted (%s.%s)\n", cls, name);
    return &id_pool[0];
  }
  FakeID *id = &id_pool[id_count++];
  id->tag = TAG_ID;
  strncpy(id->cls, cls ? cls : "", sizeof(id->cls) - 1);
  strncpy(id->name, name, sizeof(id->name) - 1);
  strncpy(id->sig, sig, sizeof(id->sig) - 1);
  id->is_static = is_static;
  debugPrintf("JNI id: %s.%s %s\n", id->cls, id->name, id->sig);
  return id;
}

// ---------------------------------------------------------------------------
// dispatch helpers
// ---------------------------------------------------------------------------

static int sig_returns(const char *sig, const char *ret) {
  const char *rp = strchr(sig, ')');
  return rp && strstr(rp + 1, ret) == rp + 1;
}

static int name_has(const char *name, const char *sub) { return strstr(name, sub) != NULL; }

// --- Text2Bitmap ------------------------------------------------------------
// draw methods return a Bitmap; the first arg is the text String, the next int
// is the pixel size. measure methods return I (width or height by name).

static void *t2b_object(const FakeID *id, va_list va) {
  const char *text = obj_str(va_arg(va, void *));
  const int size = va_arg(va, int);
  FakeBitmap *b = text2bitmap_render(text, size);
  (void)id;
  return b ? reg_bitmap(b) : NULL;
}

static juint t2b_int(const FakeID *id, va_list va) {
  const char *text = obj_str(va_arg(va, void *));
  const int size = va_arg(va, int);
  if (name_has(id->name, "Height"))
    return (juint)text2bitmap_measure_height(text, size);
  if (name_has(id->name, "Width"))
    return (juint)text2bitmap_measure_width(text, size);
  return (juint)text2bitmap_measure_width(text, size);
}

// --- MoviePlayer ------------------------------------------------------------

static const char *first_string_arg(const char *sig, va_list va); // defined below

static void mov_void(const FakeID *id, va_list va) {
  if (!strcmp(id->name, "SetMovieDB")) { movie_set_db(first_string_arg(id->sig, va)); return; }
  if (name_has(id->name, "Stop") || name_has(id->name, "stop")) { movie_stop(); return; }
  if (name_has(id->name, "Pause")) { movie_pause(); return; }
  if (name_has(id->name, "Resume")) { movie_resume(); return; }
  if (name_has(id->name, "Play") || name_has(id->name, "play") ||
      name_has(id->name, "Start")) {
    movie_play(first_string_arg(id->sig, va), 0); // the String arg is the movie name
    return;
  }
}

static juint mov_int(const FakeID *id, va_list va) {
  (void)va;
  if (name_has(id->name, "Playing") || name_has(id->name, "playing"))
    return (juint)movie_is_playing();
  return 0;
}

// --- MyNativeActivity / general activity ------------------------------------

// the in-archive base name the engine appends ".android.mvgl" to. "10007" is
// the APK versionCode, matching the shipped main.10007.android.mvgl.

/* The Room Three shipped a broad Western + CJK language set. We map the Switch
 * system language to a 2-letter ISO code; the game falls back to English for
 * anything it does not carry, so an over-broad map is harmless.
 * NOTE: if this build expects a different token (e.g. "zh-CN", "pt-BR", or a
 * numeric id), change the strings here -- see PORTING.md section 5. */
static const char *lang_code(void) {
  /* Always follows the Switch system language. The old config.language override
   * is gone: its default was LANG_AUTO, i.e. exactly this, and a manual token
   * that the build does not carry silently degrades to English with no
   * indication -- worse than simply tracking the console. */
  static const char *cached = NULL;
  if (cached) return cached;
  cached = "en";
  u64 code; SetLanguage sl;
  if (R_SUCCEEDED(setInitialize())) {
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &sl))) {
      switch (sl) {
        case SetLanguage_FR: case SetLanguage_FRCA: cached = "fr"; break;
        case SetLanguage_DE:                        cached = "de"; break;
        case SetLanguage_ES: case SetLanguage_ES419:cached = "es"; break;
        case SetLanguage_IT:                        cached = "it"; break;
        case SetLanguage_PT: case SetLanguage_PTBR: cached = "pt"; break;
        case SetLanguage_RU:                        cached = "ru"; break;
        case SetLanguage_JA:                        cached = "ja"; break;
        case SetLanguage_KO:                        cached = "ko"; break;
        case SetLanguage_ZHCN: case SetLanguage_ZHTW:
        case SetLanguage_ZHHANS: case SetLanguage_ZHHANT: cached = "zh"; break;
        default:                                    cached = "en"; break;
      }
    }
    setExit();
  }
  return cached;
}

/* Country / ISO3 tokens paired with lang_code(), for java.util.Locale. */
static void lang_locale_tokens(const char **country, const char **iso3l,
                               const char **iso3c, const char **tag) {
  const char *l = lang_code();
  struct { const char *l, *c, *i3l, *i3c, *tag; } t[] = {
    { "en", "US", "eng", "USA", "en_US" }, { "fr", "FR", "fra", "FRA", "fr_FR" },
    { "de", "DE", "deu", "DEU", "de_DE" }, { "es", "ES", "spa", "ESP", "es_ES" },
    { "it", "IT", "ita", "ITA", "it_IT" }, { "pt", "BR", "por", "BRA", "pt_BR" },
    { "ru", "RU", "rus", "RUS", "ru_RU" }, { "ja", "JP", "jpn", "JPN", "ja_JP" },
    { "ko", "KR", "kor", "KOR", "ko_KR" }, { "zh", "CN", "zho", "CHN", "zh_CN" },
  };
  for (unsigned k = 0; k < sizeof(t)/sizeof(t[0]); k++)
    if (!strcmp(l, t[k].l)) {
      *country = t[k].c; *iso3l = t[k].i3l; *iso3c = t[k].i3c; *tag = t[k].tag;
      return;
    }
  *country = "US"; *iso3l = "eng"; *iso3c = "USA"; *tag = "en_US";
}

// Walk a JNI arg list per the signature and return the first non-empty String
// argument's text (used to seed the keyboard from ShowEditBox's initial text).
static const char *first_string_arg(const char *sig, va_list va) {
  const char *p = sig ? strchr(sig, '(') : NULL;
  if (!p) return "";
  for (p++; *p && *p != ')'; p++) {
    switch (*p) {
      case 'I': case 'Z': case 'B': case 'C': case 'S': (void)va_arg(va, int); break;
      case 'F': case 'D': (void)va_arg(va, double); break;
      case 'J': (void)va_arg(va, long long); break;
      case '[':
        (void)va_arg(va, void *);
        if (p[1] == 'L') { p++; while (*p && *p != ';') p++; } else if (p[1]) p++;
        break;
      case 'L': {
        const char *s = obj_str(va_arg(va, void *));
        while (*p && *p != ';') p++;
        if (s && s[0]) return s;
        break;
      }
      default: break;
    }
  }
  return "";
}

// EditBox / TextBox names the engine drives via JNI (both share our swkbd box)
static int is_editbox_show(const char *n)  { return name_has(n, "ShowEditBox")  || name_has(n, "OpenEditBox")  || name_has(n, "ShowTextBox") || name_has(n, "OpenTextBox")
                                                  || name_has(n, "setKeyboardVisible") || name_has(n, "SetKeyboardVisible")
                                                  || name_has(n, "showSoftInput")      || name_has(n, "ShowSoftInput")
                                                  || name_has(n, "openKeyboard")       || name_has(n, "OpenKeyboard"); }
static int is_editbox_open(const char *n)  { return name_has(n, "IsOpenEditBox") || name_has(n, "IsOpenTextBox"); }
static int is_editbox_text(const char *n)  { return name_has(n, "GetEditBoxText") || name_has(n, "GetTextBoxText")
                                                  || name_has(n, "getKeyboardText") || name_has(n, "GetKeyboardText")
                                                  || name_has(n, "getText"); }
static int is_editbox_close(const char *n) { return name_has(n, "CloseEditBox") || name_has(n, "CloseTextBox")
                                                  || name_has(n, "hideSoftInput") || name_has(n, "HideSoftInput")
                                                  || name_has(n, "closeKeyboard") || name_has(n, "CloseKeyboard"); }
/* Anything keyboard-shaped that we did NOT match: log once so the exact JNI name
 * this game uses is visible and can be added above. */
static void kbd_sniff(const char *cls, const char *n) {
  if (!name_has(n, "eyboard") && !name_has(n, "oftInput") && !name_has(n, "extBox")
      && !name_has(n, "ditBox") && !name_has(cls, "eyboard")) return;
  static unsigned seen; if (seen < 12) { seen++;
    debugPrintf("[kbd] unmatched: %s.%s\n", cls ? cls : "?", n ? n : "?"); }
}

/* jni_string_utf is defined far below (shared with unity_jni.c) and unity_jni.h
 * is included after this point, so forward-declare it for act_object's
 * getProperty()/locale arg reads. */
const char *jni_string_utf(void *jstr);

/* AudioManager.getProperty(PROPERTY_OUTPUT_*): the engine/FMOD read the native
 * sample rate / frames-per-buffer to size the audio path. Empty -> parse failure
 * -> a 0 config, which makes FMOD's OpenSL output init fail with "Error
 * initializing output device" (60) on the framesPerBuffer==0 guard. Hand back
 * Switch-sane values (48 kHz, 64 frames).
 *
 * The String key argument does NOT reliably reach us: getProperty is invoked
 * through a JNI call path whose positional argument is lost (observed: key
 * resolves to ""), so keying purely off the argument returned "" and FMOD parsed
 * framesPerBuffer 0 -> error 60. The game ALWAYS reads the PROPERTY_OUTPUT_*
 * static field immediately before the matching getProperty() call, so field_object
 * records which one in g_last_output_prop and we fall back to it when the key is
 * missing/unrecognised. 1 = sample rate, 2 = frames-per-buffer. */
static int g_last_output_prop = 0;

static void *getproperty_value(const char *key) {
  int which = 0;
  if (key && strstr(key, "SAMPLE_RATE"))            which = 1;
  else if (key && strstr(key, "FRAMES_PER_BUFFER")) which = 2;
  else                                              which = g_last_output_prop;
  static int logged[3] = {0, 0, 0};
  if (which >= 0 && which <= 2 && !logged[which]) {
    logged[which] = 1;
    debugPrintf("[jni] getProperty -> %s\n",
                which == 1 ? "48000" : which == 2 ? "512" : "(empty)");
  }
  /* Build #336: 24000 here was the whole of the "sound plays too fast"
   * symptom in test #335. FMOD takes this property as the device rate and
   * configures its software format to it -- the log's
   * `AudioDevice.init(2, 0x5dc0, 512, 4)` is exactly 24000 Hz (0x5dc0), the
   * documented default for FMOD's Android/OpenSL output. Our sink then
   * appended every one of those frames to audout, which always runs at
   * 48000 Hz, so 24 kHz PCM came out at twice the rate (and an octave up).
   * Answer the console's real rate: libnx audout is 48000/stereo, and
   * opensles.c feeds it at that rate, so a 48 kHz answer keeps FMOD's format
   * and the sink in agreement with no resampling at all. */
  if (which == 1) return jni_make_string("48000");
  if (which == 2) return jni_make_string("512");
  return jni_make_string("");
}

extern void *fake_env;
typedef void *(*jnibridge_invoke_fn)(void *, void *, long long, void *, void *, void *);
/* Build #135: Choreographer bridge object captured by the cond shim in
 * imports.c (the object whose constructor blocks the main thread waiting
 * for the frame-pacing cell at +0xe8). Read-only snapshots only. */
extern void *g_choreo_bridge;
extern so_module unity_mod;   /* main.c: libunity load bases */
/* Build #137: after the bridge wait is released (#136), the main loop
 * parks in libunity 0x10f5fc8 waiting for a global frame counter
 * (libunity 0x17b39e0) to advance -- the per-frame tick the Java
 * Choreographer would have delivered. libunity 0x10f6028 IS that tick:
 * it stores the frame timestamp, increments the counter under its own
 * mutex (globals at 0x17b3984/0x17b39e8/0x17b39f0) and broadcasts the
 * waiters' cond. Drive it at 60Hz from our own thread, gated on the
 * bridge release so it mirrors the real registration order. */
static volatile int g_ticker_on = 0;
extern void mem150_tick(void);   /* [mem150] gpu_arena.c: 5s headroom line */
static void *jni137_ticker_thread(void *arg) {
  (void)arg;
  void (*tick)(uint64_t) = (void (*)(uint64_t))((uintptr_t)unity_mod.load_virtbase + 0x10f6028);
  uint64_t *counter = (uint64_t *)((uintptr_t)unity_mod.load_virtbase + 0x17b39e0);
  unsigned n = 0;
  for (;;) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    tick((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
    if ((++n % 600) == 0)
      debugPrintf("[jni137] ticker alive: %u ticks, frame counter=%llu\n",
                  n, (unsigned long long)*counter);
    else if ((n % 300) == 0)
      mem150_tick();   /* [mem150] 5s headroom snapshot, also during stalls */
    svcSleepThread(16666666ULL);
  }
  return NULL;
}
static void jni137_start_ticker(void) {
  if (g_ticker_on) return;
  g_ticker_on = 1;
  pthread_t th;
  if (pthread_create(&th, NULL, jni137_ticker_thread, NULL) == 0) {
    pthread_detach(th);
    debugPrintf("[jni137] frame ticker started (libunity 0x10f6028 @60Hz)\n");
  }
}
static jnibridge_invoke_fn g_jnibridge_invoke = 0;

/* Unity has TWO AndroidJavaProxy mechanisms and they are NOT interchangeable:
 *
 *   bitter.jnibridge.JNIBridge.newInterfaceProxy(long ptr, Class[] ifaces)
 *       ptr is a NATIVE POINTER to a C++ ProxyObject.
 *       Dispatch: JNIBridge.invoke(env, proxy, ptr, jclass, jmethodID, Object[])
 *
 *   com.unity3d.player.ReflectionHelper.newProxyInstance(long handle, Class iface)
 *       handle is a GCHandle INDEX -- a small integer, not a pointer. The log
 *       showed handle=3, which is what gave this away.
 *       Dispatch: ReflectionHelper.nativeProxyInvoke(env, jclass, jlong handle,
 *                                                    jstring name, Object[] args)
 *       i.e. the method arrives BY NAME, not as a reflected Method.
 *
 * Feeding a GCHandle to JNIBridge.invoke gets it treated as a pointer and the
 * call goes nowhere. Each proxy therefore records which mechanism minted it. */
typedef void *(*native_proxy_invoke_fn)(void *, void *, long long, void *, void *);
static native_proxy_invoke_fn g_native_proxy_invoke = 0;

#define PROXY_KIND_JNIBRIDGE 0
#define PROXY_KIND_GCHANDLE  1
static void *j_NewObjectArray(void *env, int len, void *cls, void *init);
/* jni_make_object pools by label, which would collapse every proxy to one object.
 * Give each proxy its own object that embeds its native ptr; identify proxies by
 * address range (safe -- never reads a field on a non-proxy jobject). */
#define MAX_PROXY_OBJ 512
typedef struct { uint32_t tag; uint32_t kind; long long ptr; } FakeProxy;
static FakeProxy g_proxy_pool[MAX_PROXY_OBJ];
static int g_proxy_pool_n = 0;
static FakeProxy *g_last_proxy = 0;
/* Build #131: the Message object obtainMessage most recently handed to the
 * engine, so sendToTarget delivery can pass that very object to
 * handleMessage (as Android does) instead of a fabricated one. */
static void *g_last_message = 0;
/* Build #131: pending-exception state for the Throw/ThrowNew implementations
 * below. Test #130 showed every JNIBridge.invoke followed by exactly one
 * ThrowNew call into the UNIMPL stub -- the failure being reported simply
 * vanished. The state lives here so proxy_invoke can log it too.
 * Build #132: the state is THREAD-LOCAL and remembers the thrown object.
 * JNI exceptions are per-thread; one process-global let any of the ~27
 * engine threads' ThrowNew leak into every other thread's ExceptionCheck.
 * And ExceptionOccurred must hand back the very object that was thrown --
 * #131 minted a fresh dummy per call, breaking identity for any consumer
 * that compares or rethrows it. */
static __thread char g_pend_exc_cls[128] = "";
static __thread char g_pend_exc_msg[256] = "";
static __thread int  g_pend_exc = 0;
static __thread void *g_pend_exc_obj = 0;
static void *proxy_make_kind(long long ptr, uint32_t kind) {
  if (g_proxy_pool_n >= MAX_PROXY_OBJ) return jni_make_object("jniproxy");
  FakeProxy *p = &g_proxy_pool[g_proxy_pool_n++];
  p->tag = TAG_CLASS; p->kind = kind; p->ptr = ptr; g_last_proxy = p;   /* TAG_CLASS -> free_ref ignores it */
  return p;
}
static void *proxy_make(long long ptr) { return proxy_make_kind(ptr, PROXY_KIND_JNIBRIDGE); }
static FakeProxy *proxy_of(void *obj) {
  uintptr_t a = (uintptr_t)obj, lo = (uintptr_t)g_proxy_pool, hi = (uintptr_t)(g_proxy_pool + g_proxy_pool_n);
  if (a >= lo && a < hi && ((a - lo) % sizeof(FakeProxy)) == 0) return (FakeProxy *)obj;
  return 0;
}
static long long proxy_ptr_of(void *obj) {
  uintptr_t a = (uintptr_t)obj, lo = (uintptr_t)g_proxy_pool, hi = (uintptr_t)(g_proxy_pool + g_proxy_pool_n);
  if (a >= lo && a < hi && ((a - lo) % sizeof(FakeProxy)) == 0) return ((FakeProxy *)obj)->ptr;
  return 0;
}
/* Build #134: identify the peer's dispatch function. The JNIBridge.invoke
 * trampoline tail-calls peer->vtable[2] (it loads [vtable+0x10]); logging
 * the vtable and that slot lets a test log resolve the exact dispatch
 * function against the boot's module bases, ending the guesswork about
 * what the peer compares before it rejects an invoke. JNIBRIDGE peers
 * only: GCHANDLE "ptrs" are small integer handles -- never deref those. */
static void log_peer_vtable(const char *where, long long ptr) {
  if (ptr < 0x10000 || (ptr & 7)) return;
  void **vt = *(void ***)ptr;
  if (!vt) return;
  debugPrintf("[jni134] peer %s ptr=0x%llx vtable=%p dispatch=%p slots: %p %p %p %p\n",
              where, (unsigned long long)ptr, (void *)vt, vt[2], vt[0], vt[1], vt[2], vt[3]);
}
/* Invoke one method on a proxy through Unity's bridge. ProxyObject dispatch checks
   the jclass matches the interface and the methodID == the method (pointer compare);
   j_FromReflectedMethod passes a TAG_ID methodID straight through so it matches. */
static void proxy_invoke(void *proxy, void *cls, void *method, void *args) {
  long long ptr = proxy_ptr_of(proxy);
  if (!ptr || !g_jnibridge_invoke) return;
  /* Build #133: consume any exception left pending on this thread before
   * invoking. Unity's JavaException translator (libunity 0x129e12c)
   * RETHROWS the exception after describing it, expecting the managed
   * layer to consume it at the boundary; our drain loop is that boundary
   * and nobody consumed it, so in test #132 the peer's entry
   * ExceptionCheck saw the stale exception and aborted invoke #2/#3
   * before any dispatch was attempted. */
  if (g_pend_exc) {
    debugPrintf("[jni133] clearing stale pending exception (%s: %s) at invoke .%s entry\n",
                g_pend_exc_cls, g_pend_exc_msg, ((FakeID *)method)->name);
    g_pend_exc = 0; g_pend_exc_obj = 0;
    g_pend_exc_cls[0] = 0; g_pend_exc_msg[0] = 0;
  }
  { FakeProxy *fp = proxy_of(proxy);
    if (fp && fp->kind == PROXY_KIND_JNIBRIDGE) log_peer_vtable("invoke", ptr); }
  debugPrintf("[jni] proxy invoke %p ptr=%llx .%s\n", proxy, (unsigned long long)ptr, ((FakeID *)method)->name);
  /* Build #132 forensics: test #131 showed the bridge's peer dispatch
   * rejects every invoke (ThrowNew with the bare method name, same marker
   * object returned). Log the exact dispatch inputs the peer receives --
   * methodID pointer, class pointer + label, args array shape -- so a
   * rejection can be matched against what the peer resolved on its side. */
  {
    const FakeID *mid = (const FakeID *)method;
    int alen = -1; void *a0 = 0; char a0desc[80] = "-";
    if (args && *(uint32_t *)args == TAG_OBJARR) {
      FakeObjArray *fa = (FakeObjArray *)args;
      alen = fa->len; if (alen > 0) a0 = fa->items[0];
    }
    if (a0 && *(uint32_t *)a0 == TAG_OBJECT)
      snprintf(a0desc, sizeof a0desc, "obj:%s", ((FakeObject *)a0)->label);
    else if (a0)
      snprintf(a0desc, sizeof a0desc, "tag:0x%x", *(uint32_t *)a0);
    debugPrintf("[jni133] invoke inputs: method=%p (%s.%s %s) cls=%p (%s) args=%p rawtag=0x%08x len=%d arg0=%p (%s)\n",
                method, mid->cls, mid->name, mid->sig,
                cls, class_name_of(cls),
                args, args ? *(uint32_t *)args : 0, alen, a0, a0desc);
  }
  void *ret = g_jnibridge_invoke(fake_env, proxy, ptr, cls, method, args);
  debugPrintf("[jni131] invoke .%s -> ret=%p pend_exc=%d\n",
              ((FakeID *)method)->name, ret, g_pend_exc);
}
static void proxy_run_runnable(void *runnable) {
  proxy_invoke(runnable, intern_class("java/lang/Runnable"), get_id("java/lang/Runnable", "run", "()V", 0), (void *)0);
}

/* ---------------------------------------------------------------------------
 * #325: Unity's own startup gate -- "Your device does not match the hardware
 * requirements of this application."
 *
 * Test #324 finally named the black screen: the error dialog is built from
 * inside the FIRST nativeRender (right after the Internal-ErrorShader loads),
 * through UnityPlayer.setTitle/setMessage. #322 had the very same pair, so this
 * is not new: every build since then has been parking on it. Both methods were
 * UNMATCHED and returned null, so nothing was ever shown and the engine went on
 * to wait (the `[cond] WAIT ... Unity Main Thread` that follows) for a decision
 * that could never arrive. Frame 0 then never returns -> black screen, no crash.
 *
 * So answer the whole dialog family instead of null: a builder that accepts its
 * setters, an AlertDialog for create(), and show() pressing the affirmative
 * button (Continue/OK) through the OnClickListener proxy that Unity itself
 * created just before the dialog. Everything is logged with [dlg325], so the
 * next test shows the real button labels and whether the press releases the
 * engine.
 * ------------------------------------------------------------------------- */
static void *g_dlg325_builder = NULL;
static void *g_dlg325_dialog  = NULL;
static void *g_dlg325_listener[3];              /* positive, negative, neutral */
static char  g_dlg325_btn[3][40];
static int   g_dlg325_pressed = -1;

static void *dlg325_builder_obj(void) {
  if (!g_dlg325_builder)
    g_dlg325_builder = jni_make_object("android/app/AlertDialog$Builder");
  return g_dlg325_builder;
}
static void *dlg325_dialog_obj(void) {
  if (!g_dlg325_dialog)
    g_dlg325_dialog = jni_make_object("android/app/AlertDialog");
  return g_dlg325_dialog;
}
/* Case-insensitive substring without relying on strcasestr in newlib. */
static int dlg325_has_ci(const char *hay, const char *needle) {
  if (!hay || !needle || !needle[0]) return 0;
  for (const char *p = hay; *p; p++) {
    const char *a = p, *b = needle;
    while (*a && *b) {
      char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
      char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
      if (ca != cb) break;
      a++; b++;
    }
    if (!*b) return 1;
  }
  return 0;
}
static const char *dlg325_str(void *s) {
  if (s && *(uint32_t *)s == TAG_STRING) return ((FakeString *)s)->utf;
  return "";
}
/* Method id the peer will accept for onClick: reuse whatever id the engine
 * already minted for this (name,sig), whatever class label it used -- the
 * bridge compares methodIDs by pointer. */
static FakeID *dlg325_id_any(const char *name, const char *sig) {
  for (int i = 0; i < id_count; i++)
    if (!strcmp(id_pool[i].name, name) && !strcmp(id_pool[i].sig, sig))
      return &id_pool[i];
  return get_id("android/content/DialogInterface$OnClickListener", name, sig, 0);
}
static void dlg325_press(void) {
  if (g_dlg325_pressed >= 0) return;
  int pick = -1;
  for (int i = 0; i < 3 && pick < 0; i++) {
    const char *t = g_dlg325_btn[i];
    if (!t[0]) continue;
    if (dlg325_has_ci(t, "continue") || dlg325_has_ci(t, "ok") ||
        dlg325_has_ci(t, "yes") || dlg325_has_ci(t, "ignore") ||
        dlg325_has_ci(t, "retry")) pick = i;
  }
  if (pick < 0)
    for (int i = 0; i < 3 && pick < 0; i++) {
      const char *t = g_dlg325_btn[i];
      if (t[0] && !dlg325_has_ci(t, "abort") && !dlg325_has_ci(t, "quit") &&
          !dlg325_has_ci(t, "exit") && !dlg325_has_ci(t, "cancel")) pick = i;
    }
  if (pick < 0 && g_dlg325_btn[0][0]) pick = 0;
  if (pick < 0) {
    debugPrintf("[dlg325] show: no button recorded -> nothing to press\n");
    return;
  }
  void *listener = g_dlg325_listener[pick];
  debugPrintf("[dlg325] show: press '%s' (idx %d) listener=%p\n",
              g_dlg325_btn[pick], pick, listener);
  g_dlg325_pressed = pick;
  if (!listener) return;
  void *args = j_NewObjectArray(fake_env, 2, (void *)0, (void *)0);
  FakeObjArray *fa = args;
  if (fa && fa->tag == TAG_OBJARR) {
    fa->items[0] = dlg325_dialog_obj();
    fa->items[1] = jni_make_object("java/lang/Integer");
  }
  proxy_invoke(listener, intern_class("android/content/DialogInterface$OnClickListener"),
               dlg325_id_any("onClick", "(Landroid/content/DialogInterface;I)V"), args);
}
/* Returns 1 when the call belonged to the dialog family (and sets *out). */
static int dlg325_object(void *recv, const FakeID *id, va_list va, void **out) {
  const char *n = id->name;
  *out = NULL;
  if (!strcmp(n, "setTitle") || !strcmp(n, "setMessage") ||
      strstr(n, "Button") || strstr(n, "ChoiceItems") ||
      !strcmp(n, "setIcon") || !strcmp(n, "setView") ||
      !strcmp(n, "setItems") || !strcmp(n, "setAdapter") ||
      !strcmp(n, "setCancelable") || !strcmp(n, "setCanceledOnTouchOutside") ||
      !strcmp(n, "setOnCancelListener") || !strcmp(n, "setOnDismissListener") ||
      !strcmp(n, "setInverseBackgroundForced")) {
    char text[80] = "";
    void *listener = NULL;
    if (strstr(id->sig, "Ljava/lang/CharSequence;"))
      snprintf(text, sizeof text, "%s", dlg325_str(va_arg(va, void *)));
    if (strstr(id->sig, "$OnClickListener;"))
      listener = va_arg(va, void *);
    int idx = strcmp(n, "setPositiveButton") == 0 ? 0 :
              strcmp(n, "setNegativeButton") == 0 ? 1 :
              strcmp(n, "setNeutralButton")  == 0 ? 2 : -1;
    if (idx >= 0) {
      snprintf(g_dlg325_btn[idx], sizeof g_dlg325_btn[idx], "%s", text);
      g_dlg325_listener[idx] = listener;
      debugPrintf("[dlg325] %s(\"%s\", listener=%p) -> builder\n", n, text, listener);
    } else {
      debugPrintf("[dlg325] %s(\"%.60s\") -> builder\n", n, text);
    }
    *out = dlg325_builder_obj();
    return 1;
  }
  if (!strcmp(n, "create") && sig_returns(id->sig, "Landroid/app/AlertDialog;")) {
    debugPrintf("[dlg325] create -> AlertDialog %p\n", (void *)dlg325_dialog_obj());
    *out = dlg325_dialog_obj();
    return 1;
  }
  return 0;
}
/* Void half: show()/dismiss() live here. */
static void dlg325_void(void *recv, const FakeID *id, va_list va) {
  (void)recv; (void)va;
  if (!g_dlg325_builder) return;   /* no dialog family in play: not ours */
  if (!strcmp(id->name, "show")) {
    debugPrintf("[dlg325] show cls=%s recv=%p\n", id->cls, recv);
    dlg325_press();
    return;
  }
  if (!strcmp(id->name, "dismiss") || !strcmp(id->name, "cancel") ||
      !strcmp(id->name, "hide")) {
    debugPrintf("[dlg325] %s\n", id->name);
  }
}
/* Message.sendToTarget(): the factory's HandlerThread never pumps its Looper, so the
   message is never delivered to callback.handleMessage(msg). Deliver it ourselves to
   the most-recently created proxy (the Handler$Callback the factory just built). */
static void handler_deliver_message(void *callback) {
  void *msg  = g_last_message ? g_last_message : jni_make_object("android/os/Message");
  debugPrintf("[jni131] deliver handleMessage msg=%p (%s)\n",
              msg, g_last_message ? "obtained object" : "fabricated");
  /* Build #135: bridge snapshot at delivery time; compare with the
   * [jni135] wait-entry snapshots from imports.c -- whichever field the
   * native continuation was supposed to write stays visibly stale. */
  if (g_choreo_bridge) {
    void *o = g_choreo_bridge;
    void *cell = *(void **)((char *)o + 0xe8);
    debugPrintf("[jni135] bridge deliver obj=%p cell=%p cell0=%p cellflag=%d "
                "f0=%p p178=%p b8=%d b188=%d\n",
                o, cell, cell ? *(void **)cell : 0,
                cell ? (int)((uint32_t *)cell)[2] : -1,
                *(void **)((char *)o + 0xf0), *(void **)((char *)o + 0x178),
                (int)((unsigned char *)o)[8], (int)((unsigned char *)o)[0x188]);
  }
  /* Build #136: release the bridge wait ourselves. The callback peer
   * is the bridge object's own +0x68 interface facet (test #135:
   * invoke ptr == bridge obj + 0x68), so the bridge is peer - 0x68 --
   * validated against the constructor-installed vtable (libunity
   * 0x16c7ac8). The constructor waits for the cell at +0xe8 to be
   * filled with a handle; the only handle it produced during setup is
   * the object stored at +0xf0. Write that handle into the cell and
   * broadcast the bridge cond (+0x34; the wrapper's real cond handle
   * lives in that slot). If +0xf0 is the wrong payload, the crash or
   * the pacing behaviour afterwards shows how the handle is really
   * used -- either way the stall question gets answered. */
  {
    long long peer = proxy_ptr_of(callback);
    FakeProxy *fp = (FakeProxy *)callback;
    if (peer && fp && fp->kind == PROXY_KIND_JNIBRIDGE && unity_mod.load_virtbase) {
      char *obj = (char *)(uintptr_t)peer - 0x68;
      if (*(void **)obj == (void *)((uintptr_t)unity_mod.load_virtbase + 0x16c7ac8)) {
        void *cell = *(void **)(obj + 0xe8);
        void *f0 = *(void **)(obj + 0xf0);
        if (cell && !*(void **)cell && f0) {
          *(void **)cell = f0;
          pthread_cond_t *cnd = *(pthread_cond_t **)(obj + 0x34);
          if (cnd) pthread_cond_broadcast(cnd);
          debugPrintf("[jni136] bridge release obj=%p cell=%p <- f0=%p cond=%p\n",
                      (void *)obj, cell, f0, (void *)cnd);
        } else {
          debugPrintf("[jni136] bridge obj=%p: no write (cell=%p cell0=%p f0=%p)\n",
                      (void *)obj, cell, cell ? *(void **)cell : 0, f0);
        }
        /* Build #137: cell filled (by us or already) = the bridge is
         * registered; start the 60Hz frame ticker the Choreographer
         * would have driven. */
        if (cell && *(void **)cell) jni137_start_ticker();
      }
    }
  }
  void *args = j_NewObjectArray(fake_env, 1, (void *)0, msg);
  proxy_invoke(callback, intern_class("android/os/Handler$Callback"),
               get_id("android/os/Handler$Callback", "handleMessage", "(Landroid/os/Message;)Z", 0), args);
}
/* ---------------------------------------------------------------------------
 * Google Play Games sign-in.
 *
 * GPGS 0.11.01's AndroidClient.Authenticate(isAutoSignIn, callback) does:
 *
 *     client = PlayGames.getGamesSignInClient(activity)
 *     task   = isAutoSignIn ? client.isAuthenticated() : client.signIn()
 *     AndroidTaskUtils.AddOnSuccessListener(task, r => {
 *         r.isAuthenticated() ? callback(Success) : callback(Canceled); })
 *     AndroidTaskUtils.AddOnFailureListener(task, e => callback(InternalError))
 *
 * Handing back null for getGamesSignInClient makes Authenticate throw a
 * NullReferenceException on the very first line -- BEFORE either listener is
 * registered -- so `callback` never runs at all. SocialPlatformManager is
 * waiting on exactly that callback to clear its signing-in state, so the profile
 * UI never becomes usable. One managed exception, no crash, permanent soft-lock.
 *
 * That is NOT what an Android device does with no network or no Play Services.
 * There you still get a live GamesSignInClient; the task simply completes
 * UNAUTHENTICATED, the callback fires with a failure, and the game drops into
 * offline mode. Which is why the game plays fine offline on first boot.
 *
 * So we do the same: live handles, and the task completes immediately with
 * isAuthenticated == false. Firing synchronously inside addOnSuccessListener is
 * what Play Services itself does when the task is already complete, and it means
 * exactly one completion -- addOnFailureListener afterwards is a no-op, so the
 * callback cannot run twice.
 *
 * NOTE this is independent of the UseGooglePlay / CloudEnabled PlayerPrefs that
 * playgames_stub.c seeds. Those gate the GAME's own cloud-save feature; the GPGS
 * plugin bootstraps itself from PlayGamesHelperObject.Update() regardless of
 * them, so the prefs alone do not keep this path dormant.
 * ------------------------------------------------------------------------- */
/* Invoke one method on a GCHandle-backed proxy. Unlike the JNIBridge path the
 * method is identified by NAME, so no jclass/jmethodID has to line up. */
static void proxy_invoke_gchandle(FakeProxy *p, const char *method, void *args) {
  if (!g_native_proxy_invoke) return;
  debugPrintf("[jni] nativeProxyInvoke handle=%lld .%s\n", p->ptr, method);
  g_native_proxy_invoke(fake_env, NULL, p->ptr, jni_make_string(method), args);
}

static void gpgs_complete_signin(void *listener) {
  /* Say plainly when this cannot work. A dead proxy is the failure mode that
   * already cost several boots: proxy_invoke returns silently on a null ptr, so
   * the task "completes" into nothing, no exception is raised, and the only
   * visible symptom is a screen with no buttons. Name it in the log instead. */
  FakeProxy *p = listener ? proxy_of(listener) : 0;
  if (!p) {
    debugPrintf("[gpgs] sign-in NOT completed: listener=%p is not a live proxy "
                "-- callback cannot fire, SocialPlatformManager.IsSigningIn will "
                "stay true and every profile button stays hidden\n", listener);
    return;
  }
  void *result = jni_make_object("com/google/android/gms/games/AuthenticationResult");
  void *args   = j_NewObjectArray(fake_env, 1, (void *)0, result);

  if (p->kind == PROXY_KIND_GCHANDLE) {
    if (!g_native_proxy_invoke) {
      debugPrintf("[gpgs] sign-in NOT completed: nativeProxyInvoke unresolved "
                  "(ReflectionHelper natives not registered yet)\n");
      return;
    }
    debugPrintf("[gpgs] completing sign-in task, GCHandle proxy %p handle=%lld: "
                "isAuthenticated=false (offline-Android behaviour)\n",
                listener, p->ptr);
    proxy_invoke_gchandle(p, "onSuccess", args);
    return;
  }

  if (!g_jnibridge_invoke) {
    debugPrintf("[gpgs] sign-in NOT completed: JNIBridge.invoke unresolved\n");
    return;
  }
  debugPrintf("[gpgs] completing sign-in task, JNIBridge proxy %p ptr=%llx: "
              "isAuthenticated=false (offline-Android behaviour)\n",
              listener, (unsigned long long)p->ptr);
  proxy_invoke(listener, intern_class("com/google/android/gms/tasks/OnSuccessListener"),
               get_id("com/google/android/gms/tasks/OnSuccessListener",
                      "onSuccess", "(Ljava/lang/Object;)V", 0), args);
}

static uint64_t g_frame_ns = 0;   /* frameTimeNanos for boxed-Long unboxing */
static void *g_frame_cb = 0;      /* registered Choreographer FrameCallback proxy */
static void deliver_doframe(void *cb) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  g_frame_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  void *boxed = jni_make_object("java/lang/Long");
  void *args  = j_NewObjectArray(fake_env, 1, (void *)0, boxed);
  static int logged = 0;
  if (logged < 3) { logged++; debugPrintf("[jni] doFrame tick -> %p (vsync pump)\n", cb); }
  proxy_invoke(cb, intern_class("android/view/Choreographer$FrameCallback"),
               get_id("android/view/Choreographer$FrameCallback", "doFrame", "(J)V", 0), args);
}
/* drain thread: runs posted work off the main thread (no self-deadlock / re-entrancy) */
#define RUNQ_N 128
static void *g_runq[RUNQ_N]; static int g_runq_kind[RUNQ_N]; static int g_runq_head = 0, g_runq_tail = 0;
static Mutex g_runq_lk; static CondVar g_runq_cv; static int g_runq_started = 0;
static void run_drain_thread(void *arg) {
  (void)arg;
  static uint8_t drain_tls[BIONIC_TLS_SIZE] __attribute__((aligned(16)));
  install_bionic_tls(drain_tls);
  for (;;) {
    mutexLock(&g_runq_lk);
    if (g_runq_head == g_runq_tail) {
      if (g_frame_cb) condvarWaitTimeout(&g_runq_cv, &g_runq_lk, 16000000ULL); /* vsync tick */
      else            condvarWait(&g_runq_cv, &g_runq_lk);
    }
    void *o = 0; int k = 0, have = 0;
    if (g_runq_head != g_runq_tail) {
      o = g_runq[g_runq_head]; k = g_runq_kind[g_runq_head];
      g_runq_head = (g_runq_head + 1) % RUNQ_N; have = 1;
    }
    void *fcb = g_frame_cb; g_frame_cb = 0;   /* one-shot: doFrame re-registers */
    mutexUnlock(&g_runq_lk);
    if (have) { if (k == 0) proxy_run_runnable(o); else handler_deliver_message(o); }
    if (fcb) deliver_doframe(fcb);
  }
}
static Thread g_runq_thr;
static void runq_post(void *obj, int kind) {
  if (!obj) return;
  mutexLock(&g_runq_lk);
  if (!g_runq_started) {
    g_runq_started = 1;
    if (R_SUCCEEDED(threadCreate(&g_runq_thr, run_drain_thread, NULL, NULL, 0x8000, 0x2C, -2)))
      threadStart(&g_runq_thr);
  }
  int nt = (g_runq_tail + 1) % RUNQ_N;
  if (nt != g_runq_head) { g_runq[g_runq_tail] = obj; g_runq_kind[g_runq_tail] = kind; g_runq_tail = nt; }
  condvarWakeOne(&g_runq_cv);
  mutexUnlock(&g_runq_lk);
}
static void post_runnable(void *runnable) { runq_post(runnable, 0); }
static void post_message(void) { runq_post(g_last_proxy, 1); }
static int g_msg_what = 0;   /* captured from Handler.obtainMessage(what) for msg.what reads */
unsigned g_kbd_trace;      /* set when swkbd closes; counts down as we log */
/* Unity soft-input natives (captured at RegisterNatives, invoked on close). */
void *g_u_setInputString, *g_u_setInputSel, *g_u_softClosed,
     *g_u_softCancel, *g_u_kbdVisible;
/* Push the swkbd result into Unity exactly as its Java keyboard would. */
void kbd_push_result(const char *text, int cancelled) {
  typedef void (*fn_str)(void *, void *, void *);
  typedef void (*fn_ii)(void *, void *, int, int);
  typedef void (*fn_v)(void *, void *);
  typedef void (*fn_z)(void *, void *, int);
  void *cls = intern_class("com/unity3d/player/UnityPlayer");
  if (!text) text = "";
  int len = (int)strlen(text);
  debugPrintf("[kbd] push \"%s\" cancelled=%d (str=%p closed=%p)\n",
              text, cancelled, g_u_setInputString, g_u_softClosed);
  if (!cancelled && g_u_setInputString)
    ((fn_str)g_u_setInputString)(fake_env, cls, jni_make_string(text));
  if (!cancelled && g_u_setInputSel)
    ((fn_ii)g_u_setInputSel)(fake_env, cls, len, len);
  if (g_u_kbdVisible) ((fn_z)g_u_kbdVisible)(fake_env, cls, 0);
  if (cancelled) { if (g_u_softCancel) ((fn_v)g_u_softCancel)(fake_env, cls); }
  else           { if (g_u_softClosed) ((fn_v)g_u_softClosed)(fake_env, cls); }
}
static void *act_object(const FakeID *id, va_list va) {
  /* #323: this build reaches libunity's Android dialog builder exactly once
   * during frame 0 (JNI: UnityPlayer.setTitle / .setMessage) and every call in
   * the chain answers null, so no dialog can exist and nothing can dismiss it.
   * libunity dispatches that dialog block indirectly (no bl reaches it), so the
   * TEXT is the only thing that names which code path -- and which failure --
   * wants a box on screen. Record it through xd_stage as well: in #322's log the
   * tail is gone by this point, and xd_stage writes its own fsynced raw fd, so a
   * wedged stdio lock cannot lose the one line that matters. */
  if (!strcmp(id->name, "setTitle") || !strcmp(id->name, "setMessage") ||
      !strcmp(id->name, "setPositiveButton") || !strcmp(id->name, "setNegativeButton")) {
    extern void xd_stage(const char *tag);
    const char *s = first_string_arg(id->sig, va);
    if (!s) s = "";
    debugPrintf("[dlg323] %s.%s(\"%s\")\n", id->cls, id->name, s);
    char tag[96];
    snprintf(tag, sizeof tag, "dlg323 %s.%s [%.40s]", id->cls, id->name,
             s[0] ? s : "(none)");
    xd_stage(tag);
  }
  if (g_kbd_trace) { g_kbd_trace--;
    debugPrintf("[kbd] after-kbd obj call: %s.%s sig=%s\n",
                id->cls[0] ? id->cls : "?", id->name[0] ? id->name : "?",
                id->sig[0] ? id->sig : "?"); }
  /* A String-returning keyboard call: show it, then hand back what was typed.
   * This is the path this game uses -- it never polls a getter afterwards. */
  if (is_editbox_show(id->name) && sig_returns(id->sig, "Ljava/lang/String;")) {
    editbox_show(first_string_arg(id->sig, va), 64);
    const char *t = editbox_text();
    debugPrintf("[kbd] show-returns-text %s.%s -> \"%s\"\n",
                id->cls[0] ? id->cls : "?", id->name, t ? t : "");
    return jni_make_string(t ? t : "");
  }
  if (is_editbox_text(id->name)) {
    const char *t = editbox_text();
    debugPrintf("[kbd] text getter(obj) %s.%s -> \"%s\"\n",
                id->cls[0] ? id->cls : "?", id->name, t ? t : "");
    return jni_make_string(t ? t : "");
  }
  /* JNIBridge.newInterfaceProxy(long nativePtr, Class[] ifaces) -> remember the
   * proxy so a later Handler.post(runnable) can invoke its run() (see post_runnable). */
  if (name_has(id->name, "newInterfaceProxy")) {
    long long ptr = va_arg(va, long long);
    void *proxy = proxy_make(ptr);
    debugPrintf("[jni] newInterfaceProxy ptr=%llx -> proxy=%p\n", (unsigned long long)ptr, proxy);
    log_peer_vtable("newInterfaceProxy", ptr);
    return proxy;
  }
  /* ReflectionHelper.newProxyInstance(long nativePtr, Class iface)
   *
   * The OTHER way Unity mints an AndroidJavaProxy. bitter.jnibridge.JNIBridge
   * .newInterfaceProxy above takes a Class[]; this one takes a single Class, and
   * managed code reaches it through a different path in AndroidJavaProxy. Both
   * produce an object whose method calls must come back to us through
   * JNIBridge.invoke, so both need a live proxy handle.
   *
   * Leaving this unimplemented returns null, and a null proxy is invisible: the
   * registration call that receives it succeeds, nothing throws, and the
   * callback simply never fires. That is what stalled Google Play sign-in --
   * GPGS builds its OnSuccessListener here, so completing the task had nothing
   * to dispatch to, SocialPlatformManager.ProcessAuthentication was never
   * called, IsSigningIn stayed true, and SelectSlotScreen.UpdateButtons kept
   * every profile button hidden (libil2cpp+0x5A6EF0 reads that bool and calls
   * SetActive(false) on the lot).
   *
   * This is NOT specific to Play Games -- any AndroidJavaProxy created through
   * this entry point was silently dead. */
  if (name_has(id->name, "newProxyInstance")) {
    long long h = va_arg(va, long long);
    void *proxy = proxy_make_kind(h, PROXY_KIND_GCHANDLE);
    debugPrintf("[jni] newProxyInstance gchandle=%lld -> proxy=%p\n", h, proxy);
    return proxy;
  }
  /* Handler.obtainMessage(what): must return a REAL Message or the game's C++
   * wrapper null-checks and silently skips msg.sendToTarget() -- the UI-manager
   * factory then waits forever for handleMessage's side effect. Capture 'what'
   * so the callback's msg.what field read sees the right value. */
  if (name_has(id->name, "obtainMessage")) {
    if (id->sig[1] == 'I') g_msg_what = va_arg(va, int);
    debugPrintf("[jni] obtainMessage what=%d -> Message\n", g_msg_what);
    g_last_message = jni_make_object("android/os/Message");
    return g_last_message;
  }
  if (name_has(id->name, "getLooper") || name_has(id->name, "getMainLooper"))
    return jni_make_object("android/os/Looper");
  if (name_has(id->name, "getInstance") && name_has(id->cls, "Choreographer"))
    return jni_make_object("android/view/Choreographer");
  /* Unity launch args: libunity reads currentActivity.getIntent().getStringExtra("unity").
   * Serve -job-worker-count 0 to run jobs inline on main: diagnostic for the
   * UIGeometryJob garbage-input crash (if it persists inline, the corruption
   * predates the job and the crash stack shows the producer; if it vanishes,
   * it's a job/fence lifetime race) -- and a potential playable workaround.
   * The JobSystem log line 'Creating JobQueue using job-worker-count value %d'
   * confirms the effective value. */
  if (name_has(id->name, "getIntent"))
    return jni_make_object("android/content/Intent");
  if (name_has(id->name, "getExtras"))
    return jni_make_object("android/os/Bundle");
  if (name_has(id->cls, "Bundle") && (name_has(id->name, "getString") || name_has(id->name, "getCharSequence"))) {
    debugPrintf("[jni] Bundle.%s -> launch args served\n", id->name);
    return jni_make_string("");
  }
  if (name_has(id->name, "getStringExtra")) {
    const char *k = first_string_arg(id->sig, va);
    if (k && !strcmp(k, "unity")) {
      debugPrintf("[jni] getStringExtra(unity) -> launch args served (-force-gles)\n");
      return jni_make_string("-force-gles");
    }
    return NULL;
  }
  /* Uri.encode/decode: Unity round-trips PlayerPrefs keys through these. We are
   * the storage, so identity (return the input string) round-trips correctly and
   * keeps keys non-empty. Must precede the generic handlers. */
  if (name_has(id->cls, "net/Uri") && (name_has(id->name, "encode") || name_has(id->name, "decode")))
    return va_arg(va, void *);
  if (name_has(id->name, "AssetManager") || sig_returns(id->sig, "Landroid/content/res/AssetManager;"))
    return get_asset_manager_obj();
  if (name_has(id->name, "ClassLoader") || sig_returns(id->sig, "Ljava/lang/ClassLoader;"))
    return get_classloader_obj();
  if (sig_returns(id->sig, "Ljava/lang/Class;"))
    return intern_class("java/lang/Object");
  // version / package / device / storage strings
  if (name_has(id->name, "VersionName")) return jni_make_string(APP_VERSION_NAME);
  if (name_has(id->name, "PackageName")) return jni_make_string(GAME_PACKAGE);
  if (name_has(id->name, "DeviceModel")) return jni_make_string("Switch");
  /* The reference port answered a set of OBB / .mvgl archive-name getters here.
   * The Room Three has no OBB: it ships an App Bundle whose install-time asset pack
   * (split_UnityDataAssetPack) is merged into assets/bin/Data by
   * tools/install_assets.py, so every archive is already a plain file under
   * data_dir(). Those getters are removed rather than left returning another
   * game's archive names -- they matched by substring, so a same-named method
   * here would have been handed another game's archive name and failed in a
   * confusing way. */
  if (name_has(id->name, "getProperty"))
    return getproperty_value(jni_string_utf(va_arg(va, void *)));
  if (name_has(id->name, "Language") || name_has(id->name, "language"))
    return jni_make_string(lang_code());
  // Environment.getExternalStorageState() must return the SAME token as the
  // Environment.MEDIA_MOUNTED field ("mounted", see field_object) or the engine
  // decides external storage is unavailable and the save path never initialises.
  if (name_has(id->cls, "os/Environment")) {
    if (name_has(id->name, "ExternalStorageState")) return jni_make_string("mounted");
    if (name_has(id->name, "Directory")) return jni_make_object("java/io/File"); /* ->getAbsolutePath */
  }
  // java.util.Locale. The game's LocalizationController ctor reads the device
  // locale to pick its language, via the standard three-call sequence:
  //
  //     Locale.getDefault()  ->  .getLanguage()  /  .getCountry()
  //
  // getDefault() is STATIC and its return type is rewritten to
  // Ljava/lang/Object; by the reflection bridge, so it matched none of the
  // string cases below, fell through act_object entirely, and returned NULL --
  // and the managed side then called .getLanguage() on a null AndroidJavaObject.
  // That is NRE #2 in the log (Technology.Core.Localization.LocalizationController
  // ::.ctor +0x4c0, immediately after `getMethodID(java/util/Locale.getDefault)`).
  // Localization dying in its constructor takes every localized UI string with
  // it, which is why the menu music loads and plays while nothing renders.
  //
  // getLanguage() was missing too: it returns Ljava/lang/String; so it hit the
  // generic "" fallback at the end of act_object rather than lang_code(). Even
  // with a non-null Locale that would have left the language blank.
  //
  // Any non-null object works as the Locale: subsequent getLanguage/getCountry
  // calls carry id->cls from the method ID the game minted against
  // java/util/Locale, so they re-enter this same block regardless of the
  // object's own label.
  if (name_has(id->cls, "Locale")) {
    const char *cc, *i3l, *i3c, *tag;
    lang_locale_tokens(&cc, &i3l, &i3c, &tag);
    if (!strcmp(id->name, "getDefault") || !strcmp(id->name, "getLocale"))
      return jni_make_object("java/util/Locale");
    if (!strcmp(id->name, "getLanguage"))    return jni_make_string(lang_code());
    if (!strcmp(id->name, "getCountry"))     return jni_make_string(cc);
    if (!strcmp(id->name, "getISO3Language"))return jni_make_string(i3l);
    if (!strcmp(id->name, "getISO3Country")) return jni_make_string(i3c);
    if (!strcmp(id->name, "toLanguageTag")) {
      /* BCP-47 uses a hyphen ("en-US"); lang_locale_tokens' tag is the POSIX
       * underscore form ("en_US"). Converting rather than returning tag raw
       * matters because managed code parses this with Split('-'). */
      static char bcp[32];
      snprintf(bcp, sizeof bcp, "%s", tag);
      for (char *q = bcp; *q; q++) if (*q == '_') *q = '-';
      return jni_make_string(bcp);
    }
    if (!strcmp(id->name, "toString") || name_has(id->name, "getDisplayName") ||
        name_has(id->name, "getDisplayLanguage"))
      return jni_make_string(tag);
  }
  /* [apk138] getPackageCodePath() feeds the engine's dataPath, and
   * Addressables builds every bundle URL as
   * 'jar:file://<dataPath>!/assets/...'. The generic "Path" catch below
   * answered the game-root DIRECTORY ("/switch/aota"), so the archive part
   * of the URL collapsed to empty ('jar:file://!/assets/...') and libunity's
   * jar archive reader (ArchiveStorageReader::MakeStorageUsed) bailed
   * in-memory -- "Unable to open archive file" -- for every bundle, without
   * ever calling open(). main.c now materialises a real base.apk (a
   * stored-entry ZIP of the asset pack's 'assets/' tree) in the game root;
   * answer with ITS path so the engine's own zip reader serves the bundles.
   * Exact-name match, deliberately ahead of the substring catch. */
  if (!strcmp(id->name, "getPackageCodePath")) {
    static char apk[800];
    snprintf(apk, sizeof apk, "%s/base.apk", managed_path(data_dir()));
    debugPrintf("[data] getPackageCodePath -> %s [apk138]\n", apk);
    return jni_make_string(apk);
  }
  if (name_has(id->name, "DataPath") || name_has(id->name, "StoragePath") ||
      name_has(id->name, "FilesDir") || name_has(id->name, "RootPath") ||
      name_has(id->name, "ObbDir") || name_has(id->name, "AssetPath") ||
      name_has(id->name, "Path"))
    return jni_make_string(managed_path(data_dir()));
  // text the user typed on the Switch software keyboard
  if (is_editbox_text(id->name)) {
    const char *t = editbox_text();
    debugPrintf("[kbd] text getter %s.%s -> \"%s\"\n",
                id->cls[0] ? id->cls : "?", id->name, t ? t : "(null)");
    return jni_make_string(t);
  }
  kbd_sniff(id->cls, id->name);   /* a jstring getter lands here, not in act_void */
  // Android object getters that must NOT be null, or the engine aborts the
  // chain. getPackageInfo()/getApplicationInfo() are how Unity reaches
  // PackageInfo.versionName/versionCode (-> Application.version); returning null
  // here is why the version stayed blank even with field access fixed -- Unity
  // got a null PackageInfo and never read the field. Hand back live (opaque)
  // objects; the subsequent field reads then resolve via field_object/field_int.
  if (name_has(id->name, "getPackageInfo"))     return jni_make_object("android/content/pm/PackageInfo");
  if (name_has(id->name, "getApplicationInfo")) return jni_make_object("android/content/pm/ApplicationInfo");
  if (name_has(id->name, "getPackageManager"))  return jni_make_object("android/content/pm/PackageManager");
  if (name_has(id->name, "getResources"))       return jni_make_object("android/content/res/Resources");
  if (name_has(id->name, "getConfiguration"))   return jni_make_object("android/content/res/Configuration");
  /* --- accessors that must not be null, found by the UNMATCHED log ---------
   *
   * Every one of these was returning NULL or "" silently before §16e made the
   * fallbacks visible. They are all the same shape: the game (or Unity) asks
   * for a handle it will immediately call another method on, so a null turns
   * into a NullReferenceException one frame later, far from the cause.
   *
   * The Room Three has no vendor Java bridge of its own -- com.FireproofStudios
   * .TheRoom4 contains only BuildConfig and the R resource classes -- so the
   * only activity handle anything asks for is UnityPlayer.currentActivity,
   * which is answered below.
   *
   * Runtime permissions: the game reaches Unity's own
   * com.unity3d.player.IPermissionRequestCallbacks. Nothing it does needs a
   * permission on this platform (no mic, no camera, no external storage), so
   * hand back a live object and let the callback path resolve rather than
   * leaving a null for a state machine to trip on. */
  if (name_has(id->cls, "IPermissionRequestCallbacks") ||
      name_has(id->cls, "PermissionRequest"))
    return jni_make_object("com/unity3d/player/IPermissionRequestCallbacks");

  /* (The reference port answered com.prime31.GoogleIABPlugin.instance() here.
   *  The Room Three has no in-app purchases and no Prime31 plugin -- neither
   *  appears in its dex or its metadata string literals -- so the block is
   *  removed rather than kept as an unreachable branch.) */
  /* Activity.getWindow() -> Window -> getDecorView() -> View. Unity walks this
   * chain during display setup; a null Window ends it at the first step. */
  if (!strcmp(id->name, "getWindow"))    return jni_make_object("android/view/Window");
  if (!strcmp(id->name, "getDecorView")) return jni_make_object("android/view/View");
  /* getContentResolver() feeds Settings$Secure.getString(resolver, "android_id").
   * The device id degrades to "" either way, but a null resolver throws on the
   * way there instead of degrading. */
  if (!strcmp(id->name, "getContentResolver"))
    return jni_make_object("android/content/ContentResolver");
  /* Object.getClass(). Unity's _AndroidJNIHelper.GetSignature(object) calls
   * this on a live Java object to build a JNI signature; a null result throws
   * inside GetSignature, which is NREs #1 and #4 in the boot-3 log (both
   * immediately after `getMethodID(java/lang/Object.getClass)`). The class had
   * no handler at all, and its return type is Ljava/lang/Class; or
   * Ljava/lang/Object; depending on the call site, so neither string fallback
   * caught it either.
   *
   * Returning the class the method id was minted against is the honest answer
   * we can give: the reflection bridge has already collapsed most receivers to
   * java/lang/Object, so this yields a valid, interned, self-consistent Class
   * rather than a null. Exact strcmp, NOT name_has -- "getClass" is a prefix of
   * "getClassLoader" and swallowing that would be wrong. */
  if (!strcmp(id->name, "getClass"))
    return intern_class(id->cls[0] ? id->cls : "java/lang/Object");
  /* PlayAssetDeliveryUnityWrapper -- Unity's Play Asset Delivery bridge.
   * The game calls new PlayAssetDeliveryUnityWrapper(unityPlayer, context)
   * during startup. Without this, the init returns null and asset loading
   * may stall waiting for PAD. Return a dummy object; the asset_pack.c
   * file-based fallback handles actual asset reads. */
  if (name_has(id->sig, "PlayAssetDeliveryUnityWrapper"))
    return jni_make_object("com/unity3d/player/PlayAssetDeliveryUnityWrapper");
  /* ClassLoader handles are only ever passed back to us (Class.forName's third
   * argument, findLibrary), so any non-null interned object serves. Deliberately
   * NOT handling forName itself: returning a Class for a type that genuinely is
   * not present (PlayGames, IAB) would push the game INTO code that cannot work
   * here, which is worse than the ClassNotFound path it takes today. */
  if (!strcmp(id->name, "getClassLoader"))
    return jni_make_object("java/lang/ClassLoader");

  /* Settings.Secure.getString(resolver, "android_id") and friends. The generic
   * "" fallback below is a bad answer specifically here: the device id is used
   * to key analytics identity and, in some titles, the local profile. Code that
   * treats "" as "no id yet" can retry or refuse to initialise. Hand back a
   * stable, syntactically plausible 64-bit hex id -- constant across boots so
   * anything cached against it stays valid. */
  if (name_has(id->cls, "Settings$Secure") && name_has(id->name, "getString"))
    return jni_make_string("a1b2c3d4e5f60718");

  /* --- Singleton fallback (android32 pattern, proven on their Unity port) ----
   * Unhandled static instance()/getInstance()/sharedInstance() with () args
   * and an object return: answer the class's pooled singleton object instead
   * of null. A null here is always a NullPointerException one call later, far
   * from the cause. jni_make_object() pools by label, so the answer is stable
   * per class across calls -- genuine singleton semantics for a fake JVM. */
  if (id->is_static &&
      (!strcmp(id->name, "instance") || !strcmp(id->name, "getInstance") ||
       !strcmp(id->name, "sharedInstance")) &&
      id->sig[0] == '(' && id->sig[1] == ')') {
    const char *sret = strchr(id->sig, ')');
    if (sret && (sret[1] == 'L' || sret[1] == '[')) {
      debugPrintf("[jni] SINGLETON fallback: %s.%s%s\n",
                  id->cls[0] ? id->cls : "?", id->name, id->sig);
      return jni_make_object(id->cls[0] ? id->cls : "java/lang/Object");
    }
  }

  /* ANY array-returning method that reached here. Java callers do arr.length or
   * a foreach immediately; an EMPTY array is always a safe answer and a null
   * never is. This is a general rule rather than a per-method case because the
   * boot-4 UNMATCHED list produced four of these at once (getDevices,
   * getDeviceIds, getObbDirs, getSupportedModes) and the next binary will
   * produce more. "There are none" is both true and harmless on this platform. */
  {
    const char *ret = strchr(id->sig, ')');
    if (ret && ret[1] == '[') {
      debugPrintf("[jni] UNMATCHED -> empty array: %s.%s%s\n",
                  id->cls[0] ? id->cls : "?", id->name, id->sig);
      /* [I / [F / [B ... primitives carry an element size; object arrays don't. */
      if (ret[2] == 'L' || ret[2] == '[')
        return j_NewObjectArray(NULL, 0, NULL, NULL);
      return make_pri_array_adopt(calloc(1, 1), 0,
                                  (ret[2] == 'J' || ret[2] == 'D') ? 8 :
                                  (ret[2] == 'S' || ret[2] == 'C') ? 2 :
                                  (ret[2] == 'Z' || ret[2] == 'B') ? 1 : 4);
    }
  }

  /* Nothing matched. Both fallbacks below are silent wrong answers, and this
   * is exactly the shape of bug that cost the most time on this port:
   * Locale.getDefault() fell through to `return NULL`, the managed side called
   * .getLanguage() on it, and LocalizationController's constructor died --
   * taking every localized UI string with it. Locale.getLanguage() fell through
   * to the "" branch and would have left the language blank even once the null
   * was fixed. Neither produced a single line of log.
   *
   * So name them. One boot now lists every Java call we answer with a guess,
   * which is the work list for the next one -- the same approach as the UNIMPL
   * slot stubs (PORTING §8a) and the ARGS DROPPED warning (§14e). Deduplicated
   * per (class, method); costs nothing after the first hit. */
  {
    /* Entries we have looked at and DECIDED to leave as a guess. Without this,
     * every boot re-presents the same settled questions and the genuinely new
     * ones get lost in the noise -- the list is only useful if it shrinks.
     * A line WITHOUT "REVIEWED" is new work; a line with it has a rationale in
     * PORTING §20 and should not be re-litigated without new evidence. */
    static const struct { const char *cls_frag; const char *name; const char *why; }
    reviewed[] = {
      { "StringBuilder", "toString",
        "launch args are genuinely empty (Bundle.containsKey(unity) -> 0)" },
      { "ClassLoader", "findLibrary",
        "dlopen is intercepted; the returned path is never used" },
      { "NotificationClient", "requestGcmToken",
        "no push token exists on this platform" },
      { "MediaRouter", "getSelectedRoute",
        "audio routing is fixed; audio works" },
      { "PlayAssetDeliveryUnityWrapper", "init",
        "PAD is absent and null is the signal Unity expects (playCoreApiMissing=1)" },
    };
    const char *why = NULL;
    for (unsigned i = 0; i < sizeof reviewed / sizeof reviewed[0]; i++)
      if (name_has(id->cls, reviewed[i].cls_frag) && !strcmp(id->name, reviewed[i].name)) {
        why = reviewed[i].why; break;
      }
    static struct { char cls[96]; char name[64]; } seen[64];
    static unsigned n;
    int dup = 0;
    for (unsigned i = 0; i < n; i++)
      if (!strcmp(seen[i].cls, id->cls) && !strcmp(seen[i].name, id->name)) { dup = 1; break; }
    if (!dup) {
      if (n < sizeof seen / sizeof seen[0]) {
        snprintf(seen[n].cls, sizeof seen[n].cls, "%s", id->cls);
        snprintf(seen[n].name, sizeof seen[n].name, "%s", id->name);
        n++;
      }
      const char *what = sig_returns(id->sig, "Ljava/lang/String;") ? "\"\"" : "null";
      if (why)
        debugPrintf("[jni] UNMATCHED -> %s: %s.%s%s [REVIEWED: %s]\n",
                    what, id->cls[0] ? id->cls : "?", id->name, id->sig, why);
      else if (sig_returns(id->sig, "Ljava/lang/String;"))
        debugPrintf("[jni] UNMATCHED -> \"\": %s.%s%s -- guessed empty string\n",
                    id->cls[0] ? id->cls : "?", id->name, id->sig);
      else
        debugPrintf("[jni] UNMATCHED -> null: %s.%s%s -- managed code calling a "
                    "method on this result will throw\n",
                    id->cls[0] ? id->cls : "?", id->name, id->sig);
    }
  }
  if (sig_returns(id->sig, "Ljava/lang/String;"))
    return jni_make_string(""); // UUID, asset-pack name, etc.
  (void)va;
  return NULL;
}

static juint act_int(const FakeID *id, va_list va) {
  if (name_has(id->cls, "Handler") && name_has(id->name, "post")) {   /* post/postDelayed(Runnable) */
    post_runnable(va_arg(va, void *)); return 1;
  }
  /* Bundle.containsKey(key): the launch-args probe -- true for the 'unity' extra so
   * Unity proceeds to Bundle.getString(unity) (see act_object) and applies args. */
  if (name_has(id->cls, "Bundle") && name_has(id->name, "containsKey")) {
    const char *k = first_string_arg(id->sig, va);
    /* PVZ_UNITY_LAUNCH_ARGS is empty now: the -job-worker-count 0 injection was a
     * crash-era experiment. Starving the job workers stops Unity building
     * culling/batching/UI geometry -> frames advance but nothing renders.
     * Report the extra as ABSENT so Unity uses its normal defaults. */
    int hit = 0; (void)k;
    debugPrintf("[jni] Bundle.containsKey(%s) -> %d\n", k ? k : "?", hit);
    return hit ? 1 : 0;
  }
  // java.lang.Integer.parseInt(String[,radix]) / Long.parseLong: FMOD's audio
  // path parses getProperty()'s "48000"/"64" results through these. The old
  // act_int fall-through returned 0 -> framesPerBuffer parsed to 0 -> FMOD's
  // OpenSL output init failed with "Error initializing output device" (60).
  if (name_has(id->name, "parseInt") || name_has(id->name, "parseLong")) {
    const char *s = first_string_arg(id->sig, va);
    juint v = (juint)(s ? strtol(s, NULL, 10) : 0);
    debugPrintf("[jni] %s(\"%s\") -> %u\n", id->name, s ? s : "", v);
    return v;
  }
  if (is_editbox_open(id->name)) return (juint)editbox_is_open();
  // some builds expose Show/Open as an int (success) call rather than void
  if (is_editbox_show(id->name)) { editbox_show(first_string_arg(id->sig, va), 32); return 1; }
  // Play Asset Delivery: with NO Play Core on Switch, the engine MUST take the
  // "missing" path, where it treats every asset pack as install-time/local and
  // reads assets synchronously from the APK/bundle. Returning false (the old
  // default) tells Unity Play Core IS present, so it uses the ASYNC AssetPackManager
  // path -- it calls getAssetPackState() with a callback that we never invoke and
  // then waits forever for the pack, so the resident scene never loads and
  // ResidentSystem.Awake never runs (the live boot stall). Return true.
  if (name_has(id->name, "playCoreApiMissing")) return 1;
  /* Android runtime permissions -- report everything as already granted.
   *
   * Derived from the real classes2.dex, not guessed. PermissionPlugin exposes
   * hasPermission(String)/canRequestPermissions() as SYNCHRONOUS booleans, and
   * only enters the asynchronous requestPermissions() ->
   * onRequestPermissionsResult -> SendMessage path when one of them says no.
   *
   * Returning false (the old act_int fall-through) therefore pushed the game
   * into a callback we have no way to deliver. Its caller is
   * `LoginGooglePlayGames : IAuthenticationState`, whose Handle(resultAction)
   * only advances the boot state machine once the permission result arrives --
   * so a false here stalls login permanently, and everything after it.
   *
   * True is also the honest answer. The manifest asks for INTERNET,
   * ACCESS_NETWORK_STATE and WAKE_LOCK (normal permissions, auto-granted on
   * Android) plus ACCESS_COARSE_LOCATION and ACCOUNT_MANAGER, none of which
   * mean anything on Switch -- there is no permission system to deny them, and
   * the capabilities behind them are stubbed regardless.
   *
   * shouldShowRequestPermissionRationale stays false: with everything granted
   * there is no rationale UI to show, and true would ask the game to display a
   * dialog for a permission it already has. */
  if (name_has(id->name, "hasPermission") ||
      name_has(id->name, "canRequestPermissions") ||
      name_has(id->name, "checkSelfPermission") ||
      name_has(id->name, "hasUserAuthorizedPermission")) {
    debugPrintf("[jni] %s.%s -> granted\n", id->cls[0] ? id->cls : "?", id->name);
    return 1;
  }
  if (name_has(id->name, "shouldShowRequestPermissionRationale")) return 0;

  /* Unity-as-a-Library: we are a normal player, not an embedded view. */
  if (name_has(id->name, "isUaaLUseCase")) return 0;
  /* No ARCore on Switch. Returning 1 here would have the engine wait on an AR
   * session that never starts. */
  if (name_has(id->name, "initializeGoogleAr")) return 0;
  // The other Google check whose default (0 == ConnectionResult.SUCCESS) wrongly
  // means "Play Services available": isGooglePlayServicesAvailable(). Return
  // SERVICE_MISSING (1) so the Play Games plugin cleanly disables itself instead
  // of trying to sign in against GMS that isn't there. (Not hit during boot --
  // Play Games activates on user action -- but correct for when it is.)
  if (name_has(id->name, "isGooglePlayServicesAvailable")) return 1; /* ConnectionResult.SERVICE_MISSING */
  (void)va;
  // every other "is something open / clicked / ok" probe -> false/0
  return 0;
}

static float act_float(const FakeID *id, va_list va) {
  (void)va;
  float x, y, z;
  android_get_orientation(&x, &y, &z);
  if (name_has(id->name, "OrientationX")) return x;
  if (name_has(id->name, "OrientationY")) return y;
  if (name_has(id->name, "OrientationZ")) return z;
  return 0.0f;
}

static void act_void(const FakeID *id, va_list va) {
  if (name_has(id->name, "runOnUiThread")) { post_runnable(va_arg(va, void *)); return; }
  if (name_has(id->name, "sendToTarget")) { post_message(); return; }
  if (name_has(id->name, "postFrameCallback")) {
    void *cb = va_arg(va, void *);
    mutexLock(&g_runq_lk);
    if (!g_runq_started) {
      g_runq_started = 1;
      if (R_SUCCEEDED(threadCreate(&g_runq_thr, run_drain_thread, NULL, NULL, 0x8000, 0x2C, -2)))
        threadStart(&g_runq_thr);
    }
    g_frame_cb = cb;
    condvarWakeOne(&g_runq_cv);
    mutexUnlock(&g_runq_lk);
    static int fclog = 0; if (fclog < 3) { fclog++; debugPrintf("[jni] postFrameCallback cb=%p (vsync pump on)\n", cb); }
    return;
  }
  if (name_has(id->name, "removeFrameCallback")) {
    mutexLock(&g_runq_lk); g_frame_cb = 0; mutexUnlock(&g_runq_lk); return;
  }
  if (is_editbox_show(id->name)) { editbox_show(first_string_arg(id->sig, va), 64); return; }
  if (is_editbox_close(id->name)) { editbox_close(); return; }
  kbd_sniff(id->cls, id->name);
  (void)va;
  if (!strcmp(id->name, "finish") || name_has(id->name, "appEnd") ||
      name_has(id->name, "exitApp")) {
    /* #391: name whoever asked the activity to finish. Until now the loop
     * simply left (no fault, no log) and this call was invisible in every
     * log; #390 ended exactly this way with nothing naming the reason. */
    if (!jni_quit_requested)
      debugPrintf("[jni] quit requested by %s.%s%s -- player shutdown follows\n",
                  id->cls[0] ? id->cls : "?", id->name, id->sig);
    jni_quit_requested = 1;
  }
  // openStore / sendBroadcast / IME open / Mobage / web view: no-op
}

// ---------------------------------------------------------------------------
// top-level dispatch by class + return kind
// ---------------------------------------------------------------------------

/* ZOOKEEPER DX port: delegate Unity/input classes to our modules */
#include "unity_jni.h"
#include "unity_input.h"

static int is_t2b(const char *cls)  { return name_has(cls, "Text2Bitmap"); }
static int is_mov(const char *cls)  { return name_has(cls, "MoviePlayer"); }

// Breadcrumb: the game's own Java side is reached only through JNI upcalls. The
// DEX shows which classes exist but not which the C# actually invokes, or in
// what order. Log each unique app-class upcall once, so the first run that
// reaches a plugin tells us precisely what to implement instead of guessing.
// Behaviour is unchanged: after logging the call still falls through to act_*.
//
// The filter list is THIS game's plugin surface (from its dex), not the
// reference port's -- an unmatched filter here silently produces an empty work
// list, which is the worst possible failure for a diagnostic. See PORTING.md
// section 8.
/* THE ROOM THREE's plugin surface -- the COMPLETE list, taken from the Java
 * class-name string literals in this build's global-metadata.dat (metadata v29,
 * 10,960 literals), not inferred. See java_classes_requested.txt.
 *
 * The game itself ships NO custom Java: com.FireproofStudios.TheRoom4 contains
 * only BuildConfig and the R resource classes. Everything below is third-party:
 *
 *   com.google.android.gms.games.*   Play Games sign-in (PlayGames, PlayGamesSdk)
 *   com.google.android.gms.tasks.*   the Task/listener async pattern that drives
 *                                    CloudSave -- see playgames_stub.c
 *   com.google.games.bridge.*        HelperFragment + the UI request wrappers
 *   com.google.android.gms.nearby.*  dead weight dragged in by the GPGS plugin;
 *                                    this game has no multiplayer and never
 *                                    reaches it
 *   com.google.android.play.core.*   Play Asset Delivery
 *
 * NOT present in this title, unlike the reference port it derives from: no
 * Firebase, no Prime31/IAB, no billing, no vendor framework (Armory), no
 * analytics SDKs. Those entries have been removed rather than left as dead
 * strings -- a swallow-list that names things the game cannot ask for only
 * makes the boot log harder to read. */
static const char *const APP_PKGS[] = {
  "GooglePlayGames", "google/games", "gms/games",  /* GPGS: Java side is
                             com.google.android.gms.games.*, C# side is
                             GooglePlayGames.* -- both need catching */
  "gms/tasks",            /* Task + OnComplete/OnSuccess/OnFailure listeners  */
  "gms/nearby",           /* unreachable here; caught so it logs, not crashes */
  "gms/common",           /* ApiException                                     */
  "play/core",            /* Play Asset Delivery                              */
};
static void log_app_upcall(const FakeID *id) {
  int hit = 0;
  for (unsigned i = 0; i < sizeof(APP_PKGS)/sizeof(APP_PKGS[0]); i++)
    if (name_has(id->cls, APP_PKGS[i])) { hit = 1; break; }
  if (!hit) return;
  static const char *seen[64]; static int seen_n = 0;
  for (int i = 0; i < seen_n; i++) if (seen[i] == id->name) return; // interned name ptr
  if (seen_n < 64) seen[seen_n++] = id->name;
  debugPrintf("[jni] app upcall: %s.%s%s\n", id->cls, id->name, id->sig);
  /* If Android would have answered this one with a UnitySendMessage callback,
   * record what we are failing to deliver. Logs only -- see unity_sendmessage.h
   * for why nothing is fabricated and sent. */
  nx_sendmsg_note_upcall(id->cls, id->name, id->sig);
}

/* Mint the FakeID that Unity's reflection bridge expects back from
 * ReflectionHelper.getMethodID/getFieldID/getConstructorID.
 * `cls_obj` is the java.lang.Class, `a0`/`a1` the name/signature strings (for
 * getConstructorID there is no name, only a signature). */
/* Build #133: render a FakeID the way java.lang.reflect.Member.toString()
 * does in a real VM. Test #132 showed the bridge peer reads the method's
 * identity via toString() -- the ONLY reflective read it performs -- and
 * our old answer was the bare name ("run"), which cannot match anything.
 * Real format: "public abstract boolean android.os.Handler$Callback.handleMessage(android.os.Message)".
 * Types are rebuilt from the JNI signature; modifiers are the interface
 * defaults (public abstract, or public static when the ID is static). */
static const char *fmt_java_type(const char **pp, char *out, size_t outsz) {
  const char *p = *pp;
  int dims = 0;
  while (*p == '[') { dims++; p++; }
  char base[128] = "";
  switch (*p) {
    case 'V': snprintf(base, sizeof base, "void");    p++; break;
    case 'Z': snprintf(base, sizeof base, "boolean"); p++; break;
    case 'B': snprintf(base, sizeof base, "byte");    p++; break;
    case 'C': snprintf(base, sizeof base, "char");    p++; break;
    case 'S': snprintf(base, sizeof base, "short");   p++; break;
    case 'I': snprintf(base, sizeof base, "int");     p++; break;
    case 'J': snprintf(base, sizeof base, "long");    p++; break;
    case 'F': snprintf(base, sizeof base, "float");   p++; break;
    case 'D': snprintf(base, sizeof base, "double");  p++; break;
    case 'L': {
      const char *semi = strchr(p, ';');
      if (semi) {
        size_t n = (size_t)(semi - (p + 1));
        if (n >= sizeof base) n = sizeof base - 1;
        memcpy(base, p + 1, n); base[n] = 0;
        for (size_t i = 0; base[i]; i++) if (base[i] == '/') base[i] = '.';
        p = semi + 1;
      } else p++;
      break;
    }
    default: snprintf(base, sizeof base, "?"); if (*p) p++; break;
  }
  *pp = p;
  snprintf(out, outsz, "%s", base);
  size_t used = strlen(out);
  for (int d = 0; d < dims && used + 2 < outsz; d++) { strcat(out, "[]"); used += 2; }
  return out;
}

static void fmt_id_tostring(const FakeID *r, char *buf, size_t bufsz) {
  char cls[128];
  snprintf(cls, sizeof cls, "%s", r->cls[0] ? r->cls : "java/lang/Object");
  for (size_t i = 0; cls[i]; i++) if (cls[i] == '/') cls[i] = '.';
  const char *mods = r->is_static ? "public static" : "public abstract";
  if (r->sig[0] != '(') {           /* field ID: sig is the bare type */
    char t[160]; const char *p = r->sig;
    fmt_java_type(&p, t, sizeof t);
    snprintf(buf, bufsz, "%s %s %s.%s", mods, t, cls, r->name);
    return;
  }
  const char *p = r->sig + 1;       /* method or constructor */
  char params[256] = ""; int first = 1;
  while (*p && *p != ')') {
    char t[160]; fmt_java_type(&p, t, sizeof t);
    if (!first) strncat(params, ", ", sizeof params - strlen(params) - 1);
    strncat(params, t, sizeof params - strlen(params) - 1);
    first = 0;
  }
  if (*p == ')') p++;
  if (!strcmp(r->name, "<init>")) {
    snprintf(buf, bufsz, "public %s(%s)", cls, params);
    return;
  }
  char ret[160]; fmt_java_type(&p, ret, sizeof ret);
  snprintf(buf, bufsz, "%s %s %s.%s(%s)", mods, ret, cls, r->name, params);
}

static void *reflect_make_id(const FakeID *id, void *cls_obj, void *a0, void *a1, int is_static) {
  const char *cname = fake_class_name(cls_obj);
  const char *mname, *msig;
  if (name_has(id->name, "getConstructorID")) { mname = "<init>"; msig = jni_string_utf(a0); }
  else                                        { mname = jni_string_utf(a0); msig = jni_string_utf(a1); }
  FakeID *made = get_id(cname ? cname : "", mname ? mname : "", msig ? msig : "()V", is_static);
  debugPrintf("[jni] ReflectionHelper.%s(%s.%s %s) -> id %p\n", id->name,
              cname ? cname : "?", mname ? mname : "?", msig ? msig : "?", (void *)made);
  return made;
}

static int reflect_wants_id(const FakeID *id) {
  return OS_JNI_REFLECTION && name_has(id->cls, "ReflectionHelper") &&
         (name_has(id->name, "getMethodID") || name_has(id->name, "getConstructorID") ||
          name_has(id->name, "getFieldID"));
}

/* Builder-pattern fallback (android32 pattern, proven on their Unity port):
 * an unhandled instance method declared to return the receiver's own class
 * answers the receiver itself, so fluent/chained setters keep working. The
 * terminal build()/create() are excepted: they fall through to act_object's
 * generic object fallback. The return-type check is what keeps this honest:
 * StringBuilder.toString() (-> String, a DECIDED "" fallback per the reviewed
 * list) does NOT match, while StringBuilder.append() (-> StringBuilder) does.
 * Without this, every chained setter returns null and the chain dies at the
 * second call. */
static int builder_fallback_hit(void *recv, const FakeID *id) {
  if (id->is_static || !recv) return 0;
  uint32_t t = *(uint32_t *)recv;
  /* pooled objects carry TAG_CLASS (see jni_make_object); accept both */
  if (t != TAG_OBJECT && t != TAG_CLASS) return 0;
  if (!strcmp(id->name, "build") || !strcmp(id->name, "create")) return 0;
  const char *ret = strchr(id->sig, ')');
  if (!ret || ret[1] != 'L') return 0;   /* object return only; void/int use other dispatchers */
  /* declared return type, without the trailing ';' */
  const char *rcls = ret + 1;
  size_t rlen = strlen(rcls);
  if (rlen < 2 || rcls[rlen - 1] != ';') return 0;
  /* match against the class the id was minted against ... */
  size_t cl = strlen(id->cls);
  if (cl == rlen - 1 && !strncmp(rcls, id->cls, cl)) return 1;
  /* ... or the receiver's actual class (subclass receivers) */
  const char *rcn = fake_class_name(recv);
  if (rcn && rcn[0]) {
    size_t rl = strlen(rcn);
    if (rl == rlen - 1 && !strncmp(rcls, rcn, rl)) return 1;
  }
  return 0;
}

/* [cfg148] Effective class of a receiver, for the fixed-id route in the
 * dispatchers below. Method ids in this engine's calls arrive minted
 * against 'UnityPlayer' regardless of the real class, so unity_jni.c's
 * class-keyed branches cannot match from id->cls alone. Derive the class
 * from the receiver instead: the AssetManager singleton, a FakeObject /
 * FakeClass whose label unity_owns_class() accepts (e.g. the label-only
 * 'AssetManager' getAssets returns), or a UJ handle's real class. NULL
 * when the receiver says nothing — the activity object itself (label
 * 'UnityPlayer', which unity_owns_class() does NOT accept) is deliberately
 * left out, so its calls keep their current generic handling. */
static const char *recv_class(void *recv){
  if (!recv) return NULL;
  if (recv == g_asset_mgr) return "AssetManager";
  if (*(uint32_t *)recv == TAG_OBJECT || *(uint32_t *)recv == TAG_CLASS){
    const char *l = ((FakeObject *)recv)->label;
    if (l && unity_owns_class(l)) return l;
  }
  return unity_handle_class(recv);
}

/* ==========================================================================
 * [inp336] android/view/InputDevice -- the read side Unity's event pipeline
 * and Rewired both walk before they trust an injected event.
 *
 * Test #335 proved the bytes arrive: [in.i] shows the engine reading
 * getSource/getAction/getKeyCode on our KeyEvents and getSource=4098
 * (AINPUT_SOURCE_TOUCHSCREEN) on our MotionEvents. But immediately after each
 * of those reads the log has
 *     JNI id: UnityPlayer.getDevice ()Landroid/view/InputDevice;   (the class
 *     label is a placeholder: our GetObjectClass answers one shared fake
 *     class, so the name is really InputDevice.getDevice)
 *     [jni] UNMATCHED -> null: ... -- managed code calling a method on this
 *     result will throw
 * and the frame keeps rendering with no reaction to the input. Every event
 * carries a device id (0 for touch, 1 for the pad in [inp144] injections) and
 * a null device is exactly the "event without a device" case: nothing can be
 * attributed, so no action fires. Rewired's Android helper also steps through
 * InputDevice.getDevice(...), which is the NullReferenceException it reports
 * at init ("Exception setting up native Android input helper").
 *
 * Answer it the way Android would: a small pool of devices, ids 0 and 1,
 * with the AINPUT_SOURCE_* masks our injected events already carry. The
 * getters are routed by name because the receiver is our own tagged struct.
 * ========================================================================== */
#define TAG_INDEV 0x494E4431u   /* 'IND1' */
typedef struct { uint32_t tag; int id; int sources; } FakeInputDevice;
static FakeInputDevice g_idev[4];

/* Build #338: the whole InputDevice bridge above is OPT-IN.
 *
 * Test #337 proved the #336 crash was NOT the JavaVM hand-off: with the VM
 * registration disabled and the default boot path of working #335 restored,
 * the game still crashed at the identical site, before the title screen:
 *     [xd] desc=0x100 pc=0x0 far=0 esr=82000005
 *     [xd] lr=libunity.so+0xf3fb80   (blr of a null slot in a callback queue)
 *     x8=0, x9 -> a 0x90-byte queue node whose +8 handler is zero
 *     [boot] #337 il2cpp JavaVM DISABLED   <- VM not involved
 *     no [aud143] / no audout sink        <- audio not involved either
 * So the only #336 change that runs before that point is THIS bridge, and the
 * only behavioural difference it makes upstream is that Unity now enumerates
 * two input devices instead of zero:
 *     getInputDeviceIds ()[I  -> [0,1]   (was "UNMATCHED -> empty array")
 *     getDevice(0)/getDevice(1) -> live objects (was null)
 *     getSources/getName/getDescriptor/getMotionRanges -> answered
 *     List.iterator() / Iterator.hasNext() -> empty walk
 * Unity's native AndroidInput init therefore runs for the first time, and the
 * null-handler queue node appears later on another thread. Until the exact
 * hand-off in that init is pinned down with a log, the bridge stays behind a
 * flag so one NRO can answer both questions in one boot:
 * #338 gated that bridge on sdmc:/switch/aota/inp_on and the A/B was decisive:
 *     no file (bridge OFF) -> crash at frame 0: libunity+0xf88a14, ldr x10,[x9]
 *                             with x9=0, stack libunity+0xf3fb80.. -- the same
 *                             null-handler queue family, on the first frame
 *     inp_on (bridge ON)   -> 205 rendered frames, FMOD up, [aud143] writes
 *                             flowing at 24 kHz into a 48 kHz sink; the only
 *                             fault was ENOMEM during the asset load
 * So the bridge is not what breaks the boot -- removing it is. It is the
 * default now; create sdmc:/switch/aota/inp_off to get the #335 path back. */
static int nx_inp_bridge_on(void) {
  static int cached = -1;
  if (cached < 0) {
    struct stat st;
    int off = (stat("sdmc:/switch/aota/inp_off", &st) == 0 || stat("inp_off", &st) == 0);
    cached = off ? 0 : 1;
    debugPrintf("[boot] #339 InputDevice bridge %s\n",
                cached ? "ENABLED (default; no inp_off)"
                       : "DISABLED (inp_off present) -- #335 input behaviour");
  }
  return cached;
}

static int indev_is(const void *p) {
  if (!p || ((uintptr_t)p & 3) || (uintptr_t)p < 0x1000) return 0;
  const FakeInputDevice *d = p;
  return d->tag == TAG_INDEV;
}

/* Tag probe for receivers that may be one of our own array handles, with the
 * alignment/plausibility guard the #337 inline dereference lacked. */
static int indev_is_container(const void *p) {
  if (!p || ((uintptr_t)p & 3) || (uintptr_t)p < 0x1000) return 0;
  const uint32_t t = *(const uint32_t *)p;
  return t == TAG_OBJARR || t == TAG_PRIARR;
}

static void *indev_for(int id) {
  int i = (id >= 0 && id < 4) ? id : 0;
  FakeInputDevice *d = &g_idev[i];
  if (d->tag != TAG_INDEV) {
    d->tag = TAG_INDEV;
    d->id  = i;
    /* 0: the panel plus the pad's key events, 1: the gamepad proper. Mirrors
     * the sources [inp144] stamps on the events it injects.
     * [353] Device 0 is a PHONE panel: keyboard + touchscreen, and deliberately
     * NO SOURCE_MOUSE. #348 added the mouse bit so UnityEngine.Input would
     * report mousePresent=true, but that makes the Rewired UI module take its
     * mouse branch on a device it also sees as touch-capable; a real Android
     * handset has no mouse device at all. Without it Unity reports
     * mousePresent=false and turns the touches into the mouse state (default
     * simulateMouseWithTouches), which is the path the shipped build uses. */
    d->sources = (i == 0) ? (0x00000101 | 0x00001002)                /* kbd|touch */
                          : (0x00000401 | 0x00000201 | 0x01000010); /* pad|dpad|joystick */
  }
  return d;
}

/* [inp343] android/view/InputDevice$MotionRange + the List iterator that walks
 * it. #342 answered getMotionRanges() with an EMPTY array and #337 made
 * List.iterator() on that array a working empty walk -- so Unity's native
 * AndroidInput built the two devices with ZERO axes:
 *     [inp336] InputDevice.getDevice(1) -> ... sources=0x1000611   (gamepad)
 *     [inp337] iterator() on our container -> ... (empty)
 * With no MotionRange, UnityEngine.Input has no joystick axes at all: the
 * analog sticks of [inp144]'s joystick MotionEvent (getAxisValue) are dropped
 * before any Rewired action can read them, while the pad's key events keep
 * working -- exactly "buttons arrive, nothing moves".
 *
 * Android reports one MotionRange per axis id; give the gamepad the set a real
 * pad has (Android MotionEvent.AXIS_*): X/Y/Z/RX/RY, HAT_X/HAT_Y and the
 * triggers/gas/brake. Device 0 (panel/keyboard) keeps an empty list, as before. */
#define TAG_MRANGE 0x4D524131u   /* 'MRA1' */
#define TAG_ITER   0x49545231u   /* 'ITR1' */

typedef struct {
  uint32_t tag; int axis; int source;
  float min, max, flat, fuzz, res;
} FakeMotionRange;

typedef struct { uint32_t tag; void *arr; int idx; } FakeIter;
static FakeIter g_idev_iter;

static const struct { int axis; float min, max; } k_idev_axes[] = {
  {  0, -1.0f, 1.0f },   /* AXIS_X        */
  {  1, -1.0f, 1.0f },   /* AXIS_Y        */
  { 11, -1.0f, 1.0f },   /* AXIS_Z        */
  { 12, -1.0f, 1.0f },   /* AXIS_RX       */
  { 13, -1.0f, 1.0f },   /* AXIS_RY       */
  { 15, -1.0f, 1.0f },   /* AXIS_HAT_X    */
  { 16, -1.0f, 1.0f },   /* AXIS_HAT_Y    */
  { 17,  0.0f, 1.0f },   /* AXIS_LTRIGGER */
  { 18,  0.0f, 1.0f },   /* AXIS_RTRIGGER */
  { 22,  0.0f, 1.0f },   /* AXIS_GAS      */
  { 23,  0.0f, 1.0f },   /* AXIS_BRAKE    */
};
static FakeMotionRange g_idev_ranges[sizeof k_idev_axes / sizeof k_idev_axes[0]];

static int indev_tag_is(const void *p, uint32_t tag) {
  return p && !((uintptr_t)p & 3) && (uintptr_t)p >= 0x1000 &&
         *(const uint32_t *)p == tag;
}

static void indev_fill_range(int i, FakeInputDevice *d) {
  FakeMotionRange *r = &g_idev_ranges[i];
  r->tag    = TAG_MRANGE;
  r->axis   = k_idev_axes[i].axis;
  r->min    = k_idev_axes[i].min;
  r->max    = k_idev_axes[i].max;
  r->flat   = 0.05f;
  r->fuzz   = 0.0f;
  r->res    = 0.0f;
  r->source = d->sources;
}

/* [inp362] getMotionRange(int): the singular lookup. #361 never answered it
 * (only getMotionRanges had a branch), so a caller asking per axis -- Rewired's
 * Android helper does this for every element it builds -- got null and dropped
 * that element. Same axes, same values as the list. */
static void *indev_motion_range(FakeInputDevice *d, int axis) {
  const int n = (int)(sizeof k_idev_axes / sizeof k_idev_axes[0]);
  if (!d || d->id == 0) return NULL;           /* the panel has no axes */
  for (int i = 0; i < n; i++) {
    if (k_idev_axes[i].axis != axis) continue;
    if (g_idev_ranges[i].tag != TAG_MRANGE) indev_fill_range(i, d);
    return &g_idev_ranges[i];
  }
  return NULL;
}

/* Build the list our own getters can walk: a TAG_OBJARR of FakeMotionRange. */
static void *indev_motion_ranges(FakeInputDevice *d) {
  const int n = (int)(sizeof k_idev_axes / sizeof k_idev_axes[0]);
  const int count = (d->id == 0) ? 0 : n;      /* the panel has no axes */
  FakeObjArray *a = calloc(1, sizeof *a);
  if (!a) return NULL;
  a->tag   = TAG_OBJARR;
  a->len   = count;
  a->items = calloc(count ? count : 1, sizeof(void *));
  if (!a->items) { free(a); return NULL; }
  for (int i = 0; i < count; i++) {
    indev_fill_range(i, d);
    a->items[i] = &g_idev_ranges[i];
  }
  debugPrintf("[inp343] InputDevice(%d).getMotionRanges -> %d ranges "
              "(was empty in #342)\n", d->id, count);
  return reg_local(a);
}

static juint indev_extra_int(void *recv, const FakeID *id) {
  const char *n = id->name;
  if (indev_tag_is(recv, TAG_ITER)) {
    FakeIter *it = recv;
    FakeObjArray *a = it->arr;
    if (!strcmp(n, "hasNext"))
      return (a && a->tag == TAG_OBJARR && it->idx < a->len) ? 1u : 0u;
    return 0;
  }
  if (indev_tag_is(recv, TAG_OBJARR) && !strcmp(n, "size"))
    return (juint)((FakeObjArray *)recv)->len;
  if (indev_tag_is(recv, TAG_MRANGE)) {
    const FakeMotionRange *r = recv;
    if (!strcmp(n, "getAxis"))   return (juint)r->axis;
    if (!strcmp(n, "getSource")) return (juint)r->source;
  }
  return 0;
}

static void *indev_extra_object(void *recv, const FakeID *id, va_list va) {
  const char *n = id->name;
  if (indev_tag_is(recv, TAG_ITER) && !strcmp(n, "next")) {
    FakeIter *it = recv;
    FakeObjArray *a = it->arr;
    if (a && a->tag == TAG_OBJARR && it->idx >= 0 && it->idx < a->len)
      return a->items[it->idx++];
    return NULL;
  }
  if (indev_tag_is(recv, TAG_OBJARR) && !strcmp(n, "get")) {
    int i = va_arg(va, int);
    FakeObjArray *a = recv;
    return (i >= 0 && i < a->len) ? a->items[i] : NULL;
  }
  return NULL;
}

static float indev_extra_float(void *recv, const FakeID *id) {
  if (!indev_tag_is(recv, TAG_MRANGE)) return 0.0f;
  const FakeMotionRange *r = recv;
  const char *n = id->name;
  if (!strcmp(n, "getMin"))        return r->min;
  if (!strcmp(n, "getMax"))        return r->max;
  if (!strcmp(n, "getFlat"))       return r->flat;
  if (!strcmp(n, "getFuzz"))       return r->fuzz;
  if (!strcmp(n, "getResolution")) return r->res;
  return 0.0f;
}

static juint indev_int(void *recv, const FakeID *id, va_list va) {
  FakeInputDevice *d = recv;
  const char *n = id->name;
  if (!strcmp(n, "getId") || !strcmp(n, "getDeviceId")) return d->id;
  if (!strcmp(n, "getSources") || !strcmp(n, "getSource")) return d->sources;
  if (!strcmp(n, "getControllerNumber")) return d->id;
  if (!strcmp(n, "getKeyboardType")) return 1;      /* alphabetic */
  if (!strcmp(n, "isVirtual")) return 0;
  if (!strcmp(n, "isExternal")) return (d->id != 0);
  if (!strcmp(n, "getVendorId")) return 0x057E;     /* Nintendo */
  if (!strcmp(n, "getProductId")) return d->id ? 0x2009 : 0x2006;
  if (!strcmp(n, "hasKeys")) return 1;
  if (!strcmp(n, "supportsSource")) {
    int s = va_arg(va, int);
    return (d->sources & s) != 0;
  }
  return 0;
}

static void *indev_object(void *recv, const FakeID *id, va_list va) {
  (void)va;
  FakeInputDevice *d = recv;
  const char *n = id->name;
  if (!strcmp(n, "getName"))
    return jni_make_string(d->id ? "Nintendo Switch Pro Controller"
                                 : "Nintendo Switch touchscreen");
  if (!strcmp(n, "getDescriptor"))
    return jni_make_string(d->id ? "switch-pro" : "switch-touch");
  if (!strcmp(n, "getMotionRanges"))
    return indev_motion_ranges(d);   /* [inp343] real axes, was empty */
  if (!strcmp(n, "getMotionRange")) /* [inp362] single-axis lookup */
    return indev_motion_range(d, va_arg(va, int));
  if (!strcmp(n, "getKeyCharacterMap"))
    return jni_make_object("android/view/KeyCharacterMap");
  return NULL;
}

/* [inp344] Context.getSystemService(String), shared by both argument paths:
 * "varargs" = libunity's native wrapper (UnityPlayer.getSystemService), which
 * really does pass the jstring; "jvalue" = managed AndroidJavaObject.Call,
 * whose String we now read out of the jvalue[] instead of stale stack. */
static void *context_system_service(void *arg, const char *via) {
  const char *svc = jni_utf_of(arg);
  if (svc && strstr(svc, "input")) {
    void *mgr = jni_make_object("android/hardware/input/InputManager");
    debugPrintf("[inp343] getSystemService(\"%s\") -> %p InputManager (%s)\n",
                svc, mgr, via);
    return mgr;
  }
  if (!svc && !strcmp(via, "jvalue")) {
    /* Unreadable name on the managed path. The only managed caller of
     * Context.getSystemService in this title is Rewired's Android input helper
     * (log #343: Build.VERSION.SDK_INT, currentActivity, getApplicationContext,
     * then this call), and a null InputManager is what made it give up before.
     * Answer the input manager, but say so loudly. */
    void *mgr = jni_make_object("android/hardware/input/InputManager");
    debugPrintf("[inp344] getSystemService(arg=%p, unreadable via jvalue) -> %p "
                "InputManager\n", arg, mgr);
    return mgr;
  }
  debugPrintf("[inp343] getSystemService(\"%s\") -> null (not the input "
              "service; #342 returned an InputManager here too) (%s)\n",
              svc ? svc : "?", via);
  return NULL;
}

static void *dispatch_object(void *recv, const FakeID *id, va_list va) {
  if (nx_inp_bridge_on() && indev_is(recv)) return indev_object(recv, id, va);
  /* [inp342] Rewired's Android input helper died with a NullReferenceException
   * right after this call (log #341, frame ~190):
   *     [jni] UNMATCHED -> null: java/lang/Object.getApplicationContext()...
   *     IL2CPP: Rewired: Exception setting up native Android input helper.
   *     System.NullReferenceException ... Using Unity input: False
   * The helper asks currentActivity for the application context and then calls
   * InputManager methods on it. A null context turns into the NRE that aborts
   * the whole native-input setup, which is why every injected key/touch reached
   * Unity ([in.i] getKeyCode/getSource) but no Rewired action ever fired.
   * Answer a live Context, and hand back a live InputManager for
   * getSystemService("input") so the rest of the setup can run. */
  if (!strcmp(id->name, "getApplicationContext") &&
      !strncmp(id->sig, "()Ljava/lang/Object;", 19)) {
    void *ctx = jni_make_object("android/content/Context");
    debugPrintf("[inp342] getApplicationContext -> %p (was UNMATCHED null)\n", ctx);
    return ctx;
  }
  if (!strcmp(id->name, "getSystemService") &&
      !strncmp(id->sig, "(Ljava/lang/String;)Ljava/lang/Object;", 37)) {
    /* [inp343] only the INPUT service. #342 answered every name with an
     * InputManager, and the log shows it being handed out for AUDIO_SERVICE
     * too ("JNI id: UnityPlayer.AUDIO_SERVICE" then "[inp342] ... InputManager"),
     * i.e. Unity's AudioManager stub became an InputManager. Answer the input
     * service and let every other name fall through to the normal NULL. */
    return context_system_service(va_arg(va, void *), "varargs");
  }
  /* UnityPlayer.getInputDevice(I) is a different lookup from
   * InputDevice.getDevice(I): Rewired asks UnityPlayer directly for the device
   * that produced an event, and that call was "UNMATCHED -> null" in #341 even
   * though the #339 bridge answered InputDevice.getDevice. Same pool, same
   * sources the injected events carry. */
  if (!strcmp(id->name, "getInputDevice") &&
      !strncmp(id->sig, "(I)Landroid/view/InputDevice;", 28)) {
    int dev_id = va_arg(va, int);
    void *dev = indev_for(dev_id);
    debugPrintf("[inp342] UnityPlayer.getInputDevice(%d) -> %p sources=0x%x\n",
                dev_id, dev, ((FakeInputDevice *)dev)->sources);
    return dev;
  }
  /* [inp362] android.view.InputEvent.getDevice() -- the InputDevice that
   * produced THIS event. libunity resolves the no-arg form on
   * android/view/InputEvent (disasm 0x12946e8: class android/view/InputEvent,
   * name 'getDevice', sig '()Landroid/view/InputDevice;') and asks it once per
   * injected event, BEFORE getDeviceId(). The receiver is our UEvent handle, so
   * the answer is taken from the event itself. Until #361 this branch answered
   * a hard-coded device 0: 653 calls, every one sources=0x1103
   * (keyboard|touchscreen), while the events carried device 1 and
   * SOURCE_GAMEPAD. That is why a pad key reached Unity's getters but was never
   * classified as a joystick button, and why the SOURCE_JOYSTICK motion events
   * only had getPointerCount/getHistorySize read and never getAxisValue. */
  if (nx_inp_bridge_on() && !strcmp(id->name, "getDevice") &&
      !strncmp(id->sig, "()Landroid/view/InputDevice;", 27)) {
    const int dev_id = input_owns_recv(recv) ? input_event_device(recv) : 0;
    void *dev = indev_for(dev_id);
    static unsigned n_log;
    if (n_log++ < 24)
      debugPrintf("[inp362] InputEvent.getDevice() -> %p sources=0x%x "
                  "(event device=%d)\n",
                  dev, ((FakeInputDevice *)dev)->sources, dev_id);
    return dev;
  }
  /* [inp362] InputDevice.getDevice(I), both shapes: the native lookup uses
   * '(I)Landroid/view/InputDevice;', Rewired's managed Android helper reaches
   * the same static through AndroidJavaObject with '(I)Ljava/lang/Object;'.
   * #361 showed the managed call as
   *     [jni] UNMATCHED -> null: android/view/InputDevice.getDevice(I)Ljava/lang/Object;
   * immediately after getDeviceIds answered [0,1], so the helper had a device
   * list and then a null for every entry. */
  if (nx_inp_bridge_on() && !strcmp(id->name, "getDevice") &&
      !strncmp(id->sig, "(I)", 3)) {
    int dev_id = va_arg(va, int);
    void *dev = indev_for(dev_id);
    static unsigned n_log;
    if (n_log++ < 24)
      debugPrintf("[inp362] InputDevice.getDevice(%d) -> %p sources=0x%x\n",
                  dev_id, dev, ((FakeInputDevice *)dev)->sources);
    return dev;
  }
  /* [inp343] MATCH BY NAME ONLY. #342 required the signature "()[I", but the
   * caller that matters -- Rewired's Android input helper, which reaches the
   * class through AndroidJavaClass reflection -- logs the same call as
   *     [jni] UNMATCHED -> null: android/view/InputDevice.getDeviceIds()Ljava/lang/Object;
   * so the guard never matched and Rewired got null instead of the device
   * list. Nothing else in this title asks for a getDeviceIds, so answering by
   * name is safe: this is Unity's own arity-0 enumeration. */
  if (nx_inp_bridge_on() &&
      (!strcmp(id->name, "getDeviceIds") || !strcmp(id->name, "getInputDeviceIds"))) {
    static unsigned n_log;
    int *v = (int *)calloc(2, sizeof(int));
    if (!v) return NULL;
    v[0] = 0; v[1] = 1;
    if (n_log++ < 8)
      debugPrintf("[inp343] %s%s (by name) -> [0,1]%s\n",
                  id->cls[0] ? id->cls : "?", id->name,
                  n_log == 1 ? "  (signature-agnostic; #342 only matched ()[I)" : "");
    return make_pri_array_adopt(v, 2, 4);
  }
  /* #337: close the one NULL this bridge provably handed the engine.
   * indev_object answers getMotionRanges() with an EMPTY array; Unity's native
   * input code then calls List.iterator() on it and #[336] logged
   *     [jni] UNMATCHED -> null: UnityPlayer.iterator()Ljava/util/Iterator;
   * -- a null container in code that walks it ([inp336] getSources/getDevice
   * run right before it). Answer every iterator() on one of OUR containers
   * with a live, empty iterator instead: hasNext() on it falls through to the
   * generic 0, so the walk ends immediately, exactly as the empty array says. */
  if (nx_inp_bridge_on() && !strcmp(id->name, "iterator") &&
      !strncmp(id->sig, "()Ljava/util/Iterator;", 22) && recv && indev_is_container(recv)) {
    /* [inp343] a live iterator over our list (was a fixed empty walk). */
    g_idev_iter.tag = TAG_ITER;
    g_idev_iter.arr = recv;
    g_idev_iter.idx = 0;
    debugPrintf("[inp343] iterator() on our container (%d entries)\n",
                ((FakeObjArray *)recv)->len);
    return &g_idev_iter;
  }
  if (indev_tag_is(recv, TAG_ITER) && !strcmp(id->name, "next"))
    return indev_extra_object(recv, id, va);
  if (indev_tag_is(recv, TAG_OBJARR) && !strcmp(id->name, "get"))
    return indev_extra_object(recv, id, va);
  log_app_upcall(id);
  { void *dlg; if (dlg325_object(recv, id, va, &dlg)) return dlg; }   /* #325 */

  /* Build #98: trace all JNI method calls (deduplicated). Unity stalls after
   * basic GL init (build #97: 0 eglSwapBuffers, main "running" but no frame
   * progress). The futex mechanics are proven working; the blocker is logical.
   * This trace shows what Unity is actually calling, so we can see where it
   * stops. Deduplicated per (class, method) to avoid spam. */
  {
    static struct { char cls[96]; char name[64]; } seen[128];
    static unsigned n = 0;
    int dup = 0;
    for (unsigned i = 0; i < n; i++)
      if (!strcmp(seen[i].cls, id->cls) && !strcmp(seen[i].name, id->name)) { dup = 1; break; }
    if (!dup && n < 128) {
      strncpy(seen[n].cls, id->cls, 95); seen[n].cls[95] = 0;
      strncpy(seen[n].name, id->name, 63); seen[n].name[63] = 0;
      n++;
      debugPrintf("[jni] TRACE: %s.%s%s\n", id->cls, id->name, id->sig);
    }
  }

  /* [apk149] Unconditional APK-path answer (test #148): the engine builds
   * every Addressables bundle URL as 'jar:file://<dataPath>!/assets/...'.
   * In test #148 the getPackageCodePath call (log line 479) never reached
   * the [apk138] handler in act_object — no '[data]' line printed — so
   * dataPath stayed empty and EVERY bundle failed 'Unable to open archive
   * file', leaving a live render loop with nothing to display (3-minute
   * black screen). The routing reason is unproven (every traced path leads
   * to act_object, yet the handler didn't fire), so answer here, ahead of
   * every routing quirk, with the real base.apk path. This line also serves
   * as the diagnostic: if it prints, the call reaches dispatch_object and
   * the value is the apk path; if it never prints, the call takes a path
   * outside dispatch_object entirely. getPackageResourcePath gets the same
   * answer (on Android both are the APK). This dominates the Context
   * branch in unity_jni.c (which answers the game-root directory) and the
   * [apk138] handler below (now unreachable for these names, kept as a
   * fallback). */
  /* [b312] SharedPreferences: see unity_make_prefs(). Answered here, ahead of
   * every routing quirk, for the same reason as the APK path below -- this
   * engine mints the id against the bare 'UnityPlayer' label, which no class
   * gate accepts, so the call used to fall through to act_object and return
   * NULL. Unity's PlayerPrefs then called edit()/getAll() on nothing. */
  if (!strcmp(id->name, "getSharedPreferences")) return unity_make_prefs();

  if (!strcmp(id->name, "getPackageCodePath") || !strcmp(id->name, "getPackageResourcePath")) {
    static char apk[800];
    snprintf(apk, sizeof apk, "%s/base.apk", managed_path(data_dir()));
    debugPrintf("[apk149] %s -> %s (unconditional)\n", id->name, apk);
    return jni_make_string(apk);
  }

  /* ---- reflection objects arriving as receivers -------------------------
   * ReflectionHelper.getMethodID/getFieldID hand back a FakeID so that
   * AndroidJNI.FromReflectedMethod can round-trip it into a jmethodID. Unity
   * ALSO treats that same value as a live java.lang.reflect.Field/Method and
   * calls methods on it. A FakeID is {tag, cls[96], name[64], sig[160]}; the
   * generic paths below assume FakeString {tag, char *utf} and read offset 8 as
   * a pointer -- which lands inside the cls string. That is the observed crash:
   * far=0x6374696f00000000, ASCII "ctio" from a class name, dereferenced.
   *
   * So handle a TAG_ID receiver here and never fall through with one. */
  if (recv && *(uint32_t *)recv == TAG_ID) {
    const FakeID *r = (const FakeID *)recv;
    /* Build #132: getDeclaringClass must return the CANONICAL interned
     * Class object. #131 and earlier minted a fresh object per call, so a
     * consumer comparing the result by pointer against the Class it got
     * from FindClass (or the one passed alongside the method) saw a
     * mismatch -- the leading suspect for the bridge peer rejecting every
     * proxy invoke in test #131. The reads are logged now too: in #131 the
     * handled branches below were silent, so a peer interrogating the
     * methodID this way was invisible. */
    if (name_has(id->name, "getDeclaringClass")) {
      void *dc = intern_class(r->cls[0] ? r->cls : "java/lang/Object");
      debugPrintf("[jni132] reflect getDeclaringClass %s.%s -> %p (interned)\n",
                  r->cls, r->name, dc);
      return dc;
    }
    if (name_has(id->name, "getName")) {
      debugPrintf("[jni132] reflect getName %s.%s\n", r->cls, r->name);
      return jni_make_string(r->name);
    }
    if (name_has(id->name, "getSignature") || name_has(id->name, "toGenericString")) {
      debugPrintf("[jni132] reflect %s %s.%s -> %s\n", id->name, r->cls, r->name, r->sig);
      return jni_make_string(r->sig);
    }
    if (name_has(id->name, "toString")) {
      /* Build #133: real Java format, not the bare name -- see
       * fmt_id_tostring above. Log the exact string the peer receives. */
      char tsbuf[640];
      fmt_id_tostring(r, tsbuf, sizeof tsbuf);
      debugPrintf("[jni133] reflect toString %s.%s -> '%s'\n", r->cls, r->name, tsbuf);
      return jni_make_string(tsbuf);
    }
    debugPrintf("[jni] reflect obj %s.%s on %s.%s -> null (unhandled)\n",
                id->cls, id->name, r->cls, r->name);
    return NULL;
  }

  /* ---- Unity's reflection bridge ---------------------------------------
   * Every AndroidJavaObject.Call()/Get() in managed code resolves through
   * com.unity3d.player.ReflectionHelper: getMethodID(Class,name,sig,static)
   * hands back a java.lang.reflect.Method, which AndroidJNI.FromReflectedMethod
   * then converts to a jmethodID. Our j_FromReflectedMethod already passes a
   * TAG_ID straight through, so the right move is to mint the FakeID here and
   * return it as the "Method" object -- the round trip then lands on a real id
   * carrying cls/name/sig, and the call dispatches normally.
   *
   * Unhandled, this returns a generic object and every reflected plugin call
   * made afterwards goes nowhere -- watch for a getConstructorID/getMethodID/
   * getFieldID burst right after a FindClass in the boot log. */
  if (reflect_wants_id(id)) {
    void *c = va_arg(va, void *);
    void *a0 = va_arg(va, void *);
    int is_ctor = name_has(id->name, "getConstructorID");
    void *a1 = is_ctor ? NULL : va_arg(va, void *);
    /* ReflectionHelper.getMethodID/getFieldID(Class, name, sig, isStatic): the
     * 4th arg carries static-ness (constructors have none). Thread it through
     * so reflection-minted ids get the singleton fallback too. */
    int st = is_ctor ? 0 : va_arg(va, int);
    return reflect_make_id(id, c, a0, a1, st);
  }

  /* ---- Play Games sign-in chain (see gpgs_complete_signin above) -------- */
  if (name_has(id->cls, "PlayGames") && !strcmp(id->name, "getGamesSignInClient"))
    return jni_make_object("com/google/android/gms/games/GamesSignInClient");

  /* client.isAuthenticated() / client.signIn() -> a Task. Matching on the method
   * name alone is safe here: AuthenticationResult.isAuthenticated() returns a
   * boolean and therefore lands in dispatch_int, never in this function. */
  if (!strcmp(id->name, "isAuthenticated") || !strcmp(id->name, "signIn"))
    return jni_make_object("com/google/android/gms/tasks/Task");

  /* Task listener registration. Success completes it; the other two are
   * deliberately inert so the managed callback runs exactly once. All three
   * return the task itself, because Play Services allows chaining. */
  if (!strcmp(id->name, "addOnSuccessListener")) {
    gpgs_complete_signin(va_arg(va, void *));
    return recv;
  }
  if (!strcmp(id->name, "addOnFailureListener") ||
      !strcmp(id->name, "addOnCompleteListener") ||
      !strcmp(id->name, "addOnCanceledListener"))
    return recv;

  /* Getters that must be genuinely absent. A non-null placeholder here is worse
   * than null: getLaunchURL feeding a junk string into the deep-link parser, or
   * a fake proxy string making the game try to route traffic. */
  if (name_has(id->name, "getLaunchURL") ||
      name_has(id->name, "getNetworkProxySettings") ||
      name_has(id->name, "getDeepLink")) {
    debugPrintf("[jni] %s -> null (deliberate)\n", id->name);
    return NULL;
  }

  /* Anything under java.lang.reflect that is not one of our FakeIDs still must
   * not fall through: the generic getters below assume shapes these objects do
   * not have. Answer plausibly or return null. */
  if (name_has(id->cls, "java/lang/reflect")) {
    debugPrintf("[jni] reflect %s.%s -> null (unmodelled receiver)\n", id->cls, id->name);
    return NULL;
  }

  /* ReflectionHelper.getFieldSignature(Field) / getMethodSignature(Method):
   * the argument is one of ours, so answer from the FakeID rather than letting
   * it reach a path that dereferences it. */
  if (name_has(id->cls, "ReflectionHelper") && name_has(id->name, "Signature")) {
    void *a = va_arg(va, void *);
    if (a && *(uint32_t *)a == TAG_ID)
      return jni_make_string(((const FakeID *)a)->sig);
    return jni_make_string("");
  }
  /* MotionEvent.obtain(MotionEvent): copy factory. The engine copies our
   * injected event and reads the copy after inject returns; return a real
   * UEvent copy so getSource/getX/getY on it hit our handlers (else they read
   * 0, getSource looks non-touch, and the event is dropped before getX/getY). */
  if (input_owns_class(id->cls) && !strcmp(id->name, "obtain") &&
      strstr(id->sig, "(Landroid/view/MotionEvent;)")) {
    void *src = va_arg(va, void *);
    return unity_motionevent_obtain(src);
  }
  /* String.getBytes([charset]) -> byte[] of the string's UTF-8 bytes. Unity's
   * PlayerPrefs key-encoding is key.getBytes() -> new String([B,charset) ->
   * Uri.encode(...); without real bytes the whole chain collapsed to "" and
   * every encoded-key pref collided. Route by the FakeString receiver. */
  if (recv && *(uint32_t *)recv == TAG_STRING && name_has(id->name, "getBytes")) {
    const char *u = ((FakeString *)recv)->utf; int n = (int)strlen(u);
    char *d = malloc(n > 0 ? n : 1); if (n) memcpy(d, u, n);
    return make_pri_array_adopt(d, n, 1);
  }
  /* Class.getName() on one of our interned class handles. A CONSEQUENCE of the
   * getClass() fix: code that used to die on a null Class now proceeds and asks
   * for its name, which fell to act_object's "" fallback (visible as
   * `UNMATCHED -> "": java/lang/Object.getName()` in the boot-4 log). Must live
   * here rather than in act_object, because only this layer still has `recv` --
   * the name belongs to the receiver, not to the method id's class.
   * class_name_of() yields "" for anything that is not one of ours, so a
   * getName() on some other object falls through untouched. */
  if (!strcmp(id->name, "getName")) {
    const char *cn = class_name_of(recv);
    if (cn && cn[0]) return jni_make_string(cn);
  }
  /* [cfg148] Receiver-keyed route into unity_jni.c, with the id's class
   * corrected from the receiver (see recv_class, defined just above
   * dispatch_object): method ids in this engine's calls arrive minted
   * against 'UnityPlayer' regardless of the real class, so unity_jni.c's
   * class-keyed branches cannot match from id->cls alone. Test #147
   * proved the #146 route never fired for AssetManager.open — getAssets
   * returns a fresh label-only FakeObject, NOT the g_asset_mgr singleton,
   * so open fell to the generic fallback and the Scanner ctor received
   * garbage (its arg0 turned out to be the thrown exception object
   * itself). The class gate below stays as a fallback for calls whose
   * receiver carries no class. */
  { const char *rc = recv_class(recv);
    if (rc){ FakeID fixed = *id;
      strncpy(fixed.cls, rc, sizeof fixed.cls - 1); fixed.cls[sizeof fixed.cls - 1] = 0;
      return unity_dispatch_object(recv, &fixed, va); }
    if (recv == g_asset_mgr) return unity_dispatch_object(recv, id, va); }
  if (unity_owns_class(id->cls)) return unity_dispatch_object(recv, id, va);
  /* Builder-pattern fallback: chained setters answer the receiver itself. */
  if (builder_fallback_hit(recv, id)) {
    debugPrintf("[jni] BUILDER fallback: %s.%s%s -> receiver %p\n",
                id->cls[0] ? id->cls : "?", id->name, id->sig, recv);
    return recv;
  }
  // any method returning a Bitmap is text rendering (Char2Bitmap / getShadowBitmap
  // / ...): the loaded class always reads back as java/lang/Object, so route by
  // return type rather than class name.
  const int wants_bitmap = sig_returns(id->sig, "Landroid/graphics/Bitmap;");
  return (is_t2b(id->cls) || wants_bitmap) ? t2b_object(id, va) : act_object(id, va);
}
static juint dispatch_int(void *recv, const FakeID *id, va_list va) {
  if (nx_inp_bridge_on() && indev_is(recv)) return indev_int(recv, id, va);   /* [inp336] */
  if (nx_inp_bridge_on()) {                                                    /* [inp343] */
    if (indev_tag_is(recv, TAG_ITER) || indev_tag_is(recv, TAG_MRANGE) ||
        (indev_tag_is(recv, TAG_OBJARR) && !strcmp(id->name, "size")))
      return indev_extra_int(recv, id);
  }
  log_app_upcall(id);
  // java.lang.String instance methods reached via CallIntMethod (Unity's
  // java::lang::String::length() does this to size path buffers). The receiver
  // is our FakeString; GetObjectClass reports it as java/lang/Object, so route
  // on the receiver tag + method name, NOT id->cls. Returning 0 here (the old
  // act_int fall-through) undersizes the OBB-path sprintf buffer and overflows.
  /* AuthenticationResult.isAuthenticated() -- the boolean the GPGS success
   * listener reads. false routes Authenticate to callback(SignInStatus.Canceled),
   * which is the offline-Android outcome and lets the game continue locally.
   * (The same method name on GamesSignInClient returns a Task and is handled in
   * dispatch_object; the two never collide because they differ in return type.) */
  if (!strcmp(id->name, "isAuthenticated")) return 0;

  if (recv && *(uint32_t *)recv == TAG_STRING) {
    if (!strcmp(id->name, "length"))   return utf16_len(((FakeString *)recv)->utf);
    if (!strcmp(id->name, "hashCode")) return 0;
    if (!strcmp(id->name, "isEmpty"))  return ((FakeString *)recv)->utf[0] == '\0';
  }
  /* Boxed PlayerPrefs value (Integer/Long/Boolean) from getAll(): unbox by the
   * receiver so only our own boxes are affected. intValue/longValue/booleanValue
   * all land here (CallInt/Long/BooleanMethod -> dispatch_int). */
  if (unity_is_boxed(recv)) return unity_boxed_int(recv);
  /* MotionEvent/KeyEvent getters: the engine resolves these via
   * GetObjectClass(event) -> java/lang/Object, so id->cls is NOT the real
   * class. Route on the receiver tag (mirrors the FakeString case above), or
   * touch getters silently fall through to act_int and return 0. */
  if (input_owns_recv(recv)) return input_dispatch_int(recv, id, va);
  { const char *rc = recv_class(recv);
    if (rc){ FakeID fixed = *id;
      strncpy(fixed.cls, rc, sizeof fixed.cls - 1); fixed.cls[sizeof fixed.cls - 1] = 0;
      return unity_dispatch_int(recv, &fixed, va); }
    if (recv == g_asset_mgr) return unity_dispatch_int(recv, id, va); }   /* [cfg148] see dispatch_object */
  if (unity_owns_class(id->cls)) return unity_dispatch_int(recv, id, va);
  if (input_owns_class(id->cls)) return input_dispatch_int(recv, id, va);
  if (is_t2b(id->cls)) return t2b_int(id, va);
  if (is_mov(id->cls)) return mov_int(id, va);
  /* [aud142] FMOD output steering. Test #141: FMOD fully loaded but
   * Studio::System::initialize returned ERR_OUTPUT_INIT -- the log showed
   * FMOD querying org/fmod/FMOD.supportsAAudio() and then trying the Java
   * org/fmod/AudioDevice (AudioTrack) output, whose init(IIII)Z the
   * generic path answers 0. FMOD never dlopens libaaudio and has no
   * AAudio imports, so the AAudio shim is unreachable for it; the output
   * this wrapper actually implements is OpenSL ES (opensles.c, Path B --
   * audio_fmod_open/write). Steer FMOD there: answer its AAudio /
   * low-latency capability probes FALSE so its selector falls through to
   * the native OpenSL output instead of the Java AudioTrack device. */
  if (id->cls && strstr(id->cls, "fmod")) {
    if (!strcmp(id->name, "supportsAAudio") || !strcmp(id->name, "supportsLowLatency")) {
      static unsigned n_log;
      if (n_log++ < 8)
        debugPrintf("[aud142] %s.%s -> 0 (steering FMOD to OpenSL output)\n",
                    id->cls, id->name);
      return 0;
    }
    if (strstr(id->cls, "AudioDevice") && !strcmp(id->name, "init")) {
      /* [aud143] IMPLEMENT org/fmod/AudioDevice.init(IIII)Z. The [aud142]
       * steering failed (tests #142/#142T): FMOD uses this Java AudioTrack
       * device regardless of the AAudio probes, so serve it instead --
       * open the OpenSL FMOD sink (opensles.c) and answer TRUE. FMOD's
       * Java signature is init(sampleRate, channelConfig, audioFormat,
       * bufferSize); channelConfig is an Android AudioFormat mask
       * (0x04 = mono, anything else treated as stereo). The matching
       * write([SI)V sink lives in dispatch_void. */
      int a0 = va_arg(va, int), a1 = va_arg(va, int);
      int a2 = va_arg(va, int), a3 = va_arg(va, int);
      /* Build #336: the four ints are not in the order the #143 comment
       * assumed. Test #335 logged (2, 0x5dc0, 512, 4): 0x5dc0 is 24000, so
       * the rate is the SECOND argument and the first is the channel count.
       * Treating a0 as the rate meant "not in range" and silently asking for
       * 48 kHz while FMOD produced 24 kHz -- the too-fast audio of #335.
       * Take whichever argument can only be a sample rate, and the channel
       * count from whichever argument is 1 or 2. */
      int rate = 0, chans = 0;
      const int arg[4] = { a0, a1, a2, a3 };
      for (int i = 0; i < 4; i++)
        if (arg[i] >= 8000 && arg[i] <= 192000) { rate = arg[i]; break; }
      if (a0 == 1 || a0 == 2)      chans = a0;
      else if (a1 == 0x04)         chans = 1;
      if (!rate)  rate  = 48000;
      if (!chans) chans = 2;
      int dev = audio_fmod_open(rate, chans);
      debugPrintf("[aud143] AudioDevice.init(%d, 0x%x, %d, %d) -> open(%d Hz, %d ch) = %d -> %s\n",
                  a0, a1, a2, a3, rate, chans, dev, dev ? "TRUE" : "FALSE");
      return dev ? 1 : 0;
    }
  }
  return act_int(id, va);
}
static float dispatch_float(void *recv, const FakeID *id, va_list va) {
  if (nx_inp_bridge_on() && indev_tag_is(recv, TAG_MRANGE))    /* [inp343] */
    return indev_extra_float(recv, id);
  if (unity_is_boxed(recv)) return unity_boxed_float(recv);   /* Float.floatValue */
  if (input_owns_recv(recv)) return input_dispatch_float(recv, id, va);
  if (input_owns_class(id->cls)) return input_dispatch_float(recv, id, va);
  return act_float(id, va);
}
/* Build #284: cap the SDL audio queue on the AudioDevice.write path (see
 * dispatch_void). 8 MiB holds ~42 s of 48 kHz stereo S16 audio -- far more
 * than the device needs as a buffer, and 50x less than the 410 MB the
 * unbounded queue reached in test #283 before the heap ran out. */
#define AUD284_QUEUE_CAP_B (8u * 1024u * 1024u)
static void dispatch_void(void *recv, const FakeID *id, va_list va) {
  log_app_upcall(id);
  dlg325_void(recv, id, va);   /* #325: show()/dismiss() of the startup dialog */
  /* [aud143] org/fmod/AudioDevice write/close: FMOD's native output thread
   * hands us a jshortArray it created and filled through this same fake
   * env (NewShortArray + SetShortArrayRegion -> FakePriArray), so the PCM
   * is readable right here. Forward it to the OpenSL FMOD sink opened by
   * AudioDevice.init (dispatch_int). Tag-checked before any dereference:
   * if the array does not reach us in this shape, log and skip -- the
   * next log then shows what shape it DID take. */
  if (id->cls && strstr(id->cls, "fmod") && strstr(id->cls, "AudioDevice")) {
    if (!strcmp(id->name, "write")) {
      void *arr = va_arg(va, void *);
      int count = va_arg(va, int);
      static unsigned n_wr, n_log;
      n_wr++;
      FakePriArray *a = arr;
      if (a && ((uintptr_t)a & 7) == 0 && (uintptr_t)a < 0x8000000000ULL &&
          a->tag == TAG_PRIARR && a->data && count > 0) {
        if (count > a->len) count = a->len;
        /* [348] Silence probe. "No sound" can mean the sink is broken OR that
         * the mixer is handing us zeros, and the #347 log cannot tell them
         * apart: it only shows that 1024 samples arrived. Peak |sample| per
         * chunk answers it -- non-zero peak means real PCM is reaching audout
         * (so the fault is downstream: volume/route), all-zero means the game
         * itself is mixing silence (master bus volume, listener, bank load). */
        {
          const short *pcm = (const short *)a->data;
          int peak = 0;
          for (int i = 0; i < count; i++) {
            int v = pcm[i];
            if (v < 0) v = -v;
            if (v > peak) peak = v;
          }
          static unsigned n_probe, n_silent;
          n_probe++;
          if (!peak) n_silent++;
          if (n_probe <= 4 || (n_probe % 300) == 0)
            debugPrintf("[aud348] write #%u %d samples peak=%d silent=%u/%u s0..3=%d,%d,%d,%d\n",
                        n_probe, count, peak, n_silent, n_probe,
                        pcm[0], count > 1 ? pcm[1] : 0,
                        count > 2 ? pcm[2] : 0, count > 3 ? pcm[3] : 0);
        }
        /* Build #284: cap the queue. Test #283 proved this path grows the
         * SDL queue unboundedly -- the game calls AudioDevice.write far
         * faster than the device drains at realtime, and this path has no
         * pacing (unlike the FMOD pump thread, which sleeps while queued >
         * hi). The queue reached 410,542,080 B and the newlib heap ran out
         * (~97% consumed), so a later malloc(43 KB) returned NULL and the
         * main thread crashed writing to the NULL buffer. Drop samples
         * once the queue is over the cap: the dropped audio could never be
         * heard in time anyway (the queue already holds tens of seconds),
         * and dropping keeps the heap bounded while the device keeps
         * playing uninterrupted from the buffered audio. */
        uint32_t queued = audio_fmod_queued();
        if (queued > AUD284_QUEUE_CAP_B) {
          static unsigned n_drop;
          if (n_drop++ == 0)
            debugPrintf("[aud284] queue cap hit, dropping samples (queued %u B, cap %u B)\n",
                        queued, AUD284_QUEUE_CAP_B);
          /* drop this chunk: do not queue it */
        } else {
          queued = audio_fmod_write(a->data, count * a->elem_size);
        }
        if (n_log < 4 || (n_wr % 600) == 0) { n_log++;
          debugPrintf("[aud143] AudioDevice.write #%u: %d samples -> sink (queued %u B)\n",
                      n_wr, count, queued); }
      } else if (n_log < 8) { n_log++;
        int sane = a && ((uintptr_t)a & 7) == 0 && (uintptr_t)a < 0x8000000000ULL;
        debugPrintf("[aud143] AudioDevice.write #%u: UNEXPECTED array shape (arr=%p tag=%s count=%d) -- skipped\n",
                    n_wr, arr, sane ? "readable-but-not-PRIARR" : "unreadable", count); }
      return;
    }
    if (!strcmp(id->name, "close")) {
      debugPrintf("[aud143] AudioDevice.close (sink left open)\n");
      return;
    }
  }
  if (name_has(id->cls, "FMODAudioDevice")) {
    debugPrintf("[fmod] FMODAudioDevice.%s() CALLED\n", id->name);
    /* Path A (driving fmodProcess) is blocked: the mixer's source buffer is
     * allocated only by the AudioTrack output start sequence the Java run() loop
     * drives, which never runs here -- so fmodProcess always copies from a null
     * source (Data Abort at +0x28), confirmed even after a 120-frame warmup.
     * Pump left in the tree but disabled; audio is moving to FMOD OutputOpenSL
     * (Path B), which FMOD drives natively via opensles.c. */
    if (0 && !strcmp(id->name, "start")) fmod_audio_start();
  }
  { const char *rc = recv_class(recv);
    if (rc){ FakeID fixed = *id;
      strncpy(fixed.cls, rc, sizeof fixed.cls - 1); fixed.cls[sizeof fixed.cls - 1] = 0;
      unity_dispatch_void(recv, &fixed, va); return; }
    if (recv == g_asset_mgr) { unity_dispatch_void(recv, id, va); return; } }   /* [cfg148] see dispatch_object */
  if (unity_owns_class(id->cls)) { unity_dispatch_void(recv, id, va); return; }
  if (is_mov(id->cls)) { mov_void(id, va); return; }
  act_void(id, va);
}

// ---------------------------------------------------------------------------
// JNIEnv function implementations
// ---------------------------------------------------------------------------

static juint j_GetVersion(void *env) { (void)env; return JNI_VERSION_1_6; }
static void *j_FindClass(void *env, const char *name) {
  (void)env;
  return intern_class(name ? name : "?");
}
static void *j_GetObjectClass(void *env, void *obj) {
  (void)env;
  if (obj && *(uint32_t *)obj == BITMAP_TAG) return intern_class("android/graphics/Bitmap");
  /* [#350] Injected input events must report their REAL class. Unity's Android
   * input path classifies an event by the class it gets back from
   * GetObjectClass(event) / IsInstanceOf; answering java/lang/Object here made
   * every MotionEvent fall through the KeyEvent branch in test #349: the engine
   * read getDeviceId/getSource/getKeyCode on a SOURCE_MOUSE event, never read
   * getActionMasked/getPointerCount/getX, and nativeInjectEvent returned 0 for
   * all 917 injected mouse events. KeyEvents were unaffected (they are keys). */
  if (input_owns_recv(obj)) {
    const char *ic = input_recv_is_motion(obj) ? "android/view/MotionEvent"
                                               : "android/view/KeyEvent";
    static int in_cls_log = 0;
    if (in_cls_log < 8) {
      in_cls_log++;
      debugPrintf("[in.cls] GetObjectClass(event) -> %s\n", ic);
    }
    return intern_class(ic);
  }
  /* [cfg146] Report the real class where unity_jni.c owns the object: the
   * AssetManager singleton carries its label, and UJ handles know their kind.
   * Everything else keeps the historical java/lang/Object answer — several
   * dispatchers route on that (input events), so this stays narrow: only
   * labels unity_owns_class() accepts change. Without this, the engine mints
   * AssetManager.open / Scanner ids against java/lang/Object and the calls
   * fall through UNMATCHED (test #145's boot.config read). */
  if (obj && (*(uint32_t *)obj == TAG_OBJECT || *(uint32_t *)obj == TAG_CLASS)) {
    const char *l = ((FakeObject *)obj)->label;
    if (l && unity_owns_class(l)) return intern_class(l);
  }
  { const char *hc = unity_handle_class(obj); if (hc) return intern_class(hc); }
  return intern_class("java/lang/Object");
}
static void *j_GetMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; return get_id(class_name_of(cls), name ? name : "", sig ? sig : "", 0);
}
/* Split from j_GetMethodID: static-ness is now recorded on the FakeID so the
 * singleton fallback (act_object) can tell a static getInstance() from an
 * instance call. Previously both aliased to the same function. */
static void *j_GetStaticMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; return get_id(class_name_of(cls), name ? name : "", sig ? sig : "", 1);
}
static void *j_GetFieldID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; return get_id(class_name_of(cls), name ? name : "", sig ? sig : "", 0);
}
static void *j_GetStaticFieldID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; return get_id(class_name_of(cls), name ? name : "", sig ? sig : "", 1);
}

/* String(byte[][,charset]) constructor: Unity builds PlayerPrefs keys as
 * bytes -> new String(bytes, charset) -> Uri.encode(...). Returning a
 * content-less object made every encoded key empty, so all such prefs collided
 * under "" (corrupted Screenmanager resolution prefs -> bad resolution ->
 * crash). Decode the byte array (UTF-8) into a real FakeString. Other ctors are
 * unaffected (still a labelled object). */
static void *new_object_dispatch(void *cls, void *mid, void *first_arg) {
  const char *cn = class_name_of(cls);
  /* new Scanner(InputStream, charset): hand the stream to unity_jni.c, which
   * owns the InputStream handles. Unity uses this to read boot.config -- see
   * unity_make_scanner(). Without it the constructor produced a label-only
   * object and every later call fell through to null/"". */
  if (cn && strstr(cn, "java/util/Scanner"))
    return unity_make_scanner(first_arg);
  /* [cfg147] Diagnostic + tolerant fallback. Test #146 proved this fallback
   * never fired (no '[jni] new Scanner' in the log) but the log cannot say
   * whether the exact-strcmp signature or the stream-handle check missed, so
   * log every InputStream-taking constructor call (capped) and match the
   * signature tolerantly. InputStream+String;)V still excludes plain stream
   * wrappers such as BufferedInputStream (whose sig lacks String;)V). */
  { FakeID *m = mid;
    if (m && m->name && !strcmp(m->name, "<init>") &&
        ((m->sig && strstr(m->sig, "InputStream")) ||
         (cn && strstr(cn, "Scanner")))){
      static unsigned n_diag;
      if (n_diag < 20){ n_diag++;
        debugPrintf("[cfg147] NewObject cls=%s sig=%s arg0=%p is_inputstream=%d\n",
                    cn ? cn : "?", m->sig ? m->sig : "?",
                    first_arg, unity_is_inputstream(first_arg)); }
    }
    if (m && m->sig && strstr(m->sig, "InputStream") && strstr(m->sig, "String;)V") &&
        unity_is_inputstream(first_arg))
      return unity_make_scanner(first_arg); }
  if (cn && strstr(cn, "java/lang/String")) {
    FakeID *m = mid;
    if (m && strstr(m->sig, "[B")) {              /* String([B...) */
      int len = 0; char *b = jni_bytearray_data(first_arg, &len);
      if (b && len > 0) { char *t = malloc(len + 1); memcpy(t, b, len); t[len] = 0;
        void *s = jni_make_string(t); free(t); return s; }
      return jni_make_string("");
    }
  }
  return jni_make_object(cn);
}

static void *j_NewObject(void *env, void *cls, void *mid, ...) {
  (void)env;
  va_list va; va_start(va, mid); void *a0 = va_arg(va, void *); va_end(va);
  return new_object_dispatch(cls, mid, a0);
}
static void *j_NewObjectV(void *env, void *cls, void *mid, va_list va) {
  (void)env; void *a0 = va_arg(va, void *);
  return new_object_dispatch(cls, mid, a0);
}

static void *j_NewGlobalRef(void *env, void *obj) {
  (void)env;
  mutexLock(&locals_lock);
  for (int i = locals_top - 1; i >= 0; i--)
    if (locals[i] == obj) { locals[i] = locals[--locals_top]; break; }
  mutexUnlock(&locals_lock);
  return obj;
}
static void j_DeleteGlobalRef(void *env, void *obj) { (void)env; free_ref(obj); }
static void j_DeleteLocalRef(void *env, void *obj) { (void)env; delete_local(obj); }
static void *j_NewLocalRef(void *env, void *obj) { (void)env; return obj; }
static juint j_IsSameObject(void *env, void *a, void *b) { (void)env; return a == b; }

/* IsInstanceOf (slot 32). The unimpl stub returned 0 (false), trapping the game
 * in a per-frame retry loop on the black screen: it does obj=jniCall(); if
 * (IsInstanceOf(obj, Expected)) proceed; else retry. We can't track the runtime
 * type of opaque fake jobjects, so answer optimistically: per the JNI spec a
 * NULL object is an instance of any class, and for our fake objects assuming the
 * cast succeeds lets the game move forward instead of spinning. Logged (capped)
 * so we can see which class it is keying on. */
static juint j_IsInstanceOf(void *env, void *obj, void *clazz) {
  (void)env;
  const char *cn = class_name_of(clazz);
  /* nativeInjectEvent classifies the event by instanceof KeyEvent / MotionEvent
   * and picks its handler accordingly. If we blindly return 1, the KeyEvent
   * check (which it does first) matches our touch event and it gets read as a
   * key (getKeyCode) and dropped. Answer by the handle's real kind. */
  if (input_owns_recv(obj)) {
    /* [#351] Answer by QUESTION ORDER, not by class name.
     *
     * #350 evidence: on a SOURCE_MOUSE MotionEvent the engine read
     * getDeviceId/getSource/getKeyCode and nativeInjectEvent returned 0, while a
     * KeyEvent got getRepeatCount/getEventTime/getMetaState/getKeyCode/getAction
     * and returned 1. getRepeatCount/getMetaState are KeyEvent-only, so the
     * handler behind the FIRST check was the KeyEvent handler -- and it was
     * reading our motion events because this function said yes to it.
     *
     * libunity asks IsInstanceOf(event, KeyEventClass) first (0x110a494, cache
     * at 0x17e54f8) and only asks MotionEvent (0x110a594, 0x17e5698) when the
     * first answers false. Neither class is ever interned -- the log shows the
     * asked handle is named 'UnityPlayer' -- so the name cannot decide it; the
     * order can. input_isinstance() counts the questions per event and answers
     * 0/1 for a motion event and 1/0 for a key event. */
    const int motion = input_recv_is_motion(obj);
    int probe = 0;
    const int r = input_isinstance(obj, cn, clazz, &probe);
    static int in_is_log = 0;
    if (in_is_log < 40) {
      in_is_log++;
      debugPrintf("[in.is] #%d event=%s asks '%s'(%p) -> %d\n",
                  probe, motion ? "MotionEvent" : "KeyEvent", cn, clazz, r);
    }
    return r;
  }
  /* Boxed PlayerPrefs values from getAll(): Unity reads each value with
   * IsInstanceOf(value, Integer/Long/Float/Boolean/String) then unboxes. These
   * MUST be exact or every value is misread as the first type checked. */
  int ui = unity_isinstance(obj, cn);
  if (ui >= 0) return (juint)ui;
  if (obj && *(uint32_t *)obj == TAG_STRING) {
    if (strstr(cn, "String")) return 1;
    if (strstr(cn, "Integer") || strstr(cn, "Long") || strstr(cn, "Float") ||
        strstr(cn, "Double")  || strstr(cn, "Boolean") || strstr(cn, "Character") ||
        strstr(cn, "Short")   || strstr(cn, "Byte"))
      return 0;
    /* other classes: fall through to the optimistic answer below */
  }
  static int logn = 0;
  if (logn < 16) { logn++;
    debugPrintf("JNI: IsInstanceOf(obj=%p, clazz=%s) -> 1\n", obj, cn); }
  return 1;
}
static juint j_EnsureLocalCapacity(void *env, int cap) { (void)env; (void)cap; return 0; }

static juint j_PushLocalFrame(void *env, int cap) {
  (void)env; (void)cap;
  mutexLock(&locals_lock);
  if (frame_top < MAX_FRAMES)
    frames[frame_top++] = locals_top;
  mutexUnlock(&locals_lock);
  return 0;
}
static void *j_PopLocalFrame(void *env, void *result) {
  (void)env;
  mutexLock(&locals_lock);
  const int mark = frame_top > 0 ? frames[--frame_top] : 0;
  for (int i = mark; i < locals_top; i++)
    if (locals[i] != result)
      free_ref(locals[i]);
  locals_top = mark;
  if (result && locals_top < MAX_LOCALS)
    locals[locals_top++] = result;
  mutexUnlock(&locals_lock);
  return result;
}

// --- Call<type>Method (instance + static share class-aware dispatch) --------

#define CALL_VARIADIC(fn, ret_t, dispatch) \
  static ret_t fn(void *env, void *recv, FakeID *id, ...) { \
    (void)env; va_list va; va_start(va, id); \
    ret_t r = dispatch(recv, id, va); va_end(va); return r; } \
  static ret_t fn##V(void *env, void *recv, FakeID *id, va_list va) { \
    (void)env; return dispatch(recv, id, va); }

static uint64_t dispatch_long(void *recv, const FakeID *id, va_list va) {
  if (name_has(id->name, "nanoTime")) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  }
  if (name_has(id->name, "currentTimeMillis")) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
  }
  if (!unity_is_boxed(recv) && name_has(id->name, "longValue")) return g_frame_ns;
  return (uint64_t)dispatch_int(recv, id, va);
}
CALL_VARIADIC(j_CallObjectMethod, void *, dispatch_object)
CALL_VARIADIC(j_CallIntMethod, juint, dispatch_int)
CALL_VARIADIC(j_CallBooleanMethod, juint, dispatch_int)
CALL_VARIADIC(j_CallLongMethod, uint64_t, dispatch_long)
CALL_VARIADIC(j_CallFloatMethod, float, dispatch_float)

static void j_CallVoidMethod(void *env, void *recv, FakeID *id, ...) {
  (void)env; va_list va; va_start(va, id); dispatch_void(recv, id, va); va_end(va);
}
static void j_CallVoidMethodV(void *env, void *recv, FakeID *id, va_list va) {
  (void)env; dispatch_void(recv, id, va);
}
/* CallNonvirtual<Object>Method{,V,A}: (env, obj, clazz, methodID, args) -- like the
 * virtual object call but with an extra clazz arg our dispatch ignores. Slot 65
 * (V form) is called on the PlayAssetDelivery/package path and was UNIMPL -> null. */
static void *j_CallNonvirtualObjectMethodV(void *env, void *recv, void *clazz, FakeID *id, va_list va) {
  (void)env; (void)clazz; return dispatch_object(recv, id, va);
}
static void *j_CallNonvirtualObjectMethod(void *env, void *recv, void *clazz, FakeID *id, ...) {
  (void)env; (void)clazz; va_list va; va_start(va, id);
  void *r = dispatch_object(recv, id, va); va_end(va); return r;
}
static void *j_CallNonvirtualObjectMethodA(void *env, void *recv, void *clazz, FakeID *id, const void *a) {
  (void)a; return j_CallNonvirtualObjectMethod(env, recv, clazz, id);
}

#define j_CallStaticObjectMethod   j_CallObjectMethod
#define j_CallStaticObjectMethodV  j_CallObjectMethodV
#define j_CallStaticIntMethod      j_CallIntMethod
#define j_CallStaticIntMethodV     j_CallIntMethodV
#define j_CallStaticBooleanMethod  j_CallBooleanMethod
#define j_CallStaticBooleanMethodV j_CallBooleanMethodV
#define j_CallStaticLongMethod     j_CallLongMethod
#define j_CallStaticLongMethodV    j_CallLongMethodV
#define j_CallStaticFloatMethod    j_CallFloatMethod
#define j_CallStaticFloatMethodV   j_CallFloatMethodV
#define j_CallStaticVoidMethod     j_CallVoidMethod
#define j_CallStaticVoidMethodV    j_CallVoidMethodV

// --- Call<type>MethodA / NewObjectA (jvalue[] args) -------------------------
// SWIG bindings and AndroidJavaObject.CallStatic<T>()/Call<T>() marshal their
// arguments into a jvalue[] array and invoke the "A" variants. A va_list cannot
// be reconstructed from jvalue[] portably, so we forward to the variadic form
// with no varargs: the dispatch keys off the resolved method name and the
// object/value getters ignore positional args (defaulting to a non-null handle
// of the right class), which is what these init paths need. Previously these
// slots fell through to the unimplemented stub and returned 0/null, hanging the
// first scene (e.g. UNIMPL slot 116 == CallStaticObjectMethodA).
static void *j_CallObjectMethodA (void *e, void *r, FakeID *id, const void *a){
  // getProperty()'s String key lives in jvalue[0] and does NOT survive the
  // va_list-less forward below, so pull it directly. FMOD's OpenSL output reads
  // PROPERTY_OUTPUT_FRAMES_PER_BUFFER through this "A" path; without the key it
  // got "" -> framesPerBuffer 0 -> FMOD error 60.
  /* Unity's AndroidJavaObject bridge calls ReflectionHelper through the "A"
   * form, so the arguments arrive as a jvalue[] and the forward below drops
   * them. Reading them as varargs downstream picks up stale stack -- which is
   * how a class-name string ended up dereferenced as a pointer (far="ctio").
   * Handle it here, where the array is actually in hand. */
  if (a && reflect_wants_id(id)) {
    void *const *jv = (void *const *)a;
    int is_ctor = name_has(id->name, "getConstructorID");
    int st = is_ctor ? 0 : ((int)(intptr_t)jv[3] & 0xFF);   /* jvalue[3] = isStatic */
    return reflect_make_id(id, jv[0], jv[1], is_ctor ? NULL : jv[2], st);
  }
  if (a && name_has(id->cls, "ReflectionHelper") && name_has(id->name, "Signature")) {
    void *const *jv = (void *const *)a;
    if (jv[0] && *(uint32_t *)jv[0] == TAG_ID)
      return jni_make_string(((const FakeID *)jv[0])->sig);
    return jni_make_string("");
  }
  /* AndroidJavaProxy construction and Task listener registration BOTH arrive
   * through this jvalue[] path, and both take their one meaningful argument in
   * jv[0]. Dropped, they read stale stack: newProxyInstance was handed
   * 0x6374696f00000000 -- ASCII "ctio", lifted straight out of the middle of the
   * class name "ReflectionHelper" -- and minted a proxy around a garbage native
   * pointer, so JNIBridge.invoke had nothing valid to dispatch to and the
   * callback silently never fired.
   *
   * jvalue is a union of 8 bytes, so jv[0] is the jlong for newProxyInstance /
   * newInterfaceProxy and the jobject for the addOn*Listener family. */
  if (a && (name_has(id->name, "newProxyInstance") ||
            name_has(id->name, "newInterfaceProxy"))) {
    long long ptr = (long long)(intptr_t)((void *const *)a)[0];
    int gch = name_has(id->name, "newProxyInstance");
    void *proxy = proxy_make_kind(ptr, gch ? PROXY_KIND_GCHANDLE : PROXY_KIND_JNIBRIDGE);
    debugPrintf("[jni] %s %s=%lld -> proxy=%p (jvalue path)\n",
                id->name, gch ? "gchandle" : "ptr", ptr, proxy);
    if (!gch) log_peer_vtable("newInterfaceProxy-jvalue", ptr);
    return proxy;
  }
  if (a && name_has(id->name, "addOnSuccessListener")) {
    gpgs_complete_signin(((void *const *)a)[0]);
    return r;
  }
  if (a && (name_has(id->name, "addOnFailureListener") ||
            name_has(id->name, "addOnCompleteListener") ||
            name_has(id->name, "addOnCanceledListener")))
    return r;

  /* [inp344] Managed AndroidJavaObject.Call goes through this jvalue[] slot, so
   * the service name IS here and was previously thrown away by the forward to
   * the variadic form -- which then read stale stack and faulted. */
  if (a && !strcmp(id->name, "getSystemService") &&
      !strncmp(id->sig, "(Ljava/lang/String;)Ljava/lang/Object;", 37))
    return context_system_service(((void *const *)a)[0], "jvalue");
  if (a && name_has(id->name, "getProperty"))
    return getproperty_value(jni_string_utf(((void *const *)a)[0]));
  if (a && name_has(id->cls, "net/Uri") && (name_has(id->name, "encode") || name_has(id->name, "decode")))
    return (void *)((void *const *)a)[0];        /* identity, jvalue path */
  return j_CallObjectMethod(e, r, id);
}
/* The "A" (jvalue[]) forms below forward to the varargs dispatchers, which read
 * their arguments with va_arg -- so any argument that arrived in the jvalue[]
 * array is DROPPED, and the dispatcher reads stale stack instead. Where that
 * mattered it has been special-cased above (getProperty, ReflectionHelper,
 * parseInt, Uri.encode...). The rest fall through silently, which is the wrong
 * failure mode: on Android both calling conventions carry identical arguments,
 * so a call that works through CallBooleanMethodV can return garbage through
 * CallBooleanMethodA with no indication anything happened.
 *
 * This warns once per (class, method) whenever a call with a non-empty argument
 * signature takes the dropping path, so the log names exactly which bindings
 * need a jvalue-aware case -- the same "loud, specific failure" approach the
 * UNIMPL slot stubs use. It does not change behaviour. */
static int sig_has_args(const FakeID *id) {
  if (!id) return 0;
  const char *o = strchr(id->sig, '(');
  return o && o[1] && o[1] != ')';
}
static void warn_dropped_args(const FakeID *id, const char *form) {
  if (!sig_has_args(id)) return;
  static struct { char cls[96]; char name[64]; } seen[48];
  static unsigned n;
  for (unsigned i = 0; i < n; i++)
    if (!strcmp(seen[i].cls, id->cls) && !strcmp(seen[i].name, id->name)) return;
  if (n < sizeof(seen) / sizeof(seen[0])) {
    snprintf(seen[n].cls, sizeof seen[n].cls, "%s", id->cls);
    snprintf(seen[n].name, sizeof seen[n].name, "%s", id->name);
    n++;
  }
  debugPrintf("[jni] ARGS DROPPED (%s): %s.%s%s -- jvalue[] path has no "
              "jvalue-aware case; args read as stale stack\n",
              form, id->cls, id->name, id->sig);
}

static juint j_CallBooleanMethodA(void *e, void *r, FakeID *id, const void *a){
  /* UnityPlayer.showVideoPlayer(String path, int, int, int, boolean, int, int)
   *
   * Handheld.PlayFullScreenMovie's final destination. libunity's
   * UnityPlayerJavaWrapper::ShowVideoPlayer stats the file, attaches to the JVM,
   * makes this one call and returns its result -- it does NOT wait for the clip
   * to finish (verified by disassembly), so answering true costs nothing and
   * simply tells the engine playback began.
   *
   * Handled HERE and not in dispatch_int because this method takes arguments,
   * and the plain j_CallBooleanMethod path has already dropped them. The path is
   * jv[0]. Returning false makes the engine treat the clip as unplayable and the
   * ending is skipped -- exactly the behaviour before os_video.c existed. */
  if (a && name_has(id->name, "showVideoPlayer")) {
    const char *path = jni_utf_of(((void *const *)a)[0]);
    debugPrintf("[video] showVideoPlayer(\"%s\")\n", path ? path : "(not a string)");
    if (path && *path) { os_video_play(path); return 1; }
    return 0;
  }
  (void)a; warn_dropped_args(id, "Boolean"); return j_CallBooleanMethod(e, r, id); }
static juint j_CallIntMethodA    (void *e, void *r, FakeID *id, const void *a){
  // parseInt/parseLong via the jvalue[] path: read the String from jvalue[0].
  if (a && (name_has(id->name, "parseInt") || name_has(id->name, "parseLong"))) {
    const char *s = jni_string_utf(((void *const *)a)[0]);
    juint v = (juint)(s ? strtol(s, NULL, 10) : 0);
    debugPrintf("[jni] %s(\"%s\") -> %u [A]\n", id->name, s ? s : "", v);
    return v;
  }
  (void)a; warn_dropped_args(id, "Int"); return j_CallIntMethod(e, r, id);
}
static uint64_t j_CallLongMethodA(void *e, void *r, FakeID *id, const void *a){
  (void)a; warn_dropped_args(id, "Long"); return j_CallLongMethod(e, r, id); }
static float j_CallFloatMethodA  (void *e, void *r, FakeID *id, const void *a){
  (void)a; warn_dropped_args(id, "Float"); return j_CallFloatMethod(e, r, id); }
static void  j_CallVoidMethodA   (void *e, void *r, FakeID *id, const void *a){
  (void)a; warn_dropped_args(id, "Void"); j_CallVoidMethod(e, r, id); }
static void *j_NewObjectA        (void *e, void *cls, void *mid, const void *a){ (void)e;
  return new_object_dispatch(cls, mid, a ? ((void *const *)a)[0] : NULL); }
#define j_CallStaticObjectMethodA  j_CallObjectMethodA
#define j_CallStaticBooleanMethodA j_CallBooleanMethodA
#define j_CallStaticIntMethodA     j_CallIntMethodA
#define j_CallStaticLongMethodA    j_CallLongMethodA
#define j_CallStaticFloatMethodA   j_CallFloatMethodA
#define j_CallStaticVoidMethodA    j_CallVoidMethodA

// --- strings ----------------------------------------------------------------

static void *j_NewStringUTF(void *env, const char *utf) { (void)env; return jni_make_string(utf); }
static void *j_NewString(void *env, const uint16_t *u, int len) {
  (void)env;
  if (!u || len < 0) return jni_make_string("");
  char *tmp = malloc((size_t)len * 4 + 1);
  int o = 0;
  for (int i = 0; i < len; i++) { // naive UTF-16 -> UTF-8 (BMP)
    const uint32_t c = u[i];
    if (c < 0x80) tmp[o++] = (char)c;
    else if (c < 0x800) { tmp[o++] = 0xC0 | (c >> 6); tmp[o++] = 0x80 | (c & 0x3F); }
    else { tmp[o++] = 0xE0 | (c >> 12); tmp[o++] = 0x80 | ((c >> 6) & 0x3F); tmp[o++] = 0x80 | (c & 0x3F); }
  }
  tmp[o] = 0;
  void *s = jni_make_string(tmp);
  free(tmp);
  return s;
}
static const char *j_GetStringUTFChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0; return obj_str(jstr);
}
static void j_ReleaseStringUTFChars(void *env, void *jstr, const char *utf) { (void)env; (void)jstr; (void)utf; }
static juint j_GetStringUTFLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }

// GetStringUTFRegion: the engine reads ALL its strings through this (not
// GetStringUTFChars), so it must work. Copies the [start, start+len) region as
// modified UTF-8 into buf. Our strings are ASCII (paths / archive names), where
// UTF-16 char offsets == UTF-8 byte offsets, so a byte copy is exact.
static void j_GetStringUTFRegion(void *env, void *jstr, int start, int len, char *buf) {
  (void)env;
  if (!buf) return;
  const char *s = obj_str(jstr);
  const int slen = (int)strlen(s);
  if (start < 0) start = 0;
  if (start > slen) start = slen;
  if (len < 0) len = 0;
  if (start + len > slen) len = slen - start;
  memcpy(buf, s + start, (size_t)len);
  buf[len] = '\0';
}
// GetStringRegion: UTF-16 variant; widen ASCII bytes into jchar (uint16) buf.
static void j_GetStringRegion(void *env, void *jstr, int start, int len, uint16_t *buf) {
  (void)env;
  if (!buf) return;
  const char *s = obj_str(jstr);
  const int slen = (int)strlen(s);
  if (start < 0) start = 0;
  if (start > slen) start = slen;
  if (len < 0) len = 0;
  if (start + len > slen) len = slen - start;
  for (int i = 0; i < len; i++) buf[i] = (uint8_t)s[start + i];
}
// GetStringLength must return the UTF-16 code-unit count, not the byte count
// (CJK text is multi-byte in UTF-8); engine code sizes UTF-16 buffers with it.
static juint j_GetStringLength(void *env, void *jstr) {
  (void)env;
  return utf16_len(obj_str(jstr));
}

// GetStringChars / ReleaseStringChars -- JNIEnv slots 165 and 166.
//
// These were missing from env_table, so both fell through to the UNIMPL stub
// and returned 0. That is not a cosmetic gap: libunity's *native* C++ reads
// strings through the UTF-8 accessors above (which is why most of the JNI
// surface worked), but Unity's *managed* AndroidJavaObject / AndroidReflection
// bridge marshals every Java string return through this UTF-16 pair, because
// C# strings are UTF-16. With them stubbed, managed code saw an empty string
// for every Java string it asked for. In debug.log that showed up as:
//
//   [jni] ReflectionHelper.getFieldID(...UnityPlayer.currentActivity Ljava/lang/Object;)
//   JNI: UNIMPL slot 165
//   JNI: UNIMPL slot 166
//   JNI id: com/unity3d/player/UnityPlayer.currentActivity      <- signature blank
//
// i.e. the reflected field's type name came back empty, the signature was
// rebuilt from nothing, and the lookup that followed produced the log's only
// NullReferenceException.
//
// Contract notes: the returned buffer must stay valid until the matching
// ReleaseStringChars, so it is heap-allocated rather than pointed at shared
// storage. The code-unit count matches j_GetStringLength exactly (same
// utf16_len decode, surrogate pairs included), because callers size their
// reads with GetStringLength and index the buffer up to it.
static const uint16_t *j_GetStringChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env;
  if (is_copy) *is_copy = 1;              /* always a copy -- we own the buffer */
  const char *s = obj_str(jstr);
  const juint n = utf16_len(s);
  uint16_t *out = malloc(((size_t)n + 1) * sizeof(uint16_t));
  if (!out) return NULL;                  /* JNI allows NULL on alloc failure */
  const unsigned char *p = (const unsigned char *)s;
  juint o = 0;
  while (*p && o < n) {
    const unsigned char c = *p;
    juint adv; uint32_t cp;
    if (c < 0x80)      { cp = c;        adv = 1; }
    else if (c < 0xE0) { cp = c & 0x1F; adv = 2; }
    else if (c < 0xF0) { cp = c & 0x0F; adv = 3; }
    else               { cp = c & 0x07; adv = 4; }
    for (juint k = 1; k < adv; k++) {
      if (!p[k]) { adv = k; break; }
      cp = (cp << 6) | (p[k] & 0x3F);
    }
    if (cp >= 0x10000 && o + 1 < n) {     /* astral plane -> surrogate pair */
      cp -= 0x10000;
      out[o++] = (uint16_t)(0xD800 | (cp >> 10));
      out[o++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
    } else {
      out[o++] = (uint16_t)(cp > 0xFFFF ? 0xFFFD : cp);
    }
    p += adv;
  }
  out[o] = 0;
  return out;
}
static void j_ReleaseStringChars(void *env, void *jstr, const uint16_t *chars) {
  (void)env; (void)jstr;
  free((void *)chars);
}

// --- arrays -----------------------------------------------------------------

static juint j_GetArrayLength(void *env, void *arr) {
  (void)env;
  FakeObjArray *a = arr;
  if (a && (a->tag == TAG_PRIARR || a->tag == TAG_OBJARR))
    return a->len;
  return 0;
}

static void *new_pri_array(int len, int elem_size) {
  void *data = calloc(len ? len : 1, elem_size);
  return make_pri_array_adopt(data, len, elem_size);
}
static void *j_NewByteArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewIntArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_NewFloatArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
/* [aud144] The remaining primitive-array creators were never registered, so
 * they fell through to the UNIMPL stub and returned NULL. Test #143 caught
 * FMOD red-handed: AudioDevice.init returned TRUE, then FMOD called
 * NewShortArray (slot 178) for its 16-bit PCM buffer, got NULL, and bailed
 * with ERR_OUTPUT_INIT -- write() was never called. All five missing types
 * are the same one-liner over new_pri_array. */
static void *j_NewBooleanArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewCharArray(void *env, int len) { (void)env; return new_pri_array(len, 2); }
static void *j_NewShortArray(void *env, int len) { (void)env; return new_pri_array(len, 2); }
static void *j_NewLongArray(void *env, int len) { (void)env; return new_pri_array(len, 8); }
static void *j_NewDoubleArray(void *env, int len) { (void)env; return new_pri_array(len, 8); }

static void *j_NewObjectArray(void *env, int len, void *cls, void *init) {
  (void)env; (void)cls;
  FakeObjArray *a = calloc(1, sizeof(*a));
  a->tag = TAG_OBJARR;
  a->len = len;
  a->items = calloc(len ? len : 1, sizeof(void *));
  for (int i = 0; i < len; i++) a->items[i] = init;
  return reg_local(a);
}
static void *j_GetObjectArrayElement(void *env, void *arr, int i) {
  (void)env;
  FakeObjArray *a = arr;
  return (a && a->tag == TAG_OBJARR && i >= 0 && i < a->len) ? a->items[i] : NULL;
}
static void j_SetObjectArrayElement(void *env, void *arr, int i, void *val) {
  (void)env;
  FakeObjArray *a = arr;
  if (a && a->tag == TAG_OBJARR && i >= 0 && i < a->len) a->items[i] = val;
}

static void *j_GetPriArrayElements(void *env, void *arr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0;
  FakePriArray *a = arr;
  return (a && a->tag == TAG_PRIARR) ? a->data : NULL;
}
static void j_ReleasePriArrayElements(void *env, void *arr, void *elems, int mode) {
  (void)env; (void)arr; (void)elems; (void)mode;
}
static void j_GetPriArrayRegion(void *env, void *arr, int start, int len, void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy(buf, (char *)a->data + (size_t)start * a->elem_size, (size_t)len * a->elem_size);
}
static void j_SetPriArrayRegion(void *env, void *arr, int start, int len, const void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy((char *)a->data + (size_t)start * a->elem_size, buf, (size_t)len * a->elem_size);
}

// --- fields -----------------------------------------------------------------
// The engine and the game DO read Java fields: android.os.Build.* (device id),
// Build.VERSION.SDK_INT (API gating), PackageInfo.versionName/versionCode (the
// Application.version the boot path logs as blank today), DisplayMetrics.*, and
// Configuration.*. Returning null/0 universally (the old stub) blanks the app
// version -- which can throw in version-parsing boot code -- and zeroes display
// metrics. Route every field read through a name-based dispatcher. fid is the
// FakeID GetFieldID handed back, so cls/name/sig are all available.
// (APP_VERSION_NAME / APP_VERSION_CODE / NX_SDK_INT are defined near the top of
// this file, since act_object() needs them too.)

static int fld_is(const FakeID *id, const char *cls_sub, const char *name) {
  return name_has(id->cls, cls_sub) && !strcmp(id->name, name);
}

// One-line-per-unique-field diagnostic: tells the next run exactly which Java
// fields the game reads (and lets us confirm versionName/currentActivity/etc.
// are being exercised). Dedup by interned name pointer, like log_app_upcall.
static void log_field_read(const FakeID *id, char kind) {
  static const void *seen[128]; static int seen_n = 0;
  for (int i = 0; i < seen_n; i++) if (seen[i] == id->name) return;
  if (seen_n < 128) seen[seen_n++] = id->name;
  debugPrintf("[jni] field(%c): %s.%s %s\n", kind, id->cls, id->name, id->sig);
}

static void *field_object(const FakeID *id) {
  const char *n = id->name, *c = id->cls;
  /* software-keyboard result: the engine reads it as a String field */
  if (n && (!strcmp(n, "text") || !strcmp(n, "mText") ||
            !strcmp(n, "inputText") || !strcmp(n, "m_Text") ||
            name_has(n, "KeyboardText") || name_has(n, "EditBoxText"))) {
    const char *t = editbox_text();
    debugPrintf("[kbd] text FIELD %s.%s -> \"%s\"\n", c ? c : "?", n, t ? t : "");
    return jni_make_string(t ? t : "");
  }
  // PackageInfo / ApplicationInfo version string
  if (!strcmp(n, "versionName")) return jni_make_string(APP_VERSION_NAME);

  /* ApplicationInfo path fields.
   *
   * This game ships as an App Bundle: the engine bootstrap is in the base APK
   * and the bulk of assets/bin/Data is an install-time Play Asset Delivery pack
   * (split_UnityDataAssetPack). libunity resolves that at runtime by calling
   * getApplicationInfo() and reading `splitPublicSourceDirs` -- confirmed: both
   * "getApplicationInfo" and "splitPublicSourceDirs" are literals in libunity.
   *
   * We do not have APKs; tools/install_assets.py merges both halves into a plain
   * directory on the SD card, so the honest answer is "there are no split APKs"
   * and the data lives at data_dir(). Returning an EMPTY String[] rather than
   * NULL matters: Unity iterates the array, and a null here is a crash in native
   * code rather than a clean fallback to the normal data path. */
  if (!strcmp(n, "splitPublicSourceDirs") || !strcmp(n, "splitSourceDirs") ||
      !strcmp(n, "splitNames")) {
    debugPrintf("[data] ApplicationInfo.%s -> empty (assets are a plain dir)\n", n);
    return j_NewObjectArray(fake_env, 0, (void *)0, (void *)0);
  }
  if (!strcmp(n, "sourceDir") || !strcmp(n, "publicSourceDir") ||
      !strcmp(n, "dataDir")   || !strcmp(n, "deviceProtectedDataDir")) {
    debugPrintf("[data] ApplicationInfo.%s -> %s\n", n, managed_path(data_dir()));
    return jni_make_string(managed_path(data_dir()));
  }
  if (!strcmp(n, "nativeLibraryDir"))
    return jni_make_string(managed_path(data_dir()));
  // UnityPlayer statics: currentActivity is THE Activity -- null here NPEs every
  // UnityPlayer.currentActivity.getXxx() in managed code, so hand back a live
  // (opaque) Activity that our method dispatch then services.
  if (name_has(c, "unity3d/player/UnityPlayer")) {
    if (!strcmp(n, "currentActivity")) return jni_make_object("android/app/Activity");
    if (!strcmp(n, "MANUFACTURER"))    return jni_make_string("Nintendo");
  }
  // AudioManager.PROPERTY_OUTPUT_* are static String field keys the engine reads
  // just before AudioManager.getProperty(key) to size FMOD's audio path. Return
  // the real Android property-name strings AND record which one was read
  // (g_last_output_prop) so getProperty() can answer even when the key argument
  // is lost on the JNI call path (see getproperty_value). These are AudioManager
  // fields, NOT UnityPlayer -- gating them on the wrong class meant they never
  // matched, getProperty saw "", and FMOD got framesPerBuffer 0 -> error 60.
  if (name_has(c, "media/AudioManager")) {
    if (!strcmp(n, "PROPERTY_OUTPUT_FRAMES_PER_BUFFER")) { g_last_output_prop = 2; return jni_make_string("android.media.property.OUTPUT_FRAMES_PER_BUFFER"); }
    if (!strcmp(n, "PROPERTY_OUTPUT_SAMPLE_RATE"))       { g_last_output_prop = 1; return jni_make_string("android.media.property.OUTPUT_SAMPLE_RATE"); }
  }
  // Context.*_SERVICE name constants -> the strings getSystemService() expects
  if (name_has(c, "content/Context")) {
    if (!strcmp(n, "INPUT_SERVICE"))        return jni_make_string("input");
    if (!strcmp(n, "AUDIO_SERVICE"))        return jni_make_string("audio");
    if (!strcmp(n, "DISPLAY_SERVICE"))      return jni_make_string("display");
    if (!strcmp(n, "WINDOW_SERVICE"))       return jni_make_string("window");
    if (!strcmp(n, "LOCATION_SERVICE"))     return jni_make_string("location");
    if (!strcmp(n, "CONNECTIVITY_SERVICE")) return jni_make_string("connectivity");
    if (!strcmp(n, "MEDIA_ROUTER_SERVICE")) return jni_make_string("media_router");
    if (!strcmp(n, "VIBRATOR_SERVICE"))     return jni_make_string("vibrator");
  }
  // Environment.MEDIA_MOUNTED MUST equal getExternalStorageState()'s return
  // ("mounted", set in act_object) or the storage check fails and save data is
  // disabled. Keep both in lockstep.
  if (name_has(c, "os/Environment")) {
    if (!strcmp(n, "MEDIA_MOUNTED"))           return jni_make_string("mounted");
    if (!strcmp(n, "MEDIA_MOUNTED_READ_ONLY")) return jni_make_string("mounted_ro");
  }
  if (name_has(c, "pm/PackageManager")) {
    if (!strcmp(n, "FEATURE_AUDIO_LOW_LATENCY")) return jni_make_string("android.hardware.audio.low_latency");
    if (!strcmp(n, "FEATURE_AUDIO_PRO"))         return jni_make_string("android.hardware.audio.pro");
  }
  // android.os.Build identity strings (all public static final String)
  if (name_has(c, "os/Build")) {
    if (!strcmp(n, "MODEL"))        return jni_make_string("Switch");
    if (!strcmp(n, "MANUFACTURER")) return jni_make_string("Nintendo");
    if (!strcmp(n, "BRAND"))        return jni_make_string("Nintendo");
    if (!strcmp(n, "DEVICE"))       return jni_make_string("Switch");
    if (!strcmp(n, "PRODUCT"))      return jni_make_string("Switch");
    if (!strcmp(n, "HARDWARE"))     return jni_make_string("nx");
    if (!strcmp(n, "BOARD"))        return jni_make_string("nx");
    if (!strcmp(n, "DISPLAY"))      return jni_make_string("nx");
    if (!strcmp(n, "ID"))           return jni_make_string("REL");
    if (!strcmp(n, "TYPE"))         return jni_make_string("user");
    if (!strcmp(n, "TAGS"))         return jni_make_string("release-keys");
    if (!strcmp(n, "FINGERPRINT"))  return jni_make_string("Nintendo/Switch/Switch:13/REL/10007:user/release-keys");
    if (!strcmp(n, "BOOTLOADER"))   return jni_make_string("unknown");
    if (!strcmp(n, "HOST"))         return jni_make_string("localhost");
    if (!strcmp(n, "USER"))         return jni_make_string("nx");
    if (!strcmp(n, "SERIAL"))       return jni_make_string("unknown");
    if (!strcmp(n, "RELEASE"))      return jni_make_string("13");        /* Build.VERSION.* */
    if (!strcmp(n, "CODENAME"))     return jni_make_string("REL");
    if (!strcmp(n, "INCREMENTAL"))  return jni_make_string("10007");
    if (!strcmp(n, "SECURITY_PATCH")) return jni_make_string("2023-01-01");
    if (!strcmp(n, "BASE_OS"))      return jni_make_string("");
  }
  // Any other String-typed field -> "" (non-null avoids NPEs in string ops).
  if (sig_returns(id->sig, "Ljava/lang/String;")) return jni_make_string("");
  // Any other object field stays null; array fields handled by the caller.
  return NULL;
}

static juint field_int(const FakeID *id) {
  const char *n = id->name, *c = id->cls;
  if (!strcmp(n, "what") && name_has(c, "Message")) return (juint)g_msg_what;
  if (!strcmp(n, "versionCode")) return APP_VERSION_CODE;
  // UnityPlayer integer statics.
  // #354: the class name that reaches this dispatcher is the SHORT one
  // ("UnityPlayer"), not "com/unity3d/player/UnityPlayer" -- the boot log shows
  //     JNI id: UnityPlayer.SDK_INT I
  //     [jni] CONSTANT UnityPlayer.SDK_INT not modelled -> 0
  // so the old unity3d/player/UnityPlayer test never matched and every one of
  // these answered 0. SDK_INT 0 is not neutral: the engine gates cursor
  // locking on it and printed "Cursor locking is only supported on devices
  // with API Level 26 or higher, this device API Level is 0" the moment the
  // game handled a controller key, and the KEYCODE_* zeros made every named
  // volume/camera key look like keycode 0.
  if (name_has(c, "UnityPlayer")) {
    if (!strcmp(n, "SDK_INT"))     return NX_SDK_INT;
    if (!strcmp(n, "KEYCODE_VOLUME_UP"))   return 24;
    if (!strcmp(n, "KEYCODE_VOLUME_DOWN")) return 25;
    if (!strcmp(n, "KEYCODE_CAMERA"))      return 27;
    if (!strcmp(n, "KEYCODE_ZOOM_IN"))     return 168;
    if (!strcmp(n, "KEYCODE_ZOOM_OUT"))    return 169;
    if (!strcmp(n, "densityDpi"))  return 320;
    if (!strcmp(n, "widthPixels")) return screen_width;   /* real panel (landscape) */
    if (!strcmp(n, "heightPixels"))return screen_height;
    if (!strcmp(n, "STREAM_MUSIC"))return 3;   /* AudioManager.STREAM_MUSIC      */
    if (!strcmp(n, "GET_DEVICES_OUTPUTS")) return 2; /* AudioManager.GET_DEVICES_OUTPUTS */
    if (!strcmp(n, "ROUTE_TYPE_LIVE_VIDEO")) return 1;
    if (!strcmp(n, "SCREEN_ORIENTATION_UNSPECIFIED"))       return -1;
    if (!strcmp(n, "SCREEN_ORIENTATION_LANDSCAPE"))         return 0;
    if (!strcmp(n, "SCREEN_ORIENTATION_PORTRAIT"))          return 1;
    if (!strcmp(n, "SCREEN_ORIENTATION_REVERSE_LANDSCAPE")) return 8;
    if (!strcmp(n, "SCREEN_ORIENTATION_REVERSE_PORTRAIT"))  return 9;
    if (!strcmp(n, "SCREEN_ORIENTATION_FULL_USER"))         return 13;
    if (!strcmp(n, "SCREEN_ORIENTATION_FULL_SENSOR"))       return 10;
  }
  if (name_has(c, "content/Context") && !strcmp(n, "MODE_PRIVATE")) return 0;
  if (name_has(c, "pm/PackageManager")) {
    if (!strcmp(n, "PERMISSION_GRANTED")) return 0;   /* == granted              */
    if (!strcmp(n, "PERMISSION_DENIED"))  return (juint)-1;
  }
  if (name_has(c, "os/Build")) {
    if (!strcmp(n, "SDK_INT"))          return NX_SDK_INT;
    if (!strcmp(n, "PREVIEW_SDK_INT"))  return 0;
  }
  if (name_has(c, "Configuration") && !strcmp(n, "orientation")) return 2;  /* LANDSCAPE */

  /* ------------------------------------------------------------------------
   * REAL ANDROID CONSTANTS.
   *
   * Everything that reaches the bottom of this function returns 0, and a
   * silent 0 for a named constant is not neutral -- it is actively wrong in
   * two directions:
   *
   *   x & CONST   is always 0     -> every flag test says "not set"
   *   x == CONST  is true when x is 0 -> every comparison against a
   *                                      zero-valued variable spuriously hits
   *
   * That second one is what broke touch. MotionEvent.FLAG_WINDOW_IS_OBSCURED
   * was falling through to 0, and the boot trace shows the engine doing
   * exactly this on every injected motion event and then giving up:
   *
   *     [in.i] getSource  (cls=android/view/InputEvent)
   *     [in.i] getFlags   (cls=android/view/MotionEvent)     -> 0
   *     field(I): android/view/MotionEvent.FLAG_WINDOW_IS_OBSCURED I  -> 0
   *     MotionEvent.recycle()
   *
   * and then NOTHING -- no getPointerCount, no getX, no getY, ever, across
   * 400 traced calls and ~1400 frames of tapping. It obtains a copy, checks
   * the obscured flag, recycles, and drops the event. With the real value (1)
   * an obscured test can no longer be satisfied by a zero flags word.
   *
   * The same fallthrough was quietly flattening the whole
   * ActivityInfo.SCREEN_ORIENTATION_* family: the existing entries above are
   * keyed on "unity3d/player/UnityPlayer", but the engine reads them from
   * android/content/pm/ActivityInfo, so LANDSCAPE, PORTRAIT, UNSPECIFIED and
   * both REVERSE_* were all answering 0 -- indistinguishable from each other.
   *
   * Values below are the real platform ones. Where a constant is genuinely
   * unknown, falling through to 0 is still the answer, but it is now LOGGED
   * (see the tail of this function) instead of silently pretending.
   * --------------------------------------------------------------------- */
  if (name_has(c, "view/MotionEvent")) {
    if (!strcmp(n, "FLAG_WINDOW_IS_OBSCURED"))    return 0x1;
    if (!strcmp(n, "ACTION_MASK"))                return 0xff;
    if (!strcmp(n, "ACTION_POINTER_INDEX_MASK"))  return 0xff00;
    if (!strcmp(n, "ACTION_POINTER_INDEX_SHIFT")) return 8;
    if (!strcmp(n, "ACTION_DOWN"))                return 0;
    if (!strcmp(n, "ACTION_UP"))                  return 1;
    if (!strcmp(n, "ACTION_MOVE"))                return 2;
    if (!strcmp(n, "ACTION_CANCEL"))              return 3;
    if (!strcmp(n, "ACTION_OUTSIDE"))             return 4;
    if (!strcmp(n, "ACTION_POINTER_DOWN"))        return 5;
    if (!strcmp(n, "ACTION_POINTER_UP"))          return 6;
    if (!strcmp(n, "ACTION_HOVER_MOVE"))          return 7;
    if (!strcmp(n, "ACTION_SCROLL"))              return 8;
    if (!strcmp(n, "TOOL_TYPE_UNKNOWN"))          return 0;
    if (!strcmp(n, "TOOL_TYPE_FINGER"))           return 1;
    if (!strcmp(n, "TOOL_TYPE_STYLUS"))           return 2;
    if (!strcmp(n, "TOOL_TYPE_MOUSE"))            return 3;
    if (!strcmp(n, "AXIS_X"))                     return 0;
    if (!strcmp(n, "AXIS_Y"))                     return 1;
    if (!strcmp(n, "AXIS_VSCROLL"))               return 9;
    if (!strcmp(n, "AXIS_HSCROLL"))               return 10;
  }
  /* InputDevice.SOURCE_* -- also reachable as InputEvent/MotionEvent statics. */
  if (name_has(c, "view/InputDevice") || name_has(c, "view/InputEvent") ||
      name_has(c, "view/MotionEvent") || name_has(c, "view/KeyEvent")) {
    if (!strcmp(n, "SOURCE_UNKNOWN"))         return 0x00000000;
    if (!strcmp(n, "SOURCE_CLASS_BUTTON"))    return 0x00000001;
    if (!strcmp(n, "SOURCE_CLASS_POINTER"))   return 0x00000002;
    if (!strcmp(n, "SOURCE_CLASS_TRACKBALL")) return 0x00000004;
    if (!strcmp(n, "SOURCE_CLASS_POSITION"))  return 0x00000008;
    if (!strcmp(n, "SOURCE_CLASS_JOYSTICK"))  return 0x00000010;
    if (!strcmp(n, "SOURCE_KEYBOARD"))        return 0x00000101;
    if (!strcmp(n, "SOURCE_DPAD"))            return 0x00000201;
    if (!strcmp(n, "SOURCE_GAMEPAD"))         return 0x00000401;
    if (!strcmp(n, "SOURCE_TOUCHSCREEN"))     return 0x00001002;
    if (!strcmp(n, "SOURCE_MOUSE"))           return 0x00002002;
    if (!strcmp(n, "SOURCE_STYLUS"))          return 0x00004002;
    if (!strcmp(n, "SOURCE_TRACKBALL"))       return 0x00010004;
    if (!strcmp(n, "SOURCE_TOUCHPAD"))        return 0x00100008;
    if (!strcmp(n, "SOURCE_JOYSTICK"))        return 0x01000010;
  }
  if (name_has(c, "view/KeyEvent")) {
    if (!strcmp(n, "ACTION_DOWN"))          return 0;
    if (!strcmp(n, "ACTION_UP"))            return 1;
    if (!strcmp(n, "KEYCODE_UNKNOWN"))      return 0;
    if (!strcmp(n, "KEYCODE_HOME"))         return 3;
    if (!strcmp(n, "KEYCODE_BACK"))         return 4;
    if (!strcmp(n, "KEYCODE_DPAD_UP"))      return 19;
    if (!strcmp(n, "KEYCODE_DPAD_DOWN"))    return 20;
    if (!strcmp(n, "KEYCODE_DPAD_LEFT"))    return 21;
    if (!strcmp(n, "KEYCODE_DPAD_RIGHT"))   return 22;
    if (!strcmp(n, "KEYCODE_DPAD_CENTER"))  return 23;
    if (!strcmp(n, "KEYCODE_VOLUME_UP"))    return 24;
    if (!strcmp(n, "KEYCODE_VOLUME_DOWN"))  return 25;
    if (!strcmp(n, "KEYCODE_CAMERA"))       return 27;
    if (!strcmp(n, "KEYCODE_ENTER"))        return 66;
    if (!strcmp(n, "KEYCODE_MENU"))         return 82;
    if (!strcmp(n, "KEYCODE_SEARCH"))       return 84;
    if (!strcmp(n, "KEYCODE_ZOOM_IN"))      return 168;
    if (!strcmp(n, "KEYCODE_ZOOM_OUT"))     return 169;
  }
  /* ActivityInfo.SCREEN_ORIENTATION_* -- the engine reads these from
   * android/content/pm/ActivityInfo, NOT from UnityPlayer. */
  if (name_has(c, "pm/ActivityInfo")) {
    if (!strcmp(n, "SCREEN_ORIENTATION_UNSPECIFIED"))       return (juint)-1;
    if (!strcmp(n, "SCREEN_ORIENTATION_LANDSCAPE"))         return 0;
    if (!strcmp(n, "SCREEN_ORIENTATION_PORTRAIT"))          return 1;
    if (!strcmp(n, "SCREEN_ORIENTATION_USER"))              return 2;
    if (!strcmp(n, "SCREEN_ORIENTATION_BEHIND"))            return 3;
    if (!strcmp(n, "SCREEN_ORIENTATION_SENSOR"))            return 4;
    if (!strcmp(n, "SCREEN_ORIENTATION_NOSENSOR"))          return 5;
    if (!strcmp(n, "SCREEN_ORIENTATION_SENSOR_LANDSCAPE"))  return 6;
    if (!strcmp(n, "SCREEN_ORIENTATION_SENSOR_PORTRAIT"))   return 7;
    if (!strcmp(n, "SCREEN_ORIENTATION_REVERSE_LANDSCAPE")) return 8;
    if (!strcmp(n, "SCREEN_ORIENTATION_REVERSE_PORTRAIT"))  return 9;
    if (!strcmp(n, "SCREEN_ORIENTATION_FULL_SENSOR"))       return 10;
    if (!strcmp(n, "SCREEN_ORIENTATION_USER_LANDSCAPE"))    return 11;
    if (!strcmp(n, "SCREEN_ORIENTATION_USER_PORTRAIT"))     return 12;
    if (!strcmp(n, "SCREEN_ORIENTATION_FULL_USER"))         return 13;
    if (!strcmp(n, "SCREEN_ORIENTATION_LOCKED"))            return 14;
  }
  if (name_has(c, "view/View")) {
    if (!strcmp(n, "SYSTEM_UI_FLAG_LOW_PROFILE"))          return 0x0001;
    if (!strcmp(n, "SYSTEM_UI_FLAG_HIDE_NAVIGATION"))      return 0x0002;
    if (!strcmp(n, "SYSTEM_UI_FLAG_FULLSCREEN"))           return 0x0004;
    if (!strcmp(n, "SYSTEM_UI_FLAG_LAYOUT_STABLE"))        return 0x0100;
    if (!strcmp(n, "SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION")) return 0x0200;
    if (!strcmp(n, "SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN"))    return 0x0400;
    if (!strcmp(n, "SYSTEM_UI_FLAG_IMMERSIVE"))            return 0x0800;
    if (!strcmp(n, "SYSTEM_UI_FLAG_IMMERSIVE_STICKY"))     return 0x1000;
    if (!strcmp(n, "SYSTEM_UI_FLAG_VISIBLE"))              return 0;
  }
  if (name_has(c, "WindowManager") || name_has(c, "LayoutParams")) {
    if (!strcmp(n, "FLAG_KEEP_SCREEN_ON"))    return 0x00000080;
    if (!strcmp(n, "FLAG_FULLSCREEN"))        return 0x00000400;
    if (!strcmp(n, "LAYOUT_IN_DISPLAY_CUTOUT_MODE_DEFAULT"))     return 0;
    if (!strcmp(n, "LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES")) return 1;
    if (!strcmp(n, "LAYOUT_IN_DISPLAY_CUTOUT_MODE_NEVER"))       return 2;
    if (!strcmp(n, "LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS"))      return 3;
  }
  if (name_has(c, "media/AudioManager")) {
    if (!strcmp(n, "STREAM_MUSIC"))          return 3;
    if (!strcmp(n, "GET_DEVICES_OUTPUTS"))   return 2;
    if (!strcmp(n, "GET_DEVICES_INPUTS"))    return 1;
    if (!strcmp(n, "GET_DEVICES_ALL"))       return 3;
  }
  if (name_has(c, "pm/PackageManager")) {
    if (!strcmp(n, "PERMISSION_GRANTED")) return 0;
    if (!strcmp(n, "PERMISSION_DENIED"))  return (juint)-1;
  }

  /* Nothing matched. A named ALL-CAPS constant answering 0 is a landmine (see
   * the note above), so say so once per name rather than failing silently. */
  {
    int allcaps = 1;
    for (const char *k = n; *k; k++)
      if (!((*k >= 'A' && *k <= 'Z') || (*k >= '0' && *k <= '9') || *k == '_')) {
        allcaps = 0; break;
      }
    if (allcaps && n[0])
      debugPrintf("[jni] CONSTANT %s.%s not modelled -> 0  "
                  "(a zero constant makes `x & C` always false and `x == C` "
                  "true whenever x is 0)\n", c, n);
  }
  // DisplayMetrics integer fields (width/height/dpi)
  if (name_has(c, "DisplayMetrics")) {
    if (!strcmp(n, "widthPixels"))  return screen_width;   /* real panel (landscape) */
    if (!strcmp(n, "heightPixels")) return screen_height;
    if (!strcmp(n, "densityDpi"))   return 320;    /* xhdpi bucket                */
  }
  return 0;
}

/* DisplayMetrics.density / xdpi / ydpi / scaledDensity are float fields. 0 would
 * make dp->px scaling collapse, so hand back a sane xhdpi density (2.0). */
static float field_float(const FakeID *id) {
  const char *n = id->name;
  if (name_has(id->cls, "DisplayMetrics")) {
    if (!strcmp(n, "density") || !strcmp(n, "scaledDensity")) return 2.0f;
    if (!strcmp(n, "xdpi") || !strcmp(n, "ydpi"))             return 320.0f;
  }
  (void)fld_is;
  return 0.0f;
}

// --- Field write storage (android32 pattern) ---------------------------------
// SetXxxField stores the value; GetXxxField reads it back. Keyed by (obj, fid)
// -- FakeIDs are interned, so the fid pointer is a stable key; static fields
// key by their jclass the same way. Without this, every Set is silently lost
// and the subsequent Get returns a guess, which is how stateful Java bridges
// break. A stored value wins over the hardcoded defs below: it is what the
// game actually wrote last (Java field semantics).
#define MAX_FSTORE 128
/* kind: 0 object, 1 int32 (boolean/byte/char/short/int), 2 long, 3 float bits, 4 double bits */
static struct { void *obj; const FakeID *fid; int kind; uint64_t val; } fstore[MAX_FSTORE];
static int fstore_n = 0;
static void fstore_put(void *obj, const FakeID *fid, int kind, uint64_t val) {
  if (!fid) return;
  for (int i = 0; i < fstore_n; i++)
    if (fstore[i].obj == obj && fstore[i].fid == fid) {
      fstore[i].kind = kind; fstore[i].val = val; return;
    }
  if (fstore_n < MAX_FSTORE) {
    fstore[fstore_n].obj = obj; fstore[fstore_n].fid = fid;
    fstore[fstore_n].kind = kind; fstore[fstore_n].val = val; fstore_n++;
  } else
    debugPrintf("[jni] field store full, dropping %s.%s\n", fid->cls, fid->name);
}
static int fstore_get(void *obj, const FakeID *fid, int kind, uint64_t *out) {
  if (!fid) return 0;
  for (int i = 0; i < fstore_n; i++)
    if (fstore[i].obj == obj && fstore[i].fid == fid && fstore[i].kind == kind) {
      if (out) *out = fstore[i].val; return 1;
    }
  return 0;
}
/* The Set*Field slots (104-112, 154-162) were absent from env_table entirely:
 * any Set call jumped through a NULL pointer. Now they store. Static forms
 * share the instance signature (env, clazz, fid, value). */
static void j_SetObjectField(void *env, void *obj, void *fid, void *val) {
  (void)env;
  fstore_put(obj, (const FakeID *)fid, 0, (uint64_t)(uintptr_t)val);
  if (fid) debugPrintf("[jni] SetObjectField %s.%s = %p (stored)\n",
                       ((const FakeID *)fid)->cls, ((const FakeID *)fid)->name, val);
}
static void j_SetIntField(void *env, void *obj, void *fid, juint val) {
  /* mask to 32 bits: callers pass jint in w0, x0's upper half is unspecified */
  (void)env; fstore_put(obj, (const FakeID *)fid, 1, (uint64_t)(uint32_t)val);
}
static void j_SetLongField(void *env, void *obj, void *fid, uint64_t val) {
  (void)env; fstore_put(obj, (const FakeID *)fid, 2, val);
}
static void j_SetFloatField(void *env, void *obj, void *fid, float val) {
  (void)env; uint64_t b = 0; memcpy(&b, &val, sizeof val);
  fstore_put(obj, (const FakeID *)fid, 3, b);
}
static void j_SetDoubleField(void *env, void *obj, void *fid, double val) {
  (void)env; uint64_t b = 0; memcpy(&b, &val, sizeof val);
  fstore_put(obj, (const FakeID *)fid, 4, b);
}
#define j_SetStaticObjectField j_SetObjectField
#define j_SetStaticIntField    j_SetIntField
#define j_SetStaticLongField   j_SetLongField
#define j_SetStaticFloatField  j_SetFloatField
#define j_SetStaticDoubleField j_SetDoubleField

static void *j_GetObjectField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return NULL;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 0, &v)) {
    debugPrintf("[jni] GetObjectField %s.%s -> stored %p\n",
                ((const FakeID *)fid)->cls, ((const FakeID *)fid)->name, (void *)(uintptr_t)v);
    return (void *)(uintptr_t)v;
  }
  log_field_read((const FakeID *)fid, 'O');
  { const FakeID *f = (const FakeID *)fid;   /* name the field the game really reads */
    if (editbox_text() && editbox_text()[0]) {
      static unsigned seen;
      if (seen < 16) { seen++;
        debugPrintf("[kbd] objfield read: %s.%s sig=%s\n",
                    f->cls[0] ? f->cls : "?", f->name[0] ? f->name : "?",
                    f->sig[0] ? f->sig : "?"); } } }
  return field_object((const FakeID *)fid); }
static juint j_GetIntField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return 0;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 1, &v)) return (juint)v;
  log_field_read((const FakeID *)fid, 'I');
  return field_int((const FakeID *)fid); }
static juint j_GetLongField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return 0;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 2, &v)) return (juint)v;
  return (juint)field_int((const FakeID *)fid); }
static juint j_GetBooleanField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return 0;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 1, &v)) return v ? 1 : 0;
  return field_int((const FakeID *)fid) ? 1 : 0; }
static float j_GetFloatField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return 0.0f;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 3, &v)) {
    float f = 0; memcpy(&f, &v, sizeof f); return f;
  }
  return field_float((const FakeID *)fid); }

/* GetDoubleField / GetStaticDoubleField. These were falling through to the
 * UNIMPL stub, which is not a harmless no-op for a floating-point return: the
 * stub returns an integer in x0, while the caller reads its double out of d0.
 * That hands back whatever happened to be in d0 -- unrelated garbage, not the
 * 0.0 the stub appears to promise. An explicit 0.0 return is ABI-correct.
 * No fake object carries a double field today, so there is nothing to look up. */
static double j_GetDoubleField(void *env, void *obj, void *fid) {
  (void)env; if (!fid) return 0.0;
  uint64_t v;
  if (fstore_get(obj, (const FakeID *)fid, 4, &v)) {
    double d = 0; memcpy(&d, &v, sizeof d); return d;
  }
  return 0.0; }

// --- reflection bridge (proxy support) --------------------------------------
// Unity's AndroidJavaProxy / JNIBridge.newInterfaceProxy converts the reflected
// Method/Field objects of an interface into jmethod/jfieldIDs via these. Slot 7
// (FromReflectedMethod) and slot 8 (FromReflectedField) were unimplemented, so
// the proxy couldn't bind its methods (the "UNIMPL slot 7" lines). We don't
// carry real reflection, but returning a non-null opaque ID lets the proxy set
// up and be stored; if such a proxy callback is ever actually invoked it routes
// through act_* and no-ops, which is the right behaviour for our stubbed events.
static void *j_FromReflectedMethod(void *env, void *m) {
  (void)env;
  /* Build #132: the JNIBridge.invoke trampoline (libunity+0x129fec8) calls
   * this on the Method argument of every invoke before dispatching to the
   * peer. Log it (first 32) so a test log shows the conversion the bridge
   * actually performed, not just our side of the call. */
  static int frm_logged = 0;
  if (m && *(uint32_t *)m == TAG_ID) {
    if (frm_logged < 32) { frm_logged++;
      debugPrintf("[jni132] FromReflectedMethod %p (%s.%s) -> same\n",
                  m, ((FakeID *)m)->cls, ((FakeID *)m)->name); }
    return m;   /* proxy_run passes the real run() id */
  }
  if (frm_logged < 32) { frm_logged++;
    debugPrintf("[jni132] FromReflectedMethod %p (not a TAG_ID) -> generic id\n", m); }
  return get_id("java/lang/reflect/Method", "invoke", "()V", 0); }
static void *j_FromReflectedField(void *env, void *f) {
  (void)env; (void)f; return get_id("java/lang/reflect/Field", "field", "()V", 0); }
static void *j_ToReflectedMethod(void *env, void *cls, void *mid, juint isStatic) {
  (void)env; (void)cls; (void)isStatic; return mid ? mid : jni_make_object("java/lang/reflect/Method"); }
static void *j_ToReflectedField(void *env, void *cls, void *fid, juint isStatic) {
  (void)env; (void)cls; (void)isStatic; return fid ? fid : jni_make_object("java/lang/reflect/Field"); }

// --- misc -------------------------------------------------------------------

/* JNI registers org/fmod/FMODAudioDevice's native bridge (fmodGetInfo /
 * fmodProcess / fmodProcessMicData) here -- these are file-local in libunity, so
 * RegisterNatives is the only place their addresses are exposed. Capture them so
 * a native playback thread can pull PCM from FMOD (the Java run() loop never runs
 * because we have no JVM). */
typedef struct { const char *name; const char *sig; void *fn; } JNINativeMethod_;
void *g_fmod_getinfo = 0, *g_fmod_process = 0, *g_fmod_micdata = 0;
static juint j_RegisterNatives(void *env, void *cls, void *methods, int n) {
  (void)env;
  const char *cn = class_name_of(cls);
  const JNINativeMethod_ *m = methods;
  int is_fmod = name_has(cn, "fmod") || name_has(cn, "FMOD");
  debugPrintf("[jni] RegisterNatives %s (%d methods)%s\n", cn, n, is_fmod ? "  <-- fmod" : "");
  if (m && name_has(cn, "unity3d/player/UnityPlayer")) {
    for (int i = 0; i < n; i++) {
      if (!m[i].name) continue;
      if (!strcmp(m[i].name, "nativeSetInputString"))    g_u_setInputString  = m[i].fn;
      else if (!strcmp(m[i].name, "nativeSetInputSelection")) g_u_setInputSel = m[i].fn;
      else if (!strcmp(m[i].name, "nativeSoftInputClosed"))   g_u_softClosed  = m[i].fn;
      else if (!strcmp(m[i].name, "nativeSoftInputCanceled")) g_u_softCancel  = m[i].fn;
      else if (!strcmp(m[i].name, "nativeSetKeyboardIsVisible")) g_u_kbdVisible = m[i].fn;
    }
    debugPrintf("[kbd] captured Unity soft-input natives: str=%p sel=%p closed=%p cancel=%p vis=%p\n",
                g_u_setInputString, g_u_setInputSel, g_u_softClosed,
                g_u_softCancel, g_u_kbdVisible);
  }
  if (m) {   /* dump the whole table once per class: the keyboard callback is in here */
    static unsigned dumped;
    for (int i = 0; i < n && dumped < 200; i++, dumped++)
      debugPrintf("[natives] %s.%s %s -> %p\n", cn,
                  m[i].name ? m[i].name : "?", m[i].sig ? m[i].sig : "?", m[i].fn);
  }
  if (name_has(cn, "ReflectionHelper") && m) {
    for (int i = 0; i < n; i++)
      if (m[i].name && !strcmp(m[i].name, "nativeProxyInvoke"))
        g_native_proxy_invoke = (native_proxy_invoke_fn)m[i].fn;
    if (g_native_proxy_invoke)
      debugPrintf("[jni] captured ReflectionHelper.nativeProxyInvoke=%p "
                  "(GCHandle proxy dispatch)\n", (void *)g_native_proxy_invoke);
  }
  if ((name_has(cn, "jnibridge") || name_has(cn, "JNIBridge")) && m) {
    for (int i = 0; i < n; i++) if (m[i].name && name_has(m[i].name, "invoke")) g_jnibridge_invoke = (jnibridge_invoke_fn)m[i].fn;
    debugPrintf("[jni] captured JNIBridge invoke=%p\n", (void *)g_jnibridge_invoke);
  }
  /* Build #128: the class-name gate above misses this game's registration.
   * Unity registers JNIBridge's natives with a jclass our fake labels
   * "java/lang/Object" (the class reaches RegisterNatives by a route whose
   * name collapses in our intern table), so g_jnibridge_invoke stayed NULL
   * for the whole boot and EVERY proxy_invoke silently no-oped -- including
   * handler_deliver_message for the Choreographer factory's Handler$Callback:
   * Message.sendToTarget posted the callback to the run queue, the drain
   * thread resolved handleMessage, and proxy_invoke then returned without
   * calling anything, so the factory constructor's wait (the frame-2 stall)
   * never completed. The method signature is unique across every table the
   * game registers, so match on it directly, class label notwithstanding,
   * and say so in the log. */
  if (!g_jnibridge_invoke && m) {
    for (int i = 0; i < n; i++)
      if (m[i].name && m[i].sig && !strcmp(m[i].name, "invoke") &&
          !strcmp(m[i].sig, "(JLjava/lang/Class;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;")) {
        g_jnibridge_invoke = (jnibridge_invoke_fn)m[i].fn;
        debugPrintf("[jni128] captured JNIBridge invoke=%p via signature match "
                    "(registered under class label '%s')\n", m[i].fn, cn);
      }
  }
  if (is_fmod && m) {
    for (int i = 0; i < n; i++) {
      debugPrintf("[jni]   %s %s -> %p\n",
                  m[i].name ? m[i].name : "?", m[i].sig ? m[i].sig : "?", m[i].fn);
      if (!m[i].name) continue;
      if      (!strcmp(m[i].name, "fmodGetInfo"))        g_fmod_getinfo = m[i].fn;
      else if (!strcmp(m[i].name, "fmodProcess"))        g_fmod_process = m[i].fn;
      else if (!strcmp(m[i].name, "fmodProcessMicData")) g_fmod_micdata = m[i].fn;
    }
    debugPrintf("[fmod] captured getInfo=%p process=%p micData=%p\n",
                g_fmod_getinfo, g_fmod_process, g_fmod_micdata);
  }
  return 0;
}
static juint j_GetJavaVM(void *env, void **vm) { (void)env; *vm = fake_vm; return JNI_OK; }
/* Build #131: real exception surface. Slots 13 (Throw) and 14 (ThrowNew)
 * were UNIMPL stubs and ExceptionCheck always answered 0, so a failure the
 * engine tried to report during a proxy invoke disappeared without a trace
 * (test #130: one ThrowNew after every single invoke, including the
 * Choreographer handleMessage delivery). Record class + message, log
 * them, and answer the check/occurred/clear queries per the JNI spec. */
static juint j_ThrowNew(void *env, void *cls, const char *msg) {
  (void)env;
  const char *cn = cls ? class_name_of(cls) : NULL;
  snprintf(g_pend_exc_cls, sizeof g_pend_exc_cls, "%s", (cn && cn[0]) ? cn : "?");
  snprintf(g_pend_exc_msg, sizeof g_pend_exc_msg, "%s", msg ? msg : "");
  g_pend_exc = 1;
  /* Build #132: remember the Throwable for ExceptionOccurred. Pooled by
   * label, so repeated ThrowNew of the same class keeps one identity. */
  g_pend_exc_obj = jni_make_object(g_pend_exc_cls);
  debugPrintf("[jni131] ThrowNew class=%s msg=%s\n", g_pend_exc_cls, g_pend_exc_msg);
  return 0;
}
static juint j_Throw(void *env, void *thr) {
  (void)env;
  snprintf(g_pend_exc_cls, sizeof g_pend_exc_cls, "%s", "(thrown object)");
  snprintf(g_pend_exc_msg, sizeof g_pend_exc_msg, "%s", "");
  g_pend_exc = 1;
  g_pend_exc_obj = thr;   /* Build #132: Occurred returns this very object */
  debugPrintf("[jni131] Throw thr=%p\n", thr);
  return 0;
}
static juint j_ExceptionCheck(void *env) {
  (void)env;
  /* Build #132: name the consumer when the answer is yes (first 32) -- the
   * return address identifies which engine code acts on a pending
   * exception, which is exactly what test #131 could not show. */
  if (g_pend_exc) {
    static __thread int chk_logged = 0;
    if (chk_logged < 32) { chk_logged++;
      debugPrintf("[jni132] ExceptionCheck -> 1 (%s: %s) caller=%p\n",
                  g_pend_exc_cls, g_pend_exc_msg, __builtin_return_address(0)); }
  }
  return g_pend_exc ? 1 : 0;
}
static void *j_ExceptionOccurred(void *env) {
  (void)env;
  if (!g_pend_exc) return NULL;
  static __thread int occ_logged = 0;
  if (occ_logged < 32) { occ_logged++;
    debugPrintf("[jni132] ExceptionOccurred -> %p (%s: %s)\n",
                g_pend_exc_obj, g_pend_exc_cls, g_pend_exc_msg); }
  /* The recorded thrown object; a pooled Throwable only as a fallback if a
   * pending flag was ever set without one. */
  return g_pend_exc_obj ? g_pend_exc_obj : jni_make_object("java/lang/Throwable");
}
static void j_ExceptionClear(void *env) {
  (void)env;
  if (g_pend_exc) debugPrintf("[jni131] ExceptionClear (was %s: %s)\n", g_pend_exc_cls, g_pend_exc_msg);
  g_pend_exc = 0;
  g_pend_exc_obj = 0;
}
static void j_ExceptionDescribe(void *env) {
  (void)env;
  debugPrintf("[jni131] ExceptionDescribe: %s: %s\n", g_pend_exc_cls, g_pend_exc_msg);
}
static void j_void1(void *env) { (void)env; }

// ---------------------------------------------------------------------------
// FMOD native-audio pump
// ---------------------------------------------------------------------------
// fmodProcess(env, this, ByteBuffer) renders one fixed-size FMOD mixer block
// (size comes from the output singleton set up at start(), NOT from the buffer
// capacity) straight into env->GetDirectBufferAddress(ByteBuffer), then returns
// 0. We have no JVM, so the Java FMODAudioDevice.run() loop never calls it --
// this native thread does instead, and pushes the PCM to the SDL sink.
//
// The only JNIEnv entry fmodProcess uses is GetDirectBufferAddress (slot 230);
// fmodGetInfo(which) uses none. So the shim only has to hand back our staging
// buffer and feed the captured function pointers a non-NULL `this`/buffer token.

#define FMOD_STAGING_BYTES (64 * 1024)   // generous: must exceed one mixer block
static unsigned char g_fmod_staging[FMOD_STAGING_BYTES];
static int  g_fmod_bb_token   = 0;       // stand-in jobject for the ByteBuffer
static int  g_fmod_this_token = 0;       // stand-in jobject for `this`
static int  g_fmod_started    = 0;

typedef int (*fmod_getinfo_fn)(void *env, void *thiz, int which);
typedef int (*fmod_process_fn)(void *env, void *thiz, void *bytebuffer);

// slot 230: every ByteBuffer we ever pass is our own staging buffer.
static void *j_GetDirectBufferAddress(void *env, void *buf) {
  (void)env; (void)buf; return g_fmod_staging;
}
// slot 231 (defensive -- the disasm shows fmodProcess never calls it).
static long j_GetDirectBufferCapacity(void *env, void *buf) {
  (void)env; (void)buf; return (long)FMOD_STAGING_BYTES;
}

// Discover how many bytes fmodProcess actually wrote, once, by sentinel-fill.
// Silence (0x0000) still differs from the 0xCD fill, so a silent first block is
// detected correctly.
static int probe_block_bytes(fmod_process_fn process, int frame_bytes) {
  memset(g_fmod_staging, 0xCD, FMOD_STAGING_BYTES);
  process(fake_env, &g_fmod_this_token, &g_fmod_bb_token);
  int last = -1;
  for (int i = FMOD_STAGING_BYTES - 1; i >= 0; i--) {
    if (g_fmod_staging[i] != 0xCD) { last = i; break; }
  }
  if (last < 0) return 0;
  int bytes = last + 1;
  if (frame_bytes > 0)                    // round up to a whole frame
    bytes = ((bytes + frame_bytes - 1) / frame_bytes) * frame_bytes;
  if (bytes > FMOD_STAGING_BYTES) bytes = FMOD_STAGING_BYTES;
  return bytes;
}

static int16_t block_peak(int bytes) {
  const int16_t *s = (const int16_t *)g_fmod_staging;
  int n = bytes / 2; int16_t peak = 0;
  for (int i = 0; i < n; i++) {
    int16_t v = s[i] < 0 ? (int16_t)-s[i] : s[i];
    if (v > peak) peak = v;
  }
  return peak;
}

static void *fmod_audio_thread(void *arg) {
  (void)arg;
  fmod_getinfo_fn getinfo = (fmod_getinfo_fn)g_fmod_getinfo;
  fmod_process_fn process = (fmod_process_fn)g_fmod_process;
  if (!process) { debugPrintf("[fmod] pump: no process ptr, abort\n"); return NULL; }

  int rate = 48000, channels = 2;
  if (getinfo) {
    int r = getinfo(fake_env, &g_fmod_this_token, 0);
    int c = getinfo(fake_env, &g_fmod_this_token, 1);
    debugPrintf("[fmod] getInfo: [0]=%d [1]=%d [2]=%d [3]=%d [4]=%d\n",
                r, c, getinfo(fake_env, &g_fmod_this_token, 2),
                getinfo(fake_env, &g_fmod_this_token, 3),
                getinfo(fake_env, &g_fmod_this_token, 4));
    if (r >= 8000 && r <= 192000) rate = r;
    if (c == 1 || c == 2 || c == 6) channels = c;
  }
  const int frame_bytes = channels * 2; // S16

  // CRITICAL: start() fires before Unity's render loop has driven a single
  // System::update(), so the FMOD mixer's DSP buffers aren't allocated yet --
  // calling fmodProcess now faults (null deref deep in the mix/copy path). Wait
  // for the engine to tick a batch of frames (each drives a System::update that
  // finalizes the mixer) before the first call. A faulting call can't be caught
  // (no working SEH here), so this warmup is the only protection.
  extern uint32_t port_frame_count(void);
  #define FMOD_WARMUP_FRAMES 120u
  uint32_t f0 = port_frame_count();
  debugPrintf("[fmod] warmup: waiting %u frames (start frame=%u)\n", FMOD_WARMUP_FRAMES, f0);
  for (int guard = 0; guard < 1500; guard++) {            // ~15s hard cap
    if (port_frame_count() - f0 >= FMOD_WARMUP_FRAMES) break;
    svcSleepThread(10000000ULL);                          // 10 ms
  }
  debugPrintf("[fmod] warmup done at frame=%u, probing\n", port_frame_count());

  // start() may still be wiring the FMOD output singleton; fmodProcess writes
  // nothing until it's live. Retry the probe briefly before giving up.
  int block = 0;
  for (int tries = 0; tries < 100 && block <= 0; tries++) {
    block = probe_block_bytes(process, frame_bytes);
    if (block <= 0) svcSleepThread(10000000ULL); // 10 ms
  }
  debugPrintf("[fmod] pump start: %d Hz, %d ch, block=%d bytes (%d frames)\n",
              rate, channels, block, block / (frame_bytes ? frame_bytes : 1));
  if (block <= 0) {
    debugPrintf("[fmod] pump: fmodProcess wrote nothing after retries, abort\n");
    return NULL;
  }

  int dev_rate = audio_fmod_open(rate, channels);
  if (!dev_rate) { debugPrintf("[fmod] pump: device open failed, abort\n"); return NULL; }

  // pace to realtime via the device queue; target ~4 blocks buffered.
  const uint32_t hi = (uint32_t)block * 6;
  const uint32_t lo = (uint32_t)block * 3;
  long iters = 0;
  for (;;) {
    while (audio_fmod_queued() > hi)
      svcSleepThread(2000000ULL); // 2 ms
    // refill toward the low watermark
    do {
      process(fake_env, &g_fmod_this_token, &g_fmod_bb_token);
      /* NO movie-audio mixing here. The ending clip's PCM already reaches the
       * speakers through opensles.c: the decode thread queues it and the SDL
       * device callback mixes it into the same accumulator as the engine's
       * OpenSL players. Adding a second drain here would split the ring between
       * two threads and play the clip garbled and short. See the comment on
       * os_video_mix_audio in os_video.c. */
      uint32_t q = audio_fmod_write(g_fmod_staging, block);
      if (iters < 4) {
        debugPrintf("[fmod] block %ld: peak=%d queued=%u\n",
                    iters, (int)block_peak(block), q);
      }
      iters++;
      if (q > hi) break;
    } while (audio_fmod_queued() < lo);
    svcSleepThread(2000000ULL); // 2 ms
  }
  return NULL;
}

// Called from dispatch_void when FMODAudioDevice.start() fires (pointers are
// already captured by then -- RegisterNatives precedes start()).
void fmod_audio_start(void) {
  if (g_fmod_started) return;
  if (!g_fmod_process) { debugPrintf("[fmod] start(): process ptr not captured yet\n"); return; }
  g_fmod_started = 1;
  pthread_t th;
  if (pthread_create(&th, NULL, fmod_audio_thread, NULL) != 0) {
    debugPrintf("[fmod] pthread_create failed\n");
    g_fmod_started = 0;
    return;
  }
  pthread_detach(th);
  debugPrintf("[fmod] native playback thread launched\n");
}

// ---------------------------------------------------------------------------
// table assembly (indices per the JNI specification)
// ---------------------------------------------------------------------------

static void *env_table[233];
static void **env_table_ptr = env_table;
/* ZOOKEEPER DX port: accessors so unity_jni.c/unity_input.c can read into the
 * (otherwise static) FakeString / FakePriArray without duplicating the structs. */
void *jni_bytearray_data(void *arr, int *len_out) {
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR) { if (len_out) *len_out = a->len; return a->data; }
  if (len_out) *len_out = 0;
  return NULL;
}
const char *jni_string_utf(void *jstr) {
  FakeString *s = jstr;
  return (jni_ptr_sane(s) && s->tag == TAG_STRING) ? s->utf : "";
}

void *fake_env = &env_table_ptr;

static juint vm_DestroyJavaVM(void *vm) { (void)vm; return JNI_OK; }
static juint vm_AttachCurrentThread(void *vm, void **env, void *args) {
  (void)vm; (void)args; if (env) *env = fake_env; return JNI_OK;
}
static juint vm_DetachCurrentThread(void *vm) { (void)vm; return JNI_OK; }
static juint vm_GetEnv(void *vm, void **env, int version) {
  (void)vm; (void)version; if (env) *env = fake_env; return JNI_OK;
}
static void *vm_table[8];
static void **vm_table_ptr = vm_table;
void *fake_vm = &vm_table_ptr;

void jni_init(void) {
  mutexInit(&locals_lock);

  jni_fill_unimpl(env_table); // indexed stubs: log the exact unimplemented slot

  env_table[4]   = (void *)j_GetVersion;
  env_table[6]   = (void *)j_FindClass;
  env_table[7]   = (void *)j_FromReflectedMethod;    // was UNIMPL (proxy bind)
  env_table[8]   = (void *)j_FromReflectedField;
  env_table[9]   = (void *)j_ToReflectedMethod;
  env_table[12]  = (void *)j_ToReflectedField;
  env_table[13]  = (void *)j_Throw; // Build #131: was UNIMPL
  env_table[14]  = (void *)j_ThrowNew; // Build #131: was UNIMPL
  env_table[15]  = (void *)j_ExceptionOccurred;
  env_table[16]  = (void *)j_ExceptionDescribe; // Build #131: was j_void1
  env_table[17]  = (void *)j_ExceptionClear; // Build #131: was j_void1
  env_table[19]  = (void *)j_PushLocalFrame;
  env_table[20]  = (void *)j_PopLocalFrame;
  env_table[21]  = (void *)j_NewGlobalRef;
  env_table[22]  = (void *)j_DeleteGlobalRef;
  env_table[23]  = (void *)j_DeleteLocalRef;
  env_table[24]  = (void *)j_IsSameObject;
  env_table[25]  = (void *)j_NewLocalRef;
  env_table[26]  = (void *)j_EnsureLocalCapacity;
  env_table[28]  = (void *)j_NewObject;
  env_table[29]  = (void *)j_NewObjectV;
  env_table[31]  = (void *)j_GetObjectClass;
  env_table[32]  = (void *)j_IsInstanceOf;
  env_table[33]  = (void *)j_GetMethodID;
  env_table[34]  = (void *)j_CallObjectMethod;
  env_table[35]  = (void *)j_CallObjectMethodV;
  env_table[37]  = (void *)j_CallBooleanMethod;
  env_table[38]  = (void *)j_CallBooleanMethodV;
  env_table[49]  = (void *)j_CallIntMethod;
  env_table[50]  = (void *)j_CallIntMethodV;
  env_table[52]  = (void *)j_CallLongMethod;
  env_table[53]  = (void *)j_CallLongMethodV;
  env_table[55]  = (void *)j_CallFloatMethod;
  env_table[56]  = (void *)j_CallFloatMethodV;
  env_table[61]  = (void *)j_CallVoidMethod;
  env_table[62]  = (void *)j_CallVoidMethodV;
  // "A" (jvalue[]) variants -- instance
  env_table[30]  = (void *)j_NewObjectA;
  env_table[36]  = (void *)j_CallObjectMethodA;
  env_table[39]  = (void *)j_CallBooleanMethodA;
  env_table[51]  = (void *)j_CallIntMethodA;
  env_table[54]  = (void *)j_CallLongMethodA;
  env_table[57]  = (void *)j_CallFloatMethodA;
  env_table[63]  = (void *)j_CallVoidMethodA;
  env_table[64]  = (void *)j_CallNonvirtualObjectMethod;    // was UNIMPL
  env_table[65]  = (void *)j_CallNonvirtualObjectMethodV;   // was UNIMPL slot 65 (PAD path)
  env_table[66]  = (void *)j_CallNonvirtualObjectMethodA;   // was UNIMPL
  env_table[94]  = (void *)j_GetFieldID;
  env_table[95]  = (void *)j_GetObjectField;
  env_table[96]  = (void *)j_GetBooleanField;        // GetBooleanField
  env_table[97]  = (void *)j_GetIntField;            // GetByteField   (returns in w0)
  env_table[98]  = (void *)j_GetIntField;            // GetCharField   (returns in w0)
  env_table[99]  = (void *)j_GetIntField;            // GetShortField  (returns in w0)
  env_table[100] = (void *)j_GetIntField;
  env_table[101] = (void *)j_GetLongField;           // GetLongField
  env_table[102] = (void *)j_GetFloatField;          // GetFloatField
  env_table[103] = (void *)j_GetDoubleField;         // GetDoubleField (returns in d0)
  env_table[104] = (void *)j_SetObjectField;
  env_table[105] = (void *)j_SetIntField;            // SetBooleanField
  env_table[106] = (void *)j_SetIntField;            // SetByteField
  env_table[107] = (void *)j_SetIntField;            // SetCharField
  env_table[108] = (void *)j_SetIntField;            // SetShortField
  env_table[109] = (void *)j_SetIntField;
  env_table[110] = (void *)j_SetLongField;
  env_table[111] = (void *)j_SetFloatField;
  env_table[112] = (void *)j_SetDoubleField;
  env_table[113] = (void *)j_GetStaticMethodID;
  env_table[114] = (void *)j_CallStaticObjectMethod;
  env_table[115] = (void *)j_CallStaticObjectMethodV;
  env_table[117] = (void *)j_CallStaticBooleanMethod;
  env_table[118] = (void *)j_CallStaticBooleanMethodV;
  env_table[129] = (void *)j_CallStaticIntMethod;
  env_table[130] = (void *)j_CallStaticIntMethodV;
  env_table[132] = (void *)j_CallStaticLongMethod;
  env_table[133] = (void *)j_CallStaticLongMethodV;
  env_table[135] = (void *)j_CallStaticFloatMethod;
  env_table[136] = (void *)j_CallStaticFloatMethodV;
  env_table[141] = (void *)j_CallStaticVoidMethod;
  env_table[142] = (void *)j_CallStaticVoidMethodV;
  // "A" (jvalue[]) variants -- static (SWIG / AndroidJavaObject.CallStatic<T>)
  env_table[116] = (void *)j_CallStaticObjectMethodA;
  env_table[119] = (void *)j_CallStaticBooleanMethodA;
  env_table[131] = (void *)j_CallStaticIntMethodA;
  env_table[134] = (void *)j_CallStaticLongMethodA;
  env_table[137] = (void *)j_CallStaticFloatMethodA;
  env_table[143] = (void *)j_CallStaticVoidMethodA;
  env_table[144] = (void *)j_GetStaticFieldID;         // GetStaticFieldID
  env_table[145] = (void *)j_GetObjectField;         // GetStaticObjectField
  env_table[146] = (void *)j_GetBooleanField;        // GetStaticBooleanField
  env_table[147] = (void *)j_GetIntField;            // GetStaticByteField
  env_table[148] = (void *)j_GetIntField;            // GetStaticCharField
  env_table[149] = (void *)j_GetIntField;            // GetStaticShortField
  env_table[150] = (void *)j_GetIntField;            // GetStaticIntField
  env_table[151] = (void *)j_GetLongField;           // GetStaticLongField
  env_table[152] = (void *)j_GetFloatField;          // GetStaticFloatField
  env_table[153] = (void *)j_GetDoubleField;         // GetStaticDoubleField (d0)
  env_table[154] = (void *)j_SetStaticObjectField;
  env_table[155] = (void *)j_SetStaticIntField;       // SetStaticBooleanField
  env_table[156] = (void *)j_SetStaticIntField;       // SetStaticByteField
  env_table[157] = (void *)j_SetStaticIntField;       // SetStaticCharField
  env_table[158] = (void *)j_SetStaticIntField;       // SetStaticShortField
  env_table[159] = (void *)j_SetStaticIntField;
  env_table[160] = (void *)j_SetStaticLongField;
  env_table[161] = (void *)j_SetStaticFloatField;
  env_table[162] = (void *)j_SetStaticDoubleField;
  env_table[163] = (void *)j_NewString;
  env_table[164] = (void *)j_GetStringLength;
  env_table[165] = (void *)j_GetStringChars;      /* was UNIMPL: managed string marshalling */
  env_table[166] = (void *)j_ReleaseStringChars;  /* was UNIMPL: pairs with 165 */
  env_table[167] = (void *)j_NewStringUTF;
  env_table[168] = (void *)j_GetStringUTFLength;
  env_table[169] = (void *)j_GetStringUTFChars;
  env_table[170] = (void *)j_ReleaseStringUTFChars;
  env_table[171] = (void *)j_GetArrayLength;
  env_table[172] = (void *)j_NewObjectArray;
  env_table[173] = (void *)j_GetObjectArrayElement;
  env_table[174] = (void *)j_SetObjectArrayElement;
  env_table[175] = (void *)j_NewBooleanArray;  /* [aud144] was UNIMPL */
  env_table[176] = (void *)j_NewByteArray;
  env_table[177] = (void *)j_NewCharArray;     /* [aud144] was UNIMPL */
  env_table[178] = (void *)j_NewShortArray;    /* [aud144] FMOD's PCM buffer (test #143) */
  env_table[179] = (void *)j_NewIntArray;
  env_table[180] = (void *)j_NewLongArray;     /* [aud144] was UNIMPL */
  env_table[181] = (void *)j_NewFloatArray;
  env_table[182] = (void *)j_NewDoubleArray;   /* [aud144] was UNIMPL */
  for (int i = 183; i <= 190; i++) env_table[i] = (void *)j_GetPriArrayElements;
  for (int i = 191; i <= 198; i++) env_table[i] = (void *)j_ReleasePriArrayElements;
  for (int i = 199; i <= 206; i++) env_table[i] = (void *)j_GetPriArrayRegion;
  for (int i = 207; i <= 214; i++) env_table[i] = (void *)j_SetPriArrayRegion;
  env_table[215] = (void *)j_RegisterNatives;
  env_table[219] = (void *)j_GetJavaVM;
  env_table[220] = (void *)j_GetStringRegion;
  env_table[221] = (void *)j_GetStringUTFRegion; // engine reads every string via this
  env_table[222] = (void *)j_GetPriArrayElements;     // GetPrimitiveArrayCritical
  env_table[223] = (void *)j_ReleasePriArrayElements; // ReleasePrimitiveArrayCritical
  /* GetStringCritical/ReleaseStringCritical are the same UTF-16 contract as
   * 165/166 -- same signatures, and a copy is a legal implementation. Wiring
   * them to the same code closes the identical failure mode on the alternate
   * path some marshalling routines take. */
  env_table[224] = (void *)j_GetStringChars;          // GetStringCritical
  env_table[225] = (void *)j_ReleaseStringChars;      // ReleaseStringCritical
  env_table[226] = (void *)j_NewGlobalRef;            // NewWeakGlobalRef
  env_table[227] = (void *)j_DeleteGlobalRef;         // DeleteWeakGlobalRef
  env_table[228] = (void *)j_ExceptionCheck;
  env_table[230] = (void *)j_GetDirectBufferAddress;  // fmodProcess drains via this
  env_table[231] = (void *)j_GetDirectBufferCapacity; // defensive (unused by fmodProcess)

  vm_table[3] = (void *)vm_DestroyJavaVM;
  vm_table[4] = (void *)vm_AttachCurrentThread;
  vm_table[5] = (void *)vm_DetachCurrentThread;
  vm_table[6] = (void *)vm_GetEnv;
  vm_table[7] = (void *)vm_AttachCurrentThread; // AttachCurrentThreadAsDaemon
}
