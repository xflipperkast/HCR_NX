/* crash.c -- diagnostic crash/abort reporting and clean process termination
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 *
 * Why: libgame.so creates threads (audio callbacks, preload workers, prefs
 * writers) that are never joined. When abort()/exit() went through newlib's
 * _exit -> __libnx_exit, control returned to hbloader, which unmapped the NRO
 * while those threads still ran its code -> Instruction Abort in an unrelated
 * thread, hiding the real cause. Every fatal path now records the reason and
 * the libgame.so offsets, then ends the whole process with svcExitProcess.
 */

#include <switch.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

#include "crash.h"
#include "hcr_log.h"

#define CRASH_LOG_FILE "hcr_nx_crash.log"
#define CRASH_MAX_FRAMES 24

extern char _start[];  // crt0 entry = start of the NRO image
extern char __end__[];

static uintptr_t g_game_base;
static size_t g_game_size;
static volatile int g_game_started;
static volatile int g_reporting;
// In a CPU exception the faulting thread may hold the async logger's lock, so
// only the synchronous crash file is written there.
static volatile int g_in_exception;

void hcr_crash_set_game_module(uintptr_t base, size_t size) {
  g_game_base = base;
  g_game_size = size;
}

void hcr_crash_set_game_started(void) { g_game_started = 1; }
int hcr_crash_game_started(void) { return g_game_started; }

static void describe_addr(uintptr_t addr, char *out, size_t out_size) {
  const uintptr_t nro_base = (uintptr_t)_start;
  const uintptr_t nro_end = (uintptr_t)__end__;
  if (g_game_base && addr >= g_game_base && addr < g_game_base + g_game_size)
    snprintf(out, out_size, "%016lx (libgame.so + 0x%lx)", (unsigned long)addr,
             (unsigned long)(addr - g_game_base));
  else if (addr >= nro_base && addr < nro_end)
    snprintf(out, out_size, "%016lx (hcr_nx.nro + 0x%lx)", (unsigned long)addr,
             (unsigned long)(addr - nro_base));
  else
    snprintf(out, out_size, "%016lx", (unsigned long)addr);
}

static int readable(uintptr_t addr, size_t len) {
  MemoryInfo mi;
  u32 pi;
  if (!addr || (addr & 7)) return 0;
  if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return 0;
  if (mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) return 0;
  return addr + len <= mi.addr + mi.size;
}

typedef struct {
  FILE *f;
} Sink;

static void emit(Sink *s, const char *tag, const char *fmt, ...)
  __attribute__((format(printf, 3, 4)));

static void emit(Sink *s, const char *tag, const char *fmt, ...) {
  char line[640];
  va_list va;
  va_start(va, fmt);
  vsnprintf(line, sizeof(line), fmt, va);
  va_end(va);
  if (s->f) {
    fputs(line, s->f);
    fputc('\n', s->f);
  }
  if (!g_in_exception) hcr_logf("E", tag, "%s", line);
}

static void emit_backtrace(Sink *s, uintptr_t fp) {
  char desc[96];
  for (int i = 0; i < CRASH_MAX_FRAMES && readable(fp, 16); i++) {
    const uintptr_t next = ((const uintptr_t *)fp)[0];
    const uintptr_t ret = ((const uintptr_t *)fp)[1];
    if (!ret) break;
    describe_addr(ret, desc, sizeof(desc));
    emit(s, "CRASH", "  frame[%02d] %s", i, desc);
    if (next <= fp) break;
    fp = next;
  }
}

static void emit_header(Sink *s, const char *kind) {
  char nro[96], game[96];
  snprintf(nro, sizeof(nro), "%016lx-%016lx", (unsigned long)(uintptr_t)_start,
           (unsigned long)(uintptr_t)__end__);
  if (g_game_base)
    snprintf(game, sizeof(game), "%016lx-%016lx", (unsigned long)g_game_base,
             (unsigned long)(g_game_base + g_game_size));
  else
    snprintf(game, sizeof(game), "not loaded");
  emit(s, "CRASH", "===== hcr_nx %s =====", kind);
  emit(s, "CRASH", "time=%lld applet_type=%d game_started=%d",
       (long long)time(NULL), (int)appletGetAppletType(), (int)g_game_started);
  emit(s, "CRASH", "hcr_nx.nro  %s", nro);
  emit(s, "CRASH", "libgame.so  %s", game);
}

static void open_sink(Sink *s) {
  s->f = fopen(CRASH_LOG_FILE, "ab");
}

static void close_sink(Sink *s) {
  if (s->f) {
    fflush(s->f);
    fclose(s->f);
    s->f = NULL;
  }
  hcr_log_flush();
}

static void vreport(uintptr_t caller, uintptr_t fp, const char *fmt, va_list va) {
  char reason[512];
  char desc[96];
  vsnprintf(reason, sizeof(reason), fmt, va);

  Sink s;
  open_sink(&s);
  emit_header(&s, "fatal");
  emit(&s, "CRASH", "reason: %s", reason);
  describe_addr(caller, desc, sizeof(desc));
  emit(&s, "CRASH", "caller: %s", desc);
  emit_backtrace(&s, fp);
  close_sink(&s);
}

void hcr_crash_report(uintptr_t caller, const char *fmt, ...) {
  if (__atomic_exchange_n(&g_reporting, 1, __ATOMIC_ACQ_REL)) return;
  va_list va;
  va_start(va, fmt);
  vreport(caller, (uintptr_t)__builtin_frame_address(0), fmt, va);
  va_end(va);
  __atomic_store_n(&g_reporting, 0, __ATOMIC_RELEASE);
}

void hcr_terminate_process(void) {
  // svcExitProcess stops every thread at once. Returning to hbloader would
  // keep the game's threads running on top of an unmapped NRO.
  svcExitProcess();
  __builtin_unreachable();
}

void hcr_crash_exit(uintptr_t caller, const char *fmt, ...) {
  if (!__atomic_exchange_n(&g_reporting, 1, __ATOMIC_ACQ_REL)) {
    va_list va;
    va_start(va, fmt);
    vreport(caller, (uintptr_t)__builtin_frame_address(0), fmt, va);
    va_end(va);
  }
  hcr_terminate_process();
}

void hcr_crash_report_exception(const ThreadExceptionDump *ctx) {
  if (__atomic_exchange_n(&g_reporting, 1, __ATOMIC_ACQ_REL)) return;
  g_in_exception = 1;
  char pc[96], lr[96], far[96];
  describe_addr(ctx->pc.x, pc, sizeof(pc));
  describe_addr(ctx->lr.x, lr, sizeof(lr));
  describe_addr(ctx->far.x, far, sizeof(far));

  Sink s;
  open_sink(&s);
  emit_header(&s, "CPU exception");
  emit(&s, "CRASH", "error_desc=0x%x esr=0x%x", ctx->error_desc, ctx->esr);
  emit(&s, "CRASH", "pc:  %s", pc);
  emit(&s, "CRASH", "lr:  %s", lr);
  emit(&s, "CRASH", "far: %s", far);
  emit(&s, "CRASH", "sp:  %016lx fp: %016lx", (unsigned long)ctx->sp.x,
       (unsigned long)ctx->fp.x);
  for (int i = 0; i < 29; i += 4)
    emit(&s, "CRASH", "x%02d-x%02d: %016lx %016lx %016lx %016lx", i,
         i + 3 < 29 ? i + 3 : 28, (unsigned long)ctx->cpu_gprs[i].x,
         (unsigned long)(i + 1 < 29 ? ctx->cpu_gprs[i + 1].x : 0),
         (unsigned long)(i + 2 < 29 ? ctx->cpu_gprs[i + 2].x : 0),
         (unsigned long)(i + 3 < 29 ? ctx->cpu_gprs[i + 3].x : 0));
  emit_backtrace(&s, ctx->fp.x);
  if (s.f) {
    fflush(s.f);
    fclose(s.f);
  }
}
