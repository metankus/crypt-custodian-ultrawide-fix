# Crypt Custodian Ultrawide Fix

[![Download](https://img.shields.io/github/v/release/metankus/crypt-custodian-ultrawide-fix?label=download&style=flat-square)](https://github.com/metankus/crypt-custodian-ultrawide-fix/releases/latest) [![Downloads](https://img.shields.io/github/downloads/metankus/crypt-custodian-ultrawide-fix/total?style=flat-square)](https://github.com/metankus/crypt-custodian-ultrawide-fix/releases)

An **ultrawide / widescreen fix for Crypt Custodian** on PC. It makes the game fill 21:9 screens (3440x1440) and wider ones without stretching: the camera shows more of each room (Hor+), backgrounds, lighting, darkness and weather cover the full width, the HUD can sit at the screen edges and menus stay in the centered 16:9 area. It also shows 120 FPS instead of 60 without changing the game speed.

**[Download the latest version](https://github.com/metankus/crypt-custodian-ultrawide-fix/releases/latest)** (the `.zip` under Assets) and extract it into the game folder. Details below.

## What it does

- Gameplay: the camera is widened to your screen's aspect ratio (Hor+). You see
  more of the world on the left and right; pixels stay square and sharp.
  Backgrounds, lighting, darkness and weather effects cover the full width.
- Gameplay HUD: by default halfway between the screen edges and its original
  position. Can be moved to the edges or kept in the original position - see
  CONFIGURATION.
- Menus (pause, options, map, shrine, equip), dialogue boxes and popups
  stay in the centered 16:9 area, like in the original game. Speech bubbles
  follow the characters over the whole width of the screen.
- Screen fades, transitions, flashes, the vignette and the pause menu
  background cover the full width.
- The title screen, intro, story cutscenes, endings, credits and the Boss Rush
  menu stay 16:9 with black bars, because their art is made for 16:9.
- Switching between fullscreen and a window in the options is handled.
- 120 FPS: the game itself still runs its 60 steps per second, so its speed,
  jumps and timings are unchanged. Between two steps the mod draws one more
  picture with everything halfway: characters, camera, backgrounds and HUD.
  Works on 16:9 screens too. Can be switched off, see CONFIGURATION.

The ultrawide part only does something when the game window is wider than 16:9.
On a 16:9 or 16:10 screen, or in a window (the game keeps its window 16:9), the
picture has the original shape.

## Installation

1. Open the game folder: in Steam, right-click Crypt Custodian >
   Manage > Browse local files.
   (Usually C:\Program Files (x86)\Steam\steamapps\common\Crypt Custodian)
2. Copy version.dll and ultrawide.ini into that folder, next to
   CryptCustodian.exe. Updating from an older version: overwrite both files.
3. Start the game, play in fullscreen (Options > Graphics Options >
   Fullscreen ON) and set Resolution to the 16:9 resolution that has the same
   height as your monitor:

```
Monitor        In-game resolution    You get
3440x1440      2560x1440             3440x1440 (native)
2560x1080      1920x1080             2560x1080 (native)
```

The game only lists 16:9 resolutions. The mod keeps the height of the one you pick and fills the extra width automatically. A height that matches the monitor gives sharp, unscaled pixels; a lower one also works, it is just scaled up and a little softer.

## Configuration (ultrawide.ini)

```
[Ultrawide]
Enabled=1        1 = mod on, 0 = mod off
Hud=between      between = halfway between the edges and the center (default)
                 edges   = HUD at the screen edges
                 center  = HUD in the centered 16:9 area (original position)
HudAspect=0      Width of the area the HUD spreads over with Hud=edges, as an
                 aspect ratio, e.g. 21:9, 2.0 or 16:10. 0 = the whole screen.
                 Useful on very wide screens to keep the HUD closer to the
                 center. Hud=between moves the HUD half of that distance.
Fps=120          120 = 120 pictures per second, 60 = the game's own 60 FPS.
                 Needs a monitor set to 120 Hz or more; on a slower one, or
                 when the PC is too slow for it, the game stays at 60.
```

```
[Debug]
Log=1            1 = write a short ultrawide_log.txt into the game folder
                 (the previous one is kept as ultrawide_log_prev.txt; if the
                 game folder is read-only, the log goes to
                 %LOCALAPPDATA%\CryptCustodianUltrawide instead)
```

Hud and HudAspect can be changed while the game is running: save the file and
the HUD moves within about two seconds. Enabled, Fps and Log need a restart.
The ini file is optional; without it the values above are used. Comments in
the file must be on their own lines (starting with ;), not after a value.

## Uninstall

Delete version.dll, ultrawide.ini, ultrawide_log.txt, ultrawide_log_prev.txt
and ultrawide_crash.dmp (if present) from the game folder.
The mod does not modify any game files or saves, so it can be added or removed
at any time.

## Compatibility

- Made for the Steam version of Crypt Custodian (Windows, Steam build
  15827622, version 1.00200). Other versions are untested.
- Tested at 3440x1440 in fullscreen, in a 16:9 window and switching between
  them in the options. Other resolutions and aspect ratios use the same code
  but are untested.
- Do not combine it with another mod that also uses a version.dll file.
- Linux / Steam Deck (Proton), untested: Proton needs a DLL override. Set the
  game's launch options to:
   ```
   WINEDLLOVERRIDES="version=n,b" %command%
   ```
- If a game update changes the executable, the parts of the mod that patch the
  game's code directly (120 FPS, speech bubble limits, 16:9 cutscene detection,
  fast draw paths) switch themselves off safely and the log says "NOT found",
  "NOT hooked" or "NOT available". Everything else keeps working.
- Works next to other mods that use a different DLL name (for example a
  winmm.dll mod).

## Known issues

- In a window the game always keeps a 16:9 shape, so the mod stays inactive
  there (original look). Use fullscreen for ultrawide.
- Changing the monitor resolution while the game runs is not followed
  completely; restart the game after such a change.
- 120 FPS: frame-by-frame sprite animations and particles still change 60 times
  per second. The picture is shown about 8 ms later than without it. The two
  rooms with a painting you can work on stay at 60 FPS.

## FAQ

**My antivirus complains about version.dll.**

The mod is a proxy DLL that the game loads instead of the Windows
version.dll. It forwards everything to the real one and changes the game's
rendering in memory. Heuristic scanners sometimes flag this technique. The full source code is in this repository.

**Something looks wrong, or the game crashed.**

Please report it with a screenshot, your monitor resolution, the in-game
resolution and the ultrawide_log.txt file from the game folder (after a
crash also ultrawide_crash.dmp).

## How it works

version.dll is a proxy of the Windows system library. When the game starts it
redirects a few GameMaker built-in functions in memory: the camera size and
projection, the application surface, the GUI layer and some draw functions.
Rooms without a camera (menus, cutscenes) get the original 16:9 picture. The
game files on disk are never changed.

The source code can be built with Visual Studio 2022 (C++ x64 build tools) by
running build.bat; the result is build\version.dll.

## Changes

### 1.2.0

- New: 120 pictures per second (Fps=120, on by default). The game's speed is
  unchanged.
- Map screen: checkpoint icons are drawn over the whole width of the screen, not
  only inside the centered 16:9 part. They were hidden by a safety check added
  in 1.1.0.

### 1.1.1

- Fixed: after a death, the cat's eyes (and its shadow and glow) appeared far
  to the right of it for about a second while the respawn transition faded
  out. The same shift hit other sprites during the fade-in after entering a
  room. Sprites are now shifted only while the game really draws into the
  widened transition picture.

### 1.1.0

- Fixed: map markers and key/lock icons that lie outside the map area could
  show in the right and left screen areas of the map screen. Menu and popup
  elements that the game parks outside the original 16:9 area are now never
  drawn on the sides.
- Safer: if a part of the mod fails, only that part switches itself off and
  the game keeps running; a crash of the game leaves ultrawide_crash.dmp and a
  log line for bug reports; the mod loads only into CryptCustodian.exe and
  only once; the log falls back to %LOCALAPPDATA%\CryptCustodianUltrawide when
  the game folder is read-only.
- Checked: death screen, shop, pause menu and map, boss and miniboss rooms,
  the Boss Rush menu, and the Camera Zoom zoom-out values 1.1 to 1.4 in the
  narrowest rooms.
- The log now names the camera size per room (more useful bug reports).

### 1.0.0

- First release.

## More mods

Other ultrawide fixes and mods: [metankus/Mods](https://github.com/metankus/Mods).
