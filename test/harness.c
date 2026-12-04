/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* A minimal LV2 host for coralflower.so: loads it, plays it in real time (the worker thread and the scenes run in real
 * time), drives its ports and MIDI, and checks the audio and the published screen.
 *   ./harness ../coralflower.so [rate]      writes out/coralflower.wav and out/frame_*.ppm; exit 1 on a failed check */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/stat.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/state/state.h>

#define NPORT 26
#define PERIOD 128
static char *uris[64];
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u)
{
    int i;
    (void)h;
    for (i = 0; i < 64 && uris[i]; i++)
        if (!strcmp(uris[i], u))
            return (LV2_URID)(i + 1);
    uris[i] = strdup(u);
    return (LV2_URID)(i + 1);
}
static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
static int fails;
static int (*fpdbg)(int);
#define CHECK(c, ...) do { if (c) printf("  ok   "); else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static struct { LV2_Atom_Sequence seq; uint8_t buf[2048]; } midi;
static void midi_clear(LV2_URID seq_t)
{
    midi.seq.atom.type = seq_t;
    midi.seq.atom.size = sizeof(LV2_Atom_Sequence_Body);
    midi.seq.body.unit = 0;
    midi.seq.body.pad = 0;
}
static void midi_add(LV2_URID midi_t, uint8_t a, uint8_t b, uint8_t c)
{
    struct { LV2_Atom_Event ev; uint8_t m[3]; } e;
    e.ev.time.frames = 0;
    e.ev.body.size = 3;
    e.ev.body.type = midi_t;
    e.m[0] = a; e.m[1] = b; e.m[2] = c;
    lv2_atom_sequence_append_event(&midi.seq, sizeof midi, &e.ev);
}

/* the published screen: returns a hash, nonzero-pixel count; writes a PPM */
/* Choose a firmware and patch the way a host applies a preset: through the LV2 state interface. */
static const void *st_vals[2];
static const char *st_id;                                   /* the #firmware_id to give (0: none, as an older state) */
static char st_back_id[64];
static const void *st_get(LV2_State_Handle sh, uint32_t key, size_t *size, uint32_t *type, uint32_t *flags)
{
    (void)sh; (void)flags;
    if (key == map_cb(0, "urn:fm1player:lv2#firmware_id")) {
        if (!st_id) return 0;
        *size = strlen(st_id) + 1;
        *type = map_cb(0, LV2_ATOM__String);
        return st_id;
    }
    *size = 4;
    *type = map_cb(0, LV2_ATOM__Int);
    return st_vals[key == map_cb(0, "urn:fm1player:lv2#firmware") ? 0 : 1];
}
static LV2_State_Status st_put(LV2_State_Handle sh, uint32_t key, const void *v, size_t size, uint32_t type, uint32_t flags)
{
    (void)flags;
    if (key == map_cb(0, "urn:fm1player:lv2#firmware_id")) {
        if (type == map_cb(0, LV2_ATOM__String) && size <= sizeof st_back_id) memcpy(st_back_id, v, size);
        return LV2_STATE_SUCCESS;
    }
    (void)type; (void)size;
    ((int *)sh)[key == map_cb(0, "urn:fm1player:lv2#firmware") ? 0 : 1] = *(const int *)v;
    return LV2_STATE_SUCCESS;
}
/* id: the firmware's id to restore (0: an older state, the index only). want_fw: the core that must be chosen. */
static void choose_preset_id(const LV2_Descriptor *d, LV2_Handle h, const char *id, int fw, int patch, int want_fw, int want_patch)
{
    const LV2_State_Interface *si = (const LV2_State_Interface *)d->extension_data(LV2_STATE__interface);
    static int a, b, back[2];
    a = fw; b = patch;
    st_vals[0] = &a; st_vals[1] = &b;
    st_id = id;
    st_back_id[0] = 0;
    if (!si) { printf("  FAIL no state interface\n"); return; }
    si->restore(h, st_get, 0, 0, 0);
    si->save(h, st_put, back, 0, 0);
    CHECK(back[0] == want_fw && back[1] == want_patch, "state round trip (%s): firmware %d patch %d (saved %d, %d)",
          id ? id : "index only", want_fw, want_patch, back[0], back[1]);
    CHECK(st_back_id[0], "the firmware's id is saved too ('%s')", st_back_id);
}
static void choose_preset(const LV2_Descriptor *d, LV2_Handle h, int fw, int patch) { choose_preset_id(d, h, 0, fw, patch, fw, patch); }
static uint32_t frame(const char *name, int *nz, uint32_t *seq_out)
{
    char p[64], o[128];
    FILE *f;
    uint8_t *buf = malloc(32 + 240 * 240 * 3);
    uint32_t h = 2166136261u, i, s1, s2;
    snprintf(p, sizeof p, "/dev/shm/fm1player_%d", (int)getpid());
    f = fopen(p, "rb");
    if (!f) { free(buf); *nz = -1; return 0; }
    fread(buf, 1, 32 + 240 * 240 * 3, f);
    fclose(f);
    memcpy(&s1, buf + 8, 4);
    s2 = s1;
    *seq_out = s2;
    *nz = 0;
    for (i = 0; i < 240 * 240 * 3; i++) {
        h = (h ^ buf[32 + i]) * 16777619u;
        if (buf[32 + i])
            (*nz)++;
    }
    snprintf(o, sizeof o, "out/%s.ppm", name);
    f = fopen(o, "wb");
    fprintf(f, "P6 240 240 255\n");
    fwrite(buf + 32, 1, 240 * 240 * 3, f);
    fclose(f);
    free(buf);
    return h;
}

static double energy(const float *L, const float *R, int n) { double e = 0; int i; for (i = 0; i < n; i++) e += (double)L[i] * L[i] + (double)R[i] * R[i]; return e; }

int main(int argc, char **argv)
{
    const char *so = argc > 1 ? argv[1] : "../fm1player.so";
    double rate = argc > 2 ? atof(argv[2]) : 44100.0;
    void *dl = dlopen(so, RTLD_NOW | RTLD_LOCAL);
    const LV2_Descriptor *(*get)(uint32_t);
    const LV2_Descriptor *d;
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    LV2_Handle h;
    float ctl[NPORT] = {0}, *L, *R;
    double t0, tmid, e_seg[8] = {0}, peak = 0;
    LV2_URID seq_t, midi_t;
    int step = 0, nz, i, u0 = 0, nfw;
    uint32_t seq, hs[6] = {0};
    long nan = 0, n = 0, total;
    mkdir("out", 0755);
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    CHECK(get != 0, "lv2_descriptor exported");
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    CHECK(fpdbg != 0, "debug hook found");
    d = get(0);
    CHECK(d && !strcmp(d->URI, "urn:fm1player:lv2"), "URI is %s", d ? d->URI : "?");
    CHECK(get(1) == 0, "exactly one plugin");
    seq_t = map_cb(0, LV2_ATOM__Sequence);
    midi_t = map_cb(0, LV2_MIDI__MidiEvent);
    system("rm -rf out/data");
    setenv("FM1_DATA", "out/data", 1);
    setenv("FM1_PRESETS_WRITE", "0", 1);                    /* (the bundle here is the source tree: no presets.ttl written into it) */
    t0 = now_s();
    h = d->instantiate(d, rate, "..", feats);               /* the bundle is "..": its cores/ folder */
    CHECK(h != 0, "instantiate at %.0f Hz took %.0f ms", rate, (now_s() - t0) * 1000.0);
    if (!h) return 1;
    nfw = fpdbg(4);
    CHECK(nfw >= 2, "%d firmware cores found in cores/", nfw);
    { LV2_Handle h2_ = d->instantiate(d, rate, "..", feats); CHECK(h2_ == 0, "a second instance is refused"); }
    L = calloc(PERIOD, sizeof(float));
    R = calloc(PERIOD, sizeof(float));
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) { ctl[i] = (i == 3) ? 0.7f : 0.f; d->connect_port(h, i, &ctl[i]); }
    total = (long)(24.0 * rate);
    d->activate(h);
    t0 = now_s();
    tmid = t0;
    while (n < total) {
        double t = now_s() - t0;
        float eL[PERIOD], eR[PERIOD];
        midi_clear(seq_t);
        if (step == 0 && t > 3.5) { hs[0] = frame("fw0_home", &nz, &seq); CHECK(nz > 10000, "firmware 0 (%d): screen published, %d nonzero bytes", fpdbg(3), nz); CHECK(fpdbg(3) == 0, "core 0 is loaded"); u0 = fpdbg(2); step++; }
        if (step == 1 && t > 3.7) { midi_add(midi_t, 0x90, 60, 100); step++; }
        if (step == 2 && t > 5.0) { hs[1] = frame("fw0_note", &nz, &seq); step++; }
        if (step == 3 && t > 5.5) { midi_add(midi_t, 0x80, 60, 0); step++; }
        if (step == 4 && t > 3.5) { ctl[3] = 0.3f; step++; }                              /* Level */
        if (step == 5 && t > 6.5) { ctl[5] = 1; step++; }                                 /* Select: a nudge up */
        if (step == 6 && t > 7.0) { ctl[5] = 0; ctl[12 + 4] = 1; step++; }                /* (Select back to 0); Btn EDIT */
        if (step == 7 && t > 7.3) { ctl[12 + 4] = 0; step++; }
        if (step == 8 && t > 8.5) { hs[2] = frame("fw0_edit", &nz, &seq); CHECK(hs[2] != hs[1], "a button press changes the screen"); step++; }
        if (step == 9 && t > 9.0) {                                                         /* Firmware: the last core by its id, as a preset (LV2 state) */
            static char last_id[64];
            choose_preset(d, h, nfw - 1, 0);                                                /* (its id, as saved by the plugin) */
            snprintf(last_id, sizeof last_id, "%s", st_back_id);
            choose_preset_id(d, h, last_id, 0, 0, nfw - 1, 0);                              /* the id wins over the index (0 given) */
            choose_preset_id(d, h, "no-such-core", 0, 5, nfw - 1, 0);                       /* an unknown id changes nothing */
            step++;
        }
        if (step == 10 && t > 13.0) { hs[3] = frame("fw_last", &nz, &seq); CHECK(fpdbg(3) == nfw - 1, "switched to core %d (running: %d)", nfw - 1, fpdbg(3)); CHECK(nz > 10000 && hs[3] != hs[2], "the new firmware's screen is published"); step++; }
        if (step == 11 && t > 13.5) { midi_add(midi_t, 0x90, 64, 100); midi_add(midi_t, 0x90, 67, 100); step++; }
        if (step == 12 && t > 15.0) { midi_add(midi_t, 0x80, 64, 0); midi_add(midi_t, 0x80, 67, 0); step++; }
        if (step == 13 && t > 16.0) { ctl[4] = 1; step++; }                               /* Notes as keys */
        if (step == 14 && t > 16.5) { midi_add(midi_t, 0x90, 60, 110); step++; }
        if (step == 15 && t > 18.0) { hs[4] = frame("fw_last_key", &nz, &seq); midi_add(midi_t, 0x80, 60, 0); step++; }
        if (step == 16 && t > 19.0) { choose_preset(d, h, 0, 0); step++; }                         /* back to core 0 */
        if (step == 17 && t > 22.0) { CHECK(fpdbg(3) == 0, "back on core 0 (running: %d)", fpdbg(3)); step++; }
        d->run(h, PERIOD);
        (void)eL; (void)eR;
        for (i = 0; i < PERIOD && n < total; i++, n++) {
            double a;
            if (isnan(L[i]) || isnan(R[i])) nan++;
            a = fabs(L[i]) > fabs(R[i]) ? fabs(L[i]) : fabs(R[i]);
            if (a > peak) peak = a;
            e_seg[(int)(8.0 * n / total)] += (double)L[i] * L[i] + (double)R[i] * R[i];
        }
        tmid += (double)PERIOD / rate;
        { double wait = tmid - now_s(); if (wait > 0) usleep((useconds_t)(wait * 1e6)); }
    }
    printf("audio: peak %.3f, NaNs %ld; energy per 3 s: %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f\n", peak, nan, e_seg[0], e_seg[1], e_seg[2], e_seg[3], e_seg[4], e_seg[5], e_seg[6], e_seg[7]);
    (void)energy;
    CHECK(nan == 0, "no NaNs");
    CHECK(peak > 0.01 && peak <= 1.0, "audible and not clipping (peak %.3f)", peak);
    CHECK(e_seg[4] > 0.0, "the second firmware sounds with MIDI notes");
    CHECK(fpdbg(2) - u0 < 1000, "few underruns (%d, of which core loads account for the silence)", fpdbg(2) - u0);
    {   /* banks and presets made at load: the same text as gen_ttl.py's, written only when it changes */
        struct stat st0, st1;
        int r;
        unsetenv("FM1_PRESETS_WRITE");
        setenv("FM1_BUNDLE", "out/bundle", 1);
        r = system("rm -rf out/bundle out/ref && mkdir -p out/bundle out/ref && python3 ../gen_ttl.py out/bundle/fm1player.ttl ../cores >/dev/null"
                   " && cp out/bundle/presets.ttl out/ref/");
        CHECK(r == 0, "gen_ttl.py made a bundle's presets.ttl and patches.txt");
        stat("out/bundle/presets.ttl", &st0);
        CHECK(fpdbg(5) == 0, "presets.ttl from gen_ttl.py is the one the plugin makes: not written again");
        stat("out/bundle/presets.ttl", &st1);
        CHECK(st0.st_mtim.tv_sec == st1.st_mtim.tv_sec && st0.st_mtim.tv_nsec == st1.st_mtim.tv_nsec, "its modification time is kept");
        r = system("sed -i '$d' out/bundle/presets.ttl");                     /* (a core list that changed: another text) */
        CHECK(fpdbg(5) == 1, "a presets.ttl that differs is written again");
        CHECK(system("cmp -s out/bundle/presets.ttl out/ref/presets.ttl") == 0, "... with the same text as gen_ttl.py");
        r = system("rm out/bundle/patches.txt");
        CHECK(fpdbg(5) == 1 && system("grep -q 'rdfs:label \"Step 15\"' out/bundle/presets.ttl") == 0,
              "without patches.txt each firmware gets 16 presets 'Step NN'");
        setenv("FM1_PRESETS_WRITE", "0", 1);
        CHECK(fpdbg(5) == -1, "FM1_PRESETS_WRITE=0 turns it off");
        (void)r;
    }
    d->deactivate(h);
    d->cleanup(h);
    { char p[64]; snprintf(p, sizeof p, "/dev/shm/fm1player_%d", (int)getpid()); CHECK(access(p, F_OK) != 0, "shared memory removed at cleanup"); }
    CHECK(access("out/data/choralroot/flash.bin", F_OK) == 0 || access("out/data", F_OK) == 0, "flash data folder created");
    printf("%s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
