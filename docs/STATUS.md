# Status

As of 2026-10-25: pcrecomp `944e296` with `patches/pcrecomp/0001-0008`, and
LongRoad2's renderer at `bc5fd1d`.

## Milestones

| | Milestone | State |
|---|---|---|
| M0 | Recon: PE, imports, RTTI, vtables, Ghidra reference | **done** |
| M1 | Catalog: disasm32 scored against Ghidra | **done** |
| M2 | Lift: whole exe to C | **done**: 0 failures |
| M3 | Compile + link (64-bit based, win32hle) | **done**: ~3 min, 16 threads |
| M4 | CRT startup → MFC → WinMain | **done** |
| M5 | DirectDraw 7 → menus | **done**: main menu, Single Player screen, mouse input |
| M6 | Direct3D 7 → in-game 3D | **done**: a new game loads and renders the cabin view at 1024x768 |
| M6b | GLES 2.0 | **done**: menus and the race render the same with `LIBGFX_GLES=2` (bare-2.0 fallbacks) |
| M7a | Keyboard in the race | **done**: window activation (patch 0005) |
| M7b | Sound effects (DirectSound) | **done**: win32hle's mixer, unchanged |
| M7c | Music (DirectShow `CLSID_FilterGraph`) | **done**: `src/shims/quartz.c`, MP3 through libmpg123 |
| M7d | AVI intros, gamepad | next |
| M8a | aarch64 build + PortMaster package | **built** (2026-10-25): `docker/build_aarch64.sh`, `scripts/package_port.sh`; not run on a device yet |
| M8b | KMSDRM on an ARM handheld | |

## What it took to get from WinMain to the race

Each item below stopped the run:

1. `DirectDrawCreateEx` and Direct3D 7: LongRoad2's renderer behind the COM
   bridge (`docs/HOST.md`).
2. `read_defFile_kmjIn(): #1`: win32hle's .ini reader did not know
   `key = value` with spaces, or the NULL section/key lists (patch 0002).
3. `DirectInputCreateA`: an IDirectInput7A with no devices.
4. A silent hang in InitInstance. A failed `CoCreateInstance(CLSID_DirectPlay)`
   logs a warning, and the game's warning routine parks any thread it does not
   recognise, the main thread included, in a `jmp $` (FUN_005dcb90). Fixed by a
   DirectPlay that finds nothing (`dplay.c`).
5. `Enum Elements failed`: `IStorage::EnumElements` (patch 0003).
6. `No nodes were defined` (the AI road graph): `GetFullPathNameA` handed the
   guest a host path, so `ENV\*.way` was never found (patch 0004).
7. `ITAIL: unresolved VA 0x0061CC44`: the CRT memmove's backward jump table
   is indexed negatively. Its targets are in `config/seeds.txt`.

And after it:

8. No keyboard in the race. The game destroys its menu frame window and plays
   in a second one it only `SetWindowPos`es. win32hle left no active window,
   so key messages were dropped (patch 0005).
9. No music: `CLSID_FilterGraph`. `quartz.c` gives the game an IGraphBuilder,
   IMediaControl, IMediaEventEx and IBasicAudio. RenderFile decodes
   `MUSIC\trackNNl.mp3` with mpg123 into win32hle's host audio stream, and
   EC_COMPLETE comes once the track has played out, so the playlist moves on.
10. Black every other frame in the race: GL texture names get reused, and
    the renderer's GL state cache kept believing things about the deleted
    texture. A menu texture was deleted at the switch to the race, its name
    came back for one flip buffer, that buffer's bind was skipped as
    "already bound", and it never got storage. Fixed in src/gfx (see its
    README). Found headless with `SDL_VIDEODRIVER=offscreen` and
    `LIBGFX_PRESENT_TRACE=1`.

## Performance

The RK3326 (4x Cortex-A35, Mali-G31) ran the first port about as slowly as
LongRoad2 under box86, and loads were very slow. Measured on the desktop
(x86-64), headless, the scripted run into a race: `LIBGFX_PERF_TRACE=1`
per frame, HT2_TRACE call counts, and gdb stack samples of the main thread
(perf's call graphs are refused here, but flat `perf record -e cycles:u`
works; on the device, `HT2_PROFILE`).

What a race frame is: ~250 draws, ~1,600 render/texture-stage states, 326
SetTransforms. Of 13.6 ms, the renderer was 3.0 ms and the game's own lifted
code 10.6 ms: the CPU side is the problem, and an A35 is many times slower.

| change (2026-10-25) | game code / race frame | load after New Game |
|---|---|---|
| before | 10.74 ms | 9.73 s |
| x87 stack as a sliding window (pcrecomp 0006): `fp_push`/`fp_pop` shifted 16 values each, ~40% of the samples | 7.48 ms | |
| waits sleep instead of polling (0007), import/dispatch lookup cache (0008) | 7.48 ms | 7.11 s |
| BeginScene's depth clear no longer waits for the GL thread (src/gfx): 18% of samples | 7.21 ms | 6.95 s |
| registers in locals (`RECOMP_LOCAL_REGS`, `HT2_LOCAL_REGS`) | 6.96 ms | 6.45 s |

`-O2` for the lifted code: no change (7.03 ms), 5% bigger, so `-O1` stays.
The waits, the lookup cache, the async clear and local registers count for
more on the device than here: an in-order A35 with a small cache pays for
every reload and table probe that this desktop hides, and a Mali-G31 makes
the GL thread far slower, which the synchronous clear made the game wait for.

Loading: 10 million imports (5.2M Enter/LeaveCriticalSection, 1.35M
HeapAlloc/Free, 0.7M each TlsGetValue/Get/SetLastError: the MSVC CRT's locks
and per-thread data) and 3.3M timeGetTime calls. Those are a time-boxed work
queue (FUN_0060c660: items for 2 ms, then until the tick), real work.

**2026-12-20** (pcrecomp 4dee329 plus the working tree's changes). The
collision-query cull (`src/hooks/collide.c`) had halved the game code before
this.

- *What to measure.* The laptop's "35% CPU at 60 fps" is about twice the
  work: the same frame costs 5.8 ms of main-thread time capped and 2.9 ms
  uncapped (low clocks and cold caches between frames). Count user-space
  instructions instead (`perf stat -e instructions:u`, allowed on a child
  process here), on a race that does not move: Enter three times from the
  menu, no throttle. Two runs agree within 0.1%. A driven race is not
  repeatable (the input is timed in wall-clock ms, the physics uses real dt).
- *Where it goes* (parked, main thread, `perf record --call-graph fp
  --user-callchains` on `-DHT2_FRAME_POINTERS=ON`): the scene render walk
  (`5DDAD0`) ~52%, truck physics (`4D0FA0`) ~20% (collision ~9% of it), HUD
  ~6%. While driving, a visitor that walks the whole scene for nodes named
  `sharp*` near the truck (`5F1190` with callback `56EB20`, ~4,500 visits a
  frame) adds ~10%.
- *Lifter overhead.* In the 78 hottest functions ~43% of the instructions are
  the call protocol: guest registers to and from their globals 16%, host
  spills 9%, prologues 8%, flags 3%, `g_cur_func` and the icall ring 3%, the
  x87 window check 3%.

| change | M instructions / frame (x86-64, all threads) |
|---|---|
| start | 45.9 |
| write back only the registers a function assigns (`RECOMP_REGS_W`, `run_lift.py regs_written`) | 43.85 |
| hand flags back only from functions that set one (`RECOMP_FLAGS_W`); no `recomp_lookup_manual` call before every indirect call | 42.89 |
| no icall trace ring (`HT2_ICALL_TRACE=OFF`, the aarch64 default) | 42.40 |

`-DHT2_REGS_CHECK=ON` builds the check: every write-back happens and each
skipped one is compared first. A driven race reported nothing. No gain:
`-O2` on x86, non-volatile guest memory (-0.6%), keeping ebx/esi/edi/ebp
across calls (-1.7%, and the CRT's atan helper at 0x625ABC changes ebx for
its caller).

*The in-order build.* GCC's `-O1` schedules nothing. An out-of-order x86
does not care, but an A35 issues in program order and stalls on every load
used straight away. On llvm-mca's A35 model the lifted dot product
(`4E1080`) takes 200 cycles at `-O1` and 116 at `-O2 -mcpu=cortex-a35`, the
matrix multiply (`5AB130`) 1069 and 617. aarch64 PIE reaches every global
through the GOT: `-fno-pie` removes 16% of the instructions of `5F1190`. The
aarch64 build has `-O2 -mcpu=cortex-a35`, no PIE and no icall ring now
(CMakeLists.txt, `docker/build_aarch64.sh`). Checked and fine: `fldcw` is a
variable, not the FPU control register; `floor`/`ceil`/`nearbyint` are
inline `frint*`; the 8 lock-prefixed sites are in cold CRT code.

Not done: x87 as `float`. The A35's double divide and square root are slow
(a normalise: 137 cycles in double, 94 in float). On Windows the game ran at
24-bit precision when windowed (its `SetCooperativeLevel` has no
FPUPRESERVE then, so D3D7 sets single precision) and 53-bit in fullscreen
(0x1053 has it), so either precision works for it. It would be a large lift32
change.

The port caps at 30 fps (`LIBGFX_FPS_LIMIT=30` in the launcher). Per-frame
work is unchanged, so the work per second halves (2.45 to 1.19 G
instructions/s here). The pacer wakes half a refresh before every second
vblank and holds 33.3 ms (p95 34.3 ms). Until 2026-12-26 it paced the loading
screen too, which Flips ~550 times a level without drawing: New Game took
21.4 s here capped and 5.0 s uncapped. Now only a frame that drew something
is paced (5.1 s capped, race still 30 fps; pcrecomp 4dee329 plus the working
tree's changes). Not yet measured on the RK3326, where a loading frame takes
longer by itself and vsync still applies.

win32hle is built at `-O2` since 2026-12-26 (it was `-O1`), for the A35's
scheduling as above. On x86 the difference is below the run-to-run noise.

State snapshots and uniform uploads go by part since 2026-12-26
(libgfx/README.md; pcrecomp 4dee329 plus the working tree's changes). Parked
race on the laptop, two runs each, old and new alternating: uniform calls per
GL draw 9.9 -> 0.6, matrices 2.0 -> 0.15; user instructions per frame 46.3 ->
43.7 M for the whole process (-5.5%), 3.39 -> 2.83 M on the GL thread (-16%),
36.1 -> 35.7 M on the game thread (-1%; the copies were few instructions but
cache traffic, which this does not count). Not measured on the RK3326.

**On the RK3326** (2026-12-20, AmberELEC, a driven race of a minute or
more, `LIBGFX_PERF_TRACE=1 LIBGFX_PERF_TRACE_NO_FINISH=1`, medians
over all race frames; every run is a different drive, so ±10%):

| build | frame | game thread CPU | blocked on the GL thread |
|---|---|---|---|
| A35 build (`-O2`, no PIE), 30 fps cap | 103 ms | 57 ms | 40 ms |
| GL thread a FIFO, HUD/clears/present queued, targets prepared at record time (libgfx/README.md) | 89 ms | 63 ms | 22 ms |
| command buffer a ring of 12 slots | 77 ms | 72 ms | 0 |
| guest threads in parallel (`HT2_PARALLEL`), ARGB4444 textures uploaded as RGBA4444 | **65 ms** | 62 ms | 2.4 ms |

That last is ~15 fps (p10 52 ms). In the third row the game thread spent
11% of its time handing win32hle's lock to the game's second thread and
back, and 7% converting streamed ARGB4444 textures to RGBA8. Both are gone
in the fourth. The GL thread is busy 51 ms a frame (22 ms of it in swap),
so the game thread is the limit, and lifted game code is most of it
(`sub_005AB130`, `005DB5C0`, `005B4670` on top, as on the desktop).

`HT2_PARALLEL` is pcrecomp's `RECOMP_PARALLEL` (uncommitted work in its
tree): registers thread-local, the lock only around win32hle's own state.
With GCC's default TLS model for extern variables in non-PIC code (through
the GOT) it cost +11% instructions; `-ftls-model=local-exec` brings that
to +1.5% (39.4 vs 38.8 M instructions per parked frame, x86-64).

Loading: the 800x600 8-bit loading screen is converted to RGBA and uploaded
~12,000 times per level load (`surface7_upload_to_gl`), the likely bulk of
the device's load time.

Next, in order:

1. Lifted game code: the scene walk and the "sharp" visitor (above), and x87.
2. The loading screen's uploads (above).
3. x87 in locals: the stack is still memory (`g_stp`, reloaded after every
   guest store). The lifter knows the stack depth inside a block, so it can
   keep st(0..n) in C locals there and spill at calls and block ends. It is
   most of what is left in the samples (18%). A lift32 change, with difftest.
4. If the GPU is the limit: draw the 3D at the screen's size (640x480 is 2.6x
   fewer pixels than 1024x768), in the renderer or through the game's own
   resolution setting.
5. Cheap imports: the CRT's critical sections and TlsGetValue are a few
   instructions each but go through ICALL, the lookup, shim_entry and the
   name bookkeeping. Calls through the IAT could bind straight to the shim.

The renderer moved from `src/gfx/` to the `libgfx` submodule on 2026-12-27,
and its environment variables from `LONGROAD2_*` to `LIBGFX_*`; this file uses
the new names throughout.

## Numbers

**king.exe**: 2,908,160 bytes, sha256 `4412a5f6…edd86`, MSVC 6.0, image base
0x400000, entry 0x61F57A, `.text` 2.4 MB. No packer, no DRM. 313 imports
from 15 DLLs.

**Catalog** (`run_lift.py catalog`, ~2 min): 16,830 dispatchable entries,
seeded with the entry point, 190 RTTI methods (37 classes), 1,611 vtable
methods, Ghidra's 9,899 starts and the 7 entries in `config/seeds.txt`.

Scored against Ghidra 12.1.2 (a second opinion, not ground truth: no symbols
shipped): recall 100% (by construction), precision 85.19% (144 split, 1,577
outside every Ghidra function), ends 96.38% exact.

**Lift** (`run_lift.py lift`, ~35 s): 16,830 functions, 43 files, ~3.77M lines,
0 lift failures, 0 `RECOMP_UNIMPL`.

**Imports**: 313. 260 are answered by win32hle and the rest by `src/shims/`,
except the 4 MSVFW32 `IC*` calls (`scripts/import_coverage.py --missing`).

## Known gaps

- No videos: the intro/demo AVIs ("avi subsystem error" in warn.log), MSVFW32 `IC*` unimplemented.
- The game's music volume (IBasicAudio, hundredths of a dB) is answered but
  not applied: at `midivol=9` it asks for -38 dB, which silenced the music.
  Music plays at full gain.


- Quitting from a race sometimes crashes in the game's own cleanup
  (`ICALL: unresolved VA 0x00002B40 from 0x005D2B10`, 2026-12-26): it deletes
  an object whose vtable is already gone. Not understood yet.
- No gamepad (DirectInput enumerates nothing). Keyboard and mouse go through messages.
- The game writes `warn.log` / `aimsg.log` into the install, as on Windows.
- Here, SDL's X11 backend hangs creating a window (an XWayland issue, outside
  this code); run with `SDL_VIDEODRIVER=wayland` on a Wayland desktop.
- One run (work/blink5.log, with LIBGFX_PRESENT_RESET defaulting on) died of SIGABRT with no message; not reproduced in 6 runs since. Watch for it.
