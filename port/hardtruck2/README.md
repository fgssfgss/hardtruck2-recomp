## Notes

Hard Truck 2: King of the Road (2002), recompiled from the PC executable
(`king.exe`) into native aarch64 code with
[pcrecomp](https://github.com/fgssfgss/pcrecomp) ([hardtruck2-recomp](https://github.com/fgssfgss/hardtruck2-recomp)), running on its Win32 runtime (win32hle) with
the game's DirectDraw 7 / Direct3D 7 drawn through OpenGL ES 3 or 2. No Wine,
no box64.

The game itself is not included. Copy your own install, the GOG release, into
`ports/hardtruck2/gamedata/` so that `king.exe` is in that folder.

Not there yet: the intro videos.

## Controls

The game knows only a keyboard and a mouse; ht2 maps the pad onto them as
`pad.txt` says (edit it to change anything). Hold Select for the second column.

| Button | Action | With Select held |
|--|--|--|
| Left stick left / right | Steer | |
| Right stick | Mouse pointer (menus) | |
| A | Left click | Hook / drop trailer |
| B | Accelerate | Unload cargo (Num -) |
| Y | Brake | Load cargo, hire driver (Num +) |
| X | Start engine | Inside / outside view |
| L1 / R1 | Gear down / up | Horn / pager |
| L2 | Map | F3 player info |
| R2 | Parking brake | F2 rating |
| L3 / R3 | Headlights / wipers | Reverse / first gear |
| D-pad | Arrow keys (menus, and drive) | Look left / right, zoom in / out |
| Start | Enter | Quit the game |
| Select (tap) | Esc (on the road menu) | |

Button names are SDL's (A is the bottom face button on an Xbox layout); if
yours come out swapped, set `HT2_PAD_TRACE=1` in the launcher and log.txt
names every press. `HT2_PAD=0` in the launcher falls back to gptokeyb and
`hardtruck2.gptk`.
