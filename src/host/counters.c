/*
 * counters.c - call counts for a measuring lift (HT2_COUNT, scripts/run_lift.py).
 *
 * A lift with HT2_COUNT=VA,VA,... wraps each listed function: its wrapper
 * calls ht2_count_enter on the way in and ht2_count_leave with eax on the
 * way out. Here they become per-function counts of calls, of non-zero
 * returns (a "hit" for the scene tree's query methods), and of calls made
 * from outside every counted function (top-level calls).
 *
 * Frames are counted at IDirectDrawSurface7::Flip (src/shims/ddraw7.c).
 * Every HT2_COUNT_EVERY seconds (5) a thread prints the counts of that
 * interval per frame. A build whose lift counted nothing never starts it.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define MAX_COUNTED 128

static struct {
    uint32_t va;
    uint64_t calls, hits, top;
} g_c[MAX_COUNTED], g_prev[MAX_COUNTED];
static unsigned g_n;
static unsigned g_depth;        /* counted functions on the stack (main thread) */
static int g_started;
static volatile uint64_t g_frames, g_prev_frames;

void ht2_count_frame(void) { g_frames++; }

static void *reporter(void *arg) {
    (void)arg;
    double every = getenv("HT2_COUNT_EVERY") ? atof(getenv("HT2_COUNT_EVERY")) : 5.0;
    struct timespec ts = { (time_t)every, (long)((every - (time_t)every) * 1e9) };
    for (;;) {
        nanosleep(&ts, NULL);
        unsigned n = g_n;
        uint64_t frames = g_frames - g_prev_frames;
        g_prev_frames += frames;
        fprintf(stderr, "[count] %llu frames in %.0f s; per frame: calls hits(eax!=0) top-level\n",
                (unsigned long long)frames, every);
        for (unsigned i = 0; i < n; i++) {
            uint64_t c = g_c[i].calls - g_prev[i].calls;
            uint64_t h = g_c[i].hits - g_prev[i].hits;
            uint64_t t = g_c[i].top - g_prev[i].top;
            if (c && frames)
                fprintf(stderr, "[count]   sub_%08X %10.1f %10.1f %8.1f\n", g_c[i].va,
                        (double)c / frames, (double)h / frames, (double)t / frames);
            g_prev[i] = g_c[i];
        }
    }
    return NULL;
}

void ht2_count_enter(unsigned idx, uint32_t va) {
    if (idx >= MAX_COUNTED) return;
    if (!g_started) {
        g_started = 1;
        pthread_t th;
        if (pthread_create(&th, NULL, reporter, NULL) == 0) pthread_detach(th);
    }
    if (idx >= g_n) g_n = idx + 1;
    g_c[idx].va = va;
    g_c[idx].calls++;
    if (g_depth == 0) g_c[idx].top++;
    g_depth++;
}

void ht2_count_leave(unsigned idx, uint32_t eax) {
    if (idx >= MAX_COUNTED) return;
    if (g_depth) g_depth--;
    if (eax) g_c[idx].hits++;
}
