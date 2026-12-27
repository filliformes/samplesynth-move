/* SampleSynth multimode filter: 36 analog-modelled modes, per voice.
 * Author: Filliformes · License: MIT
 *
 * Every mode models a real circuit (sources and derivations:
 * docs/filter-research.md). Six engines carry them:
 *
 *   SVF    nonlinear state-variable: OTA integrators (secant-solved), optional
 *          diode damping, saturating summer, rails. Clean LP/HP/BP/notch/peak
 *          (CEM/SSM-style OTA SVF with a wide linear range), Oberheim SEM,
 *          OB-SX (CEM3320 12 dB, asymmetric), EDP Wasp (CMOS summer), Polivoks
 *          (slew-limited op-amp integrators, rails), Sherman (two in series).
 *   LADDER 4-stage ladder, every stage saturating (mystran fixed-pivot solve):
 *          transistor stages (Moog, SSM2044) or OTA stages (SSM2040, ARP 4072,
 *          CEM3320 asymmetric, CEM3372 with passband compensation), pole taps.
 *   IR3109 Roland OTA cascade with a saturating resonance OTA and optional
 *          input-into-resonance compensation (Juno-60 / Jupiter-8 vs 100M).
 *   DIODE  coupled diode ladder, per-rung diode secants, Newton-solved input
 *          pair: TB-303 (half-size 4th cap, coupling HPFs) and EMS VCS3
 *          (3-diode termination, output after the feedback amp).
 *   SK     Sallen-Key solved as a 2x2 nodal system: Steiner-Parker (diode
 *          VCRs, clipping amp) and Korg-35 MS-20 Rev 1 (C1 = 3 C2, diode
 *          limiter in the forward amp).
 *   K35    Korg-35 OTA one-pole pair (MS-20 Rev 2) LP and HP, diode-limited
 *          feedback.
 * plus the Buchla 292 low-pass gate (vactrol-driven circuit coefficients),
 * a BBD comb (bucket-brigade with in-loop reconstruction filter) and a
 * PS-3300-style resonator bank.
 *
 * Drive scales the signal into each circuit's own nonlinearities ("in" sets
 * the level at Drive 0, "knee" where that circuit saturates); full Drive puts
 * a half-scale input 3x past the knee, and the output is made up by the same
 * law, so Drive changes the circuit's behaviour (compression, harmonics,
 * resonance squash) more than its loudness. OTA designs whose passband never
 * saturates in the core (the integrators only see the error signal) get their
 * input stage modelled ("pre": the mixer / input OTA in front). Nonlinear engines run at 2x through
 * a polyphase IIR half-band pair (~70 dB image/alias rejection to 15 kHz).
 *
 * Coefficients: flt_coefs once per voice per block. flt_tick per sample.
 * Header-only so the per-sample path inlines. */
#ifndef SAMPLESYNTH_FILTER_H
#define SAMPLESYNTH_FILTER_H

#include <math.h>
#include <string.h>
#include <stdint.h>

#define FLT_SR        44100.0f
#define FLT_PI        3.14159265358979f
#define FLT_COMB_LEN  2048            /* BBD comb tuned down to ~22 Hz */
#define FLT_DENORM    1e-20f
#define FLT_NZ        24

enum { FE_OFF, FE_OP, FE_SVF, FE_SVF24, FE_LAD, FE_IR, FE_DIODE, FE_SK, FE_K35, FE_K35HP,
       FE_SHER, FE_LPG, FE_BBD, FE_RES };
enum { FO_LP, FO_HP, FO_BP, FO_NOTCH, FO_PEAK, FO_LP2 };
enum { NL_LIN, NL_TANH, NL_ASYM, NL_SLEW, NL_BJT };     /* integrator / stage nonlinearity */
enum { V_303 = 1, V_DF, V_VCS3 };                       /* diode ladder variants */
#define FL_DC     1      /* ~5 Hz DC blocker on the output (AC-coupled circuits, asymmetric stages) */
#define FL_INHP   2      /* input coupling high-pass (~20 Hz) */
#define FL_RTAPER 4      /* reverse-audio resonance taper */

typedef struct {
    const char *name;
    uint8_t eng, out, nl, os, fl, var;
    float in;            /* signal into circuit units at Drive 0 */
    float k0, k1;        /* resonance/damping at knob 0 and 1 (engine units) */
    float a;             /* nonlinearity scale (SVF/IR/OP) or C1/C2 ratio (SK) */
    float kd;            /* SVF diode damping · LAD feedback OTA scale · IR resonance OTA scale · SK VCR knee */
    float c;             /* passband compensation (LAD/IR) · comb sign (BBD) */
    float beta;          /* asymmetry (CEM3320) */
    float rail;          /* integrator rails (Polivoks / safety) */
    float sumR, sumB;    /* summer / amp / feedback limiter level and bias */
    float fmax;          /* cutoff ceiling, Hz */
    float pre;           /* input stage (mixer / input OTA) clip level, circuit units; 0 = the core saturates itself */
    float knee;          /* level where the circuit saturates (0 = 1): sets the Drive range and makeup */
    float trim;          /* level match against Off (tests/harness.c) */
    float cost;          /* Move CPU, us per channel per 128-frame block, filter only (tests/device_test.c) */
} fmode_t;

#define CLEAN(n, o, k1_) { .name = n, .eng = FE_SVF, .out = o, .nl = NL_TANH, .in = 0.5f, .k0 = 2.0f, .k1 = k1_, \
                       .a = 0.25f, .rail = 8.0f, .fmax = 20000, .pre = 1.0f, .trim = 1.0f, .cost = 15.0f }
#define LADDER(n, o, nl_, k1_, kd_, c_, beta_, fl_, fmax_, in_, pre_, trim_, cost_) \
                     { .name = n, .eng = FE_LAD, .out = o, .nl = nl_, .os = 1, .fl = fl_, .in = in_, .k1 = k1_, \
                       .kd = kd_, .c = c_, .beta = beta_, .fmax = fmax_, .pre = pre_, .trim = trim_, .cost = cost_ }

/* Display order: utility, ladders, OTA cascades, state-variables, diode, Sallen-Key, specials. */
static const fmode_t FMODES[] = {
    { .name = "Off", .eng = FE_OFF, .in = 1.0f, .cost = 0.0f, .trim = 1.0f },
    { .name = "LP 6",  .eng = FE_OP, .out = FO_LP, .nl = NL_TANH, .in = 0.5f, .a = 0.25f, .fmax = 20000, .pre = 1.0f, .cost = 11.0f, .trim = 1.0f },
    CLEAN("LP 12", FO_LP, 0.06f),
    { .name = "LP 24", .eng = FE_SVF24, .out = FO_LP, .nl = NL_TANH, .in = 0.5f, .k1 = 0.05f, .a = 0.25f, .rail = 8.0f,
      .fmax = 20000, .pre = 1.0f, .cost = 20.0f, .trim = 1.0f },
    { .name = "HP 6",  .eng = FE_OP, .out = FO_HP, .nl = NL_TANH, .in = 0.5f, .a = 0.25f, .fmax = 20000, .pre = 1.0f, .cost = 11.0f, .trim = 1.0f },
    CLEAN("HP 12", FO_HP, 0.06f),
    CLEAN("BPF 12", FO_BP, 0.06f),
    CLEAN("Notch", FO_NOTCH, 0.06f),
    CLEAN("Peak", FO_PEAK, 0.15f),
    /* Transistor ladder (Minimoog, Micromoog, ARP 4012) and its pole-mix taps (Xpander style,
     * whose input VCA clips before the taps). */
    LADDER("Moog",       FO_LP,  NL_BJT,  4.4f, 0,    0, 0,     0, 20000, 0.6f, 0,    1.0f, 58.5f),
    LADDER("Ladder 2P",  FO_LP2, NL_BJT,  4.4f, 0,    0, 0,     0, 20000, 0.6f, 1.5f, 1.0f, 68.0f),
    LADDER("Ladder HP",  FO_HP,  NL_BJT,  4.2f, 0,    0, 0,     0, 20000, 0.6f, 1.5f, 1.0f, 62.3f),
    LADDER("Ladder BPF", FO_BP,  NL_BJT,  4.0f, 0,    0, 0,     0, 20000, 0.6f, 1.5f, 0.5f, 61.6f),
    /* OTA ladders: Prophet-5 Rev 1/2 (SSM2040), OB-Xa 24 dB / Prophet Rev 3 (CEM3320),
     * Chroma Polaris (CEM3372, passband kept), Voyetra-8 (SSM2044), ARP 4072/4075. */
    LADDER("Prophet",    FO_LP,  NL_TANH, 4.4f, 0,    0, 0,     0, 20000, 0.7f, 1.0f, 1.0f, 67.0f),
    LADDER("OB-Xa",      FO_LP,  NL_ASYM, 4.8f, 0.5f, 0, 0.12f, FL_DC, 20000, 0.7f, 1.0f, 1.0f, 75.2f),
    LADDER("Polaris",    FO_LP,  NL_TANH, 4.6f, 0.6f, 1, 0,     0, 20000, 0.7f, 1.0f, 1.0f, 72.0f),
    LADDER("Voyetra",    FO_LP,  NL_BJT,  4.8f, 0.7f, 0, 0,     FL_RTAPER, 20000, 1.2f, 0, 1.0f, 55.9f),
    LADDER("ARP",        FO_LP,  NL_TANH, 4.3f, 0,    0, 0,     0, 12000, 0.7f, 1.0f, 1.0f, 67.5f),
    /* Roland IR3109: Juno-60 / Jupiter-8 (compensated), System-100M (not). */
    { .name = "Juno", .eng = FE_IR, .out = FO_LP, .os = 1, .in = 0.6f, .k1 = 4.6f, .a = 0.6f, .kd = 1.0f, .c = 1.0f,
      .fmax = 20000, .pre = 1.0f, .cost = 60.3f, .trim = 1.0f },
    { .name = "100M", .eng = FE_IR, .out = FO_LP, .os = 1, .in = 0.6f, .k1 = 4.5f, .a = 0.6f, .kd = 1.0f, .c = 0.0f,
      .fmax = 20000, .pre = 1.0f, .cost = 71.3f, .trim = 1.0f },
    /* Nonlinear state-variables. */
    { .name = "SEM", .eng = FE_SVF, .out = FO_LP, .nl = NL_TANH, .os = 1, .in = 0.6f, .k0 = 2.2f, .k1 = 0.0f, .a = 0.5f,
      .kd = 0.35f, .rail = 8.0f, .fmax = 20000, .pre = 1.0f, .cost = 34.0f, .trim = 1.0f },
    { .name = "OB", .eng = FE_SVF, .out = FO_LP, .nl = NL_ASYM, .os = 1, .fl = FL_DC, .in = 0.6f, .k0 = 2.0f, .k1 = -0.04f,
      .a = 0.6f, .beta = 0.12f, .rail = 0.8f, .fmax = 20000, .pre = 1.0f, .cost = 42.5f, .trim = 1.0f },
    { .name = "Wasp", .eng = FE_SVF, .out = FO_LP, .nl = NL_TANH, .os = 1, .fl = FL_DC | FL_INHP, .in = 0.8f,
      .k0 = 2.0f, .k1 = -0.05f, .a = 0.8f, .kd = 0.3f, .rail = 3.0f, .sumR = 1.5f, .sumB = 0.22f,
      .fmax = 20000, .pre = 1.2f, .cost = 50.5f, .trim = 1.0f },
    { .name = "Polivoks", .eng = FE_SVF, .out = FO_LP, .nl = NL_SLEW, .os = 1, .in = 0.8f, .k0 = 2.0f, .k1 = -0.1f,
      .a = 2.5f, .rail = 1.2f, .fmax = 20000, .cost = 25.9f, .trim = 1.0f },
    /* Diode ladders. */
    { .name = "TB-303", .eng = FE_DIODE, .var = V_303, .out = FO_LP, .os = 1, .in = 1.0f, .k1 = 16.0f,
      .fmax = 20000, .cost = 66.5f, .trim = 1.55f },
    { .name = "303 DF", .eng = FE_DIODE, .var = V_DF, .out = FO_LP, .os = 1, .in = 1.0f, .k1 = 22.0f,
      .fmax = 20000, .cost = 67.0f, .trim = 1.55f },
    { .name = "VCS3", .eng = FE_DIODE, .var = V_VCS3, .out = FO_LP, .os = 1, .in = 0.8f, .k1 = 10.0f,
      .fmax = 20000, .cost = 57.6f, .trim = 1.4f },
    /* Sallen-Key. */
    { .name = "Steiner", .eng = FE_SK, .out = FO_LP, .os = 1, .in = 0.8f, .k1 = 3.45f, .a = 1.0f, .kd = 0.8f,
      .sumR = 1.2f, .sumB = 1.2f, .fmax = 20000, .cost = 66.0f, .trim = 1.0f },
    { .name = "MS-20", .eng = FE_SK, .out = FO_LP, .os = 1, .fl = FL_DC, .in = 0.8f, .k1 = 1.73f, .a = 3.0f,
      .sumR = 1.0f, .sumB = 0.8f, .fmax = 20000, .cost = 47.0f, .trim = 1.0f },
    { .name = "MS-20 OTA", .eng = FE_K35, .out = FO_LP, .os = 1, .in = 0.6f, .k1 = 2.2f, .sumR = 1.0f,
      .fmax = 20000, .pre = 1.0f, .cost = 40.0f, .trim = 1.0f },
    { .name = "MS-20 HP", .eng = FE_K35HP, .out = FO_HP, .os = 1, .in = 0.6f, .k1 = 2.2f, .sumR = 0.6f,
      .fmax = 20000, .pre = 1.0f, .cost = 28.0f, .trim = 1.0f },
    /* Specials. */
    { .name = "Sherman", .eng = FE_SHER, .out = FO_LP, .nl = NL_TANH, .os = 1, .in = 0.7f, .k0 = 2.0f, .k1 = 0.04f,
      .a = 0.3f, .rail = 4.0f, .sumR = 1.5f, .fmax = 20000, .cost = 79.3f, .trim = 1.0f },
    { .name = "LPG", .eng = FE_LPG, .out = FO_LP, .in = 0.5f, .fmax = 20000, .knee = 1.5f, .cost = 4.9f, .trim = 1.0f },
    { .name = "BBD Comb+", .eng = FE_BBD, .in = 0.6f, .c = +1.0f, .fmax = 20000, .cost = 6.6f, .trim = 1.0f },
    { .name = "BBD Comb-", .eng = FE_BBD, .in = 0.6f, .c = -1.0f, .fmax = 20000, .cost = 6.6f, .trim = 1.0f },
    { .name = "Resonator", .eng = FE_RES, .out = FO_BP, .in = 0.5f, .fmax = 20000, .cost = 4.9f, .trim = 1.0f },
};
#define N_FMODES ((int)(sizeof FMODES / sizeof FMODES[0]))

/* ── State and coefficients ──────────────────────────────────────────────── */

typedef struct {
    float z[FLT_NZ];                 /* engine state; secant gains are stored as (gain - 1) so zero = linear */
    float os[32];                    /* half-band up/down allpass states */
    float *comb;                     /* BBD delay line of FLT_COMB_LEN, owned by the caller (NULL: never runs BBD) */
    int   ci;
    int   fill;                      /* samples written since the comb was reset (no memset on the audio thread) */
} fstate_t;

typedef struct {
    float g, k, k2;                  /* integrator gain (prewarped at the engine rate), resonance */
    float G;                         /* one-pole TPT gain g/(1+g) */
    float D, M, dw;                  /* drive: input gain, output makeup x trim, linear->saturated blend (Off) */
    float g1, g2;                    /* SK capacitor gains */
    float iR, iB, ikd;               /* SK: 1 / limiter levels, 1 / VCR knee */
    float rt, outg;                  /* diode: taper value, output gain */
    float Ghp, Gi1, Gi2, Gdc;        /* fixed high-passes: 303 feedback, input couplings, DC blocker */
    float lgain;                     /* LPG: DC gain (the cell runs as one SVF in a1..a3) */
    float lmax;                      /* LPG: vactrol light at full envelope (from the cutoff knob) */
    float delay, fb, bg;             /* BBD */
    float fa1[3], fa2[3], fa3[3], fk[3], fgain[3];   /* resonator bands */
    float a1, a2, a3;                /* linear SVF coefficients (LPG resonant, BBD loop filter) */
    float reso;
} fcoef_t;

static inline float flt_tanh(float x) {          /* bounded Padé tanh */
    if (x < -3.0f) return -1.0f;
    if (x >  3.0f) return  1.0f;
    float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

/* tanh(v)/v from the same Padé: the secant ("pivot") gain. */
static inline float flt_sec(float v) {
    float v2 = v * v;
    return v2 > 9.0f ? 1.0f / fabsf(v) : (27.0f + v2) / (27.0f + 9.0f * v2);
}

/* tanh from the same Padé, with its slope (a square: one divide for both). */
static inline float flt_tanh_d(float x, float *d) {
    if (x < -3.0f) { *d = 0.0f; return -1.0f; }
    if (x >  3.0f) { *d = 0.0f; return  1.0f; }
    float x2 = x * x, q = 1.0f / (9.0f + 3.0f * x2), r = (9.0f - x2) * q;
    *d = r * r;
    return x * (27.0f + x2) * q * (1.0f / 3.0f);
}

static inline float flt_clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

static inline void flt_reset(fstate_t *s, int with_comb) {
    memset(s->z, 0, sizeof s->z);
    memset(s->os, 0, sizeof s->os);
    s->ci = 0;
    if (with_comb) s->fill = 0;                  /* the delay reads silence until it has been written */
}

static inline float flt_G(float hz, float fs) { float g = tanf(FLT_PI * hz / fs); return g / (1.0f + g); }

/* TPT one-pole high-pass with state *z. */
static inline float flt_hp1(float *z, float x, float G) {
    float v = (x - *z) * G, lp = v + *z;
    *z = lp + v;
    return x - lp;
}

static inline void svf_coefs(float g, float k, float *a1, float *a2, float *a3) {
    *a1 = 1.0f / (1.0f + g * (g + k));
    *a2 = g * *a1;
    *a3 = g * *a2;
}

/* Linear Cytomic SVF tick; returns band and low. */
static inline void svf_lin(float *ic1, float *ic2, float x, float a1, float a2, float a3, float *bp, float *lp) {
    float v3 = x - *ic2;
    float v1 = a1 * *ic1 + a2 * v3;
    float v2 = *ic2 + a2 * *ic1 + a3 * v3;
    *ic1 = 2.0f * v1 - *ic1 + FLT_DENORM;
    *ic2 = 2.0f * v2 - *ic2;
    *bp = v1; *lp = v2;
}

/* Vowel formants (Hz) for the resonator, morphed A-E-I-O-U along the cutoff knob. */
static const float FORMANTS[5][3] = {
    { 730, 1090, 2440 }, { 530, 1840, 2480 }, { 270, 2290, 3010 },
    { 570,  840, 2410 }, { 300,  870, 2240 },
};

/* Buchla 292 (Parker & D'Angelo, DAFx-13): circuit coefficients from the
 * vactrol level (0..1). Combo (reso 0): C3 = 0, two real poles. Lowpass
 * (reso > 0): C3 and feedback a. Both regimes run as ONE SVF (real poles are
 * just k >= 2), so the states keep their meaning and C3 ramps from 0: the old
 * switch at reso 0.02 reinterpreted the states and jumped C3 (a click). */
static inline void flt_lpg_set(fcoef_t *c, float level, float reso) {
    const float C1 = 1e-9f, C2 = 220e-12f, Ra = 5e6f;
    float I = flt_clampf(5e-3f * level, 1e-5f, 4e-2f);
    float R = 3.464f * powf(I, -1.4f) + 1136.2f;
    float C3 = 4.7e-9f * flt_clampf(reso / 0.1f, 0.0f, 1.0f);
    float a = 1.0f;
    if (C3 > 0.0f) {                                /* C3 (a - 1) -> 0 as C3 -> 0: continuous */
        float amax = (2.0f * C1 * Ra + (C2 + C3) * (Ra + R)) / (C3 * Ra);
        a = 1.0f + reso * (0.98f * amax - 1.0f);
    }
    float al1 = 1.0f + 2.0f * R / Ra;
    float al2 = R * (2.0f * C1 + C2 - C3 * (a - 1.0f) + (C2 + C3) * R / Ra);
    float al3 = R * R * C1 * (C2 + C3);
    c->lgain = 1.0f / al1;
    float disc = al2 * al2 - 4.0f * al1 * al3;
    float g, k;
    if (disc > 0.0f) {
        /* Real poles (combo, low reso): prewarp EACH pole, then express the
         * pair as an SVF: g = sqrt(g1 g2), k = (g1 + g2)/g. Prewarping only
         * sqrt(p1 p2) put the dominant pole near 13 kHz instead of 4.6 kHz
         * with the gate open (+5-6 dB at 8 kHz). At disc = 0 both branches
         * give the same g with k = 2, so the hand-over is continuous. */
        float sq = sqrtf(disc);
        float p1 = (al2 - sq) / (2.0f * al3), p2 = (al2 + sq) / (2.0f * al3);   /* rad/s */
        float g1 = tanf(FLT_PI * flt_clampf(p1 / (2.0f * FLT_PI), 1.0f, 0.45f * FLT_SR) / FLT_SR);
        float g2 = tanf(FLT_PI * flt_clampf(p2 / (2.0f * FLT_PI), 1.0f, 0.45f * FLT_SR) / FLT_SR);
        g = sqrtf(g1 * g2);
        k = (g1 + g2) / g;
    } else {
        float f0 = flt_clampf(sqrtf(al1 / al3) / (2.0f * FLT_PI), 1.0f, 0.45f * FLT_SR);
        g = tanf(FLT_PI * f0 / FLT_SR);
        k = al2 / sqrtf(al1 * al3);                 /* 1/Q */
    }
    svf_coefs(g, flt_clampf(k, 0.02f, 32.0f), &c->a1, &c->a2, &c->a3);
}

/* LPG: vactrol light 0..1 (the voice's envelope through the cell). */
static inline void flt_lpg_light(fcoef_t *c, float vac) { flt_lpg_set(c, vac * c->lmax, c->reso); }

/* Drive 0..1: gain into the circuit, makeup that keeps a half-scale signal level. */
static inline void flt_drive(const fmode_t *m, float drive, float *D, float *M, float *dw) {
    float knee = m->pre > 0.0f ? m->pre : (m->knee > 0.0f ? m->knee : 1.0f);
    float h = 0.5f * m->in / knee;
    float dg = 1.0f + (fmaxf(3.0f / h, 1.0f) - 1.0f) * drive * drive;
    *D = m->in * dg;
    *M = m->trim * flt_tanh(h) / (flt_tanh(h * dg) * m->in);
    *dw = flt_clampf((dg - 1.0f) * 2.0f, 0.0f, 1.0f);
}

/* fc in Hz, reso 0..1, knob_pos 0..1 (resonator vowel position), drive 0..1. */
static inline void flt_coefs(const fmode_t *m, float fc, float reso, float knob_pos, float drive, fcoef_t *c) {
    reso = flt_clampf(reso, 0.0f, 1.0f);
    drive = flt_clampf(drive, 0.0f, 1.0f);
    c->reso = reso;
    float fs = m->os ? 2.0f * FLT_SR : FLT_SR;
    float fcl = flt_clampf(fc, 16.0f, fminf(m->fmax, 0.45f * fs));

    flt_drive(m, drive, &c->D, &c->M, &c->dw);
    c->Gdc = flt_G(5.0f, fs);

    float rt = (m->fl & FL_RTAPER) ? 1.0f - (1.0f - reso) * (1.0f - reso) : reso;
    float g = tanf(FLT_PI * fcl / fs);
    c->g = g;
    c->G = g / (1.0f + g);

    switch (m->eng) {
    case FE_SVF:
    case FE_SHER:
        c->k = m->k0 + (m->k1 - m->k0) * rt;
        c->Gi1 = flt_G(20.0f, fs);
        break;
    case FE_SVF24:
        c->k = 1.848f;
        c->k2 = 0.765f + (m->k1 - 0.765f) * rt;
        break;
    case FE_LAD:
    case FE_IR:
    case FE_K35:
    case FE_K35HP:
        c->k = m->k1 * rt;
        break;
    case FE_DIODE:
        if (m->var == V_VCS3) {
            c->g = tanf(FLT_PI * fcl / fs) / 0.973f;
            c->k = m->k1 * rt + 0.5f;                   /* K + 1/2: the feedback amp sets the output */
            c->outg = c->k;
        } else {
            c->g = 1.41421356f * g;                         /* the peak sits at wc/sqrt2: prewarp the peak, then scale */
            float r = (1.0f - expf(-3.0f * reso)) / (1.0f - expf(-3.0f));
            c->rt = r;
            c->k = m->k1 * r;
            c->outg = 1.0f + (m->var == V_DF ? 2.0f : 1.0f) * r;
            c->Ghp = flt_G(m->var == V_DF ? 90.0f : 150.0f, fs);   /* Devil Fish: more bass */
            c->Gi1 = flt_G(44.5f, fs);
            c->Gi2 = flt_G(24.2f, fs);
        }
        break;
    case FE_SK: {
        float cr = sqrtf(m->a);                         /* C1 = r C2, C1 C2 = 1 */
        c->g1 = g / cr;
        c->g2 = g * cr;
        c->k = m->k1 * rt;
        c->iR = 1.0f / m->sumR; c->iB = 1.0f / m->sumB;
        c->ikd = m->kd > 0.0f ? 1.0f / m->kd : 0.0f;
        break;
    }
    case FE_LPG:                                        /* the voice calls flt_lpg_light as the vactrol moves */
        c->lmax = powf(flt_clampf(fc / 20000.0f, 1e-4f, 1.0f), 1.0f / 1.4f);
        flt_lpg_set(c, c->lmax, reso);
        break;
    case FE_BBD: {
        c->delay = flt_clampf(FLT_SR / fcl - 1.17f, 2.0f, (float)(FLT_COMB_LEN - 4));
        c->fb = m->c * 0.96f * reso;
        svf_coefs(tanf(FLT_PI * 10000.0f / FLT_SR), 1.667f, &c->a1, &c->a2, &c->a3);   /* in-loop reconstruction LPF */
        break;
    }
    case FE_RES: {
        float p = flt_clampf(knob_pos, 0.0f, 1.0f) * 4.0f;
        int i = (int)p; if (i > 3) i = 3;
        float t = p - (float)i;
        static const float GAINS[3] = { 1.0f, 0.6f, 0.35f };
        float kb = 0.5f - 0.42f * reso;
        for (int f = 0; f < 3; f++) {
            float hz = FORMANTS[i][f] + (FORMANTS[i + 1][f] - FORMANTS[i][f]) * t;
            float k = kb / (1.0f + hz / 2500.0f);       /* Q rises with frequency */
            svf_coefs(tanf(FLT_PI * hz / FLT_SR), k, &c->fa1[f], &c->fa2[f], &c->fa3[f]);
            c->fk[f] = k;
            c->fgain[f] = GAINS[f];
        }
        break;
    }
    default:
        break;
    }
}

/* ── Engines (circuit units) ─────────────────────────────────────────────── */

/* Integrator nonlinearity f(e) and its secant f(e)/e. */
static inline float nl_f(int nl, float a, float beta, float e, float *sec) {
    switch (nl) {
    case NL_TANH: { float th = flt_tanh(a * e); *sec = flt_sec(a * e); return th / a; }
    case NL_ASYM: { float th = flt_tanh(a * e); *sec = flt_sec(a * e) * (1.0f + beta * th); return (th + beta * th * th) / a; }
    case NL_SLEW: { float d = 1.0f / (1.0f + fabsf(e) * a); *sec = d; return e * d; }
    default:      *sec = 1.0f; return e;
    }
}

/* Nonlinear OTA state-variable, secant-solved (Zavalishin §6.6, Simper).
 * z: s1, s2, t1-1, t2-1, ts-1, bp_prev. */
static inline void svf_nl(float *z, float x, float g, float k, const fmode_t *m, float *lp, float *bp, float *hp) {
    float t1 = 1.0f + z[2], t2 = 1.0f + z[3], ts = 1.0f + z[4];
    float kd = k + m->kd * z[5] * z[5];                        /* diode damping grows with level */
    float g1 = g * t1, g2 = g * t2;
    float h = ts * (x - (kd + g2) * z[0] - z[1]) / (1.0f + ts * g1 * (kd + g2));
    float sc1, sc2;
    float v1 = g * nl_f(m->nl, m->a, m->beta, h, &sc1);
    float b = z[0] + v1; z[0] = b + v1 + FLT_DENORM;
    float v2 = g * nl_f(m->nl, m->a, m->beta, b, &sc2);
    float l = z[1] + v2; z[1] = l + v2;
    if (m->rail > 0.0f) { z[0] = flt_clampf(z[0], -m->rail, m->rail); z[1] = flt_clampf(z[1], -m->rail, m->rail); }
    z[2] = sc1 - 1.0f; z[3] = sc2 - 1.0f; z[5] = b;
    float pre = x - kd * b - l, hs = pre;
    if (m->sumR > 0.0f) {                                     /* saturating summer (Wasp CMOS / Sherman) */
        float R = m->sumR, B = m->sumB, o = flt_tanh(B / R);
        hs = R * (flt_tanh((pre + B) / R) - o);
        z[4] = (fabsf(pre) > 1e-6f ? hs / pre : (1.0f - o * o)) - 1.0f;
    }
    *lp = l; *bp = b; *hp = hs;
}

/* One linear solve of the ladder with fixed secant gains t[] (stored gain - 1)
 * and feedback-OTA gain tf; states s are read, not written. */
static inline void lad_pass(const float *s, const float *t, float tf, float x, float g, float k, float cc,
                            const fmode_t *m, float *y) {
    float a[4], b[4];
    if (m->nl == NL_BJT) {
        for (int n = 0; n < 4; n++) {
            float den = 1.0f / (1.0f + g * (1.0f + t[n + 1]));
            a[n] = g * (1.0f + t[n]) * den;
            b[n] = s[n] * den;
        }
    } else {
        for (int n = 0; n < 4; n++) {
            float tn = 1.0f + t[n], den = 1.0f / (1.0f + g * tn);
            a[n] = g * tn * den;
            b[n] = s[n] * den;
        }
    }
    float A = a[0] * a[1] * a[2] * a[3];
    float B = ((b[0] * a[1] + b[1]) * a[2] + b[2]) * a[3] + b[3];
    float kf = k * (m->kd > 0.0f ? 1.0f + tf : 1.0f);
    float y4 = (A * x * (1.0f + kf * cc) + B) / (1.0f + kf * A);
    y[0] = x - kf * (y4 - cc * x);
    for (int n = 0; n < 4; n++) y[n + 1] = a[n] * y[n] + b[n];
}

/* Secant gains (gain - 1) of the stages and the feedback OTA at the solved signals. */
static inline void lad_gains(const float *y, float x, float cc, const fmode_t *m, float *t, float *tf) {
    if (m->nl == NL_BJT) {
        for (int n = 0; n < 5; n++) t[n] = flt_sec(y[n]) - 1.0f;
    } else {
        for (int n = 0; n < 4; n++) {
            float e = y[n] - y[n + 1];
            t[n] = (m->nl == NL_ASYM ? flt_sec(e) * (1.0f + m->beta * flt_tanh(e)) : flt_sec(e)) - 1.0f;
        }
    }
    if (m->kd > 0.0f) *tf = flt_sec((y[4] - cc * x) / m->kd) - 1.0f;
}

/* 4-stage ladder, every stage saturating, mystran fixed-pivot solve, TWO passes
 * per sample: the second re-solves with the gains of the first, so the pivot
 * no longer lags a sample. One pass let the self-oscillation pitch drift with
 * cutoff (Prophet -359 -> -72 cents from 110 Hz to 7 kHz vs a converged -369).
 * z: s[0..3], t[0..4]-1, tf-1. */
static inline float lad_core(float *z, float x, const fcoef_t *c, const fmode_t *m) {
    float g = c->g, k = c->k, cc = m->c;
    float *s = z;
    float t[5], tf = z[9], y[5];
    memcpy(t, z + 4, sizeof t);
    lad_pass(s, t, tf, x, g, k, cc, m, y);
    lad_gains(y, x, cc, m, t, &tf);
    lad_pass(s, t, tf, x, g, k, cc, m, y);
    for (int n = 0; n < 4; n++) s[n] = 2.0f * y[n + 1] - s[n];
    s[0] += FLT_DENORM;
    lad_gains(y, x, cc, m, z + 4, &z[9]);                     /* warm start for the next sample */
    switch (m->out) {
    case FO_LP2: return y[2];
    case FO_HP:  return y[0] - 4.0f * y[1] + 6.0f * y[2] - 4.0f * y[3] + y[4];
    case FO_BP:  return 4.0f * (y[2] - 2.0f * y[3] + y[4]);
    default:     return y[4];
    }
}

/* Roland IR3109: OTA stage 1 nonlinear, stages 2-4 linear (divider-attenuated),
 * resonance through a saturating OTA fed c*x - y4. Two fixed-pivot passes per
 * sample, like the ladder (one pass drifted the oscillation pitch -161 -> -15
 * cents over 6 octaves). z: s[0..3], t1-1, tr-1. */
static inline float ir_core(float *z, float x, const fcoef_t *c, const fmode_t *m) {
    float g = c->g, G = c->G, k = c->k, cc = m->c;
    float t1 = 1.0f + z[4], tr = 1.0f + z[5];
    float H = 1.0f - G;
    float b1 = z[1] * H, b2 = z[2] * H, b3 = z[3] * H;
    float a0, b0, u, y1, y2, y3, y4;
    for (int pass = 0; pass < 2; pass++) {
        float den = 1.0f / (1.0f + g * t1);
        a0 = g * t1 * den; b0 = z[0] * den;
        float Gm = a0 * G * G * G;
        float S = ((b0 * G + b1) * G + b2) * G + b3;
        float w = ((cc - Gm) * x - S) / (1.0f + Gm * k * tr);
        u = x + k * flt_tanh(m->kd * w) / m->kd;
        y1 = a0 * u + b0; y2 = G * y1 + b1; y3 = G * y2 + b2; y4 = G * y3 + b3;
        t1 = flt_sec(m->a * (u - y1));
        tr = flt_sec(m->kd * (cc * x - y4));
    }
    z[0] = 2.0f * y1 - z[0] + FLT_DENORM;
    z[1] = 2.0f * y2 - z[1];
    z[2] = 2.0f * y3 - z[2];
    z[3] = 2.0f * y4 - z[3];
    z[4] = t1 - 1.0f;                                         /* gains at the final solve: warm start */
    z[5] = tr - 1.0f;
    return y4;
}

/* Diode ladder (Zavalishin §5.10 / Fontana-Civolani), per-rung diode secants,
 * Newton on the input differential pair.
 * z: s[0..3], p[0..3]-1, i_in, fb HPF, input HPF x2. */
static inline float diode_core(float *z, float x, const fcoef_t *c, const fmode_t *m) {
    float g = c->g, h1, h2, h3, h4, q4, e;
    if (m->var == V_VCS3) { h1 = h2 = h3 = h4 = g; q4 = 1.0f / 3.0f; e = 1.836f; }
    else                  { h1 = g; h2 = h3 = h4 = 0.5f * g; q4 = 1.0f; e = 1.0f; }
    float *s = z, *p = z + 4;
    float p1 = 1.0f + p[0], p2 = 1.0f + p[1], p3 = 1.0f + p[2], p4 = 1.0f + p[3];
    float kf = c->k, xe = x;
    if (m->var != V_VCS3) {                                   /* 303 coupling caps */
        xe = flt_hp1(&z[10], flt_hp1(&z[11], x, c->Gi1), c->Gi2);
        kf = c->k * (1.0f - c->Ghp);
        xe += kf * z[9];                                      /* feedback HPF state folded into the input */
    }
    float D4 = 1.0f + h4 * (p3 + q4 * p4);
    float a4 = h4 * p3 / D4, b4 = s[3] / D4;
    float D3 = 1.0f + h3 * (p2 + p3 * (1.0f - a4));
    float a3 = h3 * p2 / D3, b3 = (s[2] + h3 * p3 * b4) / D3;
    float D2 = 1.0f + h2 * (p1 + p2 * (1.0f - a3));
    float a2 = h2 * p1 / D2, b2 = (s[1] + h2 * p2 * b3) / D2;
    float D1 = 1.0f + h1 * p1 * (1.0f - a2);
    float a1 = h1 / D1, b1 = (s[0] + h1 * p1 * b2) / D1;
    float A = a1 * a2 * a3 * a4, B = ((b1 * a2 + b2) * a3 + b3) * a4 + b4;
    float i = z[8];
    for (int it = 0; it < 1; it++) {                         /* warm start: one step suffices at 2x */
        float th = flt_tanh(e * (xe - kf * (A * i + B)));
        i -= (i - th) / (1.0f + (1.0f - th * th) * e * kf * A);
    }
    z[8] = i;
    float y1 = a1 * i + b1, y2 = a2 * y1 + b2, y3 = a3 * y2 + b3, y4 = a4 * y3 + b4;
    s[0] = 2.0f * y1 - s[0] + FLT_DENORM;
    s[1] = 2.0f * y2 - s[1];
    s[2] = 2.0f * y3 - s[2];
    s[3] = 2.0f * y4 - s[3];
    p[0] = flt_sec(y1 - y2) - 1.0f;
    p[1] = flt_sec(y2 - y3) - 1.0f;
    p[2] = flt_sec(y3 - y4) - 1.0f;
    p[3] = flt_sec(y4 * q4) - 1.0f;
    if (m->var != V_VCS3) {
        float v = (y4 - z[9]) * c->Ghp, lp = v + z[9];
        z[9] = lp + v;
    }
    float y = y4 * c->outg;
    if (m->var == V_DF) y = flt_tanh(y * 0.8f) * 1.25f;      /* Devil Fish "Muffler" soft clip */
    return y;
}

/* Sallen-Key low-pass as a nodal system with capacitor TPT states, reduced to one
 * unknown e = V1 - V2 and solved by Newton, two steps from the last sample.
 * Steiner: diode-string VCRs (T) and a clipping amp (A). MS-20 Rev 1: C1 = 3 C2,
 * linear resistors, back-to-back diode limiter in the forward amp (asymmetric).
 *   V2 = z1 + g2 T(e),  V1 = z0 + K A(V2) + g1 T(x - V1) - g1 T(e)
 * (Secants from the previous sample let the oscillation pitch climb with cutoff:
 * Steiner 280 cents and MS-20 31 cents from 110 Hz to 7 kHz.)
 * z: vc1, vc2, e. */
static inline float sk_core(float *z, float x, const fcoef_t *c, const fmode_t *m) {
    float g1 = c->g1, g2 = c->g2, K = c->k, kd = m->kd, ikd = c->ikd, e = z[2], V2, A, dA;
    for (int it = 0; it < 2; it++) {
        float Te = e, dTe = 1.0f, dTx = 1.0f;
        if (kd > 0.0f) Te = kd * flt_tanh_d(e * ikd, &dTe);
        V2 = z[1] + g2 * Te;
        A = V2 >= 0.0f ? m->sumR * flt_tanh_d(V2 * c->iR, &dA) : m->sumB * flt_tanh_d(V2 * c->iB, &dA);
        float Tx = x - V2 - e;
        if (kd > 0.0f) Tx = kd * flt_tanh_d(Tx * ikd, &dTx);
        float f = e + V2 - K * A - z[0] + g1 * (Te - Tx);
        /* The slope can vanish above ~17 kHz (Steiner, full reso, input string clipped): floor it. */
        float df = fmaxf(1.0f + g2 * dTe * (1.0f - K * dA) + g1 * dTe + g1 * dTx * (1.0f + g2 * dTe), 0.25f);
        e -= f / df;
    }
    V2 = z[1] + g2 * (kd > 0.0f ? kd * flt_tanh(e * ikd) : e);
    A = V2 >= 0.0f ? m->sumR * flt_tanh(V2 * c->iR) : m->sumB * flt_tanh(V2 * c->iB);
    z[0] = 2.0f * (e + V2 - K * A) - z[0] + FLT_DENORM;
    z[1] = 2.0f * V2 - z[1];
    z[2] = e;
    return A;
}

/* Korg-35 LP (MS-20 Rev 2, Pirkle AN-5 structure): two OTA one-poles, feedback
 * HPF of LPF1 through a 3-diode limiter, so only the resonance distorts. */
static inline float k35_lp(float *z, float in, const fcoef_t *c, const fmode_t *m) {
    float G = c->G, H = 1.0f - G, K = c->k, R = m->sumR, u, y1;
    /* Two passes: the gains of the stage-1 OTA (z[3]) and of the diode limiter
     * (z[4]) come from this sample, not the last one, or the oscillation pitch
     * climbs with cutoff (-90 -> -52 cents, 110 Hz to 7 kHz). */
    float t1 = 1.0f + z[3], tf = 1.0f + z[4];
    for (int pass = 0; pass < 2; pass++) {
        float g1 = c->g * t1, G1 = g1 / (1.0f + g1), S1 = z[0] * (1.0f - G1), Kf = K * tf * H;
        u = (in + Kf * (S1 - z[2])) / (1.0f - Kf * G1);       /* >= 1 - K/4 > 0 */
        y1 = G1 * u + S1;
        t1 = flt_sec(u - y1);
        tf = flt_sec(H * (y1 - z[2]) / R);
    }
    z[0] = 2.0f * y1 - z[0] + FLT_DENORM;
    z[3] = t1 - 1.0f; z[4] = tf - 1.0f;
    float v2 = (y1 - z[1]) * G; float y2 = v2 + z[1];  z[1] = y2 + v2;
    float v3 = (y1 - z[2]) * G; float y3 = v3 + z[2];  z[2] = y3 + v3;
    return y2;
}

/* Korg-35 HP (Pirkle AN-7): input high-pass HPF1 OUTSIDE the loop, then the
 * resonance loop u = hp1 + K * D(HPF3(LPF2(u))) with the diode-limited
 * feedback D. Linear core: s (1+s) / (s^2 + (2-K) s + 1), so the peak and the
 * self-oscillation (K > 2) sit at fc (doc Rev 2); a one-pole HP at K = 0.
 * (Feeding the loop into HPF1, as before, made it third order and rang at
 * sqrt3 fc.) z: HPF1, LPF2, HPF3. */
static inline float k35_hp(float *z, float in, const fcoef_t *c, const fmode_t *m) {
    float G = c->G, H = 1.0f - G, K = c->k, R = m->sumR;
    float v0 = (in - z[0]) * G, l0 = v0 + z[0];  z[0] = l0 + v0 + FLT_DENORM;
    float hp1 = in - l0;
    float u_lin = (hp1 + K * H * (H * z[1] - z[2])) / (1.0f - K * H * G);   /* >= 1 - K/4 > 0 */
    float fb = H * (G * u_lin + H * z[1] - z[2]);                         /* HPF3(LPF2(u)) */
    float u = hp1 + K * R * flt_tanh(fb / R);
    float v2 = (u - z[1]) * G;  float y2 = v2 + z[1];  z[1] = y2 + v2;
    float v3 = (y2 - z[2]) * G; float y3 = v3 + z[2];  z[2] = y3 + v3;
    return u;
}

/* BBD comb: bucket-brigade delay with the reconstruction LPF inside the loop
 * and Raffel & Smith's polynomial for the chip's H2/H3 distortion.
 * z: loop LPF (2), output DC blocker. */
static inline float bbd_raffel(float v) {
    v = flt_clampf(v, -1.0f, 1.0f);
    return v - 0.125f * v * v - 0.0556f * v * v * v;
}

static inline float bbd_core(fstate_t *s, float x, const fcoef_t *c) {
    float rp = (float)s->ci - c->delay;
    while (rp < 0) rp += FLT_COMB_LEN;
    int i1 = (int)rp;
    if (i1 >= FLT_COMB_LEN) i1 -= FLT_COMB_LEN;               /* ci - delay = -tiny rounds rp up to exactly LEN */
    float t = rp - (float)(int)rp;
    int i0 = (i1 + FLT_COMB_LEN - 1) % FLT_COMB_LEN, i2 = (i1 + 1) % FLT_COMB_LEN, i3 = (i1 + 2) % FLT_COMB_LEN;
    float xm1 = s->comb[i0], x0 = s->comb[i1], x1 = s->comb[i2], x2 = s->comb[i3];
    float cc = (x1 - xm1) * 0.5f, v = x0 - x1, w = cc + v, a = w + v + (x2 - x0) * 0.5f, b = w + a;
    float d = ((a * t - b) * t + cc) * t + x0;                /* Hermite, flat across fractions */
    if ((float)s->fill < c->delay + 3.0f) d = 0.0f;           /* not yet written since the reset */
    float bp, lp;
    svf_lin(&s->z[0], &s->z[1], d, c->a1, c->a2, c->a3, &bp, &lp);
    float y = x + c->fb * lp;
    s->comb[s->ci] = bbd_raffel(y) + FLT_DENORM;
    if (s->fill < FLT_COMB_LEN) s->fill++;
    if (++s->ci >= FLT_COMB_LEN) s->ci = 0;
    return flt_hp1(&s->z[2], y, c->Gdc) * (1.0f - 0.45f * fabsf(c->fb));
}

/* One sample through the engine, in circuit units. */
static inline float flt_core(const fmode_t *m, fstate_t *s, const fcoef_t *c, float x) {
    float *z = s->z, y, lp, bp, hp;
    if (m->pre > 0.0f) x = m->pre * flt_tanh(x / m->pre);   /* input stage */
    switch (m->eng) {
    case FE_OFF:
        return x + (flt_tanh(x) - x) * c->dw;
    case FE_OP: {                                             /* OTA one-pole: y = s + g f(x - y) */
        float t = 1.0f + z[1];
        float yo = (z[0] + c->g * t * x) / (1.0f + c->g * t);
        float sc, f = nl_f(m->nl, m->a, 0.0f, x - yo, &sc);
        float yn = z[0] + c->g * f;
        z[0] = 2.0f * yn - z[0] + FLT_DENORM;
        z[1] = sc - 1.0f;
        y = (m->out == FO_HP) ? x - yn : yn;
        break;
    }
    case FE_SVF:
        if (m->fl & FL_INHP) x = flt_hp1(&z[22], x, c->Gi1);
        svf_nl(z, x, c->g, c->k, m, &lp, &bp, &hp);
        switch (m->out) {
        case FO_HP:    y = hp; break;
        case FO_BP:    y = c->k * bp; break;                  /* unity peak */
        case FO_NOTCH: y = lp + hp; break;
        case FO_PEAK:  y = lp - hp; break;
        default:       y = lp; break;
        }
        break;
    case FE_SVF24:
        svf_nl(z, x, c->g, c->k, m, &lp, &bp, &hp);
        svf_nl(z + 6, lp, c->g, c->k2, m, &y, &bp, &hp);
        break;
    case FE_LAD:   y = lad_core(z, x, c, m); break;
    case FE_IR:    y = ir_core(z, x, c, m); break;
    case FE_DIODE: y = diode_core(z, x, c, m); break;
    case FE_SK:    y = sk_core(z, x, c, m); break;
    case FE_K35:   y = k35_lp(z, x, c, m); break;
    case FE_K35HP: y = k35_hp(z, x, c, m); break;
    case FE_SHER: {                                           /* tube-voiced preamp, two SVFs in series */
        float pre = flt_tanh(x + 0.3f) - 0.29131261f;
        pre = flt_hp1(&z[12], pre, c->Gdc);
        svf_nl(z, pre, c->g, c->k, m, &lp, &bp, &hp);
        svf_nl(z + 6, lp, c->g, c->k, m, &y, &bp, &hp);
        break;
    }
    case FE_LPG: {
        float xc = flt_clampf(x, -1.5f, 1.5f);                /* input op-amp rails */
        xc = xc - xc * xc * xc * (1.0f / 6.75f);
        svf_lin(&z[0], &z[1], xc, c->a1, c->a2, c->a3, &bp, &y);
        y *= c->lgain;
        break;
    }
    case FE_BBD:
        y = bbd_core(s, flt_tanh(x), c);
        break;
    case FE_RES: {
        float xb = flt_tanh(x);                               /* OTA input on each band */
        y = 0.0f;
        for (int f = 0; f < 3; f++) {
            svf_lin(&z[2 * f], &z[2 * f + 1], xb, c->fa1[f], c->fa2[f], c->fa3[f], &bp, &lp);
            y += c->fk[f] * bp * c->fgain[f];
        }
        y *= 1.6f;
        break;
    }
    default:
        y = x;
    }
    if (m->fl & FL_DC) y = flt_hp1(&z[23], y, c->Gdc);
    return y;
}

/* Polyphase IIR half-band, 4 + 4 first-order allpasses (Niemitalo 8-coefficient
 * set, measured: flat to 20 kHz, ~70 dB image/alias rejection to 15 kHz). */
static const float HB_A[4] = { 0.07711507983241622f, 0.4820706250610472f, 0.7968204713315797f, 0.9412514277740471f };
static const float HB_B[4] = { 0.2659685265210946f, 0.6651041532634957f, 0.8841015085506159f, 0.9820054141886075f };

static inline float flt_ap4(float *st, float x, const float *c) {
    for (int i = 0; i < 4; i++) {
        float y = c[i] * (x - st[2 * i + 1]) + st[2 * i];
        st[2 * i] = x; st[2 * i + 1] = y;
        x = y;
    }
    return x;
}

/* One sample through mode m (drive in, makeup out, 2x when the mode asks). */
static inline float flt_tick(const fmode_t *m, fstate_t *s, const fcoef_t *c, float x) {
    x *= c->D;
    float y;
    if (m->os) {
        x += FLT_DENORM;                                      /* keeps the allpass states out of denormals on silence */
        float e0 = flt_ap4(s->os + 0, x, HB_A);               /* upsample: even = path A, odd = path B */
        float e1 = flt_ap4(s->os + 8, x, HB_B);
        float y0 = flt_core(m, s, c, e0);
        float y1 = flt_core(m, s, c, e1);
        y = 0.5f * (flt_ap4(s->os + 16, y1, HB_A) + flt_ap4(s->os + 24, y0, HB_B));
    } else {
        y = flt_core(m, s, c, x);
    }
    return y * c->M;
}

/* |x| >= 1e4, NaN or Inf, tested on the bit pattern: the module builds with
 * -ffast-math, which lets the compiler delete float NaN checks (x86 gcc 13 does). */
static inline int flt_bad(float x) {
    uint32_t u; memcpy(&u, &x, 4);
    return (u & 0x7fffffffu) >= 0x461c4000u;                 /* 0x461c4000 = 1e4f */
}

/* Blow-up guard, once per block: a NaN or runaway state resets the filter. */
static inline void flt_guard(fstate_t *s) {
    for (int i = 0; i < FLT_NZ; i++)
        if (flt_bad(s->z[i])) { flt_reset(s, 1); return; }
    for (int i = 0; i < 32; i++)
        if (flt_bad(s->os[i])) { flt_reset(s, 1); return; }
}

#endif
