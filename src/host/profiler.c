/*
 * profiler.c - a sampling profiler built into ht2, for the handhelds.
 *
 *   HT2_PROFILE=FILE            write the samples to FILE (relative: to the
 *                               directory ht2 was started in)
 *   HT2_PROFILE_DELAY=SECONDS   start sampling this long after launch (60)
 *   HT2_PROFILE_SECONDS=SECONDS sample for this long, then write FILE (30)
 *   HT2_PROFILE_HZ=N            samples per second of each thread's CPU (1000)
 *
 * The PortMaster distros ship no perf, and gdb sampling is far too slow on a
 * Cortex-A35, so this does what perf would: every thread alive when sampling
 * starts gets a timer on its own CPU clock, and each tick records where it
 * was. A thread is only sampled while it runs, so the counts are CPU time,
 * and a thread asleep in a wait is never interrupted. Each sample keeps the
 * PC, the link register on aarch64 (the caller, when the PC is in a leaf such
 * as a libc or driver routine), and g_cur_func, the lifted guest function the
 * thread was in when it last entered one: that names the game code behind a
 * shim or a memcpy.
 *
 * FILE is text, written by a helper thread when the time is up, so it does
 * not depend on how the game exits. scripts/profile_report.py turns it into
 * tables against the unstripped binary of the same build.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "profiler.h"

extern uint32_t g_cur_func;

#define MAX_SAMPLES (1u << 20)
#define MAX_THREADS 64

typedef struct { uintptr_t pc, lr; uint32_t cur; int32_t tid; } sample_t;

static sample_t *g_samples;
static volatile uint32_t g_nsamples;
static volatile sig_atomic_t g_sampling;
static char g_path[PATH_MAX];

static void on_sigprof(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    if (!g_sampling) return;
    uint32_t i = __atomic_fetch_add(&g_nsamples, 1, __ATOMIC_RELAXED);
    if (i >= MAX_SAMPLES) return;
    ucontext_t *uc = ctx;
    sample_t *s = &g_samples[i];
#if defined(__aarch64__)
    s->pc = (uintptr_t)uc->uc_mcontext.pc;
    s->lr = (uintptr_t)uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
    s->pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    s->lr = 0;
#elif defined(__i386__)
    s->pc = (uintptr_t)uc->uc_mcontext.gregs[REG_EIP];
    s->lr = 0;
#else
    s->pc = 0; s->lr = 0;
#endif
    s->cur = g_cur_func;
    s->tid = (int32_t)syscall(SYS_gettid);
}

/* The kernel's per-thread CPU clock id for any thread of this process
 * (MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED)): pthread_getcpuclockid would
 * need a pthread_t, and the SDL, GL and driver threads are not ours. */
static clockid_t thread_cpu_clock(pid_t tid) {
    return (clockid_t)((~(unsigned)tid << 3) | 6);
}

static struct { pid_t tid; timer_t timer; char name[32]; } g_thr[MAX_THREADS];
static int g_nthr;

static void arm_threads(long hz) {
    pid_t self = (pid_t)syscall(SYS_gettid);
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_nthr < MAX_THREADS) {
        pid_t tid = (pid_t)atoi(e->d_name);
        if (tid <= 0 || tid == self) continue;
        struct sigevent sev = {0};
        sev.sigev_notify = SIGEV_THREAD_ID;
        sev.sigev_signo = SIGPROF;
        sev._sigev_un._tid = tid;
        timer_t t;
        if (timer_create(thread_cpu_clock(tid), &sev, &t) != 0) continue;
        long ns = 1000000000L / hz;
        struct itimerspec its = { { ns / 1000000000L, ns % 1000000000L },
                                  { ns / 1000000000L, ns % 1000000000L } };
        timer_settime(t, 0, &its, NULL);
        g_thr[g_nthr].tid = tid;
        g_thr[g_nthr].timer = t;
        char p[64];
        snprintf(p, sizeof p, "/proc/self/task/%d/comm", (int)tid);
        FILE *f = fopen(p, "r");
        if (f) {
            if (fgets(g_thr[g_nthr].name, sizeof g_thr[g_nthr].name, f))
                g_thr[g_nthr].name[strcspn(g_thr[g_nthr].name, "\n")] = 0;
            fclose(f);
        }
        g_nthr++;
    }
    closedir(d);
}

static void sleep_s(double s) {
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* One address as "module+offset": the module's base is what nm's addresses
 * (a PIE, a shared library) are relative to. */
static void put_addr(FILE *f, uintptr_t a) {
    Dl_info di;
    if (a && dladdr((void *)a, &di) && di.dli_fname) {
        const char *b = strrchr(di.dli_fname, '/');
        fprintf(f, " %s+0x%lx", b ? b + 1 : di.dli_fname,
                (unsigned long)(a - (uintptr_t)di.dli_fbase));
    } else {
        fprintf(f, " ?+0x%lx", (unsigned long)a);
    }
}

static void *profiler_thread(void *arg) {
    (void)arg;
    double delay = getenv("HT2_PROFILE_DELAY") ? atof(getenv("HT2_PROFILE_DELAY")) : 60.0;
    double secs = getenv("HT2_PROFILE_SECONDS") ? atof(getenv("HT2_PROFILE_SECONDS")) : 30.0;
    long hz = getenv("HT2_PROFILE_HZ") ? atol(getenv("HT2_PROFILE_HZ")) : 1000;
    if (hz <= 0) hz = 1000;

    sleep_s(delay);
    fprintf(stderr, "[profile] sampling for %.0f s at %ld Hz\n", secs, hz);
    g_sampling = 1;
    arm_threads(hz);
    sleep_s(secs);
    g_sampling = 0;
    for (int i = 0; i < g_nthr; i++) timer_delete(g_thr[i].timer);

    uint32_t n = g_nsamples < MAX_SAMPLES ? g_nsamples : MAX_SAMPLES;
    FILE *f = fopen(g_path, "w");
    if (!f) { fprintf(stderr, "[profile] %s: %s\n", g_path, strerror(errno)); return NULL; }
    fprintf(f, "# ht2 profile: %u samples, %.0f s, %ld Hz\n", n, secs, hz);
    fprintf(f, "pid %d\n", (int)getpid());
    for (int i = 0; i < g_nthr; i++) fprintf(f, "thread %d %s\n", (int)g_thr[i].tid, g_thr[i].name);
    for (uint32_t i = 0; i < n; i++) {
        sample_t *s = &g_samples[i];
        fprintf(f, "s %d %08X", (int)s->tid, s->cur);
        put_addr(f, s->pc);
        put_addr(f, s->lr);
        fputc('\n', f);
    }
    fclose(f);
    fprintf(stderr, "[profile] wrote %u samples to %s\n", n, g_path);
    return NULL;
}

void ht2_profiler_start(void) {
    const char *path = getenv("HT2_PROFILE");
    if (!path || !*path) return;
    if (path[0] == '/' || !getcwd(g_path, sizeof g_path))
        snprintf(g_path, sizeof g_path, "%s", path);
    else
        snprintf(g_path + strlen(g_path), sizeof g_path - strlen(g_path), "/%s", path);

    g_samples = calloc(MAX_SAMPLES, sizeof *g_samples);
    if (!g_samples) return;
    struct sigaction sa = {0};
    sa.sa_sigaction = on_sigprof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);

    /* The helper thread itself is never sampled: it only sleeps and writes. */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGPROF);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    pthread_t th;
    if (pthread_create(&th, NULL, profiler_thread, NULL) == 0) pthread_detach(th);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}
