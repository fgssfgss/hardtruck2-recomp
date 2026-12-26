# src/gfx — LongRoad2's DirectDraw 7 / Direct3D 7 over GLES

Vendored from `../LongRoad2` at commit **bc5fd1d** (2026-08-20). LongRoad2 runs
this same king.exe in-process; its renderer is what this project draws with.

| here | LongRoad2 |
|---|---|
| `ddraw.c` `ddraw.h` `ddraw_types.h` | `src/shim/ddraw/` |
| `d3d7*.c` `d3d7*.h` | `src/shim/d3d7/` |
| `render.c` `render.h` `gl_thread.c` `gl_thread.h` | `src/render/` |
| `gl_state_cache.c` `gl_state_cache.h` | `src/glstate/` |
| `activity_sampler.c` `activity_sampler.h` | `src/platform/` |

New here: `shim_common.h`, `platform.h`, `kernel32.h` stand in for LongRoad2's
loader/platform/kernel32 headers (implemented in `src/shims/gfx_host.c`), and
`gfx_mem.h` (guest memory, implemented in `src/shims/com_bridge.c`).

`scripts/gfx_diff.sh` prints the diff against a LongRoad2 checkout. When
LongRoad2 moves, merge from there and keep the changes below.

## What changed, and why

LongRoad2's functions are entered straight from 32-bit game code, with guest
addresses equal to host addresses. Here the guest calls the COM bridge in
`src/shims/` (`ddraw7.c`, `d3d7.c`), which calls these as plain C on a 64-bit
host. Its guest memory is one 4 GB block, so a guest address is not a host
pointer and a host pointer does not fit in a DWORD.

**64-bit, guest memory** (`ddraw.c`, `ddraw_types.h`, `d3d7.c`, `d3d7_internal.h`, `d3d7_d3d3_bridge.c`)

- `WINAPI` is empty (`shim_common.h`). Nothing here is entered from guest code.
- `DDSURFACEDESC2.lpSurface` is a `uint32_t` guest VA. The struct is read and
  written in place in guest memory, at its real 32-bit layout.
- Surface pixel buffers and vertex buffer storage come from `gfx_guest_alloc`
  (win32hle's heap), because their addresses go to the guest through `Lock`.
- Draw methods take their pointer arguments as `uintptr_t`, not `uint32_t`
  (`DrawPrimitive*`, `*VB`, `Clear` rects, `ComputeSphereVisibility`). The bridge
  passes host pointers.
- State-block handles are slots in a table, not heap pointers cast to a DWORD.
- Every Release that frees an object calls `gfx_native_freed()`, so the
  bridge drops the guest proxies of that object.

**Fixes found on the way** (also wrong in LongRoad2, worth sending upstream)

- `Lock` with a rect returns a pointer to that rect's first pixel. LongRoad2
  always returned the surface base (`ddraw.c`).
- **The race blinked black every other frame** (`gl_state_cache.c`,
  `render.c`). `gl_target_destroy` deleted a texture without telling the GL
  state cache. GL had silently unbound it, but the cache still recorded it
  as bound under that name. `glGenTextures` handed the same name out again
  to one of the two flip buffers, so its bind was skipped as "already
  bound", its `glTexImage2D` went to texture 0, and the buffer was sampled
  as an empty texture: black. `gl_state_forget_texture()` now drops the
  name's bindings, its cached parameters and its NPOT flag before every
  `glDeleteTextures`. Whether a run hit it depended on which texture
  happened to be bound when the menu ended, so it came and went between runs.
- `gl_state_bind_texture_2d` returned early on a cached binding without
  making the unit active, so a following `glTexImage2D`/`glTexParameteri`
  could act on another unit's texture. The active unit is now tracked
  (`set_active_unit`), and `gl_state_set_tex_parameters` makes sure its
  texture is bound on the active unit first.

- `BeginScene`'s once-per-frame depth clear (`d3d7.c`) ran as a synchronous
  `gl_thread_call`, right after the previous frame's EndScene and Flip had
  queued that whole frame to the GL thread, so the game thread waited there
  for all of it to be drawn: 18% of its time in a race frame, on a desktop
  GPU. It is recorded into the command buffer now, like an in-scene
  `Clear(ZBUFFER)`, and replays before the scene's draws.

- `LONGROAD2_FPS_LIMIT` (`render.c` `frame_pace_*`, `ddraw.c` Flip). The
  pacer slept a whole period (`1000/fps` in whole milliseconds) from before
  the previous swap, and the vsync swap after it then waited for whichever
  vblank came next, so 30 fps on a 60 Hz panel came out as 33 and 50 ms
  frames. With vsync it now counts from the swap's return and wakes half a
  refresh before the vblank it wants. A swap that returns early (vsync
  reported and ignored) sleeps the rest. Without vsync it uses a fixed-rate
  deadline. Only Flips are paced (`render_pace_next_present`): a loading
  screen's Blts to the primary surface are not, so a cap does not stretch a
  level load. The port sets 30 (`port/Hard Truck 2.sh`).

- **The game thread and the GL thread took turns** (2026-12-20, `gl_thread.c/.h`,
  `render.c`, `d3d7.c`, `d3d7_cmdbuf.c`, `d3d7_internal.h`, `d3d7.h`,
  `ddraw.c`). On the RK3326 a race frame was 103 ms: 57 ms of game-thread
  CPU and 40 ms blocked in `gl_thread_call`. The single job slot let at most
  one job be in flight, so the first synchronous call after EndScene (a HUD
  Blt, a Clear, BeginScene's bind) waited for the whole scene to replay,
  and the present then waited for the swap. Now:
  - the GL thread runs a FIFO of jobs (`gl_thread_post`,
    `gl_thread_post_copy` with the arguments inside the job,
    `gl_thread_wait_seq`). A call is a post plus a wait for its own job;
  - the command buffer is a ring of 12 slots, not 2 (Hard Truck 2 flushes
    four times a frame), and each slot remembers the job replaying it;
    recording into the slot waits for that job. A present waits for the
    previous present, which keeps the game thread about a frame ahead;
  - the pacer's "pace this present" flag travels in the present's job
    (set on the game thread by Flip, read on the GL thread);
  - `gl_target_ensure` and `gl_target_ensure_native565` answer on the game
    thread when nothing needs creating. Blits and rect clears whose
    preconditions hold there are queued and return 1. Uploads are queued
    with a copy of the pixels. The present is queued;
  - the game thread prepares a draw's render target and textures (FBO, CPU
    pixels uploaded) and marks the target GPU-dirty when it records the
    draw (`d3d7_prepare_targets`, ddraw's `prepare_render_target` and
    `prepare_texture` hooks). The replay only binds and samples, and leaves
    `sync_state` and the guest buffers alone. That removes Flip's two
    drains, and the game thread no longer races the replay on those fields;
  - Flip swaps the surfaces' GL halves with a queued job, in order after
    the frame's replay;
  - a `Clear` outside a scene is a one-command scene, queued.
    `BeginScene` only prepares its target;
  - the surface reference count is atomic: the replay drops its command
    references on the GL thread.

  The trace has `gl_wait=` (time the game thread was blocked on the GL
  thread: calls, slot waits, the present wait, a full queue), `gl_thread=`
  (its busy time, and inside it swap and pacer sleep) and `calls=` (what
  the remaining synchronous calls ran, as addresses), and `LONGROAD2_PERF_TRACE_NO_FINISH=1` skips the trace's
  own per-frame `glFinish` and its trip to the GL thread.

Diagnostics added for this, all off by default: `HT2_PRESENT_TRACE=1` (each
present: path, brightness, bound texture and its level-0 size/format; GL
object create/attach/destroy as `[gl]` lines) and `HT2_PRESENT_RESET=1`
(forget the whole cache before each present: a blink that this cures is a
cache bug).


**GLES 2.0** (`render.c`, `gl_state_cache.c/.h`, all `#include <GLES3/gl3.h>` → `GLES2/gl2.h`)

The whole module compiles against GLES 2 headers alone. Every shader was
already GLSL ES 1.00. The context ladder is 3.2 → 3.1 → 3.0 → 2.0, and
`gles_detect_caps()` picks a path for each GLES3-only feature:

| GLES 3 | GLES 2 path |
|---|---|
| `GL_UNPACK_ROW_LENGTH` | `EXT_unpack_subimage`, or rows repacked (`upload_strided`) |
| `GL_R8`/`GL_RED` palette indices | `GL_LUMINANCE` everywhere (`.r` reads the same byte) |
| `GL_RGBA8`, `GL_RGB565` storage | unsized `GL_RGBA`, `GL_RGB` everywhere |
| `GL_DEPTH24_STENCIL8` | `OES_packed_depth_stencil`, or a 16-bit depth-only renderbuffer |
| `GL_REPEAT` on NPOT textures | `OES_texture_npot`, or clamped (`gl_state_note_tex_size`) |

`HT2_GLES=2` asks for 2.0 and behaves as a bare 2.0 driver (no extensions)
even when the driver gives back 3.x, so every fallback above is exercised on
a desktop.

**Include paths**: `../ddraw/ddraw_types.h` → `ddraw_types.h`.
- **A surface's last Release could run on the GL thread** (2026-12-20,
  `ddraw.c` `surface7_Release`, `ddraw_reap_released`). A recorded D3D
  command holds a reference to its render target and textures, and the
  replay drops it on the GL thread. When the game had already released the
  surface (a mode change, a level load), that was the last reference, and
  the surface was destroyed there: guest heap freed, palette and attached
  surfaces released, proxies dropped from the COM bridge's table, all
  without win32hle's lock and against game threads doing the same. NFS5
  lost the bridge's table loading a race on the RK3326 (thousands of
  "[com] ... is not an IDirectDrawSurface7", then a segfault or a heap
  abort). Now the GL thread only pushes such a surface on a lock-free list,
  and the next Release, Lock, Blt, Flip or CreateSurface on a game thread
  destroys it.
- **Setting a state to the value it has is no change** (2026-12-26,
  `d3d7.c` SetRenderState, SetTextureStageState, SetTransform). Each set
  bumped `state_generation`, and draws of different generations never
  merge. The Tab map re-sets the same states before each of its ~4,200 road
  segments: 4,870 GL draws a frame with the map open, 460 now (laptop,
  parked race: game thread 9.1 → 7.2 ms, GL thread 7.2 → 2.9 ms). That made
  a latent bug reachable: the uniform cache (`d3d_draw_prepare`) did not
  know the program, and the bound texture can switch the program without a
  new generation, so the map's lines were drawn with another program's
  stale matrices (invisible). The cache key has the program now.
  TEXTUREMAPBLEND is still applied on every set (it rewrites stage 0).

## Not used by king.exe

The DX1–6 / Direct3D 3 paths (`d3d7_d3d3_bridge.c`, the legacy vtables in
`ddraw.c`, for SWE1R and NFS5 in LongRoad2) still compile, but the bridge only
exposes the DX7 interfaces. A legacy interface the game asks for is logged by
QueryInterface and refused.
