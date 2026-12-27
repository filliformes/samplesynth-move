/* SampleSynth arpeggiator. Author: Filliformes · License: MIT. See arp.h. */
#include "arp.h"
#include <string.h>
#include <math.h>

/* Step length in beats for the 18 Rate options (1/1 .. 1/32, straight / T / D). */
static const double RATE_BEATS[18] = {
    4.0, 8.0 / 3.0, 6.0,   2.0, 4.0 / 3.0, 3.0,   1.0, 2.0 / 3.0, 1.5,
    0.5, 1.0 / 3.0, 0.75,  0.25, 1.0 / 6.0, 0.375, 0.125, 1.0 / 12.0, 0.1875,
};

static const uint8_t ACCENT[4] = { 127, 80, 105, 80 };

void arp_init(arp_t *a) {
    memset(a, 0, sizeof *a);
    a->last_b = -1.0;
    a->prev_note = -1;
    a->swap_note = -1;
    a->rng = 0x9E3779B9u;
}

/* ── Keys ────────────────────────────────────────────────────────────────── */

static int find(const uint8_t *arr, int n, int note) {
    for (int i = 0; i < n; i++) if (arr[i] == note) return i;
    return -1;
}

static void del(uint8_t *arr, uint8_t *vel, int *n, int i) {
    memmove(arr + i, arr + i + 1, (size_t)(*n - i - 1));
    memmove(vel + i, vel + i + 1, (size_t)(*n - i - 1));
    (*n)--;
}

static void add(uint8_t *arr, uint8_t *vel, int *n, int note, int v) {
    int i = find(arr, *n, note);
    if (i >= 0) { vel[i] = (uint8_t)v; return; }
    if (*n >= ARP_MAX_NOTES) del(arr, vel, n, 0);         /* oldest makes room */
    arr[*n] = (uint8_t)note;
    vel[*n] = (uint8_t)v;
    (*n)++;
}

void arp_key(arp_t *a, int note, int vel, int latch) {
    if (note < 0 || note > 127) return;
    if (vel > 0) {
        if (latch && a->nkey == 0) a->nnote = 0;          /* a new chord replaces the latched one */
        add(a->key, a->kvel, &a->nkey, note, vel);
        add(a->note, a->nvel, &a->nnote, note, vel);
    } else {
        int i = find(a->key, a->nkey, note);
        if (i >= 0) del(a->key, a->kvel, &a->nkey, i);
        if (!latch && (i = find(a->note, a->nnote, note)) >= 0) del(a->note, a->nvel, &a->nnote, i);
    }
    a->dirty = 1;
}

void arp_clear(arp_t *a) {
    a->nkey = a->nnote = 0;
    a->dirty = 1;
}

/* ── Pattern ─────────────────────────────────────────────────────────────── */

/* Base order (indices into the note list) for one octave. */
static int base_order(int mode, int n, const uint8_t *note, int *o) {
    int srt[ARP_MAX_NOTES] = { 0 }, len = 0;
    for (int i = 0; i < n; i++) srt[i] = i;
    for (int i = 1; i < n; i++)                           /* ascending pitch */
        for (int j = i; j > 0 && note[srt[j - 1]] > note[srt[j]]; j--) { int t = srt[j]; srt[j] = srt[j - 1]; srt[j - 1] = t; }
    switch (mode) {
    case ARPM_DOWN:      for (int i = n - 1; i >= 0; i--) o[len++] = srt[i]; break;
    case ARPM_UPDOWN:    for (int i = 0; i < n; i++) o[len++] = srt[i];
                         for (int i = n - 2; i >= 1; i--) o[len++] = srt[i];
                         break;
    case ARPM_DOWNUP:    for (int i = n - 1; i >= 0; i--) o[len++] = srt[i];
                         for (int i = 1; i <= n - 2; i++) o[len++] = srt[i];
                         break;
    case ARPM_UPANDDOWN: for (int i = 0; i < n; i++) o[len++] = srt[i];
                         for (int i = n - 1; i >= 0; i--) o[len++] = srt[i];
                         break;
    case ARPM_CONVERGE:
    case ARPM_DIVERGE:
    case ARPM_CONDIV: {
        int cv[ARP_MAX_NOTES], m = 0;
        for (int lo = 0, hi = n - 1; lo <= hi; lo++, hi--) { cv[m++] = srt[lo]; if (hi != lo) cv[m++] = srt[hi]; }
        if (mode == ARPM_CONVERGE) for (int i = 0; i < m; i++) o[len++] = cv[i];
        else if (mode == ARPM_DIVERGE) for (int i = m - 1; i >= 0; i--) o[len++] = cv[i];
        else { for (int i = 0; i < m; i++) o[len++] = cv[i]; for (int i = m - 2; i >= 1; i--) o[len++] = cv[i]; }
        break;
    }
    case ARPM_PINKY:                                      /* each note, then the top */
        if (n == 1) { o[len++] = srt[0]; break; }
        for (int i = 0; i < n - 1; i++) { o[len++] = srt[i]; o[len++] = srt[n - 1]; }
        break;
    case ARPM_THUMB:                                      /* each note, then the bottom */
        if (n == 1) { o[len++] = srt[0]; break; }
        for (int i = 1; i < n; i++) { o[len++] = srt[0]; o[len++] = srt[i]; }
        break;
    case ARPM_PLAYED:    for (int i = 0; i < n; i++) o[len++] = i; break;
    default:             for (int i = 0; i < n; i++) o[len++] = srt[i]; break;   /* Up, Random, Walk */
    }
    if (!len) o[len++] = srt[0];
    return len;
}

static int oct_blocks(int octaves, int octmode, int *b) {
    int n = 0;
    if (octaves < 1) octaves = 1;
    if (octmode == ARPO_DOWN) for (int o = octaves - 1; o >= 0; o--) b[n++] = o;
    else {
        for (int o = 0; o < octaves; o++) b[n++] = o;
        if (octmode == ARPO_UPDOWN) for (int o = octaves - 2; o >= 1; o--) b[n++] = o;
    }
    return n;
}

static void build(arp_t *a, const arp_cfg_t *c) {
    int o[2 * ARP_MAX_NOTES + 2], blk[8];
    int nb = oct_blocks(c->octaves, c->octmode, blk);
    a->plen = 0;
    a->bmode = c->mode; a->boct = c->octaves; a->boctmode = c->octmode;
    if (!a->nnote) return;
    if (c->mode == ARPM_CHORD) {                          /* one entry per octave block */
        for (int b = 0; b < nb; b++) a->pat[a->plen++] = (int16_t)(blk[b] << 8);
        return;
    }
    int len = base_order(c->mode, a->nnote, a->note, o);
    for (int b = 0; b < nb; b++)
        for (int i = 0; i < len && a->plen < ARP_MAX_PAT; i++) a->pat[a->plen++] = (int16_t)(o[i] | (blk[b] << 8));
}

/* ── Randomness ──────────────────────────────────────────────────────────── */

static uint32_t hash32(uint32_t x) {                      /* lowbias32 */
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}

static float unit(uint32_t h) { return (float)(h >> 8) * (1.0f / 16777216.0f); }

static uint32_t xrand(arp_t *a) {
    a->rng ^= a->rng << 13; a->rng ^= a->rng >> 17; a->rng ^= a->rng << 5;
    return a->rng;
}

/* ── Scheduling ──────────────────────────────────────────────────────────── */

static void push(arp_t *a, double t, int on, int note, int vel, uint32_t tag) {
    if (a->nq >= ARP_MAX_Q) {                             /* full: drop ons, keep offs by forcing one out now */
        if (on) return;
        t = -1e30;
        for (int i = 0; i < a->nq; i++) if (a->q[i].on) { a->q[i] = a->q[--a->nq]; break; }
        if (a->nq >= ARP_MAX_Q) return;
    }
    arp_q_t *e = &a->q[a->nq++];
    e->t = t; e->on = on; e->note = (uint8_t)note; e->vel = (uint8_t)vel; e->tag = tag;
}

/* Everything pending goes out now: note-offs at offset 0, scheduled ons dropped. */
static void flush(arp_t *a) {
    for (int i = 0; i < a->nq; ) {
        if (a->q[i].on) a->q[i] = a->q[--a->nq];
        else { a->q[i].t = -1e30; i++; }
    }
}

static int clampi(int x, int lo, int hi) { return x < lo ? lo : (x > hi ? hi : x); }

/* One step at beat t, step length L (beats). */
static void fire(arp_t *a, const arp_cfg_t *c, double t, double L) {
    if (a->dirty) { build(a, c); a->dirty = 0; }
    if (!a->plen || !a->nnote) return;
    int len = a->plen, cyc = a->pos % len;
    uint32_t seed = (uint32_t)cyc * 0x9E3779B1u;

    /* Ratchet: deterministic per pattern position, so a setting repeats each cycle. */
    int reps = 1;
    uint32_t hr = hash32(seed ^ 0x52A7C4E1u ^ (uint32_t)(c->ratchet * 1000.0f));
    if (unit(hr) < c->ratchet) {
        reps = 2;
        if (c->ratchet > 0.5f) reps = 2 + clampi((int)(unit(hash32(hr)) * (c->ratchet - 0.5f) * 6.0f), 0, 2);
    }

    int vel_acc = ACCENT[a->pos & 3];
    int notes[ARP_MAX_NOTES], vels[ARP_MAX_NOTES], nn = 0;
    if (c->mode == ARPM_CHORD) {
        int oct = (a->pat[cyc] >> 8) & 0xFF;
        for (int i = 0; i < a->nnote; i++) { notes[nn] = a->note[i] + 12 * oct; vels[nn++] = a->nvel[i]; }
    } else {
        int idx, oct;
        if (c->mode == ARPM_RANDOM) {
            int e = (int)(xrand(a) % (uint32_t)len);
            idx = a->pat[e] & 0xFF; oct = (a->pat[e] >> 8) & 0xFF;
        } else if (c->mode == ARPM_WALK) {                /* +-1 through the ascending expanded set */
            a->walk += (xrand(a) & 1) ? 1 : -1;
            if (a->walk < 0) a->walk = len > 1 ? 1 : 0;
            if (a->walk >= len) a->walk = len > 1 ? len - 2 : 0;
            idx = a->pat[a->walk] & 0xFF; oct = (a->pat[a->walk] >> 8) & 0xFF;
        } else {
            idx = a->pat[cyc] & 0xFF; oct = (a->pat[cyc] >> 8) & 0xFF;
        }
        if (idx >= a->nnote) idx = a->nnote - 1;
        int note = a->note[idx] + 12 * oct, vel = a->nvel[idx];

        if (a->swap_note >= 0) { note = a->swap_note; a->swap_note = -1; }
        else {
            /* Mutate (MiniFreak style): deterministic per position for a given amount. */
            uint32_t hm = hash32(seed ^ 0x3C6EF372u ^ (uint32_t)(c->mutate * 1000.0f));
            if (unit(hm) < c->mutate) {
                uint32_t h2 = hash32(hm);
                int up = unit(hash32(h2)) < 0.5f;
                switch (h2 % 5) {
                case 0: note += up ? 12 : -12; break;                       /* octave jump */
                case 1: if (a->prev_note >= 0) note = a->prev_note; break;  /* repeat */
                case 2: a->pos++; return;                                    /* skip: a rest */
                case 3: {                                                    /* swap with next */
                    int nx = a->pat[(cyc + 1) % len];
                    int ni = nx & 0xFF; if (ni >= a->nnote) ni = a->nnote - 1;
                    a->swap_note = note;
                    note = a->note[ni] + 12 * ((nx >> 8) & 0xFF);
                    break;
                }
                default: note += up ? 7 : -5; break;                         /* fifth */
                }
            }
        }
        notes[nn] = clampi(note, 0, 127);
        vels[nn++] = vel;
        a->prev_note = notes[0];
    }

    double sub = L / reps, g = (double)c->gate * sub;
    if (g < 0.004) g = 0.004;
    for (int r = 0; r < reps; r++) {
        double ts = t + r * sub;
        for (int i = 0; i < nn; i++) {
            int v = c->velmode == ARPV_FIXED ? 100 : (c->velmode == ARPV_ACCENT ? vel_acc : vels[i]);
            uint32_t tag = ++a->tag_ctr;
            if (!tag) tag = ++a->tag_ctr;
            push(a, ts, 1, notes[i], clampi(v, 1, 127), tag);
            push(a, ts + g, 0, notes[i], 0, tag);
        }
    }
    a->pos++;
}

int arp_block(arp_t *a, const arp_cfg_t *c, double host_beat, float bpm, float sr, int frames,
              arp_ev_t *ev, int max_ev) {
    if (!(bpm > 20.0f && bpm < 400.0f)) bpm = 120.0f;
    double bpf = (double)bpm / (60.0 * (double)sr);       /* beats per frame */
    double L = RATE_BEATS[clampi(c->rate, 0, 17)];
    int sync = host_beat >= 0.0;

    /* Latch released: the arp follows the keys again. */
    if (a->was_latch && !c->latch) {
        a->nnote = a->nkey;
        memcpy(a->note, a->key, sizeof a->note);
        memcpy(a->nvel, a->kvel, sizeof a->nvel);
        a->dirty = 1;
    }
    a->was_latch = c->latch;

    /* Turned off: everything pending ends now. */
    if (!c->on) { if (a->was_on) { flush(a); a->run = 0; } }
    a->was_on = c->on;

    /* Clock: host transport or free-run; a source change or a jump resets the grid. */
    double b0;
    if (sync) {
        b0 = host_beat;
        if (!a->synced || b0 < a->last_b - 1e-6 || b0 > a->last_b + 2.0 * L + 0.5) {
            flush(a);
            a->last_k = (long)ceil(b0 / L) - 1;
            a->last_end = b0;
        }
    } else {
        if (a->synced) { flush(a); a->run = 0; }
        b0 = a->free_b;
    }
    a->synced = sync;
    double b1 = b0 + frames * bpf;

    /* Live edits while it plays: a new Mode / Octaves / Oct Mode rebuilds the
     * pattern in place; a new Rate restarts the grid at its next step (the
     * step count was in the old rate's units). */
    if (c->mode != a->bmode || c->octaves != a->boct || c->octmode != a->boctmode) a->dirty = 1;
    if (L != a->last_L) {
        if (a->run && a->last_L > 0.0) a->last_k = (long)ceil(b0 / L - 1e-9) - 1;
        a->last_L = L;
    }

    int want = c->on && a->nnote > 0;
    if (want && !a->run) {                                /* a run starts: pattern from the top */
        a->run = 1;
        a->pos = 0; a->walk = 0; a->prev_note = -1; a->swap_note = -1;
        a->dirty = 1;
        if (!sync) { flush(a); a->free_b = b0 = 0.0; b1 = frames * bpf; a->last_k = -1; }
        else a->last_k = (long)ceil(b0 / L - 1e-9) - 1;
        a->last_end = b0;
    }
    if (!want) a->run = 0;
    if (a->dirty && a->run) { build(a, c); a->dirty = 0; if (a->plen && c->mode != ARPM_WALK) a->pos %= a->plen; }

    if (a->run) {
        double sw = 2.0 * (double)c->swing - 1.0;         /* off-beat delay, fraction of a step */
        long k = a->last_k + 1;
        long kmin = (long)floor(b0 / L) - 1;
        if (k < kmin) k = kmin;
        for (int guard = 0; guard < 64; guard++, k++) {
            double t = k * L + ((k & 1) ? sw * L : 0.0);
            if (t >= b1) break;
            a->last_k = k;
            /* Behind this block: skip it only if an earlier block covered it (rate
             * change). Move's clock ticks land on block edges, so its position can
             * jump over a step; that one is played now, at most a few ms late. */
            if (t < b0 - 1e-9 && t < a->last_end - 1e-9) continue;
            fire(a, c, t, L);
        }
    }
    a->last_b = b0;
    a->last_end = b1;
    if (!sync) a->free_b = b1;

    /* Emit what is due, sorted by time, offs before ons at a tie. */
    int n = 0;
    while (n < max_ev) {
        int best = -1;
        for (int i = 0; i < a->nq; i++) {
            if (a->q[i].t >= b1) continue;
            if (best < 0 || a->q[i].t < a->q[best].t || (a->q[i].t == a->q[best].t && !a->q[i].on && a->q[best].on))
                best = i;
        }
        if (best < 0) break;
        arp_q_t e = a->q[best];
        a->q[best] = a->q[--a->nq];
        int off = (int)floor((e.t - b0) / bpf);
        ev[n].off = clampi(off, 0, frames - 1);
        ev[n].on = e.on; ev[n].note = e.note; ev[n].vel = e.vel; ev[n].tag = e.tag;
        n++;
    }
    return n;
}
