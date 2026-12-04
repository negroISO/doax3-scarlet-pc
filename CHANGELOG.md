# Changelog

Releases are published under [Releases](https://github.com/negroISO/doax3-scarlet-pc/releases). Each entry lists the host build, the source commit, what changed and the commits it contains. Game data is never included in a release.

## Current main after the 2026-12-02 releases

Release updates:

- [Native Windows candidate — 2026-12-04.1](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/windows-native-2026.12.04.1)
- [Native Steam Deck candidate — 2026-12-04.1](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.12.04.1)
- [Native Windows candidate — 2026-12-02](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/windows-native-2026.12.02)
- [Native Steam Deck candidate — 2026-12-02](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.12.02)

- **Standard sampler.** The runtime now accepts the standard sampler setup,
  waveform-block, exit-loop, and related parameter IDs
  (`0x10000000`–`0x10000005`) in addition to the custom sampler IDs
  (`0x40010000`–`0x40010005`). Rack `0x1000` also uses the documented 48-byte
  sampler state layout. This aligns Scarlet with the Fortune fix for a game
  dump that uses the standard sampler rack, targeting [issue #3](https://github.com/negroISO/doax3-scarlet-pc/issues/3).
- **Audio.** Waveform block repeat counts (including endless loops) are
  honoured, skip samples are reapplied on every pass, and
  `THEORDER_NGS2_PARAMS=2` is parsed as a real log level.
- **Audio.** NGS2 output-port volume changes are ramped across the render
  grain, and the default PCM/ATRAC9 makeup gain is reduced from 1.5 to 1.25
  (about +1.9 dB).
- **Linux build.** The NGS2 parameter log no longer depends on GCC-rejected
  type-punning, and a reusable native Linux package workflow is included.
- **Tests.** The Windows DMA-barrier fixture no longer redefines runtime
  symbols supplied by the shared GPU test stubs.
- **Steam Deck.** Output-resolution changes now use the startup resolution on
  GPUs without the live-resolution capability, and the in-game menu marks them
  as requiring a restart. This targets the black-screen flicker reported when
  switching output resolutions on the Deck in [issue #2](https://github.com/negroISO/doax3-scarlet-pc/issues/2).

## Native Steam Deck candidate — 2026-12-02

Release [steamdeck-native-2026.12.02](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.12.02) · source [c580e42](https://github.com/negroISO/doax3-scarlet-pc/tree/c580e42f90b73286154c121e0a22d659695f9d48) · host `theorder-probe` (Linux x86-64)

The 2026-12-01 package rebuilt with the audio routing fix (see the Windows candidate above); same layout, bundler and checks (verify-package.py, isolated Vulkan check, GLIBC ≤ 2.34, no build-machine paths). Linux audio was only exercised through the build machine's silent backend; the routing itself was validated on the Windows build.

## Native Steam Deck candidate — 2026-12-01

Release [steamdeck-native-2026.12.01](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.12.01) · source [3cd58ed](https://github.com/negroISO/doax3-scarlet-pc/tree/3cd58ed6f22244025a1bdb29508c7ef35faca68c) · host `theorder-probe` (Linux x86-64)

Linux native build of the current source, packaged with `source/packaging/steamdeck/bundle.py`: frozen launcher and installer, the stripped host and GPU library, and 71 bundled libraries with their SDK prefixes relocated to `/usr`. `share/source-version.json` in the package records the source revision and included fixes. Needs your own extracted base + 01.08 update and system modules.

Changes since the 2026-10-26 package:

- **Audio, mixer, controller motion and add-on logging** as in the Windows candidate above; the runtime code is shared and identical on both platforms.
- **Headless presentation.** `THEORDER_HEADLESS=1` renders to offscreen images through SDL's dummy video driver, so a display-less machine can run the game for smoke tests and frame-time measurements; `THEORDER_PAD_FILE` scripts the input.
- **Build.** The Linux build script refuses a GPU build tree configured without the path map, which had left absolute build-directory paths in the library's source-location strings; the bundler relocates SDK prefixes inside every bundled library and records the conda-pack version.
- **Validation.** `verify-package.py` and `check-isolated.sh` pass on the package: install to a path with spaces, frozen CPU/Tcl startup, desktop entry, archive integrity, GLIBC at most 2.34, and a Vulkan submit/readback with the build SDK hidden. The packaged host ran headless on a Linux build machine with a Pascal GPU: title scene at a stable 30.0 FPS with the cap and about 585 FPS uncapped, no faults. Not tested on Steam Deck hardware; Linux audio was only exercised through the machine's silent timer backend. Details: [docs/steamdeck-validation.json](docs/steamdeck-validation.json).

Commits: 87e977a audio: implement libSceNgs2 + libSceAudiodec (decoder + mixer) · 2cd6ab7 content: log skipped add-ons (category/content-id/duplicate) · 254a032 ngs2: fix log_lock self-deadlock in Audiodec create; DeleteDecoder NID · cdf4ea7 ngs2: Audiodec Decode/Delete receive the ctrl pointer in arg2 · ff2379d pad: implement motion sensor (SDL gyro + accelerometer) for scePad · ca57b30 ngs2: honor per-port volume, return the stored matrix, add param diagnostics (#7) · 0d06123 docs: describe audio, add-on logging and motion sensor changes · cafaa72 gpu: THEORDER_HEADLESS=1 renders to offscreen images without a window · a4ecb1b packaging: record the audio, motion and headless fixes in the Steam Deck package manifest · 9a61a63 packaging: refuse a GPU build tree configured without the path map · 3cd58ed Source hygiene: drop tool-name references from the notes, the FSR patch trailer and the ignore list

After the package: c311652 gpu: THEORDER_HEADLESS_DUMP captures presented frames offscreen (creating `<dir>/trigger` writes `<dir>/frame_<n>.bmp`; shows which scene a scripted headless run reached). Build-host tooling only.

## Native Windows candidate — 2026-12-02

Release [windows-native-2026.12.02](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/windows-native-2026.12.02) · source [6e5b879](https://github.com/negroISO/doax3-scarlet-pc/tree/6e5b879) · host `theorder-probe.exe`

Same package layout as the 2026-12-01 candidate (prebuilt host, repository source, portable launch tools, MSYS2 CLANG64 runtime DLLs with `SOURCES.txt`), rebuilt with the audio routing fix.

- **Audio routing.** Every sampler voice is routed through its seven output ports like NGS2: port volume × level matrix into the patched bus (submixer, reverb, mastering) or the system mix, busses in dependency order, only the ports the rack has. The previous mixer kept one matrix per voice, multiplied all port volumes together and copied unbound ports to the output at full volume, which is why the Voice and Music sliders did nothing, matrices for different ports overwrote each other (crackles) and several voices came out several times too loud ([Fortune issue #7](https://github.com/negroISO/doax3-fortune-pc/issues/7)).
- **Levels.** Flat +3.5 dB makeup on the game's own gain structure (`THEORDER_NGS2_PCM_GAIN` / `THEORDER_NGS2_AT9_GAIN`, default 1.5) instead of ×3 / ×0.5; a headless scripted run through title and menus peaks at −11 dBFS with no clipping.
- **Diagnostics.** `THEORDER_NGS2_PARAMS=1` logs volume, matrix, port-matrix and patch writes in full; `=2` adds per-grain level and routing lines and lifts the block log bound. `GetPortInfo`/`GetMatrixInfo` return the stored values.
- Still open: beach ambience dropping out after a while (needs a `THEORDER_NGS2_PARAMS=2` log from the moment it stops); quieter voices during beach activities (please confirm with this build).

Commits: a60a18d ngs2: log port matrices, patches, callbacks and unbounded stream blocks · 6e5b879 ngs2: route voices through their output ports (volume, matrix, patch) like NGS2

## Native Windows candidate — 2026-12-01

Release [windows-native-2026.12.01](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/windows-native-2026.12.01) · source [3ac1637](https://github.com/negroISO/doax3-scarlet-pc/tree/3ac16370bccd13fafb509f8eb282a955512fff1c) · host `theorder-probe.exe`

Prebuilt Windows x64 host with the repository source, the portable launch tools and the 99 MSYS2 CLANG64 runtime DLLs it imports (`SOURCES.txt` in the archive lists each with package, version, license and upstream). Built with `tools/Package-Windows.py`. Needs Python 3.11+, a Vulkan driver and your own extracted base + 01.08 update and system modules.

Changes since the 2026-10-26 snapshot (the runtime code is shared with the Fortune repository):

- **Audio.** libSceNgs2 and libSceAudiodec are implemented: ATRAC9 decoding and sampler-voice mixing feed the audio render buffers. Scarlet imports the same system libraries; audio was verified on Fortune (title, main menu and island) and is not yet verified on Scarlet.
- **Audio mixer.** Per-port volume gains apply to every voice and the volume matrix is returned to the game; `THEORDER_NGS2_PARAMS=1` logs volume/matrix changes, queued blocks and stream progress. The voice-volume and ambience reports in Fortune issue [#7](https://github.com/negroISO/doax3-fortune-pc/issues/7) are still open.
- **Controller.** SDL3 gyroscope and accelerometer data drives the `scePad` motion fields (orientation integrated from the gyro, acceleration in g, angular velocity in rad/s, clamped to the console limits; enable, reset, deadband and tilt-correction calls implemented; sensor streams restart on reconnect). Needs a DualShock 4 or DualSense; not yet verified on hardware.
- **Add-on content.** Folders the scanner skips are logged with the reason (category, content id, duplicate label).
- **Tools.** `tools/Package-Windows.py` builds the release archive from the tracked tree, the host and its DLL closure, and refuses any game, save or cache payload.

Game speed at a 60 FPS presentation is unverified, so the launcher stays at 30 FPS.

Commits: 87e977a audio: implement libSceNgs2 + libSceAudiodec (decoder + mixer) · 2cd6ab7 content: log skipped add-ons · 254a032 ngs2: fix log_lock self-deadlock in Audiodec create; DeleteDecoder NID · cdf4ea7 ngs2: Audiodec Decode/Delete receive the ctrl pointer in arg2 · ff2379d pad: implement motion sensor (SDL gyro + accelerometer) for scePad · ca57b30 ngs2: honor per-port volume, return the stored matrix, add param diagnostics (#7) · 0d06123 docs: describe audio, add-on logging and motion sensor changes · 3f56fd6 tools: add Package-Windows.py · 5ca90c9 tools: match payload scan on file names and directory segments · 3ac1637 tools: derive the release asset prefix and adapters from the profile and host directory

## Native Steam Deck candidate — 2026-10-26

Release [steamdeck-native-2026.10.26](https://github.com/negroISO/doax3-scarlet-pc/releases/tag/steamdeck-native-2026.10.26) · source [e544377](https://github.com/negroISO/doax3-scarlet-pc/tree/e544377fab63a50b9f8b63818dfef3bac1da4386)

Linux native build with the async shader retention/permutation, opaque-draw pool-freeze, profiler submission and lighting-clear fixes, plus the desktop installer that adds the game to Steam. Audio was not implemented in that snapshot. See the release notes and [docs/steamdeck.md](docs/steamdeck.md).
