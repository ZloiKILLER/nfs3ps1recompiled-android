# NFS III: Hot Pursuit (PS1) — Android: technical details

A static recompilation of the PlayStation version of **Need for Speed III: Hot
Pursuit** for Android. The game's program is translated from the console's MIPS
machine code to C++ on a computer, and that C++ is compiled for the phone. Nothing
is interpreted or translated while the game runs.

The launcher and the application around the game come from
[nfs3recompiled-android](https://github.com/ZloiKILLER/nfs3recompiled-android),
the port of the PC version.

## How it is made

1. `tools/recomp/extract.py` takes the two files with the game's code (the
   program and `FRONT.BIN`) out of a disc image and checks their SHA-256.
2. `tools/recomp/gen.py` finds the functions and writes one C++ function for each,
   `F_<address>(Ctx &)`, into `work/gen`. The console's registers are locals, its
   memory is one array.
3. Functions that talk to the hardware or draw the world are replaced by the
   runtime's own: `tools/recomp/native.txt` lists them, `runtime/native_*.cpp` has
   them. A replaced function can still call the translated one (`T_...`).
4. `tools/recomp/tuned.txt` lists numbers inside the game's code that a setting may
   change, such as how far away a car is still drawn.

The generated code is not in the repository. It is made from your own disc.

| Part | Files |
|---|---|
| Processor's registers, memory, helpers of the generated code | `runtime/psx.*`, `runtime/ops.h` |
| Geometry chip (GTE) | `runtime/gte.*` |
| Graphics chip: commands to primitives | `runtime/gpu.*` |
| Drawing with OpenGL ES 3 and 2 | `runtime/gpu_gles.cpp`, `runtime/gpu_gles2.cpp`, `runtime/gles_common.h`, `runtime/gles_fast.h` |
| Drawing on a second processor core | `runtime/gpu_queue.*` |
| Sound chip | `runtime/spu.*` |
| BIOS functions, start, events, memory cards, movies | `runtime/bios.cpp`, `boot.cpp`, `events.*`, `memcard.*`, `movie.*` |
| Disc images and editions | `runtime/disc.*`, `runtime/edition.cpp` |
| World and cars farther, wider and finer | `runtime/native_world.cpp`, `runtime/native_road.cpp`, `runtime/native_fine.cpp` |
| Window, pads, sound output, log | `runtime/android_main.cpp`, `runtime/sound_queue.h`, `runtime/journal.*` |
| Launcher, touch controls, settings | `android/app/src/main/java/dev/nfs3ps1/port` |

## Editions

| Edition | Serial | Library |
|---|---|---|
| USA, also Greatest Hits and the Collectors' Edition | SLUS-00620 | `libmain.so` |
| Europe, six languages | SLES-01154 | `libmain_europe.so` |
| Japan, "Over Drivin' III" | SLPS-01593 | `libmain_japan.so` |

Each has a program of its own, so each has a translation of its own. The launcher
tells them by the serial in `SYSTEM.CNF`. The program and `FRONT.BIN` are also
compared by CRC-32: a patched image is refused, because the code in it is not the
translated one. The Japanese trial disc (SLPM-80298) is not supported.

All addresses in the sources are those of the American edition.
`tools/recomp/editions.py` finds the same places in the others by the code around
them, and `places_japan.txt` has the ones it cannot find.

The European edition runs at 60 beats a second here instead of 50, so it plays as
fast as the American one.

## Disc images

What a file is gets decided by what is in it, not by its name.

| Format | Notes |
|---|---|
| CHD | |
| BIN, IMG, MDF, NRG | sectors of 2352, 2368 or 2448 bytes, or of 2336 |
| ISO | 2048 bytes a sector; such an image has no sound for the movies |
| PBP | one disc, not encrypted |
| ECM | |
| ZIP | the launcher takes the image out while importing |

A CUE, CCD or MDS file only describes the image beside it and is not needed. 7z,
RAR, CSO and ZSO are refused with a message that says why.

Images are kept in `/sdcard/Android/data/dev.nfs3ps1.port/files`. They can also be
copied there by hand.

Memory cards are plain 128 KB files (`.mcr`, `.mcd`, `.mc`). The launcher also
imports `.gme`, `.vgs` and `.mem`.

## The picture

These are the switches in Display, and **Make it look like the PS1** turns the
picture back.

- **Resolution:** 1 to 6 times the original. **Automatic** takes the screen's height
  divided by 240, at most 3, and at most 2 on televisions, on devices with less than
  3 GB of memory and with slow graphics chips. A new installation starts with it and
  with **No polygon jitter** on; an update changes neither.
- **No polygon jitter:** the GTE rounds points to whole pixels and textures ignore
  depth. The runtime keeps the exact point beside each rounded one. The game itself
  still gets the rounded numbers. With it the edges inside a texture with holes, such
  as fences and trees, are blended with what is behind. In a race the same exact
  points give each pixel a depth, so a far part no longer shows in front of a near
  one. The PS1 has no depth buffer: it paints whole polygons from the far to the near.
- **Widescreen:** the camera's matrix is squeezed, not the finished picture, so the
  game also keeps what is at the sides. The HUD stays at its edges. Squeezed into 240
  lines its small letters lose whole strokes, so **Automatic** takes at least twice the
  original resolution here.
- **Draw distance:** 680 m or 1360 m, with every block of the track to the sides.
  It also applies to both halves of the split screen. At the longest setting a replay
  with one player shows 2848 m, as its cameras look much farther along the track.
- **Maximum detail:** the finest form of cars and scenery at any distance.
- **True color, texture filtering, anti-aliasing.** Anti-aliasing on OpenGL ES 2
  needs `GL_EXT_multisampled_render_to_texture`. Texture filtering also works in the
  menus, where a glyph never picks up its neighbors in the texture. The videos, the
  loading picture and the showcase photos are enlarged with a bicubic filter.
- **Smooth HUD:** an xBR filter for the 16-color pictures of the instruments.
- **Soft shadows and lights:** a car's shadow is drawn as a finer mesh with soft edges,
  a light's glow as a round spot whose brightness is worked out for each pixel.
- **Distance haze:** its color is taken from the sky and the hills of the track.
- **CRT Filter:** scan lines and color fringes, off by default.
- **Frame rate:** the game draws a race about 30 times a second at any setting, so
  its physics and effects stay the same. Above 30 a second thread draws, on a core of
  its own. It keeps the game's last picture and draws it again for each refresh of the
  screen, with the camera and every car moved to where they are at that time
  (`redraw.h`, `gpu_queue.h`). What is shown is a little more than one of the game's
  pictures behind it. With **No polygon jitter** on, what does not change from one of
  these pictures to the next stays on the graphics chip, and only the places of the
  corners are sent again. **Max** uses all the refreshes of the screen, 90, 144 or 165 Hz
  as well. A device that is too slow for that shows a picture at every second or third
  refresh.

One switch changes how the picture is made, not how it looks:

- **Skip hidden pixels** (experimental, on by default): solid polygons are drawn from
  the front to the back with a depth test. The depth is the order the game draws in,
  so the result is the same. With **No polygon jitter** on, races use the real depth
  instead, whatever this switch says.

**Show FPS** (Advanced, off by default) puts the number of pictures that reached the screen
in the last second at the top of it, in menus and movies too.

OpenGL ES 2 is the default: it is faster on the tested phone and works on more
devices. If it cannot start, the game goes over to OpenGL ES 3. What needs no
filtering or smoothing is drawn with a short shader of its own.

## Logs

The log is `game.log` in the folder of the images. With **Debug mode** (Advanced) on
it has everything: a line a second about pictures and sound, and one for each press.
With it off, it is written only when the game stops with a message or crashes.
**Data → Logs** exports or shares it as a ZIP together with information about the
device.

## Updates

Once a day, when the launcher starts, it asks GitHub which release is the latest
(`AppUpdater.java`; **Advanced → Updates** switches that off or checks at once). A
newer one is offered under Play. Its APK is downloaded and checked: the same package,
the same signing key, a higher version code. Then Android's installer gets it, and
Android asks once to allow that. Nothing is sent but the request itself.

For this to go on working a release needs the tag `vX.YY`, one APK called
`nfs3ps1-release-X.YY.apk`, the same signing key and a higher `versionCode`.

Older versions of Android need some care: 9 to 12 read the signature of a downloaded
APK only when asked in the old way, 11 closes the app when it gets the permission, and
6 and 7.0 do not know the certificate of GitHub's file server, so
`res/raw/github_roots.pem` has it.

## Building

On Windows, with Python 3, CMake, Ninja, LLVM, JDK 17, the Android SDK
(`ANDROID_HOME`, or its path in `android/local.properties`) and NDK 28.2.13676358:

```
python tools/recomp/extract.py "path to the disc image"
python build.py gen
python build.py apk
```

`extract.py` takes several images. Editions whose image was not given are left out
of the application; the American one is always needed. `gen` writes the C++ into
`work/gen*`. `apk` builds the release for arm64-v8a and armeabi-v7a, signs it with
the computer's Android debug key and puts it at `build/nfs3ps1.apk`.

Gradle is called with `--offline`. For the first build run
`gradlew.bat assembleRelease` once in `android`, so that it can fetch the libraries.

SDL3 and libchdr are in `third_party`.

## Checks

`python build.py test` builds the game without a window and plays the game with it:
menus, races to the finish, two players, saves, movies, for every edition there is.
The disc images have to be in the project's folder for that. `python build.py
compare` builds `gpu_compare`, which runs on a phone and compares what its graphics
chip draws with the software renderer.
