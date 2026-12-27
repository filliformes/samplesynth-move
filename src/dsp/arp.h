/* SampleSynth arpeggiator: modes, octaves, swing, gate, ratchet, mutate, latch.
 * Author: Filliformes · License: MIT
 *
 * Runs on the audio thread, no allocation. Each render block asks arp_block
 * for the note events that fall inside it, with frame offsets, so steps are
 * sample-accurate. Time is in beats: Move's transport position when it runs
 * (steps land on its grid), otherwise a free-running clock at the host tempo
 * that starts on the first key. */
#ifndef SAMPLESYNTH_ARP_H
#define SAMPLESYNTH_ARP_H

#include <stdint.h>

#define ARP_MAX_NOTES 16
#define ARP_MAX_PAT   256
#define ARP_MAX_Q     256
#define ARP_MAX_EV    192

enum { ARPM_UP, ARPM_DOWN, ARPM_UPDOWN, ARPM_DOWNUP, ARPM_UPANDDOWN, ARPM_CONVERGE, ARPM_DIVERGE,
       ARPM_CONDIV, ARPM_PINKY, ARPM_THUMB, ARPM_PLAYED, ARPM_RANDOM, ARPM_WALK, ARPM_CHORD, ARPM_COUNT };
enum { ARPO_UP, ARPO_DOWN, ARPO_UPDOWN };
enum { ARPV_PLAYED, ARPV_FIXED, ARPV_ACCENT };

typedef struct {
    int   on, latch;            /* Arp: Off / On / Latch */
    int   mode, rate, octaves, octmode, velmode;
    float gate;                 /* 0.05 .. 1.5 of a step */
    float swing;                /* 0.50 .. 0.75 */
    float ratchet, mutate;      /* 0 .. 1 */
} arp_cfg_t;

typedef struct {
    int      off;               /* frame offset in the block */
    int      on;                /* 1 note-on, 0 note-off */
    uint8_t  note, vel;
    uint32_t tag;               /* pairs a note-off with its note-on */
} arp_ev_t;

typedef struct {
    double   t;                 /* beats */
    int      on;
    uint8_t  note, vel;
    uint32_t tag;
} arp_q_t;

typedef struct {
    uint8_t  key[ARP_MAX_NOTES], kvel[ARP_MAX_NOTES];     /* physical keys, in play order */
    int      nkey;
    uint8_t  note[ARP_MAX_NOTES], nvel[ARP_MAX_NOTES];    /* what the arp plays (keys or the latched chord) */
    int      nnote;
    int      dirty;                                        /* notes or pattern settings changed: rebuild */
    int      bmode, boct, boctmode;                        /* settings the pattern was built with */
    double   last_L;                                       /* step length of the last block (beats) */

    int16_t  pat[ARP_MAX_PAT];                             /* note index | octave << 8 */
    int      plen;
    int      run, pos, walk, prev_note, swap_note;
    int      was_latch, was_on;

    int      synced;            /* last block used the host transport */
    double   free_b, last_b, last_end;                     /* start and end of the last block, beats */
    long     last_k;            /* last grid step fired */
    int      fresh;             /* first step of a run not fired yet */

    arp_q_t  q[ARP_MAX_Q];      /* scheduled ons/offs (ratchets, gates past the block) */
    int      nq;
    uint32_t tag_ctr, rng;
} arp_t;

void arp_init(arp_t *a);
/* A physical key (vel 0 = release). Tracked even while the arp is off. */
void arp_key(arp_t *a, int note, int vel, int latch);
/* All notes off: forget keys and the latched chord (pending note-offs still go out). */
void arp_clear(arp_t *a);
/* Events for the next `frames` frames, sorted by offset (offs first at a tie).
 * host_beat < 0 = transport stopped. Returns the count. */
int arp_block(arp_t *a, const arp_cfg_t *c, double host_beat, float bpm, float sr, int frames,
              arp_ev_t *ev, int max_ev);

#endif
