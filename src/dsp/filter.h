/* SampleSynth multimode filter: 31 analog-modelled modes, per voice.
 * Author: Filliformes · License: MIT
 *
 * Every model comes from another Filliformes instrument (all MIT, all
 * clean-room from public VA math):
 *   Fizzik      Cytomic SVF voicings (Clean, SEM, Steiner) and the ZDF ladder
 *               family (Moog 4P/2P, Prophet, Oberheim, TB-303, Vintage, HP/BP taps)
 *   Aphex       Korg-35 LP + HP (MS-20 Rev 1) and the OTA LP (MS-20 Rev 2), Pirkle AN-5/AN-7
 *   Res         Huovilainen "New Moog" nonlinear ladder (each stage saturates)
 *   JX          IR3109 OTA ladder (Jupiter/Juno/JX): diff-pair feedback, no passband comp
 *   Krautdrums  EMS VCS3 transistor-diode ladder (explicit stages, clipped loop)
 *   Forge       LXR-style screaming acid SVF, feedback combs
 *   Sher        Sherman saturating SVF with Van der Pol self-oscillation
 *   Fouille     vactrol low-pass gate (brightness follows the voice envelope)
 *
 * Coefficients are computed once per voice per block (flt_coefs); flt_tick
 * runs per sample. Header-only so the per-sample path inlines. */
#ifndef SAMPLESYNTH_FILTER_H
#define SAMPLESYNTH_FILTER_H

#include <math.h>
#include <string.h>
#include <stdint.h>

#define FLT_SR        44100.0f
#define FLT_PI        3.14159265358979f
#define FLT_COMB_LEN  1024            /* comb tuned down to ~43 Hz */
#define FLT_DENORM    1e-20f

enum { FE_OFF, FE_OP, FE_SVF, FE_SVF24, FE_K35LP, FE_K35HP, FE_OTALP, FE_LADDER,
       FE_IR3109, FE_VCS3, FE_HUOV, FE_ACID, FE_SHER, FE_LPG, FE_COMB, FE_FORMANT };
enum { FO_LP, FO_HP, FO_BP, FO_NOTCH, FO_PEAK };

typedef struct {
    const char *name;
    uint8_t eng, out, poles;
    float a, b;          /* SVF: kmin, krange · ladder: kmax · comb: sign */
    float drive;         /* input saturation (1 = clean) */
    float trim;          /* level match against Off (tests/harness.c measures it) */
} fmode_t;

/* Display order: Off, low-passes from clean to dirty, then HP, BP, notch, specials. */
static const fmode_t FMODES[] = {
    { "Off",       FE_OFF,     0,        0, 0,      0,     1.00f, 1.00f },
    { "LP6",       FE_OP,      FO_LP,    1, 0,      0,     1.00f, 1.00f },
    { "LP12",      FE_SVF,     FO_LP,    2, 0.060f, 1.94f, 1.00f, 1.00f },
    { "LP24",      FE_SVF24,   FO_LP,    4, 0.050f, 1.25f, 1.00f, 1.00f },
    { "SEM",       FE_SVF,     FO_LP,    2, 0.200f, 1.65f, 1.00f, 1.00f },
    { "Steiner",   FE_SVF,     FO_LP,    2, 0.100f, 1.85f, 1.20f, 1.00f },
    { "MS-20",     FE_K35LP,   FO_LP,    2, 0,      0,     1.00f, 1.00f },
    { "MS-20 OTA", FE_OTALP,   FO_LP,    2, 0,      0,     1.00f, 1.00f },
    { "Moog",      FE_LADDER,  FO_LP,    4, 4.00f,  0,     1.30f, 1.00f },
    { "Moog 2P",   FE_LADDER,  FO_LP,    2, 3.60f,  0,     1.20f, 1.00f },
    { "Moog NL",   FE_HUOV,    FO_LP,    4, 0,      0,     1.00f, 1.00f },
    { "Prophet",   FE_LADDER,  FO_LP,    4, 3.80f,  0,     1.05f, 1.00f },
    { "Oberheim",  FE_LADDER,  FO_LP,    4, 4.00f,  0,     1.15f, 1.00f },
    { "Jupiter",   FE_IR3109,  FO_LP,    4, 4.20f,  0,     1.00f, 1.00f },
    { "TB-303",    FE_LADDER,  FO_LP,    4, 4.30f,  0,     1.70f, 1.00f },
    { "VCS3",      FE_VCS3,    FO_LP,    4, 3.90f,  0,     1.00f, 1.00f },
    { "Vintage",   FE_LADDER,  FO_LP,    4, 4.00f,  0,     2.40f, 1.00f },
    { "Acid",      FE_ACID,    FO_LP,    2, 0,      0,     1.50f, 1.00f },
    { "Sherman",   FE_SHER,    FO_LP,    2, 0,      0,     2.50f, 1.00f },
    { "LPG",       FE_LPG,     FO_LP,    2, 0,      0,     1.00f, 1.00f },
    { "HP6",       FE_OP,      FO_HP,    1, 0,      0,     1.00f, 1.00f },
    { "HP12",      FE_SVF,     FO_HP,    2, 0.060f, 1.94f, 1.00f, 1.00f },
    { "HP24",      FE_LADDER,  FO_HP,    4, 4.00f,  0,     1.00f, 1.00f },
    { "MS-20 HP",  FE_K35HP,   FO_HP,    2, 0,      0,     1.00f, 1.00f },
    { "BP12",      FE_SVF,     FO_BP,    2, 0.060f, 1.94f, 1.00f, 1.00f },
    { "BP24",      FE_LADDER,  FO_BP,    4, 4.00f,  0,     1.00f, 0.50f },
    { "Notch",     FE_SVF,     FO_NOTCH, 2, 0.060f, 1.94f, 1.00f, 1.00f },
    { "Peak",      FE_SVF,     FO_PEAK,  2, 0.060f, 1.94f, 1.00f, 1.00f },
    { "Comb+",     FE_COMB,    0,        0, +1.0f,  0,     1.00f, 1.00f },
    { "Comb-",     FE_COMB,    0,        0, -1.0f,  0,     1.00f, 1.00f },
    { "Formant",   FE_FORMANT, FO_BP,    0, 0,      0,     1.00f, 1.00f },
};
#define N_FMODES ((int)(sizeof FMODES / sizeof FMODES[0]))

/* ── State and coefficients ──────────────────────────────────────────────── */

typedef struct {
    float z[10];
    float comb[FLT_COMB_LEN];
    int   ci;
} fstate_t;

typedef struct {
    float g, G, H, k, a1, a2, a3;    /* SVF / ladder / K35 */
    float k2, b1, b2, b3;            /* LP24 second stage */
    float alpha, qadj;               /* Huovilainen */
    float osc;                       /* Sherman Van der Pol depth */
    float delay, fb;                 /* comb */
    float fa1[3], fa2[3], fa3[3], fk, fgain[3];   /* formant */
    float reso;
} fcoef_t;

static inline float flt_tanh(float x) {          /* bounded Padé tanh */
    if (x < -3.0f) return -1.0f;
    if (x >  3.0f) return  1.0f;
    float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

static inline float flt_clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

static inline void flt_reset(fstate_t *s, int with_comb) {
    memset(s->z, 0, sizeof s->z);
    s->ci = 0;
    if (with_comb) memset(s->comb, 0, sizeof s->comb);
}

static inline void svf_coefs(float g, float k, float *a1, float *a2, float *a3) {
    *a1 = 1.0f / (1.0f + g * (g + k));
    *a2 = g * *a1;
    *a3 = g * *a2;
}

/* Vowel formants (Hz), morphed A-E-I-O-U along the cutoff knob. */
static const float FORMANTS[5][3] = {
    { 730, 1090, 2440 }, { 530, 1840, 2480 }, { 270, 2290, 3010 },
    { 570,  840, 2410 }, { 300,  870, 2240 },
};

/* fc in Hz, reso 0..1, knob_pos 0..1 (formant vowel position). */
static inline void flt_coefs(const fmode_t *m, float fc, float reso, float knob_pos, fcoef_t *c) {
    reso = flt_clampf(reso, 0.0f, 1.0f);
    c->reso = reso;
    float fmax = 0.45f * FLT_SR;
    if (m->eng == FE_HUOV) fmax = 12000.0f;          /* 2x oversampled polynomial fit */
    if (m->eng == FE_ACID) fmax = 13000.0f;          /* Chamberlin at 2x */
    fc = flt_clampf(fc, 16.0f, fmax);
    float g = tanf(FLT_PI * fc / FLT_SR);
    c->g = g;
    c->G = g / (1.0f + g);
    c->H = 1.0f - c->G;

    switch (m->eng) {
    case FE_OP:
        break;
    case FE_SVF:
    case FE_LPG:
        c->k = (m->eng == FE_LPG) ? 2.0f - 1.2f * reso : m->a + m->b * (1.0f - reso);
        svf_coefs(g, c->k, &c->a1, &c->a2, &c->a3);
        break;
    case FE_SVF24:                                  /* Butterworth-ish pair, reso on stage 2 */
        c->k = 1.848f;
        svf_coefs(g, c->k, &c->a1, &c->a2, &c->a3);
        c->k2 = m->a + m->b * (1.0f - reso) * 0.612f;   /* 0.765 at reso 0 */
        svf_coefs(g, c->k2, &c->b1, &c->b2, &c->b3);
        break;
    case FE_K35LP:
    case FE_K35HP:
        c->k = reso * reso * 1.99f;                 /* K35: late-onset peak */
        break;
    case FE_OTALP:
        c->k = sqrtf(reso) * 1.99f;                 /* OTA: resonance grows early */
        break;
    case FE_LADDER:
    case FE_IR3109:
        c->k = m->a * reso;
        break;
    case FE_VCS3:
        c->G = 1.0f - expf(-2.0f * FLT_PI * fc / FLT_SR);
        c->k = m->a * reso;
        break;
    case FE_HUOV: {
        float wc = 2.0f * FLT_PI * fc / (2.0f * FLT_SR), wc2 = wc * wc;
        c->alpha = 0.9892f * wc - 0.4324f * wc2 + 0.1381f * wc * wc2 - 0.0202f * wc2 * wc2;
        c->qadj = 1.006f + 0.0536f * wc - 0.095f * wc2 - 0.05f * wc2 * wc2;
        c->k = 4.0f * reso * 1.05f;
        break;
    }
    case FE_ACID: {
        c->g = 2.0f * sinf(FLT_PI * fc / (2.0f * FLT_SR));     /* Chamberlin, 2x */
        float fb = 1.4f - 1.35f * reso;
        c->k = fb * 0.22f + 0.03f;                     /* Q up to ~30: screams, stays bounded */
        break;
    }
    case FE_SHER:
        c->k = 1.0f / (0.6f * powf(50.0f, reso));
        c->osc = reso > 0.8f ? (reso - 0.8f) / 0.2f * 0.1f : 0.0f;
        break;
    case FE_COMB: {
        float d = FLT_SR / fc;
        c->delay = flt_clampf(d, 2.0f, (float)(FLT_COMB_LEN - 3));
        c->fb = m->a * 0.96f * reso;
        break;
    }
    case FE_FORMANT: {
        float p = flt_clampf(knob_pos, 0.0f, 1.0f) * 4.0f;
        int i = (int)p; if (i > 3) i = 3;
        float t = p - (float)i;
        c->fk = 0.5f - 0.42f * reso;               /* Q 2 .. 12 */
        static const float GAINS[3] = { 1.0f, 0.6f, 0.35f };
        for (int f = 0; f < 3; f++) {
            float hz = FORMANTS[i][f] + (FORMANTS[i + 1][f] - FORMANTS[i][f]) * t;
            float gf = tanf(FLT_PI * hz / FLT_SR);
            svf_coefs(gf, c->fk, &c->fa1[f], &c->fa2[f], &c->fa3[f]);
            c->fgain[f] = GAINS[f];
        }
        break;
    }
    default:
        break;
    }
}

/* ── Engines ─────────────────────────────────────────────────────────────── */

/* Cytomic trapezoidal SVF tick; returns v1 (band) and v2 (low). */
static inline void svf_run(float *ic1, float *ic2, float x, float a1, float a2, float a3,
                           float *v1o, float *v2o) {
    float v3 = x - *ic2;
    float v1 = a1 * *ic1 + a2 * v3;
    float v2 = *ic2 + a2 * *ic1 + a3 * v3;
    *ic1 = 2.0f * v1 - *ic1 + FLT_DENORM;
    *ic2 = 2.0f * v2 - *ic2;
    *v1o = v1; *v2o = v2;
}

/* Korg-35 LP (Pirkle AN-5): feedback HPF reads LPF1; tanh on the feedback only. */
static inline float k35_lp(float *z, float in, const fcoef_t *c, int ota) {
    float G = c->G, H = c->H, K = c->k;
    float S1 = z[0] * H;
    float u_lin = (in + K * H * (S1 - z[2])) / (1.0f - K * H * G);
    float y1p = G * u_lin + S1;
    float hp1 = H * (y1p - z[2]);
    float fb;
    if (ota) fb = K * flt_tanh(hp1);                            /* symmetric OTA */
    else { float xs = hp1 * 0.7f, x2 = xs * xs;                 /* K35 stretched Padé */
           fb = K * xs * (27.0f + x2) / (27.0f + 9.0f * x2) * (1.0f / 0.7f); }
    float u = in + fb;
    float v1 = (u - z[0]) * G;  float y1 = v1 + z[0];  z[0] = y1 + v1 + FLT_DENORM;
    float v2 = (y1 - z[1]) * G; float y2 = v2 + z[1];  z[1] = y2 + v2;
    float v3 = (y1 - z[2]) * G; float y3 = v3 + z[2];  z[2] = y3 + v3;
    return y2;
}

/* Korg-35 HP (Pirkle AN-7 simplified). */
static inline float k35_hp(float *z, float in, const fcoef_t *c) {
    float G = c->G, H = c->H, K = c->k;
    float u_lin = (in + K * H * (H * z[1] - z[2] - H * G * z[0])) / (1.0f - K * H * H * G);
    float yp = H * (u_lin - z[0]);
    float ap = G * yp + z[1] * H;
    float bp = H * (ap - z[2]);
    float xs = bp * 0.7f, x2 = xs * xs;
    float u = in + K * xs * (27.0f + x2) / (27.0f + 9.0f * x2) * (1.0f / 0.7f);
    float y = H * (u - z[0]);
    float v1 = (u - z[0]) * G;  float y1 = v1 + z[0];  z[0] = y1 + v1 + FLT_DENORM;
    float v2 = (y - z[1]) * G;  float y2 = v2 + z[1];  z[1] = y2 + v2;
    float v3 = (y2 - z[2]) * G; float y3 = v3 + z[2];  z[2] = y3 + v3;
    return y;
}

/* ZDF transistor ladder (Zavalishin): linear solve, tanh-saturated feedback. */
static inline float ladder(float *z, float x, const fcoef_t *c, const fmode_t *m) {
    float G = c->G, k = c->k;
    float G2 = G * G, G3 = G2 * G, G4 = G3 * G, H = 1.0f - G;
    float Sigma = G3 * z[0] * H + G2 * z[1] * H + G * z[2] * H + z[3] * H;
    float y4lin = (G4 * x + Sigma) / (1.0f + k * G4);
    float u = x - k * flt_tanh(y4lin);
    float v, y1, y2, y3, y4;
    v = (u  - z[0]) * G; y1 = v + z[0]; z[0] = y1 + v + FLT_DENORM;
    v = (y1 - z[1]) * G; y2 = v + z[1]; z[1] = y2 + v;
    v = (y2 - z[2]) * G; y3 = v + z[2]; z[2] = y3 + v;
    v = (y3 - z[3]) * G; y4 = v + z[3]; z[3] = y4 + v;
    int p = m->poles;
    if (m->out == FO_HP) return (p <= 2) ? u - 2.0f * y1 + y2 : u - 4.0f * y1 + 6.0f * y2 - 4.0f * y3 + y4;
    if (m->out == FO_BP) return (p <= 2) ? 2.0f * (y1 - y2) : 4.0f * (y2 - 2.0f * y3 + y4);
    return ((p == 1) ? y1 : (p == 2) ? y2 : y4) * (1.0f + 0.5f * k);   /* passband restore */
}

/* IR3109: same ladder, the diff pair's tanh scaled by 0.8, bass thins with reso. */
static inline float ir3109(float *z, float x, const fcoef_t *c) {
    float a = c->G, b = 1.0f - a, a2 = a * a, a4 = a2 * a2;
    float S = b * (a2 * a * z[0] + a2 * z[1] + a * z[2] + z[3]);
    float y4 = (a4 * x + S) / (1.0f + c->k * a4);
    float u = x - c->k * 0.8f * flt_tanh(y4 * 1.25f);
    for (int i = 0; i < 4; i++) {
        float d = (u - z[i]) * a;
        float y = d + z[i];
        z[i] = y + d + FLT_DENORM;
        u = y;
    }
    return u;
}

/* EMS VCS3 diode ladder: explicit one-poles, clipped loop and input. */
static inline float vcs3(float *z, float x, const fcoef_t *c) {
    float fb = flt_tanh(z[3] * 0.7f) * 1.4f;
    float u = flt_tanh((x - c->k * fb) * 0.5f) * 2.0f;
    float g = c->G;
    z[0] += g * (u    - z[0]) + FLT_DENORM;
    z[1] += g * (z[0] - z[1]);
    z[2] += g * (z[1] - z[2]);
    z[3] += g * (z[2] - z[3]);
    return z[3];
}

/* Huovilainen "New Moog": every stage saturates; 2x oversampled.
 * z[0..3] = stage inputs, z[4..7] = stage outputs, z[8] = previous input. */
static inline float huov(float *z, float x, const fcoef_t *c) {
    float total = 0.0f;
    for (int os = 0; os < 2; os++) {
        float in = os ? x : 0.5f * (z[8] + x);
        float u = flt_tanh(in - (z[7] - 0.5f * in) * c->k * c->qadj);
        for (int i = 0; i < 4; i++) {
            float ft = u * 0.76923077f + 0.23076923f * z[i] - z[4 + i];
            ft = ft * c->alpha + z[4 + i];
            z[4 + i] = ft + FLT_DENORM;
            z[i] = u;
            u = ft;
        }
        total += u * 0.5f;
    }
    z[8] = x;
    return total;
}

/* Forge acid: Chamberlin SVF pushed past normal Q, tanh-limited, 2x. */
static inline float acid(float *z, float x, const fcoef_t *c) {
    float lp = 0.0f;
    for (int os = 0; os < 2; os++) {
        lp = z[0] + c->g * z[1];
        float hp = x - lp - c->k * flt_tanh(z[1] * 3.0f);
        float bp = c->g * hp + z[1];
        z[0] = lp + FLT_DENORM;
        z[1] = bp + FLT_DENORM;
    }
    return flt_tanh(lp * 0.5f) * 2.0f;              /* tame the self-oscillation peak */
}

/* Sherman: SVF with a saturating band integrator and Van der Pol damping. */
static inline float sherman(float *z, float x, const fcoef_t *c) {
    float e = z[0];
    float k = flt_clampf(c->k - c->osc * (1.0f - e * e * 8.163f), -0.25f, 4.0f);
    float a1, a2, a3;
    svf_coefs(c->g, k, &a1, &a2, &a3);
    float v3 = x - z[1];
    float v1 = a1 * z[0] + a2 * v3;
    float v2 = z[1] + a2 * z[0] + a3 * v3;
    z[0] = flt_tanh((2.0f * v1 - z[0]) * 0.25f) * 4.0f;
    z[1] = flt_clampf(2.0f * v2 - z[1], -64.0f, 64.0f) + FLT_DENORM;
    return v2;
}

static inline float comb(fstate_t *s, float x, const fcoef_t *c) {
    float rp = (float)s->ci - c->delay;
    if (rp < 0) rp += FLT_COMB_LEN;
    int i0 = (int)rp;
    float t = rp - (float)i0;
    int i1 = i0 + 1 >= FLT_COMB_LEN ? 0 : i0 + 1;
    float d = s->comb[i0] + (s->comb[i1] - s->comb[i0]) * t;
    float y = x + c->fb * d;
    y = flt_tanh(y * 0.7f) * 1.4286f;               /* keeps fb near 1 stable */
    s->comb[s->ci] = y + FLT_DENORM;
    if (++s->ci >= FLT_COMB_LEN) s->ci = 0;
    return y * (1.0f - 0.45f * fabsf(c->fb));
}

/* One sample through mode m. */
static inline float flt_tick(const fmode_t *m, fstate_t *s, const fcoef_t *c, float x) {
    float *z = s->z, y, v1, v2;
    if (m->drive > 1.01f) x = flt_tanh(x * m->drive) * (1.0f / m->drive);
    switch (m->eng) {
    case FE_OFF:
        return x;
    case FE_OP: {
        float v = (x - z[0]) * c->G;
        float lp = v + z[0];
        z[0] = lp + v + FLT_DENORM;
        y = (m->out == FO_HP) ? x - lp : lp;
        break;
    }
    case FE_SVF:
    case FE_LPG: {
        svf_run(&z[0], &z[1], x, c->a1, c->a2, c->a3, &v1, &v2);
        float rtrim = (c->k < 1.0f) ? 1.0f / (1.0f + 0.15f * (1.0f / c->k - 1.0f)) : 1.0f;
        switch (m->out) {
        case FO_HP:    y = (x - c->k * v1 - v2) * rtrim; break;
        case FO_BP:    y = c->k * v1; break;                      /* unity peak */
        case FO_NOTCH: y = x - c->k * v1; break;
        case FO_PEAK:  y = (2.0f * v2 - x + c->k * v1) * rtrim; break;
        default:       y = v2 * rtrim; break;
        }
        break;
    }
    case FE_SVF24: {
        svf_run(&z[0], &z[1], x, c->a1, c->a2, c->a3, &v1, &v2);
        float s1 = v2;
        svf_run(&z[2], &z[3], s1, c->b1, c->b2, c->b3, &v1, &v2);
        float rtrim = (c->k2 < 1.0f) ? 1.0f / (1.0f + 0.15f * (1.0f / c->k2 - 1.0f)) : 1.0f;
        y = v2 * rtrim;
        break;
    }
    case FE_K35LP:   y = k35_lp(z, x, c, 0); break;
    case FE_OTALP:   y = k35_lp(z, x, c, 1); break;
    case FE_K35HP:   y = k35_hp(z, x, c); break;
    case FE_LADDER:  y = ladder(z, x, c, m); break;
    case FE_IR3109:  y = ir3109(z, x, c); break;
    case FE_VCS3:    y = vcs3(z, x, c); break;
    case FE_HUOV:    y = huov(z, x, c); break;
    case FE_ACID:    y = acid(z, x, c); break;
    case FE_SHER:    y = sherman(z, x, c); break;
    case FE_COMB:    y = comb(s, x, c); break;
    case FE_FORMANT: {
        y = 0.0f;
        for (int f = 0; f < 3; f++) {
            svf_run(&z[2 * f], &z[2 * f + 1], x, c->fa1[f], c->fa2[f], c->fa3[f], &v1, &v2);
            y += c->fk * v1 * c->fgain[f];
        }
        y *= 1.6f;
        break;
    }
    default:
        y = x;
    }
    return y * m->trim;
}

/* Blow-up guard, once per block: a NaN or runaway state resets the filter. */
static inline void flt_guard(fstate_t *s) {
    for (int i = 0; i < 10; i++)
        if (!(fabsf(s->z[i]) < 1e4f)) { flt_reset(s, 1); return; }
}

#endif
