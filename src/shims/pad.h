/*
 * pad.h - the gamepad as keys and a pointer (pad.c), fed from gfx_host.c's
 * SDL event pump.
 */
#ifndef HT2_PAD_H
#define HT2_PAD_H
#include <SDL.h>

void pad_init(void);                    /* after SDL video is up; HT2_PAD=0: nothing */
int  pad_event(const SDL_Event *e);     /* 1: a controller event, consumed */
void pad_pointer(int x, int y);         /* a real mouse moved the pointer there */
void pad_tick(int mode_w, int mode_h);  /* once a pump: a stick moving the pointer */
void pad_script(int in, int down);      /* HT2_INPUT pad:IN,DOWN: SDL button numbers (0 a, 1 b, 2 x, 3 y, 4 back, 6 start) */

void pad_script_axis(int axis, int value); /* HT2_INPUT axis:N,VALUE, with HT2_PAD_VIRTUAL=1 (desktop) */

#endif
