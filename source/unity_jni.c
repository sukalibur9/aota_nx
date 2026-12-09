/* unity_jni.c -- real handlers for ZOOKEEPER DX's IMPLEMENT classes.
 * Style/idioms follow cr3_nx's jni_fake.c. See unity_jni.h for how it plugs in.
 *
 * NOT compile-tested (no devkitA64 here). Method names/signatures are the
 * standard Android framework API, so they're concrete; the spots that need
 * checking on hardware are marked CHECK. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "config.h"   /* GAME_PACKAGE, GAME_FOLDER */
#include "asset_pack.h"  /* assets live in the pack after first boot */
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#include "unity_jni.h"
#include "util.h"

/* FakeID layout we read (must match jni_fake.c). Only the char[] fields. */
struct FakeID { uint32_t tag; char cls[96]; char name[64]; char sig[160]; };

extern int screen_width, screen_height;   /* real panel size (config.c) */
#define SCREEN_W_HANDHELD 720   /* fbstub45 PORTRAIT (stable) */
#define SCREEN_H_HANDHELD 1280
#define SCREEN_W_DOCKED   1080
#define SCREEN_H_DOCKED   1920
#define REFRESH_HZ        60

static char g_root[192];            /* e.g. /switch/aota                  */
static char g_assets[208];          /* g_root "/assets"                      */

static int  has(const char *s, const char *sub){ return strstr(s,sub)!=NULL; }
static int  ret_is(const char *sig,const char *t){ const char*p=strchr(sig,')'); return p && strstr(p+1,t)==p+1; }

/* --------------------------------------------------------------------------
 * stateful handle objects (streams / fds / prefs) -- jni_fake's objects are
 * label-only, so we carry our own. Opaque to the engine; recovered via recv.
 * -------------------------------------------------------------------------- */
enum { UJ_TAG = 0x554a4831 /*'UJH1'*/ };
enum { UJ_INPUTSTREAM, UJ_AFD, UJ_FD, UJ_PREFS, UJ_EDITOR, UJ_GENERIC,
       UJ_MAP, UJ_SET, UJ_ITER, UJ_ENTRY, UJ_BOXED, UJ_SCANNER };

typedef struct {
  uint32_t tag; int kind;
  FILE *fp;                 /* InputStream                                  */
  int   fd;                 /* AFD / FD                                     */
  long  off, len;           /* AFD region                                  */
  int   idx;                /* UJ_ITER cursor / UJ_ENTRY kv index           */
  char  btype;              /* UJ_BOXED: 'I' int 'L' long 'B' bool 'F' float*/
  long long bival;          /* UJ_BOXED int/long/bool payload               */
  double bfval;             /* UJ_BOXED float payload                       */
  void *src;                /* UJ_SCANNER: backing InputStream handle       */
} UHandle;

static UHandle *uh_new(int kind){
  UHandle *h = calloc(1,sizeof *h);
  h->tag = UJ_TAG; h->kind = kind; h->fd = -1; return h;
}

/* java.util.Scanner over an InputStream.
 *
 * WHY THIS EXISTS. Unity reads assets/bin/Data/boot.config on Android through
 * the Java API, not through libc:
 *
 *     getAssets().open("bin/Data/boot.config")     -> InputStream
 *     new Scanner(stream, "UTF-8").useDelimiter("\\A").next()
 *
 * Scanner was not implemented anywhere in this port, so `useDelimiter` returned
 * Ljava/util/Scanner; -> fell through act_object -> NULL, and `next()` returned
 * the generic "" fallback. The engine therefore booted with an EMPTY
 * boot.config on every run. The tell in debug.log is Unity looking up
 * java/util/NoSuchElementException immediately after the next() method id --
 * that is the exception Scanner.next() throws when the input is empty, and
 * Unity only reaches for it on the failure path.
 *
 * The `\A` delimiter idiom means "one token = the entire stream", which is why
 * next() below simply returns everything remaining. That is exact for this
 * call site. A Scanner used for real tokenising would need actual delimiter
 * handling -- if one ever shows up, the [jni] UNMATCHED log will name it.
 *
 * The handle borrows the InputStream's FILE* rather than reopening, so reads
 * advance the shared stream exactly as Java's does. */
static int is_uh(void *p,int kind);   /* defined below */
void *unity_make_scanner(void *inputstream){
  UHandle *src = inputstream;
  UHandle *h = uh_new(UJ_SCANNER);
  h->src = (is_uh(src,UJ_INPUTSTREAM)) ? src : NULL;
  debugPrintf("[jni] new Scanner(InputStream=%p) -> %s\n", inputstream,
              h->src ? "backed" : "EMPTY (arg was not an InputStream)");
  return h;
}
/* jni_fake.c free_ref() should call this for UJ_TAG; until then streams that
 * the engine forgets to close() leak. Optional hardening, see header note. */
void unity_handle_free(void *p){
  UHandle *h = p; if (!h || h->tag!=UJ_TAG) return;
  if (h->fp) fclose(h->fp);
  if (h->fd>=0) close(h->fd);
  free(h);
}
static int is_uh(void *p,int kind){ UHandle*h=p; return h && h->tag==UJ_TAG && h->kind==kind; }

/* --------------------------------------------------------------------------
 * asset path: AssetManager.open("bin/Data/x") -> g_root/assets/bin/Data/x
 * (the engine's *direct* fopen of the data path is handled separately by the
 *  libc_shim fopen redirect + the Context path getters below.)
 * -------------------------------------------------------------------------- */
static void asset_path(char *out,size_t n,const char *name){
  while (name && (name[0]=='/' )) name++;
  snprintf(out,n,"%s/%s",g_assets,name?name:"");
}

/* Path handed to *managed* code (persistentDataPath / dataPath via the Context
 * getters below). It must be Unix-rooted ("/switch/aota"): Mono/IL2CPP on
 * Android uses Unix path rules where ":" is NOT a root marker, so a "sdmc:/..."
 * path is treated as *relative* and Path.Combine() concatenates it after a
 * relative asset path -> "assets/bin/Data/sdmc:/switch/<game>". newlib then
 * sees the embedded "sdmc:" mid-path, mis-parses the device, and null-derefs
 * (Data Abort at the devoptab mkdir_r slot, +0x68). Stripping the device prefix
 * fixes this; newlib still resolves the device-less absolute path via the
 * default device (sdmc), set by our boot chdir, so file I/O is unaffected. Our
 * internal g_root/g_assets keep the explicit "sdmc:" prefix. */
static const char *managed_root(void){
  const char *c = strchr(g_root, ':');
  return (c && c[1] == '/') ? c + 1 : g_root;
}

/* ==========================================================================
 * SharedPreferences  (Unity PlayerPrefs == save data)  -> g_root/prefs.kv
 * flat "type\tkey\tvalue" lines; value url-ish escaped on tab/newline.
 * ========================================================================== */
typedef struct { char type; char *key; char *val; } KV;
static KV   *g_kv = NULL; static int g_kv_n=0, g_kv_cap=0; static int g_kv_dirty=0;

static char *prefs_file(char *buf,size_t n){ snprintf(buf,n,"%s/prefs.kv",g_root); return buf; }

static void kv_set(char type,const char*key,const char*val){
  for (int i=0;i<g_kv_n;i++) if(!strcmp(g_kv[i].key,key)){
    g_kv[i].type=type; free(g_kv[i].val); g_kv[i].val=strdup(val); g_kv_dirty=1; return; }
  if (g_kv_n==g_kv_cap){ g_kv_cap=g_kv_cap?g_kv_cap*2:32; g_kv=realloc(g_kv,g_kv_cap*sizeof(KV)); }
  g_kv[g_kv_n].type=type; g_kv[g_kv_n].key=strdup(key); g_kv[g_kv_n].val=strdup(val);
  g_kv_n++; g_kv_dirty=1;
}
static KV *kv_get(const char*key){ for(int i=0;i<g_kv_n;i++) if(!strcmp(g_kv[i].key,key)) return &g_kv[i]; return NULL; }
static void kv_remove(const char*key){
  for(int i=0;i<g_kv_n;i++) if(!strcmp(g_kv[i].key,key)){
    free(g_kv[i].key);free(g_kv[i].val); g_kv[i]=g_kv[--g_kv_n]; g_kv_dirty=1; return; }
}
static void kv_clear(void){ for(int i=0;i<g_kv_n;i++){free(g_kv[i].key);free(g_kv[i].val);} g_kv_n=0; g_kv_dirty=1; }

static void esc(FILE*f,const char*s){ for(;*s;s++){ if(*s=='\\'||*s=='\t'||*s=='\n'){fputc('\\',f);
  fputc(*s=='\t'?'t':*s=='\n'?'n':'\\',f);} else fputc(*s,f);} }
static char *unesc(char*s){ char*o=s,*w=s; for(;*o;o++){ if(*o=='\\'&&o[1]){o++;
  *w++=(*o=='t')?'\t':(*o=='n')?'\n':*o;} else *w++=*o;} *w=0; return s; }

static void prefs_load(void){
  char p[256]; FILE*f=fopen(prefs_file(p,sizeof p),"rb");
  if(!f){ debugPrintf("[prefs] load: no save file at %s (errno=%d)\n", p, errno); return; }
  char line[2048];
  while (fgets(line,sizeof line,f)){
    char *nl=strchr(line,'\n'); if(nl)*nl=0;
    if(!line[0]) continue;
    char type=line[0]; char *k=line+2;            /* "T\tkey\tval"          */
    char *t1=strchr(k,'\t'); if(!t1) continue; *t1=0; char*v=t1+1;
    kv_set(type, unesc(k), unesc(v));
  }
  fclose(f); g_kv_dirty=0;
  debugPrintf("[prefs] load: %d entries from %s\n", g_kv_n, p);
}
static void prefs_flush(void){
  if(!g_kv_dirty){ debugPrintf("[prefs] flush: nothing dirty (%d entries)\n", g_kv_n); return; }
  char p[256]; FILE*f=fopen(prefs_file(p,sizeof p),"wb");
  if(!f){ debugPrintf("[prefs] flush FAILED: fopen(%s,wb) errno=%d\n", p, errno); return; }
  for(int i=0;i<g_kv_n;i++){ fputc(g_kv[i].type,f); fputc('\t',f);
    esc(f,g_kv[i].key); fputc('\t',f); esc(f,g_kv[i].val); fputc('\n',f); }
  fclose(f); g_kv_dirty=0;
  debugPrintf("[prefs] flush: wrote %d entries to %s\n", g_kv_n, p);
}

/* ==========================================================================
 * getAll() boxed values: turn a stored KV into the Java object Unity expects.
 * Strings come back as a native FakeString (Unity reads them via
 * GetStringUTFChars); primitives come back as our UJ_BOXED handle, which
 * jni_fake.c recognises by receiver for IsInstanceOf + intValue/longValue/
 * booleanValue/floatValue. Type char matches kv_set(): S/I/L/B/F.
 * ========================================================================== */
static void *uh_box_from_kv(const KV *kv){
  if (!kv) return jni_make_string("");
  switch (kv->type){
    case 'I': case 'L': case 'B': {
      UHandle *h = uh_new(UJ_BOXED);
      h->btype = kv->type;
      h->bival = strtoll(kv->val, NULL, 10);
      if (kv->type=='B') h->bival = (kv->val[0]=='1'||kv->val[0]=='t'||kv->val[0]=='T') ? 1 : 0;
      return h;
    }
    case 'F': {
      UHandle *h = uh_new(UJ_BOXED);
      h->btype = 'F'; h->bfval = strtod(kv->val, NULL);
      return h;
    }
    default: /* 'S' and anything else -> string */
      return jni_make_string(kv->val);
  }
}

/* Receiver-keyed accessors used by jni_fake.c (see unity_jni.h). */
int unity_is_boxed(void *p){
  UHandle *h = p; return (h && h->tag==UJ_TAG && h->kind==UJ_BOXED) ? 1 : 0;
}
uint64_t unity_boxed_int(void *p){
  UHandle *h = p; if (!unity_is_boxed(h)) return 0;
  if (h->btype=='F') return (uint64_t)(long long)h->bfval;
  return (uint64_t)h->bival;
}
float unity_boxed_float(void *p){
  UHandle *h = p; if (!unity_is_boxed(h)) return 0.0f;
  return (h->btype=='F') ? (float)h->bfval : (float)h->bival;
}
/* 1/0 if obj is one of our boxed primitives and matches/!matches clazz; -1 if
 * obj is not ours (jni_fake.c then applies its own rules). */
int unity_isinstance(void *p, const char *clazz){
  UHandle *h = p; if (!h || h->tag!=UJ_TAG || h->kind!=UJ_BOXED) return -1;
  if (!clazz) return 0;
  switch (h->btype){
    case 'I': return strstr(clazz,"Integer") ? 1 : 0;
    case 'L': return strstr(clazz,"Long")    ? 1 : 0;
    case 'F': return strstr(clazz,"Float")   ? 1 : 0;
    case 'B': return strstr(clazz,"Boolean") ? 1 : 0;
  }
  return 0;
}

/* [cfg146] Receiver-keyed routing (see unity_jni.h). UJ_BOXED is excluded:
 * jni_fake.c unboxes those itself. UJ_GENERIC is excluded: it is a plain
 * labelled stand-in with no behaviour here. */
int unity_owns_receiver(void *p){
  UHandle *h = p; if (!h || h->tag != UJ_TAG) return 0;
  switch (h->kind){
    case UJ_INPUTSTREAM: case UJ_AFD: case UJ_FD: case UJ_PREFS:
    case UJ_EDITOR: case UJ_MAP: case UJ_SET: case UJ_ITER:
    case UJ_ENTRY: case UJ_SCANNER:
      return 1;
  }
  return 0;
}
const char *unity_handle_class(void *p){
  UHandle *h = p; if (!h || h->tag != UJ_TAG) return NULL;
  switch (h->kind){
    case UJ_SCANNER:     return "java/util/Scanner";
    case UJ_INPUTSTREAM: return "java/io/InputStream";
    case UJ_AFD:         return "android/content/res/AssetFileDescriptor";
    case UJ_FD:          return "java/io/FileDescriptor";
    /* [b312] PlayerPrefs chain. Without these the handles were invisible to
     * recv_class(), so SharedPreferences.edit()/getAll() -- whose method ids
     * arrive minted against 'UnityPlayer' -- fell through to act_object and
     * returned NULL (test #311: `UNMATCHED -> null: UnityPlayer.edit()` /
     * `getAll()`). Unity's PlayerPrefs then calls methods on NULL. */
    case UJ_PREFS:       return "android/content/SharedPreferences";
    case UJ_EDITOR:      return "android/content/SharedPreferences$Editor";
    case UJ_MAP:         return "java/util/Map";
    case UJ_SET:         return "java/util/Set";
    case UJ_ITER:        return "java/util/Iterator";
    case UJ_ENTRY:       return "java/util/Map$Entry";
  }
  return NULL;
}
int unity_is_inputstream(void *p){ return is_uh(p, UJ_INPUTSTREAM); }

/* [b312] UnityPlayer.getSharedPreferences(). Called from jni_fake.c's
 * dispatch_object BEFORE its class gate: this engine mints that method id
 * against the bare label 'UnityPlayer' (log: `UNMATCHED -> null:
 * UnityPlayer.edit()`), which unity_owns_class() deliberately does not accept,
 * so the call would otherwise reach act_object and answer NULL. The handle it
 * returns is what unity_handle_class() maps to android/content/SharedPreferences,
 * so every later call on it (edit/getAll/getInt/...) routes here by receiver. */
void *unity_make_prefs(void){
  debugPrintf("[prefs] getSharedPreferences -> prefs handle (%d entries)\n", g_kv_n);
  return uh_new(UJ_PREFS);
}

/* [cfg146] boot.config memorysetup override. The engine reads
 * bin/Data/boot.config during initJni (AssetManager.open -> Scanner) and
 * takes its allocator block sizes from the memorysetup-*-allocator-block-size
 * keys (bytes). Stock Android values reserve 256 MB VirtualAllocator regions;
 * test #145 counted ~10 of them during loading — five overflowed the OC
 * windows and became indivisible 256 MB heap blocks (1280 MB), after which
 * the 102 MB libil2cpp file map failed and the engine died. Serve the file
 * with those block sizes rewritten to 64 MB, and log the stock content so
 * what the game shipped is on record. */
/* [cfg411] #410 measured the floor of the bucket trick: `[cfg146] override ...
 * -block-count: ... appended 2` was honoured, yet every reserve still came out
 * as a 256 MB block (`[mmap] 319 MB ... [OC reserve 256 MB]` six times, 0x468c/
 * 0x469c/0x46ac/0x46bc/0x46cc + one fail), i.e. 64 MB x 2 was rounded up to the
 * 256 MB minimum region. Armed windows #410 were 1344 + 192 + 128 + 128 MB and
 * five blocks (1280 MB + 63 MB over-map slack = 1343 MB) is exactly what 1344
 * can hold, so the sixth had no slot:
 *     [oc125] alloc fail #1 319 MB: w0 used 1280/1344 maxrun 64 |
 *     w1 0/192 | w2 0/128 | w3 0/128 | reserved-total 1280 committed 262
 *     [oc406] no window slot for 319 MB over-map -> MAP_FAILED
 * Unity again walked the OOM path (libunity+0x122962c, far=0x10). But the six
 * 256 MB blocks are the SEVEN non-bucket allocators of the memorysetup table
 * (#406, before any bucket key existed, reserved seven of them) each asking for
 * 4 x block-size: that is why the 64 MB keys of #146 never produced 64 MB
 * regions while the bucket (block-size x block-count in one mmap) did change
 * size. So halve the unit: 32 MB x 4 = 128 MB regions. Seven of those plus a
 * 128 MB bucket is ~1024 MB total (packed 1280 MB with over-map slack), which
 * fits the 1344 MB window with ~64 MB to spare instead of running out. Watch
 * in #411: request size should drop from `[mmap] 319 MB` to `[mmap] 191 MB`
 * and `[oc125]`/`[oc406]` should disappear. */
/* [cfg412] #411 measured what the 32 MB keys really do: NOTHING to the region
 * size, and one region MORE. Every non-bucket allocator still asked for a
 * 256 MB block (`[mmap] 319 MB ... [OC reserve 256 MB]`), but the run made
 * EIGHT big requests instead of #410's six:
 *     7 x 319 MB served in 832 + 832 MB windows (+ one 64 MB block),
 *     then  `[oc125] alloc fail #1 319 MB: w0 used 832/832 maxrun 0 |
 *            w1 used 768/832 maxrun 64 | w2 used 0/128 maxrun 128`,
 *     `[oc406] no window slot for 319 MB over-map -> MAP_FAILED`,
 *     `Unity: Could not allocate memory: System out of memory! ... 128B`,
 *     crash inside Unity's own OOM writer:
 *     `pc=libunity.so+0x1239428 far=0x40 esr=92000045`, ins `a9047c1f`
 *     (`stp xzr,xzr,[x48,#0x40]` class) with x0=0.
 * So 32 MB is below the engine's region floor (region stays 256 MB) and it
 * also made the loader ask for one more region, i.e. strictly worse than the
 * 64 MB keys of #410 (`[mmap] 319 MB` six times). Go back to 64 MB and take
 * the one 256 MB block out of the demand a different way: the bucket below. */
#define CFG146_BLOCK_BYTES "67108864"
/* [cfg383] stock boot.config ships gfx-threading-mode=4, i.e. Unity renders
 * from its own render thread. On Android that thread is the one ARCore's
 * "shared secondary main thread GLES context" targets, and with ARCore
 * absent (initializeGoogleAr -> 0) that path kept dying inside the ARCore
 * entry-mark helpers: #380 faulted at libunity+0xf9b8dc, #382 at our own
 * es370 lookup called from libunity+0xf9b808. Serve 0 so the engine keeps
 * graphics on the main thread and never builds that context. */
#define CFG383_GFX_THREADING "0"
/* [cfg407] The blocks #406 could not place are the engine's bucket allocator
 * ("MemoryManager: Using 'Dynamic Heap' Allocator"), and its block size is
 * still the stock 256 MB: run #406 served six 319 MB over-map requests with
 * `[OC reserve 256 MB]` (0x60e4000000, 0x60f4000000, 0x60c0000000, 0x60d0000000,
 * 0x6124000000, 0x6110000000) plus one 64 MB gfx block, then had no window slot
 * for the seventh (`[oc125] alloc fail #1 319 MB: w0 576/640 maxrun 64 |
 * w1 512/512 | w2 256/384 maxrun 128 | w3 256/256, reserved-total 1600 MB`,
 * `[oc406] ... -> MAP_FAILED`), and Unity answered `System out of memory!` and
 * then wrote through a NULL allocator (`libunity+0x1239428`,
 * `stp xzr,xzr,[x0,#0x40]`, far=0x40). Seven such blocks are 1792 MB of fresh
 * VA and only ~1600 MB of stack region is armable, so the request volume
 * itself has to shrink. `strings libunity.so` lists
 * `memorysetup-bucket-allocator-block-size|-block-count|-bucket-count|
 * -granularity`, so serve the block size as the same 64 MB the other labels
 * already use (run logs show those two gfx reserves as 127 MB requests =
 * 64 MB blocks, i.e. the engine does honour these keys), and give the bucket
 * allocator a 12-block budget so its total (768 MB) still fits one window. */
/* [cfg408] #407 proved the keys are honoured, and it proved the shape of the
 * reservation: the bucket allocator asks for block-size * block-count in ONE
 * mmap (64 MB x 12 = 768 MB, log `[mmap] 831 MB ... [OC reserve 768 MB]` at
 * 0x7d2c000000, right after the 256 MB block at 0x7d1c000000). Everything else
 * stayed at 256 MB blocks (`[mmap] 319 MB`), so #407 placed
 *     256 (JNI_OnLoad) + 768 (bucket) + 256 + 256 = 1536 MB
 * inside the 1344 MB window w0, then had to start the next 256 MB block in
 * w1 (448 MB), and the following one failed:
 *     [oc125] alloc fail #1 319 MB: w0 used 1280/1344 maxrun 64 |
 *     w1 used 256/448 maxrun 192 | w2 used 0/64 maxrun 64
 *     [oc406] no window slot for 319 MB over-map -> MAP_FAILED
 * Unity then walked its OOM path and wrote through a NULL allocator
 * (libunity+0x122962c, `str wzr,[x0]`, x0=0). The engine's total appetite is
 * 768 + N*256 = 1792 MB (#406: 7 x 256), and 7 blocks cannot be packed into
 * the armed 1344/448/64 MB holes (5 + 1 = 6 blocks max) no matter the order,
 * because each block needs its OWN contiguous 256 MB. So shrink the bucket
 * reservation instead: 64 MB x 6 = 384 MB, which lowers the appetite to
 * 384 + 4 x 256 = 1408 MB -- 448 MB of slack in the same holes. 6 blocks still
 * give Unity ~2x the 197 MB it had committed when #407 died, and the log will
 * say so if the bucket ever runs dry (it would ask for a new 384 MB region). */
/* [cfg409] #408 honoured the keys again, but the bucket reservation did NOT
 * drop to 384 MB -- it came out as a 512 MB block, i.e. rounded up to the next
 * power of two (`[mmap] 575 MB ... [OC reserve 512 MB]` at 0x2b1c000000, the
 * same slot #407 gave the 768 MB bucket). Measured demand of #408, in order:
 *     256 (JNI_OnLoad) + 512 (bucket) + 256 + 256 + 256, then a 6th 256 ->
 *     [oc125] alloc fail #1 319 MB: w0 used 768/768 maxrun 0 |
 *     w1 used 512/576 maxrun 64 | w2 used 256/448 maxrun 192
 *     [oc406] ... -> MAP_FAILED   (again Unity's NULL-writer, libunity+0x122962c)
 * Total 1792 MB, and the armed windows are 768 + 576 + 448 = 1792 MB -- equal,
 * but 256 MB blocks can only be packed as 3 + 2 + 1 = 6 per those hole sizes,
 * so 256 MB (64 + 192) stays unusable and the 7th slot cannot exist. The
 * window VA is capped by fact, not by policy: the stack region is 2048 MB with
 * four holes (554/67/623/801 MB) and 64 MB alignment eats 51/56/47/33 MB, so
 * 1792 MB is the maximum armable and [oc288]/[oc403] probes show no other
 * region accepts svcMapMemory (rc=0xdc01). Appetite must fall instead.
 * 64 MB x 4 = 256 MB is already a power of two, so the bucket asks for a
 * 256 MB block: 1 (boot) + 1 (bucket) + 4 (Dynamic Heap) = 6 x 256 = 1536 MB,
 * which is exactly what 768/576/448 can hold. Anything past that still fails,
 * so the log line to watch is how many 319 MB requests are served. */
/* [cfg410] #409 honoured the keys and the rounding behaved as predicted: a
 * 64 MB x 4 bucket came out as one 256 MB block (`[mmap] 319 MB ... [OC reserve
 * 256 MB]`). But the packed windows could still only serve FIVE blocks:
 *     armed 704 @0x571c000000, 448, 384, 256 (holes 747/499/497/302 MB)
 *     5 x 256 served (`[oc] committed 262/416 MB`), then
 *     [oc125] alloc fail #1 319 MB: w0 used 512/704 maxrun 192 |
 *     w1 used 256/448 maxrun 192 | w2 used 256/384 maxrun 128 | w3 256/256 maxrun 0
 *     [oc406] no window slot for 319 MB over-map -> MAP_FAILED
 * and Unity again wrote through a NULL allocator (libunity+0x122962c, far=0x10).
 * 768 MB of window VA is armable in this ASLR layout but 256 MB blocks only pack
 * as 2+1+1+1, so 512 MB (192+192+128) is unusable slack -- the stack region
 * cannot hold six 256 MB blocks no matter the layout (#408: 554/623/801 MB holes
 * gave 7 slots, #409: 302/747/499/497 gives 5, both equal floor(hole/256) sums).
 * So the sixth request must be SMALLER than 256 MB, not merely fewer: give the
 * bucket 2 blocks (128 MB total, already a power of two) and its reserve becomes
 * a 128 MB block = a 191 MB request, which fits the 192 MB runs w0/w1 still
 * leave behind. Total appetite then drops to
 *     256 (JNI_OnLoad) + 128 (bucket) + 4 x 256 (Dynamic Heap growth) = 1408 MB
 * and every one of the six fits with 64 MB to spare. The four 256 MB growth
 * regions are NOT set by the bucket keys (#407: 768 MB bucket, #408: 512 MB
 * bucket and #409: 256 MB bucket all asked for the same four), so lowering the
 * bucket only trims the initial Dynamic Heap, not the growth count. */
#define CFG407_BUCKET_BYTES "67108864"
/* [cfg412] Demand is what has to shrink, and the bucket is the cheapest block
 * to shrink: it is ONE mmap of block-size x block-count (#407: 64 MB x 12 =
 * 768 MB in a single `[mmap] 831 MB`), and it is rounded up to the next power
 * of two (#408: 384 MB -> `[mmap] 575 MB ... [OC reserve 512 MB]`).
 * 64 MB x 4 = 256 MB is what #409/#410 measured as one more 256 MB block, so
 * the total appetite was
 *     256 (boot region) + 256 (bucket) + 4 x 256 (Dynamic Heap growth)
 *     = 1536 MB = six 256 MB blocks,
 * and the armed windows pack only five of those in the #410 layout
 * (1344 + 192 + 128 + 128 MB -> floor(1344/256) = 5). One block instead of
 * four makes the bucket a plain 64 MB region (`[mmap] 127 MB`), already seen
 * in #406/#411, so the demand becomes
 *     5 x 256 + 64 = 1344 MB,
 * which fits the #410 layout exactly (five blocks in the 1344 MB window, the
 * 64 MB bucket in a spare 128 MB one) and #411's layout (832 + 832 -> 3 + 2)
 * with 448 MB to spare. The engine grows the Dynamic Heap by asking for more
 * 256 MB regions later, and that growth is the only thing left to fit; the
 * log line to watch is still the number of `[mmap] 319 MB` served. */
#define CFG407_BUCKET_COUNT "1"
static const struct { const char *key; const char *val; } cfg146_keys[] = {
  { "memorysetup-bucket-allocator-block-size", CFG407_BUCKET_BYTES },
  { "memorysetup-bucket-allocator-block-count", CFG407_BUCKET_COUNT },
  { "memorysetup-main-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-gfx-main-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-gfx-thread-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-thread-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-cache-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-typetree-allocator-block-size", CFG146_BLOCK_BYTES },
  { "memorysetup-profiler-allocator-block-size", CFG146_BLOCK_BYTES },
  { "gfx-threading-mode", CFG383_GFX_THREADING },
};
static FILE *cfg146_stream(const void *stock_, size_t stock_sz){
  const char *stock = (const char *)stock_;
  debugPrintf("[cfg146] stock boot.config (%zu bytes):\n%.*s\n[cfg146] --- end stock ---\n",
              stock_sz, (int)stock_sz, stock ? stock : "");
  const size_t nkeys = sizeof cfg146_keys / sizeof *cfg146_keys;
  size_t cap = stock_sz + nkeys * 64 + 64;
  char *out = (char *)malloc(cap);
  if (!out) return stock ? fmemopen((void *)stock, stock_sz ? stock_sz : 1, "rb") : NULL;
  size_t olen = 0;
  int seen[16] = {0};
  size_t i = 0;
  while (stock && i < stock_sz){
    size_t ls = i; while (i < stock_sz && stock[i] != '\n') i++;
    size_t llen = i - ls; if (i < stock_sz) i++;       /* consume the '\n' */
    int replaced = 0;
    for (size_t k = 0; k < nkeys; k++){
      size_t kl = strlen(cfg146_keys[k].key);
      if (llen > kl && !memcmp(stock + ls, cfg146_keys[k].key, kl) && stock[ls + kl] == '='){
        debugPrintf("[cfg146] override %s: stock '%.*s' -> %s\n", cfg146_keys[k].key,
                    (int)llen, stock + ls, cfg146_keys[k].val);
        olen += (size_t)snprintf(out + olen, cap - olen, "%s=%s\n",
                                 cfg146_keys[k].key, cfg146_keys[k].val);
        seen[k] = 1; replaced = 1;
        break;
      }
    }
    if (!replaced){ memcpy(out + olen, stock + ls, llen); olen += llen; out[olen++] = '\n'; }
  }
  for (size_t k = 0; k < nkeys; k++)
    if (!seen[k]){
      olen += (size_t)snprintf(out + olen, cap - olen, "%s=%s\n",
                               cfg146_keys[k].key, cfg146_keys[k].val);
      debugPrintf("[cfg146] override %s: absent in stock -> appended %s\n",
                  cfg146_keys[k].key, cfg146_keys[k].val);
    }
  debugPrintf("[cfg146] serving boot.config: %zu bytes (stock %zu)\n", olen, stock_sz);
  FILE *fp = fmemopen(out, olen ? olen : 1, "rb");
  if (!fp) free(out);
  return fp;
}

/* ==========================================================================
 * class ownership + dispatch
 * ========================================================================== */
int unity_owns_class(const char *cls){
  return has(cls,"AssetManager") || has(cls,"java/io/InputStream") ||
         has(cls,"java/util/Scanner") ||
         has(cls,"AssetFileDescriptor") || has(cls,"java/io/FileDescriptor") ||
         has(cls,"SharedPreferences") || has(cls,"SharedPreferences$Editor") ||
         has(cls,"java/util/Map") || has(cls,"java/util/Set") ||
         has(cls,"java/util/Iterator") || has(cls,"java/util/HashMap") ||
         has(cls,"view/Display") || has(cls,"DisplayManager") ||
         has(cls,"res/Configuration") || has(cls,"res/Resources") ||
         has(cls,"DisplayMetrics") || has(cls,"content/Context") ||
         has(cls,"unity3d/player/UnityPlayer");
}

/* ---- object-returning calls --------------------------------------------- */
void *unity_dispatch_object(void *recv, const void *id_, va_list va){ const struct FakeID *id = id_;
  const char *cls=id->cls, *m=id->name;
  /* [cfg147] Effective class from the receiver: method ids for unity-owned
   * objects arrive minted against a useless class label (the boot.config
   * reader's Scanner ids arrive as 'UnityPlayer.<method>'), so the
   * class-keyed branches below never match. When the receiver is one of our
   * handles, its real class wins. */
  { const char *hc = unity_handle_class(recv); if (hc) cls = hc; }

  /* java.util.Scanner -- see unity_make_scanner() for why this exists. */
  if (has(cls,"java/util/Scanner")){
    UHandle *h = recv;
    /* useDelimiter/reset return `this` in Java; the boot.config idiom chains
     * straight off them, so returning anything else (including NULL, which is
     * what happened before) breaks the chain immediately. */
    if (has(m,"useDelimiter") || has(m,"reset") || has(m,"skip")) return recv;
    if (has(m,"next") || has(m,"nextLine")){
      UHandle *src = is_uh(h,UJ_SCANNER) ? h->src : NULL;
      FILE *fp = src ? src->fp : NULL;
      if (!fp || h->idx){                 /* exhausted: Java would throw here */
        debugPrintf("[jni] Scanner.%s -> \"\" (%s)\n", m,
                    fp ? "already consumed" : "no backing stream");
        return jni_make_string("");
      }
      long cur = ftell(fp);
      fseek(fp,0,SEEK_END); long end = ftell(fp); fseek(fp,cur,SEEK_SET);
      long n = end - cur;
      if (n <= 0){ h->idx = 1; debugPrintf("[jni] Scanner.%s -> \"\" (empty)\n", m);
                   return jni_make_string(""); }
      char *buf = malloc((size_t)n + 1);
      if (!buf) return jni_make_string("");
      size_t got = fread(buf,1,(size_t)n,fp);
      buf[got] = 0;
      h->idx = 1;                          /* one token, per the \A delimiter */
      debugPrintf("[jni] Scanner.%s -> %zu bytes\n", m, got);
      void *r = jni_make_string(buf);
      free(buf);
      return r;
    }
  }

  /* AssetManager.open(name) -> InputStream ; openFd(name) -> AssetFileDescriptor */
  if (has(cls,"AssetManager")){
    if (has(m,"openFd") || has(m,"openNonAssetFd")){
      const char *name = jni_string_utf(va_arg(va,void*));
      char path[320]; asset_path(path,sizeof path,name);
      /* These are raw libc calls, so they bypass libc_shim's pack hooks. After
       * the first boot the loose tree is gone and the pack is the only copy --
       * observed as "AssetManager.open(bin/Data/boot.config) -> MISSING". */
      int fd = asset_pack_open_path(path);
      if (fd < 0) fd = open(path,O_RDONLY);
      debugPrintf("[io] JNI AssetManager.openFd(%s) -> %s [%s]\n", name, fd>=0?"ok":"MISSING", path);
      if(fd<0){ return NULL; /* CHECK: engine expects exception; NULL usually ok */ }
      struct stat st; fstat(fd,&st);
      UHandle*h=uh_new(UJ_AFD); h->fd=fd; h->off=0; h->len=st.st_size; return h;
    }
    if (has(m,"open")){
      const char *name = jni_string_utf(va_arg(va,void*));
      char path[320]; asset_path(path,sizeof path,name);
      FILE *fp = NULL;
      {   /* pack first: see the openFd note above */
        void *data = NULL; size_t sz = 0;
        int from_pack = asset_pack_read_all_path(path, &data, &sz);
        if (name && !strcmp(name, "bin/Data/boot.config")){
          /* [cfg146] serve boot.config with 64 MB allocator block sizes */
          if (from_pack) fp = cfg146_stream(data, sz);
          else {
            FILE *raw = fopen(path, "rb");
            if (raw){
              fseek(raw, 0, SEEK_END); long n = ftell(raw); fseek(raw, 0, SEEK_SET);
              char *buf = (n > 0) ? (char *)malloc((size_t)n) : NULL;
              if (buf && fread(buf, 1, (size_t)n, raw) == (size_t)n)
                fp = cfg146_stream(buf, (size_t)n);
              fclose(raw);
              if (!fp) fp = fopen(path, "rb");   /* transform failed: stock file */
            }
          }
        }
        else if (from_pack) fp = fmemopen(data, sz ? sz : 1, "rb");
      }
      if (!fp) fp = fopen(path,"rb");
      debugPrintf("[io] JNI AssetManager.open(%s) -> %s [%s]\n", name, fp?"ok":"MISSING", path);
      if(!fp) return NULL;
      UHandle*h=uh_new(UJ_INPUTSTREAM); h->fp=fp; return h;
    }
    if (has(m,"list")) return jni_make_object("String[]"); /* CHECK: empty array */
    return jni_make_object("AssetManager");
  }

  /* AssetFileDescriptor.getFileDescriptor() -> FileDescriptor (carries the fd) */
  if (has(cls,"AssetFileDescriptor")){
    if (has(m,"getFileDescriptor") || has(m,"getParcelFileDescriptor")){
      UHandle*a=recv; UHandle*fd=uh_new(UJ_FD); fd->fd = is_uh(a,UJ_AFD)?a->fd:-1; return fd;
    }
    return jni_make_object("AssetFileDescriptor");
  }

  /* SharedPreferences.edit() -> Editor ; getString -> String ; getAll -> Map */
  if (has(cls,"SharedPreferences") && !has(cls,"Editor")){
    if (has(m,"edit")) return uh_new(UJ_EDITOR);
    if (has(m,"getString")){
      const char *key = jni_string_utf(va_arg(va,void*));
      KV*kv=kv_get(key);
      return jni_make_string(kv?kv->val: (ret_is(id->sig,"Ljava/lang/String;")? "" : "") );
    }
    if (has(m,"getAll")){                 /* Unity PlayerPrefs LOAD entry point */
      debugPrintf("[prefs] getAll() -> Map of %d entries\n", g_kv_n);
      return uh_new(UJ_MAP);
    }
    if (has(m,"getStringSet")) return jni_make_object("Set");
    return jni_make_object("SharedPreferences");
  }

  /* ---- getAll() Map iteration: Map.entrySet/keySet -> Set -> Iterator -> ----
   * Entry{getKey,getValue}. The whole chain just walks the live g_kv list; the
   * Iterator carries a cursor, each Entry captures one index. Map.get(key) is
   * also handled in case Unity takes the keySet()+get() path on some build. */
  if (has(cls,"java/util/Map") && !has(cls,"Entry")){
    if (has(m,"entrySet") || has(m,"keySet")) return uh_new(UJ_SET);
    if (has(m,"get")){ const char*k=jni_string_utf(va_arg(va,void*)); return uh_box_from_kv(kv_get(k)); }
    return uh_new(UJ_MAP);
  }
  if (has(cls,"java/util/Set")){
    if (has(m,"iterator")){ UHandle*it=uh_new(UJ_ITER); it->idx=0; return it; }
    return uh_new(UJ_SET);
  }
  if (has(cls,"java/util/Iterator")){
    if (has(m,"next")){                   /* return current entry, advance cursor */
      UHandle*it=recv;
      int i = is_uh(it,UJ_ITER) ? it->idx : 0;
      if (is_uh(it,UJ_ITER)) it->idx++;
      UHandle*e=uh_new(UJ_ENTRY); e->idx=i; return e;
    }
    return jni_make_object("java/util/Iterator");
  }
  if (has(cls,"java/util/Map") && has(cls,"Entry")){   /* java/util/Map$Entry */
    UHandle*e=recv; int i = is_uh(e,UJ_ENTRY) ? e->idx : -1;
    if (i<0 || i>=g_kv_n) return jni_make_string("");
    if (has(m,"getKey"))   return jni_make_string(g_kv[i].key);
    if (has(m,"getValue")) return uh_box_from_kv(&g_kv[i]);
    return jni_make_string("");
  }
  if (has(cls,"SharedPreferences$Editor")){
    /* putX all return the Editor (chained: editor.putInt(k,v).apply()), so the
     * engine reaches them via CallObjectMethod -> HERE, not the int path. All
     * four primitive puts MUST kv_set here or the write is silently dropped
     * (this was the save bug: int/bool prefs, incl. Unity's storage-version
     * marker, never persisted -> "Upgrading PlayerPrefs storage" every launch).
     * An EMPTY key means the key-encoding path (String([B)/Uri.encode) produced
     * nothing; storing under "" makes every such pref collide into one slot and
     * corrupts Screenmanager resolution -> bad res -> crash. Skip those. */
    if (has(m,"putString")){ const char*k=jni_string_utf(va_arg(va,void*));
      const char*v=jni_string_utf(va_arg(va,void*));
      if(!k[0]){ debugPrintf("[prefs] putString SKIP empty key\n"); return recv; }
      kv_set('S',k,v); debugPrintf("[prefs] putString '%s'\n", k); return recv; }
    if (has(m,"putInt")){ const char*k=jni_string_utf(va_arg(va,void*));
      int v=va_arg(va,int); char b[32]; snprintf(b,sizeof b,"%d",v);
      if(!k[0]){ debugPrintf("[prefs] putInt SKIP empty key (=%d)\n",v); return recv; }
      kv_set('I',k,b); debugPrintf("[prefs] putInt '%s'=%d\n",k,v); return recv; }
    if (has(m,"putLong")){ const char*k=jni_string_utf(va_arg(va,void*));
      long long v=va_arg(va,long long); char b[32]; snprintf(b,sizeof b,"%lld",v);
      if(!k[0]){ debugPrintf("[prefs] putLong SKIP empty key\n"); return recv; }
      kv_set('L',k,b); debugPrintf("[prefs] putLong '%s'=%lld\n",k,v); return recv; }
    if (has(m,"putFloat")){ const char*k=jni_string_utf(va_arg(va,void*));
      double v=va_arg(va,double); char b[32]; snprintf(b,sizeof b,"%.9g",v);
      if(!k[0]){ debugPrintf("[prefs] putFloat SKIP empty key\n"); return recv; }
      kv_set('F',k,b); debugPrintf("[prefs] putFloat '%s'=%g\n",k,v); return recv; }
    if (has(m,"putBoolean")){ const char*k=jni_string_utf(va_arg(va,void*));
      int v=va_arg(va,int);
      if(!k[0]){ debugPrintf("[prefs] putBoolean SKIP empty key (=%d)\n",v); return recv; }
      kv_set('B',k,v?"1":"0"); debugPrintf("[prefs] putBoolean '%s'=%d\n",k,v); return recv; }
    if (has(m,"remove")){ const char*k=jni_string_utf(va_arg(va,void*)); kv_remove(k); return recv; }
    if (has(m,"clear")){ kv_clear(); return recv; }
    return recv;
  }

  /* Display / DisplayManager / Resources / Context: object getters */
  if (has(cls,"DisplayManager") && has(m,"getDisplay")) return jni_make_object("Display");
  if (has(cls,"res/Resources")){
    if (has(m,"getConfiguration")) return jni_make_object("Configuration");
    if (has(m,"getDisplayMetrics")) return jni_make_object("DisplayMetrics");
    return jni_make_object("Resources");
  }
  if (has(cls,"content/Context")){
    /* path getters -> our staged dir, so engine fopen()s land on the SD card */
    if (has(m,"getFilesDir")||has(m,"getCacheDir")||has(m,"getDataDir")||has(m,"getExternalFilesDir"))
      return jni_make_object("File");                 /* File.getAbsolutePath -> g_root below */
    if (has(m,"getPackageName")) return jni_make_string(GAME_PACKAGE);
    if (has(m,"getPackageCodePath")||has(m,"getPackageResourcePath")) return jni_make_string(managed_root());
    if (has(m,"getAssets")) return jni_make_object("AssetManager");
    if (has(m,"getResources")) return jni_make_object("Resources");
    if (has(m,"getSystemService")) return jni_make_object("Service");
    return jni_make_object("Context");
  }
  if (has(cls,"java/io/File") && (has(m,"getAbsolutePath")||has(m,"getPath")||has(m,"toString")))
    return jni_make_string(managed_root());

  /* UnityPlayer host queries that return objects -> benign.
   * getSharedPreferences is NOT benign: it is the object PlayerPrefs reads
   * and writes through, so answer with a real UJ handle (see unity_handle_class)
   * instead of a label-only object. */
  if (has(cls,"UnityPlayer")){
    if (has(m,"getSharedPreferences")) return unity_make_prefs();
    return jni_make_object("UnityPlayer");
  }

  return jni_make_object(cls); /* default: opaque handle, never NULL */
}

/* ---- int / boolean / long calls ----------------------------------------- */
uint64_t unity_dispatch_int(void *recv, const void *id_, va_list va){ const struct FakeID *id = id_;
  const char *cls=id->cls, *m=id->name;
  { const char *hc = unity_handle_class(recv); if (hc) cls = hc; }   /* [cfg147] see dispatch_object */

  /* getAll() iteration: Iterator.hasNext + a few Map predicates. (Integer/Long/
   * Boolean unboxing is routed by RECEIVER in jni_fake.c, not here.) */
  if (has(cls,"java/util/Iterator") && has(m,"hasNext")){
    UHandle*it=recv; return (uint64_t)((is_uh(it,UJ_ITER) && it->idx < g_kv_n) ? 1 : 0);
  }
  if (has(cls,"java/util/Map") && !has(cls,"Entry")){
    if (has(m,"size"))    return (uint64_t)g_kv_n;
    if (has(m,"isEmpty")) return (uint64_t)(g_kv_n==0);
    if (has(m,"containsKey")){ const char*k=jni_string_utf(va_arg(va,void*)); return (uint64_t)(kv_get(k)?1:0); }
  }

  /* Scanner.hasNext()/hasNextLine(): true while the backing stream has bytes
   * left and no token has been consumed yet. */
  if (has(cls,"java/util/Scanner")){
    UHandle *h = recv;
    if (has(m,"hasNext")){
      UHandle *src = is_uh(h,UJ_SCANNER) ? h->src : NULL;
      if (!src || !src->fp || h->idx) return 0;
      long cur=ftell(src->fp); fseek(src->fp,0,SEEK_END);
      long end=ftell(src->fp); fseek(src->fp,cur,SEEK_SET);
      return (uint64_t)(end>cur ? 1 : 0);
    }
  }

  /* InputStream.read() / read([B) / read([B,off,len) / available / skip */
  if (has(cls,"java/io/InputStream")){
    UHandle*h=recv; if(!is_uh(h,UJ_INPUTSTREAM)||!h->fp) return (uint64_t)-1;
    if (has(m,"available")){ long cur=ftell(h->fp); fseek(h->fp,0,SEEK_END);
      long end=ftell(h->fp); fseek(h->fp,cur,SEEK_SET); return (uint64_t)(end-cur); }
    if (has(m,"skip")){ long nskip=(long)va_arg(va,long long); fseek(h->fp,nskip,SEEK_CUR); return (uint64_t)nskip; }
    if (has(m,"close")){ fclose(h->fp); h->fp=NULL; return 0; }
    if (has(m,"read")){
      if (strstr(id->sig,"([B")){                     /* read(byte[][,off,len]) */
        void *arr = va_arg(va,void*);
        int alen=0; char *buf = jni_bytearray_data(arr,&alen);
        int off=0, len=alen;
        if (strstr(id->sig,"([BII)")){ off=va_arg(va,int); len=va_arg(va,int); }
        size_t got=fread(buf+off,1,(size_t)len,h->fp);
        return got? (uint64_t)got : (uint64_t)-1;     /* -1 == EOF, per InputStream */
      }
      int c=fgetc(h->fp); return (uint64_t)(c==EOF? -1 : c); /* read() one byte */
    }
    return 0;
  }

  /* SharedPreferences getters (Int/Long/Boolean + contains) */
  if (has(cls,"SharedPreferences") && !has(cls,"Editor")){
    if (has(m,"contains")){ const char*k=jni_string_utf(va_arg(va,void*)); return kv_get(k)?1:0; }
    if (has(m,"getInt")||has(m,"getLong")){ const char*k=jni_string_utf(va_arg(va,void*));
      long long def=(long long)va_arg(va,long long); KV*kv=kv_get(k);
      return (uint64_t)(kv? strtoll(kv->val,NULL,10) : def); }
    if (has(m,"getBoolean")){ const char*k=jni_string_utf(va_arg(va,void*));
      int def=va_arg(va,int); KV*kv=kv_get(k); return (uint64_t)(kv? (kv->val[0]=='1'||kv->val[0]=='t') : def); }
    return 0;
  }
  /* Editor.putInt/Long/Boolean(...)Z?  most return the Editor (object), but
   * commit() returns Z. Route the primitive puts here since the key+value are
   * primitive-shaped, then have the engine ignore the int return. CHECK. */
  if (has(cls,"SharedPreferences$Editor")){
    if (has(m,"commit")){ debugPrintf("[prefs] commit\n"); prefs_flush(); return 1; }
    if (has(m,"putInt")||has(m,"putLong")){ const char*k=jni_string_utf(va_arg(va,void*));
      long long v=(long long)va_arg(va,long long); char b[32]; snprintf(b,sizeof b,"%lld",v);
      kv_set(has(m,"putLong")?'L':'I',k,b); return (uint64_t)(uintptr_t)recv; }
    if (has(m,"putBoolean")){ const char*k=jni_string_utf(va_arg(va,void*));
      int v=va_arg(va,int); kv_set('B',k,v?"1":"0"); return (uint64_t)(uintptr_t)recv; }
    return (uint64_t)(uintptr_t)recv;
  }

  /* AssetFileDescriptor.getStartOffset()/getLength()/getDeclaredLength() (long) */
  if (has(cls,"AssetFileDescriptor")){
    UHandle*a=recv;
    if (has(m,"getStartOffset")) return (uint64_t)(is_uh(a,UJ_AFD)?a->off:0);
    if (has(m,"getLength")||has(m,"getDeclaredLength")) return (uint64_t)(is_uh(a,UJ_AFD)?a->len:0);
    return 0;
  }
  /* FileDescriptor: some engines read the raw int via a field, not a call.
   * If Unity calls FileDescriptor.getInt$()/getFd(), hand back the fd. CHECK. */
  if (has(cls,"java/io/FileDescriptor")){ UHandle*f=recv; return (uint64_t)(is_uh(f,UJ_FD)?(unsigned)f->fd:0); }

  /* Display / DisplayMetrics / Configuration ints */
  if (has(cls,"view/Display")||has(cls,"DisplayMetrics")||has(cls,"DisplayManager")){
    /* real panel size (landscape for PvZ); already docked/handheld aware */
    if (has(m,"getWidth")||has(m,"WidthPixels")||has(m,"getRawWidth"))  return screen_width;
    if (has(m,"getHeight")||has(m,"HeightPixels")||has(m,"getRawHeight"))return screen_height;
    if (has(m,"orientation")) return 2;   /* Configuration.ORIENTATION_LANDSCAPE */
    if (has(m,"getRotation")) return 0;   /* Surface.ROTATION_0 */
    if (has(m,"getDisplayId")) return 0;
    return 0;
  }
  return 0;
}

/* ---- void calls --------------------------------------------------------- */
void unity_dispatch_void(void *recv, const void *id_, va_list va){ const struct FakeID *id = id_;
  const char *cls=id->cls, *m=id->name;
  { const char *hc = unity_handle_class(recv); if (hc) cls = hc; }   /* [cfg147] see dispatch_object */
  /* Scanner.close() closes the underlying stream, as Java's does. Guarded so a
   * double close (Scanner then InputStream) cannot fclose twice. */
  if (has(cls,"java/util/Scanner") && has(m,"close")){
    UHandle *h=recv; UHandle *src = is_uh(h,UJ_SCANNER) ? h->src : NULL;
    if (src && src->fp){ fclose(src->fp); src->fp=NULL; }
    if (is_uh(h,UJ_SCANNER)) h->idx = 1;
    return;
  }
  if (has(cls,"java/io/InputStream") && has(m,"close")){ UHandle*h=recv;
    if(is_uh(h,UJ_INPUTSTREAM)&&h->fp){fclose(h->fp);h->fp=NULL;} return; }
  if (has(cls,"AssetFileDescriptor") && has(m,"close")){ UHandle*a=recv;
    if(is_uh(a,UJ_AFD)&&a->fd>=0){close(a->fd);a->fd=-1;} return; }
  if (has(cls,"SharedPreferences$Editor") && has(m,"apply")){ debugPrintf("[prefs] apply\n"); prefs_flush(); return; }
  if (has(cls,"SharedPreferences$Editor") && has(m,"putString")){ /* if routed here as void */
    const char*k=jni_string_utf(va_arg(va,void*)); const char*v=jni_string_utf(va_arg(va,void*));
    kv_set('S',k,v); return; }
  if (has(cls,"UnityPlayer")){
    /* setOrientation/lowMemory/configurationChanged/etc. -> no-op */
    return;
  }
  (void)recv;(void)va;
}

/* ========================================================================== */
void unity_jni_init(const char *data_root){
  snprintf(g_root,sizeof g_root,"%s",data_root && *data_root ? data_root : "/switch/" GAME_FOLDER);
  snprintf(g_assets,sizeof g_assets,"%s/assets",g_root);
  prefs_load();
  /* caller (jni_fake.c jni_init) should also intern every UNITY_JNI_CLASSES[]
   * name so FindClass returns non-NULL classes. */
}
