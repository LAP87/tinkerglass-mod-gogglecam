/*
 * record_hook.c — make the stock quick-bar Record button (and the hardware
 * record key) use DJI's own screen recorder while GoggleCam is installed.
 *
 * DJI's UI greys out "Record" in the quick bar and ignores it when no
 * aircraft is connected.  The recorder itself does not need an aircraft: it
 * encodes what the display controller scans out (including the Tinkerglass
 * UI/PiP).  This preload hooks the quick-bar item and GlassCoolie's record
 * key handler and calls DJI's RecordManager directly.
 *
 * The N3 display refreshes at 59.94 Hz while DJI's recorder_cfg.json is set to
 * 50 fps, which makes a recording run ~20 % slow.  Before starting we set the
 * recorder's frame rate (config `record_fps`: 59.94 fps default, 60 fps, or
 * DJI's own 50 fps) through the same media_recorder_param call DJI's own
 * RecordManager uses, and restore DJI's rate once it is idle again (as
 * mods/analog/record.c does on the Goggles 3).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tg.h"

TG_MOD("gogglecam");

static const tg_host *H;
static volatile int g_ready;
static struct {
    void *(*get)(void);
    int (*start)(void *);
    int (*stop)(void *);
    int (*state)(void *);
} R;

/* media_rec_param as libMediaRecorderClient copies it (600 bytes on N3). */
typedef struct {
    uint32_t mask, id;                  /* 0x00, 0x04 */
    uint8_t pad0[0x28];
    uint32_t fps_num, fps_den;          /* 0x30, 0x34 */
    uint8_t pad1[600 - 0x38];
} rec_param_t;
#define REC_PARAM_FPS (1u << 6)
enum { RM_HANDLE = 0x18, RM_ID = 0x2c }; /* RecordManager: media_recorder handle and record id */

#define DEFAULT_NUM 60000u
#define DEFAULT_DEN 1001u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int (*get)(void *, rec_param_t *);
    int (*set)(void *, rec_param_t *);
    uint32_t def_num, def_den;          /* DJI's own rate, read before we change it */
    int have_def;
    int changed;                        /* we changed it and must restore it when idle */
    int64_t set_ms;
} P;

enum { IDLE = 1, STARTING, RECORDING, STOPPING };

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int record_state(void)
{
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || !R.get || !R.state)
        return IDLE;
    return R.state(R.get());
}

static int record_runs(void)
{
    int s = record_state();
    return s == STARTING || s == RECORDING;
}

/* Under g_lock. */
static int rate_call(void *rm, int set, uint32_t *num, uint32_t *den)
{
    void *handle = rm ? *(void **)((uint8_t *)rm + RM_HANDLE) : NULL;
    if (!handle || !P.get || !P.set)
        return -1;
    rec_param_t p;
    memset(&p, 0, sizeof p);
    p.mask = REC_PARAM_FPS;
    p.id = *(uint32_t *)((uint8_t *)rm + RM_ID);
    if (set) { p.fps_num = *num; p.fps_den = *den; }
    const int r = set ? P.set(handle, &p) : P.get(handle, &p);
    if (!set && !r) { *num = p.fps_num; *den = p.fps_den; }
    return r;
}

/* Under g_lock: choose the frame rate from config (default 59.94 fps). 0/0 means leave DJI's own. */
static void configured_rate(uint32_t *num, uint32_t *den, const char **label, int *use_dji)
{
    char v[64] = "";
    *use_dji = 0;
    if (H)
        H->cfg_get(NULL, "record_fps", v, sizeof v);
    if (!strcmp(v, "60 fps")) {
        *num = 60000; *den = 1000; *label = "60 fps";
    } else if (!strcmp(v, "50 fps (DJI)")) {
        *num = 0; *den = 0; *label = "50 fps (DJI)";
        *use_dji = 1;
    } else {
        *num = DEFAULT_NUM; *den = DEFAULT_DEN; *label = "59.94 fps";
    }
}

/* Under g_lock: give DJI's own frame rate back. */
static void rate_restore(void *rm)
{
    if (!P.changed) return;
    if (!P.have_def) { P.changed = 0; return; }
    uint32_t n = P.def_num, d = P.def_den;
    const int r = rate_call(rm, 1, &n, &d);
    if (r == 0) {
        P.changed = 0;
        if (H) TG_LOG(H, TG_INFO, "record: frame rate restored to %u/%u", P.def_num, P.def_den);
    } else if (H) {
        TG_LOG(H, TG_WARN, "record: restoring frame rate %u/%u failed: %d", P.def_num, P.def_den, r);
    }
}

/* Under g_lock: set the frame rate for the next recording. */
static void rate_prepare(void *rm)
{
    if (!P.have_def) {
        uint32_t n = 0, d = 0;
        const int r = rate_call(rm, 0, &n, &d);
        if (r == 0 && d) {
            P.def_num = n; P.def_den = d; P.have_def = 1;
            if (H) TG_LOG(H, TG_INFO, "record: recorder frame rate %u/%u", n, d);
        } else if (H) {
            TG_LOG(H, TG_WARN, "record: cannot read recorder frame rate: %d", r);
        }
    }
    uint32_t want_num = 0, want_den = 0;
    const char *label = "";
    int use_dji = 0;
    configured_rate(&want_num, &want_den, &label, &use_dji);
    if (use_dji) {
        if (!P.have_def) {
            if (H) TG_LOG(H, TG_WARN, "record: DJI frame rate unknown; leaving recorder as is");
            return;
        }
        want_num = P.def_num;
        want_den = P.def_den;
    }
    if (!want_num || !want_den) {
        if (P.changed) rate_restore(rm);
        return;
    }
    if (!use_dji && P.have_def && P.def_num == want_num && P.def_den == want_den) {
        if (P.changed) rate_restore(rm);
        if (H) TG_LOG(H, TG_INFO, "record: frame rate %u/%u (%s, DJI default)", want_num, want_den, label);
        return;
    }
    uint32_t n = want_num, d = want_den;
    const int r = rate_call(rm, 1, &n, &d);
    if (H)
        TG_LOG(H, r ? TG_WARN : TG_INFO, "record: frame rate %u/%u -> %u/%u (%s): %d",
               P.def_num, P.def_den, n, d, label, r);
    if (r == 0) {
        if (use_dji) {
            P.changed = 0;
        } else {
            P.changed = 1;
            P.set_ms = mono_ms();
        }
    }
}

static int record_press(int trigger, int long_press)
{
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
        return 0;
    if (long_press)
        return 1;
    /* 5/6 are the aircraft's motor-up/motor-off triggers (analog record.c). */
    if (trigger == 5 || trigger == 6)
        return 0;
    pthread_mutex_lock(&g_lock);
    int s = record_state();
    if (s == STOPPING) {
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    const int want = !(s == STARTING || s == RECORDING);
    void *rm = R.get ? R.get() : NULL;
    int r = -1;
    if (rm && want) {
        rate_prepare(rm);
        r = R.start(rm);
        if (r != 0 && P.changed) rate_restore(rm);
    } else if (rm) {
        r = R.stop(rm);
    }
    pthread_mutex_unlock(&g_lock);
    if (H)
        TG_LOG(H, r ? TG_WARN : TG_INFO,
               "record: %s (trigger %d, was %d): %d",
               want ? "start" : "stop", trigger, s, r);
    return 1;
}

#define EXPORT __attribute__((visibility("default")))

/* Record in the shortcut bar: stock returns nonzero (grey) without an aircraft. */
EXPORT int DuQuickBarRecordCaptureItem_configFrameNumber(void *self)
{
    static int (*real)(void *);
    if (!real)
        real = (int (*)(void *))dlsym(RTLD_NEXT, "DuQuickBarRecordCaptureItem_configFrameNumber");
    if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
        return 0; /* 0: white/enabled */
    return real ? real(self) : 0;
}

EXPORT void DuQuickBarRecordCaptureItem_OnSetActive(void *self, unsigned char active)
{
    static void (*real)(void *, unsigned char);
    if (!real)
        real = (void (*)(void *, unsigned char))dlsym(RTLD_NEXT, "DuQuickBarRecordCaptureItem_OnSetActive");
    if (real)
        real(self, __atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)
                      ? (unsigned char)record_runs() : active);
}

EXPORT void DuQuickBarRecordCaptureItem_onTap(void *self, void *sender)
{
    static void (*real)(void *, void *);
    if (!real)
        real = (void (*)(void *, void *))dlsym(RTLD_NEXT, "DuQuickBarRecordCaptureItem_onTap");
    if (record_press(1, 0))
        DuQuickBarRecordCaptureItem_OnSetActive(self, 0);
    else if (real)
        real(self, sender);
}

EXPORT int DuQuickBarRecordCaptureItemWithCamcap_configFrameNumber(void *self)
{
    static int (*real)(void *);
    if (!real)
        real = (int (*)(void *))dlsym(RTLD_NEXT,
                                      "DuQuickBarRecordCaptureItemWithCamcap_configFrameNumber");
    if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
        return 0;
    return real ? real(self) : 0;
}

EXPORT void DuOSDRecordIndicators_hideBothRec(void *self)
{
    static void (*real)(void *);
    if (!real)
        real = (void (*)(void *))dlsym(RTLD_NEXT, "DuOSDRecordIndicators_hideBothRec");
    if (real && !(record_runs()))
        real(self);
}

/* GlassCoolie::handleRecordCaptureKeyEvent(bool, unsigned char) */
EXPORT void _ZN11GlassCoolie27handleRecordCaptureKeyEventEbh(void *self, _Bool long_press,
                                                             unsigned char trigger)
{
    static void (*real)(void *, _Bool, unsigned char);
    if (!real)
        real = (void (*)(void *, _Bool, unsigned char))dlsym(
            RTLD_NEXT, "_ZN11GlassCoolie27handleRecordCaptureKeyEventEbh");
    if (!record_press((int)trigger, (int)long_press) && real)
        real(self, long_press, trigger);
}

static int resolve_symbols(void)
{
    void *get = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getInstanceEv");
    void *start = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11startRecordEv");
    void *stop = dlsym(RTLD_DEFAULT, "_ZN13RecordManager10stopRecordEv");
    void *state = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getRecStateEv");
    void *gparam = dlsym(RTLD_DEFAULT, "media_recorder_get_param");
    void *sparam = dlsym(RTLD_DEFAULT, "media_recorder_set_param");
    if (!get || !start || !stop || !state)
        return 0;
    R.get = (void *(*)(void))get;
    R.start = (int (*)(void *))start;
    R.stop = (int (*)(void *))stop;
    R.state = (int (*)(void *))state;
    P.get = (int (*)(void *, rec_param_t *))gparam;
    P.set = (int (*)(void *, rec_param_t *))sparam;
    return 1;
}

static void *worker(void *arg)
{
    (void)arg;
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
        int ok = 0;
        for (int i = 0; i < 160; i++) { /* up to 40 s */
            if (resolve_symbols()) {
                __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
                if (H)
                    TG_LOG(H, TG_INFO, "quick-bar screen recording enabled%s",
                           (P.get && P.set) ? "" : " (frame-rate fix unavailable)");
                ok = 1;
                break;
            }
            usleep(250 * 1000);
        }
        if (!ok) {
            if (H)
                TG_LOG(H, TG_WARN, "quick-bar screen recording off: RecordManager symbols not found");
            return NULL;
        }
    }
    for (;;) {
        usleep(100 * 1000);
        if (!P.get || !P.set)
            continue;
        pthread_mutex_lock(&g_lock);
        if (P.changed && mono_ms() - P.set_ms > 1000 && record_state() == IDLE)
            rate_restore(R.get ? R.get() : NULL);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

EXPORT int tg_mod_init(const tg_host *host)
{
    H = host;
    if (resolve_symbols()) {
        __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
        TG_LOG(H, TG_INFO, "quick-bar screen recording enabled%s",
               (P.get && P.set) ? "" : " (frame-rate fix unavailable)");
    }
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&th, &a, worker, NULL);
    pthread_attr_destroy(&a);
    if (r != 0 && H)
        TG_LOG(H, TG_WARN, "quick-bar screen recording: no worker thread (frame-rate restore disabled)");
    return 0;
}
