/* error.c -- error handler
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <switch.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "util.h"
#include "error.h"
#include "crash.h"

void fatal_error(const char *fmt, ...) {
  {
    char msg[768];
    va_list rl;
    va_start(rl, fmt);
    vsnprintf(msg, sizeof(msg), fmt, rl);
    va_end(rl);
    hcr_crash_report((uintptr_t)__builtin_return_address(0), "fatal_error: %s", msg);
  }

  PadState pad;
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&pad);

  consoleInit(NULL);

  va_list list;
  va_start(list, fmt);
  vprintf(fmt, list);
  va_end(list);

  printf("\n\nPress A to exit.");

  consoleUpdate(NULL);

  while (appletMainLoop()) {
    padUpdate(&pad);
    const u64 keys = padGetButtonsDown(&pad);
    if (keys & HidNpadButton_A) break;
  }

  consoleExit(NULL);
  // Once libgame.so has started its own threads, returning to hbloader would
  // unmap code those threads still run. End the whole process instead.
  if (hcr_crash_game_started())
    hcr_terminate_process();
  exit(1);
}
