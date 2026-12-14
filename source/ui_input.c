/* ui_input.c -- Switch controller -> HCR menu navigation (see ui_input.h)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 *
 * What libgame.so 1.75.0 does with onControllerKeyEvent(keyCode, pressed):
 *   - 19/20/21/22 (DPAD_*) set held direction flags; 96 (BUTTON_A), 66, 23 and
 *     109 set a "confirm" flag; 97 (BUTTON_B) and 4 (BACK) set a "back" flag.
 *     UI screens consume these flags, so a held key does not repeat on its own:
 *     repeats need a release + press pair.
 *   - A/B are de-duplicated in a pressed-key set, so every press needs a
 *     matching release or the next press is dropped.
 *   - While GameLayer is alive (the driving scene) and its result-style menu
 *     is up (GameLayer+389), directions move GameLayer's own selection and
 *     A/ENTER activates it. BUTTON_B is ignored there, so B uses the Cocos
 *     keypad BACK instead, which is the game's normal close/resume path.
 *   - The pause screen is different: GameLayer+389 stays 0, and GameLayer's
 *     per-frame poll (0x4c827c) forwards the generic flags above to its pause
 *     menu while the pause panel (GameLayer+680) is visible. The router has to
 *     check that panel itself, or it would treat the pause screen as driving.
 *   - The same poll runs GameLayer's own popups before the pause check:
 *     GameLayer+2208 is the SECOND CHANCE! popup (up/down toggle its X /
 *     "Get Revived!" buttons, confirm presses one, back/start decline), and
 *     GameLayer+2211 without +2285 is the end-of-run prompt (any direction or
 *     confirm continues). Both read the generic flags; B must be BUTTON_B there,
 *     because keypad BACK would pause instead of declining.
 *   - Before all of that, the poll hands the flags to a GameLayer dialog if one
 *     is up: GameLayer+1920 (two-button dialog, poll 0x7b5ccc, the BONUS
 *     REWARD! popup) or GameLayer+1928 (UIBonusRewardDialog, poll 0x7ac890,
 *     the new-UI version chosen by remote config). Confirm presses the
 *     highlighted button, back presses the decline one, so B must be BUTTON_B.
 *     If such a dialog ever shows while GameLayer+389 is set, the generic flags
 *     are not written and the dialog will not react; the log says "game-dialog"
 *     either way.
 * onControllerConnectionEvent(connected, type) accepts types 2..5; 2 and 3 are
 * MOGA Pro / MOGA Pocket (they show MOGA guide popups), 4 adds TV-remote keys.
 * 5 is a plain controller with no special UI.
 */
#include <string.h>
#include <switch.h>

#include "ui_input.h"
#include "config.h"
#include "hcr_log.h"

#define AKEYCODE_BACK        4
#define AKEYCODE_DPAD_UP     19
#define AKEYCODE_DPAD_DOWN   20
#define AKEYCODE_DPAD_LEFT   21
#define AKEYCODE_DPAD_RIGHT  22
#define AKEYCODE_BUTTON_A    96
#define AKEYCODE_BUTTON_B    97

// --- per-build layout -------------------------------------------------------
typedef struct {
  size_t load_size;
  uintptr_t owner_slot;      // GameLayer *g_controllerFocusOwner
  size_t owner_menu_flag;    // GameLayer: result-style menu shown (byte)
  size_t owner_popup_flag;   // GameLayer: SECOND CHANCE! popup shown (byte)
  size_t owner_end_flag;     // GameLayer: end-of-run prompt (byte)
  size_t owner_end_block;    // GameLayer: suppresses the end-of-run prompt (byte)
  size_t owner_pause_node;   // GameLayer: cocos2d::Node *pause panel
  size_t node_visible_vslot; // byte offset of Node::isVisible in the vtable
  size_t owner_dialog;       // GameLayer: two-button dialog pointer
  size_t owner_new_dialog;   // GameLayer: UIBonusRewardDialog pointer
  // code words checked before trusting the offsets above
  struct { uintptr_t off; uint32_t word; } check[18];
} UiBuild;

static const UiBuild ui_builds[] = {
  { 0xa98000, 0xa2f680, 389, 2208, 2211, 2285, 680, 192, 1920, 1928, {
      { 0x4c0670, 0xf0002b68u },  // getFocusOwner: adrp x8, owner page
      { 0x4c0674, 0xf9434100u },  //                ldr  x0, [x8, #0x680]
      { 0x4be8c0, 0x9400076cu },  // onControllerKeyEvent: bl getFocusOwner
      { 0x4be8dc, 0x39461688u },  //                ldrb w8, [x20, #389]
      { 0x4bef34, 0xb9059d03u },  // onControllerConnectionEvent: str type
      { 0x4c85b8, 0xf9415660u },  // GameLayer poll: ldr x0, [x19, #680]
      { 0x4c85bc, 0xf9400008u },  //                ldr x8, [x0]
      { 0x4c85c0, 0xf9406108u },  //                ldr x8, [x8, #192] (isVisible)
      { 0x4c8314, 0x39628e68u },  // GameLayer poll: ldrb w8, [x19, #2211]
      { 0x4c831c, 0x3963b668u },  //                ldrb w8, [x19, #2285]
      { 0x4c832c, 0x39628268u },  //                ldrb w8, [x19, #2208]
      { 0x4d62d0, 0x39228269u },  // second chance: strb w9, [x19, #2208]
      { 0x4c82a0, 0x39604008u },  // GameLayer poll: ldrb w8, [x0, #2064]
      { 0x4c82ac, 0xf943c000u },  //                ldr  x0, [x0, #1920]
      { 0x4c82b4, 0x940bb686u },  //                bl   0x7b5ccc (dialog poll)
      { 0x4c82bc, 0xf943c660u },  //                ldr  x0, [x19, #1928]
      { 0x4c82c4, 0x940b9173u },  //                bl   0x7ac890 (new dialog poll)
      { 0x4cc668, 0xf903c260u },  // bonus reward: str  x0, [x19, #1920]
  } },
};

static struct {
  int enabled;
  UiInputInit fn;
  const UiBuild *build;

  UiContext ctx;
  u64 prev_held;
  u64 latch;              // buttons currently acting as driving pedals

  int dir;                // logical direction currently held (keycode or 0)
  int stick_dir;          // stick direction after hysteresis
  int need_neutral;       // ignore directions until released (after ctx change)
  int dir_key_down;       // native direction key we reported as pressed
  u64 next_repeat_ns;

  int a_down, b_down;     // native A / B currently reported pressed
} s;

const char *ui_context_name(UiContext ctx) {
  switch (ctx) {
    case UI_CTX_MENU:      return "menu";
    case UI_CTX_DRIVING:   return "driving";
    case UI_CTX_GAME_MENU: return "game-menu";
    case UI_CTX_PAUSED:    return "paused";
    case UI_CTX_GAME_POPUP: return "game-popup";
    case UI_CTX_GAME_DIALOG: return "game-dialog";
    default:               return "legacy";
  }
}

static u64 now_ns(void) { return armTicksToNs(armGetSystemTick()); }

static void send_key(int keycode, int pressed) {
  HLOGD("UI", "key %d %s (%s)", keycode, pressed ? "down" : "up", ui_context_name(s.ctx));
  s.fn.key_event(s.fn.env, s.fn.cls, keycode, pressed);
}

int ui_input_init(const UiInputInit *init) {
  memset(&s, 0, sizeof(s));
  s.ctx = UI_CTX_LEGACY;
  if (!config.ui_nav) {
    HLOGI("UI", "controller menu navigation disabled (ui_nav 0)");
    return 0;
  }
  if (!init || !init->key_event || !init->connect || !init->base) {
    HLOGW("UI", "controller exports missing; keeping legacy controls");
    return 0;
  }

  for (size_t i = 0; i < sizeof(ui_builds) / sizeof(ui_builds[0]); i++) {
    const UiBuild *b = &ui_builds[i];
    if (b->load_size != init->load_size) continue;
    int ok = 1;
    for (size_t j = 0; j < sizeof(b->check) / sizeof(b->check[0]); j++) {
      const uint32_t word = *(const volatile uint32_t *)(init->base + b->check[j].off);
      if (word != b->check[j].word) {
        HLOGW("UI", "layout check %zu failed at +0x%lx: %08x", j,
              (unsigned long)b->check[j].off, word);
        ok = 0;
        break;
      }
    }
    if (ok) s.build = b;
    break;
  }
  if (!s.build) {
    HLOGI("UI", "libgame.so size 0x%zx has no controller menu support; legacy controls",
          init->load_size);
    return 0;
  }

  s.fn = *init;
  int type = config.ctrl_type;
  if (type < 2 || type > 5) type = 5;
  s.fn.connect(s.fn.env, s.fn.cls, 1, type);
  s.enabled = 1;
  s.ctx = UI_CTX_MENU;
  HLOGI("UI", "controller menu navigation enabled (type %d)", type);
  return 1;
}

static UiContext detect_context(void) {
  const uint8_t *owner =
      *(const uint8_t *const volatile *)(s.fn.base + s.build->owner_slot);
  if (!owner) return UI_CTX_MENU;
  const volatile uint8_t *flags = (const volatile uint8_t *)owner;
  // A dialog is drawn on top of everything, and the poll serves it first.
  if (*(void *const volatile *)(owner + s.build->owner_dialog) ||
      *(void *const volatile *)(owner + s.build->owner_new_dialog))
    return UI_CTX_GAME_DIALOG;
  if (flags[s.build->owner_menu_flag])
    return UI_CTX_GAME_MENU;
  // Same order as GameLayer's poll: its popups win over the pause panel.
  if (flags[s.build->owner_popup_flag] ||
      (flags[s.build->owner_end_flag] && !flags[s.build->owner_end_block]))
    return UI_CTX_GAME_POPUP;

  // Same call GameLayer's own poll makes every frame: pause panel isVisible().
  void *panel = *(void *const volatile *)(owner + s.build->owner_pause_node);
  if (panel) {
    const uintptr_t vtable = *(const uintptr_t *)panel;
    if (vtable) {
      uint8_t (*is_visible)(void *);
      const uintptr_t fn = *(const uintptr_t *)(vtable + s.build->node_visible_vslot);
      memcpy(&is_visible, &fn, sizeof(fn));
      if (fn && (is_visible(panel) & 1)) return UI_CTX_PAUSED;
    }
  }
  return UI_CTX_DRIVING;
}

static void release_native(void) {
  if (s.dir_key_down) { send_key(s.dir_key_down, 0); s.dir_key_down = 0; }
  if (s.a_down) { send_key(AKEYCODE_BUTTON_A, 0); s.a_down = 0; }
  if (s.b_down) { send_key(AKEYCODE_BUTTON_B, 0); s.b_down = 0; }
}

static void press_dir(int keycode) {
  if (s.dir_key_down) send_key(s.dir_key_down, 0);
  send_key(keycode, 1);
  s.dir_key_down = keycode;
}

// Stick -> direction with an engage/release hysteresis and one dominant axis.
static int stick_direction(int sx_raw, int sy_raw) {
  const float x = (float)sx_raw / 32767.0f, y = (float)sy_raw / 32767.0f;
  float engage = (float)config.nav_deadzone / 100.0f;
  if (engage < 0.15f || engage > 0.95f) engage = 0.5f;
  const float release = engage * 0.7f;
  const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
  const float mag = ax > ay ? ax : ay;

  if (s.stick_dir && mag >= release) {
    // keep the held direction unless the other axis clearly took over
    const int horiz = s.stick_dir == AKEYCODE_DPAD_LEFT || s.stick_dir == AKEYCODE_DPAD_RIGHT;
    if (horiz ? ax >= ay * 0.8f : ay >= ax * 0.8f) {
      if (horiz) return x < 0 ? AKEYCODE_DPAD_LEFT : AKEYCODE_DPAD_RIGHT;
      return y > 0 ? AKEYCODE_DPAD_UP : AKEYCODE_DPAD_DOWN;
    }
  }
  if (mag < engage) return 0;
  if (ax >= ay) return x < 0 ? AKEYCODE_DPAD_LEFT : AKEYCODE_DPAD_RIGHT;
  return y > 0 ? AKEYCODE_DPAD_UP : AKEYCODE_DPAD_DOWN;
}

static int dpad_direction(u64 held) {
  if (held & HidNpadButton_Up)    return AKEYCODE_DPAD_UP;
  if (held & HidNpadButton_Down)  return AKEYCODE_DPAD_DOWN;
  if (held & HidNpadButton_Left)  return AKEYCODE_DPAD_LEFT;
  if (held & HidNpadButton_Right) return AKEYCODE_DPAD_RIGHT;
  return 0;
}

static void update_navigation(u64 held, int sx, int sy) {
  s.stick_dir = stick_direction(sx, sy);
  int dir = dpad_direction(held);
  if (!dir) dir = s.stick_dir;

  if (s.need_neutral) {
    if (dir) return;
    s.need_neutral = 0;
  }

  const u64 t = now_ns();
  if (dir != s.dir) {
    s.dir = dir;
    if (dir) {
      press_dir(dir);
      int delay = config.nav_repeat_delay_ms > 0 ? config.nav_repeat_delay_ms : 400;
      s.next_repeat_ns = t + (u64)delay * 1000000ull;
    } else if (s.dir_key_down) {
      send_key(s.dir_key_down, 0);
      s.dir_key_down = 0;
    }
  } else if (dir && t >= s.next_repeat_ns) {
    press_dir(dir);  // release + press: UI screens consume each press once
    int rate = config.nav_repeat_rate_ms > 0 ? config.nav_repeat_rate_ms : 120;
    s.next_repeat_ns = t + (u64)rate * 1000000ull;
  }
}

UiFrame ui_input_update(u64 held, int stick_x, int stick_y, int touch_active) {
  UiFrame f = { UI_CTX_LEGACY, held, 1 };
  if (!s.enabled) return f;

  const u64 pressed = held & ~s.prev_held;
  const u64 released = ~held & s.prev_held;
  s.prev_held = held;

  const UiContext ctx = detect_context();
  if (ctx != s.ctx) {
    HLOGI("UI", "context %s -> %s", ui_context_name(s.ctx), ui_context_name(ctx));
    release_native();
    s.ctx = ctx;
    s.dir = 0;
    s.latch = 0;
    s.need_neutral = 1;  // a stick held while driving must not jump the focus
  }

  // Plus / Minus: pause while in the driving scene (opens, and closes again
  // from the pause menu). They do nothing in the front-end menus.
  if ((pressed & (HidNpadButton_Plus | HidNpadButton_Minus)) &&
      ctx != UI_CTX_MENU && s.fn.key_down)
    s.fn.key_down(s.fn.env, s.fn.cls, AKEYCODE_BACK);

  // Pedal latch: a button acts as a pedal only if it was pressed while driving.
  // ZL/ZR keep their bottom-corner taps in menus as a fallback for any screen
  // the game's own focus layer does not cover.
  const u64 pedal_mask = ctx == UI_CTX_DRIVING
      ? (HidNpadButton_A | HidNpadButton_B | HidNpadButton_ZL | HidNpadButton_ZR)
      : (HidNpadButton_ZL | HidNpadButton_ZR);
  s.latch = (s.latch | (pressed & pedal_mask)) & held & pedal_mask;

  f.ctx = ctx;
  f.drive_buttons = s.latch;
  f.allow_drive_stick = ctx == UI_CTX_DRIVING;

  if (ctx == UI_CTX_DRIVING) return f;

  update_navigation(held, stick_x, stick_y);

  // A = confirm. A finger on the screen owns the UI; don't confirm under it.
  if ((pressed & HidNpadButton_A) && !s.a_down && !touch_active) {
    send_key(AKEYCODE_BUTTON_A, 1);
    s.a_down = 1;
  } else if ((released & HidNpadButton_A) && s.a_down) {
    send_key(AKEYCODE_BUTTON_A, 0);
    s.a_down = 0;
  }

  // B = back. Front-end screens poll the controller "back" flag; inside
  // GameLayer (pause / result menus) use the keypad BACK it already handles,
  // which is also what closes the pause screen.
  if (ctx == UI_CTX_GAME_MENU || ctx == UI_CTX_PAUSED) {
    if ((pressed & HidNpadButton_B) && s.fn.key_down)
      s.fn.key_down(s.fn.env, s.fn.cls, AKEYCODE_BACK);
  } else if ((pressed & HidNpadButton_B) && !s.b_down) {
    send_key(AKEYCODE_BUTTON_B, 1);
    s.b_down = 1;
  } else if ((released & HidNpadButton_B) && s.b_down) {
    send_key(AKEYCODE_BUTTON_B, 0);
    s.b_down = 0;
  }

  return f;
}
