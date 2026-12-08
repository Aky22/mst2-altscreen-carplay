/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * alt111_cockpit: SAL's side of the cockpit. The picture itself is driven by a separate
 * process, cpvc111d (src/cpvc111d), fed through shared memory. See
 * include/alt111_cockpit_ipc.h for why and for the rules that keep SAL safe.
 *
 * gen2 calls the same five functions as before (vc111_feed, vc111_wants_data,
 * vc111_idle_tick, vc111_session_gone, vc111_map_gate). Which way they go is decided
 * once per SAL start:
 *
 *   helper   /tsd/lib/mibr/cpvc111d exists (the default once deployed): frames go to
 *            shared memory, the helper does the rest.
 *   inproc   MIBR_PERSIST_DIR/cockpit-inproc exists, or the helper binary is missing:
 *            the old behaviour, the sink running inside SAL.
 *
 * In helper mode nothing here waits on the helper. It is spawned from our own output
 * worker thread (never from one of SAL's), at most once per 30 s and 5 times per SAL
 * start; a helper whose heartbeat stops for 30 s is killed and replaced.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <devctl.h>
#include <sys/procfs.h>

#include "alt111_cockpit_ipc.h"
#include "alt111_blackbox.h"

#ifndef MIBR_PERSIST_DIR
#define MIBR_PERSIST_DIR "/tsd/var/cpvc/"
#endif
#define CK_INPROC_FILE  MIBR_PERSIST_DIR "cockpit-inproc"
#define CK_PRIO_FILE    MIBR_PERSIST_DIR "cockpit-helper-prio"

/* the sink (alt111_vc111.c) */
void sink_feed(const uint8_t *au, size_t n, unsigned nal_len_size,
               const uint8_t *avcc_cfg, size_t cfg_len, unsigned idr);
int  sink_wants_data(void);
void sink_idle_tick(void);
void sink_session_gone(void);
int  sink_map_gate_code(void);
const char *sink_gate_text(int code);
int  sink_configured(void);
void alt111_ask_keyframe(void);
void vc111_event(const char *fmt, ...) __attribute__((format(printf,1,2)));
/* libaltscreen111_gen2.c */
int  alt111_scaled_size(unsigned *w, unsigned *h);
void alt111_source_counters(unsigned long long *aus, unsigned long long *idrs,
                            unsigned long long *resyncs, unsigned long long *dropped);

extern char **environ;

enum { CK_UNDECIDED = 0, CK_INPROC = 1, CK_HELPER_MODE = 2, CK_BROKEN = 3 };
static volatile int ck_mode;
static pthread_once_t ck_once = PTHREAD_ONCE_INIT;
static struct ck_shm *ck;

static int ck_spawns;
static uint32_t ck_last_spawn_ms;
static uint32_t ck_healthy_since_ms;          /* 0 = not currently healthy */
static int ck_alive_cached;
static uint32_t ck_alive_checked_ms;
static volatile int ck_need_idr = 1;          /* a stream starts on a keyframe */
static unsigned long ck_dropped;

static uint32_t ck_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L));
}

static int ck_pid_exists(int pid)
{
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0 || errno != ESRCH;
}

/* Is pid a cpvc111d? Asked only before killing it: a pid the kernel has since given to
 * some other process must never be killed. The executable's name comes from
 * /proc/<pid>/as the way pidin gets it -- this unit has no /proc/<pid>/exefile, which is
 * what the first version read, so it never recognised its own helper. If the name
 * cannot be read, the answer is no. */
static int ck_pid_is_helper(int pid)
{
    struct { procfs_debuginfo info; char buf[256]; } name;
    char path[48];
    int fd, rc;
    if (!ck_pid_exists(pid)) return 0;
    snprintf(path, sizeof(path), "/proc/%d/as", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    memset(&name, 0, sizeof(name));
    rc = devctl(fd, DCMD_PROC_MAPDEBUG_BASE, &name, sizeof(name), 0);
    close(fd);
    if (rc != EOK) return 0;
    name.buf[sizeof(name.buf) - 1] = '\0';
    return strstr(name.info.path, "cpvc111d") != NULL;
}

/* Alive = its heartbeat is fresh. Only the helper writes that field, so a fresh one
 * proves a helper is running; the pid only has to still exist. */
static int ck_helper_fresh(uint32_t now)
{
    return ck->cons_pid > 0 && now - ck->cons_hb_ms < 5000u && ck_pid_exists(ck->cons_pid);
}

/* Create or adopt the shared memory. A layout from another build is reset -- and a
 * helper still attached to it is killed first, since it reads the old layout. */
static int ck_attach(void)
{
    struct stat st;
    void *m;
    int fd = shm_open(CK_SHM_NAME, O_RDWR | O_CREAT, 0666);
    if (fd < 0) { vc111_event("cockpit: shm_open failed: %s", strerror(errno)); return -1; }
    if (fstat(fd, &st) != 0) st.st_size = 0;
    if ((size_t)st.st_size != sizeof(struct ck_shm)) {
        if (st.st_size >= (off_t)(4 * sizeof(uint32_t) + 4 * sizeof(int32_t))) {
            /* an older layout: stop its helper before the memory changes under it */
            void *o = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
            if (o != MAP_FAILED) {
                const struct ck_shm *os = (const struct ck_shm *)o;
                if (os->magic == CK_MAGIC && ck_pid_is_helper(os->cons_pid)) {
                    vc111_event("cockpit: killing helper pid %d (shared memory of another build)",
                                (int)os->cons_pid);
                    (void)kill(os->cons_pid, SIGKILL);
                }
                munmap(o, (size_t)st.st_size);
            }
        }
        if (ftruncate(fd, (off_t)sizeof(struct ck_shm)) != 0) {
            vc111_event("cockpit: ftruncate failed: %s", strerror(errno));
            close(fd); return -1;
        }
    }
    m = mmap(NULL, sizeof(struct ck_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) { vc111_event("cockpit: mmap failed: %s", strerror(errno)); return -1; }
    ck = (struct ck_shm *)m;

    if (ck->magic != CK_MAGIC || ck->version != CK_VERSION || ck->size != sizeof(struct ck_shm)) {
        if (ck->magic == CK_MAGIC && ck_pid_is_helper(ck->cons_pid)) {
            vc111_event("cockpit: killing helper pid %d (layout version %u, want %u)",
                        (int)ck->cons_pid, ck->version, CK_VERSION);
            (void)kill(ck->cons_pid, SIGKILL);
        }
        ck->magic = 0;
        CK_BARRIER();
        memset((void *)ck, 0, offsetof(struct ck_shm, ring));
        if (sem_init(&ck->wake, 1, 0) != 0) {
            vc111_event("cockpit: sem_init failed: %s", strerror(errno));
            munmap(m, sizeof(struct ck_shm)); ck = NULL; return -1;
        }
        ck->version = CK_VERSION;
        ck->size = sizeof(struct ck_shm);
        CK_BARRIER();
        ck->magic = CK_MAGIC;
        vc111_event("cockpit: shared memory %s initialised (%u KB ring)",
                    CK_SHM_NAME, CK_RING / 1024u);
    } else if (ck_helper_fresh(ck_now_ms())) {
        /* SAL restarted while the helper kept running: carry on with it. */
        vc111_event("cockpit: helper pid %d still running from before; adopting it",
                    (int)ck->cons_pid);
    }
    ck->prod_pid = (int32_t)getpid();
    ck->prod_hb_ms = ck_now_ms();
    {
        unsigned w = 0, h = 0;
        if (alt111_scaled_size(&w, &h)) { ck->scale_w = w; ck->scale_h = h; }
        else { ck->scale_w = 0; ck->scale_h = 0; }
    }
    return 0;
}

static void ck_decide(void)
{
    if (access(CK_INPROC_FILE, F_OK) == 0) {
        vc111_event("cockpit: running inside SAL (" CK_INPROC_FILE " is present)");
        ck_mode = CK_INPROC;
        return;
    }
    if (access(CK_HELPER, X_OK) != 0) {
        vc111_event("cockpit: helper " CK_HELPER " not installed -> running inside SAL as before");
        ck_mode = CK_INPROC;
        return;
    }
    if (ck_attach() != 0) {
        /* Not falling back to inside SAL: that is the mode this exists to avoid. */
        vc111_event("cockpit: shared memory unavailable -> cockpit off for this SAL start");
        ck_mode = CK_BROKEN;
        return;
    }
    vc111_event("cockpit: driven by the helper process " CK_HELPER);
    CK_BARRIER();                              /* ck is set before the mode says so */
    ck_mode = CK_HELPER_MODE;
}

static int ck_mode_get(void)
{
    (void)pthread_once(&ck_once, ck_decide);
    return ck_mode;
}

/* Helper priority: SAL's own unless the file says otherwise. It was SAL's minus one, and
 * the 7 Dec drive showed what that costs: the helper's decoder messages run in mm-renderer
 * at the helper's priority, and with CarPlay up the CPU is busy at priority 10 -- the
 * decoder managed 3-10 frames a second instead of 20, overflowed every few seconds and
 * kept asking the phone for keyframes. At SAL's priority it competes as the in-SAL sink
 * always did; what keeps SAL safe is that nothing in SAL waits on the helper. */
static int ck_helper_prio(int *policy)
{
    struct sched_param sp;
    int pol = SCHED_RR, cur = 10, want;
    FILE *f;
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0) cur = sp.sched_priority;
    want = cur;
    f = fopen(CK_PRIO_FILE, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1 && v >= 1 && v <= 63) want = v;
        fclose(f);
    }
    *policy = pol;
    return want;
}

/* Clean start: no LD_PRELOAD (this library must not load into the helper), stdio on
 * /dev/null and no other descriptor of SAL's, its own process group, and no zombie:
 * SAL is never asked to reap it. */
static int ck_spawn(void)
{
    static char *envp[96];
    char *argv[2];
    int fd_map[3], nul, n = 0, i, pid, prio, policy;
    struct inheritance inh;
    struct sigaction sa;

    for (i = 0; environ && environ[i] && n < (int)(sizeof(envp) / sizeof(envp[0])) - 1; ++i)
        if (strncmp(environ[i], "LD_PRELOAD=", 11) != 0) envp[n++] = environ[i];
    envp[n] = NULL;

    nul = open("/dev/null", O_RDWR);
    if (nul < 0) { vc111_event("cockpit: /dev/null: %s", strerror(errno)); return -1; }
    fd_map[0] = fd_map[1] = fd_map[2] = nul;

    prio = ck_helper_prio(&policy);
    memset(&inh, 0, sizeof(inh));
    inh.flags = SPAWN_SETGROUP | SPAWN_EXPLICIT_SCHED | SPAWN_NOZOMBIE |
                SPAWN_SETSIGDEF | SPAWN_SETSIGMASK;
    inh.pgroup = SPAWN_NEWPGROUP;
    sigemptyset(&inh.sigmask);                 /* not whatever our worker thread blocks */
    sigemptyset(&inh.sigdefault);              /* whatever SAL ignores, the helper does not */
    sigaddset(&inh.sigdefault, SIGHUP);
    sigaddset(&inh.sigdefault, SIGINT);
    sigaddset(&inh.sigdefault, SIGTERM);
    sigaddset(&inh.sigdefault, SIGCHLD);
    sigaddset(&inh.sigdefault, SIGALRM);
    sigaddset(&inh.sigdefault, SIGUSR1);
    sigaddset(&inh.sigdefault, SIGUSR2);
    inh.policy = policy;
    inh.param.sched_priority = prio;

    argv[0] = "cpvc111d"; argv[1] = NULL;
    pid = spawn(CK_HELPER, 3, fd_map, &inh, argv, envp);
    close(nul);

    memset(&sa, 0, sizeof(sa));
    (void)sigaction(SIGCHLD, NULL, &sa);
    if (pid < 0) {
        vc111_event("cockpit: spawning " CK_HELPER " failed: %s", strerror(errno));
        return -1;
    }
    vc111_event("cockpit: helper started, pid %d, priority %d (SAL's SIGCHLD handling: %s)",
                pid, prio, sa.sa_handler == SIG_DFL ? "default" :
                           sa.sa_handler == SIG_IGN ? "ignored" : "own handler");
    return pid;
}

/* About once a second, from our own threads only: heartbeat, counters, and keeping a
 * helper running. Returns whether one is up. */
static int ck_maintain(void)
{
    uint32_t now = ck_now_ms();
    int pid;

    if (now - ck_alive_checked_ms < 1000u && ck_alive_checked_ms) return ck_alive_cached;
    ck_alive_checked_ms = now;

    ck->prod_pid = (int32_t)getpid();
    ck->prod_hb_ms = now;
    {
        unsigned long long v[4] = { 0, 0, 0, 0 };
        int i;
        alt111_source_counters(&v[0], &v[1], &v[2], &v[3]);
        ck->cnt_seq = ck->cnt_seq + 1u;
        CK_BARRIER();
        for (i = 0; i < 4; ++i) {
            ck->cnt[2 * i] = (uint32_t)v[i];
            ck->cnt[2 * i + 1] = (uint32_t)(v[i] >> 32);
        }
        CK_BARRIER();
        ck->cnt_seq = ck->cnt_seq + 1u;
    }

    pid = ck->cons_pid;
    if (ck_pid_exists(pid)) {
        uint32_t quiet = now - ck->cons_hb_ms;
        if (quiet < 5000u) {
            /* Ten healthy minutes earn the start budget back: a drive is long, and five
             * helper deaths spread over it should not switch the cockpit off for good. */
            if (!ck_healthy_since_ms) ck_healthy_since_ms = now ? now : 1u;
            else if (ck_spawns && now - ck_healthy_since_ms >= 600000u) {
                ck_spawns = 0;
                vc111_event("cockpit: helper healthy for 10 minutes; start budget reset");
            }
            ck_alive_cached = 1;
            return 1;
        }
        ck_healthy_since_ms = 0;
        ck_alive_cached = 0;
        if (quiet >= 30000u) {
            if (ck_pid_is_helper(pid)) {
                vc111_event("cockpit: helper pid %d silent for %u s -> killing it", pid, quiet / 1000u);
                (void)kill(pid, SIGKILL);
            } else {
                vc111_event("cockpit: pid %d silent for %u s and not recognisable as the "
                            "helper -> forgetting it, not killing it", pid, quiet / 1000u);
            }
            ck->cons_pid = 0;                  /* a helper that wakes up again exits */
        }
        return 0;
    }
    ck_alive_cached = 0;
    ck_healthy_since_ms = 0;
    if (!sink_configured()) return 0;          /* nothing to drive: no helper needed */
    if (ck_spawns >= 5) return 0;
    if (ck_spawns && now - ck_last_spawn_ms < 30000u) return 0;
    if (pid > 0) vc111_event("cockpit: helper pid %d is gone", pid);
    ck->cons_pid = 0;
    ck_last_spawn_ms = now;
    if (++ck_spawns == 5)
        vc111_event("cockpit: last helper start for this SAL start (5 of 5)");
    (void)ck_spawn();
    return 0;                                  /* alive once its first heartbeat is in */
}

/* ---- the five functions gen2 calls ---------------------------------------- */

void vc111_feed(const uint8_t *au, size_t n, unsigned nal_len_size,
                const uint8_t *avcc_cfg, size_t cfg_len, unsigned idr)
{
    static uint32_t last_ask, ask_gap = 1500u, last_line;
    int mode = ck_mode_get();
    uint32_t now;

    if (mode == CK_INPROC) { sink_feed(au, n, nal_len_size, avcc_cfg, cfg_len, idr); return; }
    if (mode != CK_HELPER_MODE || !au || !n) return;
    if (!ck_maintain() || ck->sink_state < 0) { ck_need_idr = 1; return; }
    if (cfg_len > CK_CFG_MAX) cfg_len = 0;

    now = ck_now_ms();
    if (ck_need_idr && !idr) {
        /* Waiting for a keyframe. Keep asking, but back off (1.5 s doubling to 12 s):
         * each answer is a burst on the USB link, and if the helper is starved for CPU
         * the next one would only be dropped too. */
        ++ck_dropped;
        if (now - last_ask >= ask_gap) {
            last_ask = now;
            alt111_ask_keyframe();
            if (ask_gap < 12000u) ask_gap *= 2u;
            if (now - last_line >= 10000u) {
                last_line = now;
                vc111_event("cockpit: waiting for a keyframe, asked again (frames dropped so far: %lu)",
                            ck_dropped);
            }
        }
        return;
    }
    if (ck_ring_put(ck, avcc_cfg, (uint16_t)cfg_len, au, (uint32_t)n, nal_len_size, idr)) {
        if (idr) { ck_need_idr = 0; ask_gap = 1500u; }
        (void)sem_post(&ck->wake);
        return;
    }
    /* No room: the helper is behind. Drop and restart on a keyframe. */
    ++ck_dropped;
    ck->ring_drops = ck->ring_drops + 1u;
    if (!ck_need_idr) {
        ck_need_idr = 1;
        if (now - last_ask >= 1000u) { last_ask = now; alt111_ask_keyframe(); }
        if (now - last_line >= 10000u) {
            last_line = now;
            vc111_event("cockpit: helper behind, shared ring full -> frame dropped, keyframe "
                        "requested (dropped so far: %lu)", ck_dropped);
        }
    }
}

int vc111_wants_data(void)
{
    static unsigned tick;
    static int cached;
    int mode = ck_mode_get();
    if (mode == CK_INPROC) return sink_wants_data();
    if (mode != CK_HELPER_MODE) return 0;
    if ((tick++ & 0x7f) == 0) cached = sink_configured();
    return cached && ck_alive_cached && ck->sink_state >= 0;
}

void vc111_idle_tick(void)
{
    int mode = ck_mode_get();
    if (mode == CK_INPROC) { sink_idle_tick(); return; }
    if (mode == CK_HELPER_MODE) (void)ck_maintain();
}

/* From SAL's teardown hook, i.e. on one of SAL's own threads: a counter and a post,
 * nothing that can wait. Before the mode is decided nothing has been fed, so there is
 * nothing to tear down. */
void vc111_session_gone(void)
{
    int mode = ck_mode;
    if (mode == CK_INPROC) { sink_session_gone(); return; }
    if (mode != CK_HELPER_MODE || !ck) return;
    ck_need_idr = 1;
    (void)__sync_fetch_and_add(&ck->gone_seq, 1u);
    (void)sem_post(&ck->wake);
}

const char *vc111_map_gate(void)
{
    int mode = ck_mode_get();
    if (mode == CK_INPROC) return sink_gate_text(sink_map_gate_code());
    if (mode != CK_HELPER_MODE || !ck_alive_cached) return sink_gate_text(-1);
    return sink_gate_text(ck->gate);
}

/* ---- black box (alt111_blackbox.h) ---------------------------------------------------- */

const char *alt111_bb_path(void) { return BB_SAL; }

/* SAL's record: its CPU use and what it knows of the helper */
void alt111_bb_state(char *buf, size_t n)
{
    static struct bb_cpu cpu;
    int pct = bb_cpu_pct(&cpu);
    if (ck)
        snprintf(buf, n, "sal cpu=%d%% mode=%d helper=%d hb_age=%lums sink=%d gate=%d drops=%lu",
                 pct, (int)ck_mode, (int)ck->cons_pid,
                 (unsigned long)(ck_now_ms() - ck->cons_hb_ms), (int)ck->sink_state,
                 (int)ck->gate, ck_dropped);
    else
        snprintf(buf, n, "sal cpu=%d%% mode=%d", pct, (int)ck_mode);
}

/* Once per SAL start: what the last records say. A record from before this boot with a
 * small gap means both were running normally until the unit reset; a gap of minutes means
 * they had stopped writing (hung, or the unit was idle) long before. */
static void bb_report(const char *path, const char *who)
{
    char rec[BB_REC + 1];
    long wall, now = (long)time(NULL), boot = now - (long)bb_uptime_s();
    if (!bb_get(path, rec, sizeof(rec))) return;
    wall = bb_wall(rec);
    if (wall && wall < boot)
        vc111_event("black box: %s, last record %ld s before this boot (boot at %ld): %s",
                    who, boot - wall, boot, rec);
    else
        vc111_event("black box: %s, last record %ld s before this SAL start, same boot: %s",
                    who, wall ? now - wall : -1L, rec);
}

void alt111_bb_begin(void)
{
    bb_report(BB_SAL, "SAL");
    bb_report(BB_HELPER, "helper");
}
