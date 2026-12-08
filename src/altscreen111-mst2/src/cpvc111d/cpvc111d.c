/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cpvc111d: the cockpit helper process. Drives the cockpit picture (mm-renderer context,
 * decoder pushes, watchdog, splash, USB-stick logging -- all of alt111_vc111.c) outside
 * SAL, from the frames SAL hands over in shared memory. See
 * include/alt111_cockpit_ipc.h.
 *
 * Started by the hook inside SAL (alt111_cockpit.c), one step below SAL's priority. If it
 * stalls or dies, the cockpit freezes or falls back to the built-in map; SAL and the
 * CarPlay session carry on. It outlives a SAL restart and is adopted by the next SAL.
 *
 * Main thread: wait on the semaphore (1 s at most), hand each record to the sink's own
 * queue, publish a heartbeat and the sink's state. The sink's decoder thread does the
 * slow part, so the ring empties even while a push blocks.
 */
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
#include <sys/mman.h>
#include <sys/stat.h>

#include "alt111_cockpit_ipc.h"
#include "alt111_blackbox.h"

/* the sink (alt111_vc111.c) */
void sink_feed(const uint8_t *au, size_t n, unsigned nal_len_size,
               const uint8_t *avcc_cfg, size_t cfg_len, unsigned idr);
void sink_idle_tick(void);
void sink_session_gone(void);
int  sink_map_gate_code(void);
int  sink_state(void);
void vc111_event(const char *fmt, ...) __attribute__((format(printf,1,2)));
extern const char *alt111_log_tag;

static struct ck_shm *ck;

/* ---- what alt111_vc111.c expects from libaltscreen111_gen2.c --------------- */

/* Not SAL, but a process of our own that never forks: the sink's threads (event writer,
 * decoder, log shipper) are fine here. */
int alt111_in_sal(void) { return 1; }

/* Threads inherit the helper's priority, which SAL chose when it started us. */
pthread_attr_t *alt111_low_attr(void) { return NULL; }

int alt111_scaled_size(unsigned *w, unsigned *h)
{
    if (!ck || !w || !h || !ck->scale_w || !ck->scale_h) return 0;
    *w = ck->scale_w; *h = ck->scale_h;
    return 1;
}

void alt111_source_counters(unsigned long long *aus, unsigned long long *idrs,
                            unsigned long long *resyncs, unsigned long long *dropped)
{
    unsigned long long v[4] = { 0, 0, 0, 0 };
    int tries, i;
    for (tries = 0; ck && tries < 4; ++tries) {
        uint32_t s0 = ck->cnt_seq;
        CK_BARRIER();
        for (i = 0; i < 4; ++i)
            v[i] = (unsigned long long)ck->cnt[2 * i] |
                   ((unsigned long long)ck->cnt[2 * i + 1] << 32);
        CK_BARRIER();
        if (!(s0 & 1u) && s0 == ck->cnt_seq) break;
    }
    if (aus) *aus = v[0];
    if (idrs) *idrs = v[1];
    if (resyncs) *resyncs = v[2];
    if (dropped) *dropped = v[3];
}

/* -------------------------------------------------------------------------- */

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L));
}

static int pid_alive(int pid)
{
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0 || errno != ESRCH;
}

/* Another helper running: its pid still exists and its heartbeat is fresh. (This unit has
 * no /proc/<pid>/exefile, so the executable cannot be read cheaply; the heartbeat is
 * proof enough, since only a helper writes it.) */
static int other_helper(int pid)
{
    if (pid <= 0 || pid == (int)getpid() || !pid_alive(pid)) return 0;
    return now_ms() - ck->cons_hb_ms < 3000u;
}

/* Once a second, on a thread of its own: the work that may be slow (the dpy-6 dump read
 * behind the map gate, starting the log shipper) must not hold up the main loop, whose
 * heartbeat is what tells SAL the helper is alive. */
static volatile int sal_gone_req;
static volatile unsigned long fed;

static void *status_thread(void *arg)
{
    int said = 0;
    (void)arg;
    for (;;) {
        /* One helper only. SAL clears our pid when it gave up on us (silent for 30 s);
         * another helper writes its own when it takes over. Ours again, or exit. */
        {
            int32_t owner = ck->cons_pid;
            if (owner == 0) {
                ck->cons_pid = (int32_t)getpid();
                vc111_event("pid %d: SAL had given up on us; carrying on", (int)getpid());
            } else if (owner != (int32_t)getpid()) {
                vc111_event("pid %d: helper pid %d has taken over; exiting",
                            (int)getpid(), (int)owner);
                _exit(0);
            }
        }
        sink_idle_tick();
        ck->sink_state = sink_state();
        ck->gate = sink_map_gate_code();
        /* SAL gone (crashed or restarting): the end of the session, once. The main loop
         * does the work, since only it may move the tail. The next SAL adopts us. */
        if (!pid_alive(ck->prod_pid)) {
            if (!said) {
                said = 1;
                vc111_event("SAL pid %d is gone; treating it as the end of the session",
                            (int)ck->prod_pid);
                sal_gone_req = 1;
                (void)sem_post(&ck->wake);
            }
        } else if (said) {
            said = 0;
            vc111_event("SAL pid %d attached (%lu frames handled so far)",
                        (int)ck->prod_pid, fed);
        }
        sleep(1);
    }
    return NULL;
}

/* ---- black box (alt111_blackbox.h) ---------------------------------------------------- */

void alt111_bb_begin(void) { }          /* SAL reports both records at its start */
const char *alt111_bb_path(void) { return BB_HELPER; }

void alt111_bb_state(char *buf, size_t n)
{
    static struct bb_cpu cpu;
    snprintf(buf, n, "helper cpu=%d%% fed=%lu sink=%d gate=%d sal=%d sal_alive=%d",
             bb_cpu_pct(&cpu), fed, (int)ck->sink_state, (int)ck->gate,
             (int)ck->prod_pid, pid_alive(ck->prod_pid));
}

/* CPU guard. We run at SAL's priority, so a busy loop of ours would take the CPU from
 * everything below it -- HMI, navigation -- and the 180 s application watchdog resets the
 * whole unit. Our real work (decode, composition) happens in mm-renderer and screen, so
 * this process should need little CPU. If it uses GUARD_PCT of a CPU for GUARD_S seconds
 * running, log it and exit: a frozen cockpit is better than a reset unit, and SAL starts
 * a fresh helper within its spawn limits. A thread of its own, so a blocked Screen call on
 * the status thread cannot stop it; same priority, so round-robin gives it its turn. */
#define GUARD_PCT 85
#define GUARD_S   10

static void *cpu_guard(void *arg)
{
    struct bb_cpu c;
    int hot = 0, worst = 0, sum = 0, n = 0;
    unsigned long fed_at_minute = 0;
    (void)arg;
    memset(&c, 0, sizeof(c));
    (void)bb_cpu_pct(&c);
    for (;;) {
        int pct;
        sleep(1);
        pct = bb_cpu_pct(&c);
        if (pct < 0) continue;
        if (pct > worst) worst = pct;
        sum += pct; ++n;
        hot = pct >= GUARD_PCT ? hot + 1 : 0;
        if (hot >= GUARD_S) {
            char st[BB_REC];
            snprintf(st, sizeof(st), "helper EXITED by CPU guard: %d%% for %d s, fed=%lu",
                     pct, hot, fed);
            bb_put(BB_HELPER, st);
            vc111_event("CPU guard: %d%% of a CPU for %d s running; exiting so the rest of "
                        "the unit keeps its CPU", pct, hot);
            sleep(2);                    /* let the event writer put that line on flash */
            _exit(5);
        }
        if (n >= 60) {                   /* a baseline, while there is video */
            if (fed != fed_at_minute)
                vc111_event("cpu: %d%% average, %d%% worst second over the last minute",
                            sum / n, worst);
            fed_at_minute = fed;
            worst = sum = n = 0;
        }
    }
    return NULL;
}

int main(void)
{
    struct sched_param sp;
    pthread_t st;
    int fd, policy = 0, corrupt = 0;
    uint32_t last_gone;
    void *m;

    alt111_log_tag = "cpvc111d: ";
    signal(SIGPIPE, SIG_IGN);

    fd = shm_open(CK_SHM_NAME, O_RDWR, 0);
    if (fd < 0) { vc111_event("no shared memory %s: %s; exiting", CK_SHM_NAME, strerror(errno)); return 2; }
    m = mmap(NULL, sizeof(struct ck_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) { vc111_event("mmap failed: %s; exiting", strerror(errno)); return 2; }
    ck = (struct ck_shm *)m;
    if (ck->magic != CK_MAGIC || ck->version != CK_VERSION || ck->size != sizeof(struct ck_shm)) {
        vc111_event("shared memory has another layout (version %u, want %u); exiting",
                    ck->version, CK_VERSION);
        return 2;
    }
    if (other_helper(ck->cons_pid)) {
        vc111_event("helper pid %d already running; exiting", (int)ck->cons_pid);
        return 3;
    }
    /* Order matters. Everything stale is dropped first; the heartbeat goes in before the
     * pid, because SAL reading our pid next to the previous helper's old heartbeat would
     * take us for a hung helper and kill us. */
    ck->tail = ck->head;                       /* whatever is queued is stale */
    last_gone = ck->gone_seq;
    ck->sink_state = sink_state();
    ck->gate = CK_GATE_NOT_RUNNING;
    CK_BARRIER();
    ck->cons_hb_ms = now_ms();
    CK_BARRIER();
    ck->cons_pid = (int32_t)getpid();

    memset(&sp, 0, sizeof(sp));
    (void)pthread_getschedparam(pthread_self(), &policy, &sp);
    vc111_event("started, pid %d, priority %d, SAL pid %d", (int)getpid(),
                sp.sched_priority, (int)ck->prod_pid);
    if (pthread_create(&st, NULL, status_thread, NULL) == 0) pthread_detach(st);
    else vc111_event("status thread could not start");
    if (pthread_create(&st, NULL, cpu_guard, NULL) == 0) pthread_detach(st);
    else vc111_event("CPU guard thread could not start");

    for (;;) {
        struct timespec until;
        const struct ck_rec *r;
        uint32_t g;

        /* monotonic: a wall-clock step must not stretch the wait (and stop the heartbeat) */
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += 1;
        (void)sem_timedwait_monotonic(&ck->wake, &until);

        if (ck->magic != CK_MAGIC) {           /* SAL reset the memory under us */
            vc111_event("shared memory reset; exiting");
            return 4;
        }
        ck->cons_hb_ms = now_ms();

        g = ck->gone_seq;
        if (g != last_gone || sal_gone_req) {
            last_gone = g;
            sal_gone_req = 0;
            ck->tail = ck->head;               /* the rest belongs to the old session */
            sink_session_gone();
        }

        while ((r = ck_ring_peek(ck, &corrupt)) != NULL) {
            const uint8_t *cfg = (const uint8_t *)(r + 1);
            sink_feed(cfg + r->cfg_len, r->au_len, r->nal_len_size,
                      r->cfg_len ? cfg : NULL, r->cfg_len, r->idr);
            ck_ring_done(ck, r);
            fed = fed + 1;
        }
        if (corrupt) {
            vc111_event("discarded the shared ring: a record made no sense (%d so far)", corrupt);
            corrupt = 0;
        }
    }
    return 0;
}
