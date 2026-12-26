/*
 * pad.c - a gamepad as the keyboard and mouse king.exe reads.
 *
 * The game has no joystick code we can use (DirectInput is created and
 * enumerated, never read), so a handheld's pad has to become keys and a
 * pointer. PortMaster's gptokeyb does that from outside, through a virtual
 * uinput device; doing it here instead needs no virtual device (the pointer
 * did not move on the RK3326 that way), can press keys gptokeyb has no name
 * for (numpad + and -, which load and unload cargo), and has a second layer:
 * hold Select and press another button.
 *
 * The bindings come from HT2_PAD_CONFIG (port/hardtruck2/pad.txt), one per
 * line, in SDL's GameController names (a = the bottom face button, b = the
 * right one, x = left, y = top):
 *
 *     y = up                  a button: up to three keys or mouse buttons
 *     back+y = kp_plus        while Select is held
 *     left_x = left right     a stick axis: the negative and positive side
 *     right_stick = mouse     a stick moving the pointer
 *
 * A file replaces the defaults below as a whole. HT2_PAD=0 turns all of it
 * off (gptokeyb then), HT2_PAD_TRACE=1 prints every button by name and raw
 * number (2: the raw stick axes too).
 */
#include <SDL.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "pad.h"
#include "gfx_host.h"

#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u

/* What one binding does: up to three keys or mouse buttons, pressed in
 * order and released with the button. */
enum { ACT_NONE, ACT_KEY, ACT_MOUSE_LEFT, ACT_MOUSE_RIGHT, ACT_QUIT };
typedef struct { uint8_t kind, vk; uint16_t scan; } act_t;
typedef struct { act_t a[3]; int n; } bind_t;

/* Inputs: the SDL buttons, then the triggers and the dpad as buttons too
 * (SDL's dpad already is), then each stick axis's two sides. */
enum { IN_L2 = SDL_CONTROLLER_BUTTON_MAX, IN_R2, IN_AXES, IN_COUNT = IN_AXES + 2 * 4 };
static const char *const g_names[IN_COUNT] = {
    [SDL_CONTROLLER_BUTTON_A] = "a", [SDL_CONTROLLER_BUTTON_B] = "b",
    [SDL_CONTROLLER_BUTTON_X] = "x", [SDL_CONTROLLER_BUTTON_Y] = "y",
    [SDL_CONTROLLER_BUTTON_BACK] = "back", [SDL_CONTROLLER_BUTTON_GUIDE] = "guide",
    [SDL_CONTROLLER_BUTTON_START] = "start",
    [SDL_CONTROLLER_BUTTON_LEFTSTICK] = "l3", [SDL_CONTROLLER_BUTTON_RIGHTSTICK] = "r3",
    [SDL_CONTROLLER_BUTTON_LEFTSHOULDER] = "l1", [SDL_CONTROLLER_BUTTON_RIGHTSHOULDER] = "r1",
    [SDL_CONTROLLER_BUTTON_DPAD_UP] = "up", [SDL_CONTROLLER_BUTTON_DPAD_DOWN] = "down",
    [SDL_CONTROLLER_BUTTON_DPAD_LEFT] = "left", [SDL_CONTROLLER_BUTTON_DPAD_RIGHT] = "right",
    [IN_L2] = "l2", [IN_R2] = "r2",
    [IN_AXES + 0] = "left_x-", [IN_AXES + 1] = "left_x+", [IN_AXES + 2] = "left_y-", [IN_AXES + 3] = "left_y+",
    [IN_AXES + 4] = "right_x-", [IN_AXES + 5] = "right_x+", [IN_AXES + 6] = "right_y-", [IN_AXES + 7] = "right_y+",
};
#define IN_BACK SDL_CONTROLLER_BUTTON_BACK

static bind_t g_bind[IN_COUNT], g_combo[IN_COUNT];   /* g_combo: with Select held */
static int g_stick_mouse[2];                          /* 0 left, 1 right: moves the pointer */
static int g_has_combo;
static int g_deadzone = 8000;
static double g_mouse_speed = 500.0;                  /* display-mode pixels a second, full tilt */
static int g_trace;

static SDL_GameController *g_pad;
static SDL_JoystickID g_pad_id = -1;
/* A stick the mapping leaves out, read off the raw joystick instead: some
 * RK3326 entries in PortMaster's gamecontrollerdb have no rightx/righty. */
static SDL_Joystick *g_raw_joy[2];                    /* per stick: where its raw axes are (NULL: mapped) */
static int g_raw_axis[2][2];
static SDL_Joystick *g_extra_joy;                     /* a second joystick device we opened for that */
static uint8_t g_in[IN_COUNT];                        /* held now */
static const bind_t *g_active[IN_COUNT];              /* what its press did, for its release */
static int g_combo_used;                              /* a back+X fired since Select went down */
static uint8_t g_key_held[256];                       /* sources holding each VK down */
static double g_px = -1, g_py;                        /* the pointer, display-mode pixels */
static int g_mode_w = 640, g_mode_h = 480;
static uint32_t g_last_tick;

/* ---- the key names ---- */

static const struct { const char *name; SDL_Scancode sc; } g_keys[] = {
    { "up", SDL_SCANCODE_UP }, { "down", SDL_SCANCODE_DOWN },
    { "left", SDL_SCANCODE_LEFT }, { "right", SDL_SCANCODE_RIGHT },
    { "esc", SDL_SCANCODE_ESCAPE }, { "enter", SDL_SCANCODE_RETURN },
    { "space", SDL_SCANCODE_SPACE }, { "tab", SDL_SCANCODE_TAB },
    { "backspace", SDL_SCANCODE_BACKSPACE }, { "pause", SDL_SCANCODE_PAUSE },
    { "home", SDL_SCANCODE_HOME }, { "end", SDL_SCANCODE_END },
    { "pageup", SDL_SCANCODE_PAGEUP }, { "pagedown", SDL_SCANCODE_PAGEDOWN },
    { "insert", SDL_SCANCODE_INSERT }, { "delete", SDL_SCANCODE_DELETE },
    { "shift", SDL_SCANCODE_LSHIFT }, { "ctrl", SDL_SCANCODE_LCTRL }, { "alt", SDL_SCANCODE_LALT },
    { "kp_plus", SDL_SCANCODE_KP_PLUS }, { "kp_minus", SDL_SCANCODE_KP_MINUS },
    { "kp_multiply", SDL_SCANCODE_KP_MULTIPLY }, { "kp_divide", SDL_SCANCODE_KP_DIVIDE },
    { "kp_enter", SDL_SCANCODE_KP_ENTER },
};

static int parse_action(const char *w, act_t *out) {
    SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
    if (!strcmp(w, "mouse_left")) { out->kind = ACT_MOUSE_LEFT; return 1; }
    if (!strcmp(w, "mouse_right")) { out->kind = ACT_MOUSE_RIGHT; return 1; }
    if (!strcmp(w, "quit")) { out->kind = ACT_QUIT; return 1; }
    for (size_t i = 0; i < sizeof g_keys / sizeof g_keys[0]; i++)
        if (!strcmp(w, g_keys[i].name)) sc = g_keys[i].sc;
    if (sc == SDL_SCANCODE_UNKNOWN && w[0] && !w[1] && isalnum((unsigned char)w[0])) {
        char s[2] = { (char)toupper((unsigned char)w[0]), 0 };
        sc = SDL_GetScancodeFromName(s);
    }
    if (sc == SDL_SCANCODE_UNKNOWN && (w[0] == 'f' || w[0] == 'F') && atoi(w + 1) >= 1 && atoi(w + 1) <= 12)
        sc = (SDL_Scancode)(SDL_SCANCODE_F1 + atoi(w + 1) - 1);
    if (sc == SDL_SCANCODE_UNKNOWN && !strncmp(w, "kp_", 3) && w[3] >= '0' && w[3] <= '9' && !w[4])
        sc = w[3] == '0' ? SDL_SCANCODE_KP_0 : (SDL_Scancode)(SDL_SCANCODE_KP_1 + (w[3] - '1'));
    if (sc == SDL_SCANCODE_UNKNOWN) sc = SDL_GetScancodeFromName(w);   /* SDL's own: "Keypad +" */
    int vk = sc != SDL_SCANCODE_UNKNOWN ? hle_sdl_vk(sc) : 0;
    if (!vk) return 0;
    out->kind = ACT_KEY, out->vk = (uint8_t)vk, out->scan = (uint16_t)hle_sdl_scan(sc);
    if (!out->scan) {
        /* win32hle's table stops at the main block: the keypad's set-1 codes */
        static const struct { SDL_Scancode sc; uint16_t scan; } kp[] = {
            { SDL_SCANCODE_KP_PLUS, 0x4E }, { SDL_SCANCODE_KP_MINUS, 0x4A }, { SDL_SCANCODE_KP_MULTIPLY, 0x37 },
            { SDL_SCANCODE_KP_7, 0x47 }, { SDL_SCANCODE_KP_8, 0x48 }, { SDL_SCANCODE_KP_9, 0x49 },
            { SDL_SCANCODE_KP_4, 0x4B }, { SDL_SCANCODE_KP_5, 0x4C }, { SDL_SCANCODE_KP_6, 0x4D },
            { SDL_SCANCODE_KP_1, 0x4F }, { SDL_SCANCODE_KP_2, 0x50 }, { SDL_SCANCODE_KP_3, 0x51 },
            { SDL_SCANCODE_KP_0, 0x52 }, { SDL_SCANCODE_KP_PERIOD, 0x53 }, { SDL_SCANCODE_PAUSE, 0x45 },
        };
        for (size_t i = 0; i < sizeof kp / sizeof kp[0]; i++)
            if (kp[i].sc == sc) out->scan = kp[i].scan;
    }
    return 1;
}

static int input_by_name(const char *w) {
    for (int i = 0; i < IN_COUNT; i++)
        if (g_names[i] && !strcmp(w, g_names[i])) return i;
    return -1;
}

static void trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    char *b = s;
    while (isspace((unsigned char)*b)) b++;
    memmove(s, b, strlen(b) + 1);
}

/* One "name = action ..." line; returns 0 (and says why) if it means nothing. */
static int parse_line(char *line, const char *where, int lineno) {
    char *hash = strchr(line, '#');
    if (hash) *hash = 0;
    trim(line);
    if (!*line) return 1;
    char *eq = strchr(line, '=');
    if (!eq) goto bad;
    *eq = 0;
    char *lhs = line, *rhs = eq + 1;
    trim(lhs), trim(rhs);
    for (char *p = lhs; *p; p++) *p = (char)tolower((unsigned char)*p);

    if (!strcmp(lhs, "deadzone")) { g_deadzone = atoi(rhs); return 1; }
    if (!strcmp(lhs, "mouse_speed")) { g_mouse_speed = atof(rhs); return 1; }
    if (!strcmp(lhs, "left_stick") || !strcmp(lhs, "right_stick")) {
        g_stick_mouse[lhs[0] == 'r'] = !strcmp(rhs, "mouse");
        return 1;
    }

    char *words[6]; int nw = 0;
    for (char *t = strtok(rhs, " \t"); t && nw < 6; t = strtok(NULL, " \t")) words[nw++] = t;

    /* an axis: "left_x = left right" binds its two sides */
    if (!strcmp(lhs, "left_x") || !strcmp(lhs, "left_y") || !strcmp(lhs, "right_x") || !strcmp(lhs, "right_y")) {
        int base = IN_AXES + (lhs[0] == 'r') * 4 + (strchr(lhs, 'y') != NULL) * 2;
        for (int side = 0; side < 2 && side < nw; side++) {
            bind_t *b = &g_bind[base + side];
            memset(b, 0, sizeof *b);
            if (strcmp(words[side], "none") && parse_action(words[side], &b->a[0])) b->n = 1;
            else if (strcmp(words[side], "none")) goto bad;
        }
        return 1;
    }

    int combo = !strncmp(lhs, "back+", 5);
    int in = input_by_name(combo ? lhs + 5 : lhs);
    if (in < 0 || in >= IN_AXES) goto bad;
    bind_t *b = combo ? &g_combo[in] : &g_bind[in];
    memset(b, 0, sizeof *b);
    for (int i = 0; i < nw && b->n < 3; i++) {
        if (!strcmp(words[i], "none")) continue;
        if (!parse_action(words[i], &b->a[b->n])) goto bad;
        b->n++;
    }
    if (combo && b->n) g_has_combo = 1;
    return 1;
bad:
    fprintf(stderr, "[pad] %s:%d: not understood, ignored\n", where, lineno);
    return 0;
}

/* The defaults: port/hardtruck2/pad.txt says the same, with the game's
 * names for the keys (its manual's "Control keys"). */
static const char *const g_default[] = {
    "left_x = left right", "right_stick = mouse",
    "a = mouse_left", "b = up", "y = down", "x = space",
    "l1 = z", "r1 = a", "l2 = tab", "r2 = b", "l3 = l", "r3 = w",
    "up = up", "down = down", "left = left", "right = right",
    "start = enter", "back = esc", "guide = w",
    "back+y = kp_plus", "back+b = kp_minus", "back+x = v", "back+a = t",
    "back+l1 = h", "back+r1 = p", "back+l3 = x", "back+r3 = s",
    "back+up = home", "back+down = end", "back+left = delete", "back+right = pagedown",
    "back+l2 = f3", "back+r2 = f2",
    "back+start = quit",
};

static void load_bindings(void) {
    const char *path = getenv("HT2_PAD_CONFIG");
    FILE *f = path && *path ? fopen(path, "r") : NULL;
    if (path && *path && !f) fprintf(stderr, "[pad] %s: cannot open, using the defaults\n", path);
    if (f) {
        char line[256]; int n = 0;
        while (fgets(line, sizeof line, f)) parse_line(line, path, ++n);
        fclose(f);
        fprintf(stderr, "[pad] bindings from %s\n", path);
        return;
    }
    for (size_t i = 0; i < sizeof g_default / sizeof g_default[0]; i++) {
        char line[64];
        snprintf(line, sizeof line, "%s", g_default[i]);
        parse_line(line, "defaults", (int)i + 1);
    }
}

/* ---- doing it ---- */

static void key(int down, const act_t *a) {
    /* Two buttons may hold one key (back and guide are both Esc): it goes
     * up only when the last of them is released. */
    if (down) {
        if (g_key_held[a->vk]++ == 0) hle_input_key(1, a->vk, a->scan);
    } else if (g_key_held[a->vk] && --g_key_held[a->vk] == 0) {
        hle_input_key(0, a->vk, a->scan);
    }
}

static void run(const bind_t *b, int down) {
    for (int k = 0; k < b->n; k++) {
        const act_t *a = &b->a[down ? k : b->n - 1 - k];
        int x = g_px < 0 ? g_mode_w / 2 : (int)g_px, y = g_px < 0 ? g_mode_h / 2 : (int)g_py;
        switch (a->kind) {
        case ACT_KEY: key(down, a); break;
        case ACT_MOUSE_LEFT: gfx_host_mouse(down ? WM_LBUTTONDOWN : WM_LBUTTONUP, x, y); break;
        case ACT_MOUSE_RIGHT: gfx_host_mouse(down ? WM_RBUTTONDOWN : WM_RBUTTONUP, x, y); break;
        case ACT_QUIT: if (down) { fprintf(stderr, "[pad] quit\n"); hle_exit(0); } break;
        }
    }
}

static void input(int in, int down) {
    if (g_in[in] == down) return;
    g_in[in] = (uint8_t)down;
    if (g_trace) fprintf(stderr, "[pad] %s %s\n", g_names[in], down ? "down" : "up");

    /* Select is a tap when it has a second layer: what it does itself
     * happens on release, and only if no back+X happened meanwhile. */
    if (in == IN_BACK && g_has_combo) {
        if (down) { g_combo_used = 0; return; }
        if (!g_combo_used) { run(&g_bind[in], 1); run(&g_bind[in], 0); }
        return;
    }
    if (down) {
        const bind_t *b = g_in[IN_BACK] && g_combo[in].n ? &g_combo[in] : &g_bind[in];
        if (b == &g_combo[in]) g_combo_used = 1;
        g_active[in] = b;
        run(b, 1);
    } else if (g_active[in]) {
        run(g_active[in], 0);
        g_active[in] = NULL;
    }
}

static void axis(int which, int value) {
    if (which == SDL_CONTROLLER_AXIS_TRIGGERLEFT || which == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        input(which == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? IN_L2 : IN_R2, value > 16000);
        return;
    }
    if (which > SDL_CONTROLLER_AXIS_RIGHTY) return;
    if (g_stick_mouse[which >= SDL_CONTROLLER_AXIS_RIGHTX]) return;   /* pad_tick reads it */
    int base = IN_AXES + which * 2;
    input(base, value < -g_deadzone);
    input(base + 1, value > g_deadzone);
}

static void open_pad(int index) {
    if (g_pad || !SDL_IsGameController(index)) return;
    g_pad = SDL_GameControllerOpen(index);
    if (!g_pad) { fprintf(stderr, "[pad] cannot open pad %d: %s\n", index, SDL_GetError()); return; }
    g_pad_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad));
    char *map = SDL_GameControllerMapping(g_pad);
    fprintf(stderr, "[pad] %s\n[pad] mapping: %s\n", SDL_GameControllerName(g_pad), map ? map : "(none)");
    SDL_free(map);
    SDL_Joystick *joy = SDL_GameControllerGetJoystick(g_pad);
    fprintf(stderr, "[pad] raw: %d axes, %d buttons, %d hats; %d joystick device(s)\n", SDL_JoystickNumAxes(joy),
            SDL_JoystickNumButtons(joy), SDL_JoystickNumHats(joy), SDL_NumJoysticks());

    /* The raw axes the mapping uses for anything */
    uint8_t used[64] = { 0 };
    for (int ax = 0; ax < SDL_CONTROLLER_AXIS_MAX; ax++) {
        SDL_GameControllerButtonBind bb = SDL_GameControllerGetBindForAxis(g_pad, (SDL_GameControllerAxis)ax);
        if (bb.bindType == SDL_CONTROLLER_BINDTYPE_AXIS && bb.value.axis >= 0 && bb.value.axis < 64) used[bb.value.axis] = 1;
    }
    for (int st = 0; st < 2; st++) {
        SDL_GameControllerButtonBind bx = SDL_GameControllerGetBindForAxis(g_pad, (SDL_GameControllerAxis)(st * 2));
        if (bx.bindType != SDL_CONTROLLER_BINDTYPE_NONE) continue;
        /* The first two raw axes nobody uses, on this device or another one */
        int found = 0;
        for (int i = 0; i < SDL_JoystickNumAxes(joy) && i < 64 && found < 2; i++)
            if (!used[i]) { g_raw_axis[st][found++] = i; used[i] = 1; }
        if (found == 2) {
            g_raw_joy[st] = joy;
        } else {
            for (int j = 0; j < SDL_NumJoysticks() && !g_raw_joy[st]; j++) {
                if (j == index || SDL_IsGameController(j)) continue;
                SDL_Joystick *o = g_extra_joy ? g_extra_joy : SDL_JoystickOpen(j);
                if (o && SDL_JoystickNumAxes(o) >= 2) {
                    g_extra_joy = o, g_raw_joy[st] = o, g_raw_axis[st][0] = 0, g_raw_axis[st][1] = 1;
                } else if (o && o != g_extra_joy) {
                    SDL_JoystickClose(o);
                }
            }
        }
        if (g_raw_joy[st])
            fprintf(stderr, "[pad] the mapping has no %s stick: raw axes %d,%d of \"%s\" instead\n", st ? "right" : "left",
                    g_raw_axis[st][0], g_raw_axis[st][1], SDL_JoystickName(g_raw_joy[st]));
        else
            fprintf(stderr, "[pad] the mapping has no %s stick, and there is no spare raw axis for it\n", st ? "right" : "left");
    }
}

/* A raw axis standing in for a mapped one (g_raw_joy), as axis() wants it */
static int stick_axis(int st, int k) {
    if (g_raw_joy[st]) return SDL_JoystickGetAxis(g_raw_joy[st], g_raw_axis[st][k]);
    return SDL_GameControllerGetAxis(g_pad, (SDL_GameControllerAxis)(st * 2 + k));
}

static void virtual_attach(void);

/* The game warps the pointer too (SetCursorPos): start from there. */
static void (*g_prev_cursor_hook)(int x, int y);
static void cursor_moved(int x, int y) {
    g_px = x, g_py = y;
    if (g_prev_cursor_hook) g_prev_cursor_hook(x, y);
}

void pad_init(void) {
    const char *on = getenv("HT2_PAD");
    if (on && *on == '0') { fprintf(stderr, "[pad] off (HT2_PAD=0)\n"); return; }
    g_trace = getenv("HT2_PAD_TRACE") ? atoi(getenv("HT2_PAD_TRACE")) : 0;   /* 2: raw stick axes too */
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "[pad] no game controller support: %s\n", SDL_GetError());
        return;
    }
    load_bindings();
    virtual_attach();
    g_prev_cursor_hook = hle_cursor_hook;
    hle_cursor_hook = cursor_moved;
    for (int i = 0; i < SDL_NumJoysticks(); i++) open_pad(i);
    if (!g_pad) fprintf(stderr, "[pad] no pad yet (%d joysticks)\n", SDL_NumJoysticks());
    g_last_tick = SDL_GetTicks();
}

int pad_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_CONTROLLERDEVICEADDED: open_pad(e->cdevice.which); return 1;
    case SDL_CONTROLLERDEVICEREMOVED:
        if (g_pad && e->cdevice.which == g_pad_id) {
            for (int i = 0; i < IN_COUNT; i++) input(i, 0);
            SDL_GameControllerClose(g_pad);
            if (g_extra_joy) SDL_JoystickClose(g_extra_joy);
            g_pad = NULL, g_pad_id = -1, g_extra_joy = NULL, g_raw_joy[0] = g_raw_joy[1] = NULL;
        }
        return 1;
    case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP:
        if (e->cbutton.which == g_pad_id && e->cbutton.button < SDL_CONTROLLER_BUTTON_MAX)
            input(e->cbutton.button, e->type == SDL_CONTROLLERBUTTONDOWN);
        return 1;
    case SDL_CONTROLLERAXISMOTION:
        if (e->caxis.which == g_pad_id) axis(e->caxis.axis, e->caxis.value);
        return 1;
    case SDL_JOYBUTTONDOWN: case SDL_JOYBUTTONUP:
        if (g_trace) fprintf(stderr, "[pad] raw joystick %d button %d %s\n", (int)e->jbutton.which, e->jbutton.button,
                             e->type == SDL_JOYBUTTONDOWN ? "down" : "up");
        return 1;
    case SDL_JOYHATMOTION:
        if (g_trace) fprintf(stderr, "[pad] raw joystick %d hat %d = %d\n", (int)e->jhat.which, e->jhat.hat, e->jhat.value);
        return 1;
    case SDL_JOYAXISMOTION:
        for (int st = 0; st < 2; st++) {
            if (!g_raw_joy[st] || e->jaxis.which != SDL_JoystickInstanceID(g_raw_joy[st])) continue;
            for (int k = 0; k < 2; k++)
                if (e->jaxis.axis == g_raw_axis[st][k] && !g_stick_mouse[st]) {
                    int base = IN_AXES + (st * 2 + k) * 2;
                    input(base, e->jaxis.value < -g_deadzone);
                    input(base + 1, e->jaxis.value > g_deadzone);
                }
        }
        if (g_trace > 1 && abs(e->jaxis.value) > 16000)
            fprintf(stderr, "[pad] raw joystick %d axis %d = %d\n", (int)e->jaxis.which, e->jaxis.axis, e->jaxis.value);
        return 1;
    default: return 0;
    }
}

void pad_script(int in, int down) { if (in >= 0 && in < IN_COUNT) input(in, down); }

/* HT2_PAD_VIRTUAL=1 (desktop builds only: the device's SDL may predate
 * virtual joysticks): a virtual pad, so HT2_INPUT's axis:N,VALUE can tilt
 * a stick in an unattended run. */
#if !defined(__aarch64__) && SDL_VERSION_ATLEAST(2, 0, 14)
static SDL_Joystick *g_virtual;
static void virtual_attach(void) {
    if (!getenv("HT2_PAD_VIRTUAL")) return;
    int i = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 0);
    if (i >= 0) g_virtual = SDL_JoystickOpen(i);
    fprintf(stderr, "[pad] virtual pad %d\n", i);
}
void pad_script_axis(int axis_n, int value) {
    if (g_virtual) SDL_JoystickSetVirtualAxis(g_virtual, axis_n, (Sint16)value);
}
#else
static void virtual_attach(void) {}
void pad_script_axis(int axis_n, int value) { (void)axis_n, (void)value; }
#endif

void pad_pointer(int x, int y) { g_px = x, g_py = y; }

void pad_tick(int mode_w, int mode_h) {
    uint32_t now = SDL_GetTicks();
    g_mode_w = mode_w, g_mode_h = mode_h;
    /* The pump runs many times a millisecond, and the game sets the cursor
     * back to its own whole-pixel position (SetCursorPos, cursor_moved):
     * steps that small would be lost every time. So move every 10 ms. */
    if (now - g_last_tick < 10) return;
    double dt = (now - g_last_tick) / 1000.0;
    g_last_tick = now;
    if (!g_pad) return;
    if (dt > 0.1) dt = 0.1;              /* a long frame must not throw the pointer across the screen */
    for (int s = 0; s < 2; s++) {
        if (!g_stick_mouse[s]) continue;
        double v[2];
        for (int k = 0; k < 2; k++) {
            int raw = stick_axis(s, k);
            double m = (abs(raw) - g_deadzone) / (32767.0 - g_deadzone);
            /* squared: fine control near the centre, speed at the rim */
            v[k] = m <= 0 ? 0 : (raw < 0 ? -1 : 1) * m * m * g_mouse_speed * dt;
        }
        if (v[0] == 0 && v[1] == 0) continue;
        if (g_px < 0) g_px = mode_w / 2.0, g_py = mode_h / 2.0;
        int ox = (int)g_px, oy = (int)g_py;
        g_px = fmin(fmax(g_px + v[0], 0), mode_w - 1);
        g_py = fmin(fmax(g_py + v[1], 0), mode_h - 1);
        if ((int)g_px != ox || (int)g_py != oy) gfx_host_mouse(WM_MOUSEMOVE, (int)g_px, (int)g_py);
    }
}
