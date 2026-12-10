#ifdef LIBRW_SDL2

#define SKSDL_VERSION 2

// Version shims for the shared skeleton SDL body in sdl_impl.inc.
// Every SKSDL_* name used by sdl_impl.inc is defined here with its
// SDL2 spelling; the other wrapper defines the same names with the
// other version's spellings.

#define SKSDL_K_QUOTE SDLK_QUOTE
#define SKSDL_K_GRAVE SDLK_BACKQUOTE
#define SKSDL_K_A SDLK_a
#define SKSDL_K_B SDLK_b
#define SKSDL_K_C SDLK_c
#define SKSDL_K_D SDLK_d
#define SKSDL_K_E SDLK_e
#define SKSDL_K_F SDLK_f
#define SKSDL_K_G SDLK_g
#define SKSDL_K_H SDLK_h
#define SKSDL_K_I SDLK_i
#define SKSDL_K_J SDLK_j
#define SKSDL_K_K SDLK_k
#define SKSDL_K_L SDLK_l
#define SKSDL_K_M SDLK_m
#define SKSDL_K_N SDLK_n
#define SKSDL_K_O SDLK_o
#define SKSDL_K_P SDLK_p
#define SKSDL_K_Q SDLK_q
#define SKSDL_K_R SDLK_r
#define SKSDL_K_S SDLK_s
#define SKSDL_K_T SDLK_t
#define SKSDL_K_U SDLK_u
#define SKSDL_K_V SDLK_v
#define SKSDL_K_W SDLK_w
#define SKSDL_K_X SDLK_x
#define SKSDL_K_Y SDLK_y
#define SKSDL_K_Z SDLK_z
#define SKSDL_EV_QUIT SDL_QUIT
#define SKSDL_EV_KEY_UP SDL_KEYUP
#define SKSDL_EV_KEY_DOWN SDL_KEYDOWN
#define SKSDL_EV_TEXT_INPUT SDL_TEXTINPUT
#define SKSDL_EV_MOUSE_MOTION SDL_MOUSEMOTION
#define SKSDL_EV_MOUSE_BUTTON_DOWN SDL_MOUSEBUTTONDOWN
#define SKSDL_EV_MOUSE_BUTTON_UP SDL_MOUSEBUTTONUP
#define SKSDL_EVENT_KEY(ev) ((ev).key.keysym.sym)
#define SKSDL_TEXT_CHAR char
#define SKSDL_START_TEXT_INPUT() SDL_StartTextInput()
#define SKSDL_STOP_TEXT_INPUT() SDL_StopTextInput()

#include "sdl_impl.inc"

#endif
