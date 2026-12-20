/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Checks the knob range ports (fp_kn_val in fm1player_lv2.c) with the mock core: <knob>_val / _min / _max report what each
 * knob turns now, <knob>_set writes an absolute value, and Presets has the patch list of patches.txt as its range. The
 * label table after the frame in /dev/shm/fm1player_<pid> holds each knob's value texts (text(), the patch names).
 *   ./test_knob_ranges ../fm1player.so      prints ok / FAIL per check; exit 1 on a failure */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/urid/urid.h>
#define NPORT 54
#define BTN_FX 12                                         /* the first button port */
#define SET0 26                                           /* the knob set ports: select algorithm k1 k2 k3 k4 presets */
#define VAL0 33
#define MIN0 40
#define MAX0 47
#define REST (-100000.f)
enum { SELECT, ALGORITHM, K1, K2, K3, K4, PRESETS };
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u) { (void)h; return (LV2_URID)(1 + (unsigned char)u[strlen(u) - 1]); }
static const LV2_Descriptor *d;
static LV2_Handle h;
static float ctl[NPORT], L[128], R[128];
static struct { LV2_Atom_Sequence s; char pad[64]; } midi;
static int bad;
static void run(int n)
{
    while (n--) {
        midi.s.atom.size = 8, midi.s.atom.type = map_cb(0, LV2_ATOM__Sequence), midi.s.body.unit = 0, midi.s.body.pad = 0;
        d->run(h, 128), usleep(3000);
    }
}
static void set(int k, float v)                           /* a trigger: the value, then back to rest after the run */
{
    ctl[SET0 + k] = v;
    run(1);
    ctl[SET0 + k] = REST;
    run(40);
}
/* The label table (fm1player_lv2.c LBL_OFF): knob k's count, and its label i */
#define LBL_OFF (32 + 240 * 240 * 3)
static void label_check(int k, const char *name, int count, int i, const char *want, const char *pname)
{
    char path[64], got[32] = "", gname[32] = "";
    unsigned hdr[4] = {0}, blk[4] = {0};
    FILE *f;
    snprintf(path, sizeof path, "/dev/shm/fm1player_%d", (int)getpid());
    if ((f = fopen(path, "rb"))) {
        if (fseek(f, LBL_OFF, SEEK_SET) == 0 && fread(hdr, 4, 4, f) == 4 && hdr[0] == 0x424C4D46u
            && fseek(f, LBL_OFF + 16 + (long)k * (16 + hdr[3] + hdr[2] * hdr[3]), SEEK_SET) == 0
            && fread(blk, 4, 4, f) == 4 && fread(gname, 1, hdr[3] < sizeof gname ? hdr[3] : sizeof gname - 1, f)
            && count > 0 && fseek(f, (long)i * hdr[3], SEEK_CUR) == 0)
            if (fread(got, 1, hdr[3] < sizeof got ? hdr[3] : sizeof got - 1, f)) {}
        fclose(f);
    }
    got[sizeof got - 1] = gname[sizeof gname - 1] = 0;
    {
        int ok = (int)blk[3] == count && !(blk[0] & 1u) && (count == 0 || !strcmp(got, want)) && !strcmp(gname, pname);
        printf("%s %-28s '%s': %u labels, label %d '%s' (wanted '%s': %d, '%s')\n", ok ? "ok  " : "FAIL", name, gname,
               blk[3], i, got, pname, count, want);
        bad += !ok;
    }
}
static void check(int k, const char *name, float mn, float mx, float v)
{
    int ok = ctl[MIN0 + k] == mn && ctl[MAX0 + k] == mx && ctl[VAL0 + k] == v;
    printf("%s %-28s min %g max %g val %g (wanted %g %g %g)\n", ok ? "ok  " : "FAIL", name, ctl[MIN0 + k], ctl[MAX0 + k], ctl[VAL0 + k], mn, mx, v);
    bad += !ok;
}
int main(int argc, char **argv)
{
    void *dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    int i, n;
    FILE *f;
    if (!dl) return 2;
    d = ((const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor"))(0);
    system("rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data");
    system("cp ./mock_core.so /tmp/kb/cores/mock.fm1core");
    system("printf 'mock\\tMock\\t0\\tA|B|C|D\\n' > /tmp/kb/patches.txt");
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    setenv("FM1_PRESETS_WRITE", "0", 1);
    h = d->instantiate(d, 44100.0, "/tmp/kb", feats);
    if (!h) { puts("FAIL instantiate"); return 1; }
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) { ctl[i] = i >= SET0 && i < VAL0 ? REST : 0.f; d->connect_port(h, i, &ctl[i]); }
    d->activate(h);
    run(1500);                                            /* the core powers on; Presets steps start 3.5 s (device time) later */
    check(K1, "Knob 1: Cutoff", 0, 127, 64);
    check(K2, "Knob 2: nothing on page 0", 0, 127, 0);      /* (no knob target: the 0..127 fallback) */
    check(SELECT, "Select: navigation", 0, 127, 0);
    check(PRESETS, "Presets: the patch list", 0, 3, 0);
    set(K1, 100);
    check(K1, "Knob 1 set to 100", 0, 127, 100);
    set(K1, 500);
    check(K1, "Knob 1 set past its max", 0, 127, 127);
    set(K2, 3);
    check(K2, "Knob 2 set with nothing there", 0, 127, 3);  /* (the fallback keeps the value that was set) */
    ctl[BTN_FX] = 1.f, run(30), ctl[BTN_FX] = 0.f, run(40);
    check(K2, "Knob 2 after FX: Wave", 0, 4, 1);
    set(K2, 3);
    check(K2, "Knob 2 set to 3", 0, 4, 3);
    system("rm -f /tmp/kb/log");
    set(PRESETS, 2);
    run(100);
    check(PRESETS, "Presets set to patch 2", 0, 3, 2);
    n = 0;
    if ((f = fopen("/tmp/kb/log", "r"))) {
        int r;
        while (fscanf(f, "%d", &r) == 1) n += r == 2;
        fclose(f);
    }
    printf("%s Presets set to 2: %d step(s) of the Presets knob (wanted 2)\n", n == 2 ? "ok  " : "FAIL", n);
    bad += n != 2;
    label_check(K1, "Knob 1 labels: Cutoff text", 128, 127, "100 %", "Cutoff");
    label_check(K1, "Knob 1 labels: Cutoff 64", 128, 64, "50 %", "Cutoff");
    label_check(K2, "Knob 2 labels: Wave names", 5, 3, "Wave D", "Wave");
    label_check(PRESETS, "Presets labels: patch names", 4, 2, "C", "");
    label_check(SELECT, "Select: no labels", 0, 0, "", "");
    ctl[BTN_FX] = 1.f, run(30), ctl[BTN_FX] = 0.f, run(40);
    label_check(K2, "Knob 2 after FX: none again", 0, 0, "", "");
    d->deactivate(h);
    d->cleanup(h);
    puts(bad ? "FAILED" : "PASSED");
    return bad ? 1 : 0;
}
