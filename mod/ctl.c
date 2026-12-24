/*
 * ctl.c — small command-line controls for the GoggleCam mod page:
 *   shot           request a JPEG screenshot of the current camera frame
 *   record-start   start recording the camera feed to MJPEG AVI
 *   record-stop    stop recording and finish the AVI
 *   record-toggle  flip the record flag
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    gcmod_paths_t p;
    gcmod_paths(&p);
    (void)gcmod_mkdir_p(p.run);
    char status[PATH_MAX], req[PATH_MAX], rec[PATH_MAX];
    gcmod_path(status, sizeof status, p.run, GCMOD_FILE_STATUS);
    gcmod_path(req, sizeof req, p.run, GCMOD_FILE_SHOT_REQ);
    gcmod_path(rec, sizeof rec, p.run, GCMOD_FILE_RECORD);
    int live = gcmod_status_pid(status) > 0;

    if (!strcmp(cmd, "shot")) {
        if (!live) {
            gcmod_log(&p, "ctl", "screenshot refused: live preview is off");
            fprintf(stderr, "GoggleCam live preview is not running\n");
            return 1;
        }
        if (gcmod_touch(req) != 0) {
            gcmod_log(&p, "ctl", "cannot create %s", req);
            return 1;
        }
        gcmod_log(&p, "ctl", "screenshot requested");
        return 0;
    }
    if (!strcmp(cmd, "record-start") || !strcmp(cmd, "record-stop") ||
        !strcmp(cmd, "record-toggle")) {
        if (!live) {
            gcmod_log(&p, "ctl", "recording refused: live preview is off");
            fprintf(stderr, "GoggleCam live preview is not running\n");
            return 1;
        }
        int exists = access(rec, F_OK) == 0;
        int want = !strcmp(cmd, "record-start") ? 1
                 : !strcmp(cmd, "record-stop") ? 0 : !exists;
        if (want) {
            if (gcmod_touch(rec) != 0)
                return 1;
            gcmod_log(&p, "ctl", "recording start requested");
        } else {
            gcmod_unlink(rec);
            gcmod_log(&p, "ctl", "recording stop requested");
        }
        return 0;
    }
    fprintf(stderr, "usage: %s shot|record-start|record-stop|record-toggle\n", argv[0]);
    return 2;
}
