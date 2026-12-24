/*
 * common.h — paths, small file helpers and process helpers shared by the
 * GoggleCam tinkerglass mod programs (live, ui, ctl).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef GC_MOD_COMMON_H
#define GC_MOD_COMMON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Control files in TG_RUN_DIR (run/gogglecam/) */
#define GCMOD_FILE_SHOT_REQ "shot.req"
#define GCMOD_FILE_RECORD   "record"
#define GCMOD_FILE_STATUS   "status"
#define GCMOD_FILE_CAP_STATUS "capture.status"
#define GCMOD_FILE_CAP_SHM  "cam-canvas.shm"
#define GCMOD_FILE_LIVE_LOG "live.log"
#define GCMOD_FILE_CAP_LOG  "capture.log"

typedef struct {
    char run[256];      /* run/<mod>: control files, status, logs */
    char data[256];     /* data/<mod>: screenshots and recordings */
    char run_root[256]; /* shared run root: display/overlay */
    char config[256];   /* config/<mod>.conf */
} gcmod_paths_t;

void gcmod_paths(gcmod_paths_t *p);
int gcmod_mkdir_p(const char *path);
int gcmod_read_text(const char *path, char *buf, size_t cap);
int gcmod_write_all(const char *path, const void *data, size_t len);
int gcmod_touch(const char *path);
int gcmod_unlink(const char *path);
void gcmod_path(char *out, size_t n, const char *dir, const char *name);
void gcmod_log(const gcmod_paths_t *p, const char *component, const char *fmt, ...);

/* pid from a tg_status file (status written by tg_status_store) if alive, else 0 */
int gcmod_status_pid(const char *status_path);
/* Start sibling "live" if no live preview process is alive. Returns 1 started, 0 already running, -1 error. */
int gcmod_ensure_live(const gcmod_paths_t *p);
/* Find a sibling executable of this mod: name is "capture", "live", "ui" or "ctl". */
int gcmod_sibling_bin(const char *name, char *out, size_t n);
/* Read one key=value token from capture.status (single line key=value pairs). */
int gcmod_status_field(const char *status, const char *key, char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif
