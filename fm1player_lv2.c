/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* FM1Player: an LV2 instrument that plays FM-1 firmware cores (*.fm1core, the loadable modules of FM1VST,
 * https://github.com/Quixotic7/FM1VST, core-api/fm1core.h: ABI 5 / 6) on Zynthian (Debian trixie, aarch64) or any
 * LV2 host. One plugin, many firmwares: the "Firmware" port picks which core is loaded.
 *
 * It does what FM1VST's engine does (engine/device.cpp), without JUCE: the device clock one millisecond at a time
 * (tick; a UI frame every 15 ms, else idle; the 128-frame audio blocks that have fallen due at 44.1 kHz), all on ONE
 * worker thread, as the core contract requires. Everything the host sends (MIDI, knobs, buttons) goes through a
 * lock-free queue; the audio comes back through a ring (the clock is paced by it, so a slow UI frame is absorbed by
 * the ring and does not become an xrun); each new screen is published to /dev/shm/fm1player_<pid> for the widget; the
 * firmware's flash image (its saved sounds and settings) is kept per core in ~/.fm1player/<id>/flash.bin.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/state/state.h>
#include "fm1core.h"

#define FP_URI "urn:fm1player:lv2"
#define FP_MAXCORES 64

/* ------------------------------------------------------------------ ports --- */
enum {
    P_MIDI = 0, P_OUT_L, P_OUT_R,
    C_LEVEL,                                            /* the MASTER pot, 0..1 */
    C_NOTES,                                            /* 0: MIDI goes to the firmware's own MIDI input; 1: notes 53..79 are the panel's keys */
    C_ENC0,                                             /* 7 endless knobs, as nudge ports: SELECT ALGORITHM K1..K4 PRESETS (fp_enc_role maps them) */
    C_BTN0 = C_ENC0 + 7,                                /* 14 buttons, a rising edge presses */
    C_SET0 = C_BTN0 + FM1P_NB,                          /* 7 knob sets: an absolute value for what the knob turns now (see fp_kn_*) */
    O_VAL0 = C_SET0 + 7,                                /* 7 outputs: the value of what each knob turns now */
    O_MIN0 = O_VAL0 + 7,                                /* 7 outputs: its minimum */
    O_MAX0 = O_MIN0 + 7,                                /* 7 outputs: its maximum (min == max: no value, the knob only nudges) */
    FP_NPORT = O_MAX0 + 7
};
#define FP_NCTL (O_VAL0 - C_LEVEL)                      /* the control inputs */
#define FP_NOUT (FP_NPORT - O_VAL0)                     /* the control outputs */
/* The firmware and the patch are not ports: a bank/preset (LV2 state) sets them, see fp_state_save/fp_state_restore. */
/* A knob port is a nudge: -1 / 0 / +1 (lv2:integer, pprops:trigger, default 0). Each change of the port to -1 or +1 turns
 * the knob one detent that way (+1 = clockwise); 0 does nothing. A host resets a trigger port to its default (0) after
 * the run() that saw it, so every nudge is a change; a host that does not reset it still gets a change of direction. */
static const uint8_t fp_enc_role[7] = {FM1P_E_SELECT, FM1P_E_ALGO, FM1P_E_K1, FM1P_E_K2, FM1P_E_K3, FM1P_E_K4, FM1P_E_PRESETS};   /* Zynthian shows 4 controls a page: Level, Notes, Select, Algorithm; then the 4 knobs */
/* What each knob turns now, for a host that shows it as a value with a range (an APC40 knob, the Zynthian encoders): the
 * <knob>_val / _min / _max outputs. The worker fills them from the core's knob_target() (ChoralRoot, Felucca: a parameter
 * of the screen showing now, with its range) and, for Presets, from the patch list of patches.txt (0 .. count - 1, the
 * patch the plugin has stepped to). min == max (0, 0): nothing to show (a navigation knob, or a core that reports none):
 * the knob is only a nudge. A <knob>_set input (a trigger resting at FP_SET_REST) writes an absolute value: the
 * parameter's own set() (the firmware's panel path), or the Presets steps to that patch. */
#define FP_SET_REST (-100000.0f)
static volatile int32_t fp_kn_val[7], fp_kn_min[7], fp_kn_max[7];
static int32_t fp_kn_fb[7]; /* 0..127 fallback when core lacks knob_target/params */
static int32_t fp_kn_fb_sent[7]; /* last 0..127 value converted into panel enc steps */
static int fp_core_npatch[FP_MAXCORES], fp_core_poff[FP_MAXCORES];   /* each core's patch list (patches.txt), 0: unknown */
static char *fp_core_pnames[FP_MAXCORES];                /* its patch names, "name|name|..." (patches.txt), or 0 */

/* ---------------------------------------------------- host -> worker queue --- */
typedef struct { uint8_t kind; uint8_t a; int32_t v; } fp_cmd_t;
enum { K_MIDI, K_ENC, K_BTN, K_MASTER, K_KEY, K_ALLOFF, K_SET };
#define CQ 32768u                                     /* (a whole SysEx memory dump: 56 KB = ~19k USB-MIDI packets) */
#define FP_STEP_MS 30u                                   /* device ms between track steps, and the default for a firmware not listed in fp_start */
static fp_cmd_t fp_q[CQ];
static uint32_t fp_qw, fp_qr;                            /* single producer (audio), single consumer (worker) */
static void fp_push(uint8_t kind, uint8_t a, int32_t v)
{
    uint32_t w = __atomic_load_n(&fp_qw, __ATOMIC_RELAXED), r = __atomic_load_n(&fp_qr, __ATOMIC_ACQUIRE);
    if (w - r >= CQ)
        return;                                          /* full: drop (never block the audio thread) */
    fp_q[w % CQ].kind = kind;
    fp_q[w % CQ].a = a;
    fp_q[w % CQ].v = v;
    __atomic_store_n(&fp_qw, w + 1u, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------- audio ring --- */
#define AR 8192u
#define AR_TARGET 1536u                                  /* frames kept ahead (35 ms) */
static float fp_ar_l[AR], fp_ar_r[AR];
static uint32_t fp_aw, fp_ar;                            /* worker writes, audio reads */
static volatile uint32_t fp_underruns;
static volatile int fp_stop;
static pthread_t fp_thr;
static int fp_run_flag, fp_instances;
static volatile int fp_preset_want;                      /* the patch's number = steps from power-on (set by the preset state) */
static volatile int fp_state_patch_pending;              /* 1 when fp_state_restore explicitly set fp_preset_want */
static volatile int fp_want = -1;                        /* the firmware: index into the sorted list of *.fm1core files (set by the preset state), -1: not yet */

/* ------------------------------------------------------------ core list --- */
static char fp_cores_dir[600];
static char fp_core_file[FP_MAXCORES][700];
static char fp_core_id[FP_MAXCORES][64];
static int fp_ncores;
static volatile int fp_loaded = -1;                      /* index of the core running (worker), for the debug hook */
static volatile int fp_booted;
static volatile uint32_t fp_dev_ms;

static int fp_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }
static void fp_scan(const char *bundle)
{
    const char *env = getenv("FM1_CORES"), *home = getenv("HOME");
    char cand[3][600];
    char names[FP_MAXCORES][64];
    int i, n = 0;
    snprintf(cand[0], sizeof cand[0], "%s", env && *env ? env : "");
    snprintf(cand[1], sizeof cand[1], "%s/cores", bundle ? bundle : ".");
    snprintf(cand[2], sizeof cand[2], "%s/.fm1player/cores", home && *home ? home : "/tmp");
    fp_ncores = 0;
    fp_cores_dir[0] = 0;
    for (i = 0; i < 3 && !fp_ncores; i++) {              /* the first directory that holds any core */
        DIR *d;
        struct dirent *e;
        if (!cand[i][0] || !(d = opendir(cand[i])))
            continue;
        n = 0;
        while ((e = readdir(d)) && n < FP_MAXCORES) {
            size_t l = strlen(e->d_name), s = strlen(FM1CORE_SUFFIX);
            if (l > s && l - s < 64 && !strcmp(e->d_name + l - s, FM1CORE_SUFFIX)) {
                memcpy(names[n], e->d_name, l - s);
                names[n][l - s] = 0;
                n++;
            }
        }
        closedir(d);
        if (n) {
            qsort(names, (size_t)n, sizeof names[0], fp_cmp);
            snprintf(fp_cores_dir, sizeof fp_cores_dir, "%s", cand[i]);
            for (int k = 0; k < n; k++) {
                snprintf(fp_core_id[k], sizeof fp_core_id[k], "%s", names[k]);
                snprintf(fp_core_file[k], sizeof fp_core_file[k], "%s/%s%s", fp_cores_dir, names[k], FM1CORE_SUFFIX);
            }
            fp_ncores = n;
        }
    }
}

/* ------------------------------------------------- banks and presets, at load --- */
/* The banks (one per firmware) and presets (one per patch) the host offers are in <bundle>/presets.ttl. At load the plugin
 * makes that file again for the cores it found, from <bundle>/patches.txt (the labels gen_ttl.py knows; a firmware not in
 * it gets a bank named after its id and FP_DEFAULT_PRESETS presets "Step NN"), so adding or removing a core changes the
 * banks with no rebuild. The file is written only when its text changes (to a temporary file, then renamed), so its
 * modification time tells a host that caches presets (zynthian) when to read it again. The text is the same as
 * gen_ttl.py's presets_ttl(); FM1_PRESETS_WRITE=0 turns this off. */
#define FP_DEFAULT_PRESETS 16
typedef struct { char *s; size_t n, cap; int bad; } fp_buf_t;
static void fp_buf_put(fp_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fp_buf_put(fp_buf_t *b, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (b->bad)
        return;
    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(b->s ? b->s + b->n : 0, b->s ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (k < 0) { b->bad = 1; return; }
        if (b->s && b->n + (size_t)k < b->cap) { b->n += (size_t)k; return; }
        {
            size_t cap = (b->cap ? b->cap * 2 : 65536) + (size_t)k;
            char *t = realloc(b->s, cap);
            if (!t) { b->bad = 1; return; }
            b->s = t;
            b->cap = cap;
        }
    }
}
static void fp_buf_str(fp_buf_t *b, const char *t, size_t n)  /* a Turtle string's text: " and \ escaped */
{
    size_t i;
    for (i = 0; i < n; i++)
        fp_buf_put(b, (t[i] == '"' || t[i] == '\\') ? "\\%c" : "%c", t[i]);
}
static char *fp_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *s = 0;
    long n;
    if (!f)
        return 0;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 && (s = malloc((size_t)n + 1))) {
        if (fread(s, 1, (size_t)n, f) != (size_t)n) { free(s); s = 0; }
        else { s[n] = 0; if (len) *len = (size_t)n; }
    }
    fclose(f);
    return s;
}
/* The line of patches.txt for id (id TAB bank TAB offset TAB labels|...), or 0 */
static const char *fp_catalog_line(const char *cat, const char *id)
{
    size_t l = strlen(id);
    const char *p = cat;
    while (p && *p) {
        if (*p != '#' && !strncmp(p, id, l) && p[l] == '\t')
            return p;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return 0;
}
static char *fp_presets_text(const char *cat, size_t *len)
{
    static const char plug[] = "<urn:fm1player:lv2>";
    fp_buf_t b = {0, 0, 0, 0};
    int fi, k;
    fp_buf_put(&b, "@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .\n@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .\n"
                   "@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .\n@prefix state: <http://lv2plug.in/ns/ext/state#> .\n");
    for (fi = 0; fi < fp_ncores; fi++) {
        const char *id = fp_core_id[fi], *line = cat ? fp_catalog_line(cat, id) : 0;
        const char *name = id, *labs = 0, *t1, *t2, *t3, *end;
        size_t name_n = strlen(id);
        int offset = 0;
        if (line && (t1 = strchr(line, '\t')) && (t2 = strchr(t1 + 1, '\t')) && (t3 = strchr(t2 + 1, '\t'))) {
            end = strchr(t3 + 1, '\n');
            if (!end) end = t3 + 1 + strlen(t3 + 1);
            name = t1 + 1; name_n = (size_t)(t2 - name);
            offset = atoi(t2 + 1);
            labs = t3 + 1;
        } else {
            end = 0;
        }
        fp_buf_put(&b, "\n<urn:fm1player:bank:%s> a pset:Bank ; lv2:appliesTo %s ; rdfs:label \"", id, plug);
        fp_buf_str(&b, name, name_n);
        fp_buf_put(&b, "\" .\n");
        for (k = 0; labs ? labs < end : k < FP_DEFAULT_PRESETS; k++) {
            const char *lab = labs, *bar;
            size_t lab_n;
            char step[16];
            if (labs) {
                bar = memchr(labs, '|', (size_t)(end - labs));
                lab_n = (size_t)((bar ? bar : end) - labs);
                labs = bar ? bar + 1 : end;
            } else {
                lab_n = (size_t)snprintf(step, sizeof step, "Step %02d", k);
                lab = step;
            }
            fp_buf_put(&b, "<urn:fm1player:preset:%s:%03d> a pset:Preset ; lv2:appliesTo %s ; pset:bank <urn:fm1player:bank:%s> ; rdfs:label \"",
                       id, k, plug, id);
            fp_buf_str(&b, lab, lab_n);
            fp_buf_put(&b, "\" ;\n    state:state [ <urn:fm1player:lv2#firmware_id> \"%s\" ; <urn:fm1player:lv2#firmware> %d ; <urn:fm1player:lv2#patch> %d ] .\n",
                       id, fi, k + offset);
        }
    }
    if (b.bad) {
        free(b.s);
        return 0;
    }
    *len = b.n;
    return b.s;
}
/* Each core's patch list from patches.txt: how many patches and the Presets value of the first (the Presets knob's range,
 * see fp_kn_val). A core not in it: 0 (its "Step NN" presets are steps, not a known list). */
static void fp_patch_counts(const char *bundle)
{
    char path[700];
    char *cat;
    int fi;
    snprintf(path, sizeof path, "%s/patches.txt", bundle);
    cat = fp_read_file(path, 0);
    for (fi = 0; fi < fp_ncores; fi++) {
        const char *line = cat ? fp_catalog_line(cat, fp_core_id[fi]) : 0, *t1, *t2, *t3, *q;
        fp_core_npatch[fi] = fp_core_poff[fi] = 0;
        free(fp_core_pnames[fi]);
        fp_core_pnames[fi] = 0;
        if (line && (t1 = strchr(line, '\t')) && (t2 = strchr(t1 + 1, '\t')) && (t3 = strchr(t2 + 1, '\t'))) {
            int n = 1;
            fp_core_poff[fi] = atoi(t2 + 1);
            for (q = t3 + 1; *q && *q != '\n'; q++)
                n += *q == '|';
            fp_core_npatch[fi] = *(t3 + 1) && *(t3 + 1) != '\n' ? n : 0;
            if (fp_core_npatch[fi])
                fp_core_pnames[fi] = strndup(t3 + 1, (size_t)(q - (t3 + 1)));
        }
    }
    free(cat);
}

/* returns 1: written, 0: already up to date, -1: not written (no cores, turned off or an error) */
static int fp_presets_write(const char *bundle)
{
    const char *env = getenv("FM1_PRESETS_WRITE");
    char path[700], tmp[720];
    char *cat, *text, *old;
    size_t n = 0, on = 0;
    int ret = -1;
    if (!fp_ncores || (env && !strcmp(env, "0")))
        return -1;
    snprintf(path, sizeof path, "%s/patches.txt", bundle);
    cat = fp_read_file(path, 0);
    text = fp_presets_text(cat, &n);
    free(cat);
    if (!text)
        return -1;
    snprintf(path, sizeof path, "%s/presets.ttl", bundle);
    old = fp_read_file(path, &on);
    if (old && on == n && !memcmp(old, text, n)) {
        ret = 0;
    } else {
        FILE *f;
        snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
        if ((f = fopen(tmp, "wb"))) {
            int ok = fwrite(text, 1, n, f) == n;
            ok = !fclose(f) && ok;
            if (ok && !rename(tmp, path)) {
                ret = 1;
                fprintf(stderr, "fm1player: wrote %s for the %d firmware(s) found\n", path, fp_ncores);
            } else {
                unlink(tmp);
            }
        }
        if (ret < 0)
            fprintf(stderr, "fm1player: could not write %s (%s): the banks are as they were\n", path, strerror(errno));
    }
    free(old);
    free(text);
    return ret;
}

/* -------------------------------------------------------- shared-memory screen --- */
#define SHM_MAGIC 0x31504D46u                            /* "FMP1" little endian */
#define SHM_HDR 32u
/* After the frame, what each knob sets and what its values show (the widget gives them to the host's controllers as
 * name and labels): a header (u32 magic "FMLB", u32 knobs, u32 labels a knob at most, u32 bytes a label), then per knob
 * (port order, fp_enc_role): u32 seq (odd while written), i32 min, i32 max, u32 count (max - min + 1, or 0: none), the
 * parameter's name (LBL_LEN bytes, NUL-terminated; empty: none), then count NUL-terminated labels of LBL_LEN bytes, the
 * label of min first. */
#define LBL_MAGIC 0x424C4D46u                            /* "FMLB" little endian */
#define LBL_MAX 256u                                     /* a knob with more values gets none (its number is shown) */
#define LBL_LEN 24u
#define LBL_OFF (SHM_HDR + 240u * 240u * 3u)
#define LBL_KNOB (16u + LBL_LEN + LBL_MAX * LBL_LEN)
#define SHM_SIZE (LBL_OFF + 16u + 7u * LBL_KNOB)
static uint8_t *fp_shm;
static char fp_shm_path[64];

static void fp_shm_open(void)
{
    int fd;
    snprintf(fp_shm_path, sizeof fp_shm_path, "/dev/shm/fm1player_%d", (int)getpid());
    fd = open(fp_shm_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    if (ftruncate(fd, SHM_SIZE) == 0) {
        void *m = mmap(0, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            uint32_t *h = (uint32_t *)m;
            memset(m, 0, SHM_SIZE);
            h[0] = SHM_MAGIC;
            h[1] = 1;
            ((uint16_t *)m)[6] = 240;
            ((uint16_t *)m)[7] = 240;
            h[4] = 1;                                    /* format 1 = RGB888 */
            h = (uint32_t *)((uint8_t *)m + LBL_OFF);
            h[0] = LBL_MAGIC;
            h[1] = 7;
            h[2] = LBL_MAX;
            h[3] = LBL_LEN;
            fp_shm = (uint8_t *)m;
        }
    }
    close(fd);
}

static void fp_publish(const fm1core_t *c, uint32_t now_ms, int force)
{
    static uint16_t prev[240 * 240];
    static uint32_t last_ms;
    uint32_t seq, i;
    uint8_t *o;
    volatile uint32_t *sq;
    if (!fp_shm)
        return;
    if (!force && !memcmp(prev, c->panel->lcd, sizeof prev) && now_ms - last_ms < 1000u)
        return;                                          /* unchanged (a heartbeat each second of device time) */
    memcpy(prev, c->panel->lcd, sizeof prev);
    last_ms = now_ms;
    sq = (volatile uint32_t *)(fp_shm + 8);
    seq = *sq;
    __atomic_store_n(sq, seq | 1u, __ATOMIC_RELEASE);    /* odd: writing */
    o = fp_shm + SHM_HDR;
    for (i = 0; i < 240u * 240u; i++) {
        uint16_t p = (uint16_t)((prev[i] >> 8) | (prev[i] << 8));   /* RGB565 as sent: big-endian */
        uint32_t r = (p >> 11) & 31u, g = (p >> 5) & 63u, b = p & 31u;
        *o++ = (uint8_t)((r << 3) | (r >> 2));
        *o++ = (uint8_t)((g << 2) | (g >> 4));
        *o++ = (uint8_t)((b << 3) | (b >> 2));
    }
    __atomic_store_n(sq, (seq | 1u) + 1u, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------- the flash --- */
static void fp_flash_path(const char *id, char *out, size_t n)
{
    const char *d = getenv("FM1_DATA"), *h = getenv("HOME");
    char dir[480];
    if (d && *d)
        snprintf(dir, sizeof dir, "%s", d);
    else
        snprintf(dir, sizeof dir, "%s/.fm1player", h && *h ? h : "/tmp");
    mkdir(dir, 0755);
    snprintf(out, n, "%s/%s", dir, id);
    mkdir(out, 0755);
    snprintf(out + strlen(out), n - strlen(out), "/flash.bin");
}
static void fp_flash_save(const fm1core_t *c, const char *path)
{
    char tmp[800];
    FILE *f;
    uint8_t *fl = c->flash ? c->flash() : 0;
    if (!fl)
        return;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f)
        return;
    if (fwrite(fl, 1, c->flash_size, f) == c->flash_size && fclose(f) == 0)
        rename(tmp, path);
    else
        unlink(tmp);
}

/* ------------------------------------------------------------------ worker --- */
typedef struct {
    void *dl;
    const fm1core_t *c;
    char flash_path[800];
    uint32_t ms, last_frame;                             /* the device clock (Device::run_ms) */
    uint64_t frames_done;
    uint32_t keys_held;                                  /* panel keys held through the Notes port's mode 1 */
    uint32_t btn_held, btn_release[FM1P_NB];
    uint32_t saved_dirty;
    int32_t preset_at;                                   /* the Presets knob steps already given since this power-on */
    uint32_t preset_next;                                /* device ms of the next step */
    int keeps_patch;                                     /* this firmware's flash remembers the patch it was left on */
    int tracks, track;                                   /* tracks the Algorithm knob selects (GR!MM: 4), and the selected one */
    int32_t pos[8];                                      /* each track's own Presets index (preset_at is the selected one's) */
    int32_t track_pending;                               /* Algorithm detents still to give, 30 ms apart */
    uint32_t track_next;
    uint32_t step_ms;                                    /* device ms between Presets steps for this firmware */
    uint32_t quiet_ms;                                   /* device ms to wait after a move is done before the next one (0: none) */
    uint32_t boot_ms;                                    /* device ms after power-on before the first Presets step */
    int32_t hold;                                        /* after a track change: the Presets value to leave alone until it changes (-1: none) */
} fp_dev_t;

#define FP_BOOT_MS 3500u                                 /* Presets steps sent while the firmware boots are lost: start after this */

/* Where each firmware's Presets list stands at power-on, and whether its flash remembers the patch it was left on (both
 * measured). The plugin counts the patch as the index it has stepped the Presets knob to. START is the index of the factory
 * patch the firmware powers on with (CoralFlower: patch 005 = index 4; ChoralRoot: position 1). KEEPS: the flash keeps the
 * patch it was left on, so the plugin saves its index next to the flash (flash.bin.pos) and starts from that when a flash
 * exists. TRACKS: GR!MM has four tracks, selected with the Algorithm knob (T1..T4, no wrap), and the Presets knob loads into
 * the selected one, each with its own position; the plugin follows the track and keeps a position for each. The other
 * firmwares are not measured: index 0 is assumed. */
static const struct { const char *id; int start; int keeps; int tracks; uint32_t step_ms; uint32_t quiet_ms; uint32_t boot_ms; } fp_start[] = {
    {"fmini", 0, 1, 0, 6, 0, 3500},          {"felucca", 0, 1, 0, 6, 0, 1500},       {"coralflower", 4, 1, 0, 6, 0, 1000},
    {"choralroot", 1, 0, 0, 6, 0, 3500},     {"grimm", 0, 0, 4, 6, 0, 2500},         {"mutabledreams", 0, 0, 0, 2, 0, 1000},
    {"zen1", 0, 0, 0, 70, 1200, 1000},       {"vector37", 0, 0, 0, 6, 0, 2000},      {"echofield", 0, 0, 0, 12, 0, 1000}};
/* How fast a firmware takes the Presets steps, measured on each core (a move forward and back, up to the longest list, matched
 * a 30 ms reference): every firmware takes a step per ms except Echofield (6 ms; 5 drops steps) and ZEN-1 (60 ms; it also drops
 * any step that comes 450..950 ms after the last, its scene crossfade, so a finished move is followed by a quiet_ms pause).
 * step_ms is 2 to 3 times the measured limit. boot_ms is the shortest power-on wait that still counted every step (FMini 3000,
 * GR!MM 1500, Vector37 1000, Felucca 500, the rest any), plus about 500 ms. */
static int fp_core_info(const char *id, int *start, int *tracks, uint32_t *step_ms, uint32_t *quiet_ms, uint32_t *boot_ms)
{
    unsigned i;
    *step_ms = FP_STEP_MS;
    *quiet_ms = 0;
    *boot_ms = FP_BOOT_MS;
    for (i = 0; i < sizeof fp_start / sizeof fp_start[0]; i++)
        if (!strcmp(id, fp_start[i].id)) {
            *start = fp_start[i].start;
            *tracks = fp_start[i].tracks;
            *step_ms = fp_start[i].step_ms;
            *quiet_ms = fp_start[i].quiet_ms;
            *boot_ms = fp_start[i].boot_ms;
            return fp_start[i].keeps;
        }
    return 0;
}
static void fp_pos_path(const fp_dev_t *d, char *out, size_t n) { snprintf(out, n, "%s.pos", d->flash_path); }
static void fp_pos_save(const fp_dev_t *d)
{
    (void)d;
    /* Disabled: persisted .pos step counts caused drift across core switches. */
}

static int fp_master = 716;                              /* the last Level, re-applied to each core as it boots */

static void fp_dev_close(fp_dev_t *d)
{
    if (d->c) {
        if (d->c->flash_sync)
            d->c->flash_sync();
        if (d->c->shutdown)
            d->c->shutdown();                            /* (the flash as the emulator's exit would leave it) */
        if (d->c->flash_dirty && d->c->flash_dirty() != d->saved_dirty) {
            /* Disabled: avoid baking patch drift into flash.bin across reloads. */
            fp_pos_save(d);
        }
    }
    if (d->dl)
        dlclose(d->dl);
    memset(d, 0, sizeof *d);
    fp_loaded = -1;
}

static int fp_dev_open(fp_dev_t *d, int idx)
{
    fm1core_get_fn get;
    FILE *f;
    memset(d, 0, sizeof *d);
    if (idx < 0 || idx >= fp_ncores)
        return 0;
    d->dl = dlopen(fp_core_file[idx], RTLD_NOW | RTLD_LOCAL);
    if (!d->dl) {
        fprintf(stderr, "fm1player: %s\n", dlerror());
        return 0;
    }
    get = (fm1core_get_fn)dlsym(d->dl, FM1CORE_SYMBOL);
    d->c = get ? get(FM1CORE_ABI) : 0;
    if (!d->c && get)
        d->c = get(FM1CORE_ABI_MIN);                     /* (a core of the older ABI: the descriptor's prefix) */
    if (!d->c || d->c->abi_version < FM1CORE_ABI_MIN || d->c->abi_version > FM1CORE_ABI) {
        fprintf(stderr, "fm1player: %s: not an FM-1 core of ABI %u..%u\n", fp_core_file[idx], FM1CORE_ABI_MIN, FM1CORE_ABI);
        dlclose(d->dl);
        memset(d, 0, sizeof *d);
        return 0;
    }
    fp_flash_path(fp_core_id[idx], d->flash_path, sizeof d->flash_path);
    d->keeps_patch = fp_core_info(fp_core_id[idx], &d->preset_at, &d->tracks, &d->step_ms, &d->quiet_ms, &d->boot_ms);
    d->hold = -1;
    d->preset_next = d->boot_ms;
    f = fopen(d->flash_path, "rb");                      /* stage the saved flash (none: a fresh, erased one) */
    if (f && d->keeps_patch) {                           /* the patch the flash will come up on */
        char p[900];
        FILE *pf;
        fp_pos_path(d, p, sizeof p);
        if ((pf = fopen(p, "r"))) {
            /* Ignore persisted .pos step counts to prevent re-injecting drift; use core start + fp_preset_want sync. */
            fclose(pf);
        }
    }
    {
        uint8_t *buf = f ? (uint8_t *)malloc(d->c->flash_size) : 0;
        size_t n = f && buf ? fread(buf, 1, d->c->flash_size, f) : 0;
        if (f)
            fclose(f);
        d->c->flash_stage(buf, (uint32_t)n);
        free(buf);
    }
    d->c->options(FM1CORE_FLASH_STAGED, 0, 0, 1);
    if (d->c->boot_options)
        d->c->boot_options(-1, 0, -1);
    d->c->panel->ready = 2;                              /* simulated time, before init */
    d->c->panel->master = fp_master;
    d->c->init(0);
    d->saved_dirty = d->c->flash_dirty ? d->c->flash_dirty() : 0;
    if (fp_state_patch_pending) {
        fp_state_patch_pending = 0;
        if (fp_preset_want < 0)
            fp_preset_want = 0;
    } else {
        fp_preset_want = d->preset_at;
    }
    memset(fp_kn_fb, 0, sizeof fp_kn_fb);
    memset(fp_kn_fb_sent, 0, sizeof fp_kn_fb_sent);
    fp_loaded = idx;
    return 1;
}

static void fp_fb_step_panel(fp_dev_t *d, uint8_t k, int32_t fv)
{
    uint8_t role = fp_enc_role[k];
    int32_t delta = fv - fp_kn_fb_sent[k];
    fm1panel_t *p = d->c ? d->c->panel : 0;
    if (delta > 16) delta = 16;
    if (delta < -16) delta = -16;
    fp_kn_fb_sent[k] = fv;
    if (p && role < FM1P_NE - 1 && delta != 0) {
        if (d->tracks > 1 && role == FM1P_E_ALGO)
            d->track_pending += delta;
        else
            p->enc[p->enc_id[role]] += delta * p->enc_dir[role];
    }
}

static int fp_do(fp_dev_t *d, const fp_cmd_t *c)    /* 0: the core has no room now, offer it again */
{
    fm1panel_t *p = d->c->panel;
    switch (c->kind) {
    case K_MIDI:
        if (d->c->midi_in((uint32_t)c->v) == 0)
            return 0;
        break;
    case K_ENC:
        if (d->tracks > 1 && c->a == FM1P_E_ALGO)
            d->track_pending += c->v;                    /* (given 30 ms apart in fp_run_ms, which follows the track) */
        else if (c->a < FM1P_NE - 1)
            p->enc[p->enc_id[c->a]] += c->v * p->enc_dir[c->a];
        break;
    case K_BTN:
        if (c->a < FM1P_NB) {
            uint32_t m = 1u << p->btn_id[c->a];
            p->buttons_tap |= m & ~p->buttons;
            d->btn_held |= 1u << c->a;
            d->btn_release[c->a] = d->ms + 60u;
            p->buttons |= m;
        }
        break;
    case K_MASTER:
        fp_master = c->v;
        p->master = c->v;
        break;
    case K_KEY:                                          /* a = key 0..26, v: 0 off, 1..127 velocity */
        if (c->a < FM1P_NKEY) {
            uint32_t bit = 1u << c->a;
            if (c->v) {
                p->key_vel[c->a] = (uint8_t)c->v;
                p->keys_tap |= bit & ~p->keys;
                d->keys_held |= bit;
            } else {
                d->keys_held &= ~bit;
            }
            p->keys = d->keys_held;
        }
        break;
    case K_ALLOFF:
        d->keys_held = 0;
        p->keys = 0;
        break;
    case K_SET:                                          /* a = knob port index 0..6, v = the value */
        if (c->a < 7u && d->c->knob_target && d->c->params) {
            const fm1param_t *pr;
            int32_t t, v = c->v;
            if (d->c->param_epoch)
                d->c->param_epoch();
            t = d->c->knob_target(fp_enc_role[c->a]);
            if (t < 0 || (uint32_t)t >= d->c->nparams || !(pr = &d->c->params[t])->set) {
                if (fp_enc_role[c->a] != FM1P_E_PRESETS) {
                    int32_t fv = v < 0 ? 0 : v > 127 ? 127 : v;
                    fp_kn_fb[c->a] = fv;
                    fp_kn_val[c->a] = fv;
                    fp_fb_step_panel(d, c->a, fv);
                }
                break;                                   /* (the screen changed: nothing there now) */
            }
            v = v < pr->min ? pr->min : v > pr->max ? pr->max : v;
            pr->set(v);
            fp_kn_val[c->a] = pr->get ? pr->get() : v;
        } else if (c->a < 7u && fp_enc_role[c->a] != FM1P_E_PRESETS) {
            int32_t fv = c->v < 0 ? 0 : c->v > 127 ? 127 : c->v;
            fp_kn_fb[c->a] = fv;
            fp_kn_val[c->a] = fv;
                    fp_fb_step_panel(d, c->a, fv);
        }
        break;
    }
    return 1;
}

/* A knob's labels (see LBL_OFF): the parameter's own text() of each value, or the patch names of patches.txt */
static void fp_labels_write(int k, int32_t mn, int32_t mx, const fm1param_t *pr, const char *names)
{
    uint8_t *b;
    volatile uint32_t *sq;
    uint32_t seq, n = 0, i;
    if (!fp_shm)
        return;
    b = fp_shm + LBL_OFF + 16u + (uint32_t)k * LBL_KNOB;
    sq = (volatile uint32_t *)b;
    seq = *sq;
    __atomic_store_n(sq, seq | 1u, __ATOMIC_RELEASE);    /* odd: writing */
    if (mx >= mn && (uint32_t)(mx - mn) < LBL_MAX && ((pr && pr->text) || names))
        n = (uint32_t)(mx - mn) + 1u;
    for (i = 0; i < n; i++) {
        char *o = (char *)b + 16u + LBL_LEN + i * LBL_LEN;
        if (pr) {
            o[0] = 0;
            pr->text(mn + (int32_t)i, o, LBL_LEN);
        } else {
            const char *e = names ? strchr(names, '|') : 0;
            size_t l = names ? (e ? (size_t)(e - names) : strlen(names)) : 0;
            l = l < LBL_LEN - 1u ? l : LBL_LEN - 1u;
            memcpy(o, names ? names : "", l);
            names = e ? e + 1 : 0;
            o += l;
        }
        o[pr ? LBL_LEN - 1u : 0] = 0;
    }
    memset(b + 16, 0, LBL_LEN);
    if (pr && pr->name)
        strncpy((char *)b + 16, pr->name, LBL_LEN - 1u);
    memcpy(b + 4, &mn, 4);
    memcpy(b + 8, &mx, 4);
    memcpy(b + 12, &n, 4);
    __atomic_store_n(sq, (seq | 1u) + 1u, __ATOMIC_RELEASE);
}

/* What each knob turns now (the worker, a few times a second of device time): see fp_kn_val. The labels are written again
 * when what the knob sets changes (its parameter, range, the core's epoch or core), or when the current value's text no
 * longer matches the one written (a text that follows other settings). */
static void fp_knobs_update(const fp_dev_t *d)
{
    static struct { int32_t t, mn, mx, core; uint32_t epoch; } last[7];
    static int ready;
    const fm1core_t *c = d->c;
    int k, np = fp_loaded >= 0 ? fp_core_npatch[fp_loaded] : 0;
    uint32_t epoch = 0;
    if (!ready) {
        for (k = 0; k < 7; k++)
            last[k].t = -3;
        ready = 1;
    }
    if (c && c->param_epoch)
        epoch = c->param_epoch();
    for (k = 0; k < 7; k++) {
        int32_t mn = 0, mx = 0, v = 0, t = -1;
        const uint8_t role = fp_enc_role[k];
        const fm1param_t *pr = 0;
        if (role == FM1P_E_PRESETS && np > 0) {
            mx = np - 1;
            v = fp_preset_want - fp_core_poff[fp_loaded];
            v = v < 0 ? 0 : v > mx ? mx : v;
            t = -2;
        } else if (c && c->knob_target && c->params && (t = c->knob_target(role)) >= 0 && (uint32_t)t < c->nparams
                   && c->params[t].max > c->params[t].min) {
            pr = &c->params[t];
            mn = pr->min;
            mx = pr->max;
            v = pr->get ? pr->get() : pr->def;
        } else if (role != FM1P_E_PRESETS) {
            mn = 0;
            mx = 127;
            v = fp_kn_fb[k];
            t = -3;
        } else
            t = -1;
        fp_kn_min[k] = mn;
        fp_kn_max[k] = mx;
        fp_kn_val[k] = v;
        if (fp_shm) {
            int stale = last[k].t != t || last[k].mn != mn || last[k].mx != mx || last[k].core != fp_loaded
                        || last[k].epoch != epoch;
            if (!stale && pr && pr->text && (uint32_t)(v - mn) < LBL_MAX) {
                char now[LBL_LEN];
                now[0] = 0;
                pr->text(v, now, LBL_LEN);
                now[LBL_LEN - 1u] = 0;
                stale = strcmp(now, (const char *)fp_shm + LBL_OFF + 16u + (uint32_t)k * LBL_KNOB + 16u + LBL_LEN
                                    + (uint32_t)(v - mn) * LBL_LEN) != 0;
            }
            if (stale) {
                fp_labels_write(k, mn, mx, pr, t == -2 ? fp_core_pnames[fp_loaded] : 0);
                last[k].t = t;
                last[k].mn = mn;
                last[k].mx = mx;
                last[k].core = fp_loaded;
                last[k].epoch = epoch;
            }
        }
    }
}

static void fp_dbg(const char *what, float v);
static void fp_run_ms(fp_dev_t *d)                       /* engine/device.cpp Device::run_ms */
{
    const fm1core_t *c = d->c;
    const uint32_t ms = d->ms++;
    int frame;
    {   /* the Presets knob: one step per FP_STEP_MS of device time. The firmware takes one step per tick however big a turn
         * is, and drops steps that come closer than ~16 ms, so a burst would land on a different patch each time. */
        fm1panel_t *p = c->panel;
        int32_t want = fp_preset_want;
        if (d->track_pending) {                          /* the Algorithm knob selects the track: it goes first */
            if ((int32_t)(ms - d->track_next) >= 0) {
                int dir = d->track_pending > 0 ? 1 : -1, nt = d->track + dir;
                d->track_pending -= dir;
                p->enc[p->enc_id[FM1P_E_ALGO]] += dir * p->enc_dir[FM1P_E_ALGO];
                if (nt >= 0 && nt < d->tracks) {         /* (the firmware stops at the ends) */
                    d->pos[d->track] = d->preset_at;
                    d->track = nt;
                    d->preset_at = d->pos[nt];
                    d->hold = want;                      /* the new track keeps its patch until the Presets value changes */
                }
                d->track_next = ms + FP_STEP_MS;
                if ((int32_t)(d->preset_next - ms) < (int32_t)FP_STEP_MS)   /* (the Presets steps wait for the track to settle) */
                    d->preset_next = ms + FP_STEP_MS;
            }
        } else {
            if (d->hold >= 0 && want != d->hold)
                d->hold = -1;
            if (d->hold < 0 && want != d->preset_at && (int32_t)(ms - d->preset_next) >= 0) {
                int dir = want > d->preset_at ? 1 : -1;
                p->enc[p->enc_id[FM1P_E_PRESETS]] += dir * p->enc_dir[FM1P_E_PRESETS];
                d->preset_at += dir;
                d->preset_next = ms + (d->preset_at == want && d->quiet_ms ? d->quiet_ms : d->step_ms);
                fp_dbg("preset step: now at (device ms in next line)", (float)d->preset_at);
                fp_dbg("  device ms", (float)ms);
            }
        }
    }
    c->tick(ms);
    frame = ms == 0 || ms - d->last_frame >= 15u;
    if (frame) {
        d->last_frame = ms;
        c->frame();
    } else {
        c->idle();
    }
    while (d->frames_done + FM1P_BLOCK <= (uint64_t)ms * FM1P_FS / 1000u) {
        int16_t blk[FM1P_BLOCK * 2];
        uint32_t k;
        c->audio(blk, FM1P_BLOCK);
        for (k = 0; k < FM1P_BLOCK; k++) {
            uint32_t i = fp_aw % AR;
            fp_ar_l[i] = (float)blk[2 * k] * (1.0f / 32768.0f);
            fp_ar_r[i] = (float)blk[2 * k + 1] * (1.0f / 32768.0f);
            __atomic_store_n(&fp_aw, fp_aw + 1u, __ATOMIC_RELEASE);
        }
        d->frames_done += FM1P_BLOCK;
    }
}

static void *fp_worker(void *arg)
{
    fp_dev_t d;
    uint32_t last_pub = 0, last_chk = 0;
    int cur = -1;
    struct timespec nx;
    (void)arg;
    memset(&d, 0, sizeof d);
    while (!fp_stop) {
        uint32_t fill = __atomic_load_n(&fp_aw, __ATOMIC_RELAXED) - __atomic_load_n(&fp_ar, __ATOMIC_ACQUIRE);
        int want = fp_want;
        if (want >= fp_ncores)
            want = fp_ncores - 1;
        if (want >= 0 && (want != cur || (d.c && d.c->halted && d.c->halted()))) {
            fp_dev_close(&d);                            /* (a halted firmware rebooted itself: power it on again) */
            fp_booted = 0;
            cur = want;                                  /* a core that fails to load is not retried until the port changes */
            if (fp_dev_open(&d, want)) {
                fp_booted = 1;
                last_pub = last_chk = 0;
            }
        }
        if (d.c && fill < AR_TARGET) {
            uint32_t i;
            while (__atomic_load_n(&fp_qr, __ATOMIC_RELAXED) != __atomic_load_n(&fp_qw, __ATOMIC_ACQUIRE)) {
                uint32_t r = __atomic_load_n(&fp_qr, __ATOMIC_RELAXED);
                if (!fp_do(&d, &fp_q[r % CQ]))
                    break;                               /* (the core is full: run it, then offer the rest again) */
                __atomic_store_n(&fp_qr, r + 1u, __ATOMIC_RELEASE);
            }
            if (d.btn_held) {
                for (i = 0; i < FM1P_NB; i++)
                    if ((d.btn_held >> i & 1u) && (int32_t)(d.ms - d.btn_release[i]) >= 0) {
                        d.btn_held &= ~(1u << i);
                        d.c->panel->buttons &= ~(1u << d.c->panel->btn_id[i]);
                    }
            }
            fp_run_ms(&d);
            fp_dev_ms = d.ms;
            if (d.ms - last_pub >= 16u) {
                last_pub = d.ms;
                fp_publish(d.c, d.ms, 0);
                fp_knobs_update(&d);
            }
            if (d.ms - last_chk >= 2000u) {              /* sounds / settings the firmware saved: keep them */
                last_chk = d.ms;
                if (d.c->flash_dirty && d.c->flash_dirty() != d.saved_dirty) {
                    d.saved_dirty = d.c->flash_dirty();
                    /* Disabled: avoid baking patch drift into flash.bin while running. */
                }
            }
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &nx);
        nx.tv_nsec += 1000000L;
        if (nx.tv_nsec >= 1000000000L) {
            nx.tv_nsec -= 1000000000L;
            nx.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &nx, 0);
    }
    fp_dev_close(&d);
    return 0;
}

/* ------------------------------------------------------------------- audio --- */
#define FP_TRIM 2.0f                                     /* +6 dB: the device's line level sits low next to Zynthian's other synths */
typedef struct {
    LV2_URID_Map *map;
    LV2_URID midi_ev, k_fw, k_fw_id, k_patch, t_int, t_str;
    const LV2_Atom_Sequence *in;
    float *out[2];
    const float *cp[FP_NCTL];
    float *op[FP_NOUT];
    float last[FP_NCTL];
    int have_last;
    double ratio;                                        /* source frames per output frame (44100 / host rate) */
    double t;
    float pl, pr, nl, nr;
    int primed;
    char bundle[600];
} fp_t;

static void fp_pull(float *l, float *r)
{
    uint32_t rd = __atomic_load_n(&fp_ar, __ATOMIC_RELAXED), wr = __atomic_load_n(&fp_aw, __ATOMIC_ACQUIRE);
    if (wr == rd) {
        *l = *r = 0.0f;
        fp_underruns++;
        return;
    }
    *l = fp_ar_l[rd % AR] * FP_TRIM;
    *r = fp_ar_r[rd % AR] * FP_TRIM;
    __atomic_store_n(&fp_ar, rd + 1u, __ATOMIC_RELEASE);
}

static void fp_midi(fp_t *z, const uint8_t *m, uint32_t sz)
{
    uint32_t st, d1, d2, cin;
    int notes_as_keys = z->cp[C_NOTES - C_LEVEL] && *z->cp[C_NOTES - C_LEVEL] >= 0.5f;
    if (sz >= 2 && m[0] == 0xF0u) {                      /* SysEx: as USB-MIDI packets, CIN 4 (3 bytes, more follow), 5/6/7 (ends with 1/2/3) */
        uint32_t i = 0;
        while (i < sz) {
            uint32_t n = sz - i >= 3u ? 3u : sz - i, pkt = 0, j;
            const int last = i + n >= sz;
            for (j = 0; j < n; j++)
                pkt |= (uint32_t)m[i + j] << (8u * (j + 1u));
            pkt |= last ? 4u + n : 4u;
            fp_push(K_MIDI, 0, (int32_t)pkt);
            i += n;
        }
        return;
    }
    if (sz < 1 || m[0] < 0x80u || m[0] >= 0xF0u)
        return;                                          /* channel messages and SysEx only (clock etc. are not passed) */
    st = m[0];
    d1 = sz > 1 ? m[1] & 0x7Fu : 0;
    d2 = sz > 2 ? m[2] & 0x7Fu : 0;
    cin = st >> 4;
    if ((st & 0xF0u) == 0xB0u && (d1 == 123u || d1 == 120u))
        fp_push(K_ALLOFF, 0, 0);
    if (notes_as_keys && ((st & 0xF0u) == 0x90u || (st & 0xF0u) == 0x80u)) {
        if (d1 >= FM1P_NOTE0 && d1 < FM1P_NOTE0 + FM1P_NKEY)
            fp_push(K_KEY, (uint8_t)(d1 - FM1P_NOTE0), (st & 0xF0u) == 0x90u && d2 ? (int32_t)d2 : 0);
        return;
    }
    if (cin == 0xC || cin == 0xD)
        d2 = 0;
    fp_push(K_MIDI, 0, (int32_t)(cin | st << 8 | d1 << 16 | d2 << 24));
}

static LV2_Handle fp_instantiate(const LV2_Descriptor *d, double rate, const char *bundle, const LV2_Feature *const *f)
{
    fp_t *z;
    int i;
    (void)d;
    if (fp_instances) {
        fprintf(stderr, "fm1player: one instance per process (a core's state is static)\n");
        return 0;
    }
    z = (fp_t *)calloc(1, sizeof *z);
    if (!z)
        return 0;
    for (i = 0; f && f[i]; i++)
        if (!strcmp(f[i]->URI, LV2_URID__map))
            z->map = (LV2_URID_Map *)f[i]->data;
    if (!z->map) {
        fprintf(stderr, "fm1player: the host gives no urid:map\n");
        free(z);
        return 0;
    }
    snprintf(z->bundle, sizeof z->bundle, "%s", bundle ? bundle : ".");
    fp_scan(z->bundle);
    if (!fp_ncores)
        fprintf(stderr, "fm1player: no *.fm1core in $FM1_CORES, %s/cores or ~/.fm1player/cores: silent\n", z->bundle);
    fp_presets_write(z->bundle);                         /* (the banks follow the cores found) */
    fp_patch_counts(z->bundle);
    z->midi_ev = z->map->map(z->map->handle, LV2_MIDI__MidiEvent);
    z->k_fw = z->map->map(z->map->handle, FP_URI "#firmware");
    z->k_fw_id = z->map->map(z->map->handle, FP_URI "#firmware_id");
    z->k_patch = z->map->map(z->map->handle, FP_URI "#patch");
    z->t_int = z->map->map(z->map->handle, LV2_ATOM__Int);
    z->t_str = z->map->map(z->map->handle, LV2_ATOM__String);
    z->ratio = 44100.0 / (rate > 1000.0 ? rate : 44100.0);
    fp_instances = 1;
    fp_want = -1;
    fp_shm_open();
    return z;
}
static void fp_connect(LV2_Handle h, uint32_t port, void *data)
{
    fp_t *z = (fp_t *)h;
    if (port == P_MIDI)
        z->in = (const LV2_Atom_Sequence *)data;
    else if (port == P_OUT_L)
        z->out[0] = (float *)data;
    else if (port == P_OUT_R)
        z->out[1] = (float *)data;
    else if (port >= C_LEVEL && port < O_VAL0)
        z->cp[port - C_LEVEL] = (const float *)data;
    else if (port >= O_VAL0 && port < FP_NPORT)
        z->op[port - O_VAL0] = (float *)data;
}
static void fp_activate(LV2_Handle h)
{
    (void)h;
    if (!fp_run_flag) {
        fp_stop = 0;
        if (pthread_create(&fp_thr, 0, fp_worker, 0) == 0)
            fp_run_flag = 1;
    }
}

static int fp_dbg_fd = -2;                              /* set FM1_DEBUG=1: /tmp/fm1player_ports.log, one line per Firmware/Presets change */
static void fp_dbg(const char *what, float v)
{
    char b[96];
    struct timespec t;
    int n;
    if (fp_dbg_fd == -2)
        fp_dbg_fd = getenv("FM1_DEBUG") ? open("/tmp/fm1player_ports.log", O_WRONLY | O_CREAT | O_APPEND, 0644) : -1;
    if (fp_dbg_fd < 0)
        return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    n = snprintf(b, sizeof b, "%ld.%03ld %s = %g\n", (long)t.tv_sec, t.tv_nsec / 1000000, what, (double)v);
    if (write(fp_dbg_fd, b, (size_t)n) < 0) {}
}
static void fp_controls(fp_t *z)
{
    int i;
    for (i = 0; i < FP_NCTL; i++) {
        float v;
        if (!z->cp[i])
            continue;
        v = *z->cp[i];
        if (i == 0) {                                    /* Level -> the MASTER pot */
            if (!z->have_last || v != z->last[0])
                fp_push(K_MASTER, 0, (int32_t)(fminf(1.0f, fmaxf(0.0f, v)) * 1023.0f + 0.5f));
        } else if (i == C_NOTES - C_LEVEL) {
            if (z->have_last && v < 0.5f && z->last[i] >= 0.5f)
                fp_push(K_ALLOFF, 0, 0);
        } else if (i >= C_ENC0 - C_LEVEL && i < C_BTN0 - C_LEVEL) {   /* a knob: a nudge of one detent, see fp_enc_role */
            int dir = v >= 0.5f ? 1 : v <= -0.5f ? -1 : 0;
            if (z->have_last && dir && v != z->last[i]) {
                uint8_t role = fp_enc_role[i - (C_ENC0 - C_LEVEL)];
                if (role == FM1P_E_PRESETS) {                /* (paced and counted by fp_run_ms, so a preset saved later recalls it) */
                    int32_t pw = fp_preset_want + dir;
                    fp_preset_want = pw < 0 ? 0 : pw;
                } else {
                    int k = i - (C_ENC0 - C_LEVEL);
                    int fl = fp_loaded;
                    int has_target = fl >= 0 && fp_core_npatch[fl] >= 0;
                    (void)has_target;
                    {
                        int32_t nv = fp_kn_fb[k] + dir;
                        fp_kn_fb[k] = nv < 0 ? 0 : nv > 127 ? 127 : nv;
                    }
                    fp_push(K_ENC, role, dir);
                }
            }
        } else if (i >= C_SET0 - C_LEVEL) {              /* a knob set: an absolute value, see fp_kn_val */
            if (z->have_last && v != z->last[i] && v > FP_SET_REST + 0.5f) {
                const int k = i - (C_SET0 - C_LEVEL);
                const int32_t iv = (int32_t)lrintf(v);
                const int fl = fp_loaded, np = fl >= 0 ? fp_core_npatch[fl] : 0;
                if (fp_enc_role[k] == FM1P_E_PRESETS) {
                    if (np > 0) {                        /* (the worker steps the Presets knob there, see fp_run_ms) */
                        fp_preset_want = (iv < 0 ? 0 : iv >= np ? np - 1 : iv) + fp_core_poff[fl];
                        fp_kn_val[k] = iv < 0 ? 0 : iv >= np ? np - 1 : iv;
                    }
                } else {
                    fp_push(K_SET, (uint8_t)k, iv);
                }
            }
        } else if (z->have_last && v >= 0.5f && z->last[i] < 0.5f) {
            fp_push(K_BTN, (uint8_t)(i - (C_BTN0 - C_LEVEL)), 0);     /* a button: rising edge */
        }
        z->last[i] = v;
    }
    if (fp_want < 0)                                     /* (no preset chosen yet: the first firmware) */
        fp_want = 0;
    z->have_last = 1;
}

static void fp_run_cb(LV2_Handle h, uint32_t n)
{
    fp_t *z = (fp_t *)h;
    uint32_t o;
    int k;
    fp_controls(z);
    for (k = 0; k < 7; k++) {                            /* what each knob turns now (fp_knobs_update) */
        if (z->op[k]) *z->op[k] = (float)fp_kn_val[k];
        if (z->op[7 + k]) *z->op[7 + k] = (float)fp_kn_min[k];
        if (z->op[14 + k]) *z->op[14 + k] = (float)fp_kn_max[k];
    }
    if (z->in) {
        LV2_ATOM_SEQUENCE_FOREACH(z->in, ev)
        {
            if (ev->body.type == z->midi_ev)
                fp_midi(z, (const uint8_t *)(ev + 1), ev->body.size);
        }
    }
    if (!z->out[0] || !z->out[1])
        return;
    if (z->ratio > 0.9999 && z->ratio < 1.0001) {
        for (o = 0; o < n; o++)
            fp_pull(&z->out[0][o], &z->out[1][o]);
        return;
    }
    if (!z->primed) {                                    /* linear resampling: 44.1 kHz source to the host's rate */
        fp_pull(&z->nl, &z->nr);
        z->t = 1.0;
        z->primed = 1;
    }
    for (o = 0; o < n; o++) {
        while (z->t >= 1.0) {
            z->t -= 1.0;
            z->pl = z->nl;
            z->pr = z->nr;
            fp_pull(&z->nl, &z->nr);
        }
        z->out[0][o] = z->pl + (z->nl - z->pl) * (float)z->t;
        z->out[1][o] = z->pr + (z->nr - z->pr) * (float)z->t;
        z->t += z->ratio;
    }
}
static void fp_deactivate(LV2_Handle h)
{
    (void)h;
    if (fp_run_flag) {
        fp_push(K_ALLOFF, 0, 0);
        fp_stop = 1;
        pthread_join(fp_thr, 0);
        fp_run_flag = 0;
    }
}
static void fp_cleanup(LV2_Handle h)
{
    fp_deactivate(h);
    if (fp_shm) {
        munmap(fp_shm, SHM_SIZE);
        fp_shm = 0;
        unlink(fp_shm_path);
    }
    fp_instances = 0;
    free(h);
}
/* The firmware and the patch come with a bank/preset (or a host's saved state) as LV2 state:
 *   #firmware_id  string: the core's id (its file name without .fm1core), so adding or removing a core does not move it
 *   #firmware     integer: its index in the sorted list (read only when there is no #firmware_id: older states)
 *   #patch        integer: the Presets steps from power-on
 * A #firmware_id that is not among the cores found leaves the firmware and the patch as they are. */
static int fp_core_index(const char *id)
{
    int i;
    for (i = 0; i < fp_ncores; i++)
        if (!strcmp(fp_core_id[i], id))
            return i;
    return -1;
}
static LV2_State_Status fp_state_save(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle sh, uint32_t flags, const LV2_Feature *const *f)
{
    fp_t *z = (fp_t *)h;
    int32_t fw = fp_want < 0 ? 0 : fp_want, pt = fp_preset_want;
    (void)flags; (void)f;
    if (fw < fp_ncores)
        store(sh, z->k_fw_id, fp_core_id[fw], strlen(fp_core_id[fw]) + 1, z->t_str, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    store(sh, z->k_fw, &fw, sizeof fw, z->t_int, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    store(sh, z->k_patch, &pt, sizeof pt, z->t_int, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    return LV2_STATE_SUCCESS;
}
static LV2_State_Status fp_state_restore(LV2_Handle h, LV2_State_Retrieve_Function get, LV2_State_Handle sh, uint32_t flags, const LV2_Feature *const *f)
{
    fp_t *z = (fp_t *)h;
    size_t sz;
    uint32_t ty, fl;
    const int32_t *v;
    const char *id;
    (void)flags; (void)f;
    if ((id = (const char *)get(sh, z->k_fw_id, &sz, &ty, &fl)) && ty == z->t_str && sz > 1 && sz <= sizeof fp_core_id[0] && !id[sz - 1]) {
        int i = fp_core_index(id);
        fp_dbg("state firmware id -> index", (float)i);
        if (i < 0) {
            fprintf(stderr, "fm1player: firmware '%s' is not in %s: kept the one running\n", id, fp_cores_dir[0] ? fp_cores_dir : "the cores folders");
            return LV2_STATE_SUCCESS;                    /* (its patch would mean nothing on another firmware) */
        }
        fp_want = i;
    } else if ((v = (const int32_t *)get(sh, z->k_fw, &sz, &ty, &fl)) && sz == sizeof *v && ty == z->t_int) {
        fp_dbg("state firmware", (float)*v);
        fp_want = *v < 0 ? 0 : *v;
    }
    if ((v = (const int32_t *)get(sh, z->k_patch, &sz, &ty, &fl)) && sz == sizeof *v && ty == z->t_int) {
        fp_dbg("state patch", (float)*v);
        fp_preset_want = *v < 0 ? 0 : *v;
        fp_state_patch_pending = 1;
    }
    return LV2_STATE_SUCCESS;
}
static const LV2_State_Interface fp_state = {fp_state_save, fp_state_restore};
static const void *fp_ext(const char *uri)
{
    return !strcmp(uri, LV2_STATE__interface) ? &fp_state : 0;
}

static const LV2_Descriptor fp_desc = {FP_URI, fp_instantiate, fp_connect, fp_activate, fp_run_cb, fp_deactivate, fp_cleanup, fp_ext};
LV2_SYMBOL_EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t i) { return i == 0 ? &fp_desc : 0; }

/* for the test harness (not part of the LV2 interface) */
LV2_SYMBOL_EXPORT int fm1player_debug(int what)
{
    if (what == 0) return fp_booted;
    if (what == 1) return (int)fp_dev_ms;
    if (what == 2) return (int)fp_underruns;
    if (what == 3) return fp_loaded;
    if (what == 4) return fp_ncores;
    if (what == 5) { const char *b = getenv("FM1_BUNDLE"); return fp_presets_write(b ? b : ".."); }
    return -999;
}
