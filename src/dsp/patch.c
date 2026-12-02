/* SampleSynth patch loader. Author: Filliformes · License: MIT
 *
 * Reads only the SFZ subset written by tools/sfm_import.py:
 *   <global> ampeg_attack ampeg_decay ampeg_sustain ampeg_release amp_veltrack bend_up
 *   <region> sample lokey hikey lovel hivel pitch_keycenter tune volume pan
 *            loop_mode loop_start loop_end loop_crossfade
 * Samples: RIFF/WAVE 16-bit PCM, mono or stereo (any chunk order). */
#include "patch.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define DEFAULT_XFADE_S 0.005f       /* applied when a loop has no crossfade */
#define MAX_SAMPLES     PATCH_MAX_ZONES

typedef struct {
    char   name[128];
    size_t off;          /* sample offset into arena (int16 units) */
    int    frames, ch, sr;
} wavref_t;

/* Parse the WAV header; return data offset/size and format. */
static int wav_probe(FILE *f, long *data_off, long *data_len, int *ch, int *sr) {
    unsigned char h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return 0;
    int have_fmt = 0;
    for (;;) {
        unsigned char c[8];
        if (fread(c, 1, 8, f) != 8) return 0;
        long size = (long)(c[4] | (c[5] << 8) | (c[6] << 16) | ((unsigned)c[7] << 24));
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char fm[16];
            if (size < 16 || fread(fm, 1, 16, f) != 16) return 0;
            int tag = fm[0] | (fm[1] << 8), bits = fm[14] | (fm[15] << 8);
            *ch = fm[2] | (fm[3] << 8);
            *sr = (int)(fm[4] | (fm[5] << 8) | (fm[6] << 16) | ((unsigned)fm[7] << 24));
            if ((tag != 1 && tag != 0xFFFE) || bits != 16 || *ch < 1 || *ch > 2) return 0;
            fseek(f, size - 16 + (size & 1), SEEK_CUR);
            have_fmt = 1;
        } else if (!memcmp(c, "data", 4)) {
            *data_off = ftell(f);
            *data_len = size;
            return have_fmt;
        } else {
            fseek(f, size + (size & 1), SEEK_CUR);
        }
    }
}

static const char *opcode(const char *line, const char *key, char *out, int n) {
    size_t kl = strlen(key);
    for (const char *p = line; (p = strstr(p, key)); p += kl) {
        if ((p == line || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '>') && p[kl] == '=') {
            p += kl + 1;
            int i = 0;
            /* sample= values may contain spaces in other SFZ files; ours never do */
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && i < n - 1) out[i++] = *p++;
            out[i] = 0;
            return out;
        }
    }
    return NULL;
}

static float opf(const char *line, const char *key, float def) {
    char v[32];
    return opcode(line, key, v, sizeof v) ? (float)atof(v) : def;
}

void patch_free(patch_t *p) {
    if (!p) return;
    free(p->zones);
    free(p->arena);
    free(p->note_zones);
    free(p);
}

patch_t *patch_load(const char *dir, float gain_db) {
    patch_t *p = calloc(1, sizeof(patch_t));
    if (!p) return NULL;
    p->amp_attack = p->amp_decay = p->amp_sustain = p->amp_release = p->amp_veltrack = -1.0f;
    p->bend = -1;
    p->gain_lin = powf(10.0f, gain_db / 20.0f);

    char path[600];
    snprintf(path, sizeof path, "%s/patch.sfz", dir);
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(p->err, sizeof p->err, "No patch.sfz"); return p; }

    wavref_t *refs = calloc(MAX_SAMPLES, sizeof(wavref_t));
    int *zone_ref = calloc(PATCH_MAX_ZONES, sizeof(int));
    p->zones = calloc(PATCH_MAX_ZONES, sizeof(zone_t));
    if (!refs || !zone_ref || !p->zones) {
        fclose(f); free(refs); free(zone_ref);
        snprintf(p->err, sizeof p->err, "Out of memory");
        return p;
    }

    /* Pass 1: parse the SFZ, collect unique sample names. */
    char line[1024], v[128];
    int n_refs = 0, section = 0;              /* 0 none, 1 global, 2 region */
    float xfade_s[PATCH_MAX_ZONES];
    while (fgets(line, sizeof line, f)) {
        char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (t[0] == '/' && t[1] == '/') continue;
        if (!strncmp(t, "<global>", 8)) section = 1;
        else if (!strncmp(t, "<group>", 7) || !strncmp(t, "<control>", 9)) section = 0;
        else if (!strncmp(t, "<region>", 8)) section = 2;

        if (section == 1) {
            if (opcode(t, "ampeg_attack", v, sizeof v))  p->amp_attack  = (float)atof(v);
            if (opcode(t, "ampeg_decay", v, sizeof v))   p->amp_decay   = (float)atof(v);
            if (opcode(t, "ampeg_sustain", v, sizeof v)) p->amp_sustain = (float)atof(v) / 100.0f;
            if (opcode(t, "ampeg_release", v, sizeof v)) p->amp_release = (float)atof(v);
            if (opcode(t, "amp_veltrack", v, sizeof v))  p->amp_veltrack = (float)atof(v) / 100.0f;
            if (opcode(t, "bend_up", v, sizeof v))       p->bend = atoi(v) / 100;
        } else if (section == 2 && !strncmp(t, "<region>", 8)) {
            if (p->n_zones >= PATCH_MAX_ZONES || !opcode(t, "sample", v, sizeof v)) continue;
            int r;
            for (r = 0; r < n_refs; r++) if (!strcmp(refs[r].name, v)) break;
            if (r == n_refs) {
                if (n_refs >= MAX_SAMPLES) continue;
                snprintf(refs[n_refs++].name, sizeof refs[0].name, "%s", v);
            }
            zone_t *z = &p->zones[p->n_zones];
            z->lokey = (int)opf(t, "lokey", 0);
            z->hikey = (int)opf(t, "hikey", 127);
            z->lovel = (int)opf(t, "lovel", 1);
            z->hivel = (int)opf(t, "hivel", 127);
            z->root = (int)opf(t, "pitch_keycenter", 60);
            z->tune_cents = opf(t, "tune", 0);
            z->gain = powf(10.0f, opf(t, "volume", 0) / 20.0f);
            z->pan = opf(t, "pan", 0) / 100.0f;
            z->loop_mode = LOOP_NONE;
            if (opcode(t, "loop_mode", v, sizeof v)) {
                if (!strcmp(v, "loop_continuous")) z->loop_mode = LOOP_CONTINUOUS;
                else if (!strcmp(v, "loop_sustain")) z->loop_mode = LOOP_SUSTAIN;
            }
            z->loop_start = (int)opf(t, "loop_start", 0);
            z->loop_end = (int)opf(t, "loop_end", -1) + 1;          /* SFZ end is inclusive */
            xfade_s[p->n_zones] = opf(t, "loop_crossfade", -1);
            zone_ref[p->n_zones] = r;
            p->n_zones++;
        }
    }
    fclose(f);
    if (p->n_zones == 0) {
        free(refs); free(zone_ref);
        snprintf(p->err, sizeof p->err, "No regions");
        return p;
    }

    /* Pass 2: size every sample, allocate one arena, read. */
    size_t total = 0;
    long offs[MAX_SAMPLES], lens[MAX_SAMPLES];
    for (int r = 0; r < n_refs; r++) {
        snprintf(path, sizeof path, "%s/%s", dir, refs[r].name);
        FILE *w = fopen(path, "rb");
        lens[r] = 0;
        if (w) {
            if (!wav_probe(w, &offs[r], &lens[r], &refs[r].ch, &refs[r].sr)) lens[r] = 0;
            fclose(w);
        }
        refs[r].frames = lens[r] > 0 ? (int)(lens[r] / (2 * refs[r].ch)) : 0;
        refs[r].off = total;
        total += (size_t)refs[r].frames * refs[r].ch;
    }
    p->arena = malloc(total * sizeof(int16_t) + 16);
    if (!p->arena) {
        free(refs); free(zone_ref);
        p->n_zones = 0;
        snprintf(p->err, sizeof p->err, "Out of memory (%zu MB)", total * 2 >> 20);
        return p;
    }
    p->bytes = total * sizeof(int16_t);
    int missing = 0;
    for (int r = 0; r < n_refs; r++) {
        if (!refs[r].frames) { missing++; continue; }
        snprintf(path, sizeof path, "%s/%s", dir, refs[r].name);
        FILE *w = fopen(path, "rb");
        size_t want = (size_t)refs[r].frames * refs[r].ch;
        if (!w || fseek(w, offs[r], SEEK_SET) ||
            fread(p->arena + refs[r].off, sizeof(int16_t), want, w) != want) {
            refs[r].frames = 0;
            missing++;
        }
        if (w) fclose(w);
    }

    /* Bind zones to samples, sanitise loops, drop zones without audio. */
    int nz = 0;
    for (int i = 0; i < p->n_zones; i++) {
        zone_t z = p->zones[i];
        wavref_t *r = &refs[zone_ref[i]];
        if (r->frames < 4) continue;
        z.data = p->arena + r->off;
        z.frames = r->frames;
        z.ch = r->ch;
        z.sr = r->sr > 0 ? r->sr : 44100;
        if (z.loop_mode != LOOP_NONE) {
            if (z.loop_end > z.frames) z.loop_end = z.frames;
            if (z.loop_start < 0 || z.loop_end - z.loop_start < 64) z.loop_mode = LOOP_NONE;
        }
        if (z.loop_mode != LOOP_NONE) {
            float xs = xfade_s[i] >= 0 ? xfade_s[i] : DEFAULT_XFADE_S;
            int xf = (int)(xs * z.sr);
            int len = z.loop_end - z.loop_start;
            if (xf > len / 2) xf = len / 2;
            if (xf > z.loop_start) xf = z.loop_start;    /* the fade reads before loop_start */
            z.xfade = xf < 0 ? 0 : xf;
        }
        p->zones[nz++] = z;
    }
    p->n_zones = nz;
    free(refs);
    free(zone_ref);
    if (missing) snprintf(p->err, sizeof p->err, "%d sample(s) missing", missing);

    /* Per-note zone lists. */
    int total_links = 0;
    for (int n = 0; n < 128; n++)
        for (int i = 0; i < nz; i++)
            if (p->zones[i].lokey <= n && n <= p->zones[i].hikey) total_links++;
    p->note_zones = malloc((size_t)(total_links ? total_links : 1) * sizeof(uint16_t));
    if (!p->note_zones) { p->n_zones = 0; snprintf(p->err, sizeof p->err, "Out of memory"); return p; }
    int k = 0;
    for (int n = 0; n < 128; n++) {
        p->note_first[n] = (uint16_t)k;
        for (int i = 0; i < nz; i++)
            if (p->zones[i].lokey <= n && n <= p->zones[i].hikey) p->note_zones[k++] = (uint16_t)i;
        p->note_count[n] = (uint16_t)(k - p->note_first[n]);
    }
    return p;
}

const zone_t *patch_find_zone(const patch_t *p, int note, int vel) {
    if (!p || note < 0 || note > 127) return NULL;
    int n = note;
    if (!p->note_count[n]) {                 /* outside the mapped range: nearest mapped note */
        int best = -1;
        for (int d = 1; d < 128 && best < 0; d++) {
            if (n - d >= 0 && p->note_count[n - d]) best = n - d;
            else if (n + d < 128 && p->note_count[n + d]) best = n + d;
        }
        if (best < 0) return NULL;
        n = best;
    }
    const zone_t *nearest = NULL;
    int nd = 1 << 30;
    for (int i = 0; i < p->note_count[n]; i++) {
        const zone_t *z = &p->zones[p->note_zones[p->note_first[n] + i]];
        if (z->lovel <= vel && vel <= z->hivel) return z;
        int d = vel < z->lovel ? z->lovel - vel : vel - z->hivel;
        if (d < nd) { nd = d; nearest = z; }
    }
    return nearest;
}
