/* config.c -- simple configuration parser
 *
 * Copyright (C) 2021 Andy Nguyen, fgsfds
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include "config.h"

#define CONFIG_VARS \
  CONFIG_VAR_INT(screen_width); \
  CONFIG_VAR_INT(screen_height); \
  CONFIG_VAR_INT(language); \
  CONFIG_VAR_INT(cursor_speed); \
  CONFIG_VAR_INT(ui_nav); \
  CONFIG_VAR_INT(ctrl_type); \
  CONFIG_VAR_INT(nav_deadzone); \
  CONFIG_VAR_INT(nav_repeat_delay_ms); \
  CONFIG_VAR_INT(nav_repeat_rate_ms); \
  CONFIG_VAR_INT(audio_rate);

Config config;

// actual screen size that is in use right now
int screen_width = 1280;
int screen_height = 720;

static inline void parse_var(const char *name, const char *value) {
  #define CONFIG_VAR_INT(var) if (!strcmp(name, #var)) { config.var = atoi(value); return; }
  CONFIG_VARS
  #undef CONFIG_VAR_INT
}

int read_config(const char *file) {
  char line[1024] = { 0 };

  memset(&config, 0, sizeof(Config));
  config.screen_width = -1; // auto
  config.screen_height = -1;
  config.language = LANG_EN;
  config.cursor_speed = 32;
  config.ui_nav = 1;
  config.ctrl_type = 5;
  config.nav_deadzone = 50;
  config.nav_repeat_delay_ms = 400;
  config.nav_repeat_rate_ms = 120;
  config.audio_rate = 0; // 0 = honor CRIWARE's requested player rate (44100).
                         // Only set a value here if the audio speed still needs
                         // tuning after the clock_nanosleep fix.

  FILE *f = fopen(file, "r");
  if (f == NULL)
    return -1;

  // parse lines of the forms
  // <spaces> # <whatever> \n
  // <spaces> NAME <spaces> VALUE <spaces> \n
  do {
    char *name = NULL, *value = NULL, *tmp = NULL;
    if (fgets(line, sizeof(line), f) != NULL) {
      name = line;
      // trim name
      while (*name && isspace((unsigned char)*name)) ++name;
      if (name[0] == '#') continue; // skip comments
      for (tmp = name; *tmp && !isspace((unsigned char)*tmp); ++tmp);
      // if tmp points to the end of the string, there's no value to parse
      if (*tmp != 0) {
        *tmp = 0;
        // value is next; trim value
        for (value = tmp + 1; *value && isspace((unsigned char)*value); ++value);
        char *end = value + strlen(value);
        while (end > value && isspace((unsigned char)end[-1])) --end;
        *end = 0;
        // got key value pair
        parse_var(name, value);
      }
    }
  } while (!feof(f));

  fclose(f);
  return 0;
}

int write_config(const char *file) {
  FILE *f = fopen(file, "w");
  if (f == NULL)
    return -1;

  #define CONFIG_VAR_INT(var) fprintf(f, "%s %d\n", #var, config.var)
  CONFIG_VARS
  #undef CONFIG_VAR_INT

  fclose(f);
  return 0;
}
