/**
 * SampleSynth: simplex multisample synth for Ableton Move (Schwung sound_generator)
 * Author: Filliformes
 * License: MIT
 *
 * API: plugin_api_v2_t. Audio: 44100 Hz, 128 frames/block, stereo interleaved int16.
 *
 * SCAFFOLD STAGE: the full parameter surface (pages, enums, state, chain_params,
 * ui_hierarchy) is real. The sound is a placeholder sine voice with the real ADSR
 * so the module can be built, loaded and navigated on the device before the
 * sampler, filter and arp land (Stage 4, see design-spec.md).
 *
 * Pages: root/Patch [synth patch fav add_fav octave cutoff release volume]
 *        Sound      [attack decay sustain release flt_mode cutoff reso volume]
 *        Arp        [arp arp_mode arp_rate arp_oct arp_gate arp_swing arp_pattern arp_mutate]
 *        Settings   [midi_ch voices glide bend vel_amp defaults cache fav_edit]
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>

#define SR          44100.0f
#define MAX_VOICES  32
#define N_TIMES     128
#define N_FAVS      32
#define MAX_SYNTHS  64
#define MAX_PATCHES 128      /* MAX_ENUM_OPTIONS on the host is 128 */
#define NAME_LEN    48

/* ── Host API (mirrors schwung src/host/plugin_api_v1.h; never add fields) ── */

typedef struct host_api_v1 {
    uint32_t api_version;
    int sample_rate;
    int frames_per_block;
    uint8_t *mapped_memory;
    int audio_out_offset;
    int audio_in_offset;
    void (*log)(const char *msg);
    int (*midi_send_internal)(const uint8_t *msg, int len);
    int (*midi_send_external)(const uint8_t *msg, int len);
    int (*get_clock_status)(void);
    void *mod_emit_value;
    void *mod_clear_source;
    void *mod_host_ctx;
    float (*get_bpm)(void);
    int (*midi_inject_to_move)(const uint8_t *msg, int len);
    int (*slot_recv_channel)(void *instance);
    double (*get_beat_position)(void);
} host_api_v1_t;

typedef struct {
    uint32_t api_version;
    void* (*create_instance)(const char *, const char *);
    void  (*destroy_instance)(void *);
    void  (*on_midi)(void *, const uint8_t *, int, int);
    void  (*set_param)(void *, const char *, const char *);
    int   (*get_param)(void *, const char *, char *, int);
    int   (*get_error)(void *, char *, int);
    void  (*render_block)(void *, int16_t *, int);
} plugin_api_v2_t;

static const host_api_v1_t *g_host = NULL;

/* ── Option tables ───────────────────────────────────────────────────────── */

static const char *FILTER_MODES[] = {
    "Off", "LP6", "LP12", "LP24", "Ladder", "MS-20", "HP6", "HP12", "HP24",
    "BP12", "BP24", "Notch", "Peak", "Comb+", "Comb-", "Formant"
};
static const char *ARP_ONOFF[] = { "Off", "On", "Latch" };
static const char *ARP_MODES[] = {
    "Up", "Down", "UpDown", "DownUp", "Up&Down", "Converge", "Diverge",
    "Con/Div", "Pinky Up", "Thumb Up", "Played", "Random", "Rnd Walk", "Chord"
};
static const char *ARP_RATES[] = {
    "1/1", "1/1T", "1/1D", "1/2", "1/2T", "1/2D", "1/4", "1/4T", "1/4D",
    "1/8", "1/8T", "1/8D", "1/16", "1/16T", "1/16D", "1/32", "1/32T", "1/32D"
};
static const char *ARP_PATTERNS[] = {
    "Straight", "Offbeat", "E 3/8", "E 5/8", "E 7/8", "E 5/16", "E 7/16", "E 9/16",
    "Clave", "Tresillo", "Gallop", "Push", "Stutter", "Skip 1", "Skip 2", "Rnd 50%"
};
static const char *ARP_OCTMODES[] = { "Up", "Down", "Up/Down" };
static const char *ARP_VELS[]     = { "Played", "Fixed", "Accent" };
static const char *MIDI_CHS[]     = { "All", "1","2","3","4","5","6","7","8",
                                      "9","10","11","12","13","14","15","16" };
static const char *DEFAULTS[]     = { "Preset", "Neutral" };
static const char *CACHES[]       = { "Off", "256 MB", "512 MB", "1 GB" };
static const char *FAV_EDITS[]    = { "Add", "Replace" };
static const char *OFF_ON[]       = { "Off", "On" };

#define NOPT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* Time enum (attack/decay/release/glide): 0 ms, then 1 ms to 30 s on a log
 * curve. An enum gives a readable value AND an exponential knob law, which a
 * float with unit "sec" cannot (the host only maps floats linearly). */
static float g_time_ms[N_TIMES];
static char  g_time_str[N_TIMES][12];
static const char *g_time_opts[N_TIMES];

static void init_time_table(void) {
    for (int i = 0; i < N_TIMES; i++) {
        float ms = (i == 0) ? 0.0f : powf(30000.0f, (float)(i - 1) / (float)(N_TIMES - 2));
        g_time_ms[i] = ms;
        if (i == 0)            snprintf(g_time_str[i], 12, "0 ms");
        else if (ms < 10.0f)   snprintf(g_time_str[i], 12, "%.2f ms", ms);
        else if (ms < 100.0f)  snprintf(g_time_str[i], 12, "%.1f ms", ms);
        else if (ms < 1000.0f) snprintf(g_time_str[i], 12, "%.0f ms", ms);
        else if (ms < 10000.0f) snprintf(g_time_str[i], 12, "%.2f s", ms * 0.001f);
        else                   snprintf(g_time_str[i], 12, "%.1f s", ms * 0.001f);
        g_time_opts[i] = g_time_str[i];
    }
}

static int time_idx_for_ms(float ms) {
    int best = 0; float bd = 1e9f;
    for (int i = 0; i < N_TIMES; i++) {
        float d = fabsf(g_time_ms[i] - ms);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}

/* ── Parameter registry ──────────────────────────────────────────────────── */

typedef enum { PT_FLOAT, PT_INT, PT_ENUM, PT_TIME, PT_DYN, PT_TRIG } ptype_t;

enum {
    P_SYNTH, P_PATCH, P_FAV, P_ADD_FAV, P_OCTAVE,
    P_ATTACK, P_DECAY, P_SUSTAIN, P_RELEASE, P_FMODE, P_CUTOFF, P_RESO, P_VOLUME,
    P_KEYTRACK, P_VELCUT,
    P_ARP, P_ARP_MODE, P_ARP_RATE, P_ARP_OCT, P_ARP_GATE, P_ARP_SWING, P_ARP_PAT, P_ARP_MUTATE,
    P_ARP_OCTMODE, P_ARP_RATCHET, P_ARP_RCHANCE, P_ARP_VEL,
    P_MIDICH, P_VOICES, P_GLIDE, P_BEND, P_VELAMP, P_DEFAULTS, P_CACHE, P_FAVEDIT,
    P_LOADSYNTH, P_FAV_UP, P_FAV_DOWN, P_FAV_REMOVE, P_RESCAN,
    P_COUNT
};

typedef struct {
    const char *key, *name, *unit;
    ptype_t type;
    float min, max, def, step;
    const char *const *opts;
    int nopts;
} pdef_t;

#define F(k,n,u,mn,mx,d,s)  { k, n, u, PT_FLOAT, mn, mx, d, s, NULL, 0 }
#define I(k,n,u,mn,mx,d)    { k, n, u, PT_INT,   mn, mx, d, 1, NULL, 0 }
#define E(k,n,o,d)          { k, n, NULL, PT_ENUM, 0, NOPT(o)-1, d, 1, o, NOPT(o) }
#define T(k,n,d_ms)         { k, n, NULL, PT_TIME, 0, N_TIMES-1, d_ms, 1, NULL, 0 }
#define D(k,n)              { k, n, NULL, PT_DYN,  0, 0, 0, 1, NULL, 0 }
#define G(k,n)              { k, n, NULL, PT_TRIG, 0, 0, 0, 1, NULL, 0 }

/* PT_TIME defaults are in ms and converted to an index at create time. */
static const pdef_t PARAMS[P_COUNT] = {
    [P_SYNTH]      = D("synth",      "Synth"),
    [P_PATCH]      = D("patch",      "Patch"),
    [P_FAV]        = D("fav",        "Fav"),
    [P_ADD_FAV]    = G("add_fav",    "Add Fav"),
    [P_OCTAVE]     = I("octave",     "Octave", NULL, -3, 3, 0),
    [P_ATTACK]     = T("attack",     "Attack",  2.0f),
    [P_DECAY]      = T("decay",      "Decay",   800.0f),
    [P_SUSTAIN]    = F("sustain",    "Sustain", "%", 0, 1, 1.0f, 0.01f),
    [P_RELEASE]    = T("release",    "Release", 300.0f),
    [P_FMODE]      = E("flt_mode",   "Mode", FILTER_MODES, 2),
    [P_CUTOFF]     = F("cutoff",     "Cutoff",  "%", 0, 1, 1.0f, 0.005f),
    [P_RESO]       = F("reso",       "Reso",    "%", 0, 1, 0.0f, 0.01f),
    [P_VOLUME]     = F("volume",     "Volume",  "%", 0, 1, 0.8f, 0.01f),
    [P_KEYTRACK]   = F("keytrack",   "Keytrack", "%", 0, 1, 0.5f, 0.01f),
    [P_VELCUT]     = F("vel_cutoff", "Vel>Cutoff", "%", 0, 1, 0.0f, 0.01f),
    [P_ARP]        = E("arp",        "Arp", ARP_ONOFF, 0),
    [P_ARP_MODE]   = E("arp_mode",   "Mode", ARP_MODES, 0),
    [P_ARP_RATE]   = E("arp_rate",   "Rate", ARP_RATES, 12),
    [P_ARP_OCT]    = I("arp_oct",    "Octaves", NULL, 1, 4, 1),
    [P_ARP_GATE]   = I("arp_gate",   "Gate",  "%", 5, 150, 50),
    [P_ARP_SWING]  = I("arp_swing",  "Swing", "%", 50, 75, 50),
    [P_ARP_PAT]    = E("arp_pattern","Pattern", ARP_PATTERNS, 0),
    [P_ARP_MUTATE] = I("arp_mutate", "Mutate", "%", 0, 100, 0),
    [P_ARP_OCTMODE]= E("arp_octmode","Oct Mode", ARP_OCTMODES, 0),
    [P_ARP_RATCHET]= I("arp_ratchet","Ratchet", NULL, 1, 4, 1),
    [P_ARP_RCHANCE]= I("arp_rchance","Ratchet %", "%", 0, 100, 100),
    [P_ARP_VEL]    = E("arp_vel",    "Velocity", ARP_VELS, 0),
    [P_MIDICH]     = E("midi_ch",    "MIDI Ch", MIDI_CHS, 0),
    [P_VOICES]     = I("voices",     "Voices", NULL, 4, MAX_VOICES, 16),
    [P_GLIDE]      = T("glide",      "Glide", 0.0f),
    [P_BEND]       = I("bend",       "Bend Range", "st", 0, 12, 2),
    [P_VELAMP]     = F("vel_amp",    "Vel>Amp", "%", 0, 1, 0.7f, 0.01f),
    [P_DEFAULTS]   = E("defaults",   "Defaults", DEFAULTS, 0),
    [P_CACHE]      = E("cache",      "Cache", CACHES, 2),
    [P_FAVEDIT]    = E("fav_edit",   "Fav Edit", FAV_EDITS, 0),
    [P_LOADSYNTH]  = E("load_synth", "Load on Synth", OFF_ON, 1),
    [P_FAV_UP]     = G("fav_up",     "Fav Up"),
    [P_FAV_DOWN]   = G("fav_down",   "Fav Down"),
    [P_FAV_REMOVE] = G("fav_remove", "Fav Remove"),
    [P_RESCAN]     = G("rescan",     "Rescan"),
};

/* ── Voices (placeholder sine; replaced by sample playback in Stage 4) ───── */

enum { ENV_OFF, ENV_A, ENV_D, ENV_S, ENV_R };

typedef struct {
    int   stage;
    int   note;
    float vel;
    float phase, inc;
    float env;
    uint32_t age;
} voice_t;

/* ── Instance ────────────────────────────────────────────────────────────── */

typedef struct {
    float val[P_COUNT];              /* enum/time/int params hold their index/value */

    /* Library (filled from index.json in Stage 4) */
    int  n_synths, n_patches;
    char synth_names[MAX_SYNTHS][NAME_LEN];
    char patch_names[MAX_PATCHES][NAME_LEN];
    int  cur_synth, cur_patch;

    /* Favourites (favourites.json in Stage 4) */
    char fav_label[N_FAVS][NAME_LEN];
    int  cur_fav;

    voice_t  voices[MAX_VOICES];
    uint32_t age_counter;
    float    bend_st;
} inst_t;

static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

static int find_key(const char *key) {
    for (int i = 0; i < P_COUNT; i++)
        if (strcmp(PARAMS[i].key, key) == 0) return i;
    return -1;
}

static int match_opt(const char *val, const char *const *opts, int n) {
    for (int i = 0; i < n; i++) if (strcmp(val, opts[i]) == 0) return i;
    return -1;
}

/* Numeric index fallback for enums: only a pure integer string counts, so an
 * unknown option name ("120 ms") never turns into a random index via atoi. */
static int parse_index(const char *val) {
    char *end;
    long v = strtol(val, &end, 10);
    if (end == val) return -1;
    while (*end == ' ' || *end == '.' || *end == '0') end++;   /* "3", "3.000" */
    return *end ? -1 : (int)v;
}

/* Copy s into buf as a JSON string body (escapes quotes and backslashes). */
static int json_esc(char *buf, int len, const char *s) {
    int n = 0;
    for (; *s && n < len - 2; s++) {
        if (*s == '"' || *s == '\\') buf[n++] = '\\';
        buf[n++] = *s;
    }
    buf[n] = 0;
    return n;
}

/* ── Dynamic enums: synth / patch / fav ──────────────────────────────────── */

static int dyn_count(const inst_t *s, int p) {
    if (p == P_SYNTH) return s->n_synths;
    if (p == P_PATCH) return s->n_patches;
    return N_FAVS;
}

static const char *dyn_name(const inst_t *s, int p, int i) {
    if (p == P_SYNTH) return s->synth_names[i];
    if (p == P_PATCH) return s->patch_names[i];
    return s->fav_label[i];
}

static int *dyn_cur(inst_t *s, int p) {
    if (p == P_SYNTH) return &s->cur_synth;
    if (p == P_PATCH) return &s->cur_patch;
    return &s->cur_fav;
}

static void library_scan(inst_t *s) {
    /* Stage 4: read /data/UserData/schwung/samplesynth/index.json. */
    s->n_synths = 1;
    snprintf(s->synth_names[0], NAME_LEN, "(no library)");
    s->n_patches = 1;
    snprintf(s->patch_names[0], NAME_LEN, "(none)");
    s->cur_synth = s->cur_patch = 0;
}

static void favs_init(inst_t *s) {
    for (int i = 0; i < N_FAVS; i++) snprintf(s->fav_label[i], NAME_LEN, "%02d --", i + 1);
    s->cur_fav = 0;
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

static void *create_instance(const char *module_dir, const char *json_defaults) {
    inst_t *s = calloc(1, sizeof(inst_t));
    if (!s) return NULL;
    for (int i = 0; i < P_COUNT; i++) {
        const pdef_t *d = &PARAMS[i];
        s->val[i] = (d->type == PT_TIME) ? (float)time_idx_for_ms(d->def) : d->def;
    }
    library_scan(s);
    favs_init(s);
    return s;
}

static void destroy_instance(void *instance) {
    free(instance);
}

/* ── MIDI ────────────────────────────────────────────────────────────────── */

static voice_t *alloc_voice(inst_t *s) {
    int nv = (int)s->val[P_VOICES];
    voice_t *best = NULL;
    for (int i = 0; i < nv; i++)
        if (s->voices[i].stage == ENV_OFF) return &s->voices[i];
    for (int i = 0; i < nv; i++)     /* steal the oldest */
        if (!best || s->voices[i].age < best->age) best = &s->voices[i];
    return best;
}

static void note_on(inst_t *s, int note, int vel) {
    voice_t *v = alloc_voice(s);
    if (!v) return;
    int n = note + 12 * (int)s->val[P_OCTAVE];
    float va = s->val[P_VELAMP];
    v->note  = note;
    v->vel   = (1.0f - va) + va * (vel / 127.0f);
    v->inc   = 440.0f * powf(2.0f, (n - 69) / 12.0f) / SR;
    v->stage = ENV_A;
    v->age   = ++s->age_counter;
}

static void note_off(inst_t *s, int note) {
    for (int i = 0; i < MAX_VOICES; i++) {
        voice_t *v = &s->voices[i];
        if (v->note == note && v->stage != ENV_OFF && v->stage != ENV_R) v->stage = ENV_R;
    }
}

static void on_midi(void *instance, const uint8_t *msg, int len, int source) {
    inst_t *s = (inst_t *)instance;
    if (!s || len < 1) return;
    uint8_t st = msg[0] & 0xF0;
    if (st < 0x80 || st == 0xF0) return;

    int ch = (int)s->val[P_MIDICH];             /* 0 = All, 1..16 */
    if (ch > 0 && (msg[0] & 0x0F) != ch - 1) return;
    if (len < 2) return;
    uint8_t d1 = msg[1], d2 = (len > 2) ? msg[2] : 0;

    if (st == 0x90 && d2 > 0)                   note_on(s, d1, d2);
    else if (st == 0x80 || (st == 0x90 && !d2)) note_off(s, d1);
    else if (st == 0xE0) {
        int bend = ((int)d2 << 7) | d1;
        s->bend_st = (bend - 8192) / 8192.0f * s->val[P_BEND];
    } else if (st == 0xB0 && (d1 == 120 || d1 == 123)) {
        for (int i = 0; i < MAX_VOICES; i++)
            if (s->voices[i].stage != ENV_OFF) s->voices[i].stage = ENV_R;
    }
}

/* ── Parameters ──────────────────────────────────────────────────────────── */

static void fire_trigger(inst_t *s, int p) {
    /* Stage 4: favourites edit, library rescan. */
    (void)s; (void)p;
}

static void set_one(inst_t *s, int p, const char *val) {
    const pdef_t *d = &PARAMS[p];
    int idx;
    switch (d->type) {
    case PT_FLOAT:
        s->val[p] = clampf((float)atof(val), d->min, d->max);
        break;
    case PT_INT:
        s->val[p] = clampf((float)atoi(val), d->min, d->max);
        break;
    case PT_ENUM:
        idx = match_opt(val, d->opts, d->nopts);
        if (idx < 0) idx = parse_index(val);
        if (idx >= 0 && idx < d->nopts) s->val[p] = (float)idx;
        break;
    case PT_TIME:
        idx = match_opt(val, g_time_opts, N_TIMES);
        if (idx < 0) idx = parse_index(val);
        if (idx >= 0 && idx < N_TIMES) s->val[p] = (float)idx;
        break;
    case PT_DYN: {
        int n = dyn_count(s, p);
        idx = -1;
        for (int i = 0; i < n; i++) if (strcmp(val, dyn_name(s, p, i)) == 0) { idx = i; break; }
        if (idx < 0) idx = parse_index(val);
        if (idx >= 0 && idx < n) *dyn_cur(s, p) = idx;
        /* Stage 4: synth change rebuilds the patch list; patch/fav change posts a load. */
        break;
    }
    case PT_TRIG:
        fire_trigger(s, p);
        break;
    }
}

/* Whitespace/newline-tolerant extractor for "key": "value" (host pretty-prints). */
static int st_get(const char *j, const char *k, char *out, int n) {
    char q[72];
    int ql = snprintf(q, sizeof q, "\"%s\"", k);
    const char *p = strstr(j, q);
    if (!p) return 0;
    p += ql;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != ':') return 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != '"') return 0;
    int i = 0;
    while (*p && *p != '"' && i < n - 1) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = 0;
    return 1;
}

static void set_param(void *instance, const char *key, const char *val) {
    inst_t *s = (inst_t *)instance;
    if (!s || !key || !val) return;

    if (strcmp(key, "state") == 0) {
        char v[NAME_LEN + 8];
        /* Synth before patch: the patch list depends on the synth. */
        if (st_get(val, "synth", v, sizeof v)) set_one(s, P_SYNTH, v);
        if (st_get(val, "patch", v, sizeof v)) set_one(s, P_PATCH, v);
        for (int i = 0; i < P_COUNT; i++) {
            if (i == P_SYNTH || i == P_PATCH || i == P_FAV || PARAMS[i].type == PT_TRIG) continue;
            if (st_get(val, PARAMS[i].key, v, sizeof v)) set_one(s, i, v);
        }
        return;
    }

    int p = find_key(key);
    if (p >= 0) set_one(s, p, val);
}

static int get_one(inst_t *s, int p, char *buf, int len) {
    const pdef_t *d = &PARAMS[p];
    switch (d->type) {
    case PT_FLOAT: return snprintf(buf, len, "%.4f", s->val[p]);
    case PT_INT:   return snprintf(buf, len, "%d", (int)s->val[p]);
    case PT_ENUM:  return snprintf(buf, len, "%s", d->opts[(int)s->val[p]]);
    case PT_TIME:  return snprintf(buf, len, "%s", g_time_opts[(int)s->val[p]]);
    case PT_DYN:   return snprintf(buf, len, "%s", dyn_name(s, p, *dyn_cur(s, p)));
    case PT_TRIG:  return snprintf(buf, len, "0");
    }
    return -1;
}

static int append(char *buf, int len, int n, const char *fmt, const char *a) {
    if (n < 0 || n >= len) return -1;
    int w = snprintf(buf + n, len - n, fmt, a);
    return (w < 0 || n + w >= len) ? -1 : n + w;
}

static int append_opts(char *buf, int len, int n, const char *const *opts, int cnt) {
    char esc[NAME_LEN * 2];
    n = append(buf, len, n, "%s", ",\"options\":[");
    for (int i = 0; i < cnt && n >= 0; i++) {
        json_esc(esc, sizeof esc, opts[i]);
        n = append(buf, len, n, i ? ",\"%s\"" : "\"%s\"", esc);
    }
    return append(buf, len, n, "%s", "]");
}

static int build_chain_params(inst_t *s, char *buf, int len) {
    int n = append(buf, len, 0, "%s", "[");
    char tmp[160];
    const char *dyn_opts[MAX_PATCHES];

    for (int p = 0; p < P_COUNT && n >= 0; p++) {
        const pdef_t *d = &PARAMS[p];
        n = append(buf, len, n, p ? ",{\"key\":\"%s\"" : "{\"key\":\"%s\"", d->key);
        n = append(buf, len, n, ",\"name\":\"%s\"", d->name);
        switch (d->type) {
        case PT_FLOAT:
            snprintf(tmp, sizeof tmp, ",\"type\":\"float\",\"min\":%g,\"max\":%g,\"step\":%g",
                     d->min, d->max, d->step);
            n = append(buf, len, n, "%s", tmp);
            break;
        case PT_INT:
            snprintf(tmp, sizeof tmp, ",\"type\":\"int\",\"min\":%d,\"max\":%d,\"step\":1",
                     (int)d->min, (int)d->max);
            n = append(buf, len, n, "%s", tmp);
            break;
        case PT_ENUM:
            n = append(buf, len, n, "%s", ",\"type\":\"enum\"");
            n = append_opts(buf, len, n, d->opts, d->nopts);
            break;
        case PT_TIME:
            n = append(buf, len, n, "%s", ",\"type\":\"enum\"");
            n = append_opts(buf, len, n, g_time_opts, N_TIMES);
            break;
        case PT_DYN: {
            int cnt = dyn_count(s, p);
            for (int i = 0; i < cnt; i++) dyn_opts[i] = dyn_name(s, p, i);
            n = append(buf, len, n, "%s", ",\"type\":\"enum\"");
            n = append_opts(buf, len, n, dyn_opts, cnt);
            break;
        }
        case PT_TRIG:
            n = append(buf, len, n, "%s", ",\"access\":\"write\"");
            break;
        }
        if (d->unit) n = append(buf, len, n, ",\"unit\":\"%s\"", d->unit);
        n = append(buf, len, n, "%s", "}");
    }
    n = append(buf, len, n, "%s", "]");
    return n;
}

static const char *UI_HIERARCHY =
    "{\"modes\":null,\"pad_layout\":\"chromatic\",\"levels\":{"
    "\"root\":{\"name\":\"SampleSynth\","
      "\"knobs\":[\"synth\",\"patch\",\"fav\",\"add_fav\",\"octave\",\"cutoff\",\"release\",\"volume\"],"
      "\"params\":[{\"level\":\"Patch\",\"label\":\"Patch\"},{\"level\":\"Sound\",\"label\":\"Sound\"},"
                  "{\"level\":\"Arp\",\"label\":\"Arp\"},{\"level\":\"Settings\",\"label\":\"Settings\"}]},"
    "\"Patch\":{\"name\":\"Patch\",\"label\":\"Patch\","
      "\"knobs\":[\"synth\",\"patch\",\"fav\",\"add_fav\",\"octave\",\"cutoff\",\"release\",\"volume\"],"
      "\"params\":[\"synth\",\"patch\",\"fav\",\"add_fav\",\"octave\",\"cutoff\",\"release\",\"volume\"]},"
    "\"Sound\":{\"name\":\"Sound\",\"label\":\"Sound\","
      "\"knobs\":[\"attack\",\"decay\",\"sustain\",\"release\",\"flt_mode\",\"cutoff\",\"reso\",\"volume\"],"
      "\"params\":[\"attack\",\"decay\",\"sustain\",\"release\",\"flt_mode\",\"cutoff\",\"reso\",\"volume\","
                  "\"keytrack\",\"vel_cutoff\"]},"
    "\"Arp\":{\"name\":\"Arp\",\"label\":\"Arp\","
      "\"knobs\":[\"arp\",\"arp_mode\",\"arp_rate\",\"arp_oct\",\"arp_gate\",\"arp_swing\",\"arp_pattern\",\"arp_mutate\"],"
      "\"params\":[\"arp\",\"arp_mode\",\"arp_rate\",\"arp_oct\",\"arp_gate\",\"arp_swing\",\"arp_pattern\",\"arp_mutate\","
                  "\"arp_octmode\",\"arp_ratchet\",\"arp_rchance\",\"arp_vel\"]},"
    "\"Settings\":{\"name\":\"Settings\",\"label\":\"Settings\","
      "\"knobs\":[\"midi_ch\",\"voices\",\"glide\",\"bend\",\"vel_amp\",\"defaults\",\"cache\",\"fav_edit\"],"
      "\"params\":[\"midi_ch\",\"voices\",\"glide\",\"bend\",\"vel_amp\",\"defaults\",\"cache\",\"fav_edit\","
                  "\"load_synth\",\"fav_up\",\"fav_down\",\"fav_remove\",\"rescan\"]}"
    "}}";

static int get_param(void *instance, const char *key, char *buf, int buf_len) {
    inst_t *s = (inst_t *)instance;
    if (!s || !key || !buf || buf_len <= 0) return -1;

    if (strcmp(key, "name") == 0) return snprintf(buf, buf_len, "SampleSynth");

    if (strcmp(key, "ui_hierarchy") == 0) {
        int n = (int)strlen(UI_HIERARCHY);
        if (n >= buf_len) return -1;
        memcpy(buf, UI_HIERARCHY, n + 1);
        return n;
    }

    if (strcmp(key, "chain_params") == 0) return build_chain_params(s, buf, buf_len);

    if (strcmp(key, "state") == 0) {
        int n = append(buf, buf_len, 0, "%s", "{");
        char v[NAME_LEN + 8], esc[NAME_LEN * 2];
        int first = 1;
        for (int p = 0; p < P_COUNT && n >= 0; p++) {
            if (p == P_FAV || PARAMS[p].type == PT_TRIG) continue;
            if (get_one(s, p, v, sizeof v) < 0) continue;
            json_esc(esc, sizeof esc, v);
            n = append(buf, buf_len, n, first ? "\"%s\":" : ",\"%s\":", PARAMS[p].key);
            n = append(buf, buf_len, n, "\"%s\"", esc);
            first = 0;
        }
        return append(buf, buf_len, n, "%s", "}");
    }

    int p = find_key(key);
    if (p >= 0) return get_one(s, p, buf, buf_len);
    return -1;   /* unknown keys MUST return -1 (":base" queries) */
}

/* ── Audio ───────────────────────────────────────────────────────────────── */

/* One-pole coefficient that covers ~99% of the way in `ms`. */
static inline float env_coef(float ms) {
    if (ms < 0.05f) return 1.0f;
    return 1.0f - expf(-4.6f / (ms * 0.001f * SR));
}

static void render_block(void *instance, int16_t *out_lr, int frames) {
    inst_t *s = (inst_t *)instance;
    if (!s) { memset(out_lr, 0, (size_t)frames * 4); return; }

    float a_ms = g_time_ms[(int)s->val[P_ATTACK]];
    float a_inc = (a_ms < 0.05f) ? 1.0f : 1.0f / (a_ms * 0.001f * SR);
    float d_c = env_coef(g_time_ms[(int)s->val[P_DECAY]]);
    float r_c = env_coef(g_time_ms[(int)s->val[P_RELEASE]]);
    float sus = s->val[P_SUSTAIN];
    float vol = s->val[P_VOLUME] * 0.25f;
    float bend = powf(2.0f, s->bend_st / 12.0f);

    for (int i = 0; i < frames; i++) {
        float mix = 0.0f;
        for (int k = 0; k < MAX_VOICES; k++) {
            voice_t *v = &s->voices[k];
            if (v->stage == ENV_OFF) continue;
            switch (v->stage) {
            case ENV_A: v->env += a_inc; if (v->env >= 1.0f) { v->env = 1.0f; v->stage = ENV_D; } break;
            case ENV_D: v->env += d_c * (sus - v->env); if (fabsf(v->env - sus) < 1e-4f) { v->env = sus; v->stage = ENV_S; } break;
            case ENV_S: v->env = sus; break;
            case ENV_R: v->env -= r_c * v->env; if (v->env < 1e-4f) { v->env = 0.0f; v->stage = ENV_OFF; } break;
            }
            v->phase += v->inc * bend;
            if (v->phase >= 1.0f) v->phase -= 1.0f;
            mix += sinf(6.2831853f * v->phase) * v->env * v->vel;
        }
        mix = tanhf(mix * vol);
        int16_t o = (int16_t)(mix * 32767.0f);
        out_lr[i * 2] = o;
        out_lr[i * 2 + 1] = o;
    }
}

/* ── Export ──────────────────────────────────────────────────────────────── */

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host) {
    g_host = host;
    init_time_table();
    static plugin_api_v2_t api = {
        .api_version      = 2,
        .create_instance  = create_instance,
        .destroy_instance = destroy_instance,
        .on_midi          = on_midi,
        .set_param        = set_param,
        .get_param        = get_param,
        .get_error        = NULL,
        .render_block     = render_block,
    };
    return &api;
}
