/* libScePad on SDL3 gamepads, with a keyboard fallback. SDL events are pumped
 * by the window thread (gpu/shim/window.cpp); here state is only sampled.
 *
 * Default keyboard layout (THEORDER_KEY_MAP changes the buttons, see apply_button_map):
 *   WASD left stick, arrow keys right stick, Space Cross, LShift Circle,
 *   E Square, Q Triangle, 1 L1, 3 R1, R L2, F R2, Z L3, C R3,
 *   Enter Options, Tab left touchpad (photo mode), Backspace right touchpad (pause menu),
 *   IJKL d-pad (I up, K down, J left, L right). */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/theordergpu.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <SDL3/SDL.h>
#include <sys/stat.h>

#define ERR_INVALID_ARG ((int32_t)0x80920001)
#define ERR_INVALID_HANDLE ((int32_t)0x80920003)
#define ERR_ALREADY_OPENED ((int32_t)0x80920004)
#define ERR_NOT_INITIALIZED ((int32_t)0x80920005)
#define PAD_HANDLE 1

enum {
    BTN_L3=0x2, BTN_R3=0x4, BTN_OPTIONS=0x8, BTN_UP=0x10, BTN_RIGHT=0x20, BTN_DOWN=0x40, BTN_LEFT=0x80,
    BTN_L2=0x100, BTN_R2=0x200, BTN_L1=0x400, BTN_R1=0x800, BTN_TRIANGLE=0x1000, BTN_CIRCLE=0x2000,
    BTN_CROSS=0x4000, BTN_SQUARE=0x8000, BTN_TOUCHPAD=0x100000,
    /* Host-only sources, never shown to the game: a click on one side of the touchpad from a
     * button or key without a touch surface (play_click turns them into a touch and a click). */
    CLICK_LEFT=0x40000000, CLICK_RIGHT=0x80000000,
};
typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    PadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} PadData;
typedef struct {
    float pixel_density; uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} ControllerInfo;
_Static_assert(sizeof(PadData)==120,"OrbisPadData layout");
_Static_assert(sizeof(PadTouch)==8,"OrbisPadTouch layout");
_Static_assert(__builtin_offsetof(PadData,touches)==60,"OrbisPadData touch offset");
_Static_assert(__builtin_offsetof(PadData,timestamp)==80,"OrbisPadData timestamp offset");
_Static_assert(sizeof(ControllerInfo)==28,"OrbisPadControllerInformation layout");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized, opened, sdl_ready;
static SDL_Gamepad *gamepad;
static size_t reads;
static uint8_t connected_count;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }
static uint8_t axis(int16_t v) { int x=(v+32768)>>8; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static uint8_t trigger(int16_t v) { int x=v>>7; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static uint16_t touch_axis(float v, int max) {
    return (uint16_t)(v<=0.0f ? 0 : v>=1.0f ? max : (int)(v*max+0.5f));
}

/* A click without a touch surface (Back/View, Tab, Backspace, the pad file) is played like a
 * finger: the touch is reported CLICK_LEAD_US before the button, the button stays at least
 * CLICK_HOLD_US, and the touch lingers CLICK_TAIL_US after the release: games read a click
 * on its release with the finger still down, and ignore a touch that comes and goes with the
 * button. The side is chosen when the click starts and kept: the right source with L1 held is
 * a left click (for pads without a touchpad). */
enum { CLICK_LEAD_US=50000, CLICK_HOLD_US=50000, CLICK_TAIL_US=100000 };
static struct { int side; uint64_t pressed, released; } click={-1,0,0};
static void play_click(PadData *d) {
    const uint64_t now=d->timestamp;
    uint32_t sources=d->buttons & (CLICK_LEFT|CLICK_RIGHT);
    d->buttons&=~(CLICK_LEFT|CLICK_RIGHT);
    if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) { /* a replay, or a pad without fingers */
        d->buttons&=~BTN_TOUCHPAD;
        sources|=CLICK_LEFT;
    }
    const int side=(sources & CLICK_LEFT) ? 0 : (sources & CLICK_RIGHT) ? !(d->buttons & BTN_L1) : -1;
    if (side>=0 && (click.side<0 || click.released)) { click.side=side; click.pressed=now; click.released=0; }
    else if (side<0 && click.side>=0 && !click.released) click.released=now;
    if (click.side<0) return;
    const uint64_t down=click.pressed+CLICK_LEAD_US;
    uint64_t up=down+CLICK_HOLD_US;
    if (!click.released) up=UINT64_MAX;
    else if (click.released>up) up=click.released;
    if (now>=up && now-up>=CLICK_TAIL_US) { click.side=-1; return; }
    if (d->touch_count<2) {
        d->touches[d->touch_count]=(PadTouch){.x=click.side ? 1440 : 480,.y=471,.id=d->touch_count};
        ++d->touch_count;
    }
    if (now>=down && now<up) d->buttons|=BTN_TOUCHPAD;
}

static void motion_sensors(SDL_Gamepad *g);   /* defined with the motion code below */
/* Opens the first gamepad SDL knows about; called under lock. */
static SDL_Gamepad *current_gamepad(void) {
    if (!sdl_ready) sdl_ready = SDL_WasInit(SDL_INIT_GAMEPAD) ? 1 : SDL_InitSubSystem(SDL_INIT_GAMEPAD) ? 1 : -1;
    if (sdl_ready<0) return NULL;
    if (gamepad && !SDL_GamepadConnected(gamepad)) { SDL_CloseGamepad(gamepad); gamepad=NULL; }
    if (!gamepad) {
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        if (ids && count>0) {
            gamepad=SDL_OpenGamepad(ids[0]);
            if (gamepad) { ++connected_count; printf("Runtime: gamepad connected: %s\n",SDL_GetGamepadName(gamepad)); motion_sensors(gamepad); }
        }
        SDL_free(ids);
    }
    return gamepad;
}
/* Button sources: a host button or key and the PS4 button it presses. The defaults below can be
 * changed per PS4 button with THEORDER_PAD_MAP (gamepad) and THEORDER_KEY_MAP (keyboard), e.g.
 * THEORDER_KEY_MAP="cross=Q,square=Left Shift" or THEORDER_PAD_MAP="cross=b,circle=a": comma-separated
 * <ps4 button>=<SDL key or gamepad button name>. A mapped PS4 button loses its default sources.
 * touchpad_left (alias touchpad) and touchpad_right are the two sides of the touchpad click:
 * photo mode and the pause menu. Back/View (Share on a DualSense) is the right click, and with
 * L1 held the left one. Sticks, triggers, the real touchpad click and the overlay shortcuts are
 * not remapped. */
static const struct { const char *name; uint32_t ps; } ps_names[]={
    {"cross",BTN_CROSS}, {"circle",BTN_CIRCLE}, {"square",BTN_SQUARE}, {"triangle",BTN_TRIANGLE},
    {"l1",BTN_L1}, {"r1",BTN_R1}, {"l2",BTN_L2}, {"r2",BTN_R2}, {"l3",BTN_L3}, {"r3",BTN_R3},
    {"options",BTN_OPTIONS}, {"touchpad",CLICK_LEFT}, {"touchpad_left",CLICK_LEFT}, {"touchpad_right",CLICK_RIGHT},
    {"up",BTN_UP}, {"down",BTN_DOWN}, {"left",BTN_LEFT}, {"right",BTN_RIGHT},
};
typedef struct { int source; uint32_t ps; } ButtonSource;
typedef struct { ButtonSource entries[48]; size_t count; } ButtonMap;
static ButtonMap pad_map={{
    {SDL_GAMEPAD_BUTTON_SOUTH,BTN_CROSS}, {SDL_GAMEPAD_BUTTON_EAST,BTN_CIRCLE},
    {SDL_GAMEPAD_BUTTON_WEST,BTN_SQUARE}, {SDL_GAMEPAD_BUTTON_NORTH,BTN_TRIANGLE},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,BTN_L1}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,BTN_R1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK,BTN_L3}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK,BTN_R3},
    {SDL_GAMEPAD_BUTTON_START,BTN_OPTIONS}, {SDL_GAMEPAD_BUTTON_BACK,CLICK_RIGHT},
    {SDL_GAMEPAD_BUTTON_TOUCHPAD,BTN_TOUCHPAD},
    {SDL_GAMEPAD_BUTTON_DPAD_UP,BTN_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN,BTN_DOWN},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT,BTN_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT,BTN_RIGHT},
},15};
static ButtonMap key_map={{
    {SDL_SCANCODE_SPACE,BTN_CROSS}, {SDL_SCANCODE_RETURN,BTN_CROSS},
    {SDL_SCANCODE_LSHIFT,BTN_CIRCLE}, {SDL_SCANCODE_ESCAPE,BTN_CIRCLE},
    {SDL_SCANCODE_E,BTN_SQUARE}, {SDL_SCANCODE_Q,BTN_TRIANGLE},
    {SDL_SCANCODE_1,BTN_L1}, {SDL_SCANCODE_3,BTN_R1},
    {SDL_SCANCODE_R,BTN_L2}, {SDL_SCANCODE_F,BTN_R2},
    {SDL_SCANCODE_Z,BTN_L3}, {SDL_SCANCODE_C,BTN_R3},
    {SDL_SCANCODE_TAB,CLICK_LEFT}, {SDL_SCANCODE_BACKSPACE,CLICK_RIGHT},
    {SDL_SCANCODE_I,BTN_UP}, {SDL_SCANCODE_K,BTN_DOWN},
    {SDL_SCANCODE_J,BTN_LEFT}, {SDL_SCANCODE_L,BTN_RIGHT},
    {SDL_SCANCODE_UP,BTN_UP}, {SDL_SCANCODE_DOWN,BTN_DOWN},
    {SDL_SCANCODE_LEFT,BTN_LEFT}, {SDL_SCANCODE_RIGHT,BTN_RIGHT},
},22};

static char *trim(char *text) {
    while (*text==' ' || *text=='\t') ++text;
    char *end=text+strlen(text);
    while (end>text && (end[-1]==' ' || end[-1]=='\t' || end[-1]=='\r' || end[-1]=='\n')) *--end=0;
    return text;
}

/* Applies a THEORDER_PAD_MAP/THEORDER_KEY_MAP value; returns how many entries were used. Bad entries are
 * logged and skipped, so their PS4 button keeps its default. */
static int apply_button_map(ButtonMap *map, const char *spec, bool keyboard) {
    if (!spec || !*spec) return 0;
    char copy[1024];
    snprintf(copy,sizeof(copy),"%s",spec);
    int used=0;
    char *entry=copy;
    while (entry) {
        char *next=strchr(entry,',');
        if (next) *next++=0;
        char *eq=strchr(entry,'=');
        if (!eq) {
            if (*trim(entry)) printf("Runtime: pad map: ignored '%s' (expected button=name)\n",trim(entry));
            entry=next;
            continue;
        }
        *eq=0;
        const char *button=trim(entry), *name=trim(eq+1);
        entry=next;
        uint32_t ps=0;
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!SDL_strcasecmp(button,ps_names[i].name)) ps=ps_names[i].ps;
        const int source=!*name ? -1 : keyboard ? (int)SDL_GetScancodeFromName(name) : (int)SDL_GetGamepadButtonFromString(name);
        if (!ps || source<=(keyboard ? (int)SDL_SCANCODE_UNKNOWN : (int)SDL_GAMEPAD_BUTTON_INVALID)) {
            printf("Runtime: pad map: ignored '%s=%s'\n",button,name);
            continue;
        }
        size_t kept=0;
        for (size_t i=0;i<map->count;++i) if (map->entries[i].ps!=ps) map->entries[kept++]=map->entries[i];
        map->count=kept;
        if (map->count<sizeof(map->entries)/sizeof(*map->entries)) map->entries[map->count++]=(ButtonSource){source,ps};
        ++used;
    }
    return used;
}

static void load_button_maps(void) {
    static bool loaded;
    if (loaded) return;
    loaded=true;
    const int pad=apply_button_map(&pad_map,getenv("THEORDER_PAD_MAP"),false);
    const int keys=apply_button_map(&key_map,getenv("THEORDER_KEY_MAP"),true);
    if (pad || keys) printf("Runtime: pad map: %d gamepad and %d keyboard buttons remapped\n",pad,keys);
}

/* Mouse look: the motion turns the right stick, with the bloodborne_pc port's response
 * (runtime_pad.c mouse_to_axis, after shadPS4's EmulateJoystick): the delta scaled to a 33 ms
 * window (no frame rate dependence), magnitude * speed plus a small push faded in for slow moves,
 * capped at full deflection and eased over ~25 ms. */
static double mouse_stick_x, mouse_stick_y;
static uint64_t mouse_sample_us;
static void mouse_to_stick(float dx, float dy, float speed, int *out_x, int *out_y) {
    const uint64_t now=now_us();
    double dt_ms=mouse_sample_us ? (double)(now-mouse_sample_us)/1000.0 : 33.0;
    if (dt_ms<1.0) dt_ms=1.0;
    if (dt_ms>100.0) dt_ms=100.0;
    mouse_sample_us=now;
    const double sdx=dx*(33.0/dt_ms), sdy=dy*(33.0/dt_ms), magnitude=sqrt(sdx*sdx+sdy*sdy);
    double target_x=0.0, target_y=0.0;
    if (magnitude>=0.01) {
        double v=magnitude*speed+0.125*128.0*(magnitude<1.0 ? magnitude : 1.0);
        if (v>128.0) v=128.0;
        const double angle=atan2(sdy,sdx);
        target_x=cos(angle)*v;
        target_y=sin(angle)*v;
    }
    const double alpha=1.0-exp(-dt_ms/25.0);
    mouse_stick_x+=(target_x-mouse_stick_x)*alpha;
    mouse_stick_y+=(target_y-mouse_stick_y)*alpha;
    *out_x=(int)lround(mouse_stick_x);
    *out_y=(int)lround(mouse_stick_y);
}
/* Buttons: left fires (R2), right aims (L2), middle R3, back/forward side buttons L1/R1. */
static void mouse_input(PadData *d) {
    TheOrderMouse m;
    theordergpu_mouse_take(&m);
    if (!m.captured) { mouse_sample_us=0; mouse_stick_x=mouse_stick_y=0.0; return; }
    static const struct { uint32_t mask, ps; } buttons[]={
        {SDL_BUTTON_LMASK,BTN_R2}, {SDL_BUTTON_RMASK,BTN_L2}, {SDL_BUTTON_MMASK,BTN_R3},
        {SDL_BUTTON_X1MASK,BTN_L1}, {SDL_BUTTON_X2MASK,BTN_R1}};
    for (size_t i=0;i<sizeof(buttons)/sizeof(buttons[0]);++i)
        if (m.buttons & buttons[i].mask) d->buttons|=buttons[i].ps;
    if (d->buttons & BTN_L2) d->l2=255;
    if (d->buttons & BTN_R2) d->r2=255;
    int mx=0, my=0;
    mouse_to_stick(m.dx,m.dy,m.sensitivity,&mx,&my);
    const int x=d->right_x-128+mx, y=d->right_y-128+my;
    d->right_x=(uint8_t)(128+(x<-128 ? -128 : x>127 ? 127 : x));
    d->right_y=(uint8_t)(128+(y<-128 ? -128 : y>127 ? 127 : y));
}

/* ---- Motion sensor (issue #5). SDL reports acceleration in m/s^2 and gyro in rad/s; the PS4 reports
 * acceleration in g (rest gravity ~0.96 g on Y) and angular velocity in rad/s, each axis clamped to
 * +-4 g / +-35 rad/s, plus an orientation quaternion (x y z w, body -> world) integrated from the gyro.
 * The game switches the sensor on with scePadSetMotionSensorState and re-zeroes it with
 * scePadResetOrientation; off means identity orientation and zeroed vectors, as on the console.
 * Sensor streams are (re)started whenever a pad opens, so a reconnect resumes sampling. */
#define MOTION_G 9.80665f
#define MOTION_ACCEL_CLAMP 4.0f
#define MOTION_GYRO_CLAMP 35.0f
#define MOTION_GYRO_DEADBAND 0.02f   /* rad/s, while scePadSetAngularVelocityDeadbandState is on */
#define MOTION_TILT_GAIN 0.02f       /* blend toward gravity per read, while scePadSetTiltCorrectionState is on */
static int motion_enabled, gyro_deadband, tilt_correction;
static int sensor_accel, sensor_gyro;
static float orient_x, orient_y, orient_z, orient_w = 1.0f;
static uint64_t motion_last_us;
static float motion_peak_accel, motion_peak_gyro;
static unsigned long motion_reads, motion_log_every, motion_logged;

static float clampf(float v, float limit) { return v < -limit ? -limit : v > limit ? limit : v; }
static void quat_normalize(float *x, float *y, float *z, float *w) {
    const float n = sqrtf(*x * *x + *y * *y + *z * *z + *w * *w);
    if (n > 0.0f) { *x /= n; *y /= n; *z /= n; *w /= n; }
}
/* q *= p (Hamilton product). */
static void quat_mul(float *x, float *y, float *z, float *w, float px, float py, float pz, float pw) {
    const float qx = *x, qy = *y, qz = *z, qw = *w;
    *x = qw * px + qx * pw + qy * pz - qz * py;
    *y = qw * py - qx * pz + qy * pw + qz * px;
    *z = qw * pz + qx * py - qy * px + qz * pw;
    *w = qw * pw - qx * px - qy * py - qz * pz;
}
/* v = q v q* : rotate a body-frame vector into the world frame. */
static void quat_rotate(float x, float y, float z, float w, float *vx, float *vy, float *vz) {
    const float tx = 2.0f * (y * *vz - z * *vy), ty = 2.0f * (z * *vx - x * *vz), tz = 2.0f * (x * *vy - y * *vx);
    *vx += w * tx + (y * tz - z * ty);
    *vy += w * ty + (z * tx - x * tz);
    *vz += w * tz + (x * ty - y * tx);
}
/* Body-frame angular velocity (rad/s) over dt: q += 0.5 dt * (q * (0, w)). */
static void quat_integrate(float *x, float *y, float *z, float *w, float wx, float wy, float wz, float dt) {
    float px = *x, py = *y, pz = *z, pw = *w;
    quat_mul(&px, &py, &pz, &pw, 0.0f, wx, wy, wz);
    const float k = 0.5f * dt;
    *x += px * k; *y += py * k; *z += pz * k; *w += pw * k;
    quat_normalize(x, y, z, w);
}
/* Tilt correction: nudge the integrated orientation toward the gravity direction the accelerometer
 * measures, by rotating the world frame about (measured up x world up) by a small fraction of the
 * error. Skipped unless the sample is gravity-dominated (|a| near 1 g). */
static void quat_tilt_correct(float *x, float *y, float *z, float *w, float ax, float ay, float az) {
    const float n = sqrtf(ax * ax + ay * ay + az * az);
    if (n < 0.5f || n > 1.5f) return;
    float ux = ax / n, uy = ay / n, uz = az / n;      /* measured world up, in body frame */
    quat_rotate(*x, *y, *z, *w, &ux, &uy, &uz);       /* -> world frame */
    const float ex = -uz, ey = 0.0f, ez = ux;         /* u x (0,1,0) */
    const float s = sqrtf(ex * ex + ey * ey + ez * ez);
    if (s < 1e-6f) return;
    const float angle = atan2f(s, uy) * MOTION_TILT_GAIN;
    const float h = angle * 0.5f, sn = sinf(h) / s;
    const float qx = *x, qy = *y, qz = *z, qw = *w;
    *x = ex * sn; *y = ey * sn; *z = ez * sn; *w = cosf(h);   /* δ: the world-frame correction */
    quat_mul(x, y, z, w, qx, qy, qz, qw);                       /* q := δ ⊗ q (pre-multiply) */
    quat_normalize(x, y, z, w);
}
/* Starts SDL's sensor streams for a freshly opened pad and re-zeroes the orientation. */
static void motion_sensors(SDL_Gamepad *g) {
    sensor_accel = g && SDL_GamepadHasSensor(g, SDL_SENSOR_ACCEL);
    sensor_gyro = g && SDL_GamepadHasSensor(g, SDL_SENSOR_GYRO);
    if (sensor_accel) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, true);
    if (sensor_gyro) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, true);
    orient_x = orient_y = orient_z = 0.0f; orient_w = 1.0f; motion_last_us = 0;
    printf("Runtime: pad motion sensors: accel=%s gyro=%s\n", sensor_accel ? "yes" : "no", sensor_gyro ? "yes" : "no");
}
static void sample_motion(PadData *d, SDL_Gamepad *g) {
    float acc[3] = {0, 0, 0}, gyro[3] = {0, 0, 0};
    if (motion_enabled && g && (sensor_accel || sensor_gyro)) {
        if (sensor_accel && !SDL_GetGamepadSensorData(g, SDL_SENSOR_ACCEL, acc, 3)) acc[0] = acc[1] = acc[2] = 0.0f;
        for (int i = 0; i < 3; ++i) acc[i] = clampf(acc[i] / MOTION_G, MOTION_ACCEL_CLAMP);
        if (sensor_gyro && !SDL_GetGamepadSensorData(g, SDL_SENSOR_GYRO, gyro, 3)) gyro[0] = gyro[1] = gyro[2] = 0.0f;
        for (int i = 0; i < 3; ++i) gyro[i] = clampf(gyro[i], MOTION_GYRO_CLAMP);
        if (gyro_deadband) for (int i = 0; i < 3; ++i) if (fabsf(gyro[i]) < MOTION_GYRO_DEADBAND) gyro[i] = 0.0f;
        if (sensor_gyro) {
            const float dt = motion_last_us ? clampf((float)(d->timestamp - motion_last_us) / 1000000.0f, 0.1f) : 0.0f;
            motion_last_us = d->timestamp;
            if (dt > 0.0f) quat_integrate(&orient_x, &orient_y, &orient_z, &orient_w, gyro[0], gyro[1], gyro[2], dt);
            if (tilt_correction && sensor_accel) quat_tilt_correct(&orient_x, &orient_y, &orient_z, &orient_w, acc[0], acc[1], acc[2]);
        }
        ++motion_reads;
        const float am = fmaxf(fmaxf(fabsf(acc[0]), fabsf(acc[1])), fabsf(acc[2]));
        const float gm = fmaxf(fmaxf(fabsf(gyro[0]), fabsf(gyro[1])), fabsf(gyro[2]));
        if (am > motion_peak_accel) motion_peak_accel = am;
        if (gm > motion_peak_gyro) motion_peak_gyro = gm;
        if (!motion_log_every) { const char *v = getenv("THEORDER_PAD_MOTION_LOG"); motion_log_every = v ? strtoul(v, NULL, 0) : 0; }
        if (motion_log_every && ++motion_logged >= motion_log_every) {
            motion_logged = 0;
            printf("Runtime: pad motion: acc=(%.2f %.2f %.2f) g gyro=(%.1f %.1f %.1f) rad/s orient=(%.3f %.3f %.3f %.3f)\n",
                   acc[0], acc[1], acc[2], gyro[0], gyro[1], gyro[2], orient_x, orient_y, orient_z, orient_w);
            fflush(stdout);
        }
    } else {
        orient_x = orient_y = orient_z = 0.0f; orient_w = 1.0f; motion_last_us = 0;   /* sensor off: identity, like the console */
    }
    for (int i = 0; i < 3; ++i) { d->acceleration[i] = acc[i]; d->angular_velocity[i] = gyro[i]; }
    d->orientation[0] = orient_x; d->orientation[1] = orient_y; d->orientation[2] = orient_z; d->orientation[3] = orient_w;
}

static void key_axis(uint8_t *axis, bool negative, bool positive) {
    if (negative || positive) *axis=(uint8_t)(128-(negative ? 128 : 0)+(positive ? 127 : 0));
}
static void sample_host(PadData *d) {
    memset(d,0,sizeof(*d));
    d->left_x=d->left_y=d->right_x=d->right_y=128;
    d->orientation[3]=1.0f;
    d->connected=1; d->connected_count=connected_count ? connected_count : 1;
    d->timestamp=now_us();
    SDL_Gamepad *g=current_gamepad();
    if (theordergpu_overlay_captures_input()) return; /* settings menu open: neutral input */
    const bool *k=SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(NULL) : NULL;
    load_button_maps();
    if (g) {
        for (size_t i=0;i<pad_map.count;++i)
            if (SDL_GetGamepadButton(g,(SDL_GamepadButton)pad_map.entries[i].source)) d->buttons|=pad_map.entries[i].ps;
        const uint32_t mapped=d->buttons;
        d->left_x=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTX)); d->left_y=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTY));
        d->right_x=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTX)); d->right_y=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTY));
        d->l2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER)); d->r2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        if (d->l2>30) d->buttons|=BTN_L2;
        if (d->r2>30) d->buttons|=BTN_R2;
        if (mapped & BTN_L2) d->l2=255;
        if (mapped & BTN_R2) d->r2=255;
        if (SDL_GetNumGamepadTouchpads(g)>0) {
            const int fingers=SDL_GetNumGamepadTouchpadFingers(g,0);
            for (int finger=0;finger<fingers && d->touch_count<2;++finger) {
                bool down=false;
                float x=0, y=0;
                if (SDL_GetGamepadTouchpadFinger(g,0,finger,&down,&x,&y,NULL) && down) {
                    d->touches[d->touch_count++]=(PadTouch){.x=touch_axis(x,1919),
                        .y=touch_axis(y,942),.id=(uint8_t)finger};
                }
            }
        }
    }
    sample_motion(d,g);
    mouse_input(d);
    /* The keyboard works with or without a gamepad: its buttons add to the pad's, and a stick
     * follows the keys only while one of them is held. */
    if (!k) return;
    for (size_t i=0;i<key_map.count;++i) if (k[key_map.entries[i].source]) d->buttons|=key_map.entries[i].ps;
    if (d->buttons & BTN_L2) d->l2=255;
    if (d->buttons & BTN_R2) d->r2=255;
    key_axis(&d->left_x,k[SDL_SCANCODE_A],k[SDL_SCANCODE_D]);
    key_axis(&d->left_y,k[SDL_SCANCODE_W],k[SDL_SCANCODE_S]);
    key_axis(&d->right_x,k[SDL_SCANCODE_LEFT],k[SDL_SCANCODE_RIGHT]);
    key_axis(&d->right_y,k[SDL_SCANCODE_UP],k[SDL_SCANCODE_DOWN]);
}

/* THEORDER_PAD_FILE=<file>: scripted input for automated runs. The file holds whitespace-separated
 * tokens, re-read when it changes: button names (cross circle square triangle l1 r1 l2 r2 l3 r3
 * options touchpad touchpad_left touchpad_right up down left right) are held while listed;
 * touchpad is the left side; lx= ly= rx= ry= (0..255) override the sticks. An empty file
 * releases everything. */
static struct { uint32_t buttons; int stick[4]; } injected={0,{-1,-1,-1,-1}};
static int replay_armed;      /* 1 while a THEORDER_PAD_REPLAY recording plays, 2 once it ended */
static uint64_t replay_start; /* 0: (re)start at the next sample */
static void read_inject(void) {
    static const char *path; static int checked; static uint64_t last_check; static struct timespec mtime;
    if (!checked) {
        path=getenv("THEORDER_PAD_FILE");
        if (!path || !*path) path=getenv("THEORDER_PAD_FILE");
        checked=1;
    }
    if (!path || !*path) return;
    uint64_t now=now_us();
    if (now-last_check<20000) return;
    last_check=now;
    struct stat st;
    if (stat(path,&st)!=0) return;
#ifdef _WIN32
    /* Whole-second mtimes: the size tells two edits within a second apart. */
    if (st.st_mtime==mtime.tv_sec && st.st_size==mtime.tv_nsec) return;
    mtime=(struct timespec){st.st_mtime,(long)st.st_size};
#else
    if (st.st_mtim.tv_sec==mtime.tv_sec && st.st_mtim.tv_nsec==mtime.tv_nsec) return;
    mtime=st.st_mtim;
#endif
    FILE *f=fopen(path,"r");
    if (!f) return;
    static const char *sticks[]={"lx=","ly=","rx=","ry="};
    injected.buttons=0;
    for (int i=0;i<4;++i) injected.stick[i]=-1;
    char token[64];
    while (fscanf(f,"%63s",token)==1) {
        if (!strcmp(token,"replay") && replay_armed!=1) { replay_armed=1; replay_start=0; } /* THEORDER_PAD_REPLAY */
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!strcmp(token,ps_names[i].name)) injected.buttons|=ps_names[i].ps;
        for (int i=0;i<4;++i) if (!strncmp(token,sticks[i],3)) { int v=atoi(token+3); injected.stick[i]=v<0 ? 0 : v>255 ? 255 : v; }
    }
    fclose(f);
    printf("Runtime: pad file: buttons 0x%x sticks %d %d %d %d\n",injected.buttons,
           injected.stick[0],injected.stick[1],injected.stick[2],injected.stick[3]);
}
/* THEORDER_PAD_RECORD=<file>: F9 starts and stops recording the pad state (gamepad or keyboard) with
 * the time since F9; THEORDER_PAD_REPLAY=<file> plays such a recording back, started by the token
 * "replay" in THEORDER_PAD_FILE (scripted tests repeat a route the player ran once). Lines: ms buttons
 * lx ly rx ry l2 r2, written when the state changes. */
typedef struct { uint32_t ms, buttons; uint8_t axes[4], l2, r2; } PadSample;
static FILE *record_file;
static uint64_t record_start;
static PadSample record_last;
static void record_sample(const PadData *d) {
    static const char *path; static int checked, f9_was_down;
    if (!checked) { path=getenv("THEORDER_PAD_RECORD"); checked=1; }
    if (!path || !*path || !sdl_ready) return;
    const bool *k=SDL_GetKeyboardState(NULL);
    const int f9=k && k[SDL_SCANCODE_F9];
    if (f9 && !f9_was_down) {
        if (record_file) {
            fclose(record_file); record_file=NULL;
            printf("Runtime: pad recording stopped (%s)\n",path);
        } else if ((record_file=fopen(path,"w"))) {
            record_start=now_us();
            memset(&record_last,0xff,sizeof(record_last));
            printf("Runtime: pad recording started (%s, F9 stops)\n",path);
        }
    }
    f9_was_down=f9;
    if (!record_file) return;
    PadSample s={(uint32_t)((now_us()-record_start)/1000),d->buttons,
                 {d->left_x,d->left_y,d->right_x,d->right_y},d->l2,d->r2};
    if (s.buttons==record_last.buttons && !memcmp(s.axes,record_last.axes,4) &&
        s.l2==record_last.l2 && s.r2==record_last.r2) return;
    record_last=s;
    fprintf(record_file,"%u %u %u %u %u %u %u %u\n",s.ms,s.buttons,s.axes[0],s.axes[1],s.axes[2],
            s.axes[3],s.l2,s.r2);
    fflush(record_file);
}
static PadSample *replay; static size_t replay_count, replay_next;
static void replay_sample(PadData *d) {
    if (!replay_armed) return;
    if (!replay_start) {
        static int loaded;
        if (!loaded) {
            loaded=1;
            const char *path=getenv("THEORDER_PAD_REPLAY");
            FILE *f=path ? fopen(path,"r") : NULL;
            PadSample s; unsigned v[8]; size_t cap=0;
            while (f && fscanf(f,"%u %u %u %u %u %u %u %u",&v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7])==8) {
                s=(PadSample){v[0],v[1],{(uint8_t)v[2],(uint8_t)v[3],(uint8_t)v[4],(uint8_t)v[5]},(uint8_t)v[6],(uint8_t)v[7]};
                if (replay_count==cap && !(replay=realloc(replay,(cap=cap ? cap*2 : 1024)*sizeof(*replay)))) break;
                replay[replay_count++]=s;
            }
            if (f) fclose(f);
            printf("Runtime: pad replay of %zu samples from %s\n",replay_count,path ? path : "(unset)");
        }
        replay_start=now_us();
        replay_next=0;
    }
    const uint32_t ms=(uint32_t)((now_us()-replay_start)/1000);
    while (replay_next<replay_count && replay[replay_next].ms<=ms) ++replay_next;
    if (!replay_next) return;
    if (replay_next==replay_count && ms>replay[replay_count-1].ms+500) {
        if (replay_armed==1) { puts("Runtime: pad replay finished"); replay_armed=2; }
        return;
    }
    const PadSample *s=&replay[replay_next-1];
    d->buttons=s->buttons;
    d->left_x=s->axes[0]; d->left_y=s->axes[1]; d->right_x=s->axes[2]; d->right_y=s->axes[3];
    d->l2=s->l2; d->r2=s->r2;
}
/* After the menu or the text dialog closes, buttons still held (the Cross that accepted a
 * name) stay hidden until released: the game would take them as a new press. */
static int hold_after_capture;
static void sample(PadData *d) {
    sample_host(d);
    if (theordergpu_overlay_captures_input()) { hold_after_capture=1; click.side=-1; return; }
    record_sample(d); /* the click sources as they are: a replay plays them again */
    read_inject();
    replay_sample(d);
    d->buttons|=injected.buttons;
    if (injected.buttons & BTN_L2) d->l2=255;
    if (injected.buttons & BTN_R2) d->r2=255;
    uint8_t *axes[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
    for (int i=0;i<4;++i) if (injected.stick[i]>=0) *axes[i]=(uint8_t)injected.stick[i];
    play_click(d);
    if (hold_after_capture) {
        if (d->buttons) d->buttons=0;
        else hold_after_capture=0;
    }
}

static ABI int32_t pad_init(void) { pthread_mutex_lock(&lock); initialized=1; pthread_mutex_unlock(&lock); return 0; }
static ABI int32_t pad_open(int32_t user, int32_t type, int32_t index, const void *param) {
    (void)param; (void)type; (void)index;
    if (!initialized) {
        pthread_mutex_lock(&lock);
        initialized = 1;
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_lock(&lock);
    opened = 1;
    pthread_mutex_unlock(&lock);
    printf("Runtime: pad opened (handle=%d) for user %d (type=%d, index=%d)\n", PAD_HANDLE, user, type, index);
    return PAD_HANDLE;
}
static ABI int32_t pad_close(int32_t handle) {
    (void)handle;
    return 0;
}
static ABI int32_t pad_read_state(int32_t handle, PadData *data) {
    if (handle <= 0) return ERR_INVALID_HANDLE;
    if (!data) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    sample(data);
    if (++reads <= 30 || (data->buttons != 0) || reads % 120 == 0) {
        printf("Runtime: pad read #%zu: buttons=0x%x lx=%u ly=%u rx=%u ry=%u\n",
               reads, data->buttons, data->left_x, data->left_y, data->right_x, data->right_y);
        fflush(stdout);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
/* Buffered read: the port samples once per call, so one entry is returned. */
static ABI int32_t pad_read(int32_t handle, PadData *data, int32_t count) {
    if (handle <= 0) return ERR_INVALID_HANDLE;
    if (!data || count<1 || count>64) return ERR_INVALID_ARG;
    pad_read_state(handle,data);
    return 1;
}
static ABI int32_t pad_info(int32_t handle, ControllerInfo *info) {
    if (handle <= 0) return ERR_INVALID_HANDLE;
    if (!info) return ERR_INVALID_ARG;
    memset(info,0,sizeof(*info));
    info->pixel_density=44.86f; info->resolution_x=1920; info->resolution_y=943;
    info->dead_zone_left=info->dead_zone_right=2;
    info->connection_type=0; info->connected=1; info->device_class=0;
    pthread_mutex_lock(&lock);
    current_gamepad();
    info->connected_count=connected_count ? connected_count : 1;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_vibration(int32_t handle, const uint8_t *param) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    if (!param) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    SDL_Gamepad *g=current_gamepad();
    if (g) SDL_RumbleGamepad(g,(uint16_t)(param[0]*257),(uint16_t)(param[1]*257),1000);
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_ok_handle(int32_t handle) { return handle==PAD_HANDLE && opened ? 0 : ERR_INVALID_HANDLE; }
/* Motion sensor controls (issue #5): the game enables the sensor before reading motion and re-zeroes
 * the integrated orientation; deadband and tilt correction toggle the two corrections above. */
static ABI int32_t pad_reset_orientation(int32_t handle) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock);
    orient_x=orient_y=orient_z=0.0f; orient_w=1.0f; motion_last_us=0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_set_motion_state(int32_t handle, uint8_t flag) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock);
    if (motion_enabled!=!!flag) printf("Runtime: pad motion %s (scePadSetMotionSensorState %u)\n",flag ? "on" : "off",flag);
    motion_enabled=!!flag; motion_last_us=0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_set_gyro_deadband(int32_t handle, uint8_t flag) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock); gyro_deadband=!!flag; pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_set_tilt_correction(int32_t handle, uint8_t flag) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock); tilt_correction=!!flag; pthread_mutex_unlock(&lock);
    return 0;
}

static ABI int32_t pad_light_bar(int32_t handle, const uint8_t *rgb) {
    if (handle!=PAD_HANDLE || !opened) return ERR_INVALID_HANDLE;
    (void)rgb; return 0;
}
static const RuntimeExport exports[]={
    {"scePadSetLightBar",pad_light_bar}, {"scePadResetLightBar",pad_ok_handle},
    {"scePadInit",pad_init}, {"scePadOpen",pad_open}, {"scePadClose",pad_close},
    {"scePadReadState",pad_read_state}, {"scePadRead",pad_read},
    {"scePadGetControllerInformation",pad_info}, {"scePadSetVibration",pad_vibration},
    {"scePadResetOrientation",pad_reset_orientation},
    {"scePadSetAngularVelocityDeadbandState",pad_set_gyro_deadband}, {"scePadSetTiltCorrectionState",pad_set_tilt_correction},
    {"scePadSetMotionSensorState",pad_set_motion_state},
};
uintptr_t runtime_pad_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_pad_report(void) {
    printf("Runtime: pad reads=%zu, gamepad=%s\n",reads,gamepad ? SDL_GetGamepadName(gamepad) : "none");
    printf("Runtime: pad motion: %s, reads=%lu, peak acc=%.2f g, peak gyro=%.1f rad/s\n",
           motion_enabled ? "on" : "off",motion_reads,motion_peak_accel,motion_peak_gyro);
}

/* probe --gamepad: runs before any game state exists, so it uses its own SDL gamepad and leaves
 * the lock and statics above alone. run.py parses this line; keep the format. */
static const char *label_name(SDL_GamepadButtonLabel label) {
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "a";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "b";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "x";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "triangle";
    default: return "unknown";
    }
}
int runtime_pad_describe(void) {
    SDL_Gamepad *g=NULL;
    const bool ready=SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    /* No event loop yet, so pads show up only after a pump: poll for about 300 ms. */
    for (int waited=0; ready && !g && waited<30; ++waited) {
        SDL_PumpEvents();
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        if (ids && count>0) g=SDL_OpenGamepad(ids[0]);
        SDL_free(ids);
        if (!g) SDL_Delay(10);
    }
    if (!g) puts("Gamepad: none");
    else {
        const char *type=SDL_GetGamepadStringForType(SDL_GetGamepadType(g));
        const char *name=SDL_GetGamepadName(g);
        printf("Gamepad: type=%s south=%s east=%s west=%s north=%s name=%s\n",
               type ? type : "unknown",
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_SOUTH)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_EAST)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_WEST)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_NORTH)),
               name ? name : "unknown");
        SDL_CloseGamepad(g);
    }
    if (ready) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    return g!=NULL;
}
