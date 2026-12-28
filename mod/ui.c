/*
 * ui.c — GoggleCam controls: full-screen live camera view with Screenshot
 * and Record/Stop buttons. Opened from the mod's page; starts the live
 * preview daemon if it is not already running, and leaves it (and its PiP
 * overlay) running when closed.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "canvas/canvas_shm.h"
#include "common.h"
#include "tg_ui.h"

#define COL_BG_TOP   0xFF111A22u
#define COL_BG_BOT   0xFF070B0Fu
#define COL_PANEL    0xFF17212Bu
#define COL_PANEL_HI 0xFF1E2C38u
#define COL_TEXT     0xFFF2F5F7u
#define COL_MUTED    0xFF93A4B1u
#define COL_ACCENT   0xFF2FD3C8u
#define COL_RED      0xFFFF3B30u
#define COL_DARK     0xFF0B1014u

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p ? p : "", '/');
    return s ? s + 1 : (p ? p : "");
}

typedef struct {
    double fps;
    unsigned long long frames, shots, rec_frames;
    int rec;
    int width, height;
    char source[32], last_shot[512], rec_file[512];
} uistat_t;

static void parse_capstat(const char *text, uistat_t *s)
{
    memset(s, 0, sizeof *s);
    if (!text || !*text)
        return;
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

static void draw_button(tg_ui *ui, int x, int y, int w, int h, const char *label,
                        const char *sub, int selected, uint32_t accent, int danger)
{
    uint32_t fill = danger ? 0xFF3A1417u : COL_PANEL;
    if (selected)
        fill = danger ? 0xFF522027u : COL_PANEL_HI;
    tg_ui_rect(ui, x, y, w, h, 22, fill);
    tg_ui_outline(ui, x, y, w, h, 22, selected ? 5 : 2,
                  selected ? accent : (danger ? COL_RED : 0xFF314454u));
    if (danger)
        tg_ui_rect(ui, x + 30, y + 42, 34, 34, 17, COL_RED);
    int lx = x + (danger ? 84 : 36);
    tg_ui_text(ui, TG_FONT_TITLE, lx, y + 28, label, COL_TEXT);
    tg_ui_text(ui, TG_FONT_SMALL, x + 36, y + h - 52, sub, COL_MUTED);
}

static void draw_screen(tg_ui *ui, const gc_canvas_snapshot_t *snap, int have_frame,
                        const uistat_t *cs, int recording, int sel, const char *note,
                        int live_pid, const gcmod_paths_t *paths)
{
    tg_ui_gradient(ui, COL_BG_TOP, COL_BG_BOT);

    tg_ui_text(ui, TG_FONT_TITLE, 64, 34, "GoggleCam", COL_TEXT);
    char status[256];
    if (have_frame) {
        snprintf(status, sizeof status, "%s  %dx%d  %.1f fps  ·  %s",
                 cs->source[0] && strcmp(cs->source, "usbfs") &&
                 strcmp(cs->source, "v4l2") ? cs->source : "C920",
                 cs->width > 0 ? cs->width : (int)snap->hdr.width,
                 cs->height > 0 ? cs->height : (int)snap->hdr.height,
                 cs->fps,
                 recording ? "REC" : "PiP live");
    } else if (live_pid > 0) {
        snprintf(status, sizeof status, "Waiting for the C920 camera…");
    } else {
        snprintf(status, sizeof status, "Starting GoggleCam live preview…");
    }
    tg_ui_text(ui, TG_FONT_BODY, 64, 120, status, have_frame ? (recording ? COL_RED : COL_ACCENT) : COL_MUTED);

    /* preview area */
    const int ax = 64, ay = 196, aw = 1200, ah = 812;
    tg_ui_rect(ui, ax, ay, aw, ah, 26, COL_DARK);
    if (have_frame && snap->hdr.width > 0 && snap->hdr.height > 0) {
        int sw = (int)snap->hdr.width, sh = (int)snap->hdr.height;
        int dw = aw - 8, dh = (int)(((long long)dw * sh) / sw);
        if (dh > ah - 8) {
            dh = ah - 8;
            dw = (int)(((long long)dh * sw) / sh);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        int dx = ax + (aw - dw) / 2, dy = ay + (ah - dh) / 2;
        uint32_t *canvas = tg_ui_pixels(ui);
        for (int y = 0; y < dh; y++) {
            int sy = (int)(((long long)y * sh) / dh);
            if (sy >= sh) sy = sh - 1;
            const uint32_t *srow = snap->pixels + (size_t)sy * (size_t)snap->hdr.width;
            uint32_t *drow = canvas + (size_t)(dy + y) * TG_UI_W + dx;
            for (int x = 0; x < dw; x++) {
                int sx = (int)(((long long)x * sw) / dw);
                if (sx >= sw) sx = sw - 1;
                drow[x] = 0xFF000000u | (srow[sx] & 0x00FFFFFFu);
            }
        }
        tg_ui_outline(ui, dx - 3, dy - 3, dw + 6, dh + 6, 12, 3,
                      recording ? COL_RED : COL_ACCENT);
    } else {
        const char *msg = "Waiting for the C920 camera…";
        int mw = tg_ui_text_width(ui, TG_FONT_STRONG, msg);
        tg_ui_text(ui, TG_FONT_STRONG, ax + (aw - mw) / 2, ay + ah / 2 - 20, msg, COL_MUTED);
        const char *sub = "Connect the camera to the goggles' USB-C hub";
        int sw = tg_ui_text_width(ui, TG_FONT_SMALL, sub);
        tg_ui_text(ui, TG_FONT_SMALL, ax + (aw - sw) / 2, ay + ah / 2 + 36, sub, 0xFF687784u);
    }

    if (note && *note) {
        /* over the picture, where the eyes are */
        int nw = tg_ui_text_width(ui, TG_FONT_STRONG, note);
        int bw = nw + 72, bx = ax + (aw - bw) / 2, by = ay + ah - 124;
        tg_ui_rect(ui, bx, by, bw, 84, 24, 0xF0101820u);
        tg_ui_outline(ui, bx, by, bw, 84, 24, 3, COL_ACCENT);
        tg_ui_text(ui, TG_FONT_STRONG, bx + 36, by + (84 - tg_ui_line_height(ui, TG_FONT_STRONG)) / 2, note, COL_TEXT);
    }

    /* controls panel */
    const int px = 1308, py = 196, pw = 548, ph = 812;
    tg_ui_rect(ui, px, py, pw, ph, 26, COL_PANEL);
    tg_ui_text(ui, TG_FONT_SMALL, px + 32, py + 30, "CONTROLS", COL_MUTED);
    draw_button(ui, px + 28, py + 76, pw - 56, 168, "Screenshot",
                "Save a JPEG frame", sel == 0, COL_ACCENT, 0);
    draw_button(ui, px + 28, py + 270, pw - 56, 168,
                recording ? "Stop recording" : "Record",
                recording ? "Finish the AVI file" : "Record to MJPEG AVI",
                sel == 1, COL_ACCENT, recording);

    char line[160];
    int ty = py + 482;
    snprintf(line, sizeof line, "Camera   %s", cs->frames ? "streaming" : "waiting");
    tg_ui_text(ui, TG_FONT_BODY, px + 32, ty, line, COL_TEXT); ty += 46;
    snprintf(line, sizeof line, "Frames   %llu", cs->frames);
    tg_ui_text(ui, TG_FONT_BODY, px + 32, ty, line, COL_MUTED); ty += 42;
    snprintf(line, sizeof line, "Shots    %llu", cs->shots);
    tg_ui_text(ui, TG_FONT_BODY, px + 32, ty, line, COL_MUTED); ty += 42;
    if (recording) {
        snprintf(line, sizeof line, "REC      %llu frames", cs->rec_frames);
        tg_ui_text(ui, TG_FONT_BODY, px + 32, ty, line, COL_RED); ty += 42;
        if (cs->rec_file[0]) {
            snprintf(line, sizeof line, "File     %.36s", base_name(cs->rec_file));
            tg_ui_text(ui, TG_FONT_SMALL, px + 32, ty, line, COL_MUTED); ty += 36;
        }
    } else if (cs->last_shot[0]) {
        snprintf(line, sizeof line, "Last     %.36s", base_name(cs->last_shot));
        tg_ui_text(ui, TG_FONT_SMALL, px + 32, ty, line, COL_MUTED); ty += 36;
    }
    if (paths->data[0]) {
        snprintf(line, sizeof line, "Saved in data/gogglecam");
        tg_ui_text(ui, TG_FONT_SMALL, px + 32, py + ph - 44, line, 0xFF687784u);
    }

    const char *hint = "LEFT/RIGHT  select     OK  press     BACK  close";
    int hw = tg_ui_text_width(ui, TG_FONT_SMALL, hint);
    tg_ui_text(ui, TG_FONT_SMALL, (TG_UI_W - hw) / 2, TG_UI_H - 42, hint, COL_MUTED);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    gcmod_paths_t paths;
    gcmod_paths(&paths);
    (void)gcmod_mkdir_p(paths.run);
    (void)gcmod_mkdir_p(paths.data);
    (void)gcmod_ensure_live(&paths);

    tg_ui *ui = tg_ui_open("gogglecam");
    if (!ui) {
        gcmod_log(&paths, "ui", "cannot open the UI");
        return 1;
    }
    tg_ui_key_sounds(ui);

    char shm[PATH_MAX], capstatus[PATH_MAX], req[PATH_MAX], recflag[PATH_MAX], status[PATH_MAX];
    gcmod_path(shm, sizeof shm, paths.run, GCMOD_FILE_CAP_SHM);
    gcmod_path(capstatus, sizeof capstatus, paths.run, GCMOD_FILE_CAP_STATUS);
    gcmod_path(req, sizeof req, paths.run, GCMOD_FILE_SHOT_REQ);
    gcmod_path(recflag, sizeof recflag, paths.run, GCMOD_FILE_RECORD);
    gcmod_path(status, sizeof status, paths.run, GCMOD_FILE_STATUS);

    gc_canvas_reader_t reader;
    int reader_open = 0;
    gc_canvas_snapshot_t *snap = (gc_canvas_snapshot_t *)calloc(1, sizeof *snap);
    if (!snap) {
        tg_ui_close(ui);
        return 1;
    }
    int have_frame = 0;
    uint32_t seen_frame = 0;
    long long last_frame_ms = 0;
    uistat_t cs, prev_cs;
    memset(&cs, 0, sizeof cs);
    memset(&prev_cs, 0, sizeof prev_cs);
    int sel = 0;
    int recording = access(recflag, F_OK) == 0;
    char note[160] = "";
    long long note_until = 0;
    int dirty = 1;
    long long next_present = 0, next_status = 0, next_flag = 0;

    while (1) {
        long long now = mono_ms();
        int k = tg_ui_key(ui, 20);
        if (k == TG_UI_EXIT || k == TG_UI_BACK)
            break;
        if (k == TG_UI_UP || k == TG_UI_LEFT) {
            if (sel != 0) { sel = 0; dirty = 1; }
        } else if (k == TG_UI_DOWN || k == TG_UI_RIGHT) {
            if (sel != 1) { sel = 1; dirty = 1; }
        } else if (k == TG_UI_OK) {
            if (sel == 0) {
                if (gcmod_touch(req) == 0) {
                    snprintf(note, sizeof note, "Screenshot requested");
                    note_until = now + 2500;
                } else {
                    snprintf(note, sizeof note, "Could not request a screenshot");
                    note_until = now + 3000;
                }
            } else {
                if (access(recflag, F_OK) == 0) {
                    gcmod_unlink(recflag);
                    snprintf(note, sizeof note, "Recording stopped");
                } else {
                    (void)gcmod_touch(recflag);
                    snprintf(note, sizeof note, "Recording started");
                }
                note_until = now + 2500;
                recording = access(recflag, F_OK) == 0;
                dirty = 1;
            }
        }
        if (note[0] && now >= note_until) {
            note[0] = 0;
            dirty = 1;
        }
        if (now >= next_flag) {
            next_flag = now + 150;
            int rec = access(recflag, F_OK) == 0;
            if (rec != recording) {
                recording = rec;
                dirty = 1;
            }
        }
        if (now >= next_status) {
            next_status = now + 200;
            char buf[2048];
            if (gcmod_read_text(capstatus, buf, sizeof buf) > 0)
                parse_capstat(buf, &cs);
            else
                memset(&cs, 0, sizeof cs);
            if (memcmp(&cs, &prev_cs, sizeof cs) != 0) {
                if (prev_cs.frames && cs.shots > prev_cs.shots) { /* not those from before this view */
                    char nbuf[180];
                    if (cs.last_shot[0])
                        snprintf(nbuf, sizeof nbuf, "Screenshot saved: %s", base_name(cs.last_shot));
                    else
                        snprintf(nbuf, sizeof nbuf, "Screenshot saved");
                    snprintf(note, sizeof note, "%s", nbuf);
                    note_until = now + 3000;
                }
                prev_cs = cs;
                dirty = 1;
            }
        }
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
        if (reader_open) {
            int rr = gc_canvas_read(&reader, snap, 3);
            if (rr == 0) {
                /* the last frame again is not a picture: it may be old */
                if (snap->hdr.frame_id != seen_frame) {
                    have_frame = 1;
                    seen_frame = snap->hdr.frame_id;
                    last_frame_ms = now;
                    dirty = 1;
                }
            } else if (rr < 0) {
                gc_canvas_reader_close(&reader);
                reader_open = 0;
            }
        }
        if (have_frame && last_frame_ms && now - last_frame_ms > 1500) {
            have_frame = 0;
            last_frame_ms = 0;
            dirty = 1;
        }
        if (dirty && now >= next_present) {
            int live_pid = gcmod_status_pid(status);
            draw_screen(ui, snap, have_frame, &cs, recording, sel, note, live_pid, &paths);
            tg_ui_present(ui);
            dirty = 0;
            next_present = now + 110; /* about 9 fps for the live preview */
        }
    }
    if (reader_open)
        gc_canvas_reader_close(&reader);
    free(snap);
    tg_ui_close(ui);
    return 0;
}
