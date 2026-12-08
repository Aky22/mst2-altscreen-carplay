/* THIS PROJECT: a black box for unexplained reboots.
 *
 * The 8 Dec 2026 drive had a full unit reset at about 11:22 UTC that nobody asked for. slog
 * and the hook log are in RAM and went with it; events.log only says that nothing was logged
 * for the last six minutes, which is also what an idle unit looks like. So SAL (the hook)
 * and the cockpit helper each overwrite one fixed-size record on flash every
 * BB_PERIOD_S seconds: wall time, uptime, pid, own CPU use, and a short state. The next SAL
 * start reads both and puts them in events.log, which tells "ran normally up to the reset"
 * from "stopped long before it", and shows whether either process was burning CPU.
 *
 * One pwrite at offset 0 of an existing file: no truncate, no rename, no allocation, so a
 * write cut short by the reset leaves at worst a mixed line, never a missing file. Written
 * only from our low-priority event-writer thread, never from SAL's or the video path. */
#ifndef ALT111_BLACKBOX_H
#define ALT111_BLACKBOX_H

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/procfs.h>

#define BB_PERIOD_S   10
#define BB_REC        192          /* bytes in a record, newline included */
#define BB_SAL        "/tsd/var/cpvc/blackbox-sal"
#define BB_HELPER     "/tsd/var/cpvc/blackbox-helper"

/* seconds since boot (QNX's CLOCK_MONOTONIC starts at boot) */
static inline unsigned long bb_uptime_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec;
}

/* CPU time this process has used, in ns; 0 if it cannot be read */
static inline uint64_t bb_cpu_ns(void)
{
    procfs_info info;
    int fd = open("/proc/self/as", O_RDONLY);
    if (fd < 0) return 0;
    memset(&info, 0, sizeof(info));
    if (devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0) != EOK) { close(fd); return 0; }
    close(fd);
    return (uint64_t)info.utime + (uint64_t)info.stime;
}

/* percent of one CPU used since the previous call with the same state; -1 the first time */
struct bb_cpu { uint64_t ns; struct timespec at; };
static inline int bb_cpu_pct(struct bb_cpu *s)
{
    struct timespec now;
    uint64_t ns = bb_cpu_ns(), wall;
    int pct = -1;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (s->ns && ns >= s->ns) {
        wall = (uint64_t)(now.tv_sec - s->at.tv_sec) * 1000000000ull
             + (uint64_t)(now.tv_nsec - s->at.tv_nsec);
        if (wall > 0) pct = (int)((ns - s->ns) * 100ull / wall);
    }
    s->ns = ns; s->at = now;
    return pct;
}

/* overwrite the record: "wall=<s> up=<s> pid=<n> <state>", padded to BB_REC */
static inline void bb_put(const char *path, const char *state)
{
    char rec[BB_REC];
    int n, fd;
    n = snprintf(rec, sizeof(rec), "wall=%ld up=%lu pid=%d %s",
                 (long)time(NULL), bb_uptime_s(), (int)getpid(), state);
    if (n < 0) return;
    if (n > BB_REC - 1) n = BB_REC - 1;
    memset(rec + n, ' ', (size_t)(BB_REC - 1 - n));
    rec[BB_REC - 1] = '\n';
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return;
    (void)pwrite(fd, rec, sizeof(rec), 0);
    close(fd);
}

/* the record as written, trailing padding removed; 0 if there is none */
static inline int bb_get(const char *path, char *buf, size_t n)
{
    ssize_t r;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || n < 2) { if (fd >= 0) close(fd); return 0; }
    r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0) return 0;
    buf[r] = '\0';
    while (r > 0 && (buf[r - 1] == ' ' || buf[r - 1] == '\n' || buf[r - 1] == '\0')) buf[--r] = '\0';
    return r > 0;
}

/* the "wall=" value of a record, 0 if absent */
static inline long bb_wall(const char *rec)
{
    const char *p = strstr(rec, "wall=");
    return p ? strtol(p + 5, NULL, 10) : 0;
}

#endif
