/* nx_il2cpp_api.c -- #418: watch the il2cpp API calls Unity makes while it
 * resolves a MonoScript class.
 *
 * Evidence that set this up (#417): the managed side is COMPLETE. The probe
 * printed 117 assemblies, "Assembly-CSharp.dll" with 1028 classes, and
 * il2cpp_class_from_name() found Rewired.Data.ControllerDataFiles. Yet the scene
 * load still prints "The referenced script (Unknown) on this Behaviour is
 * missing!" -- the format string at libunity+0x140fdc, whose %s is the script
 * name Unity got back from its MonoScriptCache lookup. So the MonoScript asset
 * loads, and the CLASS LOOKUP is what fails.
 *
 * libunity has no il2cpp imports at all (349 dynsyms, none of them il2cpp_*);
 * it resolves the API by name at runtime (see the resolver loop at
 * libunity+0xf766..: [module+648] is passed to dlsym() and the result is
 * stored in a global table at libunity+0x17a8000). So the natural place to
 * observe -- and to break -- this path is dlsym_fake().
 *
 * nx_api418_track() logs every il2cpp_* symbol Unity resolves (once per name,
 * so a NULL is visible) and returns a logging wrapper for the seven functions
 * that take part in class resolution. A wrapper only adds a log line, so the
 * engine sees identical results and the run is still a normal run.
 *
 * Read the log like this:
 *   [dlsym418] il2cpp_class_from_name -> 0x....   (NULL here = dlsym failed)
 *   [api418] class_from_name img="Assembly-CSharp.dll" ns="" name="ScreenFade" -> 0x0
 * A miss with the RIGHT names means il2cpp's own lookup is at fault; a miss
 * with names that differ from the [asm417] list (e.g. assembly "Assembly-CSharp"
 * instead of "Assembly-CSharp.dll") means Unity is asking for the wrong image.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern int debugPrintf(char *text, ...);
extern void *so_resolve_external(const char *name);
extern int gettid_fake(void);

/* #495: the #483-#487 layout-builder trace wrapped ~20 hot il2cpp metadata
 * queries and logged ~1000 lines per script class.  #494's log shows the
 * main thread still enumerating Bloom's fields while Loading.AsyncRead
 * already read the Bloom object (52 of 164 bytes): the trace had slowed the
 * layout pass enough for the async reader to win the race.  The heavy hooks
 * are pass-throughs again; only a cheap progress counter remains so the
 * object reader can wait for an in-flight layout pass to go quiet. */
volatile unsigned nx495_build_seq;
volatile int nx495_build_tid;
static inline void nx495_bump(void) {
  nx495_build_seq++;
  nx495_build_tid = gettid_fake();
}

typedef struct Il2CppImage Il2CppImage;
typedef struct Il2CppClass Il2CppClass;
typedef struct Il2CppDomain Il2CppDomain;
typedef struct Il2CppAssembly Il2CppAssembly;

static const char *(*r_image_name)(const Il2CppImage *);
static const char *(*r_class_get_name)(const Il2CppClass *);
static void *(*r_class_from_name)(const Il2CppImage *, const char *, const char *);
static size_t (*r_image_class_count)(const Il2CppImage *);
static const Il2CppClass *(*r_image_get_class)(const Il2CppImage *, size_t);
static const Il2CppAssembly **(*r_domain_asm)(const Il2CppDomain *, size_t *);
static const Il2CppImage *(*r_asm_image)(const Il2CppAssembly *);

/* #473: trace the field/attribute APIs Unity needs to build a MonoBehaviour
 * serialized layout. #472's layout-mismatch objects were read with the
 * MonoBehaviour base descriptor (ty+16 = "MonoBehaviour") and only 56 bytes
 * consumed, and [api424] never saw a class_from_name() for Rewired_Core. Log
 * whether Unity ever asks these two classes for their fields, and what the
 * field flags/type are, so the cause (script not resolved vs field metadata
 * rejected) is visible in the next log. */
static const Il2CppImage *g_rewired_img;
static const Il2CppClass *g_r473_cdf, *g_r473_hjm;
static int g_r473_cfn_budget = 40;
static const void *(*r_get_fields)(const Il2CppClass *, void **);
static int (*r_field_flags)(const void *);
static const void *(*r_field_parent)(const void *);
static const char *(*r_type_name)(const void *);
/* #482: the #473/#481 traces spent their line budget before CDF/HJM were
 * reached, so no field type/flags call was ever logged for them.  These
 * counters only decrement for CDF/HJM, and each field names its caller lr. */
static int g_f482_cdf_budget = 120;
static int g_f482_hjm_budget = 160;
static int g_f482_flags_budget = 160;
static int g_f482_type_budget = 160;
static int (*r_type_get_type)(const void *);
static const void *(*r_type_eclass)(const void *);
static const char *(*r_class_get_ns)(const Il2CppClass *);
static const Il2CppClass *(*r_class_get_parent)(const Il2CppClass *);
static void *res(const char *n, void **slot);
static void f482_fill_type(const void *t, int *tt, const char **tn, const char **ecn) {
  res("il2cpp_type_get_type", (void **)&r_type_get_type);
  res("il2cpp_type_get_name", (void **)&r_type_name);
  res("il2cpp_type_get_class_or_element_class", (void **)&r_type_eclass);
  res("il2cpp_class_get_name", (void **)&r_class_get_name);
  *tt = (t && r_type_get_type) ? r_type_get_type(t) : -1;
  *tn = (t && r_type_name) ? r_type_name(t) : 0;
  *ecn = 0;
  if (t && r_type_eclass) {
    const void *ec = r_type_eclass(t);
    if (ec && r_class_get_name) *ecn = r_class_get_name(ec);
  }
}
/* #483: caller-provided buffer (the old single static buffer made both
 * arguments of one debugPrintf print the same class name). */
static void f483_cname_buf(const Il2CppClass *k, char *buf, size_t cap) {
  res("il2cpp_class_get_namespace", (void **)&r_class_get_ns);
  res("il2cpp_class_get_name", (void **)&r_class_get_name);
  const char *n = (k && r_class_get_name) ? r_class_get_name(k) : 0;
  const char *ns = (k && r_class_get_ns) ? r_class_get_ns(k) : 0;
  size_t i = 0;
  if (!cap) return;
  if (ns && ns[0]) {
    while (ns[i] && i < cap - 2) { buf[i] = ns[i]; i++; }
    if (i < cap - 2) buf[i++] = '.';
  }
  if (n) {
    size_t j = 0;
    while (n[j] && i < cap - 1) { buf[i++] = n[j++]; }
  } else if (i < cap - 1) buf[i++] = '?';
  buf[i] = 0;
}
static int g_f483_fields_budget = 220;
static int g_f483_attr_budget = 260;
static int (*r_field_has_attr)(const void *, const void *);
static const void *g_f483_sf, *g_f483_nonser;
/* #485: trace the layout builder's class-attribute gate and every class whose
 * fields it enumerates (dedupe per class, no iter==0 restriction). */
static int (*r_class_has_attr)(const Il2CppClass *, const void *);
static int g_f485_chattr_budget = 24;
static int g_f485_fields_budget = 200;
static const void *g_f485_seen[512];
static int g_f485_nseen;
static int g_probe467_done;

/* #486: #485 showed Unity enumerates the fields of the failing script classes
 * (Bloom, LimitlessGlitch*, ArtifactsVolume, InputActionAsset, Rewired
 * HardwareJoystickMap) without dropping any, and that the only class-attribute
 * query is SharedBetweenAnimatorsAttribute -- but the runtime layout it ends
 * up with is still short (e.g. ArtifactsVolume: 48 of 308 bytes).  So the
 * short layout comes from how the layout builder classifies the field TYPES.
 * This trace wraps the metadata queries the layout builder makes and logs
 * them for those classes: class flags (TypeAttributes, bit 0x2000 =
 * Serializable), valuetype/enum/generic/abstract, parent/declaring/element
 * class, type kind, assignable/subclass checks, field offset/type.  It turns
 * on at the first query that names one of the failing classes and stops after
 * 700 lines, so the debug ring (128 KB) keeps the data. */
static int g_tr486_on;
static int g_tr486_left = 600;
static uint32_t (*r_class_get_flags)(const Il2CppClass *);
static int32_t (*r_class_is_valuetype)(const Il2CppClass *);
static int32_t (*r_class_is_abstract)(const Il2CppClass *);
static int32_t (*r_class_is_interface)(const Il2CppClass *);
static int32_t (*r_class_is_enum)(const Il2CppClass *);
static int32_t (*r_class_is_generic)(const Il2CppClass *);
static int32_t (*r_class_is_inflated)(const Il2CppClass *);
static const Il2CppClass *(*r_class_get_parent486)(const Il2CppClass *);
static const Il2CppClass *(*r_class_get_element_class)(const Il2CppClass *);
static const Il2CppClass *(*r_class_from_il2cpp_type)(const void *);
static const Il2CppClass *(*r_class_from_type)(const void *);
static const Il2CppClass *(*r_class_get_declaring_type)(const Il2CppClass *);
static uint32_t (*r_class_get_rank)(const Il2CppClass *);
static uint32_t (*r_class_get_type_token)(const Il2CppClass *);
static const void *(*r_class_get_type_fn)(const Il2CppClass *);
static uint32_t (*r_type_get_attrs)(const void *);
static int32_t (*r_class_is_assignable_from)(const Il2CppClass *, const Il2CppClass *);
static int32_t (*r_class_is_subclass_of)(const Il2CppClass *, const Il2CppClass *, int32_t);
static int32_t (*r_class_has_parent)(const Il2CppClass *, const Il2CppClass *);
static const void *(*r_field_get_type486)(const void *);

/* #467: probe the runtime Rewired class layouts. */
static void *res(const char *n, void **slot);
static const Il2CppDomain *(*r_domain_get)(void);
static const void *(*r_method_get_fields)(const Il2CppClass *, void **);
static size_t (*r_class_num_fields)(const Il2CppClass *);
static int32_t (*r_class_instance_size)(const Il2CppClass *);
static const char *(*r_field_get_name)(const void *);
static size_t (*r_field_get_offset)(const void *);

static const Il2CppClass *probe_class467(const Il2CppImage *img, const char *ns,
                           const char *name) {
  if (!r_class_from_name) return 0;
  const Il2CppClass *c = (const Il2CppClass *)r_class_from_name(img, ns, name);
  if (!c) {
    debugPrintf("[pr467] %s.%s NOT FOUND\n", ns, name);
    return 0;
  }
  res("il2cpp_class_num_fields", (void **)&r_class_num_fields);
  res("il2cpp_class_instance_size", (void **)&r_class_instance_size);
  res("il2cpp_class_get_fields", (void **)&r_method_get_fields);
  res("il2cpp_field_get_name", (void **)&r_field_get_name);
  res("il2cpp_field_get_offset", (void **)&r_field_get_offset);
  size_t nf = r_class_num_fields ? r_class_num_fields(c) : 0;
  int isz = r_class_instance_size ? (int)r_class_instance_size(c) : -1;
  debugPrintf("[pr467] %s.%s class=%p fields=%u inst=%d\n", ns, name,
              (const void *)c, (unsigned)nf, isz);
  if (r_method_get_fields && r_field_get_name && r_field_get_offset) {
    void *it = 0;
    const void *f;
    unsigned k = 0;
    while ((f = r_method_get_fields(c, &it)) != 0 && k < 40) {
      const char *fn = r_field_get_name(f);
      debugPrintf("[pr467]   #%u +%u %s\n", k,
                  (unsigned)r_field_get_offset(f), fn ? fn : "?");
      k++;
    }
    debugPrintf("[pr467]   listed=%u\n", k);
  }
  return c;
}

void nx_api467_probe(void) {
  if (g_probe467_done) return;
  g_probe467_done = 1;
  res("il2cpp_domain_get", (void **)&r_domain_get);
  res("il2cpp_domain_get_assemblies", (void **)&r_domain_asm);
  res("il2cpp_assembly_get_image", (void **)&r_asm_image);
  res("il2cpp_image_get_name", (void **)&r_image_name);
  res("il2cpp_class_from_name", (void **)&r_class_from_name);
  debugPrintf("[pr467] probe armed (domain_get=%d asm=%p)\n",
              r_domain_get != 0, (void *)r_domain_asm);
  if (!r_domain_get || !r_domain_asm || !r_asm_image || !r_image_name ||
      !r_class_from_name) return;
  const Il2CppDomain *d = r_domain_get();
  if (!d) { debugPrintf("[pr467] domain NULL\n"); return; }
  size_t n = 0;
  const Il2CppAssembly **a = r_domain_asm(d, &n);
  if (!a) { debugPrintf("[pr467] assemblies NULL\n"); return; }
  const Il2CppImage *rewired = 0;
  for (size_t i = 0; i < n; i++) {
    const Il2CppImage *im = r_asm_image(a[i]);
    const char *in = im ? r_image_name(im) : 0;
    if (in && !strcmp(in, "Rewired_Core.dll")) { rewired = im; break; }
  }
  debugPrintf("[pr467] assemblies=%u Rewired_Core image=%p\n",
              (unsigned)n, (const void *)rewired);
  if (!rewired) return;
  g_rewired_img = rewired;
  g_r473_cdf = probe_class467(rewired, "Rewired.Data", "ControllerDataFiles");
  g_r473_hjm = probe_class467(rewired, "Rewired.Data.Mapping", "HardwareJoystickMap");
  debugPrintf("[api473] field trace armed cdf=%p hjm=%p\n",
              (const void *)g_r473_cdf, (const void *)g_r473_hjm);
  /* #483: prove attribute queries: find SerializeField /
   * NonSerializedAttribute classes and test them on the Rewired fields. */
  res("il2cpp_field_has_attribute", (void **)&r_field_has_attr);
  res("il2cpp_field_get_flags", (void **)&r_field_flags);
  for (size_t i = 0; i < n && (!g_f483_sf || !g_f483_nonser); i++) {
    const Il2CppImage *im = r_asm_image(a[i]);
    if (!im) continue;
    if (!g_f483_sf)
      g_f483_sf = r_class_from_name(im, "UnityEngine", "SerializeField");
    if (!g_f483_nonser)
      g_f483_nonser = r_class_from_name(im, "System", "NonSerializedAttribute");
    if (!g_f483_nonser)
      g_f483_nonser = r_class_from_name(im, "UnityEngine", "NonSerializedAttribute");
  }
  debugPrintf("[f483] probe attr SF=%p NONSER=%p has_attr=%p\n",
              g_f483_sf, g_f483_nonser, (void *)r_field_has_attr);
  /* #485: does il2cpp_class_has_attribute answer for a [Serializable] type? */
  res("il2cpp_class_has_attribute", (void **)&r_class_has_attr);
  {
    const void *ser_attr = 0;
    const Il2CppClass *v3 = 0, *rc = 0, *col = 0;
    for (size_t i = 0; i < n; i++) {
      const Il2CppImage *im = r_asm_image(a[i]);
      if (!im) continue;
      if (!ser_attr) ser_attr = r_class_from_name(im, "System", "SerializableAttribute");
      if (!v3) v3 = (const Il2CppClass *)r_class_from_name(im, "UnityEngine", "Vector3");
      if (!rc) rc = (const Il2CppClass *)r_class_from_name(im, "UnityEngine", "Rect");
      if (!col) col = (const Il2CppClass *)r_class_from_name(im, "UnityEngine", "Color");
    }
    debugPrintf("[f485] probe SerializableAttribute=%p Vector3=%p Rect=%p Color=%p chattr=%p\n",
                ser_attr, (const void *)v3, (const void *)rc, (const void *)col,
                (void *)r_class_has_attr);
    if (r_class_has_attr && ser_attr)
      debugPrintf("[f485] probe class_has_attribute V3=%d Rect=%d Color=%d\n",
                  v3 ? r_class_has_attr(v3, ser_attr) : -1,
                  rc ? r_class_has_attr(rc, ser_attr) : -1,
                  col ? r_class_has_attr(col, ser_attr) : -1);
  }
  if (r_field_has_attr && r_method_get_fields) {
    const Il2CppClass *cls[2] = { g_r473_cdf, g_r473_hjm };
    for (int c = 0; c < 2; c++) {
      if (!cls[c]) continue;
      void *it = 0; const void *f; unsigned k = 0;
      while ((f = r_method_get_fields(cls[c], &it)) != 0 && k < 40) {
        const char *fn = r_field_get_name ? r_field_get_name(f) : 0;
        debugPrintf("[f483] probe %s field\"%s\" SF=%d NONSER=%d flags=0x%x\n",
                    c ? "HJM" : "CDF", fn ? fn : "?",
                    g_f483_sf ? r_field_has_attr(f, g_f483_sf) : -1,
                    g_f483_nonser ? r_field_has_attr(f, g_f483_nonser) : -1,
                    r_field_flags ? (unsigned)r_field_flags(f) : 0);
        k++;
      }
    }
  }
}

/* Total lines this file may add to debug.log. The scene load asks for hundreds
 * of classes; a flood would push the useful first hits out of the ring. */
static int g_budget = 500;
/* #505: layout-window trace armed from main.c at the first fallback read
 * (before the wait), logging class_from_name calls, one line per class in
 * class_get_fields, and NULL field types, until the whole builder is covered.
 * Counts are printed per read by nx_api505_dump so a good run is comparable
 * with a bad one. */
static int g_lay505_left;
static volatile int g_lay505_armed;
static unsigned g_lay505_gf, g_lay505_ft, g_lay505_ha, g_lay505_cfn;
static const Il2CppClass *g_lay505_last;
static char g_lay505_lastname[96];
void nx_api505_arm(void) {
  if (g_lay505_armed) return;
  g_lay505_armed = 1;
  g_lay505_left = 6000;
  debugPrintf("[lay505] ARM window at first fallback read, budget %d\n", g_lay505_left);
}
void nx_api505_dump(const char *tag) {
  if (!g_lay505_armed) return;
  debugPrintf("[lay505] %s GF=%u FT=%u HA=%u CFN=%u left=%d last=\"%s\"\n",
              tag, g_lay505_gf, g_lay505_ft, g_lay505_ha, g_lay505_cfn,
              g_lay505_left, g_lay505_lastname);
}

/* ---- #486 layout-type query trace -------------------------------------- */
static int f486_target(const Il2CppClass *k) {
  if (!k) return 0;
  char b[112];
  f483_cname_buf(k, b, sizeof(b));
  static const char *keys[] = {
    "Universal.Bloom", "Limitless", "Glitch", "FronkonGames",
    "Artifacts", "HardwareJoystickMap", "InputActionAsset",
    "SplitToning", "Tonemapping", "ColorAdjustments",
    "ChromaticAberration", "LiftGammaGain", "ShadowsMidtonesHighlights",
    "DepthOfField", NULL };
  for (int i = 0; keys[i]; i++)
    if (strstr(b, keys[i])) return 1;
  return 0;
}
/* #487: the trace is armed ONLY from w_class_get_fields for a failing
 * class (the layout builder's field enumeration), not from metadata queries:
 * #486 armed during Rewired class init (ControllerDataFiles) and spent the
 * whole budget there.  Returns 1 when this line should be logged. */
static int f486_on(const char *fn, const Il2CppClass *k) {
  (void)fn; (void)k;
  if (!g_tr486_on || g_tr486_left <= 0) return 0;
  g_tr486_left--;
  return 1;
}
static void f486_cls(const Il2CppClass *k, char *buf, size_t cap) {
  if (!k) { strcpy(buf, "NULL"); return; }
  f483_cname_buf(k, buf, cap);
}
static void f486_type(const void *t, char *buf, size_t cap) {
  if (!t) { strcpy(buf, "NULL"); return; }
  int tt = -1;
  const char *tn = 0;
  res("il2cpp_type_get_type", (void **)&r_type_get_type);
  res("il2cpp_type_get_name", (void **)&r_type_name);
  if (r_type_get_type) tt = r_type_get_type(t);
  if (r_type_name) tn = r_type_name(t);
  if (tn) { strncpy(buf, tn, cap - 1); buf[cap - 1] = 0; }
  else strcpy(buf, "?");
  size_t l = strlen(buf);
  if (l + 12 < cap) {
    buf[l++] = ' '; buf[l++] = '('; buf[l++] = 't'; buf[l++] = 't';
    buf[l++] = '='; buf[l++] = '0' + (char)(tt / 10);
    buf[l++] = '0' + (char)(tt % 10); buf[l++] = ')';
    buf[l] = 0;
  }
}
#define F486_T(fn, call) \
  do { \
    if (f486_on(fn, k)) { \
      char a[112], b[112]; f486_cls(k, a, sizeof(a)); f486_cls(r, b, sizeof(b)); \
      debugPrintf("[a486] %s(\"%s\") -> %s\n", fn, a, r ? b : "NULL"); \
    } \
  } while (0)
static const Il2CppClass *w486_get_parent(const Il2CppClass *k) {
  const Il2CppClass *r = r_class_get_parent486 ? r_class_get_parent486(k) : 0;
  F486_T("class_get_parent", r);
  return r;
}
static const Il2CppClass *w486_get_element(const Il2CppClass *k) {
  const Il2CppClass *r = r_class_get_element_class ? r_class_get_element_class(k) : 0;
  F486_T("class_get_element_class", r);
  return r;
}
static const Il2CppClass *w486_get_declaring(const Il2CppClass *k) {
  const Il2CppClass *r = r_class_get_declaring_type ? r_class_get_declaring_type(k) : 0;
  F486_T("class_get_declaring_type", r);
  return r;
}
static const Il2CppClass *w486_from_type(const void *t) {
  const Il2CppClass *r = r_class_from_il2cpp_type ? r_class_from_il2cpp_type(t) : 0;
  if (r && f486_on("class_from_il2cpp_type", r)) {
    char a[112], b[112]; f486_cls(r, a, sizeof(a)); f486_type(t, b, sizeof(b));
    debugPrintf("[a486] class_from_il2cpp_type(%s) -> %s\n", b, a);
  } else if (!r && g_tr486_on && g_tr486_left > 0) {
    char b[112]; f486_type(t, b, sizeof(b)); g_tr486_left--;
    debugPrintf("[a486] class_from_il2cpp_type(%s) -> NULL\n", b);
  }
  return r;
}
static const Il2CppClass *w486_class_from_type(const void *t) {
  const Il2CppClass *r = r_class_from_type ? r_class_from_type(t) : 0;
  if (g_tr486_on && g_tr486_left > 0) {
    char a[112], b[112]; g_tr486_left--;
    f486_cls(r, a, sizeof(a)); f486_type(t, b, sizeof(b));
    debugPrintf("[a486] class_from_type(%s) -> %s\n", b, r ? a : "NULL");
  }
  return r;
}
static uint32_t w486_get_flags(const Il2CppClass *k) {
  uint32_t r = r_class_get_flags ? r_class_get_flags(k) : 0;
  if (f486_on("class_get_flags", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_get_flags(\"%s\") -> 0x%x (serializable=%d)\n",
                a, r, (r & 0x2000u) ? 1 : 0);
  }
  return r;
}
static int32_t w486_is_valuetype(const Il2CppClass *k) {
  int32_t r = r_class_is_valuetype ? r_class_is_valuetype(k) : 0;
  if (f486_on("class_is_valuetype", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_valuetype(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static int32_t w486_is_abstract(const Il2CppClass *k) {
  int32_t r = r_class_is_abstract ? r_class_is_abstract(k) : 0;
  if (f486_on("class_is_abstract", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_abstract(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static int32_t w486_is_interface(const Il2CppClass *k) {
  int32_t r = r_class_is_interface ? r_class_is_interface(k) : 0;
  if (f486_on("class_is_interface", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_interface(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static int32_t w486_is_enum(const Il2CppClass *k) {
  int32_t r = r_class_is_enum ? r_class_is_enum(k) : 0;
  if (f486_on("class_is_enum", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_enum(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static int32_t w486_is_generic(const Il2CppClass *k) {
  int32_t r = r_class_is_generic ? r_class_is_generic(k) : 0;
  if (f486_on("class_is_generic", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_generic(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static int32_t w486_is_inflated(const Il2CppClass *k) {
  int32_t r = r_class_is_inflated ? r_class_is_inflated(k) : 0;
  if (f486_on("class_is_inflated", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_is_inflated(\"%s\") -> %d\n", a, r);
  }
  return r;
}
static uint32_t w486_get_rank(const Il2CppClass *k) {
  uint32_t r = r_class_get_rank ? r_class_get_rank(k) : 0;
  if (f486_on("class_get_rank", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_get_rank(\"%s\") -> %u\n", a, r);
  }
  return r;
}
static uint32_t w486_get_token(const Il2CppClass *k) {
  uint32_t r = r_class_get_type_token ? r_class_get_type_token(k) : 0;
  if (f486_on("class_get_type_token", k)) {
    char a[112]; f486_cls(k, a, sizeof(a));
    debugPrintf("[a486] class_get_type_token(\"%s\") -> 0x%x\n", a, r);
  }
  return r;
}
static const void *w486_get_type(const Il2CppClass *k) {
  const void *r = r_class_get_type_fn ? r_class_get_type_fn(k) : 0;
  /* #487: Unity calls this in tight repeats on the same class; log the
   * first 2 per class only so the budget reaches the layout builder queries. */
  static const void *last_k; static int rep;
  if (k == last_k) { rep++; } else { last_k = k; rep = 1; }
  if (rep <= 2 && f486_on("class_get_type", k)) {
    char a[112], b[112]; f486_cls(k, a, sizeof(a)); f486_type(r, b, sizeof(b));
    debugPrintf("[a486] class_get_type(\"%s\") -> %s lr=%p\n", a, b,
                __builtin_return_address(0));
  }
  return r;
}
static int32_t w486_type_get_type(const void *t) {
  int32_t r = r_type_get_type ? r_type_get_type(t) : -1;
  if (g_tr486_on && g_tr486_left > 0) {
    char b[112]; g_tr486_left--; f486_type(t, b, sizeof(b));
    debugPrintf("[a486] type_get_type(%s) -> %d\n", b, r);
  }
  return r;
}
static uint32_t w486_type_get_attrs(const void *t) {
  uint32_t r = r_type_get_attrs ? r_type_get_attrs(t) : 0;
  if (g_tr486_on && g_tr486_left > 0) {
    char b[112]; g_tr486_left--; f486_type(t, b, sizeof(b));
    debugPrintf("[a486] type_get_attrs(%s) -> 0x%x\n", b, r);
  }
  return r;
}
static int32_t w486_is_assignable(const Il2CppClass *a, const Il2CppClass *b) {
  int32_t r = r_class_is_assignable_from ? r_class_is_assignable_from(a, b) : 0;
  if (g_tr486_on && g_tr486_left > 0) {
    char x[112], y[112]; g_tr486_left--;
    f486_cls(a, x, sizeof(x)); f486_cls(b, y, sizeof(y));
    debugPrintf("[a486] class_is_assignable_from(\"%s\",\"%s\") -> %d\n", x, y, r);
  }
  return r;
}
static int32_t w486_is_subclass(const Il2CppClass *a, const Il2CppClass *b, int32_t chk) {
  int32_t r = r_class_is_subclass_of ? r_class_is_subclass_of(a, b, chk) : 0;
  if (g_tr486_on && g_tr486_left > 0) {
    char x[112], y[112]; g_tr486_left--;
    f486_cls(a, x, sizeof(x)); f486_cls(b, y, sizeof(y));
    debugPrintf("[a486] class_is_subclass_of(\"%s\",\"%s\",%d) -> %d\n", x, y, chk, r);
  }
  return r;
}
static int32_t w486_has_parent(const Il2CppClass *a, const Il2CppClass *b) {
  int32_t r = r_class_has_parent ? r_class_has_parent(a, b) : 0;
  if (g_tr486_on && g_tr486_left > 0) {
    char x[112], y[112]; g_tr486_left--;
    f486_cls(a, x, sizeof(x)); f486_cls(b, y, sizeof(y));
    debugPrintf("[a486] class_has_parent(\"%s\",\"%s\") -> %d\n", x, y, r);
  }
  return r;
}

/* ---- #424: keep watching after the scene load starts -------------------
 * Why: #423's log has exactly 500 [api418] lines and the LAST one is at line
 * 4245, while frame 1 starts at line 4450. The budget was spent during boot,
 * so "Unity never asked il2cpp for a game class" (#418) was never actually
 * observed -- the recorder was simply silent by then. #424 arms a fresh
 * budget right before frame 1's nativeRender (nx_api424_arm), keeps a per-image
 * tally that survives the line budget, and prints the caller (lr) so the engine
 * function that asks is named. */
static volatile int g_armed;
static int g_boot_budget = 240;
static int g_scene_budget = 1500;
static unsigned g_scene_calls;
static unsigned g_image_class_calls;

#define TALLY_MAX 12
static struct { const char *name; unsigned calls, hits, misses; } g_tally[TALLY_MAX];
static int g_tally_n;

void nx_api424_arm(void) {
  g_armed = 1;
  debugPrintf("[api424] armed before frame 1: class_from_name budget %d lines, tally on\n",
              g_scene_budget);
}

/* #494: main-thread progress counters for the snoop line and the #432 freeze
 * signature. A frame-1 load that keeps resolving classes is moving even when
 * heap/job counters do not change. */
void nx_api424_counts(unsigned *scene, unsigned *img) {
  if (scene) *scene = g_scene_calls;
  if (img) *img = g_image_class_calls;
}

static void api_tally(const char *iname, int hit) {
  for (int i = 0; i < g_tally_n; i++) {
    if (g_tally[i].name == iname || (g_tally[i].name && iname &&
                                     !strcmp(g_tally[i].name, iname))) {
      g_tally[i].calls++;
      if (hit) g_tally[i].hits++; else g_tally[i].misses++;
      return;
    }
  }
  if (g_tally_n < TALLY_MAX) {
    g_tally[g_tally_n].name = iname;
    g_tally[g_tally_n].calls = 1;
    g_tally[g_tally_n].hits = hit ? 1u : 0u;
    g_tally[g_tally_n].misses = hit ? 0u : 1u;
    g_tally_n++;
    debugPrintf("[api424] new image \"%s\" (tally slot %d, image_get_class calls so far %u)\n",
                iname ? iname : "?", g_tally_n - 1, g_image_class_calls);
  }
}

static void api_dump_tally(void) {
  for (int i = 0; i < g_tally_n; i++)
    debugPrintf("[api424] tally img=\"%s\" calls=%u hits=%u misses=%u\n",
                g_tally[i].name ? g_tally[i].name : "?",
                g_tally[i].calls, g_tally[i].hits, g_tally[i].misses);
  debugPrintf("[api424] tally total class_from_name=%u image_get_class=%u\n",
              g_scene_calls, g_image_class_calls);
}

static void *res(const char *n, void **slot) {
  if (!*slot) *slot = so_resolve_external(n);
  return *slot;
}

static const char *img_name(const Il2CppImage *img) {
  if (!img) return "(nil)";
  if (!res("il2cpp_image_get_name", (void **)&r_image_name)) return "?";
  const char *n = r_image_name(img);
  return n ? n : "?";
}

/* ---- wrappers ---------------------------------------------------------- */

static void *w_class_from_name(const Il2CppImage *img, const char *ns, const char *name) {
  const char *iname = img_name(img);
  void *c = r_class_from_name ? r_class_from_name(img, ns, name) : NULL;
  if (g_rewired_img && img == g_rewired_img && g_r473_cfn_budget-- > 0)
    debugPrintf("[api473] REWIRED class_from_name ns=\"%s\" name=\"%s\" -> %p\n",
                ns ? ns : "", name ? name : "", c);
  if (g_armed) {
    /* #424: the scene-load phase. Every call is data: a miss with the right
     * assembly/namespace/name means il2cpp refused, a name Unity never sends
     * means the MonoScript never reached the lookup. */
    unsigned n = ++g_scene_calls;
    api_tally(iname, c != NULL);
    if (g_lay505_left > 0) {
      g_lay505_left--; g_lay505_cfn++;
      debugPrintf("[lay505] cfn img=\"%s\" ns=\"%s\" name=\"%s\" -> %p lr=%p\n",
                  iname, ns ? ns : "", name ? name : "", c,
                  __builtin_return_address(0));
    }
    if (g_scene_budget-- > 0)
      debugPrintf("[api424] #%u class_from_name img=\"%s\" ns=\"%s\" name=\"%s\" "
                  "-> %p lr=%p\n",
                  n, iname, ns ? ns : "", name ? name : "", c,
                  __builtin_return_address(0));
    if ((n & 255) == 0) api_dump_tally();
  } else if (g_boot_budget-- > 0) {
    debugPrintf("[api418] class_from_name img=\"%s\" ns=\"%s\" name=\"%s\" -> %p\n",
                iname, ns ? ns : "", name ? name : "", c);
  }
  return c;
}

static const char *w_image_name(const Il2CppImage *img) {
  const char *n = r_image_name ? r_image_name(img) : NULL;
  if (g_budget-- > 0)
    debugPrintf("[api418] image_name %p -> \"%s\"\n", (void *)img, n ? n : "(nil)");
  return n;
}

static size_t w_class_count(const Il2CppImage *img) {
  size_t n = r_image_class_count ? r_image_class_count(img) : 0;
  if (g_budget-- > 0)
    debugPrintf("[api418] image_get_class_count \"%s\" -> %zu\n", img_name(img), n);
  return n;
}

static const Il2CppClass *w_image_class(const Il2CppImage *img, size_t idx) {
  const Il2CppClass *c = r_image_get_class ? r_image_get_class(img, idx) : NULL;
  g_image_class_calls++;
  if (g_budget-- > 0) {
    const char *cn = (c && res("il2cpp_class_get_name", (void **)&r_class_get_name))
                       ? r_class_get_name(c) : "(nil)";
    debugPrintf("[api418] image_get_class \"%s\"[%zu] -> %p \"%s\"\n",
                img_name(img), idx, (void *)c, cn ? cn : "(nil)");
  }
  return c;
}

static const Il2CppAssembly **w_domain_asm(const Il2CppDomain *d, size_t *count) {
  const Il2CppAssembly **a = r_domain_asm ? r_domain_asm(d, count) : NULL;
  if (g_budget-- > 0)
    debugPrintf("[api418] domain_get_assemblies list=%p n=%zu\n",
                (void *)a, count ? *count : (size_t)0);
  return a;
}

static const Il2CppImage *w_asm_image(const Il2CppAssembly *as) {
  const Il2CppImage *i = r_asm_image ? r_asm_image(as) : NULL;
  if (g_budget-- > 0)
    debugPrintf("[api418] assembly_get_image %p -> %p \"%s\"\n",
                (void *)as, (void *)i, img_name(i));
  return i;
}

/* ---- #473 field/layout API trace ------------------------------------- */

static void *w_class_get_fields(const Il2CppClass *klass, void **iter) {
  const void *f = r_get_fields ? r_get_fields(klass, iter) : NULL;
  if (!g_probe467_done) nx_api467_probe();
  if (klass && (klass == g_r473_cdf || klass == g_r473_hjm)) {
    int *bud = klass == g_r473_cdf ? &g_f482_cdf_budget : &g_f482_hjm_budget;
    const char *tag = klass == g_r473_cdf ? "CDF" : "HJM";
    if (*bud == (klass == g_r473_cdf ? 120 : 160)) {
      res("il2cpp_class_get_parent", (void **)&r_class_get_parent);
      res("il2cpp_class_get_name", (void **)&r_class_get_name);
      const void *par = r_class_get_parent ? r_class_get_parent(klass) : 0;
      char b1[112], b2[112];
      f483_cname_buf(klass, b1, sizeof(b1));
      f483_cname_buf((const Il2CppClass *)par, b2, sizeof(b2));
      debugPrintf("[f482] %s class=%p name=\"%s\" fields=%u inst=%d parent=%p \"%s\" lr=%p\n",
                  tag, (const void *)klass, b1,
                  (unsigned)(r_class_num_fields ? r_class_num_fields(klass) : 0),
                  r_class_instance_size ? (int)r_class_instance_size(klass) : -1,
                  par, par ? b2 : "?",
                  __builtin_return_address(0));
    }
    if (*bud > 0) {
      (*bud)--;
      if (f) {
        const char *fn = r_field_get_name ? r_field_get_name(f) : 0;
        size_t off = r_field_get_offset ? r_field_get_offset(f) : 0;
        int fl = r_field_flags ? r_field_flags(f) : -1;
        static const void *(*ft)(const void *);
        if (!ft) res("il2cpp_field_get_type", (void **)&ft);
        const void *t = ft ? ft(f) : 0;
        int tt = -1; const char *tn = 0, *ecn = 0;
        f482_fill_type(t, &tt, &tn, &ecn);
        debugPrintf("[f482] %s field=%p off=%zu flags=0x%x name=\"%s\" t=%p tt=%d tn=\"%s\" ecn=\"%s\" lr=%p\n",
                    tag, f, off, (unsigned)fl, fn ? fn : "?", t, tt,
                    tn ? tn : "?", ecn ? ecn : "?", __builtin_return_address(0));
      } else {
        debugPrintf("[f482] %s END lr=%p\n", tag, __builtin_return_address(0));
      }
    }
  }
  /* #483: which classes does Unity enumerate at all (first call: *iter==0),
   * and with what result. Shows whether the failing script classes ever get
   * their runtime layout built. */
  else if (klass && g_f485_fields_budget > 0) {
    int seen = 0;
    for (int i = 0; i < g_f485_nseen; i++)
      if (g_f485_seen[i] == (const void *)klass) { seen = 1; break; }
    if (!seen) {
      if (g_f485_nseen < 512) g_f485_seen[g_f485_nseen++] = (const void *)klass;
      g_f485_fields_budget--;
      res("il2cpp_class_get_parent", (void **)&r_class_get_parent);
      res("il2cpp_class_get_name", (void **)&r_class_get_name);
      const void *par = r_class_get_parent ? r_class_get_parent(klass) : 0;
      char b1[112], b2[112];
      f483_cname_buf(klass, b1, sizeof(b1));
      f483_cname_buf((const Il2CppClass *)par, b2, sizeof(b2));
      debugPrintf("[f485] fields class=%p \"%s\" iter=%p first=%p nf=%u inst=%d parent=\"%s\" lr=%p\n",
                  (const void *)klass, b1, iter ? *iter : (void *)1, f,
                  (unsigned)(r_class_num_fields ? r_class_num_fields(klass) : 0),
                  r_class_instance_size ? (int)r_class_instance_size(klass) : -1,
                  par ? b2 : "-", __builtin_return_address(0));
      /* #486/#487: dump every field Unity sees for this class: name, offset,
       * flags, and the field type kind/name.  #487: arming happens HERE (the
       * layout builder's field enumeration of a failing class), not on any
       * metadata query. */
      if ((g_tr486_on || f486_target(klass)) && g_tr486_left > 0) {
        if (!g_tr486_on) {
          g_tr486_on = 1;
          debugPrintf("[a486] trace ON via class_get_fields class=\"%s\"\n", b1);
        }
        res("il2cpp_field_get_type", (void **)&r_field_get_type486);
        res("il2cpp_field_get_flags", (void **)&r_field_flags);
        res("il2cpp_field_get_name", (void **)&r_field_get_name);
        res("il2cpp_field_get_offset", (void **)&r_field_get_offset);
        res("il2cpp_class_get_flags", (void **)&r_class_get_flags);
        debugPrintf("[a486] class=\"%s\" flags=0x%x nf=%u inst=%d par=\"%s\"\n",
                    b1, r_class_get_flags ? r_class_get_flags(klass) : 0,
                    (unsigned)(r_class_num_fields ? r_class_num_fields(klass) : 0),
                    r_class_instance_size ? (int)r_class_instance_size(klass) : -1,
                    par ? b2 : "-");
        void *it = 0;
        const void *ff;
        unsigned k = 0;
        while (g_tr486_left > 0 && (ff = r_get_fields ? r_get_fields(klass, &it) : 0) != 0 && k < 40) {
          const char *fn = r_field_get_name ? r_field_get_name(ff) : 0;
          const void *ft = r_field_get_type486 ? r_field_get_type486(ff) : 0;
          char tb[112];
          f486_type(ft, tb, sizeof(tb));
          g_tr486_left--;
          debugPrintf("[a486]   f#%u +%u flags=0x%x name=\"%s\" type=\"%s\"\n",
                      k, (unsigned)(r_field_get_offset ? r_field_get_offset(ff) : 0),
                      r_field_flags ? (unsigned)r_field_flags(ff) : 0,
                      fn ? fn : "?", tb);
          k++;
        }
      }
    }
  }
  return (void *)f;
}

static int w_field_has_attribute(const void *field, const void *attr) {
  int ret = r_field_has_attr ? r_field_has_attr(field, attr) : 0;
  if (field && !g_probe467_done) nx_api467_probe();
  if (field && !r_field_get_name) res("il2cpp_field_get_name", (void **)&r_field_get_name);
  if (field && g_f483_attr_budget > 0) {
    g_f483_attr_budget--;
    const void *par = r_field_parent ? r_field_parent(field) : 0;
    const char *fn = r_field_get_name ? r_field_get_name(field) : 0;
    res("il2cpp_class_get_name", (void **)&r_class_get_name);
    char an[96];
    f483_cname_buf((const Il2CppClass *)attr, an, sizeof(an));
    const char *tag = "?";
    if (attr && attr == g_f483_sf) tag = "SF";
    else if (attr && attr == g_f483_nonser) tag = "NONSER";
    debugPrintf("[f483] attr field=%p par=%p name=\"%s\" attr=%p \"%s\" tag=%s -> %d lr=%p\n",
                field, par, fn ? fn : "?", attr, attr ? an : "(null)", tag,
                ret, __builtin_return_address(0));
  }
  return ret;
}

static int w_class_has_attribute(const Il2CppClass *klass, const void *attr) {
  int ret = r_class_has_attr ? r_class_has_attr(klass, attr) : 0;
  if (!g_probe467_done) nx_api467_probe();
  if (klass && g_f485_chattr_budget > 0) {
    g_f485_chattr_budget--;
    char b1[112], b2[112];
    res("il2cpp_class_get_name", (void **)&r_class_get_name);
    f483_cname_buf(klass, b1, sizeof(b1));
    f483_cname_buf((const Il2CppClass *)attr, b2, sizeof(b2));
    debugPrintf("[f485] chattr class=\"%s\" attr=\"%s\" -> %d lr=%p\n",
                b1, b2, ret, __builtin_return_address(0));
  }
  return ret;
}

static int w_field_get_flags(const void *field) {
  int fl = r_field_flags ? r_field_flags(field) : 0;
  if (field && g_f482_flags_budget > 0) {
    const void *par = r_field_parent ? r_field_parent(field) : 0;
    if (par && (par == g_r473_cdf || par == g_r473_hjm)) {
      g_f482_flags_budget--;
      const char *fn = r_field_get_name ? r_field_get_name(field) : 0;
      debugPrintf("[f482] flags %s field=%p = 0x%x name=\"%s\" lr=%p\n",
                  par == g_r473_cdf ? "CDF" : "HJM", field, (unsigned)fl,
                  fn ? fn : "?", __builtin_return_address(0));
    }
  }
  return fl;
}

static const void *w_field_get_type(const void *field) {
  const void *t = 0;
  if (!r_field_get_type486) res("il2cpp_field_get_type", (void **)&r_field_get_type486);
  if (r_field_get_type486) t = r_field_get_type486(field);
  if (g_tr486_on && g_tr486_left > 0 && field) {
    char tb[112]; g_tr486_left--; f486_type(t, tb, sizeof(tb));
    debugPrintf("[a486] field_get_type(%p) -> %s\n", field, tb);
  }
  if (field && t && g_f482_type_budget > 0) {
    const void *par = r_field_parent ? r_field_parent(field) : 0;
    if (par && (par == g_r473_cdf || par == g_r473_hjm)) {
      g_f482_type_budget--;
      const char *fn = r_field_get_name ? r_field_get_name(field) : 0;
      int tt = -1; const char *tn = 0, *ecn = 0;
      f482_fill_type(t, &tt, &tn, &ecn);
      debugPrintf("[f482] type %s field=%p name=\"%s\" t=%p tt=%d tn=\"%s\" ecn=\"%s\" lr=%p\n",
                  par == g_r473_cdf ? "CDF" : "HJM", field, fn ? fn : "?",
                  t, tt, tn ? tn : "?", ecn ? ecn : "?",
                  __builtin_return_address(0));
    }
  }
  return t;
}

/* #495 light wrappers: no logging, just bump the layout-pass progress. */
static void *w_class_get_fields495(const Il2CppClass *klass, void **iter) {
  if (!g_probe467_done) nx_api467_probe();
  nx495_bump();
  void *f = r_get_fields ? r_get_fields(klass, iter) : NULL;
  if (g_lay505_armed) {
    g_lay505_gf++;
    if (g_lay505_left > 0 && klass != g_lay505_last) {
      g_lay505_last = klass;
      g_lay505_left--;
      g_lay505_lastname[0] = 0;
      if (klass) f483_cname_buf(klass, g_lay505_lastname, sizeof(g_lay505_lastname));
      debugPrintf("[lay505] GF #%u class=%p \"%s\" -> %p\n", g_lay505_gf,
                  (const void *)klass, g_lay505_lastname, f);
    }
  }
  return f;
}
static int w_field_has_attribute495(const void *field, const void *attr) {
  nx495_bump();
  int r = r_field_has_attr ? r_field_has_attr(field, attr) : 0;
  if (g_lay505_armed) g_lay505_ha++;
  return r;
}
static const void *w_field_get_type495(const void *field) {
  nx495_bump();
  if (!r_field_get_type486) res("il2cpp_field_get_type", (void **)&r_field_get_type486);
  const void *t = r_field_get_type486 ? r_field_get_type486(field) : 0;
  if (g_lay505_armed) {
    g_lay505_ft++;
    if (!t && g_lay505_left > 0) {
      g_lay505_left--;
      const char *fn = r_field_get_name ? r_field_get_name(field) : 0;
      debugPrintf("[lay505] FT NULL field=%p name=\"%s\"\n", field, fn ? fn : "?");
    }
  }
  return t;
}

/* ---- dlsym side ------------------------------------------------------- */

#define TRACK_MAX 256
static char t_name[TRACK_MAX][48];
static int  t_seen;
static int  t_budget = 300;

void *nx_api418_track(const char *symbol, void *real) {
  /* Log the resolution once per name: this is where a NULL shows up if our
   * resolver and Unity's expectation disagree. */
  int known = 0;
  for (int i = 0; i < t_seen; i++)
    if (!strcmp(t_name[i], symbol)) { known = 1; break; }
  if (!known && t_seen < TRACK_MAX) {
    strncpy(t_name[t_seen], symbol, sizeof(t_name[0]) - 1);
    t_name[t_seen][sizeof(t_name[0]) - 1] = 0;
    t_seen++;
    if (t_budget-- > 0)
      debugPrintf("[dlsym418] %s -> %p\n", symbol, real);
  }

  if (!strcmp(symbol, "il2cpp_class_from_name")) {
    r_class_from_name = real; return (void *)w_class_from_name;
  }
  if (!strcmp(symbol, "il2cpp_image_get_name")) {
    r_image_name = real; return (void *)w_image_name;
  }
  if (!strcmp(symbol, "il2cpp_image_get_class_count")) {
    r_image_class_count = real; return (void *)w_class_count;
  }
  if (!strcmp(symbol, "il2cpp_image_get_class")) {
    r_image_get_class = real; return (void *)w_image_class;
  }
  if (!strcmp(symbol, "il2cpp_domain_get_assemblies")) {
    r_domain_asm = real; return (void *)w_domain_asm;
  }
  if (!strcmp(symbol, "il2cpp_assembly_get_image")) {
    r_asm_image = real; return (void *)w_asm_image;
  }
  if (!strcmp(symbol, "il2cpp_class_get_name")) {
    r_class_get_name = real; return real;
  }
  /* #495: the heavy #483-#487 trace hooks are gone; only these three hot
   * layout-builder queries keep a thin pass-through that bumps nx495_build_seq. */
  if (!strcmp(symbol, "il2cpp_class_get_fields")) {
    r_get_fields = real; return (void *)w_class_get_fields495;
  }
  if (!strcmp(symbol, "il2cpp_field_has_attribute")) {
    r_field_has_attr = real; return (void *)w_field_has_attribute495;
  }
  if (!strcmp(symbol, "il2cpp_field_get_type")) {
    r_field_get_type486 = real; return (void *)w_field_get_type495;
  }
  return real;
}
