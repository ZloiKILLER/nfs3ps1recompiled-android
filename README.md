# NFS III: Hot Pursuit (PS1) — Android recompilation

A static recompilation of Need for Speed III: Hot Pursuit, the 1998 PlayStation
game, for Android.

The game's MIPS code is translated to C++ automatically, ahead of time, and compiled
for ARM. It is neither a port from source code nor a decompilation: the logic is
still the PlayStation program, function by function. The console around it (the
graphics, geometry and sound chips, the pads, the disc, the memory cards) is
reproduced by a runtime on SDL3 and OpenGL ES. Of about 2,800 functions 70 are
written by hand: those that talk to the hardware, and those that draw the world, for
widescreen and a longer draw distance.

On top of that there is a launcher, touch controls, split screen with two gamepads,
races at the full refresh rate of the screen and an improved picture. Every improvement has
its own switch, and one button brings back the look of the PS1.

The PC version of the game is a separate project:
[nfs3recompiled-android](https://github.com/ZloiKILLER/nfs3recompiled-android).

<img src="screenshots/title.jpg" alt="the title screen" width="49%">
<img src="screenshots/launcher.jpg" alt="the launcher" width="49%">
<img src="screenshots/car-select.jpg" alt="choosing a car" width="49%">
<img src="screenshots/race-touch.jpg" alt="racing on the touch controls" width="49%">
<img src="screenshots/race-camera.jpg" alt="a widescreen race" width="49%">
<img src="screenshots/split-screen.jpg" alt="split screen for two players" width="49%">
<img src="screenshots/old-tv.jpg" alt="the CRT filter" width="49%">
<img src="screenshots/display.jpg" alt="the display settings" width="49%">

## What it adds

- **Picture:** 240p to 1440p, true color, texture filtering, anti-aliasing, steady
  polygons without warped textures, a real depth test for cars and scenery, smooth fences, trees and gauges, soft shadows
  and lights, distance haze, a CRT filter.
- **View:** real widescreen without stretching, cars and scenery always in full
  detail, draw distance two or four times the original, for two players as well.
- **Speed:** 30, 60, 120 or as many pictures a second as the screen can show. The
  race itself stays the same.
- **Controls:** on-screen buttons you can move and resize, also during a race; two
  gamepads; Android TV remotes.
- **Launcher:** 19 languages, several disc images side by side, import and export of
  memory card saves, export of logs, updates from this page's releases.

## Playing

You need:

- a device with Android 6.0 or newer, an ARMv7 or ARMv8 processor, and OpenGL ES 2.0
  graphics or better;
- an image of your own disc: the American (SLUS-00620), European (SLES-01154) or
  Japanese (SLPS-01593) release. CHD, BIN, ISO, IMG, PBP, ECM and ZIP files all work.

1. Copy the image to the phone.
2. Install the app from
   [Releases](https://github.com/ZloiKILLER/nfs3ps1recompiled-android/releases),
   open it, tap **Choose disc image** and pick the file.
3. Play.

Split screen needs a gamepad for the second player.

This is an early version. It has been tested on one phone, a Galaxy S20+ with
Android 13.

How it works, building it, and the formats it reads: [TECHNICAL.md](TECHNICAL.md).

Need for Speed III: Hot Pursuit is the property of Electronic Arts. This
repository contains no game content.
