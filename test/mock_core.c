/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* A mock firmware core for test_knobs.c: reports which panel role each turned knob / pressed button reached. For
 * test_knob_ranges.c it also has a parameter map: Knob 1 turns "Cutoff" (0..127), Knob 2 turns "Wave" (0..4) on page 1
 * only (FX flips the page), the other knobs nothing (navigation). */
#include <stdio.h>
#include <string.h>
#include "fm1core.h"
static fm1panel_t cp;
static void m_options(const char *p, int a, int b, int c) { (void)p, (void)a, (void)b, (void)c; }
static void m_init(int demo)
{
    int i;
    (void)demo;
    for (i = 0; i < FM1P_NB; i++) cp.btn_id[i] = (uint8_t)i;
    for (i = 0; i < FM1P_NE - 1; i++) cp.enc_id[i] = (uint8_t)i, cp.enc_dir[i] = 1;
    cp.ready = 1;
}
static int32_t m_cutoff = 64, m_wave = 1;
static uint32_t m_page, m_epoch = 1;
static void m_tick(uint32_t ms)
{
    static uint32_t pb;
    int e;
    uint32_t b;
    (void)ms;
    for (e = 0; e < FM1P_NE - 1; e++)                     /* the matrix encoder e is the role e of the core's table */
        if (cp.enc[e]) { { FILE *f = fopen("/tmp/kb/log", "a"); if (f) { fprintf(f, "%d\n", e); fclose(f); } } cp.enc[e] = 0; }
    for (b = 0; b < FM1P_NB; b++)
        if ((cp.buttons >> b & 1u) && !(pb >> b & 1u) && b == 0u) { m_page ^= 1u; m_epoch++; }   /* FX: the other page */
    pb = cp.buttons;
}
static int32_t m_get_cutoff(void) { return m_cutoff; }
static void m_set_cutoff(int32_t v) { m_cutoff = v < 0 ? 0 : v > 127 ? 127 : v; }
static int32_t m_get_wave(void) { return m_wave; }
static void m_set_wave(int32_t v) { m_wave = v < 0 ? 0 : v > 4 ? 4 : v; }
/* the firmware's own text: Cutoff is stored 0..127 and shown 0..100 % (as Felucca's), Wave by name */
static void m_text_cutoff(int32_t v, char *b, uint32_t n) { snprintf(b, n, "%d %%", (int)((v * 100 + 63) / 127)); }
static void m_text_wave(int32_t v, char *b, uint32_t n) { snprintf(b, n, "Wave %c", 'A' + (int)v); }
static const fm1param_t m_params[2] = {
    {.name = "Cutoff", .min = 0, .max = 127, .def = 64, .unit = "", .get = m_get_cutoff, .set = m_set_cutoff,
     .text = m_text_cutoff},
    {.name = "Wave", .min = 0, .max = 4, .def = 1, .unit = "", .get = m_get_wave, .set = m_set_wave,
     .text = m_text_wave},
};
static uint32_t m_param_epoch(void) { return m_epoch; }
static int32_t m_knob_target(int role) { return role == FM1P_E_K1 ? 0 : role == FM1P_E_K2 && m_page ? 1 : -1; }
static void m_nop(void) {}
static void m_audio(int16_t *s, uint32_t n) { memset(s, 0, n * 4u); }
static int m_midi_in(uint32_t p) { (void)p; return 1; }
static int m_out(uint32_t *p) { (void)p; return 0; }
static void m_stats(uint32_t *a, uint32_t *b) { if (a) *a = 0; if (b) *b = 0; }
static void m_info(char *b, uint32_t n) { snprintf(b, n, "mock"); }
static int m_halted(void) { return 0; }
static int m_stage(const uint8_t *b, uint32_t n) { (void)b, (void)n; return 1; }
static uint8_t *m_flash(void) { return 0; }
static uint32_t m_dirty(void) { return 0; }
static int m_sync(void) { return 1; }
static const fm1core_t core = {
    .abi_version = FM1CORE_ABI, .id = "mock", .name = "Mock", .version = "0", .source_url = "", .family = "mock",
    .license = "GPL-3.0-only", .flash_size = 0,
    .button_names = {"FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"},
    .panel = &cp, .options = m_options, .init = m_init, .tick = m_tick, .frame = m_nop, .idle = m_nop, .audio = m_audio,
    .midi_in = m_midi_in, .midi_out_take = m_out, .dump = m_nop, .stats = m_stats, .ui_info = m_info, .shutdown = m_nop,
    .halted = m_halted, .flash_stage = m_stage, .flash = m_flash, .flash_dirty = m_dirty, .flash_sync = m_sync,
    .params = m_params, .nparams = 2, .param_epoch = m_param_epoch, .knob_target = m_knob_target,
    .credits = "mock",
};
__attribute__((visibility("default"))) const fm1core_t *fm1core_get(uint32_t abi)
{
    return abi >= FM1CORE_ABI_MIN && abi <= FM1CORE_ABI ? &core : 0;
}
