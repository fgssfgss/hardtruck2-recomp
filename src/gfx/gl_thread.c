#define _GNU_SOURCE /* pthread_setname_np -- must precede all system headers, same precedent as kernel32.c/audio_mixer.c/activity_sampler.c's own top-of-file comment */

#include "gl_thread.h"

#include <SDL.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>

/* See gl_thread.h's own comment for the full design. This is a real
   pthread doing real synchronous C-call dispatch -- the same proven
   pattern this project already uses elsewhere for a dedicated background
   thread under box86 (platform/activity_sampler.c's sampler thread,
   kernel32.c's CreateThread itself), not a new box86 risk. */

static SDL_Window *g_window = NULL;
static SDL_GLContext g_context = NULL;
static pthread_t g_thread;
static volatile int g_started = 0;

/* hardtruck2-recomp: a FIFO of jobs, not a single slot. The single slot
   (LongRoad2's design) let at most one job be in flight: a post waited for
   the previous job to finish, and a call waited for its own. So the game
   thread could never get more than one job ahead, and every synchronous
   call after EndScene waited for the whole scene to be replayed. On a
   Mali-G31 that was 40 of a 103 ms race frame spent waiting.

   Now the game thread queues work (gl_thread_post, gl_thread_post_copy)
   and runs on while the GL thread drains the queue in order. A job's
   sequence number says when it is done (gl_thread_wait_seq); a call is a
   post plus a wait for its own number, so FIFO order still makes it see
   everything queued before it. A full queue makes the poster wait: that,
   and the waits for a frame or a command-buffer slot, are the
   backpressure. */
#define GL_QUEUE_LEN 512u          /* power of two */
#define GL_JOB_INLINE 160u         /* bytes of argument a job can carry */

typedef struct {
    void (*fn)(void *arg);
    void *arg;                     /* points into inline[] for post_copy */
    _Alignas(16) unsigned char inline_args[GL_JOB_INLINE];
} gl_job_t;

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_request_cond = PTHREAD_COND_INITIALIZER;  /* queue went non-empty */
static pthread_cond_t g_done_cond = PTHREAD_COND_INITIALIZER;     /* a job finished: broadcast */
static gl_job_t g_queue[GL_QUEUE_LEN];
static unsigned long long g_submitted = 0;  /* jobs queued so far; job N has seq N (from 1) */
static unsigned long long g_completed = 0;  /* jobs finished; FIFO, so every seq <= this is done */
static int g_shutdown_requested = 0;

/* How long callers were blocked on this thread, for LONGROAD2_PERF_TRACE
   (gl_thread_perf_take). Updated under g_mutex. [0] gl_thread_call (its
   own job included), [1] gl_thread_wait_idle and gl_thread_wait_seq,
   [2] a post that found the queue full. On a fast GPU these are near
   zero; on a slow one they are the time the game thread is not running
   the game. */
static double g_wait_ms[GL_WAIT_KINDS];
static long g_wait_n[GL_WAIT_KINDS];
/* The GL thread's own time: running jobs, and inside them swapping and
   pacing (gl_thread_perf_note). Only the GL thread writes these; the take
   reads them under g_mutex, so a frame's numbers may spill into the next. */
static double g_gl_ms[GL_PERF_KINDS];
/* Which functions the calls ran, per frame: the ones that still make the
   game thread wait (render.c/d3d7.c trampolines; addresses, for the
   unstripped binary). */
#define GL_CALL_FNS 6
static void *g_call_fn[GL_CALL_FNS];
static long g_call_fn_n[GL_CALL_FNS];

static double gl_wait_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void gl_thread_perf_note(int kind, double ms)
{
    g_gl_ms[kind] += ms;
}

void gl_thread_perf_take(gl_thread_perf_t *out)
{
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < GL_WAIT_KINDS; i++) {
        out->wait_ms[i] = g_wait_ms[i]; out->wait_n[i] = g_wait_n[i];
        g_wait_ms[i] = 0.0; g_wait_n[i] = 0;
    }
    for (int i = 0; i < GL_PERF_KINDS; i++) { out->gl_ms[i] = g_gl_ms[i]; g_gl_ms[i] = 0.0; }
    for (int i = 0; i < GL_CALL_FNS; i++) {
        if (i < GL_CALL_FNS_OUT) { out->call_fn[i] = g_call_fn[i]; out->call_fn_n[i] = g_call_fn_n[i]; }
        g_call_fn[i] = NULL; g_call_fn_n[i] = 0;
    }
    pthread_mutex_unlock(&g_mutex);
}

static void *gl_thread_main(void *unused)
{
    (void)unused;
    /* Real OS thread name, purely a debugging aid (visible in gdb/htop/
       `ps -T`/perf). Best-effort: a naming failure isn't worth failing the
       thread over. */
    pthread_setname_np(pthread_self(), "gl_thread");

    /* The one and only SDL_GL_MakeCurrent call for the entire remaining
       lifetime of this process -- see gl_thread.h's own comment. */
    if (SDL_GL_MakeCurrent(g_window, g_context) != 0) {
        fprintf(stderr, "gl_thread_main: SDL_GL_MakeCurrent failed: %s\n", SDL_GetError());
    }

    pthread_mutex_lock(&g_mutex);
    for (;;) {
        while (g_completed == g_submitted && !g_shutdown_requested) {
            pthread_cond_wait(&g_request_cond, &g_mutex);
        }
        if (g_completed == g_submitted) break;  /* shutdown, queue drained */

        /* The slot stays taken until the job is done (g_completed moves
           past it), so its inline arguments are safe to use unlocked. */
        gl_job_t *job = &g_queue[g_completed % GL_QUEUE_LEN];
        pthread_mutex_unlock(&g_mutex);

        double t0 = gl_wait_now_ms();
        job->fn(job->arg);
        g_gl_ms[GL_PERF_BUSY] += gl_wait_now_ms() - t0;

        pthread_mutex_lock(&g_mutex);
        g_completed++;
        pthread_cond_broadcast(&g_done_cond);
    }
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

static int on_gl_thread_or_none(void)
{
    return !g_started || pthread_equal(pthread_self(), g_thread);
}

int gl_thread_is_self(void)
{
    return g_started && pthread_equal(pthread_self(), g_thread);
}

/* Caller holds g_mutex. Waits for room, queues fn, returns its seq. The
   argument is copied into the slot when size != 0, else arg is passed as
   is (and must stay valid until the job has run). */
static unsigned long long gl_thread_submit_locked(void (*fn)(void *arg), void *arg, const void *copy, size_t size)
{
    if (g_submitted - g_completed >= GL_QUEUE_LEN) {
        double t0 = gl_wait_now_ms();
        while (g_submitted - g_completed >= GL_QUEUE_LEN) pthread_cond_wait(&g_done_cond, &g_mutex);
        g_wait_ms[GL_WAIT_FULL] += gl_wait_now_ms() - t0; g_wait_n[GL_WAIT_FULL]++;
    }
    gl_job_t *job = &g_queue[g_submitted % GL_QUEUE_LEN];
    job->fn = fn;
    if (size != 0) {
        memcpy(job->inline_args, copy, size);
        job->arg = job->inline_args;
    } else {
        job->arg = arg;
    }
    unsigned long long seq = ++g_submitted;
    pthread_cond_signal(&g_request_cond);
    return seq;
}

void gl_thread_init(void *window, void *context)
{
    g_window = (SDL_Window *)window;
    g_context = (SDL_GLContext)context;
    g_shutdown_requested = 0;
    if (pthread_create(&g_thread, NULL, gl_thread_main, NULL) != 0) {
        fprintf(stderr, "gl_thread_init: pthread_create failed -- GL calls will run inline "
                        "on whichever thread issues them (pre-existing thread-affinity bug NOT fixed)\n");
        return;
    }
    g_started = 1;
}

void gl_thread_shutdown(void)
{
    if (!g_started) return;
    pthread_mutex_lock(&g_mutex);
    g_shutdown_requested = 1;
    pthread_cond_signal(&g_request_cond);
    pthread_mutex_unlock(&g_mutex);
    pthread_join(g_thread, NULL);
    g_started = 0;
}

void gl_thread_call(void (*fn)(void *arg), void *arg)
{
    if (on_gl_thread_or_none()) {
        fn(arg);
        return;
    }

    double t0 = gl_wait_now_ms();
    pthread_mutex_lock(&g_mutex);
    unsigned long long seq = gl_thread_submit_locked(fn, arg, NULL, 0);
    while (g_completed < seq) pthread_cond_wait(&g_done_cond, &g_mutex);
    g_wait_ms[GL_WAIT_CALL] += gl_wait_now_ms() - t0; g_wait_n[GL_WAIT_CALL]++;
    for (int i = 0; i < GL_CALL_FNS; i++) {
        if (g_call_fn[i] == NULL) g_call_fn[i] = (void *)fn;
        if (g_call_fn[i] == (void *)fn) { g_call_fn_n[i]++; break; }
    }
    pthread_mutex_unlock(&g_mutex);
}

unsigned long long gl_thread_post(void (*fn)(void *arg), void *arg)
{
    if (on_gl_thread_or_none()) {
        fn(arg);
        return 0;
    }
    pthread_mutex_lock(&g_mutex);
    unsigned long long seq = gl_thread_submit_locked(fn, arg, NULL, 0);
    pthread_mutex_unlock(&g_mutex);
    return seq;
}

unsigned long long gl_thread_post_copy(void (*fn)(void *arg), const void *args, size_t size)
{
    if (size > GL_JOB_INLINE) {
        fprintf(stderr, "gl_thread_post_copy: %zu bytes of arguments, the limit is %u\n", size, GL_JOB_INLINE);
        abort();
    }
    if (on_gl_thread_or_none()) {
        /* Run inline on a copy, as the queued job would. */
        _Alignas(16) unsigned char tmp[GL_JOB_INLINE];
        memcpy(tmp, args, size);
        fn(tmp);
        return 0;
    }
    pthread_mutex_lock(&g_mutex);
    unsigned long long seq = gl_thread_submit_locked(fn, NULL, args, size);
    pthread_mutex_unlock(&g_mutex);
    return seq;
}

void gl_thread_wait_seq_as(unsigned long long seq, int kind)
{
    if (on_gl_thread_or_none()) return;
    pthread_mutex_lock(&g_mutex);
    if (g_completed < seq) {
        double t0 = gl_wait_now_ms();
        while (g_completed < seq) pthread_cond_wait(&g_done_cond, &g_mutex);
        g_wait_ms[kind] += gl_wait_now_ms() - t0; g_wait_n[kind]++;
    }
    pthread_mutex_unlock(&g_mutex);
}

void gl_thread_wait_seq(unsigned long long seq)
{
    gl_thread_wait_seq_as(seq, GL_WAIT_SEQ);
}

void gl_thread_wait_idle(void)
{
    if (on_gl_thread_or_none()) return;
    pthread_mutex_lock(&g_mutex);
    unsigned long long seq = g_submitted;
    pthread_mutex_unlock(&g_mutex);
    gl_thread_wait_seq(seq);
}

pthread_t gl_thread_get_id_for_test(void)
{
    return g_thread;
}
