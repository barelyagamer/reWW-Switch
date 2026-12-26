/**
 * reSOT - Switch input: libnx HID pads into the Xbox pad state the runtime
 * asks for (src/input/xinput_xbox.h), as input_android.c does with SDL.
 *
 * Player 1 is the handheld Joy-Cons or the first pad; 2-4 their own. The
 * face buttons are taken by position, as an Xbox pad lies under the hand
 * (street2-nx's choice): the bottom button (B) is the Xbox A, right (A) is B,
 * left (Y) is X, top (X) is Y. RESOT_BUTTONS=letter takes them by letter. ZL/ZR are the analog triggers (rewind and
 * special), L/R the white and black buttons, + Start, - Back. Everything ends
 * in the options' host filter, as on Windows and Android, which applies the
 * joystick bindings of resot-options.ini.
 */
#include <switch.h>

#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "platform/win32_compat.h"
#include "xinput_xbox.h"

extern int usb_gamepad_report(int pad, uint8_t *out, int max);
extern int xbox_FramebufferKeyDown(int vk);

static void (*s_host_filter)(void *, unsigned);
void xbox_InputSetHostFilter(void (*filter)(void *, unsigned)) { s_host_filter = filter; }

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static PadState s_pads[XBOX_MAX_CONTROLLERS];
static HidVibrationDeviceHandle s_vib[XBOX_MAX_CONTROLLERS][2];
static int s_vib_ok[XBOX_MAX_CONTROLLERS];
static DWORD s_packet[XBOX_MAX_CONTROLLERS];
static int s_started;

void resot_nx_input_start(void)
{
    static const HidNpadIdType ids[XBOX_MAX_CONTROLLERS] = {
        HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3, HidNpadIdType_No4
    };
    padConfigureInput(XBOX_MAX_CONTROLLERS, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&s_pads[0]);   /* player 1 and the handheld Joy-Cons */
    padInitialize(&s_pads[1], HidNpadIdType_No2);
    padInitialize(&s_pads[2], HidNpadIdType_No3);
    padInitialize(&s_pads[3], HidNpadIdType_No4);
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++)
        s_vib_ok[i] = R_SUCCEEDED(hidInitializeVibrationDevices(s_vib[i], 2, ids[i],
                                                                HidNpadStyleTag_NpadFullKey));
    s_started = 1;
    fprintf(stderr, "[INPUT] libnx HID, %d ports\n", XBOX_MAX_CONTROLLERS);
}

/* The boot splash (splash_switch.c), before the applet loop polls the pads:
 * the buttons player 1 pressed since the last call. */
u64 resot_nx_input_buttons_down(void)
{
    padUpdate(&s_pads[0]);
    return padGetButtonsDown(&s_pads[0]);
}

/* From the applet loop: the pads' state, read once per loop. */
/* The runtime's FPS panel (F5 on Windows): the settings menu's FPS counter
 * (menu_switch.c); env.txt RESOT_SHOW_FPS=1 shows it from the start.
 * System overlays (Status Monitor through SaltyNX) cannot count this NRO's
 * frames: they hook NVN, and reWW draws through deko3d. */
extern void xbox_FramebufferToggleDebugPanel(void);
/* A/B switch (port diagnostics), shown on the FPS panel (fb_present.c):
 * Minus + ZL steps the vertex program variant (below). Minus + ZR, which
 * selected the reference combiners (3-4 fps, run 14), does nothing now.
 * g_resot_kick_low caps the title's lead at 2 (xbox_memory_layout.c). */
volatile int g_resot_ab_specialize_off;
volatile int g_resot_kick_low;
/* Minus + ZR: KickOffs completed a segment at a time again, as before run 18
 * (xbox_memory_layout.c, kick_step). The character-light flicker was first
 * seen with run 18; the FPS panel shows "step:on/off". */
volatile int g_resot_step_off;
/* Minus + L: a glitch report, see mark_report; "!shots" asks for pictures only. */
volatile int g_resot_dump_request;
volatile unsigned g_resot_dump_presses;   /* reWW: nv2a_hw_native.inc GLOWEV prints around each press */
/* Translated vertex program variant: 1 precise (default), 0 plain, 2 no fog,
 * 3 the reference interpreter. Minus + ZL steps through them. */
volatile int g_resot_ab_vs_variant = 4;   /* skin-noopt: the user's pick (console run 27); nv2a_hw_native.inc ng_translated_vs */
int resot_nx_ab_flags(void) { return g_resot_ab_vs_variant | (g_resot_ab_specialize_off ? 8 : 0); }

/* The variant's source: 1 marks every temporary precise (no reassociation,
 * contraction or NaN-unsafe folding), 2 replaces the fog output with 1.0. */
static char *replace_all(char *s, const char *from, const char *to)
{
    size_t fl = strlen(from), tl = strlen(to), n = 0;
    for (const char *p = strstr(s, from); p; p = strstr(p + fl, from)) n++;
    if (!n) return s;
    char *out = malloc(strlen(s) + n * (tl > fl ? tl - fl : 0) + 1), *o = out;
    if (!out) return s;
    for (const char *p = s, *q; ; p = q + fl) {
        q = strstr(p, from);
        if (!q) { strcpy(o, p); break; }
        memcpy(o, p, (size_t)(q - p)); o += q - p;
        memcpy(o, to, tl); o += tl;
    }
    free(s);
    return out;
}
char *resot_nx_vs_variant(char *source, int variant)
{
    if (variant == 1) {
        source = replace_all(source, "\nvec4 R", "\nprecise vec4 R");
        source = replace_all(source, "\nvec4 O3=", "\nprecise vec4 O3=");
        source = replace_all(source, "{ vec4 a=", "{ precise vec4 a=");
        source = replace_all(source, " vec4 m=", " precise vec4 m=");
    } else if (variant == 2) {
        source = replace_all(source, "vsh_fog(O5.x)", "1.0");
    }
    return source;
}
/* ── the settings menu (menu_switch.c) ──────────────────────────────────
 * Minus and Plus together open it. So that this does not also give the game
 * Back and Start, a press of Minus or Plus reaches the game SB_WAIT_MS late:
 * held longer it goes through as it is; let go sooner, the game gets a press
 * of SB_PULSE_MS; joined by the other one, the game never sees either. While
 * the menu is open, and until every button is let go after it closes, the
 * game gets a neutral pad. */
extern int  resot_nx_menu_is_open(void);
extern void resot_nx_menu_toggle(void);
extern void resot_nx_menu_key(int key);
extern void resot_nx_fps_counter(int on);
#define SB_WAIT_MS  120u
#define SB_PULSE_MS 100u
static volatile int s_block_all, s_hide_sb;
static volatile WORD s_pulse_bits;
static volatile u64 s_pulse_until;
static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

/* RESOT_MENU_PRESS="30:menu,31:down,32:a": Switch buttons pressed at those
 * seconds after start, for the menu (tests in an emulator). Names: menu
 * (Minus + Plus), up down left right a b, plus and minus alone. */
static u64 menu_script(void)
{
    static int parsed, count, next;
    static struct { u64 at_ms; u64 bits; } presses[24];
    static u64 start;
    if (!parsed) {
        const char *e = getenv("RESOT_MENU_PRESS");
        parsed = 1;
        start = now_ms();
        while (e && *e && count < 24) {
            unsigned secs = 0;
            char name[8] = {0};
            if (sscanf(e, "%u:%7[a-z]", &secs, name) == 2) {
                u64 b = !strcmp(name, "menu") ? (HidNpadButton_Plus | HidNpadButton_Minus)
                      : !strcmp(name, "mark") ? (HidNpadButton_Minus | HidNpadButton_L)
                      : !strcmp(name, "up") ? HidNpadButton_Up : !strcmp(name, "down") ? HidNpadButton_Down
                      : !strcmp(name, "left") ? HidNpadButton_Left : !strcmp(name, "right") ? HidNpadButton_Right
                      : !strcmp(name, "a") ? HidNpadButton_A : !strcmp(name, "b") ? HidNpadButton_B
                      : !strcmp(name, "plus") ? HidNpadButton_Plus : !strcmp(name, "minus") ? HidNpadButton_Minus : 0;
                presses[count].at_ms = (u64)secs * 1000ull;
                presses[count++].bits = b;
            }
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    if (next < count && now_ms() - start >= presses[next].at_ms) return presses[next++].bits;
    return 0;
}

/* Minus + L: a report of what is on the screen now, for a fault seen on the console: six pictures in a row (shots/burst-<HHMMSS>-<n>.bmp), the list of
 * everything drawn in two frames (logs/draws-<HHMMSS>-<n>.txt and .bin) and the place in the log. The picture stands still for a moment while it writes. */
static void mark_report(void)
{
    extern unsigned g_resot_dump_count, g_resot_dump_step, g_resot_dump_id;
    extern void ret2t_live_command(const char *line);
    extern void resot_nx_note(const char *text, unsigned after_ms, unsigned for_ms);
    static u64 last;
    time_t now = time(NULL);
    struct tm tm;
    char line[32];
    unsigned id;
    if (last && now_ms() - last < 3000) return;
    last = now_ms();
    localtime_r(&now, &tm);
    id = (unsigned)(tm.tm_hour * 10000 + tm.tm_min * 100 + tm.tm_sec);
    snprintf(line, sizeof line, "mark %u", id ? id : 1u);
    ret2t_live_command(line);          /* target_hooks.c: the place, and the lists */
    g_resot_dump_id = id ? id : 1u; g_resot_dump_count = 6; g_resot_dump_step = 1;
    g_resot_dump_request = 1;          /* sdl_gpu_deko3d.cpp */
    g_resot_dump_presses++;
    resot_nx_note("Glitch report saved", 700, 2500);   /* after the pictures */
}

static void menu_poll(PadState *p)
{
    static int sb_state;          /* 0 idle, 1 held back, 2 passed, 3 swallowed */
    static int wait_release;
    static u64 sb_since;
    static WORD sb_pending;
    const u64 SB = HidNpadButton_Plus | HidNpadButton_Minus, MARK = HidNpadButton_Minus | HidNpadButton_L;
    const u64 REAL = HidNpadButton_A | HidNpadButton_B | HidNpadButton_X | HidNpadButton_Y |
        HidNpadButton_StickL | HidNpadButton_StickR | HidNpadButton_L | HidNpadButton_R |
        HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Plus | HidNpadButton_Minus |
        HidNpadButton_Left | HidNpadButton_Up | HidNpadButton_Right | HidNpadButton_Down;
    int connected = padIsConnected(p);
    u64 held = connected ? padGetButtons(p) : 0, down = connected ? padGetButtonsDown(p) : 0;
    u64 scripted = menu_script(), t = now_ms();
    if (scripted) { down |= scripted; held |= scripted & (SB | HidNpadButton_L); }
    if ((held & SB) == SB && (down & SB)) {
        resot_nx_menu_toggle();
        sb_state = 3;
        wait_release = 1;
    } else if ((held & MARK) == MARK && (down & MARK) && !resot_nx_menu_is_open()) {
        mark_report();
        sb_state = 3;
        wait_release = 1;
    } else if (resot_nx_menu_is_open()) {
        if (down & HidNpadButton_AnyUp) resot_nx_menu_key('u');
        if (down & HidNpadButton_AnyDown) resot_nx_menu_key('d');
        if (down & HidNpadButton_AnyLeft) resot_nx_menu_key('l');
        if (down & HidNpadButton_AnyRight) resot_nx_menu_key('r');
        if (down & HidNpadButton_A) resot_nx_menu_key('a');
        if (down & HidNpadButton_B) resot_nx_menu_key('b');
        wait_release = 1;
    }
    /* Back and Start held back while Minus + Plus may still follow. */
    if (!(held & SB)) {
        if (sb_state == 1) { s_pulse_bits = sb_pending; s_pulse_until = t + SB_PULSE_MS; }
        sb_state = 0;
    } else if (sb_state == 0) {
        sb_state = 1; sb_since = t; sb_pending = 0;
    }
    if (sb_state == 1) {
        if (held & HidNpadButton_Plus) sb_pending |= XBOX_GAMEPAD_START;
        if (held & HidNpadButton_Minus) sb_pending |= XBOX_GAMEPAD_BACK;
        if (t - sb_since >= SB_WAIT_MS) sb_state = 2;
    }
    if (wait_release && !resot_nx_menu_is_open() && !(held & REAL)) wait_release = 0;
    s_hide_sb = sb_state == 1 || sb_state == 3;
    s_block_all = resot_nx_menu_is_open() || wait_release;
}

/* RESOT_DEV_KEYS=1: the port's development combos (Minus + ZL/ZR/right
 * stick), off for players. */
static int dev_keys(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_DEV_KEYS"); on = e && *e == '1'; }
    return on;
}

void resot_nx_input_poll(void)
{
    static int env_checked;
    int toggle = 0;
    if (!env_checked) {
        const char *e = getenv("RESOT_SHOW_FPS");
        env_checked = 1;
        if (e && *e == '1') resot_nx_fps_counter(1);
        /* RESOT_VS_VARIANT=0..3: the Minus + ZL variant to start with (tests). */
        if ((e = getenv("RESOT_VS_VARIANT")) != NULL && *e >= '0' && *e <= '4') g_resot_ab_vs_variant = *e - '0';
    }
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        padUpdate(&s_pads[i]);
        if (i == 0) menu_poll(&s_pads[0]);
        if (dev_keys() && padIsConnected(&s_pads[i]) && (padGetButtons(&s_pads[i]) & HidNpadButton_Minus)) {
            u64 down = padGetButtonsDown(&s_pads[i]);
            if (down & HidNpadButton_StickR) toggle = 1;
            if (down & HidNpadButton_ZR) {
                g_resot_step_off = !g_resot_step_off;
                fprintf(stderr, "[AB] KickOffs completed %s\n",
                        g_resot_step_off ? "a segment at a time (run 17)" : "one at a time (run 18+)");
            }
            if (down & HidNpadButton_ZL) {
                /* run 28: cycle from the default skin-noopt (see next[])
                 * (variant numbers: nv2a_hw_native.inc ng_translated_vs) */
                static const int next[5] = {1, 3, 4, 2, 0};   /* skin-noopt -> nofog -> skin-interp -> interp -> skin-slow */
                static const char *const name[5] = {"nofog", "skin-interp", "skin-slow", "interp", "skin-noopt"};
                int v = g_resot_ab_vs_variant;
                g_resot_ab_vs_variant = next[v >= 0 && v <= 4 ? v : 0];
                fprintf(stderr, "[AB] vertex programs: %s\n", name[g_resot_ab_vs_variant]);
            }

        }
    }
    pthread_mutex_unlock(&s_lock);
    if (toggle) xbox_FramebufferToggleDebugPanel();
}

void xbox_InputInit(void) {}

/* RESOT_AUTO_PRESS="40:start,48:a,70:rleft:2000": Xbox buttons or stick
 * directions held at those seconds after start (a quarter second, or the
 * milliseconds given), on port 0. Sticks: lup ldown lleft lright (move),
 * rup rdown rleft rright (camera). Lets a test drive the menus
 * in an emulator without someone at the keyboard. Names: a b x y start back
 * up down left right lt rt white black. */
static void auto_press(XBOX_GAMEPAD *g)
{
    static int parsed, count;
    static struct { u64 at_ms, hold_ms; char name[8]; } presses[24];
    static u64 start;
    if (!parsed) {
        const char *e = getenv("RESOT_AUTO_PRESS");
        parsed = 1;
        start = armTicksToNs(armGetSystemTick()) / 1000000ull;
        while (e && *e && count < 24) {
            unsigned secs = 0, hold = 250;
            char name[8] = {0};
            if (sscanf(e, "%u:%7[a-z]:%u", &secs, name, &hold) >= 2) {
                presses[count].at_ms = (u64)secs * 1000ull;
                presses[count].hold_ms = hold;
                memcpy(presses[count].name, name, sizeof name);
                count++;
            }
            e = strchr(e, ',');
            if (e) e++;
        }
        if (count) fprintf(stderr, "[INPUT] %d scripted presses (RESOT_AUTO_PRESS)\n", count);
    }
    u64 now = armTicksToNs(armGetSystemTick()) / 1000000ull - start;
    for (int i = 0; i < count; i++) {
        if (now < presses[i].at_ms || now > presses[i].at_ms + presses[i].hold_ms) continue;
        const char *n = presses[i].name;
        if (!strcmp(n, "a")) g->bAnalogButtons[XBOX_BUTTON_A] = 255;
        else if (!strcmp(n, "b")) g->bAnalogButtons[XBOX_BUTTON_B] = 255;
        else if (!strcmp(n, "x")) g->bAnalogButtons[XBOX_BUTTON_X] = 255;
        else if (!strcmp(n, "y")) g->bAnalogButtons[XBOX_BUTTON_Y] = 255;
        else if (!strcmp(n, "start")) g->wButtons |= XBOX_GAMEPAD_START;
        else if (!strcmp(n, "back")) g->wButtons |= XBOX_GAMEPAD_BACK;
        else if (!strcmp(n, "lt")) g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = 255;
        else if (!strcmp(n, "rt")) g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = 255;
        else if (!strcmp(n, "white")) g->bAnalogButtons[XBOX_BUTTON_WHITE] = 255;
        else if (!strcmp(n, "black")) g->bAnalogButtons[XBOX_BUTTON_BLACK] = 255;
        else if (!strcmp(n, "up")) g->wButtons |= XBOX_GAMEPAD_DPAD_UP;
        else if (!strcmp(n, "down")) g->wButtons |= XBOX_GAMEPAD_DPAD_DOWN;
        else if (!strcmp(n, "left")) g->wButtons |= XBOX_GAMEPAD_DPAD_LEFT;
        else if (!strcmp(n, "right")) g->wButtons |= XBOX_GAMEPAD_DPAD_RIGHT;
        /* sticks: l = move, r = camera */
        else if (!strcmp(n, "lup")) g->sThumbLY = 32767;
        else if (!strcmp(n, "ldown")) g->sThumbLY = -32767;
        else if (!strcmp(n, "lleft")) g->sThumbLX = -32767;
        else if (!strcmp(n, "lright")) g->sThumbLX = 32767;
        else if (!strcmp(n, "rup")) g->sThumbRY = 32767;
        else if (!strcmp(n, "rdown")) g->sThumbRY = -32767;
        else if (!strcmp(n, "rleft")) g->sThumbRX = -32767;
        else if (!strcmp(n, "rright")) g->sThumbRX = 32767;
    }
}

static BYTE analog(u64 buttons, u64 mask) { return (buttons & mask) ? 255 : 0; }

static SHORT stick(s32 v) { return (SHORT)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }

DWORD xbox_InputGetState(DWORD port, XBOX_INPUT_STATE *state)
{
    if (port >= XBOX_MAX_CONTROLLERS || !state || !s_started)
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(state, 0, sizeof *state);
    pthread_mutex_lock(&s_lock);
    PadState *s = &s_pads[port];
    if (!padIsConnected(s)) {
        pthread_mutex_unlock(&s_lock);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    u64 b = padGetButtons(s);
    HidAnalogStickState l = padGetStickPos(s, 0), r = padGetStickPos(s, 1);
    pthread_mutex_unlock(&s_lock);

    XBOX_GAMEPAD *g = &state->Gamepad;
    WORD w = 0;
    if (b & HidNpadButton_Up)     w |= XBOX_GAMEPAD_DPAD_UP;
    if (b & HidNpadButton_Down)   w |= XBOX_GAMEPAD_DPAD_DOWN;
    if (b & HidNpadButton_Left)   w |= XBOX_GAMEPAD_DPAD_LEFT;
    if (b & HidNpadButton_Right)  w |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (b & HidNpadButton_Plus)   w |= XBOX_GAMEPAD_START;
    if (b & HidNpadButton_Minus)  w |= XBOX_GAMEPAD_BACK;
    if (b & HidNpadButton_StickL) w |= XBOX_GAMEPAD_LEFT_THUMB;
    if (b & HidNpadButton_StickR) w |= XBOX_GAMEPAD_RIGHT_THUMB;
    g->wButtons = w;
    /* reWW: RESOT_BUTTONS=letter (env.txt) takes the face buttons by their
     * letter (Switch X = Xbox X, the attack) instead of by position. */
    static int by_pos = -1;
    if (by_pos < 0) { const char *e = getenv("RESOT_BUTTONS"); by_pos = !(e && !strcmp(e, "letter")); }
    if (by_pos) {
        g->bAnalogButtons[XBOX_BUTTON_A] = analog(b, HidNpadButton_B);
        g->bAnalogButtons[XBOX_BUTTON_B] = analog(b, HidNpadButton_A);
        g->bAnalogButtons[XBOX_BUTTON_X] = analog(b, HidNpadButton_Y);
        g->bAnalogButtons[XBOX_BUTTON_Y] = analog(b, HidNpadButton_X);
    } else {
        g->bAnalogButtons[XBOX_BUTTON_A] = analog(b, HidNpadButton_A);
        g->bAnalogButtons[XBOX_BUTTON_B] = analog(b, HidNpadButton_B);
        g->bAnalogButtons[XBOX_BUTTON_X] = analog(b, HidNpadButton_X);
        g->bAnalogButtons[XBOX_BUTTON_Y] = analog(b, HidNpadButton_Y);
    }
    g->bAnalogButtons[XBOX_BUTTON_WHITE] = analog(b, HidNpadButton_L);
    g->bAnalogButtons[XBOX_BUTTON_BLACK] = analog(b, HidNpadButton_R);
    g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = analog(b, HidNpadButton_ZL);
    g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = analog(b, HidNpadButton_ZR);
    /* libnx's sticks are +-32767 with up positive, as the Xbox's. */
    g->sThumbLX = stick(l.x);
    g->sThumbLY = stick(l.y);
    g->sThumbRX = stick(r.x);
    g->sThumbRY = stick(r.y);

    if (s_block_all) {
        memset(g, 0, sizeof *g);          /* the settings menu has the pad */
    } else if (port == 0) {
        if (s_hide_sb) g->wButtons &= (WORD)~(XBOX_GAMEPAD_START | XBOX_GAMEPAD_BACK);
        if (s_pulse_bits && now_ms() < s_pulse_until) g->wButtons |= s_pulse_bits;
    }
    if (port == 0) auto_press(g);
    state->dwPacketNumber = ++s_packet[port];
    if (s_host_filter)
        s_host_filter(state, (unsigned)port);
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD port, const XBOX_VIBRATION *v)
{
    HidVibrationValue values[2];
    if (port >= XBOX_MAX_CONTROLLERS || !v)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!s_vib_ok[port]) return ERROR_SUCCESS;
    float amp[2] = { v->wLeftMotorSpeed / 65535.0f, v->wRightMotorSpeed / 65535.0f };
    for (int i = 0; i < 2; i++) {
        values[i].amp_low = amp[i];
        values[i].freq_low = 160.0f;
        values[i].amp_high = amp[i];
        values[i].freq_high = 320.0f;
    }
    pthread_mutex_lock(&s_lock);
    hidSendVibrationValues(s_vib[port], values, 2);
    pthread_mutex_unlock(&s_lock);
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD port)
{
    int connected;
    if (port >= XBOX_MAX_CONTROLLERS || !s_started) return FALSE;
    pthread_mutex_lock(&s_lock);
    connected = padIsConnected(&s_pads[port]);
    pthread_mutex_unlock(&s_lock);
    return connected ? TRUE : FALSE;
}

DWORD xbox_InputGetCapabilities(DWORD port, DWORD flags, XBOX_INPUT_CAPABILITIES *caps)
{
    (void)flags;
    if (!caps || !xbox_InputIsConnected(port))
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(caps, 0, sizeof *caps);
    caps->Type = 1;
    caps->SubType = 1;
    return ERROR_SUCCESS;
}

/* The Xbox A (the bottom button) skips a movie (the targets' hooks). */
int resot_movie_skip_down(void)
{
    uint8_t report[20];
    return xbox_FramebufferKeyDown(VK_SPACE)
        || (usb_gamepad_report(0, report, sizeof report) == 20 && report[4] > 30);
}
