/* crash.h -- diagnostic crash/abort reporting and clean process termination
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __CRASH_H__
#define __CRASH_H__

#include <stdint.h>
#include <stddef.h>
#include <switch.h>

/* Called once libgame.so has its final load address, so crash addresses can
 * be reported as libgame.so+offset. */
void hcr_crash_set_game_module(uintptr_t base, size_t size);

/* Set once the game module runs code (init_array / JNI_OnLoad). From that point
 * on the game owns threads that never get joined, so returning to hbloader
 * would unmap code that those threads still execute. */
void hcr_crash_set_game_started(void);
int hcr_crash_game_started(void);

/* Writes the reason, the caller address and a frame-pointer backtrace to
 * hcr_nx_crash.log (synchronously) and hcr_nx.log, then terminates the whole
 * process with svcExitProcess so no thread keeps running. */
void hcr_crash_exit(uintptr_t caller, const char *fmt, ...)
  __attribute__((noreturn, format(printf, 2, 3)));

/* Same report without terminating (used by fatal_error before its console). */
void hcr_crash_report(uintptr_t caller, const char *fmt, ...)
  __attribute__((format(printf, 2, 3)));

/* CPU exception report (called from __libnx_exception_handler). */
void hcr_crash_report_exception(const ThreadExceptionDump *ctx);

/* Terminates the process without returning to hbloader. */
void hcr_terminate_process(void) __attribute__((noreturn));

#endif
