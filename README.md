# Prime Target — static recompilation

Native Windows port of *Prime Target* (WizardWorks/MacSoft, 1996), a Mac
PowerPC game on a licensed Marathon 2 engine. The original PowerPC code is
translated to C ahead of time and runs against a reimplementation of the
classic Mac Toolbox. No emulator and no Apple ROM. **No game code or data is
in this repository**: players supply their own CD image, which the program
copies from on first run.

Target binary: **Prime Target v1.2**, the version on the CD (`Prime Target`;
`Prime Target LM` has the same code). It has no symbols, so its function
boundaries and names come from `symbols/prime_target_v12.tsv`, carried over
from the v1.1 update, which still has CodeWarrior traceback tables naming every
function (see [v1.2 versus v1.1](#v12-versus-v11)). v1.1 itself still builds
from its tables alone.

## Status

Boots through the intro movie and main menu, opens Preferences and the file
dialogs, plays the prologue and runs the levels at the engine's native 30 ticks
per second with input, sound effects, the CD-audio soundtrack and QuickTime
movies, in 256 colours or thousands/millions. All 399 imported Toolbox
routines have implementations.

Not done or deliberately absent:

* Network play: AppleTalk is reported as absent, so Gather/Join are unavailable.
* Hardware Acceleration (Preferences) stays unavailable, as on any Mac without
  the Power Mac 5200/6200 family's Valkyrie video chip; it drew the same 3D view
  as "Thousands" of colours, faster on those machines.
* Printing: there is no printer.
* QuickDraw regions are rectangles (their bounding box); window overlap is
  handled separately with a per-pixel ownership map.
* Movies are mapped to the screen palette by nearest colour, not dithered.
* TextEdit and the List Manager are minimal (dialog edit fields work).
* A full play-through has not been done yet.

## Playing

Release builds are `primetarget.exe` and `SDL2.dll`; see
[`release/README.txt`](release/README.txt) for the player instructions. On
first run the program looks for a CD image passed on its command line, or
beside it (`.cue`, then `.iso`, `.toast`, `.img`, `.bin`), or asks for one. It
reads the CD's HFS volume itself, checks that the application is the v1.2 build
the code was recompiled from (SHA-1 `b820f52e…`), and writes, beside the exe:

| Folder | What |
|---|---|
| `game/` | the CD's `Prime Target` and `Movies` folders (about 75 MB) |
| `cdaudio/` | the soundtrack, `track02.wav`–`track11.wav` + `toc.tsv` (about 280 MB; only from a BIN/CUE) |
| `user/` | the writable "Macintosh HD": preferences |
| `system/` | optional: genuine Mac fonts and cursors (from `tools/extract_system.py`) |

The program loads the game's PowerPC code from `game/` each time it starts (a
C++ port of `tools/pef.py`), so nothing generated from the game ships with it
except the compiled translation itself.

**Fonts.** The classic Mac fonts are Apple's and are not shipped. If a Mac OS
disk image (`.hfv`/`.dsk`, as used by SheepShaver or Basilisk II) is beside the
exe, or `system/` exists, its System file and font suitcases are used. Without
one, each font is drawn from a similar Windows font at the same pixel size
(Chicago → Tahoma Bold, Geneva → Tahoma, Helvetica → Arial, Monaco → Lucida
Console, Times/New York → Times New Roman, Courier → Courier New), and the watch
cursor is the program's own.

## Layout

| Path | What |
|---|---|
| `tools/extract_game.py` | Copies the game off the CD (BIN/CUE or ISO, or an installed HFS volume) to `game/` (the exe does the same on first run) |
| `tools/extract_system.py` | Copies the System file's resource fork and the `Fonts` suitcases from a System 7 image to `system/` |
| `tools/rip_cd_audio.py` | Splits the BIN/CUE into `cdaudio/trackNN.wav` + `toc.tsv` |
| `tools/pef.py` | PEF loader: sections, pattern-initialised data, relocations, imports |
| `tools/analyze.py` | Instantiates the image at fixed guest addresses and finds every function (traceback tables or a symbol file, plus the runtime library's call graph) → `build/image/` |
| `tools/make_symbols.py` | One-off: matches a stripped build against v1.1 and writes its symbol file |
| `symbols/` | Function boundaries and names for v1.2, with how each differs from v1.1 |
| `tools/recomp.py` | PowerPC → C lifter → `generated/` |
| `tools/ppcdis.py` | Disassembler for inspection (TOC loads and calls annotated) |
| `runtime/` | C++ runtime: guest memory, dispatch, and the Toolbox modules |
| `release/` | The player README shipped with release builds |
| `game/`, `system/`, `cdaudio/`, `user/` | As above. Not in git. |

Runtime modules (`runtime/src`): `setup` (first-run import from the CD),
`pef_loader` (the game's code from `game/`, SHA-1 checked), `memory` (Memory
Manager), `vfs`/`files` (virtual HFS, File/Folder Manager), `resources` +
`hfs_reader` (Resource Manager; System file and font suitcases),
`qd_core`/`qd_blit`/`qd_pict`/`qd_text`/`font_gdi` (Color QuickDraw, CopyBits,
PICT, fonts), `windows`, `menus`, `dialogs` (Dialog/Control/TextEdit/List/
Scrap/Print), `events`, `sound`, `drivers` (.AppleCD, video driver, Sound
Input), `movies` + `cinepak` (QuickTime), `sfile` (Standard File), `timer`
(Time Manager, VBL, Mixed Mode), `mathlib`, `os_misc`, `host` (SDL2).

### Guest address space (`runtime/include/pt/layout.h`)

| Range | Use |
|---|---|
| `0x00000000` | low-memory globals |
| `0x01000000` | code section (v1.2: 0x6079C bytes) |
| `0x01100000` | data section (v1.2: 0x4E414 bytes; TOC at `0x01108000`) |
| `0x01200000` | import TVectors (8 bytes each) → magic code addresses at `0x01300000` |
| `0x02000000`–`0x0A000000` | Memory Manager heap |
| `0x0C000000` | runtime-owned guest objects (framebuffer, ports, devices) |
| `0x0F000000`–`0x0F100000` | stack |

## Build

The generator needs the game's application file, so building starts from your
own CD image too:

```sh
python -m venv .venv && .venv/Scripts/python -m pip install machfs capstone
.venv/Scripts/python tools/extract_game.py ../PrimeTarget/Prime/PrimeTarget.cue game
.venv/Scripts/python tools/rip_cd_audio.py ../PrimeTarget/Prime/PrimeTarget.cue cdaudio
.venv/Scripts/python tools/analyze.py "game/Prime Target/Prime Target" build/image --symbols symbols/prime_target_v12.tsv
.venv/Scripts/python tools/recomp.py build/image generated
cmake -S . -B build/msvc -G "Visual Studio 18 2026" -A x64
cmake --build build/msvc --config Release --parallel
```

CMake downloads the official SDL2 2.30.9 Visual C++ package; the C runtime is
linked statically, so the exe needs only Windows' own DLLs and `SDL2.dll`.
`analyze.py` checks the application's SHA-1 against the symbol file, so a
different build is refused rather than mistranslated. Optionally,
`tools/extract_system.py <Mac OS image> system` copies the genuine fonts.

To build v1.1 instead (from an installed copy that has the update), point
`analyze.py` at `Prime Target v11` without `--symbols`.

## Run

```sh
build/msvc/Release/primetarget.exe
```

In the repository the runtime finds `game/` in a parent folder of the exe, so
no first-run import happens. Override with `PT_GAME_DIR`, `PT_SYSTEM_DIR` and
`PT_SYSTEM_HFV`. `PT_SCALE` sets the window scale (default 2); `PT_MOUSE_GRAB=0`
stops the pointer being kept inside the window; Alt+Enter
toggles full screen.

Keys map to the Apple Extended Keyboard: Left Alt is Command, Right Alt /
Windows is Option, Ctrl is Control. The game's default controls are
Marathon's keypad layout (8/5 move, 4/6 turn), changeable in Preferences.
In a game, Command-P/S/R/Q (pause, save, revert, end the game) come from a
hidden game menu installed in the submenu list; `MenuKey` searches it, as the
Mac's did.

**Mouse look** ("Mouse controls view"). Prime Target's `test_mouse` turned
mouse movement into key flags once per 30 Hz tick (full-speed turn or none),
and its vertical handling flip-flopped. The runtime hooks it
(`runtime/src/hooks.cpp`) and sends the actual motion through Marathon 2's
absolute yaw/pitch action flags, which the engine still honours; a patch fixes
the absolute-pitch decoding (see `PATCHES` in `tools/recomp.py`).
"Mouse controls movement" is unchanged.

**Frame rate** (`runtime/src/interp.cpp`). The world ticks at 30 Hz (the
heartbeat is a 33 ms Time Manager task) and the game draws once per tick
(`idle_game_state`: `update_world`, then `render_screen` if it advanced). As in
Aleph One, the tick rate stays and extra frames are drawn between ticks, up to
the display's refresh rate. A hook on `render_screen` records the player's
camera (position, polygon, facing, pitch, and the step phase at player +0x144
that `calculate_weapon_position_for_idle` bobs the weapon by) after each tick;
every frame shows
the camera blended at a moment 1.5 ticks behind a steady grid of when the ticks
were due (ticks are processed up to ~10 ms late and unevenly; blending on
processing times made motion uneven). A hook at the top of `idle_game_state`
draws the extra frames: the blended camera (polygon found with the engine's
`find_new_object_polygon`) goes into `world_view` for `render_view` and
`update_screen`. The real frame runs `render_screen`'s own body
(`fn_010403D8_orig`) with the blended camera briefly in the player record, so it
fits the same sequence. Game state is otherwise unchanged. Presents wait for
vsync. Mouse turning is not blended but extrapolated from the turns already
sent (so it adds no lag). Frames read the mouse unrounded (`peek_mouse_delta_exact`:
whole guest pixels were whole angles, so a slow pan stood still and then jumped)
and as it stood one report interval ago, interpolated between reports timed as
they arrive (a 125 Hz mouse gave a 144 Hz display 0, 1 or 2 reports a frame);
the wait before a frame keeps taking events so the reports are timed. A move
faster than half a world unit a tick (Aleph
One's limit) restarts the history. The world is blended too, as in Aleph One's
`interpolated_world.cpp`: each tick also snapshots polygon floor/ceiling heights
(polygons at [0x11444A4], 0x84 bytes, +0x30/+0x32), the lines' adjacent
heights ([0x114449C], 32 bytes, +8/+0xA), sides' primary texture y0
([0x11444A0], 0x46 bytes, +6) and the 384 objects' locations ([0x11444B0],
0x32 bytes, flags +0xE); each frame writes the values blended at the camera's
moment (objects only within a speed limit, keeping their live polygon) and
undoes them after drawing. The pitch is drawn between whole angles: the
renderer's only use of it is `update_view_data`'s `dtanpitch` (view +0x64,
world_to_screen_y * sine / cosine) and the vertical clipping edges from it
(+0x12, +0x16), so a hook after it takes the shift between the two whole pitches
either side from the game's own tables (whole pitches draw exactly as before;
floors, ceilings and the sky read the same fields). The facing is drawn between
whole angles too (a whole angle is ~10 pixels at 480 lines, ~29 at 1440): the
renderer turns the world through `cosine_table[yaw]` / `sine_table[yaw]`
(`transform_point2d`, and the floors' texture steps), so while a smooth frame
draws those two entries hold values between the table's neighbours and are put
back after; the world-space view cone `update_view_data` builds from yaw ±
half_cone (view +8..+14) is widened a step on the turned side, and a hook on
`_prelandscape_horizontal_polygon_lines` adds the fraction to each sky line's
first column (1 << 23 per angle).

Frame pacing (with vsync): a frame that took longer than a refresh landed 1, 2
or 3 refreshes after the last depending on when it started. Frames are now kept
k refreshes apart, k from the smoothed drawing time (start to present); the
refresh clock is the compositor's (`DwmGetCompositionTimingInfo`, `vblank.cpp`),
since SDL's present returns before the refresh when the driver queues frames.
Frames between ticks start their drawing time ahead of their refresh, a tick's
frame waits for its slot (at most k refreshes; the world has already run), and
every frame is blended for the refresh it is shown at. `PT_FRAMELOG` writes one
line per frame (moment, present time, camera, facing with its fraction, k,
drawing time, and the weapon's first item as drawn). The in-game switch is a "Smooth Motion" checkbox the
runtime adds to the Graphics pane (DITL 4001, `patch_ditl` in `dialogs.cpp`);
the dialog code handles it itself and saves `interpolate` on OK.

The weapon in hand: drawing it moves animations on, a frame per call
(`update_automatic_sequence` steps an automatic weapon's firing sequence,
`get_shell_casing_display_data` spins the casings). On the Mac that was once a
tick; with frames between ticks they ran several times too fast. A hook on
`get_weapon_display_information` puts the player's weapon data back (312
bytes at the TOC-28932 table, `current_player_index` × 312) after the calls
from frames between ticks. "Smooth Weapon" (`smooth_weapon`, a third checkbox)
also blends each item's vertical/horizontal position (+4/+8, fixed) between the
items as each tick left them (read with the tick's own state before its frame is
drawn), when an item matches across both ticks and hasn't jumped, as Aleph One
does: raising, lowering, recoil and the bob move every frame.

**Drawing speed.** Nearly all of a frame went into the texture mapper's line
functions and table builders (0x103B490-0x103E793): lifted plainly, every
register is a field of `PPCContext` that each pixel store might alias. They are
leaves whose loops end by themselves, so `localise` in `recomp.py` emits them
with registers in local variables, no interrupt checks, and their TOC globals
read once: 17.5 ms to 3.1 ms a view at 3438x1440. The 15 functions that draw a
polygon's lines then go through `pt_lines` (`runtime/src/lines.cpp`): lines of
one polygon are independent, so big polygons are cut into runs of equal pixels
drawn by the same function on up to 8 threads (`threads`), polygon after
polygon: about 1 ms. `PT_BENCH=tick` draws the view in 32 directions from that
world tick, on one thread and on several, reports the median times, compares
checksums of every picture and exits (3 if any differ); configured with
`-DPT_PLAIN_LEAVES=ON` it compares with the plainly lifted functions too.

**Controls.** The keyboard dialog's Layout menu (MENU 2005) has five layouts, a
separator and Custom; "Modern (WASD)" replaces the separator, which the game
then takes for layout 5: hooks on `set_default_keys` and `find_key_setup` supply
and recognise it, and a patch lets `configure_key_setup` choose it. A hook on
`default_input_preferences`, which runs when no controls are saved, starts with
it and mouse look unless `controls = original`.

**Smooth Textures** (`smooth_textures`, a checkbox; `lines.cpp`). The mapper takes
one texel a pixel, so distant floors and walls broke into grain. For solid
textures at 16 and 32 bits `pt_lines` works out each line's step in the texture
along it and to the next line (rows: from the neighbouring row's table entry;
columns: from the neighbouring columns' texture pointers) and, where a step passes
half a texel, averages up to 64 shaded samples spread over the pixel's footprint.
Below that, nearer to you, each pixel is blended from the four texels round it
(`smooth_close = 0` sends those lines to the game's own function instead, so near
surfaces keep their hard squares). Textures may be 128 or 64 texels a side.
See-through walls, sprites and the sky are not smoothed.

**Pausing.** Escape sends the game's Command-P (`pause_key` in `host.cpp`) while
play is on or paused, and Q, while paused, its Command-Q; in dialogs, menus and
movies they are plain keys. `pause_game` darkens the view, which frames between
ticks then drew over: `world_shaded` stops them, and the darken hook adds the
message.

**Movies** are enlarged to the size they are shown at with a Catmull-Rom filter
(`smooth_movies`), and the host scales the screen linearly while one plays. The
window is hidden until `initialize_screen` has the saved Window Size, so a
full-screen game covers the monitor from the intro on.

**Dithering.** `ditherCopy` (transfer mode + 64) from direct colour to 256
diffuses the error over the neighbouring pixels (`qd_blit.cpp`); the movies are
drawn with it, and 256 colours is what a new copy starts in.

**Widescreen** (`runtime/src/widescreen.cpp`). The Mac screen stays 640x480;
the host presents extra columns either side (`widescreen`: the monitor's shape
by default, at most 1280 wide, 2.67:1, which fills 21:9 monitors; the
renderer's tables hold 4096 columns since the high-resolution patches below). For Window Size Full Screen and
100% at high resolution a hook widens `calculate_destination_frame`'s rectangle
by those columns; the world GWorld, the view's `screen_width` and the renderer
follow. `update_screen`'s CopyBits to the window clips to the middle, and a hook
copies the GWorld's outer columns to the host just before it. A hook after
`initialize_view_data` keeps the original's scale for the middle 640 columns
(its `asin(width * sin(half_cone) / standard_width)` bends wider views) and
widens `half_cone` to the extra columns. `darken_world_window` and
`blackout_world_window` are followed on the sides. A "Widescreen" checkbox in the
Graphics pane (another `patch_ditl` item) saves `widescreen` (0 or the previous
shape), resizes the host, and has the game's `change_screen_mode` rebuild the
view once a game is in progress. Window Size "Full Screen" makes the window
fill the monitor; other sizes leave the window as it is (Alt+Enter switches).
**High resolution** (`hires`, experimental; also `widescreen.cpp`). The
renderer's own limits were three allocations, now patched (`PATCHES` in
`recomp.py`) to hold 4096: `allocate_texture_tables`' two scratch tables (one
entry per column for walls, per row for floors) and 34-byte-per-line
precalculation table, sized for 1024 lines, and `initialize_screen`'s world
bitmap header, 480 row pointers. (The `== 1024` compares in the landscape and
pretexture code test texture sizes, not the screen.) With `hires = N` and Window
Size Full Screen, `calculate_destination_frame` gives the callers that size the
world GWorld and the view an N-line frame as wide as the presented shape
(1917x1080 at 16:9, 3438x1440 at 2.39:1; the sky's scale follows
the view's cone, so it matches 480 at the same shape); the callers that place the world on the Mac screen
(`update_screen`, `darken`/`validate`/`blackout_world_window`) keep the 640x480
one, so `update_screen`'s CopyBits shrinks the world onto the Mac screen (a
same-format nearest-pixel fast path) for dialogs over the game. The game makes
`standard_screen_width` twice the height, so the view hook's 640-column
reference becomes 640 x N/480 and its scale N/480 times the original's. While a
game is in progress and no dialog has shaded it the host presents the world
GWorld itself (`set_hires_source`), read at each present and converted through
the display's colours then (so fades show) straight into the locked texture; at
32 bits with no fade running that is a byte swap, 16 pixels at a time (SSSE3).
The shrunk copy on the Mac screen is only seen under a dialog, so
`update_screen`'s CopyBits runs every 4th frame (the others present directly),
and `darken`/`blackout_world_window` refresh it first. At 3438x1440 this costs
about 2 ms a frame besides drawing (7 ms before). In the game it is chosen from
Window Size: `patch_menu` (`dialogs.cpp`) appends "Full Screen 1080p" and
"Full Screen 1440p" and "Full Screen 4K" (2160 lines) to MENU 2001 (the pop-up is
widened 25 pixels for them). A pixel map's rows hold at most 0x3FFF bytes, 4095
pixels at 32 bits, so a wider view gets fewer lines instead (4087x1712 at 2.39:1).
A sprite's edges are pinned to +-32767, but `texture_rectangle` cut its width and
height to 16 bits: something in the player's face from 1440 lines on came out
negative and was drawn through row addresses far outside the table (flicker, then a
crash). Patches keep those differences in 32 bits, and `pt_lines` leaves out, and
logs, any line that would reach outside the picture. `PT_SPRITE_SCALE=N` draws
sprites N times as big to test this.
The game only sees Full Screen: `GetControlValue` on that pop-up reads 1 for
them and the game's `SetControlValue(1)` shows the one in use; the choice is
saved as `hires` on OK and dropped on Cancel, like the checkboxes.

An object's own edges on the screen are 16 bits too, and `build_render_object`
stored them unchecked: something beside the player and almost level with them
wrapped round and flashed across the view for a frame. `LIMITS` in `recomp.py`
keeps registers within 16 bits before such stores (`PT_NO_LIMIT16=1`: as it was).
`PT_CAMERA="x y z polygon yaw pitch"` looks from a fixed place, and
`PT_CAMERA_SPIN=1` turns it, one angle a tick.

**Full Screen HUD** (`hud`, `hud_scale`; `hud.cpp`): Full Screen has no control
panel on the Mac. `draw_interface` and `update_interface` are hooked: in Full
Screen the game's own `update_everything` draws the panel at the bottom of the
Mac screen with presents held off, the pixels are kept, and what was there is put
back. The host shows them in two halves in the bottom corners, black see-through.
`PT_SHOT_WINDOW=1` adds screenshots of the window itself (`window_NNN.bmp`), the
only ones with the panel in. The box for the selected inventory item shows only
while there is one; `PT_HUD_ITEM=n` starts a level with item n.

Mouse look reads raw motion
(`SDL_HINT_MOUSE_RELATIVE_SCALING` 0) scaled by the monitor height / 480, so
the turning speed no longer depends on the window size.

**Options** live in `primetarget.ini` beside the exe (written, commented out,
on first run; `runtime/src/settings.cpp`); an environment variable `PT_` +
the key in capitals overrides each: `mouse_speed` (default 1), `mouse_invert`,
`mouse_lock_y` (the mouse only turns), `original_mouse`, `controls`, `threads`, `interpolate`, `vsync`, `fullscreen`
(default 1), `max_fps` (default: the display's), `widescreen`, `hires`, `scale`, `mouse_grab`.

**Direct-colour fades.** At 16/32 bits the game fades (the red flash when hurt,
level fades, the Brightness setting) by tinting a per-component ramp with
`cscDirectSetEntries` (csCode 8; `build_direct_color_table` makes 32 or 256
grey levels). The driver keeps that ramp apart from the 8-bit CLUT and the host
maps every pixel's components through it (`qd::direct_maps`).

**Revisit records.** Leaving a level stores its objects (`SaveLevel`) for
`PlaceRevisitedLevelObjects` on a return; the static array (TOC-0x3F3C,
0x24B4 bytes each) holds 28 records, the campaign's levels. The Map's levels
29-40 are network maps that only the vidmaster level select (Command-Option New
Game) can start solo; for them the game read live globals as a record (level 29
crashed on a monster of type 0x9BDA). Hooks in `hooks.cpp` place such levels
fresh and don't save them. Every level 1-40 has been started this way and runs.

**Sound.** A synchronous `SndPlay` waits for the mixer to drain the channel; it
gives up if no audio device is running (or after 30 s), and a removed device is
reopened (`SDL_AUDIODEVICEREMOVED`), so a missing or unplugged device can't
freeze the game. Crash reports print the guest registers.

### Debugging aids

| Variable | Effect |
|---|---|
| `PT_LOG` | log channels: `hle` (every Toolbox call), `unimpl` (default), `mem`, `file`, `res`, `gfx`, `snd`, `evt`, `all` |
| `PT_WATCH` | comma list of guest function names to log on entry (with r3–r6 and LR) |
| `PT_SHOT_DIR` | write a BMP screenshot every 2 s (plus palette statistics) |
| `PT_RUN_SECONDS` | exit after N seconds (and report fatal errors on stderr only) |
| `PT_INPUT` | scripted input: `"ms op args; ..."` with `move X Y`, `nudge DX DY` (relative motion in guest pixels, for mouse look), `raw DX DY` (raw mouse counts), `click X Y`, `down`, `up`, `key NAME`, `hold NAME`, `release NAME` (names: letters, `kp0`–`kp9`, arrows, `return`, `space`, `shift`, `ctrl`, `option`, `cmd`) |
| `PT_AUDIO_DUMP` | raw 44.1 kHz stereo s16 capture of the mixer output |

On a crash the runtime prints the faulting guest address and the last 32
guest functions entered.

## v1.2 versus v1.1

`make_symbols.py` places 1,267 of v1.1's 1,295 functions unchanged in v1.2
(the network code moved to the end of the link order), 28 changed or
rewritten, and finds one new helper. The `difference` column of the symbol
file records which. Reading the changed code, v1.2:

* clears the monster and weapon tables before reading a saved game (the save
  then restores its own; v1.1 could carry state over from the game in progress);
* checks doors, switches and access cards against the player who pressed the
  action key, not the local player (matters in network games);
* guards inventory cycling and item use when the player has no items;
* doubles the delay before a dead player can respawn (1 s to 2 s);
* reworks the per-damage-type multipliers applied to damage the player takes
  (which cases are halved or doubled, plus a new 4× case);
* removes dead monsters' and players' bodies outright in network games (the
  flag Marathon 2's source calls `game_is_networked`);
* drops an eye-height adjustment in the physics setup and rewrites
  `closest_point_on_circle`, `build_links_from_objects` and
  `initialize_player_weapons`;
* locks shape pixmaps high in the heap (`HLockHi`, its one new import), part
  of the low-memory work behind `Prime Target LM`.

## How it works

* **Function boundaries** come from the traceback tables (exact start via
  `tb_offset`) or, for v1.2, the symbol file. The 40 KB CodeWarrior runtime at
  the end of the code section has no tables; its entry points come from call
  targets and TVector pairs (code pointer + TOC) in the data section, up to the
  C++ exception index at the very end. Most of those are import glue.
* **Control flow**: branches inside a function become `goto`; `bl` becomes a
  C call; a `b` to another function is a tail call; `blr` is `return`;
  `bctr` is a `switch` over the function's jump-table targets (code pointers
  relocated into the data section), falling back to indirect dispatch.
* **Imports** are called through CodeWarrior's glue like any indirect call;
  the TVector's code address is a magic value routed to the HLE routine.
* **Interrupts**: every loop back-edge is a safe point (`PT_SAFEPOINT`). A
  1 kHz host thread raises a flag and the game thread then runs Time Manager
  and VBL tasks, sound completions and input/presentation, much as the Mac
  ran them at interrupt time but single-threaded. The engine's 30 Hz
  heartbeat is a drift-free extended Time Manager task.
* **Display**: QuickDraw's device colour table and the hardware palette are
  separate, as on real hardware, so the engine's video-driver fades don't
  disturb colour mapping. Each present converts the framebuffer through the
  live hardware palette.
