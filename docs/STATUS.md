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
| M6b | GLES 2.0 | **done**: menus and the race render the same with `HT2_GLES=2` (bare-2.0 fallbacks) |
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
    `HT2_PRESENT_TRACE=1`.

## Performance

The RK3326 (4x Cortex-A35, Mali-G31) ran the first port about as slowly as
LongRoad2 under box86, and loads were very slow. Measured on the desktop
(x86-64), headless, the scripted run into a race: `LONGROAD2_PERF_TRACE=1`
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

Next, in order:

1. Numbers from the device: `LONGROAD2_PERF_TRACE=1` in the launcher, a race
   in `log.txt`. Only that says whether the A35 is short of CPU (the
   `unaccounted` column) or the Mali of fill rate (`total`, `present`).
2. x87 in locals: the stack is still memory (`g_stp`, reloaded after every
   guest store). The lifter knows the stack depth inside a block, so it can
   keep st(0..n) in C locals there and spill at calls and block ends. It is
   most of what is left in the samples (18%). A lift32 change, with difftest.
3. If the GPU is the limit: draw the 3D at the screen's size (640x480 is 2.6x
   fewer pixels than 1024x768), in the renderer or through the game's own
   resolution setting.
4. Cheap imports: the CRT's critical sections and TlsGetValue are a few
   instructions each but go through ICALL, the lookup, shim_entry and the
   name bookkeeping. Calls through the IAT could bind straight to the shim.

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


- No gamepad (DirectInput enumerates nothing). Keyboard and mouse go through messages.
- The game writes `warn.log` / `aimsg.log` into the install, as on Windows.
- Here, SDL's X11 backend hangs creating a window (an XWayland issue, outside
  this code); run with `SDL_VIDEODRIVER=wayland` on a Wayland desktop.
- One run (work/blink5.log, with HT2_PRESENT_RESET defaulting on) died of SIGABRT with no message; not reproduced in 6 runs since. Watch for it.
