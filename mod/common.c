/*
 * common.c — paths, files and process helpers for the GoggleCam mod.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tg_contract.h"
#include "tg_status.h"

static const char *env_or(const char *name, const char *dflt)
{
    const char *v = getenv(name);
    return v && *v ? v : dflt;
}

void gcmod_path(char *out, size_t n, const char *dir, const char *name)
{
    if (!n)
        return;
    if (name && *name)
        snprintf(out, n, "%s/%s", dir ? dir : "", name);
    else
        snprintf(out, n, "%s", dir ? dir : "");
}

void gcmod_paths(gcmod_paths_t *p)
{
    memset(p, 0, sizeof *p);
    const char *run = getenv("TG_RUN_DIR");
    const char *data = getenv("TG_DATA_DIR");
    const char *root = getenv("TG_RUN_ROOT");
    const char *cfg = getenv("TG_CONFIG_FILE");
    if (run && *run)
        snprintf(p->run, sizeof p->run, "%s", run);
    else
        snprintf(p->run, sizeof p->run, "%s/gogglecam", TG_PATH_RUN);
    if (data && *data)
        snprintf(p->data, sizeof p->data, "%s", data);
    else
        snprintf(p->data, sizeof p->data, "%s/gogglecam", TG_PATH_DATA);
    if (root && *root)
        snprintf(p->run_root, sizeof p->run_root, "%s", root);
    else
        snprintf(p->run_root, sizeof p->run_root, "%s", TG_PATH_RUN);
    if (cfg && *cfg)
        snprintf(p->config, sizeof p->config, "%s", cfg);
    else
        snprintf(p->config, sizeof p->config, "%s/%s.conf", TG_PATH_CONFIG, "gogglecam");
    (void)env_or;
}

int gcmod_mkdir_p(const char *path)
{
    if (!path || !*path)
        return -1;
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof tmp)
        return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        if (mkdir(tmp, 0775) != 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0775) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

int gcmod_read_text(const char *path, char *buf, size_t cap)
{
    if (!path || !buf || cap == 0)
        return -1;
    buf[0] = 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = 0;
    return (int)got;
}

int gcmod_write_all(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    int rc = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            rc = -1;
            break;
        }
        if (n == 0) {
            rc = -1;
            break;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0)
        rc = -1;
    return rc;
}

int gcmod_touch(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    return close(fd);
}

int gcmod_unlink(const char *path)
{
    if (unlink(path) == 0 || errno == ENOENT)
        return 0;
    return -1;
}

void gcmod_log(const gcmod_paths_t *p, const char *component, const char *fmt, ...)
{
    char path[PATH_MAX], line[512];
    gcmod_path(path, sizeof path, p->run, GCMOD_FILE_LIVE_LOG);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 64 * 1024)
        unlink(path);
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", &tm);
    int off = snprintf(line, sizeof line, "%s %c %s[%d] ", ts, 'I',
                       component ? component : "gogglecam", (int)getpid());
    if (off < 0 || (size_t)off >= sizeof line)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + off, sizeof line - (size_t)off, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    size_t used = (size_t)off + (size_t)n;
    if (used >= sizeof line - 2)
        used = sizeof line - 2;
    line[used++] = '\n';
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, line, used);
        close(fd);
    }
}

int gcmod_status_pid(const char *status_path)
{
    char buf[1024];
    if (gcmod_read_text(status_path, buf, sizeof buf) < 0)
        return 0;
    tg_status s;
    tg_status_parse(buf, &s);
    if (!s.pid)
        s.pid = strtol(buf, NULL, 10);
    if (s.pid <= 1)
        return 0;
    if (tg_status_writer_alive(&s))
        return (int)s.pid;
    return 0;
}

int gcmod_sibling_bin(const char *name, char *out, size_t n)
{
    if (!name || !out || !n)
        return -1;
    char self[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len > 0) {
        self[len] = 0;
        char *slash = strrchr(self, '/');
        if (slash) {
            *slash = 0;
            char *base = slash + 1;
            /* flat /vendor/tg_gogglecam_<bin>: keep the prefix before this bin name */
            if (!strncmp(base, "tg_gogglecam_", 13)) {
                snprintf(out, n, "%s/tg_gogglecam_%s", self, name);
                if (access(out, X_OK) == 0)
                    return 0;
            }
            snprintf(out, n, "%s/%s", self, name);
            if (access(out, X_OK) == 0)
                return 0;
        }
    }
#ifdef TG_FLAT
    snprintf(out, n, "%s%s%s", TG_FLAT_PREFIX, "gogglecam_", name);
    if (access(out, X_OK) == 0)
        return 0;
#endif
    return -1;
}

int gcmod_ensure_live(const gcmod_paths_t *p)
{
    char status[PATH_MAX];
    gcmod_path(status, sizeof status, p->run, GCMOD_FILE_STATUS);
    if (gcmod_status_pid(status) > 0)
        return 0;
    char bin[PATH_MAX];
    if (gcmod_sibling_bin("live", bin, sizeof bin) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, STDIN_FILENO);
            dup2(nul, STDOUT_FILENO);
            dup2(nul, STDERR_FILENO);
            if (nul > 2)
                close(nul);
        }
        char *argv[] = { bin, NULL };
        execv(bin, argv);
        _exit(127);
    }
    /* Wait briefly for the child to write its status file. */
    for (int i = 0; i < 25; i++) {
        if (gcmod_status_pid(status) > 0)
            return 1;
        usleep(20000);
    }
    return 1;
}

int gcmod_status_field(const char *status, const char *key, char *out, size_t n)
{
    if (!status || !key || !out || !n)
        return -1;
    out[0] = 0;
    size_t klen = strlen(key);
    const char *p = status;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t len = strcspn(v, " \t\r\n");
            if (len >= n)
                len = n - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return 0;
        }
        p += strcspn(p, " \t\r\n"); /* the next one, on the same line or a later one */
    }
    return -1;
}
