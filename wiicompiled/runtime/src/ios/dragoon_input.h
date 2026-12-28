/* Touch controls for the engine in an iOS app, beside ppo_engine.h's interface, which leaves them out. The engine brings
 * an SDL of its own with no exported name, so the app's overlay can't reach its event queue any other way. */
#ifndef PPO_DRAGOON_INPUT_H
#define PPO_DRAGOON_INPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t size;
  void (*set_touch_enabled)(int32_t enabled); /* the controls are on the screen; 0 lets everything go */
  int32_t (*touch_selected)(void);            /* Config.toml's control device is touch */
  /* PAD_BUTTON_* bits; sticks -127..127, up and right positive; triggers 0..255. */
  void (*set_touch_pad)(int buttons, int stick_x, int stick_y, int substick_x, int substick_y, int trigger_left,
                        int trigger_right);
  int32_t (*push_event)(const void *event); /* an SDL_Event (128 bytes), copied: Escape for MENU, a finger as the mouse */
  uint32_t (*window_id)(void);              /* SDL's id of the game's window, main thread; 0: none */
} ppo_dragoon_input;

/* Valid for as long as the app runs. */
const ppo_dragoon_input *ppo_engine_dragoon_input(void);

#ifdef __cplusplus
}
#endif
#endif
