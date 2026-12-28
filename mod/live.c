/*
 * live.c — GoggleCam live preview: owns the C920 capture child, publishes
 * the camera as core.display's overlay card (picture-in-picture) and keeps
 * the mod's status file current. Started/stopped by its toggle menu entry;
 * a second start stops the running instance.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "canvas/canvas_shm.h"
#include "common.h"
#include "tg_contract.h"
#include "tg_popup.h"
#include "tg_status.h"

static volatile sig_atomic_t g_stop;
static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

typedef struct {
    int width;
    int corner; /* 0 top-right, 1 top-left, 2 bottom-right, 3 bottom-left */
    /* Camera controls: applied by the capture child; changing any of these
     * restarts the child with the new arguments. */
    int dynamic_fps;   /* 0 = force constant 30 fps, 1 = allow low-light drop */
    int ae_mode;       /* 1 manual, 8 aperture priority */
    int exposure_ms;   /* manual exposure in ms (<= 33 for 30 fps) */
    int gain;          /* raw UVC gain 0..255 (manual mode) */
    int powerline;     /* 0 off, 1 = 50 Hz, 2 = 60 Hz */
    int rotate;        /* degrees clockwise */
} live_cfg_t;

static int config_bool(const char *v)
{
    return !strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "on") ||
           !strcasecmp(v, "yes");
}

static void config_load(const char *path, live_cfg_t *c)
{
    c->width = 480;
    c->corner = 0;
    c->dynamic_fps = 0;
    c->ae_mode = 8;
    c->exposure_ms = 33;
    c->gain = 128;
    c->powerline = 1;
    c->rotate = 0;
    char buf[4096];
    if (gcmod_read_text(path, buf, sizeof buf) <= 0)
        return;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        while (*k == ' ' || *k == '\t')
            k++;
        while (*v == ' ' || *v == '\t')
            v++;
        char *ke = k + strlen(k);
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\r' || ke[-1] == '\t'))
            *--ke = 0;
        char *ve = v + strlen(v);
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\r' || ve[-1] == '\t'))
            *--ve = 0;
        if (!strcmp(k, "pip_width")) {
            int n = atoi(v);
            if (n < 240) n = 240;
            if (n > 800) n = 800;
            c->width = n;
        } else if (!strcmp(k, "pip_corner")) {
            if (strcasestr(v, "top") && strcasestr(v, "left")) c->corner = 1;
            else if (strcasestr(v, "bottom") && strcasestr(v, "left")) c->corner = 3;
            else if (strcasestr(v, "bottom") && strcasestr(v, "right")) c->corner = 2;
            else c->corner = 0;
        } else if (!strcmp(k, "dynamic_fps")) {
            c->dynamic_fps = config_bool(v);
        } else if (!strcmp(k, "ae_mode")) {
            c->ae_mode = strcasestr(v, "manual") ? 1 : 8;
        } else if (!strcmp(k, "exposure_ms")) {
            int n = atoi(v);
            if (n < 3) n = 3;
            if (n > 200) n = 200;
            c->exposure_ms = n;
        } else if (!strcmp(k, "gain")) {
            int n = atoi(v);
            if (n < 0) n = 0;
            if (n > 255) n = 255;
            c->gain = n;
        } else if (!strcmp(k, "rotate")) {
            int n = atoi(v); /* "90 clockwise"; "Off" is 0 */
            c->rotate = n == 90 || n == 180 || n == 270 ? n : 0;
        } else if (!strcmp(k, "powerline")) {
            if (strcasestr(v, "60")) c->powerline = 2;
            else if (strcasestr(v, "off") || strcasestr(v, "disabled")) c->powerline = 0;
            else c->powerline = 1;
        }
    }
}

static void capture_settings_log(const gcmod_paths_t *p, const live_cfg_t *c)
{
    gcmod_log(p, "live",
              "camera settings dynamic_fps=%d ae_mode=%d exposure_ms=%d gain=%d powerline=%d rotate=%d",
              c->dynamic_fps, c->ae_mode, c->exposure_ms, c->gain, c->powerline, c->rotate);
}

typedef struct {
    int lock_fd;
    int held;
    char path[PATH_MAX];
    char lock_path[PATH_MAX];
    tg_popup_hdr *map;
    size_t len;
    int x, y, w, h;
    uint32_t *card;
    int card_w, card_h;
} overlay_t;

static int overlay_lock_acquire(overlay_t *o)
{
    if (o->lock_fd < 0) {
        o->lock_fd = open(o->lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (o->lock_fd < 0)
            return -1;
    }
    if (flock(o->lock_fd, LOCK_EX | LOCK_NB) == 0) {
        o->held = 1;
        unlink(o->path); /* a previous writer's, e.g. after a crash */
        return 0;
    }
    return -1;
}

static void overlay_unmap(overlay_t *o)
{
    if (o->map) {
        munmap(o->map, o->len);
        o->map = NULL;
        o->len = 0;
    }
}

/* Hide the card and give core.display's overlay lock back. Used when the
 * camera goes away or stops delivering frames, so a stale last frame does
 * not stay on screen. */
static void overlay_release(overlay_t *o)
{
    overlay_unmap(o);
    if (o->held) {
        gcmod_unlink(o->path);
        if (o->lock_fd >= 0)
            flock(o->lock_fd, LOCK_UN);
    }
    if (o->lock_fd >= 0) {
        close(o->lock_fd);
        o->lock_fd = -1;
    }
    o->held = 0;
    o->x = o->y = o->w = o->h = 0;
}

static int overlay_publish(overlay_t *o, const gc_canvas_snapshot_t *snap,
                           const live_cfg_t *cfg, int recording)
{
    int src_w = (int)snap->hdr.width, src_h = (int)snap->hdr.height;
    if (src_w < 1 || src_h < 1)
        return -1;
    const int border = 3;
    int content_w = cfg->width;
    int content_h = (int)(((long long)content_w * src_h + src_w / 2) / src_w);
    int card_w = content_w + 2 * border;
    int card_h = content_h + 2 * border;
    const int margin = 28;
    int x = (cfg->corner == 1 || cfg->corner == 3) ? margin : TG_SCREEN_W - card_w - margin;
    int y = (cfg->corner >= 2) ? TG_SCREEN_H - card_h - margin : margin;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (card_w > TG_SCREEN_W) card_w = TG_SCREEN_W;
    if (card_h > TG_SCREEN_H) card_h = TG_SCREEN_H;

    if (!o->card || o->card_w != card_w || o->card_h != card_h) {
        uint32_t *nc = (uint32_t *)realloc(o->card, (size_t)card_w * (size_t)card_h * sizeof(uint32_t));
        if (!nc)
            return -1;
        o->card = nc;
        o->card_w = card_w;
        o->card_h = card_h;
    }
    uint32_t border_color = recording ? 0xFFFF3B30u : 0xFF2FD3C8u;
    for (int yy = 0; yy < card_h; yy++) {
        uint32_t *row = o->card + (size_t)yy * (size_t)card_w;
        for (int xx = 0; xx < card_w; xx++)
            row[xx] = border_color;
    }
    for (int yy = 0; yy < content_h; yy++) {
        int sy = (int)(((long long)yy * src_h) / content_h);
        if (sy >= src_h) sy = src_h - 1;
        const uint32_t *srow = snap->pixels + (size_t)sy * (size_t)snap->hdr.width;
        uint32_t *drow = o->card + (size_t)(yy + border) * (size_t)card_w + border;
        for (int xx = 0; xx < content_w; xx++) {
            int sx = (int)(((long long)xx * src_w) / content_w);
            if (sx >= src_w) sx = src_w - 1;
            drow[xx] = 0xFF000000u | (srow[sx] & 0x00FFFFFFu);
        }
    }
    if (!o->map || o->x != x || o->y != y || o->w != card_w || o->h != card_h) {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof tmp, "%s.new", o->path);
        size_t len = sizeof(tg_popup_hdr) + (size_t)card_w * (size_t)card_h * 4;
        int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0)
            return -1;
        tg_popup_hdr *m = posix_fallocate(fd, 0, (off_t)len) == 0
            ? (tg_popup_hdr *)mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
            : MAP_FAILED;
        close(fd);
        if (m == MAP_FAILED) {
            unlink(tmp);
            return -1;
        }
        *m = (tg_popup_hdr){ .magic = TG_POPUP_MAGIC, .x = x, .y = y, .w = card_w, .h = card_h };
        tg_popup_write_card(m, o->card, card_w, 1);
        if (rename(tmp, o->path) < 0) {
            munmap(m, len);
            unlink(tmp);
            return -1;
        }
        overlay_unmap(o);
        o->map = m;
        o->len = len;
        o->x = x; o->y = y; o->w = card_w; o->h = card_h;
        return 1;
    }
    return tg_popup_write_card(o->map, o->card, card_w, 1);
}

static pid_t spawn_capture(const gcmod_paths_t *p, const live_cfg_t *cfg)
{
    char bin[PATH_MAX], shm[PATH_MAX], log[PATH_MAX], status[PATH_MAX];
    if (gcmod_sibling_bin("capture", bin, sizeof bin) != 0)
        return -1;
    gcmod_path(shm, sizeof shm, p->run, GCMOD_FILE_CAP_SHM);
    gcmod_path(log, sizeof log, p->run, GCMOD_FILE_CAP_LOG);
    gcmod_path(status, sizeof status, p->run, GCMOD_FILE_CAP_STATUS);
    (void)gcmod_mkdir_p(p->run);
    (void)gcmod_mkdir_p(p->data);
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    /* child */
    setsid();
    unlink(shm);
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) {
        dup2(nul, STDIN_FILENO);
        dup2(nul, STDOUT_FILENO);
        dup2(nul, STDERR_FILENO);
        if (nul > 2) close(nul);
    }
    setenv("GOGGLECAM_DIR", p->run, 1);
    char aebuf[16], expbuf[16], gainbuf[16], plfbuf[16], rotbuf[16];
    char *argv[48];
    int n = 0;
    argv[n++] = bin;
    argv[n++] = (char *)"--source"; argv[n++] = (char *)"v4l2";
    argv[n++] = (char *)"--width"; argv[n++] = (char *)"640";
    argv[n++] = (char *)"--height"; argv[n++] = (char *)"480";
    argv[n++] = (char *)"--fps"; argv[n++] = (char *)"30";
    argv[n++] = (char *)"--dynamic-fps";
    argv[n++] = (char *)(cfg->dynamic_fps ? "1" : "0");
    snprintf(aebuf, sizeof aebuf, "%d", cfg->ae_mode);
    argv[n++] = (char *)"--ae-mode"; argv[n++] = aebuf;
    if (cfg->ae_mode == 1) {
        snprintf(expbuf, sizeof expbuf, "%d", cfg->exposure_ms * 10);
        snprintf(gainbuf, sizeof gainbuf, "%d", cfg->gain);
        argv[n++] = (char *)"--exposure"; argv[n++] = expbuf;
        argv[n++] = (char *)"--gain"; argv[n++] = gainbuf;
    }
    snprintf(plfbuf, sizeof plfbuf, "%d", cfg->powerline);
    argv[n++] = (char *)"--powerline"; argv[n++] = plfbuf;
    snprintf(rotbuf, sizeof rotbuf, "%d", cfg->rotate);
    argv[n++] = (char *)"--rotate"; argv[n++] = rotbuf;
    argv[n++] = (char *)"--shm"; argv[n++] = shm;
    argv[n++] = (char *)"--log"; argv[n++] = log;
    argv[n++] = (char *)"--status"; argv[n++] = status;
    argv[n++] = (char *)"--control-dir"; argv[n++] = (char *)p->run;
    argv[n++] = (char *)"--out-dir"; argv[n++] = (char *)p->data;
    argv[n++] = (char *)"--wait-device"; argv[n++] = (char *)"3600";
    argv[n] = NULL;
    execv(bin, argv);
    _exit(127);
}

static void capture_pid_path(const gcmod_paths_t *p, char *out, size_t n)
{
    snprintf(out, n, "%s/capture.pid", p->run);
}

static void capture_pid_write(const gcmod_paths_t *p, pid_t pid)
{
    char path[PATH_MAX], buf[32];
    capture_pid_path(p, path, sizeof path);
    if (pid <= 0) {
        gcmod_unlink(path);
        return;
    }
    int n = snprintf(buf, sizeof buf, "%d\n", (int)pid);
    (void)gcmod_write_all(path, buf, (size_t)n);
}

static void capture_pid_kill_stale(const gcmod_paths_t *p)
{
    char path[PATH_MAX], buf[64];
    capture_pid_path(p, path, sizeof path);
    if (gcmod_read_text(path, buf, sizeof buf) > 0) {
        int pid = atoi(buf);
        if (pid > 1 && kill(pid, 0) == 0)
            kill(pid, SIGTERM);
    }
    gcmod_unlink(path);
}

static void child_stop(pid_t pid)
{
    if (pid <= 0)
        return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || r < 0)
            return;
        sleep_ms(20);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

typedef struct {
    int valid;
    double fps;
    unsigned long long frames, shots, rec_frames;
    int rec;
    int width, height;
    char source[32], last_shot[512], rec_file[512];
} capstat_t;

static void capstat_parse(const char *text, capstat_t *s)
{
    memset(s, 0, sizeof *s);
    if (!text || !*text)
        return;
    s->valid = 1;
    char v[512];
    if (gcmod_status_field(text, "fps", v, sizeof v) == 0) s->fps = atof(v);
    if (gcmod_status_field(text, "frames", v, sizeof v) == 0) s->frames = strtoull(v, NULL, 10);
    if (gcmod_status_field(text, "shots", v, sizeof v) == 0) s->shots = strtoull(v, NULL, 10);
    if (gcmod_status_field(text, "rec", v, sizeof v) == 0) s->rec = atoi(v);
    if (gcmod_status_field(text, "rec_frames", v, sizeof v) == 0) s->rec_frames = strtoull(v, NULL, 10);
    if (gcmod_status_field(text, "width", v, sizeof v) == 0) s->width = atoi(v);
    if (gcmod_status_field(text, "height", v, sizeof v) == 0) s->height = atoi(v);
    if (gcmod_status_field(text, "source", v, sizeof v) == 0) snprintf(s->source, sizeof s->source, "%s", v);
    if (gcmod_status_field(text, "last_shot", v, sizeof v) == 0) snprintf(s->last_shot, sizeof s->last_shot, "%s", v);
    if (gcmod_status_field(text, "rec_file", v, sizeof v) == 0) snprintf(s->rec_file, sizeof s->rec_file, "%s", v);
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p ? p : "", '/');
    return s ? s + 1 : (p ? p : "");
}

static void status_write(const gcmod_paths_t *p, const capstat_t *cs, int have_frame,
                         int recording, char *last_text, size_t last_len)
{
    char text[768];
    char tone[16], value[64], detail[128], shortv[24];
    if (recording) {
        snprintf(tone, sizeof tone, "red");
        snprintf(value, sizeof value, "REC");
        snprintf(detail, sizeof detail, "%llu frames · %llu shots",
                 cs->rec_frames, cs->shots);
        snprintf(shortv, sizeof shortv, "REC");
    } else if (have_frame) {
        snprintf(tone, sizeof tone, "green");
        snprintf(value, sizeof value, "Live %.1f fps", cs->fps);
        snprintf(detail, sizeof detail, "%dx%d · %llu shots",
                 cs->width > 0 ? cs->width : 640, cs->height > 0 ? cs->height : 480,
                 cs->shots);
        snprintf(shortv, sizeof shortv, "Live");
    } else if (cs->valid) {
        snprintf(tone, sizeof tone, "amber");
        snprintf(value, sizeof value, "Waiting");
        snprintf(detail, sizeof detail, "Waiting for the C920 camera");
        snprintf(shortv, sizeof shortv, "Wait");
    } else {
        snprintf(tone, sizeof tone, "grey");
        snprintf(value, sizeof value, "Starting");
        snprintf(detail, sizeof detail, "Starting the capture daemon");
        snprintf(shortv, sizeof shortv, "Start");
    }
    int n = tg_status_self(text, sizeof text);
    if (n < 0 || (size_t)n >= sizeof text)
        return;
    snprintf(text + n, sizeof text - (size_t)n,
             "tone=%s\nvalue=%s\ndetail=%s\nshort=%s\npill=picture %s -\n",
             tone, value, detail, shortv, tone);
    if (!strcmp(text, last_text))
        return;
    char path[PATH_MAX];
    gcmod_path(path, sizeof path, p->run, GCMOD_FILE_STATUS);
    if (tg_status_store(path, text) == 0)
        snprintf(last_text, last_len, "%s", text);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    gcmod_paths_t p;
    gcmod_paths(&p);
    (void)gcmod_mkdir_p(p.run);
    (void)gcmod_mkdir_p(p.data);

    char status_path[PATH_MAX];
    gcmod_path(status_path, sizeof status_path, p.run, GCMOD_FILE_STATUS);
    int old = gcmod_status_pid(status_path);
    if (old > 0) {
        gcmod_log(&p, "live", "stopping running live preview (pid %d)", old);
        kill(old, SIGTERM);
        for (int i = 0; i < 150; i++) {
            if (kill(old, 0) != 0 && errno == ESRCH)
                break;
            if (gcmod_status_pid(status_path) == 0)
                break;
            sleep_ms(20);
        }
        if (gcmod_status_pid(status_path) > 0)
            kill(old, SIGKILL);
        capture_pid_kill_stale(&p);
        gcmod_unlink(status_path);
        return 0;
    }

    char req[PATH_MAX], recflag[PATH_MAX], shm[PATH_MAX], capstatus[PATH_MAX], ovl_path[PATH_MAX], ovl_lock[PATH_MAX];
    gcmod_path(req, sizeof req, p.run, GCMOD_FILE_SHOT_REQ);
    gcmod_path(recflag, sizeof recflag, p.run, GCMOD_FILE_RECORD);
    gcmod_path(shm, sizeof shm, p.run, GCMOD_FILE_CAP_SHM);
    gcmod_path(capstatus, sizeof capstatus, p.run, GCMOD_FILE_CAP_STATUS);
    snprintf(ovl_path, sizeof ovl_path, "%s/display/overlay", p.run_root);
    snprintf(ovl_lock, sizeof ovl_lock, "%s/display/overlay.lock", p.run_root);
    gcmod_unlink(req);
    gcmod_unlink(recflag);
    gcmod_unlink(capstatus);
    gcmod_unlink(shm);   /* do not map a previous session's canvas file */

    capture_pid_kill_stale(&p);
    overlay_t ovl;
    memset(&ovl, 0, sizeof ovl);
    snprintf(ovl.path, sizeof ovl.path, "%s", ovl_path);
    snprintf(ovl.lock_path, sizeof ovl.lock_path, "%s", ovl_lock);
    ovl.lock_fd = -1;

    live_cfg_t cfg;
    config_load(p.config, &cfg);
    capture_settings_log(&p, &cfg);
    pid_t child = spawn_capture(&p, &cfg);
    if (child < 0)
        gcmod_log(&p, "live", "cannot start capture: %s", strerror(errno));
    else
        capture_pid_write(&p, child);

    gcmod_log(&p, "live", "started (pid %d, capture pid %d)", (int)getpid(), (int)child);

    char last_status[768] = "";
    char cap_text[2048] = "";
    capstat_t cs;
    memset(&cs, 0, sizeof cs);
    gc_canvas_reader_t reader;
    int reader_open = 0;
    gc_canvas_snapshot_t *snap = (gc_canvas_snapshot_t *)calloc(1, sizeof *snap);
    if (!snap) {
        child_stop(child);
        gcmod_unlink(status_path);
        return 1;
    }
    uint32_t seen_frame = 0;
    int have_frame = 0;
    int last_rec = 0;
    long long next_cfg = 0, next_capstat = 0, next_child = 0, next_status = 0;
    long long last_frame_ms = 0;

    while (!g_stop) {
        long long now = mono_ms();
        if (now >= next_cfg) {
            next_cfg = now + 500;
            live_cfg_t nc = cfg;
            config_load(p.config, &nc);
            int view_changed = nc.width != cfg.width || nc.corner != cfg.corner;
            int cap_changed = nc.dynamic_fps != cfg.dynamic_fps ||
                              nc.ae_mode != cfg.ae_mode ||
                              nc.exposure_ms != cfg.exposure_ms ||
                              nc.gain != cfg.gain ||
                              nc.powerline != cfg.powerline ||
                              nc.rotate != cfg.rotate;
            cfg = nc;
            if (view_changed && ovl.held && have_frame)
                overlay_publish(&ovl, snap, &cfg, last_rec);
            if (cap_changed) {
                capture_settings_log(&p, &cfg);
                char off[PATH_MAX];
                gcmod_path(off, sizeof off, p.run, "capture-off");
                if (child > 0) {
                    child_stop(child);
                    child = 0;
                    capture_pid_write(&p, 0);
                }
                overlay_release(&ovl);
                if (reader_open) {
                    gc_canvas_reader_close(&reader);
                    reader_open = 0;
                }
                memset(&cs, 0, sizeof cs);
                memset(snap, 0, sizeof *snap);
                have_frame = 0;
                last_frame_ms = 0;
                next_child = now + 1000;
                if (access(off, F_OK) != 0) {
                    child = spawn_capture(&p, &cfg);
                    if (child > 0) {
                        capture_pid_write(&p, child);
                        gcmod_log(&p, "live", "capture restarted for settings (pid %d)", (int)child);
                    } else {
                        gcmod_log(&p, "live", "cannot restart capture: %s", strerror(errno));
                    }
                }
            }
        }
        /* capture child liveness / restart */
        if (child > 0) {
            int st;
            pid_t r = waitpid(child, &st, WNOHANG);
            if (r == child) {
                gcmod_log(&p, "live", "capture exited (status %d)", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
                child = 0;
                capture_pid_write(&p, 0);
                overlay_release(&ovl);
                next_child = now + 1000;
                memset(&cs, 0, sizeof cs);
                memset(snap, 0, sizeof *snap);
                if (reader_open) {
                    gc_canvas_reader_close(&reader);
                    reader_open = 0;
                }
                have_frame = 0;
                last_frame_ms = 0;
            }
        } else if (now >= next_child && !g_stop) {
            char off[PATH_MAX];
            gcmod_path(off, sizeof off, p.run, "capture-off");
            if (access(off, F_OK) == 0) {
                /* capture explicitly stopped; leave it stopped */
            } else {
                child = spawn_capture(&p, &cfg);
                next_child = now + 2000;
                if (child > 0) {
                    capture_pid_write(&p, child);
                    gcmod_log(&p, "live", "capture restarted (pid %d)", (int)child);
                }
            }
        }
        if (now >= next_capstat) {
            next_capstat = now + 200;
            char buf[2048];
            if (gcmod_read_text(capstatus, buf, sizeof buf) > 0)
                snprintf(cap_text, sizeof cap_text, "%s", buf);
            else
                cap_text[0] = 0;
            capstat_parse(cap_text, &cs);
        }
        int recording = access(recflag, F_OK) == 0;
        int rec_changed = recording != last_rec;
        last_rec = recording;

        /* read the latest canvas frame */
        if (reader_open && gc_canvas_reader_replaced(&reader, shm)) {
            /* the capture was restarted, with a new canvas file */
            gc_canvas_reader_close(&reader);
            reader_open = 0;
        }
        if (!reader_open) {
            char err[128];
            if (gc_canvas_reader_open(&reader, shm, err, sizeof err) == 0)
                reader_open = 1;
        }
        int got_new = 0;
        if (reader_open) {
            int rr = gc_canvas_read(&reader, snap, 3);
            if (rr == 0) {
                /* the last frame again is not a picture: it may be old */
                if (snap->hdr.frame_id != seen_frame) {
                    have_frame = 1;
                    seen_frame = snap->hdr.frame_id;
                    got_new = 1;
                    last_frame_ms = now;
                }
            } else if (rr < 0) {
                gc_canvas_reader_close(&reader);
                reader_open = 0;
            }
        }
        if (have_frame && last_frame_ms && now - last_frame_ms > 1500) {
            gcmod_log(&p, "live", "camera frames stale (%lld ms); hiding overlay",
                      now - last_frame_ms);
            overlay_release(&ovl);
            have_frame = 0;
            last_frame_ms = 0;
        }
        if (!ovl.held && have_frame) {
            if (overlay_lock_acquire(&ovl) == 0) {
                gcmod_log(&p, "live", "overlay lock acquired");
                if (overlay_publish(&ovl, snap, &cfg, recording) < 0)
                    ; /* transient, e.g. run dir full; retry next frame */
            }
        } else if (ovl.held && have_frame && (got_new || rec_changed)) {
            if (overlay_publish(&ovl, snap, &cfg, recording) < 0)
                ; /* transient, e.g. run dir full; retry next frame */
        }
        if (now >= next_status) {
            next_status = now + 200;
            status_write(&p, &cs, have_frame, recording, last_status, sizeof last_status);
        }
        sleep_ms(have_frame ? 20 : 50);
    }

    gcmod_log(&p, "live", "stopping");
    child_stop(child);
    capture_pid_write(&p, 0);
    overlay_release(&ovl);
    gcmod_unlink(recflag);
    gcmod_unlink(req);
    gcmod_unlink(status_path);
    if (reader_open)
        gc_canvas_reader_close(&reader);
    free(snap);
    free(ovl.card);
    return 0;
}
