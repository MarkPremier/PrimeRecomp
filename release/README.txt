PRIME TARGET - native Windows port
==================================

Prime Target (WizardWorks/MacSoft, 1996) was a Macintosh-only first-person
game on Bungie's Marathon 2 engine. This is a static recompilation of the
original PowerPC program: the game's own code, translated to run natively on
Windows. No emulator, no Mac ROM.

You need your own copy of the game.


GETTING STARTED
---------------

1. Unzip primetarget.exe and SDL2.dll into a folder of their own. The folder
   needs about 400 MB free.

2. Put your Prime Target CD image in the same folder, then run
   primetarget.exe. (You can also drag the image onto primetarget.exe, or
   just run it and pick the image when asked.)

   Best: a BIN/CUE image of the whole CD. The game's music is CD audio, so
   only a BIN/CUE has it. A data-only image (.iso, .toast, .img) also works,
   but the game will be silent apart from sound effects.

3. The first run copies the game into "game" and "cdaudio" folders beside
   the program (a few seconds). After that the CD image isn't needed.

The port is built from version 1.2 of the game, the version on the retail CD.
Other versions (such as the 1.1 update or the demo) are refused.

Settings and saved games stay in the program's folder ("user" and "game").


CONTROLS
--------

A new player starts with a modern layout and mouse look:

    Mouse               turn and look; left button fires
    W / S               forward / backward
    A / D               slide left / right
    Space / Control     jump / crouch
    E                   action (doors, switches, buttons)
    Shift               run; under water, swim up (hold it, and move
                        forward to climb out at the edge)
    F                   fire (as the mouse button)
    Z / X               glance left / right
    Tab                 overhead map (+ and - zoom it)
    Arrow keys          turn, look up / down
    0 - 9               choose weapon
    Return              use the current inventory item
    \                   show inventory items; [ and ] select previous / next
    F1 - F12            shortcuts to the preferences
    Escape              pause / carry on; while paused, Q ends the game
                        (it asks first)

Preferences > Controls > Configure Keyboard changes any of them. Its Layout
menu has this one, "Modern (WASD)", and the original game's five: "Standard" is
the one the Mac version started with (Marathon's keypad layout: keypad 8 5 4 6
move and turn, X C slide, A Z jump and crouch, Space action, Control fires).
Preferences > Controls also turns the mouse on and off.

If you played an earlier beta your own controls are kept; choose the layout
there to change to it. To start a fresh copy the way the Mac did, set
controls = original in primetarget.ini before the first game.

Mac keys: Left Alt is the Command key; Right Alt or the Windows key is
Option. Alt+Enter toggles full screen.

During a game (Left Alt is Command):

    Alt+P               pause / carry on
    Alt+S               save the game
    Alt+R               revert to the last save
    Alt+Q               end the game and go back to the main menu (it asks
                        first), e.g. to change the Preferences

Full screen: with Preferences > Graphics > Window Size > Full Screen the view
fills your monitor, with the control panel (health, weapon, ammunition, items,
access cards) see-through in the bottom corners; the box for the selected
inventory item appears when there is one. Untick Full Screen HUD beside
it for the Mac's full screen, which had no panel. For the original layout with
the panel under the view, choose 100% and press Alt+Enter (or set
fullscreen = 1 in primetarget.ini, below).

While the game window is active the mouse pointer stays inside it, as it did
on the Mac's full screen. Alt+Tab to get the pointer back for other programs.

Mouse look: Preferences > Controls > Mouse and Keyboard, "Mouse controls view".
The original game turned the mouse into key presses (full-speed turning or
none) and its up/down look flipped back and forth; this port drives the
engine's smooth Marathon 2 mouse look instead. Pushing the mouse forward looks
up.

Mouse look turns at the same speed whatever the window size (the speed it has
full screen).

Frame rate: the game world runs 30 times a second, as on the Mac. The port
draws extra frames in between (up to your display's refresh rate) with the
camera, doors, lifts, monsters and other moving things blended between
updates, as Aleph One does, so everything moves smoothly. Preferences >
Graphics > Smooth Motion switches between this and the original 30 frames per
second. Smooth Weapon (beside it) does the same for the weapon in your hand:
raising, lowering, recoil and the walking bob; untick it for the original
30-a-second weapon. Firing animations keep the original game's speed either way.

Widescreen: on a wide monitor the 3D view is widened to fill it (you see
more to the sides; the middle looks exactly as before). Menus, dialogs and
the control panel stay 4:3 in the middle. It works with Window Size "Full
Screen" and "100%" at high resolution; the widest is about 2.67:1, so 21:9
ultrawide monitors are filled (wider ones keep bars). Preferences > Graphics > Widescreen
switches between this and the original 4:3 (widescreen in primetarget.ini).

Smooth Textures (Preferences > Graphics, in Thousands or Millions of colours)
averages floors and walls in the distance, which were grainy and full of broken
lines, and blends them up close, where they were hard squares. Untick it for the
original, or set smooth_close = 0 to keep only the near squares.

High resolution (experimental): Preferences > Graphics > Window Size has
"Full Screen 1080p", "Full Screen 1440p" and "Full Screen 4K" after the
original sizes; pick the one that matches your monitor. They draw the 3D view
at that many lines (4K: 2160, or about 1700 on a 21:9 monitor), as wide as the
view's shape (2560 or so across at 1440 on a 16:9 monitor), instead of the
original 480 lines scaled up. Detail must be "High Resolution". Everything else (menus, dialogs, the
picture's framing and field of view) is the same as plain Full Screen. The
game draws every pixel itself, sharing the work out over your processor's
cores. If it isn't smooth enough, try smooth_close = 0 (below) or a smaller size.


OPTIONS
-------

The first run writes primetarget.ini beside the program. Remove the ; in front
of a line to change that option:

    mouse_speed = 1.5       faster mouse look (0.5 slower; default 1)
    mouse_invert = 1        pushing the mouse forward looks down
    mouse_lock_y = 1        the mouse only turns left and right; look up and
                            down with the keys
    controls = original     start a fresh copy with the Mac's own controls
    original_mouse = 1      the original game's key-press mouse
    interpolate = 0         the original 30 frames per second (also the
                            Smooth Motion checkbox in Preferences > Graphics)
    smooth_weapon = 0       the weapon in hand moves 30 times a second (also
                            the Smooth Weapon checkbox)
    max_fps = 60            cap the frame rate (default: the display's)
    vsync = 0               don't wait for the display's refresh (may tear)
    widescreen = 0          the original 4:3 view (or a shape, e.g. 16:9;
                            default: the monitor's)
    hires = 1080            the high-resolution 3D view (also Window Size
                            "Full Screen 1080p" / "1440p" / "4K"; 0: the original)
    smooth_textures = 0     distant floors and walls as grainy as on the Mac
    smooth_close = 0        floors and walls near you in crisp squares
    smooth_movies = 0       the movies enlarged in blocks, as on the Mac
    hud = 0                 Full Screen without the control panel (also the
                            Full Screen HUD checkbox)
    hud_scale = 1           a bigger panel in Full Screen (0.4 to 1; default 0.75)
    threads = 1             draw on one processor core (default: up to 8)
    scale = 3               a bigger window (480 lines times this; default 2)
    mouse_grab = 0          let the pointer leave the window
    fullscreen = 1          start filling the monitor

Tip: Preferences > Graphics > Number of Colors > Millions (or Thousands) draws
the game in 32-bit (16-bit) colour instead of 256 colours: smoother lighting.

The campaign is levels 1-28. The vidmaster's cheat from Marathon 2 is still in
the game: hold Command and Option (Left Alt and Right Alt) and choose New Game
to start at any level; 29-40 are the network maps.


FONTS
-----

The classic Mac fonts belong to Apple and are not included. The program draws
text with similar Windows fonts instead. If you have a Mac OS 7.x disk image
from SheepShaver or Basilisk II (a .hfv or .dsk file), put it beside
primetarget.exe and the genuine Mac fonts are used.


KNOWN GAPS
----------

- Network play is unavailable.
- "Hardware Acceleration" stays greyed out, as on most Macs of the time (it
  needed one specific video chip and drew the same picture as Thousands of
  colours).


PROBLEMS
--------

If the program reports an error it shows a message box. When reporting a bug,
say what you were doing and include the message.

Uses SDL2 (zlib licence).
