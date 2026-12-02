/* SampleSynth patch: patch.sfz subset + 16-bit WAVs, fully resident in RAM.
 * Author: Filliformes · License: MIT
 *
 * patch_load() runs on the worker thread (file I/O + malloc). The audio thread
 * only reads a loaded patch_t and never frees it. */
#ifndef SAMPLESYNTH_PATCH_H
#define SAMPLESYNTH_PATCH_H

#include <stdint.h>
#include <stddef.h>

enum { LOOP_NONE = 0, LOOP_CONTINUOUS = 1, LOOP_SUSTAIN = 2 };

typedef struct {
    const int16_t *data;     /* interleaved, `ch` channels, into patch arena */
    int   frames;
    int   ch;                /* 1 or 2 */
    int   sr;
    int   lokey, hikey, lovel, hivel;
    int   root;
    float tune_cents;
    float gain;              /* linear (sfz volume dB) */
    float pan;               /* -1..1 */
    int   loop_mode;
    int   loop_start;        /* first looped frame */
    int   loop_end;          /* one past the last looped frame (exclusive) */
    int   xfade;             /* crossfade length in frames, before loop_end */
} zone_t;

#define PATCH_MAX_ZONES 2048

typedef struct patch {
    int      n_zones;
    zone_t  *zones;
    int16_t *arena;
    size_t   bytes;          /* arena size, for the cache budget */
    /* Per-note zone list: note_zones[note_first[n] .. +note_count[n]) */
    uint16_t note_first[128], note_count[128];
    uint16_t *note_zones;
    /* <global> defaults (seconds / 0..1), -1 when absent */
    float    amp_attack, amp_decay, amp_sustain, amp_release, amp_veltrack;
    int      bend;           /* semitones, -1 when absent */
    float    gain_lin;       /* level-match trim from index.json */
    int      synth_idx, patch_idx;
    char     err[96];
} patch_t;

/* Load <dir>/patch.sfz and its samples. Returns NULL on allocation failure;
 * otherwise a patch whose n_zones may be 0 with err set. */
patch_t *patch_load(const char *dir, float gain_db);
void     patch_free(patch_t *p);

/* Zone for a note/velocity: the zone whose ranges contain both, else the
 * nearest velocity layer for that note, else NULL. */
const zone_t *patch_find_zone(const patch_t *p, int note, int vel);

#endif
