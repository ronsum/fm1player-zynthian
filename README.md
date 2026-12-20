# FM1Player: FM-1 firmwares as an LV2 instrument for Zynthian

One LV2 instrument that plays FM-1 firmware **cores** (`*.fm1core`, the loadable modules of
[FM1VST](https://github.com/Quixotic7/FM1VST)) on Zynthian (Raspberry Pi 4, aarch64, Debian trixie) or any LV2 host, with a
Zynthian widget that shows the firmware's own 240 x 240 screen. Pick the firmware with the **Firmware** port.

Nine firmwares are supported: ChoralRoot, CoralFlower, Felucca, FMini, GR!MM, Echofield, Mutable Dreams, Vector37 and
ZEN-1 (FM1VST has recipes for about 30 more). All nine have been tested on a Zynthian.
Licence: GPL-3.0-only (`fm1core.h` is FM1VST's, GPL-3.0-only). See LICENSE and NOTICE.
For the Zynthian developers: ZYNTHIAN-DEVELOPERS.md.

The source contains no firmware: the build scripts download each firmware from its author's own repository at a pinned
commit and build it. The GitHub releases (and the zynthian package, which installs them) are built that way by the CI
workflow, with all nine cores, and are made only for version tags (`vX.Y.Z`). **The release bundles contain the compiled
firmware cores.** Each firmware keeps its own licence (see `NOTICE`). Each release carries the cores' corresponding source
(`fm1player-firmware-sources.tar.xz`, listed with their commits in `SOURCES.txt` in the bundle, plus the release's "Source
code" archive for FM1Player's own source and build scripts), and each bundle carries `LICENSE`, `NOTICE`,
`SOURCE-OFFER.txt` and a `licenses/` folder with the firmwares' licence texts.

FM1VST itself is a macOS plugin (JUCE). Its firmware cores are plain C behind a small C ABI, so this plugin loads
them directly and drives the device clock the way FM1VST's engine does (`engine/device.cpp`), with no JUCE.

## Files

| file | what |
|---|---|
| `fm1player_lv2.c` | the plugin: device clock on a worker thread, audio ring, MIDI / knob / button queue, screen to shared memory, per-core flash persistence, live firmware switching |
| `fm1core.h` | FM1VST's core ABI (ABI 5 and 6 are loaded) |
| `build.sh` | the plugin bundle with the firmwares you choose (none by default, `--all`): downloads them from the current release, else builds them with the two scripts below; then `make bundle` |
| `build_cores.sh` | builds ChoralRoot, CoralFlower, Felucca, FMini and GR!MM on Linux from FM1VST's recipes into `cores/` |
| `build_extra_cores.sh`, `webcore/`, `zen1core/` | build Echofield, Mutable Dreams, Vector37 and ZEN-1 from their own repositories (small adapters over their emulators / firmware apps) |
| `gen_ttl.py`, `manifest.ttl`, `fm1player.map` | the LV2 bundle description (the .ttl lists the cores found in `cores/`) |
| `widget/zynthian_widget_fm1player.py`, `widget/zynthian_widget_fm1player.html` | the Zynthian widget (the whole control-view canvas, like the Zen-1 widget) and its help page, declared in `manifest.ttl` (`zyngui:widget`) and copied into the bundle |
| `VERSION` | the plugin version (X.Y.Z; `lv2:minorVersion` / `lv2:microVersion` in the .ttl; release tags are `vX.Y.Z`) |
| `test/harness.c`, `test/test_widget.py` | host tests |
| `.github/workflows/build.yml` | CI: builds the bundle with all the cores for x86_64 and arm64 (Debian trixie) and runs the host test on every push; publishes `vX.Y.Z` releases (tags only) |
| `tools/firmware_sources.sh` | `SOURCES.txt` and the firmware source tarball of a release |
| `tools/collect_licences.sh` | copies the firmwares' licence texts into the bundle's `licenses/` folder |
| `package/`, `tools/package_pr.py` | the zynthian package (catalog [zynthian-packages](https://github.com/zynthian/zynthian-packages), Plugins/FM1Player) and the tool that sets a release in it and sends it to the catalog |

## Install from webconf

Install the **FM1Player** package (Plugins) in webconf -> Software -> Packages: it installs the CI bundle, with the nine
firmwares, and enables the plugin. Add "FM1Player" as an instrument in a chain. To build it yourself instead, read on.

## Copy the package to the Zynthian and unpack it

On your computer, in the folder that holds `fm1player-zynthian.tar.gz` (replace `zynthian.local` with your Zynthian's
host name or IP address if it differs):

    scp fm1player-zynthian.tar.gz root@zynthian.local:/root/

Then log in to the Zynthian and unpack it in the root user's home directory:

    ssh root@zynthian.local
    cd /root
    tar xzf fm1player-zynthian.tar.gz
    cd fm1player

## Build and install on the Zynthian

Run these in the SSH session, in `/root/fm1player`.

1. Install what the build needs:

        apt update
        apt install -y build-essential cmake git lv2-dev python3-pil python3-fonttools

2. Build the plugin bundle (`build/fm1player.lv2`) with the firmwares you choose; the **Firmware** port lists exactly
   the ones included. With no firmware named, the bundle has none (add cores later, see below):

        sh build.sh                       # no firmware
        sh build.sh --all                 # all nine
        sh build.sh zen1 grimm felucca    # or only the ones you name
        sh build.sh --list                # the names: choralroot coralflower felucca fmini grimm
                                          #            echofield mutabledreams vector37 zen1

   Each firmware is first taken from FM1Player's current release (the bundle for this machine's architecture,
   x86_64 or arm64; `FM1_RELEASE=vX.Y.Z` picks another release, `FM1_RELEASE_REPO=owner/repo` another repository).
   One that cannot be downloaded is built from its own repository at a pinned commit (a few hundred MB, and some
   minutes on a Pi 4). `--source` builds them all from source, with no download (as the CI does).

3. Install the plugin (the bundle has the widget and its help page in it):

        rm -rf /zynthian/zynthian-plugins/lv2/fm1player.lv2
        cp -r build/fm1player.lv2 /zynthian/zynthian-plugins/lv2/

4. The first time: enable the plugin in Webconf -> Engines, restart the UI, and add "FM1Player" as an instrument in a chain.

To change the set of firmwares later, run `sh build.sh` again with the names you want (it replaces what was built before),
then repeat step 3. The banks (one per firmware, one preset per patch) follow the cores found: each time the plugin is
loaded it rewrites the bundle's `presets.ttl` for them (only when that changes), from `patches.txt` (the patch names it
knows; a firmware not listed there gets a bank named after its id with 16 presets "Step NN"). So a core can also be
added or removed in the bundle's `cores/` (or `$FM1_CORES`, `~/.fm1player/cores`) without a rebuild: load the plugin
again and the banks follow (zynthian reads them again when the file changes; other hosts may need a rescan).
`FM1_PRESETS_WRITE=0` stops the rewrite (e.g. for a read-only bundle; `presets.ttl` is then the one made at build). Presets and saved
snapshots keep the firmware by its id (the core's file name without `.fm1core`), so adding or removing a core does not
change which firmware they load; one whose core is gone leaves the running firmware as it is. (States saved by v0.2.2
and earlier hold only the firmware's position in the alphabetical list, and are read that way.)

Cores are looked for in `$FM1_CORES`, then `<bundle>/cores`, then `~/.fm1player/cores`.

## Playing it

The controls come in six pages of four (LV2 port groups): Main (Firmware, Select, Presets, Algorithm), Knobs
(Knob 1..4), Mode (FX, SEL, ENV, LFO), Edit (EDIT, GLO, HOME, SAVE), Play (ARP, SEQ, PLAY, REC) and Keys (OCT-, OCT+,
Notes as keys, Level).

- **Firmware**: which core runs. Changing it saves the old core's flash and powers the new one on (a second or two of silence).
- **Notes as keys**: off (default): MIDI goes to the firmware's own MIDI input, as on the unit over USB (its NOTES IN setting
  decides what notes do). On: notes 53..79 (F3..G5) press the panel's 27 keys with their velocity.
- **Level**: the MASTER pot. **Select, Knob 1..4, Algorithm, Presets**: the panel's endless knobs as nudge ports:
  integer -1 / 0 / +1, default 0, `pprops:trigger`. A change to +1 turns the knob one detent clockwise, to -1 one detent
  anticlockwise; the host puts the port back to 0 after each run (LV2 trigger), so there is no end. A Presets nudge is
  counted like a preset's patch, so saving a preset after it recalls the same patch (it does not go below the power-on patch).
- **Btn FX .. OCT+**: the 14 buttons; a 0 -> 1 change presses the button for 60 ms of device time.
- **What each knob sets now**: for each knob, `<knob>_val`, `<knob>_min` and `<knob>_max` outputs give the value and range
  of what it sets on the screen showing now, and a `<knob>_set` trigger input (resting at -100000) sets it. They come from
  the core's knob map (`knob_target()`: ChoralRoot, Felucca and VZ-riban have one; a knob that navigates, or a core with
  no map, uses a 0..127 fallback range: its value is the plugin's own count of the nudges and sets (not read from the
  firmware), and a set moves the knob by the difference). Presets has the firmware's patch list (patches.txt) as its
  range; without a patch list it has min = max = 0 and stays a nudge. A host
  that knows the convention (zynthian-ui, see ZYNTHIAN-DEVELOPERS.md) shows such a knob as a value with that range, so an
  absolute MIDI knob and its LED ring follow the real value.
- Sounds and settings the firmware saves live in `~/.fm1player/<core>/flash.bin` (`$FM1_DATA` to move them).

## Limits

- One instance per process (cores keep their state in C globals). Zynthian runs each chain's plugin in its own process, so
  several chains work, each with its own firmware.
- Only what the knobs set is exposed (see above): its name and value texts reach Zynthian through the widget (the
  controller is named after the parameter, its values shown as the firmware's text). This needs a Zynthian whose engine
  supports dynamic ranges (`zynthian_engine_jalv`, so far the testing branch); on other versions the knobs keep their own
  names (Knob 1..4).
- A firmware may legitimately show an empty screen (ChoralRoot's chord view with nothing held is black).
- The audio ring keeps about 35 ms ahead, on top of the host's period.
- The firmware's MIDI output (what the unit sends to a computer) is not forwarded.
- The FM-1's LED lights are not shown (the widget shows the screen only).
- Echofield and Mutable Dreams run their fm1-base browser emulator natively, Vector37 its FM-1 panel simulation (its author
  calls the FM-1 mode experimental) and ZEN-1 its firmware app behind a small platform layer. For Echofield and Mutable
  Dreams a saved item larger than 3840 bytes is not kept, and Mutable Dreams' Bluetooth is not available.
