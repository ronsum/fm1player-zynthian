/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Checks that each knob port reaches the panel role its name says (Select, Knob 1..4, Algorithm, Presets), with a mock core.
 *   ./test_knobs ../fm1player.so      prints PASS / FAIL per knob; exit 1 on a failure */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/urid/urid.h>
#include <lv2/state/state.h>
#define NPORT 26
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u) { (void)h; return (LV2_URID)(1 + (unsigned char)u[strlen(u) - 1]); }
static const void *st_get(LV2_State_Handle sh, uint32_t key, size_t *size, uint32_t *type, uint32_t *flags)
{
    static int fw = 0, pt = 3;
    (void)sh; (void)flags;
    *size = 4;
    *type = map_cb(0, LV2_ATOM__Int);
    return key == map_cb(0, "urn:fm1player:lv2#firmware") ? (const void *)&fw : (const void *)&pt;
}
int main(int argc, char **argv)
{
    void *dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    static float ctl[NPORT], L[128], R[128];
    static struct { LV2_Atom_Sequence s; char pad[64]; } midi;
    const char *names[8] = {"Select", "Algorithm", "Knob 1", "Knob 2", "Knob 3", "Knob 4", "Presets", "Presets port"};
    const int want[8] = {0, 1, 3, 4, 5, 6, 2, 2};         /* FM1P_E_SELECT, K1..K4, ALGO, PRESETS (fm1core.h) */
    const LV2_Descriptor *d;
    LV2_Handle h;
    int j, i, bad = 0;
    if (!dl) return 2;
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    d = get(0);
    system("rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data");
    system("cp ./mock_core.so /tmp/kb/cores/mock.fm1core");
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    h = d->instantiate(d, 44100.0, "/tmp/kb", feats);
    if (!h) { puts("FAIL instantiate"); return 1; }
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) { ctl[i] = 0.f; d->connect_port(h, i, &ctl[i]); }
    d->activate(h);
    for (i = 0; i < 1500; i++) {                            /* the core powers on in the worker thread; Presets steps start 3.5 s (device time) later */
        midi.s.atom.size = 8, midi.s.atom.type = map_cb(0, LV2_ATOM__Sequence), midi.s.body.unit = 0, midi.s.body.pad = 0;
        d->run(h, 128), usleep(3000);
    }
    fflush(stdout);
    for (j = 0; j < 8; j++) {
        int role = -1;
        FILE *f;
        system("rm -f /tmp/kb/log");
        if (j < 6 || j == 7) {                               /* nudges up on this port only (3; the Presets port 2), put back to 0 after each run as a host does a trigger */
            int k, port = j < 6 ? 5 + j : 11;
            for (k = 0; k < (j < 6 ? 3 : 2); k++) {
                ctl[port] = 1.f;
                d->run(h, 128);
                ctl[port] = 0.f;
                d->run(h, 128);
            }
        } else {                                             /* Presets: patch 3 through the LV2 state, as a host applies a preset */
            static int fw = 0, pt = 3;
            const LV2_State_Interface *si = (const LV2_State_Interface *)d->extension_data(LV2_STATE__interface);
            if (!si) { puts("FAIL no state interface"); return 1; }
            si->restore(h, st_get, &fw, 0, 0);
            (void)pt;
        }
        for (i = 0; i < 60; i++) {
            midi.s.atom.size = 8, midi.s.atom.type = map_cb(0, LV2_ATOM__Sequence);
            d->run(h, 128), usleep(3000);
        }
        int n = 0, r;
        if ((f = fopen("/tmp/kb/log", "r"))) {
            while (fscanf(f, "%d", &r) == 1) { if (!n++) role = r; if (r != role) role = -2; }
            fclose(f);
        }
        printf("%s %-9s -> role %d (wanted %d), %d step(s)\n", role == want[j] ? "ok  " : "FAIL", names[j], role, want[j], n);
        bad += role != want[j];
        if (j == 6 && n != 3) { puts("FAIL Presets: +3 must be exactly 3 spaced steps"); bad++; }
        if (j == 7 && n != 2) { puts("FAIL Presets port: 2 nudges must be exactly 2 steps"); bad++; }
    }
    d->deactivate(h);
    d->cleanup(h);
    return bad ? 1 : 0;
}
