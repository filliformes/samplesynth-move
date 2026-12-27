/**
 * SampleSynth: simplex multisample synth for Ableton Move (Schwung sound_generator)
 * Author: Filliformes
 * License: MIT
 *
 * API: plugin_api_v2_t. Audio: 44100 Hz, 128 frames/block, stereo interleaved int16.
 *
 * Engine: the library index (index.json) is read at create. Patches load on a
 * worker thread into a RAM cache (LRU, Settings > Cache) and render_block swaps
 * them in with a trylock. Voices play 16-bit zones with cubic Hermite
 * interpolation, crossfaded loops, a per-voice 36-mode circuit-modelled filter
 * (filter.h, Drive inside each circuit), ADSR with named envelope presets,
 * polyphonic glide, mod wheel / aftertouch to cutoff, a built-in arpeggiator
 * (arp.c, sample-accurate, synced to Move's transport) and 32 global
 * favourites (favourites.json, written by the worker).
 *
 * Threads: create/destroy/state restore run on the host loader thread;
 * on_midi, render_block and live set/get_param on the audio callback (no
 * malloc, free, file I/O or blocking locks there). The worker owns every
 * loaded patch and is the only thread that frees one.
 *
 * Pages (8 knobs each, no menu-only params):
 *   root/Patch [synth patch cutoff reso env_preset attack release volume]
 *   Sound      [cutoff reso drive flt_mode attack decay sustain release]
 *   Arp        [arp arp_mode arp_rate arp_oct arp_gate arp_swing arp_ratchet arp_mutate]
 *   Play       [glide bend vel_amp vel_cutoff keytrack voices arp_octmode arp_vel]
 *   Settings   [midi_ch fav add_fav fav_remove fav_up fav_down rescan cache]
 */

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <time.h>

#include "library.h"
#include "patch.h"
#include "filter.h"
#include "arp.h"

#define SR          44100.0f
#define MAX_VOICES  32
#define N_FAVS      32
#define NAME_LEN    LIB_NAME_LEN
#define CACHE_MAX   48           /* resident patches, whatever their size */
#define N_RETIRED   4            /* old library indexes awaiting free */
#define DEFAULT_ROOT "/data/UserData/schwung/samplesynth"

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

static const char *FILTER_MODES[N_FMODES];        /* names from FMODES (filter.h), filled at init */
/* The HP filter (Filters page, knobs 5-8) runs these FMODES after the main one. */
static const char *HP_MODES[] = { "Off", "HP 6", "HP 12", "Ladder HP", "MS-20 HP" };
#define N_HPMODES ((int)(sizeof HP_MODES / sizeof HP_MODES[0]))
static int HP_FM[N_HPMODES];                       /* FMODES index of each, filled at init */
static const char *ARP_ONOFF[] = { "Off", "On", "Latch" };
static const char *ARP_MODES[] = {
    "Up", "Down", "UpDown", "DownUp", "Up&Down", "Converge", "Diverge",
    "Con/Div", "Pinky Up", "Thumb Up", "Played", "Random", "Rnd Walk", "Chord"
};
static const char *ARP_RATES[] = {
    "1/1", "1/1T", "1/1D", "1/2", "1/2T", "1/2D", "1/4", "1/4T", "1/4D",
    "1/8", "1/8T", "1/8D", "1/16", "1/16T", "1/16D", "1/32", "1/32T", "1/32D"
};
static const char *ARP_OCTMODES[] = { "Up", "Down", "Up/Down" };
static const char *ARP_VELS[]     = { "Played", "Fixed", "Accent" };
static const char *MIDI_CHS[]     = { "All", "1","2","3","4","5","6","7","8",
                                      "9","10","11","12","13","14","15","16" };
static const char *CACHES[]       = { "Off", "128 MB", "256 MB", "384 MB" };   /* Move: 1.85 GB RAM */

#define NOPT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* Envelope presets (Mello style): turning the knob sets A/D/S/R; touching any
 * of those four afterwards shows Custom. "Patch" = the patch's own envelope
 * (its <global> ampeg values), re-applied on every patch change. */
typedef struct { const char *name; float a, d, s, r; } envdef_t;   /* seconds, sustain 0..1 */
static const envdef_t ENVS[] = {
    { "Patch",         0.0001f, 0.6f,  1.0f,  0.05f },   /* fallback when the patch has none */
    { "Keys",          0.002f,  1.2f,  0.6f,  0.25f },
    { "Pluck",         0.001f,  0.35f, 0.0f,  0.2f  },
    { "Pluck Bass",    0.001f,  0.6f,  0.15f, 0.08f },
    { "Stab",          0.001f,  0.22f, 0.35f, 0.12f },
    { "Staccato",      0.002f,  0.12f, 0.0f,  0.06f },
    { "Gate",          0.001f,  0.05f, 1.0f,  0.015f },
    { "Organ",         0.005f,  0.05f, 1.0f,  0.04f },
    { "Strings",       0.25f,   0.5f,  0.85f, 0.6f  },
    { "Pad",           0.4f,    1.5f,  0.8f,  1.5f  },
    { "Slow Pad",      1.5f,    3.0f,  0.75f, 3.5f  },
    { "Swell",         0.9f,    0.8f,  1.0f,  0.9f  },
    { "Reverse Swell", 2.0f,    0.1f,  1.0f,  0.01f },
    { "Soft Lead",     0.04f,   0.4f,  0.85f, 0.3f  },
    { "Brass",         0.06f,   0.35f, 0.75f, 0.2f  },
    { "Pizzicato",     0.001f,  0.18f, 0.0f,  0.12f },
    { "Drone",         3.0f,    0.1f,  1.0f,  6.0f  },
    { "Custom",        0, 0, 0, 0 },                     /* display only */
};
#define N_ENVS     NOPT(ENVS)
#define ENV_PATCH  0
#define ENV_CUSTOM (N_ENVS - 1)
static const char *ENV_NAMES[N_ENVS];                   /* filled at init */

/* ── Parameter registry ──────────────────────────────────────────────────── */

typedef enum { PT_FLOAT, PT_INT, PT_ENUM, PT_DYN, PT_TRIG } ptype_t;

enum {
    P_SYNTH, P_PATCH, P_ENVPRE, P_ATTACK, P_DECAY, P_SUSTAIN, P_RELEASE,
    P_FMODE, P_CUTOFF, P_RESO, P_DRIVE, P_VOLUME,
    P_HPCUT, P_HPRESO, P_FENVAMT, P_HPMODE, P_FATTACK, P_FDECAY, P_FSUSTAIN, P_FRELEASE,
    P_ATCUT, P_ATRESO, P_ATDRIVE, P_ATVOL, P_ATVIB, P_MWCUT, P_MWVIB, P_VIBRATE,
    P_ARP, P_ARP_MODE, P_ARP_RATE, P_ARP_OCT, P_ARP_GATE, P_ARP_SWING, P_ARP_RATCHET, P_ARP_MUTATE,
    P_GLIDE, P_BEND, P_VELAMP, P_VELCUT, P_KEYTRACK, P_VOICES, P_ARP_OCTMODE, P_ARP_VEL,
    P_MIDICH, P_FAV, P_ADD_FAV, P_FAV_REMOVE, P_FAV_UP, P_FAV_DOWN, P_RESCAN, P_CACHE,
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
#define D(k,n)              { k, n, NULL, PT_DYN,  0, 0, 0, 1, NULL, 0 }
#define G(k,n)              { k, n, NULL, PT_TRIG, 0, 0, 0, 1, NULL, 0 }

/* Times are seconds, continuous like Mello (the host maps floats linearly). */
static const pdef_t PARAMS[P_COUNT] = {
    [P_SYNTH]      = D("synth",      "Synth"),
    [P_PATCH]      = D("patch",      "Patch"),
    [P_ENVPRE]     = E("env_preset", "Envelope", ENV_NAMES, ENV_PATCH),
    [P_ATTACK]     = F("attack",     "Attack",  "sec", 0, 5,  0.0001f, 0.01f),
    [P_DECAY]      = F("decay",      "Decay",   "sec", 0, 5,  0.6f,    0.01f),
    [P_SUSTAIN]    = F("sustain",    "Sustain", "%",   0, 1,  1.0f,    0.01f),
    [P_RELEASE]    = F("release",    "Release", "sec", 0, 10, 0.05f,   0.01f),
    [P_FMODE]      = E("flt_mode",   "Filter Mode", FILTER_MODES, 2),
    [P_CUTOFF]     = F("cutoff",     "Cutoff",    "%", 0, 1, 1.0f, 0.005f),
    [P_RESO]       = F("reso",       "Resonance", "%", 0, 1, 0.0f, 0.01f),
    [P_DRIVE]      = F("drive",      "Drive",     "%", 0, 1, 0.0f, 0.01f),
    [P_VOLUME]     = F("volume",     "Volume",    "%", 0, 1, 0.8f, 0.01f),
    [P_HPCUT]      = F("hp_cutoff",  "HP Cutoff",    "%", 0, 1, 0.0f, 0.005f),
    [P_HPRESO]     = F("hp_reso",    "HP Resonance", "%", 0, 1, 0.0f, 0.01f),
    [P_FENVAMT]    = F("flt_env",    "Env Amount",   "%", -1, 1, 0.0f, 0.01f),
    [P_HPMODE]     = E("hp_mode",    "HP Mode", HP_MODES, 2),
    [P_FATTACK]    = F("fenv_attack",  "Flt Attack",  "sec", 0, 5,  0.001f, 0.01f),
    [P_FDECAY]     = F("fenv_decay",   "Flt Decay",   "sec", 0, 5,  0.4f,   0.01f),
    [P_FSUSTAIN]   = F("fenv_sustain", "Flt Sustain", "%",   0, 1,  0.0f,   0.01f),
    [P_FRELEASE]   = F("fenv_release", "Flt Release", "sec", 0, 10, 0.3f,   0.01f),
    [P_ATCUT]      = F("at_cutoff",  "Press>Cutoff",  "%", 0, 1, 0.25f, 0.01f),
    [P_ATRESO]     = F("at_reso",    "Press>Reso",    "%", 0, 1, 0.0f,  0.01f),
    [P_ATDRIVE]    = F("at_drive",   "Press>Drive",   "%", 0, 1, 0.0f,  0.01f),
    [P_ATVOL]      = F("at_volume",  "Press>Volume",  "%", 0, 1, 0.0f,  0.01f),
    [P_ATVIB]      = F("at_vibrato", "Press>Vibrato", "%", 0, 1, 0.0f,  0.01f),
    [P_MWCUT]      = F("mw_cutoff",  "Mod>Cutoff",    "%", 0, 1, 1.0f,  0.01f),
    [P_MWVIB]      = F("mw_vibrato", "Mod>Vibrato",   "%", 0, 1, 0.0f,  0.01f),
    [P_VIBRATE]    = F("vib_rate",   "Vib Rate",     "Hz", 0.5f, 12, 5.5f, 0.1f),
    [P_ARP]        = E("arp",        "Arp", ARP_ONOFF, 0),
    [P_ARP_MODE]   = E("arp_mode",   "Mode", ARP_MODES, 0),
    [P_ARP_RATE]   = E("arp_rate",   "Rate", ARP_RATES, 12),
    [P_ARP_OCT]    = I("arp_oct",    "Octaves", NULL, 1, 4, 1),
    [P_ARP_GATE]   = I("arp_gate",   "Gate",  "%", 5, 150, 50),
    [P_ARP_SWING]  = I("arp_swing",  "Swing", "%", 50, 75, 50),
    [P_ARP_RATCHET]= I("arp_ratchet","Ratchet", "%", 0, 100, 0),
    [P_ARP_MUTATE] = I("arp_mutate", "Mutate", "%", 0, 100, 0),
    [P_GLIDE]      = F("glide",      "Glide", "sec", 0, 2, 0.0f, 0.01f),
    [P_BEND]       = I("bend",       "Bend Range", "st", 0, 12, 2),
    [P_VELAMP]     = F("vel_amp",    "Vel>Amp",    "%", 0, 1, 0.7f, 0.01f),
    [P_VELCUT]     = F("vel_cutoff", "Vel>Cutoff", "%", 0, 1, 0.0f, 0.01f),
    [P_KEYTRACK]   = F("keytrack",   "Keytrack",   "%", 0, 1, 0.5f, 0.01f),
    [P_VOICES]     = I("voices",     "Voices", NULL, 4, MAX_VOICES, 16),
    [P_ARP_OCTMODE]= E("arp_octmode","Arp Oct Mode", ARP_OCTMODES, 0),
    [P_ARP_VEL]    = E("arp_vel",    "Arp Velocity", ARP_VELS, 0),
    [P_MIDICH]     = E("midi_ch",    "MIDI Ch", MIDI_CHS, 0),
    [P_FAV]        = D("fav",        "Fav"),
    [P_ADD_FAV]    = G("add_fav",    "Add Fav"),
    [P_FAV_REMOVE] = G("fav_remove", "Remove Fav"),
    [P_FAV_UP]     = G("fav_up",     "Fav Up"),
    [P_FAV_DOWN]   = G("fav_down",   "Fav Down"),
    [P_RESCAN]     = G("rescan",     "Rescan"),
    [P_CACHE]      = E("cache",      "Cache", CACHES, 2),
};


/* ── Voices ──────────────────────────────────────────────────────────────── */

enum { ENV_OFF, ENV_A, ENV_D, ENV_S, ENV_R };

#define FXF_LEN   441            /* filter mode crossfade: 10 ms */
#define LOG2_20   4.3219281f     /* cutoff knob: 20 Hz .. 20 kHz */
#define LOG2_1000 9.9657843f
#define KILL_MS   5.0f           /* fast fade for stolen voices and patch swaps */
#define EDGE_FADE 256            /* frames of fade before the end of a one-shot */

typedef struct {
    int   stage;
    int   note;                  /* as received (note-off match) */
    const patch_t *pp;           /* patch the zone belongs to */
    const zone_t  *z;
    int   ip;                    /* integer read position (frames) */
    float fr;                    /* fractional position */
    float inc;                   /* rate before bend */
    int   looping;
    float env;
    float kill;                  /* 1 = alive; ramps to 0 when killed */
    int   killing;
    float g;                     /* velocity x zone gain x level match (before the filter) */
    float pl, pr;                /* pan gains (after the filter) */
    int   n;                     /* played note (keytrack) */
    float vn;                    /* velocity 0..1 */
    float fc_oct;                /* smoothed cutoff, log2 Hz */
    int   fc_init;
    float vac;                   /* LPG vactrol state */
    float gl, gl_step;           /* glide: pitch offset in semitones, falling to 0 */
    float at;                    /* poly aftertouch 0..1 */
    uint32_t tag;                /* arp note id (0 = played live) */
    int   delay;                 /* frames before the voice starts (arp steps inside a block) */
    int   rel_at;                /* frame of this block where the voice releases, -1 none */
    uint32_t age;
    int   fstage;                /* filter envelope stage (ENV_*) */
    float fenv;                  /* filter envelope 0..1 */
    float pg;                    /* pressure > volume gain, ramped per block */
    float drv;                   /* drive of the last block (knob + pressure), -1 on a new note */
    fstate_t fs[2][2];           /* [filter slot][channel]; two slots for the mode crossfade */
    fstate_t hs[2][2];           /* HP filter, same slots (no BBD line) */
    float comb[2][2][FLT_COMB_LEN];   /* BBD lines of fs */
} voice_t;

/* ── Instance ────────────────────────────────────────────────────────────── */

typedef struct {
    patch_t *p;
    char     key[2 * LIB_NAME_LEN + 2];
    uint32_t lru;
} centry_t;

typedef struct {
    float val[P_COUNT];              /* enum/int params hold their index/value */

    /* Library: published lib_t, swapped by the audio thread after a rescan */
    char   root[256];
    lib_t *lib;
    int    cur_synth;
    int    synth_patch[LIB_MAX_SYNTHS];  /* remembered patch per synth */
    int    last_req;                 /* synth<<8 | patch of the last request, -1 none */
    int    restoring;                /* set_param("state") in progress */

    /* Favourites: audio thread edits under a seqlock, the worker writes the file */
    char fav_syn[N_FAVS][LIB_NAME_LEN];
    char fav_pat[N_FAVS][LIB_NAME_LEN];
    char fav_label[N_FAVS][NAME_LEN];
    int  cur_fav;
    int  fav_seq;                    /* atomic: odd while the audio thread edits */
    int  fav_dirty;                  /* atomic: the worker should write favourites.json */
    char missing[160];               /* "Missing: ..." after a state restore fell back */

    /* Play */
    arp_t    arp;
    int      arp_was;                /* Arp param last block */
    float    mod, chan_at;           /* mod wheel, channel pressure 0..1 */
    float    key_at[128];            /* poly pressure of each held key (arp notes follow the strongest) */
    float    vib_ph;                 /* vibrato LFO phase, cycles */
    int      last_note;              /* glide source, -1 none */
    uint8_t  arp_log[64];            /* last arp notes (tests) */
    int      arp_nlog;
    int      list_gen;               /* atomic: bumped whenever a Fav label changes */
    unsigned ui_sig;                 /* lib / synth / fav labels the host last saw (audio thread) */
    int      ui_hold;                /* blocks left reporting is_loading after the lists changed */

    /* Worker <-> audio */
    pthread_t       th;
    int             th_ok;
    pthread_mutex_t mu;
    sem_t           sem;
    int             quit;            /* atomic */
    int             req_gen;         /* atomic, bumped per request */
    int             req_packed;      /* atomic: synth<<16 | patch<<1 | apply */
    int             req_rescan;      /* atomic */
    int             has_pending;     /* atomic hint: pending or pending_lib set */
    patch_t        *pending;         /* under mu */
    int             pending_gen, pending_apply;
    int             worker_gen;      /* atomic: last request the worker finished */
    lib_t          *pending_lib;     /* under mu */
    lib_t          *retired[N_RETIRED];      /* under mu */
    double          retired_t[N_RETIRED];    /* worker clock, 0 = not stamped yet */
    patch_t        *cur;             /* written by audio under mu */
    patch_t        *prev;            /* outgoing patch while its voices fade */
    centry_t        cache[CACHE_MAX];/* worker only (eviction under mu) */
    uint32_t        lru_clock;
    char            err[2][128];     /* worker-side load error, double-buffered */
    int             err_idx;         /* atomic: buffer get_error reads */
    int             cache_sel;       /* atomic copy of the Cache param for the worker */

    voice_t  voices[MAX_VOICES];
    uint32_t age_counter;
    float    bend_st;

    /* Filter mode crossfade (audio thread) */
    int      fmode_cur, fmode_old, fslot;
    int      fxf;                    /* crossfade samples left */
    int      hmode_cur, hmode_old, hslot, hxf, hp_was;   /* HP filter: the same crossfade; on/bypassed */
    float    drive_sm;               /* smoothed Drive */
    float    vol_sm;                 /* Volume at the end of the last block (ramped across the next) */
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

/* ── Library access + dynamic enums: synth / patch / fav ─────────────────── */

static const lib_synth_t *cur_syn(const inst_t *s) {
    const lib_t *l = s->lib;
    return (l && s->cur_synth >= 0 && s->cur_synth < l->n_synths) ? &l->synths[s->cur_synth] : NULL;
}

static int cur_patch_idx(const inst_t *s) {
    const lib_synth_t *sy = cur_syn(s);
    if (!sy) return 0;
    int p = s->synth_patch[s->cur_synth];
    return (p >= 0 && p < sy->n_patches) ? p : 0;
}

/* Every dynamic enum has at least one option so the host always has a label. */
static int dyn_count(const inst_t *s, int p) {
    if (p == P_SYNTH) return (s->lib && s->lib->n_synths) ? s->lib->n_synths : 1;
    if (p == P_PATCH) { const lib_synth_t *sy = cur_syn(s); return sy ? sy->n_patches : 1; }
    return N_FAVS;
}

static const char *dyn_name(const inst_t *s, int p, int i) {
    if (p == P_SYNTH) return (s->lib && i < s->lib->n_synths) ? s->lib->synths[i].name : "(no library)";
    if (p == P_PATCH) { const lib_synth_t *sy = cur_syn(s); return (sy && i < sy->n_patches) ? sy->patches[i].dir : "(none)"; }
    return s->fav_label[i];
}

static int dyn_cur(const inst_t *s, int p) {
    if (p == P_SYNTH) return s->cur_synth;
    if (p == P_PATCH) return cur_patch_idx(s);
    return s->cur_fav;
}

/* Index of a synth/patch by display name or folder name, else a pure index. */
static int dyn_find(const inst_t *s, int p, const char *val) {
    int n = dyn_count(s, p);
    for (int i = 0; i < n; i++) if (strcmp(val, dyn_name(s, p, i)) == 0) return i;
    if (p == P_SYNTH && s->lib)
        for (int i = 0; i < s->lib->n_synths; i++) if (strcmp(val, s->lib->synths[i].dir) == 0) return i;
    int idx = parse_index(val);
    return (idx >= 0 && idx < n) ? idx : -1;
}

/* ── Favourites ──────────────────────────────────────────────────────────── */

static int synth_by_dir(const lib_t *l, const char *dir) {
    if (!l) return -1;
    for (int i = 0; i < l->n_synths; i++) if (!strcmp(l->synths[i].dir, dir)) return i;
    return -1;
}

static int patch_by_dir(const lib_synth_t *sy, const char *dir) {
    for (int i = 0; sy && i < sy->n_patches; i++) if (!strcmp(sy->patches[i].dir, dir)) return i;
    return -1;
}

/* "01 Junos Polar Pads": slot, synth name, patch name (category dropped). */
static void fav_relabel(inst_t *s, int i) {
    __atomic_add_fetch(&s->list_gen, 1, __ATOMIC_RELAXED);
    if (!s->fav_syn[i][0]) { snprintf(s->fav_label[i], NAME_LEN, "%02d --", i + 1); return; }
    const lib_t *l = s->lib;
    int si = synth_by_dir(l, s->fav_syn[i]);
    const char *sn = si >= 0 ? l->synths[si].name : s->fav_syn[i];
    const char *pn = s->fav_pat[i];
    int pi = si >= 0 ? patch_by_dir(&l->synths[si], pn) : -1;
    if (pi >= 0 && l->synths[si].patches[pi].name[0]) pn = l->synths[si].patches[pi].name;
    else { const char *d = strstr(pn, " - "); if (d) pn = d + 3; }
    snprintf(s->fav_label[i], NAME_LEN, "%02d %.24s %.34s", (i + 1) % 100, sn, pn);
}

static void fav_relabel_all(inst_t *s) { for (int i = 0; i < N_FAVS; i++) fav_relabel(s, i); }

/* Audio-thread edits bracket themselves so the worker never copies a torn list. */
static void fav_begin(inst_t *s) { __atomic_add_fetch(&s->fav_seq, 1, __ATOMIC_ACQ_REL); }
static void fav_end(inst_t *s) {
    __atomic_add_fetch(&s->fav_seq, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s->fav_dirty, 1, __ATOMIC_RELEASE);
    sem_post(&s->sem);
}

static int st_get(const char *j, const char *k, char *out, int n);

/* Loader thread (create): read favourites.json. */
static void favs_load(inst_t *s) {
    char path[300];
    snprintf(path, sizeof path, "%s/favourites.json", s->root);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    enum { FAV_FILE_MAX = 16384 };
    char *buf = malloc(FAV_FILE_MAX);                     /* loader thread: heap is fine */
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, FAV_FILE_MAX - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *p = buf;
    for (int i = 0; i < N_FAVS; i++) {
        p = strchr(p, '{');
        if (!p) break;
        p++;
        const char *end = strchr(p, '}');
        if (!end) break;
        char obj[2 * LIB_NAME_LEN + 64];
        int len = (int)(end - p) < (int)sizeof obj - 1 ? (int)(end - p) : (int)sizeof obj - 1;
        memcpy(obj, p, len);
        obj[len] = 0;
        if (!st_get(obj, "synth", s->fav_syn[i], LIB_NAME_LEN)) s->fav_syn[i][0] = 0;
        if (!st_get(obj, "patch", s->fav_pat[i], LIB_NAME_LEN)) s->fav_pat[i][0] = 0;
        if (!s->fav_pat[i][0]) s->fav_syn[i][0] = 0;
        p = end + 1;
    }
    free(buf);
}

/* Worker: write favourites.json (temp file, then rename) from a consistent copy. */
static void favs_save(inst_t *s) {
    char (*syn)[LIB_NAME_LEN] = malloc(sizeof s->fav_syn), (*pat)[LIB_NAME_LEN] = malloc(sizeof s->fav_pat);
    if (!syn || !pat) { free(syn); free(pat); return; }
    for (int tries = 0; tries < 50; tries++) {
        int a = __atomic_load_n(&s->fav_seq, __ATOMIC_ACQUIRE);
        if (a & 1) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); continue; }
        memcpy(syn, s->fav_syn, sizeof s->fav_syn);
        memcpy(pat, s->fav_pat, sizeof s->fav_pat);
        if (__atomic_load_n(&s->fav_seq, __ATOMIC_ACQUIRE) == a) break;
    }
    char path[300], tmp[310];
    snprintf(path, sizeof path, "%s/favourites.json", s->root);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(syn); free(pat); return; }
    fprintf(f, "{\"favourites\":[\n");
    for (int i = 0; i < N_FAVS; i++) {
        char es[2 * LIB_NAME_LEN + 2], ep[2 * LIB_NAME_LEN + 2];
        json_esc(es, sizeof es, syn[i][0] ? syn[i] : "");
        json_esc(ep, sizeof ep, syn[i][0] ? pat[i] : "");
        fprintf(f, "  {\"slot\":%d,\"synth\":\"%s\",\"patch\":\"%s\"}%s\n", i + 1, es, ep, i < N_FAVS - 1 ? "," : "");
    }
    fprintf(f, "]}\n");
    int ok = fflush(f) == 0;
    ok &= fclose(f) == 0;
    if (ok) rename(tmp, path); else remove(tmp);
    free(syn);
    free(pat);
}

static void favs_init(inst_t *s) {
    memset(s->fav_syn, 0, sizeof s->fav_syn);
    memset(s->fav_pat, 0, sizeof s->fav_pat);
    s->cur_fav = 0;
}

/* ── Load requests (any thread; lock-free) ───────────────────────────────── */

static void request_load(inst_t *s, int force) {
    const lib_synth_t *sy = cur_syn(s);
    if (!sy || !sy->n_patches) return;
    int pi = cur_patch_idx(s);
    int key = (s->cur_synth << 8) | pi;
    if (!force && key == s->last_req) return;
    s->last_req = key;
    int apply = !s->restoring;      /* patch defaults on live changes only */
    __atomic_store_n(&s->req_packed, (s->cur_synth << 16) | (pi << 1) | apply, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->req_gen, 1, __ATOMIC_RELEASE);
    sem_post(&s->sem);
}

static void request_rescan(inst_t *s) {
    __atomic_store_n(&s->req_rescan, 1, __ATOMIC_RELEASE);
    sem_post(&s->sem);
}

/* ── Worker thread ───────────────────────────────────────────────────────── */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static size_t cache_budget(const inst_t *s) {
    static const size_t MB = 1024 * 1024;
    switch (__atomic_load_n(&s->cache_sel, __ATOMIC_RELAXED)) {
    case 1:  return 128 * MB;
    case 2:  return 256 * MB;
    case 3:  return 384 * MB;
    default: return 0;
    }
}

static int in_use(const inst_t *s, const patch_t *p) {
    return p == s->cur || p == __atomic_load_n(&s->prev, __ATOMIC_ACQUIRE) || p == s->pending;
}

/* Under mu: unlink LRU entries not in use until `need` more bytes fit the
 * budget (the incoming patch counts against it). Returns the unlinked patches
 * in out[] so the caller frees them after unlocking. */
static int cache_evict(inst_t *s, size_t need, const patch_t *keep, patch_t **out) {
    size_t budget = cache_budget(s), total = 0;
    int nout = 0, used = 0;
    for (int i = 0; i < CACHE_MAX; i++) if (s->cache[i].p) { total += s->cache[i].p->bytes; used++; }
    for (;;) {
        int over = total + need > budget || used >= CACHE_MAX;
        if (!over) break;
        int victim = -1;
        for (int i = 0; i < CACHE_MAX; i++) {
            centry_t *e = &s->cache[i];
            if (!e->p || e->p == keep || in_use(s, e->p)) continue;
            if (victim < 0 || e->lru < s->cache[victim].lru) victim = i;
        }
        if (victim < 0) break;
        total -= s->cache[victim].p->bytes;
        used--;
        out[nout++] = s->cache[victim].p;
        s->cache[victim].p = NULL;
    }
    return nout;
}

static void worker_free_retired(inst_t *s, int all) {
    double t = now_s();
    lib_t *dead[N_RETIRED];
    int nd = 0;
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < N_RETIRED; i++) {
        if (!s->retired[i]) continue;
        if (s->retired_t[i] == 0) s->retired_t[i] = t;
        /* Grace period: get_param on other threads may still read the old index. */
        if (all || t - s->retired_t[i] > 2.0) { dead[nd++] = s->retired[i]; s->retired[i] = NULL; }
    }
    pthread_mutex_unlock(&s->mu);
    for (int i = 0; i < nd; i++) free(dead[i]);
}

/* Worker only: write the idle buffer, then flip, so readers never see a torn string. */
static void set_err(inst_t *s, const char *fmt, const char *a, const char *b) {
    int next = !__atomic_load_n(&s->err_idx, __ATOMIC_RELAXED);
    snprintf(s->err[next], sizeof s->err[next], fmt, a, b);
    __atomic_store_n(&s->err_idx, next, __ATOMIC_RELEASE);
}

static void worker_load(inst_t *s, int gen) {
    int packed = __atomic_load_n(&s->req_packed, __ATOMIC_RELAXED);
    int si = packed >> 16, pi = (packed >> 1) & 0x7FFF, apply = packed & 1;
    const lib_t *lib = __atomic_load_n(&s->lib, __ATOMIC_ACQUIRE);   /* retired libs outlive this call (2 s grace) */
    if (!lib || si >= lib->n_synths || pi >= lib->synths[si].n_patches) return;
    const lib_synth_t *sy = &lib->synths[si];
    const lib_patch_t *lp = &sy->patches[pi];

    char key[sizeof s->cache[0].key], dir[640];
    snprintf(key, sizeof key, "%s/%s", sy->dir, lp->dir);
    snprintf(dir, sizeof dir, "%s/library/%s", s->root, key);
    float gain_db = lp->gain_db;
    size_t est = lp->bytes > 0 ? (size_t)lp->bytes : 0;

    patch_t *p = NULL, *dead[CACHE_MAX];
    int nd = 0;
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < CACHE_MAX; i++)
        if (s->cache[i].p && !strcmp(s->cache[i].key, key)) { p = s->cache[i].p; s->cache[i].lru = ++s->lru_clock; break; }
    nd = cache_evict(s, p ? 0 : est, p, dead);    /* also trims after a smaller Cache setting */
    pthread_mutex_unlock(&s->mu);
    for (int i = 0; i < nd; i++) patch_free(dead[i]);

    if (!p) {
        p = patch_load(dir, gain_db);
        if (!p) { set_err(s, "Out of memory loading %s", lp->dir, ""); return; }
        set_err(s, p->err[0] ? "%s: %s" : "", lp->dir, p->err);
        pthread_mutex_lock(&s->mu);
        nd = cache_evict(s, p->bytes, NULL, dead);   /* real size, may differ from the estimate */
        int slot = -1;
        for (int i = 0; i < CACHE_MAX && slot < 0; i++) if (!s->cache[i].p) slot = i;
        if (slot >= 0) {
            s->cache[slot].p = p;
            snprintf(s->cache[slot].key, sizeof s->cache[slot].key, "%s", key);
            s->cache[slot].lru = ++s->lru_clock;
        }
        pthread_mutex_unlock(&s->mu);
        for (int i = 0; i < nd; i++) patch_free(dead[i]);
        if (slot < 0) { patch_free(p); set_err(s, "Cache full", "", ""); return; }
    } else {
        set_err(s, "", "", "");
    }

    /* A newer request supersedes this one: keep it cached, do not publish. */
    if (__atomic_load_n(&s->req_gen, __ATOMIC_ACQUIRE) != gen) return;
    pthread_mutex_lock(&s->mu);
    s->pending = p;
    s->pending_gen = gen;
    s->pending_apply = apply;
    __atomic_store_n(&s->has_pending, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->mu);
}

static void *worker_main(void *arg) {
    inst_t *s = (inst_t *)arg;
#ifdef __linux__
    cpu_set_t cs;                     /* keep core 3 for the audio callback */
    CPU_ZERO(&cs);
    for (int c = 0; c < 3; c++) CPU_SET(c, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof cs, &cs);
#endif
    int done_gen = 0;
    while (!__atomic_load_n(&s->quit, __ATOMIC_ACQUIRE)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 250 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (sem_timedwait(&s->sem, &ts) == -1 && errno == EINTR) {}
        if (__atomic_load_n(&s->quit, __ATOMIC_ACQUIRE)) break;

        if (__atomic_exchange_n(&s->req_rescan, 0, __ATOMIC_ACQ_REL)) {
            lib_t *nl = lib_load(s->root);
            if (nl) {
                pthread_mutex_lock(&s->mu);
                lib_t *old = s->pending_lib;   /* never published: free it */
                s->pending_lib = nl;
                __atomic_store_n(&s->has_pending, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&s->mu);
                free(old);
            }
        }
        worker_free_retired(s, 0);
        if (__atomic_exchange_n(&s->fav_dirty, 0, __ATOMIC_ACQ_REL)) favs_save(s);

        int gen = __atomic_load_n(&s->req_gen, __ATOMIC_ACQUIRE);
        if (gen != done_gen) {
            worker_load(s, gen);
            done_gen = gen;
            __atomic_store_n(&s->worker_gen, gen, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

static void *create_instance(const char *module_dir, const char *json_defaults) {
    inst_t *s = calloc(1, sizeof(inst_t));
    if (!s) return NULL;
    for (int i = 0; i < P_COUNT; i++) s->val[i] = PARAMS[i].def;
    const char *root = getenv("SAMPLESYNTH_ROOT");
    snprintf(s->root, sizeof s->root, "%s", (root && *root) ? root : DEFAULT_ROOT);
    s->last_req = -1;
    s->cache_sel = (int)s->val[P_CACHE];
    s->vol_sm = s->val[P_VOLUME];
    s->fmode_cur = s->fmode_old = (int)s->val[P_FMODE];
    s->hmode_cur = s->hmode_old = (int)s->val[P_HPMODE];
    for (int k = 0; k < MAX_VOICES; k++)
        for (int sl = 0; sl < 2; sl++)
            for (int c = 0; c < 2; c++) s->voices[k].fs[sl][c].comb = s->voices[k].comb[sl][c];
    favs_init(s);
    arp_init(&s->arp);
    s->last_note = -1;

    s->lib = lib_load(s->root);          /* loader thread: file I/O is fine here */
    favs_load(s);
    fav_relabel_all(s);
    pthread_mutex_init(&s->mu, NULL);
    sem_init(&s->sem, 0, 0);
    s->th_ok = pthread_create(&s->th, NULL, worker_main, s) == 0;
    request_load(s, 1);                  /* first patch of the first synth */
    return s;
}

static void destroy_instance(void *instance) {
    inst_t *s = (inst_t *)instance;
    if (!s) return;
    __atomic_store_n(&s->quit, 1, __ATOMIC_RELEASE);
    sem_post(&s->sem);
    if (s->th_ok) pthread_join(s->th, NULL);
    if (__atomic_exchange_n(&s->fav_dirty, 0, __ATOMIC_ACQ_REL)) favs_save(s);   /* final flush */
    worker_free_retired(s, 1);
    for (int i = 0; i < CACHE_MAX; i++) patch_free(s->cache[i].p);   /* includes cur/prev/pending */
    free(s->pending_lib);
    free(s->lib);
    sem_destroy(&s->sem);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

/* ── MIDI ────────────────────────────────────────────────────────────────── */

static void voice_kill(voice_t *v) {
    if (v->stage != ENV_OFF) v->killing = 1;
}

/* CPU voice cap: each voice costs its sample read plus its filter per channel
 * (measured on the Move, filter.h cost). The heavy circuit models steal the
 * oldest voice before the synth's share of the block is used up. */
#define CPU_VOICE_US   13.5f     /* sample read + envelope, per voice per 128-frame block */
#define CPU_BUDGET_US  1300.0f   /* the synth's share of the 2902 us block */

#define CPU_FENV_US    6.0f      /* Env Amount on: both filters' coefficients every 16 samples, per voice */

/* The HP filter runs unless its mode is Off, or it would sit at 20 Hz
 * (cutoff knob at 0 and no envelope lifting it). */
static int hp_active(const inst_t *s, int mode) {
    return mode > 0 && (s->val[P_HPCUT] > 0.0f || s->val[P_FENVAMT] > 0.0f);
}

/* Per channel: main filter + HP filter (the heavier of old/new while crossfading). */
static float mode_cost(const inst_t *s) {
    int fm = (int)s->val[P_FMODE];
    if (fm < 0 || fm >= N_FMODES) fm = s->fmode_cur;
    float c = FMODES[fm].cost;
    if (s->fxf > 0 && FMODES[s->fmode_old].cost > c) c = FMODES[s->fmode_old].cost;
    int hm = (int)s->val[P_HPMODE];
    if (hm < 0 || hm >= N_HPMODES) hm = s->hmode_cur;
    float h = hp_active(s, hm) ? FMODES[HP_FM[hm]].cost : 0.0f;
    if (s->hxf > 0 && hp_active(s, s->hmode_old) && FMODES[HP_FM[s->hmode_old]].cost > h) h = FMODES[HP_FM[s->hmode_old]].cost;
    return c + h;
}

static float voice_cost(const inst_t *s, float mc, int nch) {
    float e = fabsf(s->val[P_FENVAMT]) > 1e-4f ? CPU_FENV_US : 0.0f;
    return CPU_VOICE_US + e + (float)nch * mc;
}

/* Fade out the oldest voices until the held ones fit the budget plus `need`
 * (and fewer than `limit` remain when one is about to be added). */
static void cpu_cap(inst_t *s, float need, int limit) {
    float mc = mode_cost(s);
    for (;;) {
        int active = 0;
        float load = 0.0f;
        voice_t *oldest = NULL;
        for (int i = 0; i < MAX_VOICES; i++) {
            voice_t *v = &s->voices[i];
            if (v->stage == ENV_OFF || v->killing) continue;
            active++;
            load += voice_cost(s, mc, v->z->ch);
            if (!oldest || v->age < oldest->age) oldest = v;
        }
        if (!oldest || (active < limit && load + need <= CPU_BUDGET_US)) return;
        voice_kill(oldest);                                /* steal with a fade */
    }
}

static voice_t *alloc_voice(inst_t *s, int nch) {
    cpu_cap(s, voice_cost(s, mode_cost(s), nch), (int)s->val[P_VOICES]);
    for (int i = 0; i < MAX_VOICES; i++)
        if (s->voices[i].stage == ENV_OFF) return &s->voices[i];
    voice_t *v = NULL;                                     /* all 32 busy fading */
    for (int i = 0; i < MAX_VOICES; i++)
        if (!v || s->voices[i].age < v->age) v = &s->voices[i];
    return v;
}

static void note_off(inst_t *s, int note);

/* tag 0 = played live (a retrigger releases the same key); arp notes carry
 * their own tag and start `delay` frames into the block. */
static void note_on_at(inst_t *s, int note, int vel, int delay, uint32_t tag) {
    const patch_t *p = s->cur;
    if (!p || !p->n_zones) return;
    int n = note;
    if (n < 0 || n > 127) return;
    const zone_t *z = patch_find_zone(p, n, vel);
    if (!z) return;

    if (!tag) note_off(s, note);                           /* retrigger: release the old one */
    voice_t *v = alloc_voice(s, z->ch);
    if (!v) return;

    float va = s->val[P_VELAMP], vn = vel / 127.0f;
    v->g = ((1.0f - va) + va * vn * vn) * z->gain * p->gain_lin * (1.0f / 32768.0f);
    if (z->ch == 1) {                                      /* constant power, unity at centre */
        float th = (z->pan + 1.0f) * 0.78539816f;
        v->pl = cosf(th) * 1.41421356f;
        v->pr = sinf(th) * 1.41421356f;
    } else {                                               /* balance */
        v->pl = z->pan > 0 ? 1.0f - z->pan : 1.0f;
        v->pr = z->pan < 0 ? 1.0f + z->pan : 1.0f;
    }
    v->n = n;
    v->vn = vn;
    v->fc_init = 0;
    v->vac = 0.0f;
    int comb = FMODES[s->fmode_cur].eng == FE_BBD || FMODES[s->fmode_old].eng == FE_BBD;
    for (int sl = 0; sl < 2; sl++)
        for (int c = 0; c < 2; c++) { flt_reset(&v->fs[sl][c], comb); flt_reset(&v->hs[sl][c], 0); }
    v->fstage = ENV_A;
    v->fenv = 0.0f;
    v->pg = 1.0f - s->val[P_ATVOL] * (1.0f - s->chan_at);   /* refined per block from the key's pressure */
    v->drv = -1.0f;
    v->pp = p;
    v->z = z;
    v->note = note;
    v->ip = 0;
    v->fr = 0.0f;
    v->inc = powf(2.0f, ((float)(n - z->root) + z->tune_cents * 0.01f) / 12.0f) * (float)z->sr / SR;
    v->looping = z->loop_mode != LOOP_NONE;
    v->env = 0.0f;
    v->kill = 1.0f;
    v->killing = 0;
    v->stage = ENV_A;
    v->age = ++s->age_counter;
    v->tag = tag;
    v->delay = delay;
    v->rel_at = -1;
    v->at = 0.0f;
    /* Glide: from the last note played, over Glide seconds (constant time). */
    float gt = s->val[P_GLIDE];
    v->gl = 0.0f; v->gl_step = 0.0f;
    if (gt > 0.001f && s->last_note >= 0 && s->last_note != n) {
        v->gl = (float)(s->last_note - n);
        v->gl_step = fabsf(v->gl) / (gt * SR);
    }
    s->last_note = n;
}

static void note_on(inst_t *s, int note, int vel) { note_on_at(s, note, vel, 0, 0); }

static void voice_release(voice_t *v) {
    if (v->stage == ENV_OFF || v->stage == ENV_R) return;
    v->stage = ENV_R;
    v->fstage = ENV_R;
    if (v->z && v->z->loop_mode == LOOP_SUSTAIN) v->looping = 0;   /* play the tail */
}

static void note_off(inst_t *s, int note) {
    for (int i = 0; i < MAX_VOICES; i++) {
        voice_t *v = &s->voices[i];
        if (v->note == note && !v->tag) voice_release(v);
    }
}

/* Arp note-off: the voice with this tag releases `off` frames into the block. */
static void release_tag(inst_t *s, uint32_t tag, int off) {
    for (int i = 0; i < MAX_VOICES; i++) {
        voice_t *v = &s->voices[i];
        if (v->tag != tag || v->stage == ENV_OFF || v->stage == ENV_R) continue;
        if (off <= 0 && v->delay <= 0) voice_release(v);
        else v->rel_at = off;
    }
}

static void all_release(inst_t *s) {
    for (int i = 0; i < MAX_VOICES; i++) voice_release(&s->voices[i]);
}

static void live_release(inst_t *s) {                      /* voices played directly (not the arp) */
    for (int i = 0; i < MAX_VOICES; i++) if (!s->voices[i].tag) voice_release(&s->voices[i]);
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

    int arp = (int)s->val[P_ARP], latch = arp == 2;
    if (st == 0x90 && d2 > 0) {                 /* keys always reach the arp, so it can start mid-chord */
        arp_key(&s->arp, d1, d2, latch);
        if (!arp) note_on(s, d1, d2);
    } else if (st == 0x80 || (st == 0x90 && !d2)) {
        s->key_at[d1 & 127] = 0.0f;
        arp_key(&s->arp, d1, 0, latch);
        if (!arp) note_off(s, d1);
    } else if (st == 0xE0) {
        int bend = ((int)d2 << 7) | d1;
        s->bend_st = (bend - 8192) / 8192.0f * s->val[P_BEND];
    } else if (st == 0xB0 && d1 == 1) {         /* mod wheel (Mod page: cutoff, vibrato) */
        s->mod = d2 / 127.0f;
    } else if (st == 0xD0) {                    /* channel pressure: every voice (Mod page) */
        s->chan_at = d1 / 127.0f;
    } else if (st == 0xA0) {                    /* poly aftertouch (Move pads): that key's voice */
        s->key_at[d1 & 127] = d2 / 127.0f;
        for (int i = 0; i < MAX_VOICES; i++)
            if (s->voices[i].note == d1 && s->voices[i].stage != ENV_OFF && !s->voices[i].tag) s->voices[i].at = d2 / 127.0f;
    } else if (st == 0xB0 && (d1 == 120 || d1 == 123)) {
        arp_clear(&s->arp);
        memset(s->key_at, 0, sizeof s->key_at);
        all_release(s);
    }
}

/* ── Parameters ──────────────────────────────────────────────────────────── */

static void fire_trigger(inst_t *s, int p) {
    if (p == P_RESCAN) { request_rescan(s); return; }
    int c = s->cur_fav;
    if (p == P_ADD_FAV) {                       /* the playing patch, into the first empty slot */
        const lib_synth_t *sy = cur_syn(s);
        if (!sy || !sy->n_patches) return;
        const char *pd = sy->patches[cur_patch_idx(s)].dir;
        int slot = -1;
        for (int i = 0; i < N_FAVS && slot < 0; i++)
            if (!strcmp(s->fav_syn[i], sy->dir) && !strcmp(s->fav_pat[i], pd)) { s->cur_fav = i; return; }
        for (int i = 0; i < N_FAVS && slot < 0; i++) if (!s->fav_syn[i][0]) slot = i;
        if (slot < 0) return;                   /* all 32 used */
        fav_begin(s);
        snprintf(s->fav_syn[slot], LIB_NAME_LEN, "%s", sy->dir);
        snprintf(s->fav_pat[slot], LIB_NAME_LEN, "%s", pd);
        fav_end(s);
        fav_relabel(s, slot);
        s->cur_fav = slot;
    } else if (p == P_FAV_REMOVE) {             /* the selected slot; later ones move up */
        if (!s->fav_syn[c][0]) return;
        fav_begin(s);
        for (int i = c; i < N_FAVS - 1; i++) {
            memcpy(s->fav_syn[i], s->fav_syn[i + 1], LIB_NAME_LEN);
            memcpy(s->fav_pat[i], s->fav_pat[i + 1], LIB_NAME_LEN);
        }
        s->fav_syn[N_FAVS - 1][0] = 0;
        s->fav_pat[N_FAVS - 1][0] = 0;
        fav_end(s);
        fav_relabel_all(s);
    } else if (p == P_FAV_UP || p == P_FAV_DOWN) {
        int o = p == P_FAV_UP ? c - 1 : c + 1;
        if (o < 0 || o >= N_FAVS || !s->fav_syn[c][0]) return;
        char ts[LIB_NAME_LEN], tp[LIB_NAME_LEN];
        fav_begin(s);
        memcpy(ts, s->fav_syn[c], LIB_NAME_LEN); memcpy(tp, s->fav_pat[c], LIB_NAME_LEN);
        memcpy(s->fav_syn[c], s->fav_syn[o], LIB_NAME_LEN); memcpy(s->fav_pat[c], s->fav_pat[o], LIB_NAME_LEN);
        memcpy(s->fav_syn[o], ts, LIB_NAME_LEN); memcpy(s->fav_pat[o], tp, LIB_NAME_LEN);
        fav_end(s);
        fav_relabel(s, c);
        fav_relabel(s, o);
        s->cur_fav = o;                         /* the selection follows the moved favourite */
    }
}

/* Envelope preset -> A/D/S/R. "Patch" reads the playing patch's <global>. */
static void apply_env(inst_t *s) {
    int e = (int)s->val[P_ENVPRE];
    if (e == ENV_CUSTOM) return;
    const envdef_t *d = &ENVS[e];
    s->val[P_ATTACK] = d->a; s->val[P_DECAY] = d->d; s->val[P_SUSTAIN] = d->s; s->val[P_RELEASE] = d->r;
    const patch_t *p = s->cur;
    if (e != ENV_PATCH || !p) return;
    if (p->amp_attack >= 0)  s->val[P_ATTACK]  = clampf(p->amp_attack, 0, 5);
    if (p->amp_decay >= 0)   s->val[P_DECAY]   = clampf(p->amp_decay, 0, 5);
    if (p->amp_sustain >= 0) s->val[P_SUSTAIN] = clampf(p->amp_sustain, 0, 1);
    if (p->amp_release >= 0) s->val[P_RELEASE] = clampf(p->amp_release, 0, 10);
}

static void set_one(inst_t *s, int p, const char *val) {
    const pdef_t *d = &PARAMS[p];
    int idx;
    float f;
    switch (d->type) {
    case PT_FLOAT:
        f = clampf((float)atof(val), d->min, d->max);
        /* Turning an envelope knob by hand leaves the preset: show Custom. */
        if (!s->restoring && p >= P_ATTACK && p <= P_RELEASE && fabsf(f - s->val[p]) > 1e-6f)
            s->val[P_ENVPRE] = (float)ENV_CUSTOM;
        s->val[p] = f;
        break;
    case PT_INT:
        s->val[p] = clampf((float)atoi(val), d->min, d->max);
        break;
    case PT_ENUM:
        idx = match_opt(val, d->opts, d->nopts);
        if (idx < 0) idx = parse_index(val);
        if (idx >= 0 && idx < d->nopts) s->val[p] = (float)idx;
        if (p == P_CACHE) __atomic_store_n(&s->cache_sel, (int)s->val[p], __ATOMIC_RELAXED);
        if (p == P_ENVPRE && idx >= 0 && !s->restoring) apply_env(s);
        break;
    case PT_DYN:
        idx = dyn_find(s, p, val);
        if (idx < 0) break;
        if (!s->restoring) s->missing[0] = 0;
        if (p == P_SYNTH) {
            if (!s->lib || idx >= s->lib->n_synths || idx == s->cur_synth) break;
            s->cur_synth = idx;           /* the patch list follows; remembered patch per synth */
            request_load(s, 0);
        } else if (p == P_PATCH) {
            if (!cur_syn(s)) break;
            s->synth_patch[s->cur_synth] = idx;
            request_load(s, 0);
        } else {
            s->cur_fav = idx;             /* turning Fav loads that favourite */
            int si = synth_by_dir(s->lib, s->fav_syn[idx]);
            int pi = si >= 0 ? patch_by_dir(&s->lib->synths[si], s->fav_pat[idx]) : -1;
            if (pi < 0) break;
            s->cur_synth = si;
            s->synth_patch[si] = pi;
            request_load(s, 0);
        }
        break;
    case PT_TRIG:
        fire_trigger(s, p);
        break;
    }
}

/* Whitespace/newline-tolerant extractor for "key": "value" (host pretty-prints). */
static int st_get(const char *j, const char *k, char *out, int n) {
    char q[72];
    int ql = snprintf(q, sizeof q, "\"%s\"", k);
    const char *p = j;
    for (;;) {                        /* skip matches that are values (a patch named like a key) */
        p = strstr(p, q);
        if (!p) return 0;
        p += ql;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == ':') break;
    }
    p++;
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
        /* Plain params first (the restored envelope wins over patch defaults),
         * then synth before patch: the patch list depends on the synth. */
        s->restoring = 1;
        for (int i = 0; i < P_COUNT; i++) {
            if (i == P_SYNTH || i == P_PATCH || i == P_FAV || PARAMS[i].type == PT_TRIG) continue;
            if (st_get(val, PARAMS[i].key, v, sizeof v)) set_one(s, i, v);
        }
        /* A saved synth or patch missing from the library: first patch of the
         * same synth, else the first synth; get_error says what was missing. */
        s->missing[0] = 0;
        if (st_get(val, "synth", v, sizeof v)) {
            if (dyn_find(s, P_SYNTH, v) >= 0) set_one(s, P_SYNTH, v);
            else if (s->lib && s->lib->n_synths) {
                snprintf(s->missing, sizeof s->missing, "Missing: %s", v);
                s->cur_synth = 0;
                s->synth_patch[0] = 0;
            }
        }
        if (st_get(val, "patch", v, sizeof v) && !s->missing[0]) {
            if (dyn_find(s, P_PATCH, v) >= 0) set_one(s, P_PATCH, v);
            else if (cur_syn(s)) {
                snprintf(s->missing, sizeof s->missing, "Missing: %s", v);
                s->synth_patch[s->cur_synth] = 0;
            }
        }
        request_load(s, 1);               /* supersede any earlier request, no defaults */
        s->restoring = 0;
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
    case PT_DYN:   return snprintf(buf, len, "%s", dyn_name(s, p, dyn_cur(s, p)));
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
    char esc[NAME_LEN * 2 + 8];
    n = append(buf, len, n, "%s", ",\"options\":[");
    for (int i = 0; i < cnt && n >= 0; i++) {
        json_esc(esc, sizeof esc, opts[i]);
        n = append(buf, len, n, i ? ",\"%s\"" : "\"%s\"", esc);
    }
    return append(buf, len, n, "%s", "]");
}

/* Schwung graphics: each set of four envelope knobs draws one ADSR curve
 * (Envelopes page: amp on 1-4, filter on 5-8); Cutoff + Resonance draw the
 * filter response and read Filter Mode for its shape without covering that
 * knob (span:false), and the HP knobs draw their own. */
static const char *viz_of(int p) {
    switch (p) {
    case P_ATTACK:  return "{\"group\":\"amp\",\"role\":\"attack\"}";
    case P_DECAY:   return "{\"group\":\"amp\",\"role\":\"decay\"}";
    case P_SUSTAIN: return "{\"group\":\"amp\",\"role\":\"sustain\"}";
    case P_RELEASE: return "{\"group\":\"amp\",\"role\":\"release\"}";
    case P_CUTOFF:  return "{\"group\":\"flt\",\"role\":\"cutoff\"}";
    case P_RESO:    return "{\"group\":\"flt\",\"role\":\"resonance\"}";
    case P_FMODE:   return "{\"group\":\"flt\",\"role\":\"mode\",\"span\":false}";
    case P_FATTACK: return "{\"group\":\"fenv\",\"role\":\"attack\"}";
    case P_FDECAY:  return "{\"group\":\"fenv\",\"role\":\"decay\"}";
    case P_FSUSTAIN:return "{\"group\":\"fenv\",\"role\":\"sustain\"}";
    case P_FRELEASE:return "{\"group\":\"fenv\",\"role\":\"release\"}";
    case P_HPCUT:   return "{\"group\":\"hpf\",\"role\":\"cutoff\"}";
    case P_HPRESO:  return "{\"group\":\"hpf\",\"role\":\"resonance\"}";
    case P_HPMODE:  return "{\"group\":\"hpf\",\"role\":\"mode\",\"span\":false}";
    case P_VOLUME:  return "{\"kind\":\"fader\"}";
    default:        return NULL;
    }
}

static int build_chain_params(inst_t *s, char *buf, int len) {
    int n = append(buf, len, 0, "%s", "[");
    char tmp[160];
    const char *dyn_opts[LIB_MAX_PATCHES > LIB_MAX_SYNTHS ? LIB_MAX_PATCHES : LIB_MAX_SYNTHS];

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
        const char *viz = viz_of(p);
        if (viz) n = append(buf, len, n, ",\"viz\":%s", viz);
        n = append(buf, len, n, "%s", "}");
    }
    n = append(buf, len, n, "%s", "]");
    return n;
}

#define KN(a,b,c,d,e,f,g,h) "[\"" a "\",\"" b "\",\"" c "\",\"" d "\",\"" e "\",\"" f "\",\"" g "\",\"" h "\"]"
#define K_PATCH    KN("synth","patch","cutoff","reso","env_preset","attack","release","volume")
#define K_FILTERS  KN("cutoff","reso","drive","flt_mode","hp_cutoff","hp_reso","flt_env","hp_mode")
#define K_ENVS     KN("attack","decay","sustain","release","fenv_attack","fenv_decay","fenv_sustain","fenv_release")
#define K_MOD      KN("at_cutoff","at_reso","at_drive","at_volume","at_vibrato","mw_cutoff","mw_vibrato","vib_rate")
#define K_ARP      KN("arp","arp_mode","arp_rate","arp_oct","arp_gate","arp_swing","arp_ratchet","arp_mutate")
#define K_PLAY     KN("glide","bend","vel_amp","vel_cutoff","keytrack","voices","arp_octmode","arp_vel")
#define K_SETTINGS KN("midi_ch","fav","add_fav","fav_remove","fav_up","fav_down","rescan","cache")
#define LEVEL(id,k) "\"" id "\":{\"name\":\"" id "\",\"label\":\"" id "\",\"knobs\":" k ",\"params\":" k "}"
#define LINK(id)    "{\"level\":\"" id "\",\"label\":\"" id "\"}"

static const char *UI_HIERARCHY =
    "{\"modes\":null,\"pad_layout\":\"chromatic\",\"levels\":{"
    "\"root\":{\"name\":\"SampleSynth\",\"knobs\":" K_PATCH ","
      "\"params\":[" LINK("Patch") "," LINK("Filters") "," LINK("Envelopes") "," LINK("Arp") ","
                      LINK("Mod") "," LINK("Play") "," LINK("Settings") "]},"
    LEVEL("Patch", K_PATCH) "," LEVEL("Filters", K_FILTERS) "," LEVEL("Envelopes", K_ENVS) ","
    LEVEL("Arp", K_ARP) "," LEVEL("Mod", K_MOD) "," LEVEL("Play", K_PLAY) "," LEVEL("Settings", K_SETTINGS)
    "}}";

/* A patch request the worker has not finished, or a result not yet adopted. */
static int load_busy(inst_t *s) {
    return __atomic_load_n(&s->req_gen, __ATOMIC_ACQUIRE) != __atomic_load_n(&s->worker_gen, __ATOMIC_ACQUIRE)
        || __atomic_load_n(&s->has_pending, __ATOMIC_ACQUIRE);
}

/* ~0.5 s: the host polls is_loading every 8 UI ticks (~190 ms), so a list
 * change must stay visible for at least two polls to make a 1 -> 0 edge. */
#define UI_HOLD  ((int)(0.5f * SR / 128.0f))

static int get_param(void *instance, const char *key, char *buf, int buf_len) {
    inst_t *s = (inst_t *)instance;
    if (!s || !key || !buf || buf_len <= 0) return -1;

    if (strcmp(key, "name") == 0) return snprintf(buf, buf_len, "SampleSynth");

    /* Read-only: "loading" until the latest patch request is playing (or failed). */
    if (strcmp(key, "status") == 0)
        return snprintf(buf, buf_len, "%s", load_busy(s) ? "loading" : "ready");

    /* The host caches enum options and only re-reads chain_params on this
     * key's 1 -> 0 edge. The Patch and Fav lists change under it (Synth turn,
     * Fav edits, Rescan), so report "1" while a patch loads and for UI_HOLD
     * blocks after any list change; a stale list would make the Patch knob
     * send the old synth's names and the patch would never change. */
    if (strcmp(key, "is_loading") == 0)
        return snprintf(buf, buf_len, "%d", (load_busy(s) || __atomic_load_n(&s->ui_hold, __ATOMIC_RELAXED) > 0) ? 1 : 0);

    if (strcmp(key, "ui_hierarchy") == 0) {
        int n = (int)strlen(UI_HIERARCHY);
        if (n >= buf_len) return -1;
        memcpy(buf, UI_HIERARCHY, n + 1);
        return n;
    }

    if (strcmp(key, "chain_params") == 0) return build_chain_params(s, buf, buf_len);

    if (strcmp(key, "state") == 0) {
        int n = append(buf, buf_len, 0, "%s", "{");
        char v[NAME_LEN + 8], esc[NAME_LEN * 2 + 8];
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

/* 4-point, 3rd-order Hermite (x-form). */
static inline float hermite(float xm1, float x0, float x1, float x2, float t) {
    float c = (x1 - xm1) * 0.5f;
    float v = x0 - x1;
    float w = c + v;
    float a = w + v + (x2 - x0) * 0.5f;
    float b = w + a;
    return ((a * t - b) * t + c) * t + x0;
}

/* Sample at frame idx, channel c. While looping, reads past the loop end wrap
 * to the loop start, so interpolation is seamless across the seam. */
static inline float fetch(const zone_t *z, int idx, int c, int looping) {
    if (looping && idx >= z->loop_end) idx -= z->loop_end - z->loop_start;
    if ((unsigned)idx >= (unsigned)z->frames) return 0.0f;
    return (float)z->data[idx * z->ch + c];
}

static inline float interp(const zone_t *z, int ip, float fr, int c, int looping) {
    return hermite(fetch(z, ip - 1, c, looping), fetch(z, ip, c, looping),
                   fetch(z, ip + 1, c, looping), fetch(z, ip + 2, c, looping), fr);
}

/* One channel at the voice position, with the loop crossfade: over the last
 * `xfade` frames before loop_end, fade towards the audio that precedes
 * loop_start, which is where playback continues after the wrap. */
static inline float read_ch(const zone_t *z, int ip, float fr, int c, int looping) {
    float y = interp(z, ip, fr, c, looping);
    if (looping && z->xfade > 0) {
        int xs = z->loop_end - z->xfade;
        if (ip >= xs) {
            float t = ((float)(ip - xs) + fr) / (float)z->xfade;
            float y2 = interp(z, ip - (z->loop_end - z->loop_start), fr, c, 0);
            y += (y2 - y) * t;
        }
    }
    return y;
}

/* Transparent below 0.8, soft knee to 1.0 above (keeps single notes clean). */
static inline float softclip(float x) {
    float a = fabsf(x);
    if (a <= 0.8f) return x;
    float y = 0.8f + 0.2f * tanhf((a - 0.8f) * 5.0f);
    return x < 0 ? -y : y;
}

/* Live patch change: the patch's own vel>amp and bend range from its <global>,
 * and its envelope while Envelope = Patch. Never on state restore. */
static void apply_patch_defaults(inst_t *s, const patch_t *p) {
    if (p->amp_veltrack >= 0) s->val[P_VELAMP] = clampf(p->amp_veltrack, 0, 1);
    if (p->bend >= 0)         s->val[P_BEND]   = clampf((float)p->bend, 0, 12);
    if ((int)s->val[P_ENVPRE] == ENV_PATCH) apply_env(s);
}

/* Find a synth/patch of the old index in the new one, by folder name. */
static void remap_library(inst_t *s, const lib_t *old, const lib_t *nl) {
    int keep[LIB_MAX_SYNTHS];
    int cur = 0;
    for (int j = 0; j < nl->n_synths; j++) {
        keep[j] = 0;
        if (!old) continue;
        for (int i = 0; i < old->n_synths; i++) {
            if (strcmp(old->synths[i].dir, nl->synths[j].dir)) continue;
            int op = s->synth_patch[i];
            if (op >= 0 && op < old->synths[i].n_patches)
                for (int k = 0; k < nl->synths[j].n_patches; k++)
                    if (!strcmp(nl->synths[j].patches[k].dir, old->synths[i].patches[op].dir)) { keep[j] = k; break; }
            if (i == s->cur_synth) cur = j;
            break;
        }
    }
    for (int j = 0; j < LIB_MAX_SYNTHS; j++) s->synth_patch[j] = j < nl->n_synths ? keep[j] : 0;
    s->cur_synth = cur;
    s->last_req = (cur << 8) | s->synth_patch[cur];   /* same patch: no reload */
}

/* Audio thread: adopt a published patch or library, never blocking. */
static void try_swap(inst_t *s) {
    if (!__atomic_load_n(&s->has_pending, __ATOMIC_ACQUIRE)) return;
    if (pthread_mutex_trylock(&s->mu) != 0) return;

    if (s->pending_lib) {
        int slot = -1;
        for (int i = 0; i < N_RETIRED && slot < 0; i++) if (!s->retired[i]) slot = i;
        if (slot >= 0) {
            lib_t *old = s->lib;
            remap_library(s, old, s->pending_lib);
            __atomic_store_n(&s->lib, s->pending_lib, __ATOMIC_RELEASE);
            s->pending_lib = NULL;
            s->retired[slot] = old;
            s->retired_t[slot] = 0;
            fav_relabel_all(s);
        }
    }

    patch_t *p = s->pending;
    if (p) {
        int apply = s->pending_apply && s->pending_gen == __atomic_load_n(&s->req_gen, __ATOMIC_ACQUIRE);
        if (p == s->cur) {
            s->pending = NULL;
        } else if (!s->prev) {
            for (int i = 0; i < MAX_VOICES; i++)          /* outgoing voices: 5 ms fade */
                if (s->voices[i].stage != ENV_OFF && s->voices[i].pp == s->cur) voice_kill(&s->voices[i]);
            __atomic_store_n(&s->prev, s->cur, __ATOMIC_RELEASE);
            s->cur = p;
            s->pending = NULL;
        } else {
            apply = 0;                                     /* wait for the previous swap's fade */
        }
        if (apply && p->n_zones && s->cur == p) apply_patch_defaults(s, p);
    }
    __atomic_store_n(&s->has_pending, s->pending || s->pending_lib, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->mu);
}

/* One voice's filter set for a block: main (current, old while crossfading)
 * and HP (current, old), with its pressure-adjusted resonance and drive. */
typedef struct {
    const fmode_t *mc, *mo, *hc, *ho;
    int   xf, hcur, hold;
    float reso, drive, hreso;
} fset_t;

static __attribute__((noinline)) void voice_coefs(const fset_t *f, float oct, float hoct,
                               fcoef_t *cc, fcoef_t *co, fcoef_t *hc, fcoef_t *ho) {
    float fc = exp2f(oct), pos = (oct - LOG2_20) * (1.0f / LOG2_1000);
    flt_coefs(f->mc, fc, f->reso, pos, f->drive, cc);
    if (f->xf) flt_coefs(f->mo, fc, f->reso, pos, f->drive, co);
    float hfc = exp2f(hoct), hpos = (hoct - LOG2_20) * (1.0f / LOG2_1000);
    if (f->hcur) flt_coefs(f->hc, hfc, f->hreso, hpos, 0.0f, hc);
    if (f->hold) flt_coefs(f->ho, hfc, f->hreso, hpos, 0.0f, ho);
}

/* HP stage: Off (or bypassed) passes through; a mode change crossfades. */
static __attribute__((noinline)) float hp_run(const fset_t *f, fstate_t *sc, fstate_t *so, const fcoef_t *hc, const fcoef_t *ho,
                           int xf, float w, float x) {
    float y = f->hcur ? flt_tick(f->hc, sc, hc, x) : x;
    if (xf) {
        float a = f->hold ? flt_tick(f->ho, so, ho, x) : x;
        y = a + (y - a) * w;
    }
    return y;
}

static void render_block(void *instance, int16_t *out_lr, int frames) {
    inst_t *s = (inst_t *)instance;
    if (!s) { memset(out_lr, 0, (size_t)frames * 4); return; }
    try_swap(s);
    {   /* option lists the host must re-read: see get_param("is_loading") */
        unsigned sig = (unsigned)(uintptr_t)s->lib * 2654435761u
                     ^ (unsigned)s->cur_synth * 40503u
                     ^ (unsigned)__atomic_load_n(&s->list_gen, __ATOMIC_RELAXED) * 97u;
        if (sig != s->ui_sig) { s->ui_sig = sig; __atomic_store_n(&s->ui_hold, UI_HOLD, __ATOMIC_RELAXED); }
        else if (s->ui_hold > 0) __atomic_store_n(&s->ui_hold, s->ui_hold - 1, __ATOMIC_RELAXED);
    }

    float a_ms = s->val[P_ATTACK] * 1000.0f;
    float a_inc = (a_ms < 0.05f) ? 1.0f : 1.0f / (a_ms * 0.001f * SR);
    float d_c = env_coef(s->val[P_DECAY] * 1000.0f);
    float r_c = env_coef(s->val[P_RELEASE] * 1000.0f);
    float sus = s->val[P_SUSTAIN];
    float fa_ms = s->val[P_FATTACK] * 1000.0f;
    float fa_inc = (fa_ms < 0.05f) ? 1.0f : 1.0f / (fa_ms * 0.001f * SR);
    float fd_c = env_coef(s->val[P_FDECAY] * 1000.0f);
    float fr_c = env_coef(s->val[P_FRELEASE] * 1000.0f);
    float fsus = s->val[P_FSUSTAIN];
    float famt = s->val[P_FENVAMT] * 6.0f;                 /* filter envelope: +-6 octaves on both cutoffs */
    int fenv_on = fabsf(famt) > 1e-4f;
    float vol = s->val[P_VOLUME];
    float bend = powf(2.0f, s->bend_st / 12.0f);
    const float k_step = 1.0f / (KILL_MS * 0.001f * SR);

    float mixl[256], mixr[256];
    if (frames > 256) frames = 256;
    memset(mixl, 0, sizeof(float) * frames);
    memset(mixr, 0, sizeof(float) * frames);

    /* Filter: a mode change crossfades old and new over 10 ms, both running.
     * A change that arrives mid-fade waits for it to end (<= 10 ms): restarting
     * the fade jumped from the partial mix to 100 % of one slot (a click). */
    int fm = (int)s->val[P_FMODE];
    if (fm != s->fmode_cur && fm >= 0 && fm < N_FMODES && s->fxf <= 0) {
        s->fmode_old = s->fmode_cur;
        s->fmode_cur = fm;
        s->fslot ^= 1;
        s->fxf = FXF_LEN;
        for (int k = 0; k < MAX_VOICES; k++)
            for (int c = 0; c < 2; c++) flt_reset(&s->voices[k].fs[s->fslot][c], FMODES[fm].eng == FE_BBD);
    }

    /* HP filter: the same crossfade on a mode change; bypassed (and reset when
     * it comes back) while it would sit at 20 Hz. */
    int hm = (int)s->val[P_HPMODE];
    /* At 20 Hz the filter still turns the phase of low notes, so its bypass is a
     * change of mode like any other: it crossfades with Off. */
    if (hm >= 0 && hm < N_HPMODES && !hp_active(s, hm)) hm = 0;
    if (hm != s->hmode_cur && hm >= 0 && hm < N_HPMODES && s->hxf <= 0) {   /* waits for a running fade too */
        s->hmode_old = s->hmode_cur;
        s->hmode_cur = hm;
        s->hslot ^= 1;
        s->hxf = FXF_LEN;
        for (int k = 0; k < MAX_VOICES; k++)
            for (int c = 0; c < 2; c++) flt_reset(&s->voices[k].hs[s->hslot][c], 0);
    }
    int hp_cur = s->hmode_cur > 0, hp_old = s->hxf > 0 && s->hmode_old > 0;
    int hp_on = hp_cur || hp_old;
    if (hp_on && !s->hp_was)
        for (int k = 0; k < MAX_VOICES; k++)
            for (int sl = 0; sl < 2; sl++)
                for (int c = 0; c < 2; c++) flt_reset(&s->voices[k].hs[sl][c], 0);
    int hp_new = hp_on && !s->hp_was;
    s->hp_was = hp_on;
    if (s->fxf == FXF_LEN || s->hxf == FXF_LEN || hp_new) cpu_cap(s, 0.0f, MAX_VOICES + 1);   /* heavier filters shed voices */

    /* Arpeggiator: this block's steps, sample-accurate. Turning it on hands the
     * held keys over from the live voices; turning it off ends its notes. */
    {
        int arp = (int)s->val[P_ARP];
        if (arp && !s->arp_was) live_release(s);
        s->arp_was = arp;
        arp_cfg_t ac = {
            .on = arp != 0, .latch = arp == 2,
            .mode = (int)s->val[P_ARP_MODE], .rate = (int)s->val[P_ARP_RATE],
            .octaves = (int)s->val[P_ARP_OCT], .octmode = (int)s->val[P_ARP_OCTMODE],
            .velmode = (int)s->val[P_ARP_VEL],
            .gate = s->val[P_ARP_GATE] * 0.01f, .swing = s->val[P_ARP_SWING] * 0.01f,
            .ratchet = s->val[P_ARP_RATCHET] * 0.01f, .mutate = s->val[P_ARP_MUTATE] * 0.01f,
        };
        double hb = (g_host && g_host->get_beat_position) ? g_host->get_beat_position() : -1.0;
        float bpm = (g_host && g_host->get_bpm) ? g_host->get_bpm() : 120.0f;
        arp_ev_t ev[ARP_MAX_EV];
        int nev = arp_block(&s->arp, &ac, hb, bpm, SR, frames, ev, ARP_MAX_EV);
        for (int e = 0; e < nev; e++) {
            if (ev[e].on) {
                note_on_at(s, ev[e].note, ev[e].vel, ev[e].off, ev[e].tag);
                s->arp_log[s->arp_nlog++ & 63] = ev[e].note;
            } else {
                release_tag(s, ev[e].tag, ev[e].off);
            }
        }
    }
    const fmode_t *mc = &FMODES[s->fmode_cur], *mo = &FMODES[s->fmode_old];
    int slot = s->fslot, xfading = s->fxf > 0;
    float base_oct = LOG2_20 + s->val[P_CUTOFF] * LOG2_1000;
    float reso = s->val[P_RESO], kt = s->val[P_KEYTRACK], vcut = s->val[P_VELCUT];
    const fmode_t *hmc = &FMODES[HP_FM[s->hmode_cur]], *hmo = &FMODES[HP_FM[s->hmode_old]];
    int hslot = s->hslot, hxfading = s->hxf > 0;
    float hp_oct = LOG2_20 + s->val[P_HPCUT] * LOG2_1000, hreso = s->val[P_HPRESO];

    /* Pressure and mod wheel (Mod page). Arp notes follow the strongest held key. */
    float at_cut = 4.0f * s->val[P_ATCUT], mw_cut = 4.0f * s->val[P_MWCUT];
    float at_reso = s->val[P_ATRESO], at_drive = s->val[P_ATDRIVE], at_vol = s->val[P_ATVOL];
    float key_press = 0.0f;
    for (int n = 0; n < 128; n++) if (s->key_at[n] > key_press) key_press = s->key_at[n];
    s->vib_ph += s->val[P_VIBRATE] * (float)frames / SR;
    s->vib_ph -= floorf(s->vib_ph);
    float lfo = sinf(6.2831853f * s->vib_ph);
    float mw_vib = s->val[P_MWVIB] * s->mod, at_vib = s->val[P_ATVIB];
    int lpg_c = mc->eng == FE_LPG, lpg_o = xfading && mo->eng == FE_LPG;

    /* Drive goes into each circuit's own nonlinearities (filter.h), smoothed per block. */
    s->drive_sm += 0.3f * (s->val[P_DRIVE] - s->drive_sm);
    if (fabsf(s->val[P_DRIVE] - s->drive_sm) < 1e-4f) s->drive_sm = s->val[P_DRIVE];

    for (int k = 0; k < MAX_VOICES; k++) {
        voice_t *v = &s->voices[k];
        if (v->stage == ENV_OFF) continue;
        const zone_t *z = v->z;
        float inc = v->inc * bend;
        if (v->gl != 0.0f) {                                   /* glide, stepped per block */
            inc *= exp2f(v->gl * (1.0f / 12.0f));
            float st = v->gl_step * (float)frames;
            v->gl = fabsf(v->gl) <= st ? 0.0f : v->gl - (v->gl > 0 ? st : -st);
        }
        float press = v->tag ? key_press : v->at;
        if (s->chan_at > press) press = s->chan_at;
        float vdepth = mw_vib + at_vib * press;               /* vibrato, up to +-1 semitone */
        if (vdepth > 0.0f) inc *= exp2f(vdepth * lfo * (1.0f / 12.0f));
        int stereo = z->ch == 2;

        /* Per-voice cutoff: knob + keytrack + velocity + mod wheel + pressure,
         * smoothed in octaves (~10 ms). The filter envelope adds on top. */
        float oct_t = base_oct + kt * (float)(v->n - 60) * (1.0f / 12.0f) + vcut * 4.0f * (v->vn - 1.0f)
                    + mw_cut * s->mod + at_cut * press;
        if (!v->fc_init) { v->fc_oct = oct_t; v->fc_init = 1; }
        else v->fc_oct += 0.3f * (oct_t - v->fc_oct);
        fset_t fsx = { mc, mo, hmc, hmo, xfading, hp_cur, hp_old,
                       clampf(reso + at_reso * press, 0.0f, 1.0f),
                       clampf(s->drive_sm + at_drive * press, 0.0f, 1.0f), hreso };
        fcoef_t cc, co, hc, ho;
        voice_coefs(&fsx, v->fc_oct + famt * v->fenv, hp_oct + famt * v->fenv, &cc, &co, &hc, &ho);
        fstate_t *fl = &v->fs[slot][0], *fr = &v->fs[slot][1];
        fstate_t *ol = &v->fs[slot ^ 1][0], *orr = &v->fs[slot ^ 1][1];
        fstate_t *hl = &v->hs[hslot][0], *hr = &v->hs[hslot][1];
        fstate_t *hol = &v->hs[hslot ^ 1][0], *hor = &v->hs[hslot ^ 1][1];
        flt_guard(fl);
        if (stereo) flt_guard(fr);
        if (hp_on) { flt_guard(hl); if (stereo) flt_guard(hr); }
        if (xfading) { flt_guard(ol); if (stereo) flt_guard(orr); }   /* the fading-out slots run too */
        if (hxfading) { flt_guard(hol); if (stereo) flt_guard(hor); }
        /* Drive on the move: its gain and makeup ramp across the block (steps of a
         * block each were heard as a zipper while turning the knob or pressing). */
        float dD = 0.0f, dM = 0.0f, Dr = cc.D, Mr = cc.M;
        int dmove = v->drv >= 0.0f && v->drv != fsx.drive;
        if (dmove) {
            float w0;
            flt_drive(mc, v->drv, &Dr, &Mr, &w0);
            dD = (cc.D - Dr) / (float)frames;
            dM = (cc.M - Mr) / (float)frames;
        }
        v->drv = fsx.drive;
        float pg_step = ((1.0f - at_vol * (1.0f - press)) - v->pg) / (float)frames;

        for (int i = 0; i < frames; i++) {
            if (v->delay > 0) { v->delay--; continue; }       /* arp step later in this block */
            if (i == v->rel_at) { v->rel_at = -1; voice_release(v); }
            switch (v->stage) {
            case ENV_A: v->env += a_inc; if (v->env >= 1.0f) { v->env = 1.0f; v->stage = ENV_D; } break;
            case ENV_D: v->env += d_c * (sus - v->env); if (fabsf(v->env - sus) < 1e-4f) v->stage = ENV_S; break;
            case ENV_S:                                        /* Sustain 0: the held note is silent, end it (no denormal tail) */
                v->env += d_c * (sus - v->env);
                if (sus < 1e-4f && v->env < 1e-4f && !((lpg_c || lpg_o) && v->vac > 2e-3f)) v->stage = ENV_OFF;
                break;
            case ENV_R:                                        /* an LPG voice lives until its vactrol is dark */
                v->env -= r_c * v->env;
                if (v->env < 1e-4f && !((lpg_c || lpg_o) && v->vac > 2e-3f)) v->stage = ENV_OFF;
                break;
            }
            if (v->killing) { v->kill -= k_step; if (v->kill <= 0.0f) v->stage = ENV_OFF; }
            if (v->stage == ENV_OFF) break;

            /* Filter envelope; with Env Amount on, both cutoffs follow it every 16 samples. */
            switch (v->fstage) {
            case ENV_A: v->fenv += fa_inc; if (v->fenv >= 1.0f) { v->fenv = 1.0f; v->fstage = ENV_D; } break;
            case ENV_D: case ENV_S: v->fenv += fd_c * (fsus - v->fenv); break;
            case ENV_R: v->fenv -= fr_c * v->fenv; break;
            }
            if (v->fenv < 1e-6f) v->fenv = 0.0f;
            if (fenv_on && i && !(i & 15))
                voice_coefs(&fsx, v->fc_oct + famt * v->fenv, hp_oct + famt * v->fenv, &cc, &co, &hc, &ho);

            if (dmove) { Dr += dD; Mr += dM; cc.D = Dr; cc.M = Mr; }

            /* LPG: the envelope lights a vactrol (fast on, slow and level-dependent off,
             * after Parker & D'Angelo); the cell sets tone and loudness, no VCA. */
            float gc = v->env, go = v->env;
            if (lpg_c || lpg_o) {
                float e = v->env, d = e - v->vac;
                v->vac += d > 0.0f ? d * (1.0f / (0.004f * SR)) : d * (1.0f / ((0.06f + 0.5f * (1.0f - v->vac)) * SR));
                if ((i & 7) == 0) {
                    if (lpg_c) flt_lpg_light(&cc, v->vac);
                    if (lpg_o) flt_lpg_light(&co, v->vac);
                }
                float dark = clampf(v->vac * 200.0f, 0.0f, 1.0f);   /* the cell's residual leak ends the note */
                if (lpg_c) gc = dark;
                if (lpg_o) go = dark;
            }
            float g = v->kill;
            if (!v->looping) {                                 /* edge fade before the end */
                int left = z->frames - 1 - v->ip;
                if (left < EDGE_FADE) g *= (float)(left > 0 ? left : 0) * (1.0f / EDGE_FADE);
            }
            float l = read_ch(z, v->ip, v->fr, 0, v->looping) * v->g;
            float yl = flt_tick(mc, fl, &cc, l) * gc, yr = 0.0f;
            if (stereo) {
                float r = read_ch(z, v->ip, v->fr, 1, v->looping) * v->g;
                yr = flt_tick(mc, fr, &cc, r) * gc;
                if (xfading) {
                    float w = clampf((float)(FXF_LEN - s->fxf + i) * (1.0f / FXF_LEN), 0.0f, 1.0f);
                    float a = flt_tick(mo, ol, &co, l) * go, b = flt_tick(mo, orr, &co, r) * go;
                    yl = a + (yl - a) * w;
                    yr = b + (yr - b) * w;
                }
            } else {
                if (xfading) {
                    float w = clampf((float)(FXF_LEN - s->fxf + i) * (1.0f / FXF_LEN), 0.0f, 1.0f);
                    float a = flt_tick(mo, ol, &co, l) * go;
                    yl = a + (yl - a) * w;
                }
            }
            if (hp_on) {                                       /* HP filter, in series after the main one */
                float hw = clampf((float)(FXF_LEN - s->hxf + i) * (1.0f / FXF_LEN), 0.0f, 1.0f);
                yl = hp_run(&fsx, hl, hol, &hc, &ho, hxfading, hw, yl);
                if (stereo) yr = hp_run(&fsx, hr, hor, &hc, &ho, hxfading, hw, yr);
            }
            if (!stereo) yr = yl;
            g *= v->pg;
            v->pg += pg_step;
            mixl[i] += yl * g * v->pl;
            mixr[i] += yr * g * v->pr;

            v->fr += inc;
            int adv = (int)v->fr;
            v->ip += adv;
            v->fr -= (float)adv;
            if (v->looping) {
                int len = z->loop_end - z->loop_start;
                while (v->ip >= z->loop_end) v->ip -= len;
            } else if (v->ip >= z->frames - 1) {
                v->stage = ENV_OFF;
                break;
            }
        }
    }

    if (s->fxf > 0) s->fxf = s->fxf > frames ? s->fxf - frames : 0;
    if (s->hxf > 0) s->hxf = s->hxf > frames ? s->hxf - frames : 0;

    float vg = s->vol_sm, vst = (vol - vg) / (float)frames;
    for (int i = 0; i < frames; i++) {
        vg += vst;
        out_lr[i * 2]     = (int16_t)(softclip(mixl[i] * vg) * 32767.0f);
        out_lr[i * 2 + 1] = (int16_t)(softclip(mixr[i] * vg) * 32767.0f);
    }
    s->vol_sm = vol;

    /* The outgoing patch is released once none of its voices remain. */
    patch_t *pv = s->prev;
    if (pv) {
        int busy = 0;
        for (int k = 0; k < MAX_VOICES && !busy; k++) busy = s->voices[k].stage != ENV_OFF && s->voices[k].pp == pv;
        if (!busy) __atomic_store_n(&s->prev, NULL, __ATOMIC_RELEASE);
    }
}

static int get_error(void *instance, char *buf, int len) {
    inst_t *s = (inst_t *)instance;
    if (!s || !buf || len <= 0) return 0;
    if (s->lib && s->lib->error[0]) return snprintf(buf, len, "%s", s->lib->error);
    if (s->missing[0]) return snprintf(buf, len, "%s", s->missing);
    const char *e = s->err[__atomic_load_n(&s->err_idx, __ATOMIC_ACQUIRE)];
    if (e[0]) return snprintf(buf, len, "%s", e);
    return 0;
}

/* ── Export ──────────────────────────────────────────────────────────────── */

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host) {
    g_host = host;
    for (int i = 0; i < N_FMODES; i++) FILTER_MODES[i] = FMODES[i].name;
    for (int h = 0; h < N_HPMODES; h++)
        for (int i = 0; i < N_FMODES; i++) if (!strcmp(FMODES[i].name, HP_MODES[h])) HP_FM[h] = i;
    for (int i = 0; i < N_ENVS; i++) ENV_NAMES[i] = ENVS[i].name;
    static plugin_api_v2_t api = {
        .api_version      = 2,
        .create_instance  = create_instance,
        .destroy_instance = destroy_instance,
        .on_midi          = on_midi,
        .set_param        = set_param,
        .get_param        = get_param,
        .get_error        = get_error,
        .render_block     = render_block,
    };
    return &api;
}
