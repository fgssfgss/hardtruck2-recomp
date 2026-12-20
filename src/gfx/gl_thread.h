#ifndef LONGROAD2_GL_THREAD_H
#define LONGROAD2_GL_THREAD_H

#include <pthread.h>
#include <stddef.h>

/*
 * Real dedicated GL-issuer thread -- see [[project_gl_issuer_thread]].
 *
 * A real GL context is current on at most one thread at a time. This game
 * (Porsche.exe/NFS5, confirmed live) spawns its own real OS thread for
 * D3D7/DirectDraw calls, separate from whichever thread first called
 * render_init() -- and render_init() only ever makes the context current on
 * ITS OWN calling thread (see render.c's g_gl_context / the one SDL_GL_
 * CreateContext call). Nothing else in this codebase used to call
 * SDL_GL_MakeCurrent() again, so every real GL call issued from the game's
 * other thread ran with no context current at all -- confirmed live via
 * gl_target_ensure's own WRONG/NO GL CONTEXT CURRENT diagnostic (render.c)
 * actually firing.
 *
 * The fix is a single dedicated thread that permanently owns the context:
 * gl_thread_init() spawns it once (called from render_init(), after context
 * creation succeeds); its entry function calls SDL_GL_MakeCurrent() exactly
 * once at startup and never again. From that point on, every real GL call
 * anywhere in this codebase must go through gl_thread_call() instead of
 * running inline -- see gl_thread_call's own comment for how callers already
 * on the GL thread avoid a redundant hop.
 *
 * An earlier attempt at this bug used a recursive mutex that migrated the
 * context onto whichever thread called it (render_gl_lock()/unlock()) --
 * rejected in favor of this real dedicated-thread design.
 */

/* Spawns the dedicated GL thread. window/context are passed as void* (not
   SDL_Window* / SDL_GLContext) so this header doesn't need to pull in SDL.h
   -- gl_thread.c casts them back internally. The calling thread must NOT touch
   the GL context again after this returns; the new thread calls
   SDL_GL_MakeCurrent() on it once, at startup, before servicing its first
   request. Safe to call again after a prior gl_thread_shutdown() (a fresh
   render_init()/render_shutdown() cycle, e.g. in tests). */
void gl_thread_init(void *window, void *context);

/* Signals the GL thread to exit once its current/pending work (if any) is
   done, and joins it. Callers that still need to run real GL teardown
   (e.g. SDL_GL_DeleteContext) must do so via gl_thread_call() BEFORE calling
   this -- once the thread has exited, gl_thread_call() falls back to
   running inline on the caller's own thread (see its own comment), which is
   no longer safe for real GL work. */
void gl_thread_shutdown(void);

/* Runs fn(arg) on the dedicated GL thread and blocks the caller until it
   has actually finished -- a synchronous cross-thread RPC, not a fire-and-
   forget post. Any return value fn needs to hand back should be written
   into a field of *arg (safe to read once this call returns, since it's
   synchronous and the caller's own stack frame -- where arg usually lives
   -- is still alive the whole time it's blocked).

   If called from a thread OTHER than the GL thread, this blocks on a real
   mutex+condvar handoff. If called FROM the GL thread itself, fn(arg) runs
   immediately, inline, with no queueing -- required because GL-thread-
   resident work legitimately calls back into other wrapped functions (e.g.
   d3d7.c's draw replay reaching ddraw.c's ddraw_gl_bind_render_target
   through the registered d3d7_surface_interop_t callback, which itself
   calls into render.c's gl_target_* functions) and a naive version would
   deadlock waiting on itself -- the same insight that forced the earlier,
   reverted mutex attempt to be recursive, now applied to message-passing.

   Also falls back to running fn(arg) directly, inline, if the GL thread was
   never started (gl_thread_init() not yet called) or has already been shut
   down (gl_thread_shutdown() already ran) -- matches this codebase's
   existing single-threaded behavior for any caller outside the render_init/
   render_shutdown-bracketed lifetime (e.g. a test that calls a gl_target_*
   function directly without ever calling render_init()). */
void gl_thread_call(void (*fn)(void *arg), void *arg);

/* Fire-and-forget sibling of gl_thread_call(): queues fn(arg) on the GL
   thread and returns at once with the job's sequence number (0 if it ran
   inline: on the GL thread itself, or with no GL thread). Jobs run in the
   order they were queued, calls included. This is what lets the game
   thread run ahead of the GPU.

   Requirements on fn/arg, unlike gl_thread_call's:
   1. arg must stay valid until fn has run: heap-allocated and freed by fn,
      or use gl_thread_post_copy below.
   2. fn must not read or write state the calling thread goes on changing
      (a device's dev->state, a surface's sync_state or buffer): only what
      arg owns, or GL-thread-only state (cmdbuf_flush's replay_shadow).

   Blocks only when the queue is full (hardtruck2-recomp: a FIFO, see
   gl_thread.c; LongRoad2's single slot made every post wait for the job
   before it). */
unsigned long long gl_thread_post(void (*fn)(void *arg), void *arg);

/* gl_thread_post with the arguments copied into the job (at most 160
   bytes): fn gets a pointer to that copy, valid while it runs. */
unsigned long long gl_thread_post_copy(void (*fn)(void *arg), const void *args, size_t size);

/* Blocks until the job with this sequence number (from a post) has run.
   0 returns at once. */
void gl_thread_wait_seq(unsigned long long seq);

/* 1 when the caller is the GL thread. ddraw's interop uses it: the replay
   runs there and must leave surface state to the game thread. */
int gl_thread_is_self(void);

/* Blocks the caller until every job posted (gl_thread_post) or called
   (gl_thread_call) so far has fully finished running -- a real drain
   barrier, not a poll. Needed because gl_thread_post's whole point is to
   let EndScene return before its replay is done (see its own comment);
   anything that needs a DETERMINISTIC, already-replayed result right
   after EndScene -- a test checking a draw counter or reading back
   pixels without an intervening real GL-thread dispatch of its own, or
   any other code with the same need -- must call this first. Anything
   that already goes through gl_thread_call for its own read (e.g.
   surface Lock()'s GPU->CPU sync) gets this for free from gl_thread_
   call's own FIFO ordering and does NOT need to call this separately. */
void gl_thread_wait_idle(void);

/* For LONGROAD2_PERF_TRACE, per frame (gl_thread_perf_take resets):
   how long callers sat blocked on the GL thread, by kind, and how the GL
   thread spent its own time. */
enum {
    GL_WAIT_CALL,     /* gl_thread_call, its own job included */
    GL_WAIT_SEQ,      /* gl_thread_wait_idle / wait_seq: a drain, a command-buffer slot */
    GL_WAIT_PRESENT,  /* a present waiting for the previous one (render.c) */
    GL_WAIT_FULL,     /* a post that found the queue full */
    GL_WAIT_KINDS
};
enum {
    GL_PERF_BUSY,     /* running jobs */
    GL_PERF_SWAP,     /* in SDL_GL_SwapWindow (vblank, GPU) */
    GL_PERF_PACE,     /* the LONGROAD2_FPS_LIMIT pacer's sleeps */
    GL_PERF_KINDS
};
#define GL_CALL_FNS_OUT 4
typedef struct {
    double wait_ms[GL_WAIT_KINDS];
    long wait_n[GL_WAIT_KINDS];
    double gl_ms[GL_PERF_KINDS];
    void *call_fn[GL_CALL_FNS_OUT];   /* what the calls ran, NULL-terminated */
    long call_fn_n[GL_CALL_FNS_OUT];
} gl_thread_perf_t;
void gl_thread_perf_take(gl_thread_perf_t *out);
/* GL thread only: add to one of the GL_PERF_* times. */
void gl_thread_perf_note(int kind, double ms);
void gl_thread_wait_seq_as(unsigned long long seq, int kind);

/* Test-only: the dedicated GL thread's own pthread_t, valid once
   gl_thread_init() has returned. Lets a test's own dispatched callback
   assert pthread_equal(pthread_self(), gl_thread_get_id_for_test()) to
   prove real cross-thread dispatch actually happened, rather than a
   same-thread bypass or a no-op stand-in. */
pthread_t gl_thread_get_id_for_test(void);

#endif /* LONGROAD2_GL_THREAD_H */
