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
  Presets) as *nudge* ports (integer -1 / 0 / +1, default 0, `pprops:trigger`: a change to +1 / -1 turns the knob one
  detent; the host is to reset the port to 0 after each run, see "Nudge ports" below), and 14 button ports (a rising edge
  presses). Then, per knob, what it sets now: `<knob>_set` (a trigger input) and `<knob>_val` / `_min` / `_max` (outputs),
  see "Dynamic ranges" below.
- Each firmware's flash image is kept in `~/.fm1player/<id>/flash.bin`.

## Nudge ports (the knobs), and what zynthian-ui would need

The FM-1's knobs are endless, so each knob port is a *nudge*: `lv2:integer`, `pprops:trigger`, `lv2:minimum -1`,
`lv2:maximum 1`, `lv2:default 0`. A change of the port to +1 turns the knob one detent clockwise, to -1 one detent
anticlockwise; 0 does nothing. LV2 has no "relative" property for a control port; a trigger port is what it does have, and
`pprops:trigger` says the host resets an input port to its default after the `run()` that saw it. A trigger whose range is
-1..+1 around a default of 0 is therefore unambiguous: a bidirectional trigger, i.e. a nudge. The plugin also copes with a
host that does not reset it (a change of direction still turns the knob), but then two nudges the same way count as one.

What zynthian-ui (oram) does today, and what it would need:

- `zynthian_lv2.get_plugin_ports` already reads `is_trigger`. `zynthian_engine_jalv` makes a trigger port a one-label
  ("trig") controller, and `zynthian_controller.set_value` sends the value and then sets its own copy to `value_min`
  without sending that to jalv. So the port stays at the last value, and the controller only nudges up from -1.
- Detect the nudge: `is_trigger and is_integer and min < 0 < max` (the default is 0). Make that controller an
  `is_nudge` one whose `nudge(val)` sends `+1` for `val > 0` or `-1` for `val < 0`, shown as a fixed label (e.g. "< >")
  rather than a value, and not saved in snapshots (its value means nothing).
- Reset to 0 *in a later period* than the +1 / -1: if both reach the plugin before the same `run()`, it sees no change.
  The clean place is jalv: after each `run()`, put every `pprops:trigger` input port back to its default (the LV2 spec's
  meaning; it fixes every trigger port, not only these). Without that, zynthian-ui can send 0 before a nudge in the same
  direction as the last one, at least one period before the +1 / -1.
- MIDI learn: map a CC in a relative mode (`zynthian_controller` already decodes relative modes 1..4) to one nudge per
  step, and an absolute CC to the sign of its change.

## Dynamic ranges (what each knob sets now)

An FM-1 knob sets a different thing on each screen, and LV2 port ranges are fixed. So for each knob port `<knob>` the
plugin has:

- `<knob>_val`, `<knob>_min`, `<knob>_max` (control outputs): what the knob sets on the screen showing now, from the
  core's knob map (`fm1core.h`: `param_epoch()`, `knob_target(role)`, `params[]`), refreshed every 16 ms of device time.
  `min == max` (0, 0): nothing to show (a navigation knob, a menu, or a core with no map): the knob is only a nudge.
  Presets: the patch list of patches.txt (0 .. count - 1, the patch the plugin has stepped to) when the firmware is in it.
- `<knob>_set` (a trigger input, `lv2:integer`, resting at -100000, below any range): sets that value, through the
  parameter's own `set()` (the firmware's panel path), or for Presets by stepping to that patch. Not `pprops:notOnGUI`:
  jalv leaves such ports out of its controls, and its console could not set it.

Cores with a knob map: ChoralRoot, Felucca, VZ-riban (its map is in the VZ-riban repository, `fm1core/core_vz1.c`).

zynthian-ui (the `riban` changes to `zynthian_engine_jalv`, generic, not FM1Player's): a controller `<sym>` with a
`<sym>_set` trigger is a *dynamic range* controller. The engine polls `monitors` (10 Hz) and, while
`<sym>_max > <sym>_min`, gives the controller that range and value (`zynthian_controller.set_engine_range`): the GUI
encoders, an absolute MIDI CC and its feedback (an APC40 LED ring) then follow the real value, and changes go to
`<sym>_set` (the last of a fast turn only). Without a range it is the nudge again. Its value is not kept in snapshots.

Names and value texts: a firmware keeps most values as steps (Felucca: resonance 0..127) and shows them its own way ("0 %" ..
"100 %", cutoff "30 Hz" .. "16.0 kHz"). After the frame in `/dev/shm/fm1player_<pid>` the plugin publishes, for each
knob, the name of what it sets (the parameter's `name`: "E6 RES") and the text of each of its values (its `text()`, or
the patch names for Presets; up to 256 values), written again when what the knob sets changes. The widget gives the
knob's controller that name (and the title on screen) and the texts as labels, with the values as ticks, while the
controller's range is the one they are for: it then shows what the FM-1 screen shows, and the range, MIDI and feedback
stay the steps. Without a range the controller has its own name again ("Knob 2"). (Layout: `LBL_OFF` in `fm1player_lv2.c`.)

## Licensing, for an image

Every firmware stays under its own licence (NOTICE lists them; all are GPL-3.0-only or GPL-compatible: MIT, MPL-2.0,
Apache-2.0, CC0, SIL OFL fonts). A built core is GPL-3.0-only as a whole, which Zynthian's GPL-2.0-or-later code can be
combined with. If an image ships built cores, it becomes the distributor of them: carry the source (or a written offer), the
licence texts and the notices for each firmware that is included. The firmware trees contain them (LICENSE, LICENSING.md,
LICENSES/). Trademarks (FM-1, Felucca, Mutable Instruments, DX7) are their owners'.

## Suggestions for including it

1. **Build at image time, pinned.** Build the plugin and the chosen cores when the image is made, from the commits in
   `build_cores.sh` / `build_extra_cores.sh`, and decide which cores to include (`sh build.sh --source zen1 felucca ...`). A smaller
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
