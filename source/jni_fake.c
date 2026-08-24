/* jni_fake.c -- fake JNI environment for the Cocos2d-x 3.x engine (libMyGame.so)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 *
 * Two directions cross the JNI boundary:
 *   - Java -> native: the renderer/helper native methods (nativeInit,
 *     nativeRender, nativeSetContext, nativeTouchesBegin, ...). main.c resolves
 *     those exported Java_org_cocos2dx_* symbols and calls them directly.
 *   - native -> Java: cocos2d::JniHelper::callStatic*Method(...) on
 *     org/cocos2dx/lib/Cocos2dxHelper (writable path, package name, language,
 *     UserDefault preferences, obb fd) and friends. We provide a functional
 *     JNIEnv so FindClass/GetStaticMethodID/CallStatic*Method resolve to the
 *     native handlers below.
 *
 * The object model, local-ref registry and env-table wiring are inherited from
 * the FF Dimensions wrapper; only the method dispatch is Cocos2d-x specific.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "jni_fake.h"
#include "asset_shim.h"
#include "opensles.h"
#include "hcr_http.h"

#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

#define HCR_PACKAGE "com.fingersoft.hillclimb"

static volatile int jni_consent_form_requested;
static jni_popup_offer_callback g_popup_offer_callback;

void jni_set_popup_offer_callback(jni_popup_offer_callback callback) {
  g_popup_offer_callback = callback;
}

#if !HCR_ENABLE_COCOS_AUDIO
// Keep the Java SimpleAudioEngine protocol valid when audio is deliberately
// disabled by the build configuration.
#define cocos_audio_preload(path) ((void)0)
#define cocos_audio_play_effect(path, loop, left, right) 1
#define cocos_audio_stop_effect(id) ((void)0)
#define cocos_audio_pause_effect(id, paused) ((void)0)
#define cocos_audio_stop_all_effects() ((void)0)
#define cocos_audio_pause_all_effects(paused) ((void)0)
#define cocos_audio_set_effects_volume(volume) ((void)0)
#define cocos_audio_effects_volume() 1.0f
#define cocos_audio_play_background(path, loop) ((void)0)
#define cocos_audio_stop_background() ((void)0)
#define cocos_audio_pause_background(paused) ((void)0)
#define cocos_audio_rewind_background() ((void)0)
#define cocos_audio_background_playing() 0
#define cocos_audio_set_background_volume(volume) ((void)0)
#define cocos_audio_background_volume() 1.0f
#endif

typedef uint64_t juint;

// ---------------------------------------------------------------------------
// fake object model
// ---------------------------------------------------------------------------
enum {
  TAG_OBJECT = 0x4f424a31, // 'OBJ1'
  TAG_STRING = 0x53545231, // 'STR1'
  TAG_OBJARR = 0x4f415231, // 'OAR1'
  TAG_PRIARR = 0x50415231, // 'PAR1'
  TAG_ID     = 0x4d494431, // 'MID1'  pooled
  TAG_CLASS  = 0x434c5331, // 'CLS1'  singleton per class name
};

typedef struct { uint32_t tag; char label[96]; } FakeObject;   // also FakeClass
typedef struct { uint32_t tag; char *utf; } FakeString;
typedef struct { uint32_t tag; int len; void **items; } FakeObjArray;
typedef struct { uint32_t tag; int len; int elem_size; void *data; } FakePriArray;
typedef struct {
  uint32_t tag;
  char cls[96];
  char name[96];
  char sig[128];
} FakeID;

volatile int jni_quit_requested = 0;

// ---------------------------------------------------------------------------
// local reference registry
// ---------------------------------------------------------------------------
#define MAX_LOCALS 16384
#define MAX_FRAMES 64
static void *locals[MAX_LOCALS];
static int locals_top = 0;
static int frames[MAX_FRAMES];
static int frame_top = 0;
static Mutex locals_lock;

static void *reg_local(void *ref) {
  if (ref) {
    mutexLock(&locals_lock);
    if (locals_top < MAX_LOCALS) locals[locals_top++] = ref;
    mutexUnlock(&locals_lock);
  }
  return ref;
}

static void free_ref(void *ref) {
  if (!ref) return;
  switch (*(uint32_t *)ref) {
    case TAG_STRING: { FakeString *s = ref; free(s->utf); free(s); break; }
    case TAG_PRIARR: { FakePriArray *a = ref; free(a->data); free(a); break; }
    case TAG_OBJARR: { FakeObjArray *a = ref; free(a->items); free(a); break; }
    case TAG_OBJECT: free(ref); break;
    default: break; // TAG_ID / TAG_CLASS never freed
  }
}

static void delete_local(void *ref) {
  if (!ref) return;
  mutexLock(&locals_lock);
  for (int i = locals_top - 1; i >= 0; i--)
    if (locals[i] == ref) { locals[i] = locals[--locals_top]; free_ref(ref); break; }
  mutexUnlock(&locals_lock);
}

// ---------------------------------------------------------------------------
// constructors
// ---------------------------------------------------------------------------
void *jni_make_string(const char *utf) {
  FakeString *s = calloc(1, sizeof(*s));
  s->tag = TAG_STRING;
  s->utf = strdup(utf ? utf : "");
  return reg_local(s);
}

void jni_delete_local_ref(void *ref) {
  delete_local(ref);
}

static void *make_pri_array_adopt(void *data, int len, int elem_size) {
  FakePriArray *a = calloc(1, sizeof(*a));
  a->tag = TAG_PRIARR; a->len = len; a->elem_size = elem_size; a->data = data;
  return reg_local(a);
}
// persistent primitive array for the input pump (NOT a JNI local ref, so it is
// never freed on frame pop). Reused every frame for nativeTouchesMove batches.
void *jni_make_input_array(int max_len, int elem_size) {
  FakePriArray *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->tag = TAG_PRIARR; a->len = max_len; a->elem_size = elem_size;
  a->data = calloc(max_len ? max_len : 1, elem_size);
  return a;
}
// set the effective length (GetArrayLength returns this) + copy n elements.
void jni_input_array_set(void *arr, const void *src, int n) {
  FakePriArray *a = arr;
  if (!a || a->tag != TAG_PRIARR) return;
  a->len = n;
  if (src && n > 0) memcpy(a->data, src, (size_t)n * a->elem_size);
}
static void *new_pri_array(int len, int elem_size) {
  void *data = calloc(len ? len : 1, elem_size);
  return make_pri_array_adopt(data, len, elem_size);
}
static const char *obj_str(void *jstr) {
  FakeString *s = jstr;
  return (s && s->tag == TAG_STRING) ? s->utf : "";
}

// singletons keyed by class name
#define MAX_CLASSES 64
static FakeObject class_pool[MAX_CLASSES];
static int class_count = 0;
static void *get_class(const char *name) {
  for (int i = 0; i < class_count; i++)
    if (!strcmp(class_pool[i].label, name)) return &class_pool[i];
  if (class_count >= MAX_CLASSES) return &class_pool[0];
  FakeObject *c = &class_pool[class_count++];
  c->tag = TAG_CLASS;
  snprintf(c->label, sizeof(c->label), "%s", name ? name : "?");
  return c;
}

static FakeObject *g_thiz = NULL; // the AppActivity/Context instance
void *jni_make_thiz(void) {
  if (!g_thiz) {
    g_thiz = calloc(1, sizeof(*g_thiz));
    g_thiz->tag = TAG_CLASS;
    strcpy(g_thiz->label, "AppActivity");
  }
  return g_thiz;
}

// method/field ID pool
#define MAX_IDS 512
static FakeID id_pool[MAX_IDS];
static int id_count = 0;
static FakeID *get_id(const char *cls, const char *name, const char *sig) {
  for (int i = 0; i < id_count; i++)
    if (!strcmp(id_pool[i].name, name) && !strcmp(id_pool[i].sig, sig)) return &id_pool[i];
  if (id_count >= MAX_IDS) return &id_pool[0];
  FakeID *id = &id_pool[id_count++];
  id->tag = TAG_ID;
  snprintf(id->cls, sizeof(id->cls), "%s", cls ? cls : "");
  snprintf(id->name, sizeof(id->name), "%s", name);
  snprintf(id->sig, sizeof(id->sig), "%s", sig ? sig : "");
  return id;
}


// ---------------------------------------------------------------------------
// UserDefault / MainActivity SharedPreferences persistence
// ---------------------------------------------------------------------------
// Android has two important behaviours here that matter on Switch:
//   * MainActivity.saveDefaultsString() uses SharedPreferences.Editor.apply(),
//     so disk I/O is asynchronous.
//   * Cocos2dxUserDefault.flush() uses commit(), so an explicit flush is a
//     durability barrier.
//
// Keep one compatibility key space (so existing Switch saves still load), but
// make lookups O(1), remove the old 64 KiB value ceiling, and use a checked
// temp+backup transaction so an interrupted SD write cannot destroy the only
// good save.
#define MAX_PREFS 32768
#define PREF_HASH_SIZE 65536
#define PREFS_FILE "save/preferences.bin"
#define PREFS_TMP_FILE PREFS_FILE ".tmp"
#define PREFS_BAK_FILE PREFS_FILE ".bak"
#define PREFS_MAGIC_V1 0x48435031u
#define PREFS_MAGIC_V2 0x48435032u
#define PREFS_MAX_FILE (64u * 1024u * 1024u)
#define PREFS_MAX_KEY  (256u * 1024u)
#define PREFS_MAX_VALUE (32u * 1024u * 1024u)
#define PREFS_APPLY_DEBOUNCE_US 120000

typedef struct { char *key; char *val; } Pref;
typedef struct {
  uint32_t magic;
  uint32_t count;
  uint32_t payload_size;
  uint32_t checksum;
} PrefHeaderV2;

static Pref prefs[MAX_PREFS];
static size_t prefs_count;
static uint16_t pref_hash[PREF_HASH_SIZE]; // slot stores prefs index + 1
static int prefs_dirty;
static uint64_t prefs_generation;
static uint64_t prefs_saved_generation;
static int prefs_write_error;
static pthread_mutex_t prefs_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t prefs_cond = PTHREAD_COND_INITIALIZER;
static pthread_t prefs_thread;
static int prefs_thread_started;
static int prefs_stop;
static int prefs_force_flush;

static uint32_t prefs_checksum(const void *data, size_t size) {
  const uint8_t *p = data;
  uint32_t h = 2166136261u;
  while (size--) { h ^= *p++; h *= 16777619u; }
  return h;
}

static uint32_t pref_key_hash(const char *key) {
  uint32_t h = 2166136261u;
  const unsigned char *p = (const unsigned char *)(key ? key : "");
  while (*p) { h ^= *p++; h *= 16777619u; }
  return h;
}

static int pref_find_nolock(const char *key) {
  key = key ? key : "";
  size_t slot = pref_key_hash(key) & (PREF_HASH_SIZE - 1);
  for (size_t probe = 0; probe < PREF_HASH_SIZE; ++probe) {
    const uint16_t value = pref_hash[slot];
    if (!value) return -1;
    const size_t index = (size_t)value - 1;
    if (index < prefs_count && !strcmp(prefs[index].key, key)) return (int)index;
    slot = (slot + 1) & (PREF_HASH_SIZE - 1);
  }
  return -1;
}

static void pref_hash_insert_nolock(size_t index) {
  if (index >= prefs_count || index >= UINT16_MAX) return;
  size_t slot = pref_key_hash(prefs[index].key) & (PREF_HASH_SIZE - 1);
  while (pref_hash[slot]) slot = (slot + 1) & (PREF_HASH_SIZE - 1);
  pref_hash[slot] = (uint16_t)(index + 1);
}

static void pref_hash_rebuild(void) {
  memset(pref_hash, 0, sizeof(pref_hash));
  for (size_t i = 0; i < prefs_count; ++i) pref_hash_insert_nolock(i);
}

static void prefs_free_array(Pref *array, size_t count) {
  if (!array) return;
  for (size_t i = 0; i < count; ++i) {
    free(array[i].key);
    free(array[i].val);
  }
  free(array);
}

static int prefs_read_file(const char *path, uint8_t **data_out, size_t *size_out) {
  struct stat st;
  *data_out = NULL;
  *size_out = 0;
  if (stat(path, &st) != 0 || st.st_size <= 0 || (uint64_t)st.st_size > PREFS_MAX_FILE)
    return -1;
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  const size_t size = (size_t)st.st_size;
  uint8_t *data = malloc(size);
  if (!data) { fclose(f); return -1; }
  const size_t got = fread(data, 1, size, f);
  const int close_ok = fclose(f) == 0;
  if (got != size || !close_ok) {
    free(data);
    return -1;
  }
  *data_out = data;
  *size_out = size;
  return 0;
}

static int prefs_parse_v2(const uint8_t *data, size_t size, Pref **out, size_t *count_out) {
  if (size < sizeof(PrefHeaderV2)) return -1;
  PrefHeaderV2 header;
  memcpy(&header, data, sizeof(header));
  if (header.magic != PREFS_MAGIC_V2 || header.count > MAX_PREFS ||
      header.payload_size != size - sizeof(header) ||
      prefs_checksum(data + sizeof(header), header.payload_size) != header.checksum)
    return -1;

  Pref *loaded = calloc(header.count ? header.count : 1, sizeof(*loaded));
  if (!loaded) return -1;
  const uint8_t *p = data + sizeof(header);
  const uint8_t *end = data + size;
  size_t count = 0;
  for (; count < header.count; ++count) {
    uint32_t key_len, val_len;
    if ((size_t)(end - p) < 8) goto bad;
    memcpy(&key_len, p, 4); p += 4;
    memcpy(&val_len, p, 4); p += 4;
    if (key_len > PREFS_MAX_KEY || val_len > PREFS_MAX_VALUE ||
        (uint64_t)key_len + val_len > (uint64_t)(end - p)) goto bad;
    loaded[count].key = malloc((size_t)key_len + 1);
    loaded[count].val = malloc((size_t)val_len + 1);
    if (!loaded[count].key || !loaded[count].val) goto bad;
    memcpy(loaded[count].key, p, key_len); p += key_len;
    memcpy(loaded[count].val, p, val_len); p += val_len;
    loaded[count].key[key_len] = 0;
    loaded[count].val[val_len] = 0;
  }
  if (p != end) goto bad;
  *out = loaded;
  *count_out = count;
  return 0;
bad:
  prefs_free_array(loaded, header.count);
  return -1;
}

static int prefs_parse_v1(const uint8_t *data, size_t size, Pref **out, size_t *count_out) {
  if (size < 4) return -1;
  uint32_t magic;
  memcpy(&magic, data, 4);
  if (magic != PREFS_MAGIC_V1) return -1;
  Pref *loaded = calloc(MAX_PREFS, sizeof(*loaded));
  if (!loaded) return -1;
  const uint8_t *p = data + 4;
  const uint8_t *end = data + size;
  size_t count = 0;
  while (p < end) {
    uint16_t key_len, val_len;
    // The previous build accepted a valid prefix of a truncated v1 file. Keep
    // that recovery property so users with an already-damaged old save can be
    // migrated instead of being reset to an empty profile.
    if (count >= MAX_PREFS || (size_t)(end - p) < 4) {
      if (count) break;
      goto bad;
    }
    memcpy(&key_len, p, 2); p += 2;
    memcpy(&val_len, p, 2); p += 2;
    if (!key_len || (uint64_t)key_len + val_len > (uint64_t)(end - p)) {
      if (count) break;
      goto bad;
    }
    loaded[count].key = malloc((size_t)key_len + 1);
    loaded[count].val = malloc((size_t)val_len + 1);
    if (!loaded[count].key || !loaded[count].val) goto bad;
    memcpy(loaded[count].key, p, key_len); p += key_len;
    memcpy(loaded[count].val, p, val_len); p += val_len;
    loaded[count].key[key_len] = 0;
    loaded[count].val[val_len] = 0;
    count++;
  }
  *out = loaded;
  *count_out = count;
  return 0;
bad:
  prefs_free_array(loaded, MAX_PREFS);
  return -1;
}

static int prefs_load_candidate(const char *path, int *legacy_out) {
  uint8_t *data = NULL;
  size_t size = 0, count = 0;
  Pref *loaded = NULL;
  if (prefs_read_file(path, &data, &size) != 0) return -1;
  int legacy = 0;
  int ok = prefs_parse_v2(data, size, &loaded, &count);
  if (ok != 0) {
    ok = prefs_parse_v1(data, size, &loaded, &count);
    legacy = ok == 0;
  }
  free(data);
  if (ok != 0) return -1;
  for (size_t i = 0; i < count; ++i) prefs[i] = loaded[i];
  free(loaded); // strings are now owned by prefs[]
  prefs_count = count;
  pref_hash_rebuild();
  if (legacy_out) *legacy_out = legacy;
  return 0;
}

static void prefs_load(void) {
  typedef struct { const char *path; time_t mtime; int priority; } Candidate;
  Candidate c[] = {
    /* A valid .tmp exists only when a transaction did not complete. Prefer it
     * over an equally-timestamped primary (FAT timestamps can be coarse). */
    { PREFS_FILE, 0, 2 }, { PREFS_TMP_FILE, 0, 3 }, { PREFS_BAK_FILE, 0, 1 }
  };
  for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); ++i) {
    struct stat st;
    if (stat(c[i].path, &st) == 0) c[i].mtime = st.st_mtime;
  }
  for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); ++i)
    for (unsigned j = i + 1; j < sizeof(c)/sizeof(c[0]); ++j)
      if (c[j].mtime > c[i].mtime || (c[j].mtime == c[i].mtime && c[j].priority > c[i].priority)) {
        Candidate t = c[i]; c[i] = c[j]; c[j] = t;
      }

  int legacy = 0;
  for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); ++i) {
    if (!c[i].mtime) continue;
    if (prefs_load_candidate(c[i].path, &legacy) == 0) {
      if (legacy || strcmp(c[i].path, PREFS_FILE)) {
        prefs_dirty = 1;
        prefs_generation = 1;
      }
      return;
    }
  }
}

static int prefs_serialize_locked(uint8_t **data_out, size_t *size_out, uint64_t *generation_out) {
  size_t payload = 0;
  for (size_t i = 0; i < prefs_count; ++i) {
    const size_t key_len = strlen(prefs[i].key);
    const size_t val_len = strlen(prefs[i].val);
    if (key_len > PREFS_MAX_KEY || val_len > PREFS_MAX_VALUE ||
        payload > PREFS_MAX_FILE - 8 - key_len - val_len) return -1;
    payload += 8 + key_len + val_len;
  }
  if (payload > UINT32_MAX || sizeof(PrefHeaderV2) + payload > PREFS_MAX_FILE) return -1;
  const size_t total = sizeof(PrefHeaderV2) + payload;
  uint8_t *data = malloc(total);
  if (!data) return -1;
  uint8_t *p = data + sizeof(PrefHeaderV2);
  for (size_t i = 0; i < prefs_count; ++i) {
    const uint32_t key_len = (uint32_t)strlen(prefs[i].key);
    const uint32_t val_len = (uint32_t)strlen(prefs[i].val);
    memcpy(p, &key_len, 4); p += 4;
    memcpy(p, &val_len, 4); p += 4;
    memcpy(p, prefs[i].key, key_len); p += key_len;
    memcpy(p, prefs[i].val, val_len); p += val_len;
  }
  PrefHeaderV2 header = {
    .magic = PREFS_MAGIC_V2,
    .count = (uint32_t)prefs_count,
    .payload_size = (uint32_t)payload,
    .checksum = prefs_checksum(data + sizeof(PrefHeaderV2), payload),
  };
  memcpy(data, &header, sizeof(header));
  *data_out = data;
  *size_out = total;
  *generation_out = prefs_generation;
  return 0;
}

static int prefs_validate_v2_file(const char *path) {
  uint8_t *data = NULL; size_t size = 0;
  if (prefs_read_file(path, &data, &size) != 0) return -1;
  int ok = -1;
  if (size >= sizeof(PrefHeaderV2)) {
    PrefHeaderV2 h; memcpy(&h, data, sizeof(h));
    if (h.magic == PREFS_MAGIC_V2 && h.payload_size == size - sizeof(h) &&
        h.count <= MAX_PREFS && prefs_checksum(data + sizeof(h), h.payload_size) == h.checksum)
      ok = 0;
  }
  free(data);
  return ok;
}

static int prefs_write_transaction(const uint8_t *data, size_t size) {
  remove(PREFS_TMP_FILE);
  FILE *f = fopen(PREFS_TMP_FILE, "wb");
  if (!f) return -1;

  const size_t written = fwrite(data, 1, size, f);
  if (written != size) {
    fclose(f);
    return -1;
  }
  if (fflush(f) != 0) {
    fclose(f);
    return -1;
  }
  /* Some Switch filesystem backends may reject fsync(). A checksum readback
   * below is the correctness check; shutdown performs the device commit. */
  (void)fsync(fileno(f));
  if (fclose(f) != 0) return -1;
  if (prefs_validate_v2_file(PREFS_TMP_FILE) != 0) return -1;

  struct stat st;
  if (stat(PREFS_FILE, &st) == 0) {
    remove(PREFS_BAK_FILE);
    if (rename(PREFS_FILE, PREFS_BAK_FILE) != 0) return -1;
  }
  if (rename(PREFS_TMP_FILE, PREFS_FILE) != 0) {
    if (stat(PREFS_FILE, &st) != 0) rename(PREFS_BAK_FILE, PREFS_FILE);
    return -1;
  }
  return prefs_validate_v2_file(PREFS_FILE);
}

static int prefs_write_snapshot(void) {
  uint8_t *data = NULL;
  size_t size = 0;
  uint64_t generation = 0;
  pthread_mutex_lock(&prefs_mutex);
  const int serialized = prefs_serialize_locked(&data, &size, &generation);
  pthread_mutex_unlock(&prefs_mutex);
  if (serialized != 0) return -1;
  const int result = prefs_write_transaction(data, size);
  free(data);

  pthread_mutex_lock(&prefs_mutex);
  if (result == 0) {
    if (generation > prefs_saved_generation) prefs_saved_generation = generation;
    if (generation == prefs_generation) prefs_dirty = 0;
    prefs_write_error = 0;
  } else {
    prefs_write_error = 1;
  }
  pthread_cond_broadcast(&prefs_cond);
  pthread_mutex_unlock(&prefs_mutex);
  return result;
}

static void *prefs_worker_main(void *unused) {
  (void)unused;
  for (;;) {
    pthread_mutex_lock(&prefs_mutex);
    while (!prefs_dirty && !prefs_stop)
      pthread_cond_wait(&prefs_cond, &prefs_mutex);
    if (prefs_stop && !prefs_dirty) {
      pthread_mutex_unlock(&prefs_mutex);
      break;
    }
    uint64_t observed = prefs_generation;
    const int forced = prefs_force_flush || prefs_stop;
    prefs_force_flush = 0;
    pthread_mutex_unlock(&prefs_mutex);

    if (!forced) usleep(PREFS_APPLY_DEBOUNCE_US);

    pthread_mutex_lock(&prefs_mutex);
    if (!prefs_stop && !forced && observed != prefs_generation) {
      pthread_mutex_unlock(&prefs_mutex);
      continue; // coalesce a burst of Android apply() calls into one SD write
    }
    pthread_mutex_unlock(&prefs_mutex);

    const int result = prefs_write_snapshot();
    if (result != 0) {
      // Do not hammer a missing/full SD card. Wait until a later mutation or
      // explicit commit asks for another attempt.
      pthread_mutex_lock(&prefs_mutex);
      if (prefs_stop) {
        pthread_mutex_unlock(&prefs_mutex);
        break;
      }
      const uint64_t failed_generation = prefs_generation;
      while (!prefs_stop && !prefs_force_flush && prefs_generation == failed_generation)
        pthread_cond_wait(&prefs_cond, &prefs_mutex);
      pthread_mutex_unlock(&prefs_mutex);
    }
  }
  return NULL;
}


static void prefs_start_worker(void) {
  if (prefs_thread_started) return;
  if (pthread_create(&prefs_thread, NULL, prefs_worker_main, NULL) == 0) {
    prefs_thread_started = 1;
    if (prefs_dirty) pthread_cond_signal(&prefs_cond);
  }
}

static void prefs_apply_async(void) {
  pthread_mutex_lock(&prefs_mutex);
  const int dirty = prefs_dirty;
  const int threaded = prefs_thread_started;
  if (dirty && threaded) {
    if (prefs_write_error) prefs_force_flush = 1; // retry a previous failed apply
    prefs_write_error = 0;
    pthread_cond_signal(&prefs_cond);
  }
  pthread_mutex_unlock(&prefs_mutex);
  if (dirty && !threaded) {
    // Worker creation should only fail under severe resource pressure. Preserve
    // correctness in that case, even though this one fallback is synchronous.
    prefs_write_snapshot();
  }
}

static void prefs_commit_sync(void) {
  pthread_mutex_lock(&prefs_mutex);
  if (!prefs_dirty) { pthread_mutex_unlock(&prefs_mutex); return; }
  const uint64_t target = prefs_generation;
  if (!prefs_thread_started) {
    pthread_mutex_unlock(&prefs_mutex);
    prefs_write_snapshot();
    return;
  }
  prefs_write_error = 0;
  prefs_force_flush = 1;
  pthread_cond_signal(&prefs_cond);
  while (prefs_saved_generation < target && !prefs_write_error)
    pthread_cond_wait(&prefs_cond, &prefs_mutex);
  pthread_mutex_unlock(&prefs_mutex);
}

static char *pref_dup(const char *key, const char *dflt) {
  pthread_mutex_lock(&prefs_mutex);
  const int index = pref_find_nolock(key);
  const char *value = index >= 0 ? prefs[index].val : dflt;
  char *copy = value ? strdup(value) : NULL;
  pthread_mutex_unlock(&prefs_mutex);
  return copy;
}

static int pref_has(const char *key) {
  pthread_mutex_lock(&prefs_mutex);
  const int found = pref_find_nolock(key) >= 0;
  pthread_mutex_unlock(&prefs_mutex);
  return found;
}

static void *pref_make_jni_string(const char *key, const char *dflt) {
  char *value = pref_dup(key, dflt);
  void *result = jni_make_string(value ? value : "");
  free(value);
  return result;
}

enum {
  PREF_SET_UNCHANGED = 0,
  PREF_SET_CHANGED = 1,
  PREF_SET_NOMEM = -1,
  PREF_SET_FULL = -2,
};

static int pref_set(const char *key, const char *val) {
  key = key ? key : "";
  val = val ? val : "";
  pthread_mutex_lock(&prefs_mutex);
  int index = pref_find_nolock(key);
  if (index >= 0) {
    if (!strcmp(prefs[index].val, val)) {
      pthread_mutex_unlock(&prefs_mutex);
      return PREF_SET_UNCHANGED;
    }
    char *copy = strdup(val);
    if (!copy) {
      pthread_mutex_unlock(&prefs_mutex);
      return PREF_SET_NOMEM;
    }
    free(prefs[index].val);
    prefs[index].val = copy;
  } else if (prefs_count < MAX_PREFS) {
    char *key_copy = strdup(key);
    char *val_copy = strdup(val);
    if (!key_copy || !val_copy) {
      free(key_copy); free(val_copy);
      pthread_mutex_unlock(&prefs_mutex);
      return PREF_SET_NOMEM;
    }
    const size_t new_index = prefs_count++;
    prefs[new_index].key = key_copy;
    prefs[new_index].val = val_copy;
    pref_hash_insert_nolock(new_index);
  } else {
    pthread_mutex_unlock(&prefs_mutex);
    return PREF_SET_FULL;
  }
  prefs_generation++;
  prefs_dirty = 1;
  prefs_write_error = 0;
  pthread_mutex_unlock(&prefs_mutex);
  return PREF_SET_CHANGED;
}


// InAppPurchaseStore is a different Android data source from SharedPreferences.
// These fields are one-shot native<->Java handoff state; persisting them in the
// player's save caused needless SD writes and could replay stale purchases.
typedef struct {
  int coins, gems, paints, adfree, bundle, error;
  char product[160];
} HcrIapPending;
static HcrIapPending freeshop_pending;

static void freeshop_reset_pending(void) {
  memset(&freeshop_pending, 0, sizeof(freeshop_pending));
}

static void freeshop_apply_purchase(const char *product_id) {
  HcrShopReward reward = { HCR_SHOP_REWARD_NONE, 0 };
  if (!hcr_lookup_shop_reward(product_id, &reward)) return;
  if (freeshop_pending.product[0]) return;

  // Preserve the existing port's billing-callback behaviour: a completed
  // purchase also reports the ad-free handoff until native resetIAP().
  freeshop_pending.adfree = 1;
  switch (reward.kind) {
    case HCR_SHOP_REWARD_COINS:  freeshop_pending.coins += reward.amount; break;
    case HCR_SHOP_REWARD_GEMS:   freeshop_pending.gems += reward.amount; break;
    case HCR_SHOP_REWARD_PAINTS: freeshop_pending.paints += reward.amount; break;
    case HCR_SHOP_REWARD_BUNDLE:
      if (reward.amount > freeshop_pending.bundle) freeshop_pending.bundle = reward.amount;
      break;
    case HCR_SHOP_REWARD_NONE:
    default: break;
  }
  freeshop_pending.error = 0;
  snprintf(freeshop_pending.product, sizeof(freeshop_pending.product), "%s", product_id);
}

// Cocos2d-x appends save-file names directly, so Android's writable path
// contract requires a trailing slash.
static const char *data_dir(void) {
  static char dir[256];
  if (!dir[0]) {
    if (!getcwd(dir, sizeof(dir)) || !dir[0]) strcpy(dir, ".");
    size_t n = strlen(dir);
    if (n && dir[n - 1] != '/' && n + 1 < sizeof(dir)) {
      dir[n] = '/';
      dir[n + 1] = 0;
    }
  }
  return dir;
}

// ---------------------------------------------------------------------------
// native -> Java method dispatch (by method name; the signature disambiguates
// the JNI slot, so name collisions across classes are rare)
// ---------------------------------------------------------------------------

static void *call_object(FakeID *id, va_list va) {
  const char *n = id->name;
  // JniHelper's default class loader: getClassLoader() must return non-null and
  // loadClass(name) must return a usable jclass, or class lookup NULL-derefs.
  if (!strcmp(n, "getClassLoader"))
    return get_class("java/lang/ClassLoader");
  if (!strcmp(n, "loadClass"))
    return get_class(obj_str(va_arg(va, void *)));
  // the Android Context / AssetManager the engine pulls off the activity;
  // these must be non-null (SpriteStudio's asset load derefs them)
  if (!strcmp(n, "getContext") || !strcmp(n, "getApplicationContext") ||
      !strcmp(n, "getActivity") || !strcmp(n, "getBaseContext"))
    return jni_make_thiz();
  if (!strcmp(n, "getAssets") || !strcmp(n, "getAssetManager"))
    return get_class("android/content/res/AssetManager");
  if (!strcmp(n, "getCocos2dxWritablePath") || !strcmp(n, "getWritablePath"))
    return jni_make_string(data_dir());
  if (!strcmp(n, "getCocos2dxPackageName") || !strcmp(n, "getPackageName"))
    return jni_make_string(HCR_PACKAGE);
  if (!strcmp(n, "getFilesDir") || !strcmp(n, "getFilesDirectory") ||
      !strcmp(n, "getCocos2dxCachePath"))
    return jni_make_string(data_dir());
  if (!strcmp(n, "getCurrentLanguage") || !strcmp(n, "getCurrentLanguageCode"))
    return jni_make_string("en");
  if (!strcmp(n, "getDeviceLanguage"))
    return jni_make_string("en");
  if (!strcmp(n, "getDeviceModel"))
    return jni_make_string("Nintendo Switch");
  if (!strcmp(n, "getAssetsPath"))
    return jni_make_string(ASSETS_DIR);
  if (!strcmp(n, "getAndroidVersion"))
    return jni_make_string("10");
  if (!strcmp(n, "getVersion") || !strcmp(n, "getSystemVersion"))
    return jni_make_string("1.0");
  if (!strcmp(n, "getFirebaseRemoteConfigString")) {
    (void)va_arg(va, void *); // key
    return jni_make_string(obj_str(va_arg(va, void *))); // supplied default
  }
  // HCR encrypts preference keys and values before passing them through the
  // Java bridge.  The local port has no Android Keystore, so preserve the
  // contract with a reversible identity transform and the existing prefs map.
  if (!strcmp(n, "aesEncrypt"))
    return jni_make_string(obj_str(va_arg(va, void *)));
  if (!strcmp(n, "retrieveDefaultsString")) {
    const char *key = obj_str(va_arg(va, void *));
    // MainActivity uses SharedPreferences.getString(key, ""); it never
    // returns null. The native save loader distinguishes an empty first-run
    // value from a null JNI reference.
    return pref_make_jni_string(key, "");
  }
  if (!strcmp(n, "aesDecrypt")) {
    void *value = va_arg(va, void *);
    return value ? jni_make_string(obj_str(value)) : NULL;
  }
  if (!strcmp(n, "getStringForKey") || !strcmp(n, "getSettingString")) {
    const char *key = obj_str(va_arg(va, void *));
    const char *dflt = obj_str(va_arg(va, void *));
    char *value = pref_dup(key, NULL);
    void *result = jni_make_string(value ? value : (dflt ? dflt : ""));
    free(value);
    return result;
  }
  // FileUtilsAndroid.getObbAssetFileDescriptor(path) -> long[3]{fd,start,len}
  if (!strcmp(id->cls, "java/util/HashMap") && !strcmp(n, "put")) {
    (void)va_arg(va, void *);
    (void)va_arg(va, void *);
    return NULL;
  }
  if (!strcmp(n, "getObbAssetFileDescriptor")) {
    const char *path = obj_str(va_arg(va, void *));
    AAsset *a = AAssetManager_open_fake(asset_manager(), path, 0);
    if (!a) return NULL;
    int64_t start = 0, len = 0;
    int fd = AAsset_openFileDescriptor64_fake(a, &start, &len);
    AAsset_close_fake(a);
    if (fd < 0) return NULL;
    int64_t *arr = malloc(3 * sizeof(int64_t));
    arr[0] = fd; arr[1] = start; arr[2] = len;
    return make_pri_array_adopt(arr, 3, 8);
  }
  (void)va;
  return NULL;
}

static juint call_int(FakeID *id, va_list va) {
  const char *n = id->name;
  if (!strcmp(n, "getBoolForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int dflt = va_arg(va, int);
    char *v = pref_dup(key, NULL);
    const juint result = v ? (juint)(!strcmp(v, "1") || !strcasecmp(v, "true")) : (juint)dflt;
    free(v);
    return result;
  }
  if (!strcmp(n, "getIntegerForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int dflt = va_arg(va, int);
    char *v = pref_dup(key, NULL);
    const juint result = v ? (juint)atoi(v) : (juint)dflt;
    free(v);
    return result;
  }
  if (!strcmp(n, "getFirebaseRemoteConfigBool")) {
    (void)va_arg(va, void *); // key
    return (juint)va_arg(va, int); // supplied default
  }
  if (!strcmp(n, "getFirebaseRemoteConfigInt") || !strcmp(n, "getSettingInt")) {
    (void)va_arg(va, void *); // key
    return (juint)va_arg(va, int); // supplied default
  }
  if (!strcmp(n, "playEffect")) {
    const char *path = obj_str(va_arg(va, void *));
    int loop = va_arg(va, int);
    float left = (float)va_arg(va, double);
    float right = (float)va_arg(va, double);
    return (juint)cocos_audio_play_effect(path, loop, left, right);
  }
  if (!strcmp(n, "isBackgroundMusicPlaying"))
    return (juint)cocos_audio_background_playing();
  if (!strcmp(n, "hasValue"))
    return (juint)pref_has(obj_str(va_arg(va, void *)));
  if (!strcmp(n, "getMarketVariation") || !strcmp(n, "isTv") ||
      !strcmp(n, "isGoogleSignedIn") || !strcmp(n, "isPurchaseStillGoingOn") ||
      !strcmp(n, "isRewardedInterstitialLoaded") || !strcmp(n, "isInterstitialLoadedGroup"))
    return 0;
  if (!strcmp(n, "hasVideoCampaigns")) {
    (void)va_arg(va, int);
    return 0;
  }
  // storage permission: on Switch the game folder is fully accessible, so
  // report "granted". Returning 0 makes the game show its Android permission
  // dialog and drive an async grant flow (Java) that we can't complete, which
  // corrupts the scene graph -> crash in Node::visit.
  if (!strcmp(n, "checkPermission") || !strcmp(n, "hasPermission") ||
      !strcmp(n, "isPermissionGranted") || !strcmp(n, "isPermissionCheck") ||
      !strcmp(n, "checkStoragePermission"))
    return 1;
  // the game data (assets/ + .cpk) is already local on the SD card, so report
  // the expansion/OBB as present -> the game skips its download flow (the
  // "Getting ready to download game" prompt) and proceeds.
  if (!strcmp(n, "isObbCheckExist") || !strcmp(n, "isObbExist") ||
      !strcmp(n, "isObbMounted") || !strcmp(n, "checkObb"))
    return 1;
  if (!strcmp(n, "isNetworkConnect") || !strcmp(n, "isNetworkConnected") ||
      !strcmp(n, "isNetworkAvailable") || !strcmp(n, "hasActiveInternetConnection"))
    return (juint)hcr_http_network_available();
  if (!strcmp(n, "getIAPAdFree"))
    return (juint)freeshop_pending.adfree;
  if (!strcmp(n, "getIAPBundle"))
    return (juint)freeshop_pending.bundle;
  if (!strcmp(n, "getIAPCoins"))
    return (juint)freeshop_pending.coins;
  if (!strcmp(n, "getIAPGems"))
    return (juint)freeshop_pending.gems;
  if (!strcmp(n, "getIAPPaints"))
    return (juint)freeshop_pending.paints;
  if (!strcmp(n, "getIAPError"))
    return (juint)freeshop_pending.error;
  // Other billing flags are not implemented by the local free-shop bridge.
  if (!strncmp(n, "getIAP", 6) || !strcmp(n, "hasInstallReward") ||
      !strcmp(n, "isFacebookLikeIAPPerformed"))
    return 0;
  if (!strcmp(n, "getDPI")) return 320;
  if (!strcmp(n, "getDeviceRotation")) return 0;
  if (!strcmp(n, "openURL")) return 0;
  (void)va;
  return 0;
}

static uint64_t call_long(FakeID *id, va_list va) {
  if (!strcmp(id->name, "getLongForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int64_t dflt = va_arg(va, int64_t);
    char *value = pref_dup(key, NULL);
    const uint64_t result = value ? (uint64_t)strtoll(value, NULL, 10) : (uint64_t)dflt;
    free(value);
    return result;
  }
  return 0;
}

static double call_double(FakeID *id, va_list va) {
  const char *n = id->name;
  if (!strcmp(n, "getBackgroundMusicVolume"))
    return cocos_audio_background_volume();
  if (!strcmp(n, "getEffectsVolume"))
    return cocos_audio_effects_volume();
  if (!strcmp(n, "getFloatForKey") || !strcmp(n, "getDoubleForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    double dflt = va_arg(va, double);   // float/double default (promoted)
    char *value = pref_dup(key, NULL);
    const double result = value ? strtod(value, NULL) : dflt;
    free(value);
    return result;
  }
  (void)va;
  return 0.0;
}

static float call_float(FakeID *id, va_list va) {
  return (float)call_double(id, va);
}

static void call_void(FakeID *id, va_list va) {
  const char *n = id->name;
  // Cocos2d-x SimpleAudioEngine's Android implementation is Java-only. Route
  // those callbacks to the SDL mixer used by this port.
  if (!strcmp(n, "preloadEffect")) {
    cocos_audio_preload(obj_str(va_arg(va, void *))); return;
  }
  if (!strcmp(n, "stopEffect")) {
    cocos_audio_stop_effect(va_arg(va, int)); return;
  }
  if (!strcmp(n, "pauseEffect")) {
    cocos_audio_pause_effect(va_arg(va, int), 1); return;
  }
  if (!strcmp(n, "resumeEffect")) {
    cocos_audio_pause_effect(va_arg(va, int), 0); return;
  }
  if (!strcmp(n, "stopAllEffects")) { cocos_audio_stop_all_effects(); return; }
  if (!strcmp(n, "pauseAllEffects")) { cocos_audio_pause_all_effects(1); return; }
  if (!strcmp(n, "resumeAllEffects")) { cocos_audio_pause_all_effects(0); return; }
  if (!strcmp(n, "setEffectsVolume")) {
    cocos_audio_set_effects_volume((float)va_arg(va, double)); return;
  }
  if (!strcmp(n, "setEffectVolume")) {
    cocos_audio_set_effect_volume(va_arg(va, int), (float)va_arg(va, double)); return;
  }
  if (!strcmp(n, "setEffectRate")) {
    cocos_audio_set_effect_rate(va_arg(va, int), (float)va_arg(va, double)); return;
  }
  if (!strcmp(n, "playBackgroundMusic")) {
    const char *path = obj_str(va_arg(va, void *));
    cocos_audio_play_background(path, va_arg(va, int)); return;
  }
  if (!strcmp(n, "stopBackgroundMusic")) { cocos_audio_stop_background(); return; }
  if (!strcmp(n, "pauseBackgroundMusic")) { cocos_audio_pause_background(1); return; }
  if (!strcmp(n, "resumeBackgroundMusic")) { cocos_audio_pause_background(0); return; }
  if (!strcmp(n, "rewindBackgroundMusic")) { cocos_audio_rewind_background(); return; }
  if (!strcmp(n, "setBackgroundMusicVolume")) {
    cocos_audio_set_background_volume((float)va_arg(va, double)); return;
  }
  if (!strcmp(n, "unloadEffect")) {
    (void)va_arg(va, void *); // cache is retained until app shutdown
    return;
  }
  // UserDefault setters
  if (!strcmp(n, "setBoolForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int v = va_arg(va, int);
    pref_set(key, v ? "1" : "0"); prefs_apply_async();
    return;
  }
  if (!strcmp(n, "setIntegerForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int v = va_arg(va, int);
    char b[32]; snprintf(b, sizeof(b), "%d", v); pref_set(key, b); prefs_apply_async();
    return;
  }
  if (!strcmp(n, "setFloatForKey") || !strcmp(n, "setDoubleForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    double v = va_arg(va, double);
    char b[64]; snprintf(b, sizeof(b), "%g", v); pref_set(key, b); prefs_apply_async();
    return;
  }
  if (!strcmp(n, "setStringForKey") || !strcmp(n, "setSettingString")) {
    const char *key = obj_str(va_arg(va, void *));
    const char *v = obj_str(va_arg(va, void *));
    pref_set(key, v); prefs_apply_async();
    return;
  }
  // MainActivity.saveDefaultsString() uses SharedPreferences.Editor.apply():
  // update memory immediately, but move the durability write off the game thread.
  if (!strcmp(n, "saveDefaultsString")) {
    const char *key = obj_str(va_arg(va, void *));
    const char *value = obj_str(va_arg(va, void *));
    pref_set(key, value);
    prefs_apply_async();
    return;
  }
  // Java normally launches HttpURLConnection AsyncTasks for these calls. The
  // Switch bridge queues an equivalent request and completes on a later frame.
  if (!strcmp(n, "sendJsonRequestToUrl")) {
    hcr_http_enqueue_popup(obj_str(va_arg(va, void *)));
    return;
  }
  if (!strcmp(n, "sendMissionJsonRequestToUrl")) {
    hcr_http_enqueue_mission(obj_str(va_arg(va, void *)));
    return;
  }
  // MainActivity.resetIAP() acknowledges the one-shot reward handoff after
  // native code has consumed it. Without this, every frame sees the same IAP.
  if (!strcmp(n, "resetIAP")) {
    freeshop_reset_pending();
    return;
  }
  // The Android Java purchase entry point ultimately ends in a billing flow.
  // On Switch we can skip the store entirely and apply the reward immediately.
  if (!strcmp(n, "requestInAppPurchaseGooglePlayNew")) {
    freeshop_apply_purchase(obj_str(va_arg(va, void *)));
    return;
  }
  // NewBillingHandle.setPopupOfferId() normally creates the dynamic native
  // shop item in Java, then getPopupOfferPrices() starts an asynchronous Google
  // Play query. main.c supplies the same item and an immediate offline price;
  // there is therefore no Java/billing operation left to wait for here.
  if (!strcmp(n, "setPopupOfferId")) {
    const char *offer_id = obj_str(va_arg(va, void *));
    if (g_popup_offer_callback) g_popup_offer_callback(offer_id);
    return;
  }
  if (!strcmp(n, "getPopupOfferPrices")) return;
  if (!strcmp(n, "setLongForKey")) {
    const char *key = obj_str(va_arg(va, void *));
    int64_t value = va_arg(va, int64_t);
    char b[32]; snprintf(b, sizeof(b), "%lld", (long long)value);
    pref_set(key, b); prefs_apply_async();
    return;
  }
  if (!strcmp(n, "flush")) {
    // Cocos2dxUserDefault.flush() maps to SharedPreferences.Editor.commit().
    prefs_commit_sync();
    return;
  }
  if (!strcmp(n, "setAnimationInterval") || !strcmp(n, "splashScreenHasCompleted"))
    return;
  // Android-only analytics, achievements and ad hooks have no Switch side effect.
  if (!strcmp(n, "debugStringOnAndroid")) {
    if (strstr(id->sig, "Ljava/lang/String;")) (void)va_arg(va, void *);
    return;
  }
  if (!strcmp(n, "startAdvertisements") || !strcmp(n, "startAdView") ||
      !strcmp(n, "stopAdView") || !strcmp(n, "trackPage") ||
      !strcmp(n, "trackEvent") || !strcmp(n, "unlockAchievement") ||
      !strcmp(n, "setAchievementSteps") || !strcmp(n, "fetchCountryCode") ||
      !strcmp(n, "disableAdManagerPopupDialogs") ||
      !strcmp(n, "onFinishedAssetLoader") || !strcmp(n, "enterInGame") ||
      !strcmp(n, "leaveInGame") || !strcmp(n, "loadInterstitialFromGame") ||
      !strcmp(n, "loadRewardedVideoFromGame"))
    return;
  if (!strcmp(n, "showConsentFormIfRequired")) {
    jni_consent_form_requested = 1;
    return;
  }
  // lifecycle / no-op device hooks
  // Activity.finish() only closes an Android Activity. It must not terminate
  // the Switch process: HCR uses it in Android-only UI flows during startup.
  if (!strcmp(n, "finish")) {
    return;
  }
  if (!strcmp(n, "terminateProcessJNI") || !strcmp(n, "appTerminate") ||
      !strcmp(n, "appEnd")) {
    jni_quit_requested = 1;
    return;
  }
  (void)va;
}

int jni_take_consent_form_request(void) {
  int requested = jni_consent_form_requested;
  jni_consent_form_requested = 0;
  return requested;
}

// ---------------------------------------------------------------------------
// JNIEnv implementations
// ---------------------------------------------------------------------------
static juint j_GetVersion(void *env) { (void)env; return JNI_VERSION_1_6; }
static void *j_FindClass(void *env, const char *name) { (void)env; return get_class(name); }
static void *j_GetObjectClass(void *env, void *obj) { (void)env; (void)obj; return get_class("?"); }
static void *j_GetMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; FakeObject *c = cls; return get_id(c && c->tag == TAG_CLASS ? c->label : "", name, sig);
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
static juint j_EnsureLocalCapacity(void *env, int cap) { (void)env; (void)cap; return 0; }

static juint j_PushLocalFrame(void *env, int cap) {
  (void)env; (void)cap;
  mutexLock(&locals_lock);
  if (frame_top < MAX_FRAMES) frames[frame_top++] = locals_top;
  mutexUnlock(&locals_lock);
  return 0;
}
static void *j_PopLocalFrame(void *env, void *result) {
  (void)env;
  mutexLock(&locals_lock);
  const int mark = frame_top > 0 ? frames[--frame_top] : 0;
  for (int i = mark; i < locals_top; i++) if (locals[i] != result) free_ref(locals[i]);
  locals_top = mark;
  if (result && locals_top < MAX_LOCALS) locals[locals_top++] = result;
  mutexUnlock(&locals_lock);
  return result;
}

// Call<type>Method (instance + static share name dispatch)
#define CALL_VARIADIC(fn, ret_t, dispatch) \
  static ret_t fn(void *env, void *recv, FakeID *id, ...) { \
    (void)env; (void)recv; va_list va; va_start(va, id); \
    ret_t r = dispatch(id, va); va_end(va); return r; } \
  static ret_t fn##V(void *env, void *recv, FakeID *id, va_list va) { \
    (void)env; (void)recv; return dispatch(id, va); }

CALL_VARIADIC(j_CallObjectMethod, void *, call_object)
CALL_VARIADIC(j_CallIntMethod, juint, call_int)
CALL_VARIADIC(j_CallBooleanMethod, juint, call_int)
CALL_VARIADIC(j_CallLongMethod, uint64_t, call_long)
CALL_VARIADIC(j_CallDoubleMethod, double, call_double)
CALL_VARIADIC(j_CallFloatMethod, float, call_float)

static void j_CallVoidMethod(void *env, void *recv, FakeID *id, ...) {
  (void)env; (void)recv; va_list va; va_start(va, id); call_void(id, va); va_end(va);
}
static void j_CallVoidMethodV(void *env, void *recv, FakeID *id, va_list va) {
  (void)env; (void)recv; call_void(id, va);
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
#define j_CallStaticDoubleMethod   j_CallDoubleMethod
#define j_CallStaticDoubleMethodV  j_CallDoubleMethodV
#define j_CallStaticVoidMethod     j_CallVoidMethod
#define j_CallStaticVoidMethodV    j_CallVoidMethodV

// strings
static void *j_NewStringUTF(void *env, const char *utf) { (void)env; return jni_make_string(utf); }
static const char *j_GetStringUTFChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0; return obj_str(jstr);
}
static void j_ReleaseStringUTFChars(void *env, void *jstr, const char *utf) { (void)env; (void)jstr; (void)utf; }
static juint j_GetStringUTFLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }
static juint j_GetStringLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }

// UTF-16 string access: cocos2d::StringUtils::getStringUTFCharsJNI() (used by
// JniHelper::jstring2string for every Java->std::string conversion) reads via
// GetStringChars + GetStringLength, not GetStringUTFChars. Our fake strings are
// ASCII, so widen byte-per-byte to jchar.
static const uint16_t *j_GetStringChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env;
  if (is_copy) *is_copy = 1;
  const char *s = obj_str(jstr);
  size_t n = strlen(s);
  uint16_t *buf = malloc((n + 1) * sizeof(uint16_t));
  if (!buf) return NULL;
  for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)s[i];
  buf[n] = 0;
  return buf;
}
static void j_ReleaseStringChars(void *env, void *jstr, const uint16_t *chars) {
  (void)env; (void)jstr; free((void *)chars);
}

// arrays
static juint j_GetArrayLength(void *env, void *arr) {
  (void)env; FakeObjArray *a = arr;
  if (a && (a->tag == TAG_PRIARR || a->tag == TAG_OBJARR)) return a->len;
  return 0;
}
static void *j_NewByteArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewIntArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_NewFloatArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_NewLongArray(void *env, int len) { (void)env; return new_pri_array(len, 8); }

static void *j_GetPriArrayElements(void *env, void *arr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0;
  FakePriArray *a = arr; return (a && a->tag == TAG_PRIARR) ? a->data : NULL;
}
static void j_ReleasePriArrayElements(void *env, void *arr, void *elems, int mode) {
  (void)env; (void)arr; (void)elems; (void)mode;
}
static void j_GetPriArrayRegion(void *env, void *arr, int start, int len, void *buf) {
  (void)env; FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy(buf, (char *)a->data + (size_t)start * a->elem_size, (size_t)len * a->elem_size);
}
static void j_SetPriArrayRegion(void *env, void *arr, int start, int len, const void *buf) {
  (void)env; FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy((char *)a->data + (size_t)start * a->elem_size, buf, (size_t)len * a->elem_size);
}

// misc
static juint j_RegisterNatives(void *env, void *cls, void *methods, int n) {
  (void)env; (void)cls; (void)methods; (void)n; return 0;
}
static juint j_GetJavaVM(void *env, void **vm) { (void)env; *vm = fake_vm; return JNI_OK; }
static juint j_ExceptionCheck(void *env) { (void)env; return 0; }
static void *j_ExceptionOccurred(void *env) { (void)env; return NULL; }
static void j_void1(void *env) { (void)env; }
static juint j_unimplemented(void) { return 0; }

// ---------------------------------------------------------------------------
// table assembly (JNI spec indices)
// ---------------------------------------------------------------------------
static uintptr_t env_table[233];
static uintptr_t *env_table_ptr = env_table;
void *fake_env = &env_table_ptr;

static juint vm_DestroyJavaVM(void *vm) { (void)vm; return JNI_OK; }
static juint vm_AttachCurrentThread(void *vm, void **env, void *args) {
  (void)vm; (void)args; if (env) *env = fake_env; return JNI_OK;
}
static juint vm_DetachCurrentThread(void *vm) { (void)vm; return JNI_OK; }
static juint vm_GetEnv(void *vm, void **env, int version) {
  (void)vm; (void)version; if (env) *env = fake_env; return JNI_OK;
}
static uintptr_t vm_table[8];
static uintptr_t *vm_table_ptr = vm_table;
void *fake_vm = &vm_table_ptr;

void jni_init(void) {
  mutexInit(&locals_lock);
  prefs_load();
  prefs_start_worker();

  for (int i = 0; i < 233; i++) env_table[i] = (uintptr_t)j_unimplemented;

  env_table[4]   = (uintptr_t)j_GetVersion;
  env_table[6]   = (uintptr_t)j_FindClass;
  env_table[15]  = (uintptr_t)j_ExceptionOccurred;
  env_table[16]  = (uintptr_t)j_void1;  // ExceptionDescribe
  env_table[17]  = (uintptr_t)j_void1;  // ExceptionClear
  env_table[19]  = (uintptr_t)j_PushLocalFrame;
  env_table[20]  = (uintptr_t)j_PopLocalFrame;
  env_table[21]  = (uintptr_t)j_NewGlobalRef;
  env_table[22]  = (uintptr_t)j_DeleteGlobalRef;
  env_table[23]  = (uintptr_t)j_DeleteLocalRef;
  env_table[24]  = (uintptr_t)j_IsSameObject;
  env_table[25]  = (uintptr_t)j_NewLocalRef;
  env_table[26]  = (uintptr_t)j_EnsureLocalCapacity;
  env_table[31]  = (uintptr_t)j_GetObjectClass;
  env_table[33]  = (uintptr_t)j_GetMethodID;
  env_table[34]  = (uintptr_t)j_CallObjectMethod;
  env_table[35]  = (uintptr_t)j_CallObjectMethodV;
  env_table[37]  = (uintptr_t)j_CallBooleanMethod;
  env_table[38]  = (uintptr_t)j_CallBooleanMethodV;
  env_table[49]  = (uintptr_t)j_CallIntMethod;
  env_table[50]  = (uintptr_t)j_CallIntMethodV;
  env_table[53]  = (uintptr_t)j_CallLongMethod;
  env_table[54]  = (uintptr_t)j_CallLongMethodV;
  env_table[57]  = (uintptr_t)j_CallFloatMethod;
  env_table[58]  = (uintptr_t)j_CallFloatMethodV;
  env_table[59]  = (uintptr_t)j_CallDoubleMethod;
  env_table[60]  = (uintptr_t)j_CallDoubleMethodV;
  env_table[61]  = (uintptr_t)j_CallVoidMethod;
  env_table[62]  = (uintptr_t)j_CallVoidMethodV;
  env_table[113] = (uintptr_t)j_GetMethodID;             // GetStaticMethodID
  env_table[114] = (uintptr_t)j_CallStaticObjectMethod;
  env_table[115] = (uintptr_t)j_CallStaticObjectMethodV;
  env_table[117] = (uintptr_t)j_CallStaticBooleanMethod;
  env_table[118] = (uintptr_t)j_CallStaticBooleanMethodV;
  env_table[129] = (uintptr_t)j_CallStaticIntMethod;
  env_table[130] = (uintptr_t)j_CallStaticIntMethodV;
  env_table[132] = (uintptr_t)j_CallStaticLongMethod;
  env_table[133] = (uintptr_t)j_CallStaticLongMethodV;
  env_table[135] = (uintptr_t)j_CallStaticFloatMethod;
  env_table[136] = (uintptr_t)j_CallStaticFloatMethodV;
  env_table[138] = (uintptr_t)j_CallStaticDoubleMethod;
  env_table[139] = (uintptr_t)j_CallStaticDoubleMethodV;
  env_table[141] = (uintptr_t)j_CallStaticVoidMethod;
  env_table[142] = (uintptr_t)j_CallStaticVoidMethodV;
  env_table[144] = (uintptr_t)j_GetMethodID;             // GetStaticFieldID
  env_table[164] = (uintptr_t)j_GetStringLength;
  env_table[165] = (uintptr_t)j_GetStringChars;
  env_table[166] = (uintptr_t)j_ReleaseStringChars;
  env_table[167] = (uintptr_t)j_NewStringUTF;
  env_table[168] = (uintptr_t)j_GetStringUTFLength;
  env_table[169] = (uintptr_t)j_GetStringUTFChars;
  env_table[170] = (uintptr_t)j_ReleaseStringUTFChars;
  env_table[171] = (uintptr_t)j_GetArrayLength;
  env_table[176] = (uintptr_t)j_NewByteArray;
  env_table[179] = (uintptr_t)j_NewIntArray;
  env_table[180] = (uintptr_t)j_NewLongArray;
  env_table[181] = (uintptr_t)j_NewFloatArray;
  for (int i = 183; i <= 190; i++) env_table[i] = (uintptr_t)j_GetPriArrayElements;
  for (int i = 191; i <= 198; i++) env_table[i] = (uintptr_t)j_ReleasePriArrayElements;
  for (int i = 199; i <= 206; i++) env_table[i] = (uintptr_t)j_GetPriArrayRegion;
  for (int i = 207; i <= 214; i++) env_table[i] = (uintptr_t)j_SetPriArrayRegion;
  env_table[215] = (uintptr_t)j_RegisterNatives;
  env_table[219] = (uintptr_t)j_GetJavaVM;
  env_table[222] = (uintptr_t)j_GetPriArrayElements;      // GetPrimitiveArrayCritical
  env_table[223] = (uintptr_t)j_ReleasePriArrayElements;  // ReleasePrimitiveArrayCritical
  env_table[226] = (uintptr_t)j_NewGlobalRef;             // NewWeakGlobalRef
  env_table[227] = (uintptr_t)j_DeleteGlobalRef;          // DeleteWeakGlobalRef
  env_table[228] = (uintptr_t)j_ExceptionCheck;

  vm_table[3] = (uintptr_t)vm_DestroyJavaVM;
  vm_table[4] = (uintptr_t)vm_AttachCurrentThread;
  vm_table[5] = (uintptr_t)vm_DetachCurrentThread;
  vm_table[6] = (uintptr_t)vm_GetEnv;
  vm_table[7] = (uintptr_t)vm_AttachCurrentThread;
}


void jni_flush_prefs(void) {
  prefs_commit_sync();
#ifdef __SWITCH__
  /* Whole-device commit is shutdown-only. */
  (void)fsdevCommitDevice("sdmc");
#endif
  if (!prefs_thread_started) return;
  pthread_mutex_lock(&prefs_mutex);
  prefs_stop = 1;
  pthread_cond_signal(&prefs_cond);
  pthread_mutex_unlock(&prefs_mutex);
  pthread_join(prefs_thread, NULL);
  prefs_thread_started = 0;
}
