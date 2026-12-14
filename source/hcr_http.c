/* Replacement for HCR's Java HttpURLConnection AsyncTasks.
 *
 * V5 keeps all curl/DNS/TLS work off the render thread. The Android game used
 * AsyncTasks; calling curl_multi_perform() from the Switch frame pump could
 * still block for tens to >100 ms during DNS/connect timeouts. One worker does
 * the network transfer and hcr_http_pump() only delivers completed callbacks on
 * the game thread.
 */
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <pthread.h>
#include <switch.h>
#include <curl/curl.h>
#include "hcr_http.h"
#include "jni_fake.h"
#include "config.h"

typedef struct { unsigned char *data; size_t size, capacity; } HttpBuffer;
typedef enum { HCR_HTTP_POPUP, HCR_HTTP_MISSION } HcrHttpKind;
typedef struct {
  CURL *curl;
  HttpBuffer response;
  char *url;
  HcrHttpKind kind;
  CURLcode result;
  long status;
  int started;
  int done;
} HcrHttpRequest;

#define HCR_HTTP_MAX_REQUESTS 4
static HcrHttpRequest *requests[HCR_HTTP_MAX_REQUESTS];
static int request_count, socket_ready, nifm_ready, curl_ready;
static int network_status = -1;
static void *callback_env, *callback_cls;
static HcrHttpJsonCallback popup_callback, mission_callback;
static int local_popup_pending;

static pthread_t http_worker;
static pthread_mutex_t http_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t http_cond = PTHREAD_COND_INITIALIZER;
static int http_worker_started;
static int http_worker_stop;

static size_t http_write(void *data, size_t size, size_t count, void *opaque) {
  HttpBuffer *buffer = opaque;
  const size_t bytes = size * count;
  if (!bytes || bytes > SIZE_MAX - buffer->size) return 0;
  const size_t needed = buffer->size + bytes;
  if (needed > buffer->capacity) {
    size_t cap = buffer->capacity ? buffer->capacity : 4096;
    while (cap < needed) { if (cap > SIZE_MAX / 2) return 0; cap *= 2; }
    unsigned char *grown = realloc(buffer->data, cap);
    if (!grown) return 0;
    buffer->data = grown; buffer->capacity = cap;
  }
  memcpy(buffer->data + buffer->size, data, bytes);
  buffer->size = needed;
  return bytes;
}

int hcr_http_init(void) {
  if (!socket_ready) {
    Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) return 0;
    socket_ready = 1;
  }
  if (!nifm_ready) {
    Result rc = nifmInitialize(NifmServiceType_User);
    if (R_FAILED(rc)) return 0;
    nifm_ready = 1;
  }
  return 1;
}

int hcr_http_network_available(void) {
  // ShopView polls this JNI value while opening. NIFM status calls are
  // synchronous, so cache the result instead of querying it on every poll.
  if (network_status >= 0) return network_status;
  if (!hcr_http_init()) return 0;
  NifmInternetConnectionType type = 0;
  NifmInternetConnectionStatus status = 0;
  u32 strength = 0;
  const Result rc = nifmGetInternetConnectionStatus(&type, &strength, &status);
  network_status = R_SUCCEEDED(rc) && status == NifmInternetConnectionStatus_Connected;
  return network_status;
}

void hcr_http_set_callbacks(void *env, void *cls, HcrHttpJsonCallback popup, HcrHttpJsonCallback mission) {
  callback_env = env; callback_cls = cls; popup_callback = popup; mission_callback = mission;
}

static void request_free(HcrHttpRequest *request) {
  if (!request) return;
  if (request->curl) curl_easy_cleanup(request->curl);
  free(request->response.data); free(request->url); free(request);
}

static void *http_worker_main(void *unused) {
  (void)unused;
  for (;;) {
    HcrHttpRequest *request = NULL;
    pthread_mutex_lock(&http_mutex);
    for (;;) {
      if (http_worker_stop) break;
      for (int i = 0; i < request_count; ++i) {
        if (requests[i] && !requests[i]->started && !requests[i]->done) {
          request = requests[i];
          request->started = 1;
          break;
        }
      }
      if (request || http_worker_stop) break;
      pthread_cond_wait(&http_cond, &http_mutex);
    }
    const int stop = http_worker_stop;
    pthread_mutex_unlock(&http_mutex);
    if (stop && !request) break;
    if (!request) continue;

    const CURLcode result = curl_easy_perform(request->curl);
    long status = 0;
    curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &status);

    pthread_mutex_lock(&http_mutex);
    request->result = result;
    request->status = status;
    request->done = 1;
    pthread_mutex_unlock(&http_mutex);
  }
  return NULL;
}

static int ensure_http_worker(void) {
  if (http_worker_started) return 1;
  http_worker_stop = 0;
  if (pthread_create(&http_worker, NULL, http_worker_main, NULL) != 0)
    return 0;
  http_worker_started = 1;
  return 1;
}

static void enqueue(HcrHttpKind kind, const char *url) {
  HcrHttpJsonCallback callback = kind == HCR_HTTP_POPUP ? popup_callback : mission_callback;
  if (!url || !*url) {
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  if (!hcr_http_network_available()) {
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  if (!curl_ready && curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  curl_ready = 1;
  if (!ensure_http_worker()) {
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }

  HcrHttpRequest *request = calloc(1, sizeof(*request));
  if (!request) {
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  request->url = strdup(url); request->kind = kind; request->curl = curl_easy_init();
  if (!request->url || !request->curl) {
    request_free(request);
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  curl_easy_setopt(request->curl, CURLOPT_URL, request->url);
  curl_easy_setopt(request->curl, CURLOPT_HTTPGET, 1L);
  curl_easy_setopt(request->curl, CURLOPT_WRITEFUNCTION, http_write);
  curl_easy_setopt(request->curl, CURLOPT_WRITEDATA, &request->response);
  curl_easy_setopt(request->curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(request->curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(request->curl, CURLOPT_USERAGENT, "Hill Climb Racing/1.75.0 (Nintendo Switch)");
  curl_easy_setopt(request->curl, CURLOPT_CONNECTTIMEOUT_MS, 250L);
  curl_easy_setopt(request->curl, CURLOPT_TIMEOUT_MS, 1000L);
  /* Homebrew has no system CA store; encryption remains enabled, but no CA validation is possible. */
  curl_easy_setopt(request->curl, CURLOPT_SSL_VERIFYPEER, 0L);
  curl_easy_setopt(request->curl, CURLOPT_SSL_VERIFYHOST, 0L);

  pthread_mutex_lock(&http_mutex);
  if (request_count >= HCR_HTTP_MAX_REQUESTS) {
    pthread_mutex_unlock(&http_mutex);
    request_free(request);
    if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    return;
  }
  requests[request_count++] = request;
  pthread_cond_signal(&http_cond);
  pthread_mutex_unlock(&http_mutex);

}

void hcr_http_enqueue_popup(const char *url) {
#if HCR_ENABLE_REMOTE_POPUPS
  enqueue(HCR_HTTP_POPUP, url);
#else
  (void)url;
  // Preserve Android's asynchronous callback shape without waiting up to a
  // second on an obsolete remote offer endpoint before the local shop opens.
  local_popup_pending = 1;
#endif
}
void hcr_http_enqueue_mission(const char *url) { enqueue(HCR_HTTP_MISSION, url); }

void hcr_http_pump(void) {
  if (local_popup_pending) {
    local_popup_pending = 0;
    if (popup_callback) popup_callback(callback_env, callback_cls, jni_make_string(""));
  }

  // Pull completed requests out under the short mutex, then invoke JNI/native
  // callbacks without holding it. No DNS/connect/TLS work happens here.
  for (;;) {
    HcrHttpRequest *request = NULL;
    pthread_mutex_lock(&http_mutex);
    for (int i = 0; i < request_count; ++i) {
      if (requests[i] && requests[i]->done) {
        request = requests[i];
        memmove(&requests[i], &requests[i + 1],
                (size_t)(request_count - i - 1) * sizeof(requests[0]));
        requests[--request_count] = NULL;
        break;
      }
    }
    pthread_mutex_unlock(&http_mutex);
    if (!request) break;

    const int ok = request->result == CURLE_OK && request->status >= 200 &&
                   request->status < 400 && request->response.size <= INT_MAX;
    HcrHttpJsonCallback callback = request->kind == HCR_HTTP_POPUP ? popup_callback : mission_callback;
    if (callback && ok) {
      char *json = malloc(request->response.size + 1);
      if (json) {
        memcpy(json, request->response.data, request->response.size);
        json[request->response.size] = 0;
        callback(callback_env, callback_cls, jni_make_string(json));
        free(json);
      } else callback(callback_env, callback_cls, jni_make_string(""));
    } else if (callback) callback(callback_env, callback_cls, jni_make_string(""));
    request_free(request);
  }
}

void hcr_http_exit(void) {
  if (http_worker_started) {
    pthread_mutex_lock(&http_mutex);
    http_worker_stop = 1;
    pthread_cond_broadcast(&http_cond);
    pthread_mutex_unlock(&http_mutex);
    pthread_join(http_worker, NULL);
    http_worker_started = 0;
  }

  pthread_mutex_lock(&http_mutex);
  while (request_count) request_free(requests[--request_count]);
  pthread_mutex_unlock(&http_mutex);

  if (curl_ready) { curl_global_cleanup(); curl_ready = 0; }
  if (nifm_ready) { nifmExit(); nifm_ready = 0; }
  if (socket_ready) { socketExit(); socket_ready = 0; }
}
