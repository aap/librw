#ifdef LIBRW_SDL3

#define SKSDL_VERSION 3

// Version shims for the shared skeleton SDL body in sdl_impl.inc.
// Every SKSDL_* name used by sdl_impl.inc is defined here with its
// SDL3 spelling; the other wrapper defines the same names with the
// other version's spellings.

#define SKSDL_K_QUOTE SDLK_APOSTROPHE
#define SKSDL_K_GRAVE SDLK_GRAVE
#define SKSDL_K_A SDLK_A
#define SKSDL_K_B SDLK_B
#define SKSDL_K_C SDLK_C
#define SKSDL_K_D SDLK_D
#define SKSDL_K_E SDLK_E
#define SKSDL_K_F SDLK_F
#define SKSDL_K_G SDLK_G
#define SKSDL_K_H SDLK_H
#define SKSDL_K_I SDLK_I
#define SKSDL_K_J SDLK_J
#define SKSDL_K_K SDLK_K
#define SKSDL_K_L SDLK_L
#define SKSDL_K_M SDLK_M
#define SKSDL_K_N SDLK_N
#define SKSDL_K_O SDLK_O
#define SKSDL_K_P SDLK_P
#define SKSDL_K_Q SDLK_Q
#define SKSDL_K_R SDLK_R
#define SKSDL_K_S SDLK_S
#define SKSDL_K_T SDLK_T
#define SKSDL_K_U SDLK_U
#define SKSDL_K_V SDLK_V
#define SKSDL_K_W SDLK_W
#define SKSDL_K_X SDLK_X
#define SKSDL_K_Y SDLK_Y
#define SKSDL_K_Z SDLK_Z
#define SKSDL_EV_QUIT SDL_EVENT_QUIT
#define SKSDL_EV_KEY_UP SDL_EVENT_KEY_UP
#define SKSDL_EV_KEY_DOWN SDL_EVENT_KEY_DOWN
#define SKSDL_EV_TEXT_INPUT SDL_EVENT_TEXT_INPUT
#define SKSDL_EV_MOUSE_MOTION SDL_EVENT_MOUSE_MOTION
#define SKSDL_EV_MOUSE_BUTTON_DOWN SDL_EVENT_MOUSE_BUTTON_DOWN
#define SKSDL_EV_MOUSE_BUTTON_UP SDL_EVENT_MOUSE_BUTTON_UP
#define SKSDL_EVENT_KEY(ev) ((ev).key.key)
#define SKSDL_TEXT_CHAR const char
#define SKSDL_START_TEXT_INPUT() SDL_StartTextInput(window)
#define SKSDL_STOP_TEXT_INPUT() SDL_StopTextInput(window)

#include "sdl_impl.inc"

#endif
