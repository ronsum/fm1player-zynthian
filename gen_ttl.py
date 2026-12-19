#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Writes fm1player.ttl for the cores found in a directory (*.fm1core, sorted: the plugin lists them in the same
# order, and the Firmware port's value is the index).   gen_ttl.py OUT.ttl CORES_DIR
import os, sys
version = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "VERSION")).read().strip()
major, minor, micro = (int(n) for n in version.split("."))
out_path, cdir = sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else "cores")
ids = sorted(f[:-len(".fm1core")] for f in os.listdir(cdir) if f.endswith(".fm1core")) if os.path.isdir(cdir) else []
if not ids:
    ids = ["none"]
HEAD = """@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .
@prefix atom:  <http://lv2plug.in/ns/ext/atom#> .
@prefix midi:  <http://lv2plug.in/ns/ext/midi#> .
@prefix doap:  <http://usefulinc.com/ns/doap#> .
@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .
@prefix rdf:   <http://www.w3.org/1999/02/22-rdf-syntax-ns#> .\n@prefix state: <http://lv2plug.in/ns/ext/state#> .\n@prefix pprops: <http://lv2plug.in/ns/ext/port-props#> .\n@prefix urid:  <http://lv2plug.in/ns/ext/urid#> .

<urn:fm1player:lv2>
    a lv2:Plugin , lv2:InstrumentPlugin ;
    doap:name "FM1Player" ;
    lv2:minorVersion %d ;
    lv2:microVersion %d ;
    doap:license <https://www.gnu.org/licenses/gpl-3.0.html> ;
    rdfs:comment "Plays FM-1 firmware cores (FM1VST *.fm1core modules) as an LV2 instrument: pick the firmware and patch with the banks and presets (LV2 state); the knobs and buttons are ports." ;
    lv2:requiredFeature urid:map ;
    lv2:extensionData state:interface ;
    lv2:optionalFeature lv2:hardRTCapable ;
    lv2:port [
        a lv2:InputPort , atom:AtomPort ;
        atom:bufferType atom:Sequence ;
        atom:supports midi:MidiEvent ;
        lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI in" ;
    ] , [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 1 ; lv2:symbol "out_l" ; lv2:name "Out L" ;
    ] , [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 2 ; lv2:symbol "out_r" ; lv2:name "Out R" ;
    ]"""
ports = []   # (symbol, name, default, min, max, extra[, "out"])
ports.append(("level", "Level", "0.7", "0", "1", ""))
ports.append(("notes", "Notes as keys", "0", "0", "1", "lv2:portProperty lv2:integer , lv2:toggled ;"))
# The endless knobs are nudge ports: -1 / 0 / +1, a trigger (the host puts it back to 0 after each run), see fp_enc_role.
for s, n in [("select", "Select"), ("algorithm", "Algorithm"), ("k1", "Knob 1"), ("k2", "Knob 2"), ("k3", "Knob 3"), ("k4", "Knob 4"), ("presets", "Presets")]:
    ports.append((s, n, "0", "-1", "1", "lv2:portProperty lv2:integer , pprops:trigger ;"))
for s in ["FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"]:
    ports.append(("btn_" + s.lower().replace("-", "_dn").replace("+", "_up"), "Btn " + s, "0", "0", "1", "lv2:portProperty lv2:integer , lv2:toggled ;"))
# What each knob turns now (see fp_kn_val in fm1player_lv2.c): <knob>_set writes an absolute value (a trigger resting at
# -100000), <knob>_val / _min / _max report it (min == max: nothing there, the knob only nudges). A host that knows the
# convention (zynthian) shows the knob as a value with that range while there is one, and hides <knob>_set. (Not
# pprops:notOnGUI: jalv then leaves the port out of its controls, and its console cannot set it.)
KNOBS = [("select", "Select"), ("algorithm", "Algorithm"), ("k1", "Knob 1"), ("k2", "Knob 2"), ("k3", "Knob 3"), ("k4", "Knob 4"), ("presets", "Presets")]
for s, n in KNOBS:
    ports.append((s + "_set", n + " set", "-100000", "-100000", "100000", "lv2:portProperty lv2:integer , pprops:trigger ;"))
for suffix, what in [("_val", "value"), ("_min", "minimum"), ("_max", "maximum")]:
    for s, n in KNOBS:
        ports.append((s + suffix, n + " " + what, "0", "-100000", "100000", "lv2:portProperty lv2:integer ;", "out"))
out = HEAD % (minor, micro)
for i, (s, n, d, lo, hi, extra, *direction) in enumerate(ports):
    out += " , [\n        a lv2:%sPort , lv2:ControlPort ;\n        lv2:index %d ; lv2:symbol \"%s\" ; lv2:name \"%s\" ;\n        lv2:default %s ; lv2:minimum %s ; lv2:maximum %s ;\n%s    ]" % ("Output" if direction else "Input", 3 + i, s, n, d, lo, hi, ("        " + extra + "\n") if extra else "")
out += " .\n"
open(out_path, "w").write(out)
print(len(ports) + 3, "ports,", len(ids), "firmware(s):", ", ".join(ids))

# ---- banks and presets: one bank per firmware, one preset per patch -------------------------------------------------
# A preset is the firmware's id (and its index, for older plugins) plus the patch (LV2 state; no ports) (the number of
# steps from power-on, see fm1player_lv2.c).
# NAMES: the label of the bank. COUNT: how many patch presets to list. 100 (FMini) and 71 (Felucca) are the lengths of the
# patch lists, measured by stepping until the screen repeats; the other firmwares are not measured yet, so they list a
# short run of steps ("Step NN") that recall exactly but do not stand for known patch numbers. Raise a count once known.
NAMES = {"choralroot": "ChoralRoot", "coralflower": "CoralFlower", "echofield": "Echofield", "felucca": "Felucca",
         "fmini": "FMini", "grimm": "GR!MM", "mutabledreams": "Mutable Dreams", "vector37": "Vector37", "zen1": "ZEN-1"}
# PATCHES: the firmware's own patch names, read off its screen, in order; the Presets value of the Nth is N-1.
PATCHES = {"coralflower": """FM INIT|FM BRASS|FM PAD|FM MARIMBA|FM ORGAN|FM PLUCK|FM DX TINE|FM BRASS SECT|FM BELLS|FM CLAVINET|FM STRINGS|FM SYNC LEAD|FM HARP|FM STEEL DRUM|FM PIANO|FM HALO PAD|FM SPARKLE PAD|FM VOX PAD|FM BLOOM PAD|FM WAVE PAD|FM ICE PAD|VA INIT|VA LUSH PAD|VA WARM PAD|VA GLASS PAD|VA SLOW STRINGS|VA ENSEMBLE STR|VA SYNTH BRASS|VA SOFT BRASS|VA POLY KEYS|VA PWM KEYS|VA CLAV|VA SOFT LEAD|VA HOLLOW|VA BELLS|VA SWEEP PAD|VA SOFT AAH|VA ORGANISH|VA MORPH PAD|VA VINYL KEYS|VA WIDE STRINGS|VA CLOUD PAD|VA SHIMMER|VA BREATH PAD|VA TAPE STRINGS|VA AURORA|VA GLOW PLUCK|VA DREAM BELLS|VA HAZE|VA STAR KEYS|VA PWM PAD""".split("|")}
PATCHES["fmini"] = "MINI LEAD|I FEEL ARP|LUSH STRINGS|ROTARY ORG|CRYSTAL BELL|DUB STAB|CS-80 BRASS|SPACE DRONE|TANGERINE|E.PIANO|EMERSON|NUMAN|HAMMER|FIFTHS|RAVE ARP|ACID LEAD|PULSE HERO|TITAN|FUZZ LEAD|GROWL|MOOG FLUTE|G-FUNK|SINE SOLO|BANKS|OBOE|SOLO VIOLIN|DREAMER|WHISTLE|MELLOW PULSE|SAX LEAD|MOOG BASS|CHAMELEON|SUB BASS|WOBBLE BASS|OCTAVE PUMP|SEQ BASS|REESE|RUBBER|FUZZ BASS|WONDER BASS|SOLINA|WARM PAD|JUNO PWM|CHOIR|SWEEP PAD|ANGELS|ECLIPSE|PULSE PAD|CELLOS|AIR PAD|MOOG BRASS|JUMP BRASS|TRUMPET|FRENCH HORN|BRASS STAB|BRASS SWELL|HORN RIFF|TROMBONE|FLUGEL|FANFARE|PLUCK SAW|MARIMBA|KALIMBA|FUNK ARP|NYLON|STEELDRUM|8-BIT ARP|PIZZICATO|POP PLUCK|HARP|CLAVINET|PIPE ORGAN|SYNTH PIANO|HARPSICHORD|VIBES|WURLY|TUBULAR|MUSIC BOX|ACCORDION|FARFISA|DARK DRONE|STAR DUST|ALIEN CHOIR|GLASS HARP|OCEAN TIDE|PULSAR|IRON DRONE|GHOST SEQ|HORROR|SINGING BOWL|JET SWEEP|THUNDER|WIND|SIREN|TELEPHONE|POWER UP|LASER ZAP|HELICOPTER|ROBOT|UFO".split("|")
PATCHES["felucca"] = "ANALOG ACID|ANALOG SINE KEY|ANALOG RAVE|ANALOG SUB BASS|ANALOG PLUCK|ANALOG BRASS|ANALOG WIND|ANALOG STRINGS|FM6 TINE EP|FM6 BELL|FM6 FM BASS|FM6 BRASS|FM6 PAD|FM6 MARIMBA|FM6 ORGAN|FM6 PLUCK|PHASE BRASS|PHASE ORGAN|PHASE STRING|PHASE RESO|PHASE BELL|PHASE WIRE|LOFI PULSE LD|LOFI WAVE BASS|LOFI ARP 8BIT|LOFI WAVE LEAD|LOFI STEP LEAD|SAMPLE PIANO|SAMPLE FLUTE|SAMPLE SAX|VOICE CHOIR AAH|VOICE VOX LEAD|VOICE WOW BASS|VOICE WHISPER|TRIO FAT BASS|TRIO ARP LEAD|TRIO SYNC LEAD|TRIO RING BELL|TRIO CHIP CHOIR|WHEEL FULL ORGAN|WHEEL JAZZ PERC|WHEEL GOSPEL|WHEEL SOFT FLUTE|WHEEL ROCK DRIVE|GRAIN CLOUD PAD|GRAIN GLITCH|GRAIN FROZEN|GRAIN SHIMMER|PHYS BELL TREE|PHYS MARIMBA|PHYS PLUCK|PHYS BOWED METAL|PHYS KALIMBA|PHYS HAND DRUM|PHYS TOMS|PHYS DRONE STRING|PHYS HARP|NOISE WIND|NOISE RAIN|NOISE ARCADE|NOISE METAL|SLICE CHOP|SLICE STUTTER|DRUM DRUM KIT|DRUM DEEP KIT|DRUM TIGHT KIT|DRUM PERC KIT|ANALOG SAW LEAD|ANALOG SOFT PAD|ANALOG SQR BASS|ANALOG PWM STR".split("|")      # (Felucca's screen shows no number: they are numbered from 01 in the order the knob steps)
PATCHES["choralroot"] = "INIT|TINE EP|FM BELL|FM BASS|BRASS|FM PAD|MARIMBA|FM ORGAN|FM PLUCK|DX TINE|BRASS SECT|SOLID BASS|BELLS|DX MARIMBA|CLAVINET|DRAWBARS|STRINGS|GLASS PAD|SYNC LEAD|HARP|KALIMBA|FLUTE|STEEL DRUM|SAW BASS|TUBULAR|PIANO".split("|")
# Echofield steps through 16 user slots (U01..U16: empty until saved on the firmware) and then 15 factory presets (F01..F15),
# then wraps. LABELS gives its labels in that order (the Presets value is the position); the bank sorts F before U.
LABELS = {"echofield": ["U%02d (user slot)" % (i + 1) for i in range(16)] + ["F%02d %s" % (i + 1, n) for i, n in enumerate("FELT CLOUDS|GLASS CHOIR|DUST LIGHTS|WARM TIDE|SLOW TAPES|DEEP WATER|RAIN CATHEDRAL|KALIMBA STEPS|HYMN|BREATH CHOIR|NIGHT CURRENT|GLASS RAIN|BROKEN STARS|FAR BROADCAST|INIT".split("|"))]}
PATCHES["grimm"] = "MONK DRONE|ABYSS|IRON LUNG|TOMB HUM|STATIC PRAYER|DEEP WELL|CRYPT PAD|ASH VEIL|FROZEN HALL|LAST LIGHT|MOSS|BLACK VELVET|IRON BELL|FUNERAL CHIME|RUST GONG|GLASS HARP|BOWED BELL|SHRINE|FUNERAL ORGAN|CHAPEL|DEAD HARPSICHORD|MUSIC BOX|CATHEDRAL KEYS|BONE PIANO|WRAITH|LANTERN|SPIDER PLUCK|LUTE|CANDLE|WIND THRU STONE|CHOIR OF GHOSTS|MONKS|WHISPER CHORUS|VIGIL|HOLLOW HYMN|HAUNTED STRINGS|DUNGEON BRASS|WAR HORN|CELLO GRAVE|SORROW STRINGS".split("|")      # (its power-on screen is outside the cycle of 40: the first patch is one step on)
PATCHES["mutabledreams"] = "Velvet Mist|Soft Machines|Six Kicks|Resonant Field|Waxed Strings|Porcelain After Hours|Ochre Circuit|Particle Estuary|Parchment Circle|Six Brushes|Wool Lanterns|Stillwater Room|Pearl Fern|Dub Estuary|Static Meadow|Silk Estuary|Hearth Letters|Slow Altitude|Velvet Circuit|Ferns At Dusk|Cedar String Table|Chapel of Fog|Odd Islands|Linen Evening|Open Door Session|Slow Monolith|Winter Rosin|Midnight Traction|Moonstone Vessel|Six Leaves|Pearl Lagoon|Nylon Postcards|Fracture Bloom|Gourd And Footsteps|Honey Lagoon|Basement Current|Low Horizon|Worn Cassette|Low Lantern Dub|Paper And Glass|Skin And Stone|Satin River|Silt Cassette|Soft Pressure|Violet Bow Arc|Mellow Canopy|Ochre Observatory|Palm Almanac|Deep Tundra|Noctiluca|Tape Sleepwalk|Warm Current Chords|Basalt Steps|Candle Drift|Bamboo Estuary|Dust Ritual|Warm Shelter|Weathered Choir|Four Bows By Firelight|Night Transit|Quiet Arrival|Held Breath|Sub Lantern|Clockwork Fern|Tape Constellation|Ember Chamber|Warm Current|Dust Afterglow|Saltglass Drift|Six Skins|Blue Cavern|Apricot Night Bus|Dust Archive|Saltwind Cathedral|Copper Motor|Noise Forest|Nylon Courtyard|Clay Skipping|Midnight Soil|Wooden Clocks|Breathing Vault|Clay Dub Step|Broken Fern|Reed Observatory|Bamboo Breath Quartet|Neon Moss|Silt Telegraph|Soft Canopy|Odd Tide|Snowglass|Kiln Dub|Basalt Motor|Moon Meadow|Courtyard Conversations|Ancient Air|Copper Voltage|Midnight Harmonium|Mallets Under Ochre|Skipping Stones|Wind Atlas|Night Valve|Lantern Current|Clay Planetarium|Uneven Tide|Saffron Current|Felt Observatory|Clay Ensemble|Moss in Seven|Reed Sanctuary|Earth Current|Pale Currents|Clay Key Conversation|Soft Static|Skin In The Mist|Tilted Rain|Wooden Atrium|Woolen Pulse|Low Drum Circle|Still Horizon|Hands on Terracotta|Palmwood Steps|Submerged Sun|Broken Compass|Walnut Courtyard|Reed And River|Soft Industry|Glass River|Dawn Without Edges|Loose Gravity|Blue Meditation|Clay Polymeter|Velour Transit|Fractal Steps|Terracotta Orbit|Under Glass|Bellows At First Light|Velour Pressure|Palm Circle|Still Water|Warm Circuit|Distant Shelter|Night Conveyor|White Coast|Low Lantern|Wooden Aurora|Night Hearth|Ember Veil|Pastel Stream|Understory Cello|Cedar Hearth|Signal Marsh|Hollow Valley|Cloud Chamber|Palm Current|Polyrhythm Bay|Wood and Hide|Breathing Room|Obsidian Tide|Stone Language|Willow Haze|Rosin And Paper|Lowland Dub|Afterimage Dub|Beneath the Ice|Clay Basin|Moss Eclipse|Cassette Orchard|Open Clearing|Amber Rest|Quiet Hands|Ebb Circuit|Moonlit Wool|The Quiet Library|Four Floors Below|Silt in Glass|Paper Breaks|Porcelain Tide|Breath Garden|Paper Constellation|Quiet Lanterns|Soft Current|Glass Wings|Attic Pulse|Cedar Rain|Cedar Comets|Shifting Cells|Honey Tine Session|Ochre Procession|Velvet Observatory|Copper Step|Hands Into Clouds|Tidal Roots|Evening Paper|Dustlight Caravan|Salt Film|Tiny Constellation|Velour Dawn|Woolen Steps|Stone Chimes|Pollen Cathedral|Pebbles In Felt|Cedar After Rain|Copper Grove|Distant Tide|Ribbon Orchard|Moss Resonance|Ember Valley|Felt Labyrinth|Coral Pulse|Return Home|Willow Cloister|Mica Drift|Tobacco Dub Club|Woodland Bells|Aerial Grove|Tidepool Choir|Seed Dispersal|Warm Transit|Violet Harmonics|Branching Paths|Submerged Engine|Silver Marsh|Dust In Sunlight|Hearth Post Office|Mycelium Drift|Soft Solstice|Velvet Sundial|Glass Orchard|Deep Meridian|Silt Meditation|Blue Hour Choir|Quartz Footpath|Murmur Reef|Rubber Current|Linen Horizon|Rainforest Dew|Paper Lanterns|Copper Silk Rain|Tidal Chapel|Moss Substation|Shoreline Radio|Crackle Estuary|Dawn Ritual|Sunlit Path|Bell Orchard|Cotton Current|Cedar Rainfall|Morning Orbit|Salt Echo|A Window Left Open|Amber Stillness|Amber Arpeggio|Cedar Lantern|Root Network|Terracotta Relay|Willow Shelter|Night Orchard|Living Sand|Cedar Sleep|Cloud Atlas|Still Lake|Amber Fog|Floating Petals|Honey Dusk|Glass Monsoon|Blue Canopy|Quiet Orchard|Woodland Prayer|Luminous Rest|Piano in the Moss|Blank Biome|Tidal Semaphore".split("|")      # (read off its screen, OCR checked by eye; its list stops at both ends, 272 scenes)
# ZEN-1 has three scenes in a cycle; it powers on on Sakura, one step on is Koi, then Hotaru.
LABELS["zen1"] = ["Sakura", "Koi", "Hotaru"]
PATCHES["vector37"] = """NEBULA PAD|ORBIT BASS|GLASS BELLS|TALKING|DEEP DRONE|PLUCK STEP|SYNC LEAD|SPACE STATION|WAVE ORBIT|PPG GLASS|SPIRO PAD|ACID BASS|KALIMBA|STAR LEAD|TIDE DRONE|METAL PERC|WARM STRINGS|PWM PAD|CHOIR AAH|DRAWBAR ORGAN|E.PIANO|HARP|MARIMBA|MUSIC BOX|SUB BASS|FM BASS|BASS SEQ|SAW ARP|BRASS SWELL|FLUTE LEAD|NIGHT WIND|DRUM KIT""".split("|")
DIGITS = {"coralflower": 3, "vector37": 2, "fmini": 2, "felucca": 2, "choralroot": 2, "grimm": 2}
BASE = {"fmini": 0, "choralroot": 0}
OFFSET = {"grimm": 1}                                     # the Presets value of the first patch (steps from power-on; default 0)                                       # the number of the first patch on the firmware's screen (default 1)                 # the width of the patch number in the label (they sort alphabetically)
COUNT = {"fmini": 100, "felucca": 71, "coralflower": 51, "vector37": 32, "choralroot": 26, "echofield": 31, "grimm": 40, "mutabledreams": 272, "zen1": 3}
LABEL = {"fmini": "Patch", "felucca": "Patch"}
DEFAULT_COUNT = 16
# CATALOG: what the plugin knows of each firmware, by id: (bank label, patch offset, [preset labels]). It is written to the
# bundle as patches.txt, from which the plugin rewrites presets.ttl when it is loaded (fp_presets_write in fm1player_lv2.c):
# the banks then follow the cores actually found. A firmware not in it gets a bank named after its id and DEFAULT_COUNT
# presets "Step NN". presets_ttl() and fp_presets_write must make the same text (test/harness.c compares them).
def label(fid, k):
    if fid in LABELS:
        return LABELS[fid][k]
    if fid in PATCHES:
        return "%0*d %s" % (DIGITS.get(fid, 3), k + BASE.get(fid, 1), PATCHES[fid][k])
    return "%s %02d" % (LABEL.get(fid, "Step"), k)
CATALOG = {fid: (NAMES[fid], OFFSET.get(fid, 0), [label(fid, k) for k in range(COUNT.get(fid, DEFAULT_COUNT))]) for fid in NAMES}

def ttl_str(t):
    return t.replace("\\", "\\\\").replace('"', '\\"')

def presets_ttl(ids, catalog):
    plug = "<urn:fm1player:lv2>"
    ttl = ("@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .\n@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .\n"
           "@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .\n@prefix state: <http://lv2plug.in/ns/ext/state#> .\n")
    for fi, fid in enumerate(ids):
        name, offset, labels = catalog.get(fid, (fid, 0, ["Step %02d" % k for k in range(DEFAULT_COUNT)]))
        bank = "<urn:fm1player:bank:%s>" % fid
        ttl += "\n%s a pset:Bank ; lv2:appliesTo %s ; rdfs:label \"%s\" .\n" % (bank, plug, ttl_str(name))
        for k, lab in enumerate(labels):
            ttl += ("<urn:fm1player:preset:%s:%03d> a pset:Preset ; lv2:appliesTo %s ; pset:bank %s ; rdfs:label \"%s\" ;\n"
                    "    state:state [ <urn:fm1player:lv2#firmware_id> \"%s\" ; <urn:fm1player:lv2#firmware> %d ; <urn:fm1player:lv2#patch> %d ] .\n"
                    % (fid, k, plug, bank, ttl_str(lab), fid, fi, k + offset))
    return ttl

outdir = os.path.dirname(os.path.abspath(out_path))
with open(os.path.join(outdir, "patches.txt"), "w") as f:
    f.write("# FM1Player: the banks and presets of the firmwares it knows (made by gen_ttl.py). One line a firmware, tab separated:\n"
            "# id, bank label, patch offset (the Presets value of the first), the preset labels separated by |\n")
    for fid in sorted(CATALOG):
        name, offset, labels = CATALOG[fid]
        assert not any(c in t for t in [fid, name] + labels for c in "\t|\n"), fid
        f.write("%s\t%s\t%d\t%s\n" % (fid, name, offset, "|".join(labels)))
man = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "manifest.ttl")).read()
open(os.path.join(outdir, "manifest.ttl"), "w").write(man)
if ids != ["none"]:
    open(os.path.join(outdir, "presets.ttl"), "w").write(presets_ttl(ids, CATALOG))
    print("banks:", len(ids), "presets:", sum(len(CATALOG.get(i, (0, 0, [0] * DEFAULT_COUNT))[2]) for i in ids))
else:   # no core: a presets.ttl with no bank, so the manifest's reference to it still resolves
    open(os.path.join(outdir, "presets.ttl"), "w").write("@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .\n")
