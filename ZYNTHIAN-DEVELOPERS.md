# FM1Player: notes for the Zynthian developers

Copyright (C) 2026 Ronald Summers and contributors. GPL-3.0-only (LICENSE, NOTICE).

## What it is

An LV2 instrument (`urn:fm1player:lv2`) that plays the firmwares of the M-VAVE FM-1 (an open-hardware-style 27-key FM
synth with a 240 x 240 screen) as loadable modules, and a Zynthian widget that shows the running firmware's own screen.
The firmware cores are built from their authors' repositories (nine are supported: ChoralRoot, CoralFlower, Felucca,
FMini, GR!MM, Echofield, Mutable Dreams, Vector37, ZEN-1); the Firmware port selects one, and it can be changed while
playing.

## What is in the package

| File | |
| --- | --- |
| `fm1player_lv2.c`, `fm1player.map`, `Makefile`, `manifest.ttl`, `gen_ttl.py` | the plugin; `gen_ttl.py` writes `fm1player.ttl`, `patches.txt` (the patch names) and `presets.ttl` (banks and presets) for the cores in `cores/`. The plugin rewrites `presets.ttl` at load for the cores it finds, so the bundle must be writable for the banks to follow added or removed cores; zynthian-ui regenerates a plugin's presets cache when its TTL files are newer than the cache (`zynthian_lv2.refresh_plugin_presets_cache`) |
| `widget/zynthian_widget_fm1player.py`, `widget/zynthian_widget_fm1player.html` | the widget (a `zynthian_widget_base` subclass) and its help page, copied into the plugin bundle and declared in its `manifest.ttl` (`zyngui:widget`, apiVersion 1, `zyngui:help`) |
| `.github/`, `tools/`, `package/`, `VERSION` | CI build and releases (with the cores and their sources), the zynthian package (Plugins/FM1Player) |
| `build.sh`, `build_cores.sh`, `build_extra_cores.sh`, `webcore/`, `zen1core/` | download the firmwares at pinned commits and build each as a `*.fm1core` module; the adapters are small C shims |
| `fm1core.h` | FM1VST's core interface (ABI 5 / 6), unchanged |
| `test/` | a host harness (loads the .so as an LV2 host would, plays and switches firmwares, checks audio and the published screen) and a widget test |

No firmware source and no binaries are in the source tree. The CI releases of zynthian/fm1player (installed by the
zynthian package) do contain the nine built cores, with their corresponding source (`fm1player-firmware-sources.tar.xz`
in each release, `SOURCES.txt` in the bundle), `LICENSE` and `NOTICE`.

## How it works

- One plugin instance per process (a core's state is static); Zynthian runs each chain's plugin in its own jalv process.
- A worker thread drives the device clock (1 ms ticks, a screen frame every 15 ms, audio in 128-frame blocks at 44.1 kHz) and
  feeds an audio ring that `run()` reads, resampling linearly when the host rate differs. `run()` itself does no
  firmware work, so its cost does not depend on the firmware.
- The screen is published to `/dev/shm/fm1player_<pid>` (mode 0600, a sequence counter around the pixels, RGB888); the
  widget maps it and paints a canvas.
- Control ports: Level, Firmware (enumeration), Notes as keys, the seven panel knobs (Select, Knob 1..4, Algorithm,
  Presets) as *relative* ports (a change of value = that many detents), and 14 button ports (a rising edge presses).
- Each firmware's flash image is kept in `~/.fm1player/<id>/flash.bin`.

## Licensing, for an image

Every firmware stays under its own licence (NOTICE lists them; all are GPL-3.0-only or GPL-compatible: MIT, MPL-2.0,
Apache-2.0, CC0, SIL OFL fonts). A built core is GPL-3.0-only as a whole, which Zynthian's GPL-2.0-or-later code can be
combined with. If an image ships built cores, it becomes the distributor of them: carry the source (or a written offer), the
licence texts and the notices for each firmware that is included. The firmware trees contain them (LICENSE, LICENSING.md,
LICENSES/). Trademarks (FM-1, Felucca, Mutable Instruments, DX7) are their owners'.

## Suggestions for including it

1. **Build at image time, pinned.** Build the plugin and the chosen cores when the image is made, from the commits in
   `build_cores.sh` / `build_extra_cores.sh`, and decide which cores to include (`sh build.sh zen1 felucca ...`). A smaller
   default set with the rest optional keeps the image and the licence notices small. Moving a pinned commit is a deliberate
   step: these firmwares change often. The core ABI is versioned, so a mismatch is detected at load.
2. **Snapshots.** The biggest gap: a firmware's own sounds and settings live in `~/.fm1player/` and are not part of a Zynthian
   snapshot. Moving the data under Zynthian's user-data folder and adding the LV2 state extension would let snapshots
   restore them.
3. **Controller pages.** Done: the ports are in six LV2 port groups of four (Main, Knobs, Mode, Edit, Play, Keys),
   ordered with `lv2:displayPriority` (`gen_ttl.py`).
4. **Real-time.** The worker thread has no real-time priority or CPU affinity yet; this is worth tuning on a Pi 4 with the
   heavier firmwares (Mutable Dreams, Echofield).
5. **More than one instance** would need a private copy of the core's module per instance (what FM1VST does).
6. **Linux build upstream.** The cores build on Linux with two small changes to FM1VST's recipes (a linker version script
   instead of the macOS exported-symbol flag, and a no-op `os/lock.h`); `build_cores.sh` applies them to a copy. Upstreaming
   them would remove the patching.
7. **Not carried over:** the FM-1's LED lights (the widget shows the screen only), MIDI out, Mutable Dreams' Bluetooth.
   Store objects over 3840 bytes are not saved for the fm1-base firmwares.

## What has and has not been tested

- On a real Zynthian (Raspberry Pi 4, aarch64, Debian trixie): the plugin and widget, built on the device, with all nine
  firmwares; reported working by the author.
- On x86-64 Linux: the host harness (all nine cores in one clean build: screen, audio, live firmware switching, no NaNs, few
  underruns) and a probe of each core.
- Not tested: CPU load limits of the heavier firmwares under a busy chain, other Zynthian versions than the author's, and a
  real FM-1. Vector37's FM-1 mode is described by its author as experimental.
