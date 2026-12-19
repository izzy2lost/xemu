/*
 * hakuX native core, app front end — SDL_main for NativeCoreActivity.
 *
 *   argv[1]  the disc image: a path, or "fd:<n>" for a descriptor the activity opened
 *   argv[2]  the hard disk folder (Partition0-5 and the raw sector files)
 *   argv[3+] options: "uncap" presents every frame at once, without waiting
 *            for vblank (the HLE GPU's HAKUX_HLE_UNCAP); "scale=N" the render
 *            scale; "aspect=auto|4:3|16:9|stretch" the picture's shape;
 *            "fxaa=0|1" FXAA over each frame and "upscale=bilinear|sgsr" how a
 *            frame smaller than its place on screen is scaled up;
 *            "video=<flags>" the console's video settings (XC_VIDEO_FLAGS,
 *            hex) and "avpack=hdtv|standard|svideo|scart|vga" its AV cable;
 *            "lang=N" its language (XC_LANGUAGE: 1 English ... 9 Portuguese);
 *            "asyncpipe=0|1" asynchronous shader compilation and "prebuild=0|1"
 *            the cached shaders built before the game (both on when absent);
 *            "pads=<mask>" the players with a controller plugged in (hex,
 *            bit n player n + 1; default player 1) and "padinput=sdl" the
 *            legacy input (the first SDL gamepad as player 1); "mods=<file>"
 *            the run's mods and cheats (native/core/mods.h); "xcheat=<file>|<states>"
 *            a built-in trainer and its options (native/core/xcheat.h), up to 8
 *
 * The core boots and runs on its own thread (FEX keeps per-thread state, so
 * boot and run share it). This thread owns the window: it hands the
 * controllers' states (the activity's, by player; the on-screen controls
 * added to player 1) to the core, and presents the HLE GPU's frames once
 * per display refresh.
 */
#include "native/app/app.h"
#include "native/core/cheats.h"
#include "native/core/core.h"
#include "native/core/irq.h"
#include "native/core/mods.h"
#include "native/core/xcheat.h"
#include "native/core/xdvdfs.h"
#include "x1box_disc.h"
#include "native/dev/dev.h"
#include "native/dev/usb.h"
#include "native/kernel/kernel.h"
#include "native/state/save.h"

#ifdef NC_ADRENOTOOLS
#include <adrenotools/driver.h>
#include <dlfcn.h>
#endif
#include "native/hle/hle_native.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/syscall.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

static NcCore g_core;
static int g_disc_fd = -1;
static SDL_AtomicInt g_core_state; /* 0 booting, 1 running, -1 failed */

/* The on-screen controller's state (NativeCoreActivity.nativeSetOverlayPad). */
static pthread_mutex_t g_overlay_lock = PTHREAD_MUTEX_INITIALIZER;
static NcPadState g_overlay;

/* The physical controllers' states, by player (NativeCoreActivity's
 * controller router: each device's events through its mapping); the
 * overlay adds to player 1's. "padinput=sdl" (the app's legacy input) reads
 * the first SDL gamepad into player 1 instead, as before the router. */
static NcPadState g_phys[4];
static bool g_sdl_pads;

/* The overlay o over the controller state s: buttons and analog buttons
 * either, each stick the one pushed furthest. */
/* 16 bytes from exactly 32 hex digits */
static bool hex16(const char *p, size_t len, uint8_t out[16])
{
    if (len != 32) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        const char c = p[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) {
            return false;
        }
        out[i / 2] = (uint8_t)(i & 1 ? out[i / 2] | v : v << 4);
    }
    return true;
}

static void merge_pad(NcPadState *s, const NcPadState *o)
{
    s->buttons |= o->buttons;
    for (unsigned i = 0; i < 8; i++) {
        if (o->analog[i] > s->analog[i]) {
            s->analog[i] = o->analog[i];
        }
    }
    if (abs(o->lx) + abs(o->ly) > abs(s->lx) + abs(s->ly)) {
        s->lx = o->lx;
        s->ly = o->ly;
    }
    if (abs(o->rx) + abs(o->ry) > abs(s->rx) + abs(s->ry)) {
        s->rx = o->rx;
        s->ry = o->ry;
    }
}

/* Router input goes to the pad as it comes, not at the SDL loop's next pass
 * (a refresh later). Under g_overlay_lock: two setters publish in the order
 * they stored. */
static void publish_pad(unsigned player)
{
    NcPadState s = g_phys[player];
    if (player == 0) {
        merge_pad(&s, &g_overlay);
    }
    nc_pad_set(player, &s);
}

EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetOverlayPad(
    JNIEnv *env, jclass cls, jint buttons, jint analog_mask, jfloat lx, jfloat ly, jfloat rx, jfloat ry,
    jfloat lt, jfloat rt)
{
    NcPadState s = {0};
    s.buttons = (uint16_t)buttons;
    for (unsigned i = 0; i < 6; i++) {
        s.analog[i] = analog_mask & (1 << i) ? 0xFF : 0;
    }
    s.analog[6] = (uint8_t)(lt * 255.0f);
    s.analog[7] = (uint8_t)(rt * 255.0f);
    s.lx = (int16_t)(lx * 32767.0f);
    s.ly = (int16_t)(-ly * 32767.0f); /* screen down is stick down */
    s.rx = (int16_t)(rx * 32767.0f);
    s.ry = (int16_t)(-ry * 32767.0f);
    pthread_mutex_lock(&g_overlay_lock);
    g_overlay = s;
    if (!g_sdl_pads) {
        publish_pad(0);
    }
    pthread_mutex_unlock(&g_overlay_lock);
}

/* A touch on no on-screen control, as a Chihiro's light gun: aimed where it
 * is, the trigger held while it's down; off the picture is off the screen
 * (the gun games' reload). x and y are the window's, 0..1. */
EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetGun(
    JNIEnv *env, jclass cls, jfloat x, jfloat y, jboolean down)
{
    if (!nc_chihiro_enabled()) {
        return;
    }
    float fx = x, fy = y;
    const bool on = nc_present_to_frame(&fx, &fy);
    nc_chihiro_gun(fx, fy, on, down);
}

EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetPad(
    JNIEnv *env, jclass cls, jint player, jint buttons, jlong analog, jint lx, jint ly, jint rx, jint ry)
{
    if (player < 0 || player >= 4) {
        return;
    }
    NcPadState s = {0};
    s.buttons = (uint16_t)buttons;
    for (unsigned i = 0; i < 8; i++) {
        s.analog[i] = (uint8_t)((uint64_t)analog >> (8 * i));
    }
    s.lx = (int16_t)lx;
    s.ly = (int16_t)ly;
    s.rx = (int16_t)rx;
    s.ry = (int16_t)ry;
    pthread_mutex_lock(&g_overlay_lock);
    g_phys[player] = s;
    if (!g_sdl_pads) {
        publish_pad((unsigned)player);
    }
    pthread_mutex_unlock(&g_overlay_lock);
}

/* native/dev/apu/out.c: the output stream paused with the emulation */
void nc_audio_set_paused(bool on);

/* NativeCoreActivity: the emulation pauses while the activity is paused (the
 * device suspends, another app in front) or its menu is open, and resumes
 * where it stopped, its sound output with it. */
EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetPaused(JNIEnv *env,
                                                                                         jclass cls, jboolean on)
{
    nc_kernel_set_paused(&g_core.kernel, on != JNI_FALSE);
    nc_audio_set_paused(on != JNI_FALSE);
}

/* Which players have a controller plugged in now (bit n: player n + 1): the
 * app's controllers coming and going (ohci.c nc_dev_ohci_set_pads). */
EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetPads(JNIEnv *env, jclass cls,
                                                                                       jint mask)
{
    nc_dev_ohci_set_pads((unsigned)mask & 0xF);
}

/* Fast-forward: the game's time at speed times real time, 1 normal (nc_speed_request). */
EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetSpeed(JNIEnv *env,
                                                                                        jclass cls, jint speed)
{
    nc_speed_request(speed < 1 ? 1u : (unsigned)speed);
}

/* Savestates (native/state): the running game saved to path, on the
 * caller's thread (not the UI's: a frame and the write). Null: saved; else
 * why not. */
EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSaveState(JNIEnv *env,
                                                                                         jclass cls, jstring jpath)
{
    if (SDL_GetAtomicInt(&g_core_state) != 1) {
        return (*env)->NewStringUTF(env, "the game isn't running");
    }
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    const char *err = nc_state_save(path);
    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return err ? (*env)->NewStringUTF(env, err) : NULL;
}

/* debug: a new value of debug.hakux.state ("save:<slot>", "load:<slot>")
 * for the activity to act on as its menu would (scripted savestate runs);
 * the value found at the first call, "none" and "" do nothing. Null: none. */
EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeTakeStateRequest(JNIEnv *env,
                                                                                                jclass cls)
{
    static char last[PROP_VALUE_MAX];
    static bool primed;
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.hakux.state", v);
    if (!primed || !strcmp(v, last)) {
        primed = true;
        snprintf(last, sizeof(last), "%s", v);
        return NULL;
    }
    snprintf(last, sizeof(last), "%s", v);
    if (!v[0] || !strcmp(v, "none")) {
        return NULL;
    }
    nc_log("hakuX-app", "debug.hakux.state: %s", v);
    return (*env)->NewStringUTF(env, v);
}

/* hw/xbox/hle/pb/pbmode.h: the title runs in push-buffer mode */
bool hle_pb_active(void);

/* Savestates work for the running game: push-buffer mode only. */
EXPORT JNIEXPORT jboolean JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeStatesAvailable(JNIEnv *env,
                                                                                                jclass cls)
{
    return SDL_GetAtomicInt(&g_core_state) == 1 && hle_pb_active();
}

/* Whether this core can load the state at path into the running game:
 * null, or why not (another game, another disc, a section this core can't
 * read: the state's own core named). */
EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeStateCheck(JNIEnv *env,
                                                                                          jclass cls, jstring jpath)
{
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    const char *err = nc_state_compat(path);
    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return err ? (*env)->NewStringUTF(env, err) : NULL;
}

/* A cheat of the run's manifest (its index there) turned on or off: from the
 * next vblank (native/core/cheats.h). */
EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeSetCheat(JNIEnv *env, jclass cls,
                                                                                        jint index, jboolean on)
{
    nc_cheat_set(index, on);
}

/* A cheat added while the game runs (the in-game menu's), or only checked
 * (dry): its index (0 when dry) and null, or -1 and why. Returned as
 * "index" or "!why". */
EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeAddCheat(
    JNIEnv *env, jclass cls, jstring jname, jstring jcode, jboolean on, jboolean once, jboolean dry)
{
    const char *name = (*env)->GetStringUTFChars(env, jname, NULL);
    const char *code = (*env)->GetStringUTFChars(env, jcode, NULL);
    char err[128] = "", out[160];
    const int i = nc_cheat_compile(name, on != JNI_FALSE, once != JNI_FALSE, code, dry != JNI_FALSE, err,
                                   sizeof(err));
    (*env)->ReleaseStringUTFChars(env, jname, name);
    (*env)->ReleaseStringUTFChars(env, jcode, code);
    if (i < 0) {
        snprintf(out, sizeof(out), "!%s", err);
    } else {
        snprintf(out, sizeof(out), "%d", i);
    }
    return (*env)->NewStringUTF(env, out);
}

/* The Magic Patches (.JMP) the run's manifest named, whether each fits the
 * disc (native/core/mods.h): "id TAB 1|0 TAB why" lines, empty before boot. */
EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeJmpStatus(JNIEnv *env,
                                                                                            jclass cls)
{
    char *t = strdup(nc_mods_jmp_status());
    if (!t) {
        return (*env)->NewStringUTF(env, "");
    }
    for (char *c = t; *c; c++) {
        if ((unsigned char)*c >= 0x80) {
            *c = '?';                   /* (NewStringUTF takes modified UTF-8) */
        }
    }
    jstring s = (*env)->NewStringUTF(env, t);
    free(t);
    return s;
}

/* The rumble the title last sent to that player: left << 16 | right. */
EXPORT JNIEXPORT jint JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetRumble(JNIEnv *env,
                                                                                         jclass cls, jint player)
{
    uint16_t l = 0, r = 0;
    if (player >= 0 && player < 4) {
        nc_pad_rumble((unsigned)player, &l, &r);
    }
    return (jint)((uint32_t)l << 16 | r);
}

/* SIGSEGV/SIGBUS: the core's own faults first (MMIO, dirty tracking, the
 * call-ret stack, a title's pager), anything else to whoever handled them
 * before (ART's handlers, then the crash reporter).
 *
 * The handler goes to the kernel directly (rt_sigaction), in front of ART's
 * signal chain, which would take every guest device-register access first
 * and add two sigprocmask calls to each (a tenth of the guest thread with
 * DirectSound at work). Faults that aren't the core's go to the handler the
 * kernel had, ART's chain, as the kernel would have called it. */
struct k_sigaction {
    void (*handler)(int, siginfo_t *, void *);
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
};
static struct k_sigaction g_old_segv, g_old_bus;

static void on_fault(int sig, siginfo_t *info, void *ctx)
{
    if (nc_core_fault(&g_core, sig, info, ctx)) {
        return;
    }
    struct k_sigaction *old = sig == SIGBUS ? &g_old_bus : &g_old_segv;
    void (*h)(int, siginfo_t *, void *) = old->handler;
    if (h == (void *)SIG_DFL || h == (void *)SIG_IGN) {
        struct k_sigaction dfl = {0};
        syscall(__NR_rt_sigaction, sig, &dfl, NULL, sizeof(uint64_t)); /* the fault repeats: default action */
        return;
    }
    if (old->flags & SA_SIGINFO) {
        h(sig, info, ctx);
    } else {
        ((void (*)(int))(void *)h)(sig);
    }
}

static void install_fault_handler(void)
{
    struct k_sigaction sa = {0};
    sa.handler = on_fault;
    sa.flags = SA_SIGINFO | SA_ONSTACK;
    syscall(__NR_rt_sigaction, SIGSEGV, &sa, &g_old_segv, sizeof(uint64_t));
    syscall(__NR_rt_sigaction, SIGBUS, &sa, &g_old_bus, sizeof(uint64_t));
}

/* A title frame has been on screen: the relaunch's held frame can go (NativeCoreActivity). */
EXPORT JNIEXPORT jboolean JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetFrameShown(JNIEnv *env,
                                                                                                jclass cls)
{
    return nc_present_shown() ? JNI_TRUE : JNI_FALSE;
}

/* The FPS overlay (NativeCoreActivity): the title's frame rate and pacing,
 * and 1 when it renders by push-buffer decoding (else 0: D3D's hooks). */
EXPORT JNIEXPORT jfloatArray JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetFrameStats(JNIEnv *env,
                                                                                                    jclass cls)
{
    float v[4];
    nc_present_stats(&v[0], &v[1], &v[2]);
    v[3] = nc_hle_pb_active() ? 1.0f : 0.0f;
    jfloatArray a = (*env)->NewFloatArray(env, 4);
    if (a) {
        (*env)->SetFloatArrayRegion(env, a, 0, 4, v);
    }
    return a;
}

/* NativeCoreActivity: why the game can't run here (the GPU driver lacks
 * what the HLE GPU needs), or null. */
const char *nc_hle_fatal(void);

EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetFatal(JNIEnv *env,
                                                                                         jclass cls)
{
    const char *why = nc_hle_fatal();
    return why ? (*env)->NewStringUTF(env, why) : NULL;
}

/* Whose fault that is: 1 the GPU driver's, 2 the game's (the HLE GPU does
 * not support it), 3 a savestate's, 4 the GPU driver lost the device while
 * the game ran, 0 none (native/hle/hle_native.h NC_FATAL_*). */
int nc_hle_fatal_kind(void);

EXPORT JNIEXPORT jint JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetFatalKind(JNIEnv *env,
                                                                                          jclass cls)
{
    return nc_hle_fatal_kind();
}

/* The HLE GPU's stutter and hang monitor for the overlay, under the FPS line
 * (as the xemu-based app shows it): counts, the ongoing or last hang, the
 * last stutter; "" with nothing to show. */
bool hle_hitch_overlay(char *buf, size_t n);

EXPORT JNIEXPORT jstring JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetHleHitches(JNIEnv *env,
                                                                                              jclass cls)
{
    char buf[512] = "";
    if (!hle_hitch_overlay(buf, sizeof(buf))) {
        buf[0] = 0;
    }
    return (*env)->NewStringUTF(env, buf);
}

static int g_kgsl_prio;                 /* the custom driver's kgsl draw context priority; 0: none set */

#ifdef NC_ADRENOTOOLS
/* The driver package's meta.json names its vendor: Turnip's is "Mesa". */
static bool driver_is_mesa(const char *dir)
{
    char path[1200];
    snprintf(path, sizeof(path), "%s%smeta.json", dir, dir[0] && dir[strlen(dir) - 1] == '/' ? "" : "/");
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char json[4096];
    size_t n = fread(json, 1, sizeof(json) - 1, f);
    fclose(f);
    json[n] = 0;
    const char *v = strstr(json, "\"vendor\"");
    v = v ? strchr(v + 8, ':') : NULL;
    v = v ? strchr(v, '"') : NULL;
    return v && !strncasecmp(v + 1, "mesa\"", 5);
}

/* Turnip leaves its kgsl draw contexts at the kernel's default priority (8:
 * the third of four ringbuffers, priority / 4), below SurfaceFlinger's GPU
 * composition: while the screen is composited on the GPU its work preempts
 * ours some 100 times a second, and a Turnip sysmem pass on Adreno 6xx
 * preempted with its draws in flight hangs the GPU (hakuX: PGR2's race on an
 * Adreno 650, 4-9 hangs in 6 minutes, VK_ERROR_DEVICE_LOST; none at 7, the
 * compositor's ringbuffer, where the dispatcher still runs its work first).
 * debug.hakux.kgslprio: another priority (1..15), 0 for the driver's own. */
static int kgsl_priority(const char *dir)
{
    if (!driver_is_mesa(dir)) {
        return -1;
    }
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.hakux.kgslprio", v);
    int prio = v[0] ? atoi(v) : 7;
    return prio >= 1 && prio <= 15 ? prio : -1;
}
#endif

/* The window's overlays and the game's GPU work (HakuxCoreActivity's
 * OverlayPacer): how long the GPU has been on the game's work without
 * running out of it, in ms (0: it's out now), and a moment of idle GPU for a
 * frame of the window waiting on the GPU queue below the game's. Only where
 * the game's queue is above the window's (Turnip's raised kgsl priority);
 * elsewhere the window's frames take turns with the game's, never busy,
 * never a gap. */
int64_t hle_tl_busy_ns(void);
void hle_tl_gap(void);

static bool above_window(void)
{
    return g_kgsl_prio > 0 && g_kgsl_prio < 8;
}

EXPORT JNIEXPORT jint JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGpuBusyMs(JNIEnv *env, jclass cls)
{
    if (!above_window()) {
        return 0;
    }
    const int64_t ms = hle_tl_busy_ns() / 1000000;
    return (jint)(ms > INT32_MAX ? INT32_MAX : ms);
}

EXPORT JNIEXPORT void JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGpuGap(JNIEnv *env, jclass cls)
{
    if (above_window()) {
        hle_tl_gap();
    }
}

/* The start screen's "Building shaders n / N" line: the pipeline prebuild's
 * progress, {built, to build} ({0, 0} when none runs). */
EXPORT JNIEXPORT jintArray JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetShaderBuild(JNIEnv *env,
                                                                                                jclass cls)
{
    uint32_t done, total;
    nc_hle_pipeline_progress(&done, &total);
    jint v[2] = { (jint)done, (jint)total };
    jintArray a = (*env)->NewIntArray(env, 2);
    if (a) {
        (*env)->SetIntArrayRegion(env, a, 0, 2, v);
    }
    return a;
}

/* NativeCoreActivity: the core stopped for a quick reboot into another XBE
 * (XLaunchNewImage); the activity starts it again with "relaunch". */
EXPORT JNIEXPORT jboolean JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetRelaunch(JNIEnv *env,
                                                                                            jclass cls)
{
    return SDL_GetAtomicInt(&g_core_state) == -1 && g_core.kernel.relaunch;
}

/* NativeCoreActivity: the core stopped as the title left (to the dashboard, a
 * reboot, a shutdown); the activity closes the game. */
EXPORT JNIEXPORT jboolean JNICALL Java_com_izzy2lost_x1box_hakux_HakuxCoreActivity_nativeGetQuit(JNIEnv *env,
                                                                                        jclass cls)
{
    return SDL_GetAtomicInt(&g_core_state) == -1 && g_core.kernel.quit;
}

static void *core_thread(void *arg)
{
    if (!nc_core_boot(&g_core, g_disc_fd)) {
        nc_log("hakuX-app", "core: boot failed");
        if (!nc_hle_fatal()) {
            nc_hle_set_fatal(NC_FATAL_BOOT, "The game stopped while starting.");
        }
        SDL_SetAtomicInt(&g_core_state, -1);
        return NULL;
    }
    SDL_SetAtomicInt(&g_core_state, 1);
    nc_core_run(&g_core);
    nc_log("hakuX-app", "core: stopped");
    SDL_SetAtomicInt(&g_core_state, -1);
    return NULL;
}

static int16_t clamp16(int v)
{
    return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
}

/* The Duke from a modern gamepad: face buttons and black/white (the shoulder
 * buttons) are analog on the Xbox, fully pressed here; stick Y points up. */
static void read_gamepad(SDL_Gamepad *p, NcPadState *s)
{
    static const SDL_GamepadButton k_analog[6] = {
        SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
        SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    };
    static const struct {
        SDL_GamepadButton b;
        uint16_t bit;
    } k_digital[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, NC_PAD_DPAD_UP},     {SDL_GAMEPAD_BUTTON_DPAD_DOWN, NC_PAD_DPAD_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, NC_PAD_DPAD_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, NC_PAD_DPAD_RIGHT},
        {SDL_GAMEPAD_BUTTON_START, NC_PAD_START},         {SDL_GAMEPAD_BUTTON_BACK, NC_PAD_BACK},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, NC_PAD_LTHUMB},   {SDL_GAMEPAD_BUTTON_RIGHT_STICK, NC_PAD_RTHUMB},
    };
    for (unsigned i = 0; i < 6; i++) {
        if (SDL_GetGamepadButton(p, k_analog[i])) {
            s->analog[i] = 0xFF;
        }
    }
    for (unsigned i = 0; i < sizeof(k_digital) / sizeof(k_digital[0]); i++) {
        if (SDL_GetGamepadButton(p, k_digital[i].b)) {
            s->buttons |= k_digital[i].bit;
        }
    }
    const int lt = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7;
    const int rt = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7;
    if (lt > s->analog[6]) {
        s->analog[6] = (uint8_t)lt;
    }
    if (rt > s->analog[7]) {
        s->analog[7] = (uint8_t)rt;
    }
    const int lx = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), ly = -SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
    const int rx = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTX), ry = -SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTY);
    /* The stick pushed furthest wins between the pad and the overlay. */
    if (abs(lx) + abs(ly) > abs(s->lx) + abs(s->ly)) {
        s->lx = clamp16(lx);
        s->ly = clamp16(ly);
    }
    if (abs(rx) + abs(ry) > abs(s->rx) + abs(s->ry)) {
        s->rx = clamp16(rx);
        s->ry = clamp16(ry);
    }
}

static void make_hdd(const char *root)
{
    char p[512];
    mkdir(root, 0775);
    for (int i = 0; i <= 5; i++) {
        snprintf(p, sizeof(p), "%s/Partition%d", root, i);
        mkdir(p, 0775);
    }
}

EXPORT int SDL_main(int argc, char *argv[])
{
    if (argc < 3) {
        nc_log("hakuX-app", "usage: <disc path | fd:N[+M...]> <hdd folder>");
        return 1;
    }
    const char *disc = argv[1];
    /* a split image's parts after the first: "fd:N+M+..." from the activity,
     * or name.2.iso ... beside a path */
    int later[NC_DISC_MAX_LATER];
    unsigned nlater = 0;
    if (!strncmp(disc, "fd:", 3)) {
        char *p;
        g_disc_fd = (int)strtol(disc + 3, &p, 10);
        while (*p == '+' && nlater < NC_DISC_MAX_LATER) {
            later[nlater++] = (int)strtol(p + 1, &p, 10);
        }
    } else {
        g_disc_fd = open(disc, O_RDONLY | O_CLOEXEC);
        char *paths[X1BOX_DISC_MAX_PARTS - 1];
        const unsigned n = g_disc_fd >= 0 ? x1box_disc_later_part_paths(disc, paths) : 0;
        for (unsigned i = 0; i < n; i++) {
            const int fd = nlater < NC_DISC_MAX_LATER ? open(paths[i], O_RDONLY | O_CLOEXEC) : -1;
            if (fd >= 0) {
                later[nlater++] = fd;
            }
            free(paths[i]);
        }
    }
    if (nlater) {
        nc_log("hakuX-app", "disc: split image, %u more part(s)", nlater);
        nc_disc_set_later_parts(later, nlater);
    }
    if (g_disc_fd < 0) {
        /* the boot says so (NC_FATAL_DISC), and the activity goes back */
        nc_log("hakuX-app", "can't open the disc %s", disc);
    }
    /* debug: debug.hakux.hdd=NAME runs on the hard disk <hdd>-NAME instead,
     * made empty the first time: a title's first boot (its cache partition
     * formatted and filled) without touching the usual disk. Unset or
     * "none": the usual one. */
    char hdd[512];
    snprintf(hdd, sizeof(hdd), "%s", argv[2]);
    {
        char name[PROP_VALUE_MAX] = "";
        if (__system_property_get("debug.hakux.hdd", name) > 0 && strcmp(name, "none") && !strchr(name, '/') &&
            name[0] != '.') {
            snprintf(hdd, sizeof(hdd), "%s-%s", argv[2], name);
            nc_log("hakuX-app", "debug.hakux.hdd: the hard disk is %s", hdd);
        }
    }
    make_hdd(hdd);
    nc_io_set_hdd_root(hdd);
    setenv("HAKUX_HLE_MODE", "replace", 0);
    /* The HLE GPU's shader and pipeline caches beside the hard disk, in the
     * app's own storage: the default (/data/local/tmp, xboxrun's) is the
     * shell's, where the app can't keep its SPIR-V cache, and every run
     * compiled every shader again (half-second hitches in new places). */
    {
        char base[512];
        snprintf(base, sizeof(base), "%s/../hle", argv[2]);
        setenv("HAKUX_NATIVE_BASE", base, 1);
    }
    {   /* debug: debug.hakux.env="NAME=value;NAME=value" sets the runner's
         * environment switches (NC_TRACE_*, HAKUX_HLE_*) for the next game;
         * debug.hakux.env2 more of them (a property holds 91 characters) */
        static const char *const k_props[] = {"debug.hakux.env", "debug.hakux.env2"};
        for (unsigned p = 0; p < 2; p++) {
            char env[PROP_VALUE_MAX] = "";
            if (__system_property_get(k_props[p], env) <= 0) {
                continue;
            }
            for (char *save = NULL, *t = strtok_r(env, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
                char *eq = strchr(t, '=');
                if (eq && eq != t) {
                    *eq = 0;
                    setenv(t, eq + 1, 1);
                    nc_log("hakuX-app", "%s: %s=%s", k_props[p], t, eq + 1);
                }
            }
        }
    }
    bool uncap = false;
    bool async_pipe = true, prebuild = true;    /* the app's defaults */
    int64_t video = -1;
    int av_pack = NC_AV_PACK_HDTV;
    for (int i = 3; i < argc; i++) {
        uncap |= !strcmp(argv[i], "uncap");
        if (!strcmp(argv[i], "relaunch")) {
            nc_core_set_relaunch(true);
        }
        if (!strncmp(argv[i], "boot=", 5)) {
            nc_core_set_boot_xbe(argv[i] + 5);         /* the dashboard, from the hard disk */
            nc_log("hakuX-app", "boot %s", argv[i] + 5);
        }
        if (!strncmp(argv[i], "loadstate=", 10)) {
            nc_core_set_loadstate(argv[i] + 10);       /* boot into a savestate (native/state) */
            nc_log("hakuX-app", "savestate %s", argv[i] + 10);
        }
        if (!strncmp(argv[i], "xcheat=", 7)) {
            /* a built-in trainer and its options' states: <file>|<1s and 0s> (core/xcheat.h) */
            char path[1024];
            snprintf(path, sizeof(path), "%s", argv[i] + 7);
            char *bar = strrchr(path, '|');
            if (bar) {
                *bar = 0;
            }
            nc_xcheat_set(path, bar ? bar + 1 : "");
            nc_log("hakuX-app", "trainer %s", argv[i] + 7);
        }
        if (!strncmp(argv[i], "mods=", 5)) {
            nc_mods_set_manifest(argv[i] + 5);         /* read as the disc opens */
        }
        if (!strncmp(argv[i], "version=", 8)) {
            nc_state_set_core_version(argv[i] + 8);
        }
        if (!strncmp(argv[i], "scale=", 6)) {
            nc_hle_set_render_scale(atoi(argv[i] + 6));
            nc_log("hakuX-app", "render scale %sx", argv[i] + 6);
        }
        if (!strncmp(argv[i], "asyncpipe=", 10)) {
            async_pipe = atoi(argv[i] + 10) != 0;
        }
        if (!strncmp(argv[i], "lan=", 4)) {
            nc_dev_nvnet_set_lan(argv[i] + 4);         /* System Link: the relay's loopback pair */
        }
        if (!strncmp(argv[i], "pads=", 5)) {
            setenv("NC_PAD_MASK", argv[i] + 5, 1);     /* read by the USB at boot (ohci.c) */
        }
        if (!strncmp(argv[i], "chihiro=", 8)) {
            /* a Chihiro game: the baseboard, its EEPROM dumps' folder (dev/chihiro.c) */
            setenv("NC_CHIHIRO", "1", 1);
            setenv("NC_CHIHIRO_ROMS", argv[i] + 8, 1);
        }
        if (!strncmp(argv[i], "chihirosave=", 12)) {
            setenv("NC_CHIHIRO_SAVE", argv[i] + 12, 1); /* the baseboard's backup file */
        }
        if (!strcmp(argv[i], "padinput=sdl")) {
            g_sdl_pads = true;
        }
        if (!strncmp(argv[i], "prebuild=", 9)) {
            prebuild = atoi(argv[i] + 9) != 0;
        }
        if (!strncmp(argv[i], "aspect=", 7)) {
            const char *a = argv[i] + 7;
            nc_present_set_aspect(!strcmp(a, "4:3")       ? NC_ASPECT_4_3
                                  : !strcmp(a, "16:9")    ? NC_ASPECT_16_9
                                  : !strcmp(a, "stretch") ? NC_ASPECT_STRETCH
                                                          : NC_ASPECT_AUTO);
            nc_log("hakuX-app", "aspect ratio %s", a);
        }
        if (!strncmp(argv[i], "fxaa=", 5)) {
            nc_present_set_fxaa(atoi(argv[i] + 5) != 0);
        }
        if (!strncmp(argv[i], "upscale=", 8)) {
            nc_present_set_upscale(!strcmp(argv[i] + 8, "sgsr") ? NC_UPSCALE_SGSR : NC_UPSCALE_BILINEAR);
        }
        if (!strncmp(argv[i], "video=", 6)) {
            video = (int64_t)strtoul(argv[i] + 6, NULL, 16);
        }
        if (!strncmp(argv[i], "avpack=", 7)) {
            const char *p = argv[i] + 7;
            av_pack = !strcmp(p, "standard") ? NC_AV_PACK_STANDARD
                      : !strcmp(p, "svideo") ? NC_AV_PACK_SVIDEO
                      : !strcmp(p, "scart")  ? NC_AV_PACK_SCART
                      : !strcmp(p, "vga")    ? NC_AV_PACK_VGA
                                             : NC_AV_PACK_HDTV;
        }
        /* keys=<certificate key>|<HD key>, 32 hex digits each or empty:
         * xemu's console's (HakuxConsoleKeys), so saves are signed alike */
        if (!strncmp(argv[i], "keys=", 5)) {
            uint8_t cert[16], hd[16];
            const char *p = argv[i] + 5;
            const char *bar = strchr(p, '|');
            bool have_cert = bar && hex16(p, (size_t)(bar - p), cert);
            bool have_hd = bar && hex16(bar + 1, strlen(bar + 1), hd);
            nc_kernel_set_console_keys(have_cert ? cert : NULL, have_hd ? hd : NULL);
            nc_log("hakuX-app", "console keys: certificate %s, HD %s", have_cert ? "xemu's" : "none",
                   have_hd ? "xemu's" : "this console's");
        }
        /* hrtf=0|1: the app's HRTF (3D audio) setting, for the APU's 3D voice filters
         * (read when it starts, dev/apu/apu.c config_init). */
        if (!strncmp(argv[i], "hrtf=", 5)) {
            setenv("NC_APU_HRTF", argv[i][5] == '1' ? "1" : "0", 1);
            nc_log("hakuX-app", "HRTF %s", argv[i][5] == '1' ? "on" : "off");
        }
        if (!strncmp(argv[i], "lang=", 5)) {
            nc_kernel_set_language(atoi(argv[i] + 5));
            nc_log("hakuX-app", "console language %s", argv[i] + 5);
        }
        /* The console's clock: clock=<ms> its distance from the phone's time
         * (none: the phone's), tz=<minutes east of UTC> the phone's zone. */
        if (!strncmp(argv[i], "clock=", 6)) {
            nc_kernel_set_clock(strtoll(argv[i] + 6, NULL, 10));
        }
        if (!strncmp(argv[i], "tz=", 3)) {
            nc_kernel_set_time_zone(atoi(argv[i] + 3));
        }
        /* vkdriver=<driver dir>|<library>|<hook library dir>: the custom
         * Vulkan driver chosen in the settings (Turnip), via adrenotools. */
        if (!strncmp(argv[i], "vkdriver=", 9)) {
#ifdef NC_ADRENOTOOLS
            /* Turnip's debug flags for A/B runs (debug.hakux.tu_debug, e.g.
             * "sysmem"): read when the driver creates its device. */
            char tu[PROP_VALUE_MAX] = "";
            __system_property_get("debug.hakux.tu_debug", tu);
            if (tu[0]) {
                setenv("TU_DEBUG", tu, 1);
                nc_log("hakuX-app", "TU_DEBUG=%s", tu);
            }
            char spec[1024];
            snprintf(spec, sizeof(spec), "%s", argv[i] + 9);
            char *lib = strchr(spec, '|');
            char *hooks = lib ? strchr(lib + 1, '|') : NULL;
            if (lib && hooks) {
                *lib++ = 0;
                *hooks++ = 0;
                const int prio = kgsl_priority(spec);
                adrenotools_set_kgsl_context_priority(prio);
                void *h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM |
                                                     (prio > 0 ? ADRENOTOOLS_DRIVER_KGSL_CONTEXT_PRIORITY : 0),
                                                     NULL, hooks, spec, lib, NULL, NULL);
                void *gipa = h ? dlsym(h, "vkGetInstanceProcAddr") : NULL;
                if (gipa) {
                    nc_hle_set_vk_loader(nc_vk_layers(gipa));
                }
                nc_log("hakuX-app", "Vulkan driver %s from %s: %s", lib, spec,
                       gipa ? "loaded" : "failed, the system driver it is");
                if (gipa && prio > 0) {
                    g_kgsl_prio = prio;
                    nc_log("hakuX-app", "its kgsl draw contexts at priority %d (ringbuffer %d of 0-3)", prio,
                           prio / 4);
                }
            }
#else
            nc_log("hakuX-app", "Vulkan driver requested, but this build has no adrenotools");
#endif
        }
    }
    /* The console's video settings: what the title may show (widescreen,
     * 480p/720p/1080i) and the cable it finds (HD modes need component).
     * A Chihiro's is VGA: Virtual Cop 3's mode is none of component's, and
     * its device creation failed. */
    if (nc_chihiro_enabled()) {
        av_pack = NC_AV_PACK_VGA;
    }
    nc_kernel_set_video(video, av_pack);
    if (video >= 0) {
        nc_log("hakuX-app", "video flags %08llx, AV pack %d", (unsigned long long)video, av_pack);
    }
    if (uncap) {
        setenv("HAKUX_HLE_UNCAP", "1", 1);
    } else {
        unsetenv("HAKUX_HLE_UNCAP");
    }
    nc_log("hakuX-app", "native core: disc %s, hdd %s%s", disc, argv[2], uncap ? ", frame rate uncapped" : "");
    nc_hle_set_pipeline_options(async_pipe, prebuild);
    nc_log("hakuX-app", "shaders: asynchronous compilation %s, cached ones built before the game %s",
           async_pipe ? "on" : "off", prebuild ? "on" : "off");

    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    /* the gamepads are the activity's (its controller router), unless the
     * legacy SDL input was asked for: SDL then doesn't open them either */
    if (!SDL_Init(SDL_INIT_VIDEO | (g_sdl_pads ? SDL_INIT_GAMEPAD : 0))) {
        nc_log("hakuX-app", "SDL_Init: %s", SDL_GetError());
        return 1;
    }
    /* no GL or Vulkan flag: the HLE GPU makes its own Vulkan surface of the
     * window's ANativeWindow (hw/xbox/hle/vk/swapchain.c) */
    SDL_Window *win = SDL_CreateWindow("hakuX", 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!win) {
        nc_log("hakuX-app", "window: %s", SDL_GetError());
        return 1;
    }
    if (!nc_present_init()) {
        return 1;
    }
    nc_vsync_start();

    install_fault_handler();
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t core;
    pthread_create(&core, &attr, core_thread, NULL);
    pthread_attr_destroy(&attr);

    SDL_Gamepad *pad = NULL;
    uint16_t rumble_l = 0, rumble_r = 0;
    bool quit = false;
    while (!quit) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_EVENT_QUIT:
                quit = true;
                break;
            case SDL_EVENT_KEY_DOWN:
                if (ev.key.key == SDLK_AC_BACK) {
                    quit = true;
                }
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                if (!pad) {
                    pad = SDL_OpenGamepad(ev.gdevice.which);
                    nc_log("hakuX-app", "gamepad: %s", pad ? SDL_GetGamepadName(pad) : SDL_GetError());
                }
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                if (pad && SDL_GetGamepadID(pad) == ev.gdevice.which) {
                    SDL_CloseGamepad(pad);
                    pad = NULL;
                }
                break;
            default:
                break;
            }
        }

        if (g_sdl_pads) {
            NcPadState s;
            pthread_mutex_lock(&g_overlay_lock);
            s = g_overlay;
            pthread_mutex_unlock(&g_overlay_lock);
            if (pad) {
                read_gamepad(pad, &s);
            }
            nc_pad_set(0, &s);
            uint16_t l = 0, r = 0;
            nc_pad_rumble(0, &l, &r);
            if (pad && (l != rumble_l || r != rumble_r)) {
                SDL_RumbleGamepad(pad, l, r, l || r ? 1000 : 0);
                rumble_l = l;
                rumble_r = r;
            }
        }
        /* else the activity's router sets each player's pad as its input
         * comes (publish_pad), and takes rumble back (nativeGetRumble) */

        /* the activity's surface: replaced when it is made again, NULL while
         * it's gone */
        struct ANativeWindow *nw =
            SDL_GetPointerProperty(SDL_GetWindowProperties(win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
        if (!nc_present_frame(nw)) {
            SDL_Delay(8);               /* nothing to wait for the panel on */
        }
        if (SDL_GetAtomicInt(&g_core_state) < 0) {
            SDL_Delay(16);
        }
    }
    nc_log("hakuX-app", "native core: leaving");
    _exit(0); /* the core thread has no stop yet; the activity's process ends with it */
}
