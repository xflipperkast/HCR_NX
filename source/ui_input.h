/* ui_input.h -- Switch controller -> HCR menu navigation
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 *
 * HCR 1.75.0 ships Fingersoft's own Android-TV style controller layer: the
 * JNI entry MainActivity.onControllerKeyEvent(keyCode, pressed) records
 * up/down/left/right/confirm/back flags that ~80 UI screens poll, and drives
 * the in-game pause/result menu of GameLayer directly. The game draws its own
 * focus highlight. This module wakes that layer up (onControllerConnectionEvent)
 * and feeds it Android keycodes derived from the Switch pad, with a stick
 * deadzone and key repeat, while leaving touch and the driving controls to
 * main.c.
 */
#ifndef __UI_INPUT_H__
#define __UI_INPUT_H__

#include <stdint.h>
#include <stddef.h>
#include <switch.h>

typedef void (*UiKeyEventFn)(void *env, void *cls, int keycode, int pressed);
typedef void (*UiConnectFn)(void *env, void *cls, uint8_t connected, int type);
typedef void (*UiKeyDownFn)(void *env, void *cls, int keycode);

typedef struct {
  void *env, *cls;
  UiKeyEventFn key_event;  // MainActivity.onControllerKeyEvent (required)
  UiConnectFn connect;     // MainActivity.onControllerConnectionEvent (required)
  UiKeyDownFn key_down;    // Cocos2dxRenderer.nativeKeyDown (pause/back)
  uintptr_t base;          // libgame.so runtime base (load_virtbase)
  size_t load_size;        // identifies the build
} UiInputInit;

typedef enum {
  UI_CTX_LEGACY = 0,  // unsupported build / disabled: main.c keeps old mapping
  UI_CTX_MENU,        // no GameLayer: front-end menus and their popups
  UI_CTX_DRIVING,     // GameLayer active, no in-game menu shown
  UI_CTX_GAME_MENU,   // GameLayer result-style menu shown (GameLayer+389)
  UI_CTX_PAUSED,      // GameLayer pause screen shown
  UI_CTX_GAME_POPUP,  // GameLayer popup: SECOND CHANCE! / end-of-run prompt
  UI_CTX_GAME_DIALOG, // GameLayer two-button dialog: BONUS REWARD!
} UiContext;

typedef struct {
  UiContext ctx;
  // Buttons main.c may still turn into driving touches (pedals). Only buttons
  // pressed while driving count, so the A that closes the pause menu does not
  // turn into gas.
  u64 drive_buttons;
  // Left stick / d-pad may still drive the legacy joystick touch.
  int allow_drive_stick;
} UiFrame;

// Returns 1 when the native menu layer was enabled for this build.
int ui_input_init(const UiInputInit *init);

// Call once per frame, before nativeRender. `held` is padGetButtons(),
// `stick_x/y` the raw left stick (-32767..32767), `touch_active` whether a
// finger is on the screen.
UiFrame ui_input_update(u64 held, int stick_x, int stick_y, int touch_active);

const char *ui_context_name(UiContext ctx);

#endif
