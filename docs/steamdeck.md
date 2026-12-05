# Native Steam Deck package

This is a Linux x86-64/Vulkan application for SteamOS, with the current async
shader, opaque-draw/pool, profiler and lighting-clear fixes, the libSceNgs2/libSceAudiodec
audio path and SDL3 controller motion. It uses native
rendering at 1920×1080 with a default 30 FPS cap. **No Proton, frame generation or NR.**

For the tested OLED sports profile, add `--sports-30` to the native app's
Steam launch options or run `./Launch-DOAX3.sh --sports-30` in Desktop Mode.
It creates `graphics-oled-sports-mailbox.ini` with fullscreen 1280×720 output on the
1280×800 panel. It disables in-game VSync to select Vulkan Mailbox on the Deck,
enables the shadow atlas fix, and runs two simulation updates
per frame during climbing, volleyball serves, and rallies. Both profiles
use your existing Scarlet save.

On the first sports launch after upgrading from 2026.12.04.2, the launcher
copies the settings from `graphics-oled-sports.ini` and changes VSync to 0
in the new file. Later launches use your edits to the new profile. Under
KWin at 90 Hz, the previous profile alternated between 33 and 67 ms per
frame. Mailbox held 33 ms per frame in a package startup test.

The development launcher accepts `--fps 60` to let Scarlet select its flip
rate per scene. On a Deck OLED in Desktop Mode, the Tranquil Beach climbing
timer advanced 7.5 seconds in 15.2 seconds at the default cap. With
`--fps 60`, the same climb ran at about 53 FPS and the timer advanced
14.0 seconds in 15.6 seconds. The published 2026.12.04.1 launcher predates
this option.

### Sports smoke test on Deck OLED

For steady 30 FPS, use the default 1920×1080 configuration with VSync and
asynchronous shaders enabled and one queued frame. The development launcher
accepts `--fps 30`. These Desktop Mode measurements used private copies of
the same evening save, Niki Beach volleyball and Tranquil Beach climbing.
Frame times come from the runtime's flip timestamps during play.

| Output setting and cap | Volleyball mean FPS / p99 frame time | Climbing mean FPS / p99 frame time | Climb timer / wall time |
|---|---:|---:|---:|
| 1080p, default 30 | 30.0 / 33.52 ms | 30.0 / 33.50 ms | 7.5 / 15.2 s |
| 1080p, guest flip rate, cap 60 | 54.5 / 37.34 ms | about 53 FPS | 14.0 / 15.6 s |
| 720p, guest flip rate, cap 30 | — | 30.0 / 33.50 ms | 10.5 / 21.1 s |
| 720p, guest flip rate, cap 60 | 47.6 / 21.82 ms | 46.8 / 22.31 ms | 16.3 / 21.1 s |

Each volleyball sample covered about 31 seconds. Climbing samples covered
15–21 seconds. The 720p launch selected a 1280×720 scene target, but the
renderer reported zero reduced-size draws in the sampled scenes. Lowering
the output setting gave no throughput gain in these runs. The 30 FPS cap
kept frame intervals steady while the climbing clock ran at half speed.

A local Vulkan prototype also accepts `THEORDER_HOST_PRESENT_FPS=30` with
`--fps 60`. It acknowledges guest flips at the guest rate and limits submissions
to the host swapchain. At 1080p the climbing timer advanced 24.5 seconds in
27.5 seconds of wall time. During a ten-second volleyball sample, Wayland
received 28.7 surface commits per second and the runtime completed 51.7 guest
flips per second. Host frame time was 36.4 ms at the median and 61.1 ms at
the 99th percentile. Full-speed gameplay with steady 30 FPS presentation
remains an open target for that presentation-only approach.

A private Scarlet 1.08 test selected the game's two-update mode during active
rock climbing. With a 1280×720 game image on the OLED's 1280×800 panel and a
30 FPS cap, the climbing timer advanced from 10.3 to 26.5 seconds in 16.14
seconds of wall time. The runtime recorded 484 flips (29.99 FPS), with a
33.34 ms median interval and a 33.39 ms 99th percentile. Selecting the same
mode from startup prevented the autosave notice from accepting input, so this
startup policy is unsuitable for normal menu use.

The development launcher accepts `--sports-30 --fps 30` for Scarlet 1.08.
It selects two gameplay updates during active climbing and during volleyball
serves and rallies, then restores the original mode for other phases. With
the OLED set to 1280×800 and the game at 1280×720, a climb advanced 82.60
seconds in 82.59 real seconds. During an uninterrupted 30-second volleyball
sample the runtime submitted 900 frames and Wayland received 900 surface
commits. The 99th-percentile intervals were 33.40 ms and 33.70 ms respectively.
The serve phase advanced 8.17 seconds in 8.17 real seconds. The pause menu,
controls screen and return to play worked in both sports. These measurements
apply to the local development build.

## Minimal setup

[Download the native candidate](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.12.04.3).
The TAR.GZ and ZIP contain the same app. Checksum files accompany both.

1. Switch to Desktop Mode once and extract the complete native archive.
2. Open `DOAX3-Scarlet/Install-DOAX3.desktop`. Allow/trust launching if KDE asks.
3. Check the detected game/module folders, or select them with Browse.
   Select **Install and add to Steam**.
4. Return to Gaming Mode and launch **DOAX3 Scarlet** from the Non-Steam library.

No terminal, sudo password, system package install or OS read-only-mode change
is required. A file copied through a Windows filesystem may need the desktop
launcher's **Properties → Permissions → Is executable** checkbox enabled once.
The installer restores the application permissions itself.

The installer briefly requests a normal Steam shutdown, waits for it to exit,
backs up its shortcut files and preserves unrelated games, then restarts Steam.
It refuses to modify shortcut files while Steam is running. Steam needs to
have been signed in at least once. Leave **Force compatibility tool** unchecked
and use the Gamepad controller template.

This one-time Desktop setup follows SteamOS's normal non-Steam application
workflow; later launches use Gaming Mode. See
[Valve's Desktop FAQ](https://help.steampowered.com/en/faqs/view/671A-4453-E8D2-323C/).

## Transfer your game data

Public app archives contain no PS4 games, DLC, firmware, saves or shader caches.
Use your own extracted matching base+update and the
[three required system modules](game-files.md).
The installer detects this layout without typing paths:

```text
transfer-folder/
  DOAX3-Scarlet/             extracted native app
  game/CUSA14173/          matching merged base/update; optional addcont inside
  sys_modules/              libSceFiber.sprx, ulobjmgr.sprx, libSceUlt.sprx
```

Both editions can share the transfer folder and module input folder. Their
apps, Steam entries and user state remain separate. The three modules are
copied into the installed application. **Game assets stay in the selected
folder**, so keep that folder or storage drive connected. You can move the
transfer folder to permanent internal/SD storage before installing.

Default application location: `~/Applications/DOAX3-Scarlet`.
Default saves/settings/cache/logs: `~/.local/share/doax3-scarlet/`.
Existing app directories are refused rather than overwritten. For an update,
choose a new application parent/folder; the separate savedata stays in place.
Transfer Windows savedata separately while the game is closed. Rebuild shader
caches on the Deck rather than transferring Windows/GPU-specific caches.

## Packaging and validation

The portable folder plus graphical installer avoids requiring AppImage/FUSE or
a Flatpak sandbox. Both TAR.GZ and ZIP artifacts are generated. Prefer TAR.GZ
when transferring through Linux because it preserves executable permissions.
An archive is not a Valve store installation or a Deck Verified certification.

Source/build details: [native packaging instructions](../source/packaging/steamdeck/BUILD.md).
Recorded checks and hardware limits: [steamdeck-validation.json](steamdeck-validation.json).
Each app includes `share/source-version.json`, dependency locks, notices,
`LICENSE` and `SOURCES.txt`. The source revision links to the corresponding
public repository snapshot. Build-machine paths are removed from compiled
source-location strings, SDK prefixes inside the bundled libraries are relocated,
and proprietary inputs are rejected during bundling.
