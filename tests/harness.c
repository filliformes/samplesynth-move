/* Host-side test harness (native gcc). Loads the DSP as a translation unit and:
 *   dump      -> prints {"chain_params":[...],"ui_hierarchy":{...}} for module.json
 *   selftest  -> params, state, then the sample engine on a synthetic library
 * Build: gcc tests/harness.c src/dsp/library.c src/dsp/patch.c -lm -lpthread */
#include "../src/dsp/samplesynth.c"
#include <assert.h>
#include <sys/stat.h>
#include <unistd.h>

static float t_comb[FLT_COMB_LEN];      /* BBD line for the stack filters in test_filter */

static char big[131072];

/* ── Synthetic library ───────────────────────────────────────────────────── */

static void put16(FILE *f, int v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); }
static void put32(FILE *f, int v) { put16(f, v & 0xFFFF); put16(f, (v >> 16) & 0xFFFF); }

/* Sine of `period` frames at amplitude amp; ch 2 = L sine, R silent. */
static void write_wav(const char *path, int frames, int ch, float period, float amp) {
    FILE *f = fopen(path, "wb");
    assert(f);
    fwrite("RIFF", 1, 4, f); put32(f, 36 + frames * ch * 2 + 12); fwrite("WAVE", 1, 4, f);
    fwrite("junk", 1, 4, f); put32(f, 4); put32(f, 0);              /* a chunk to skip */
    fwrite("fmt ", 1, 4, f); put32(f, 16); put16(f, 1); put16(f, ch);
    put32(f, 44100); put32(f, 44100 * ch * 2); put16(f, ch * 2); put16(f, 16);
    fwrite("data", 1, 4, f); put32(f, frames * ch * 2);
    for (int i = 0; i < frames; i++) {
        int v = (int)lrintf(amp * 32767.0f * sinf(6.2831853f * i / period));
        put16(f, v);
        if (ch == 2) put16(f, 0);
    }
    fclose(f);
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static const char *ROOT = "/tmp/sslib";

static void make_library(void) {
    char p[512];
    assert(system("rm -rf /tmp/sslib") == 0);           /* fresh library each run */
    mkdir(ROOT, 0755);
    snprintf(p, sizeof p, "%s/library", ROOT); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/library/Test", ROOT); mkdir(p, 0755);
    write_text("/tmp/sslib/index.json",
        "{\n  \"format\": 1,\n  \"synths\": [\n"
        "    {\"name\": \"Test\", \"dir\": \"Test\", \"bytes\": 1, \"patches\": [\n"
        "      {\"dir\": \"Keys - Sine\", \"name\": \"Sine\", \"gain_db\": 0.0, \"bytes\": 200000, \"unknown\": [1, {\"a\": 2}]},\n"
        "      {\"dir\": \"Pad - Loop\", \"name\": \"Loop\", \"gain_db\": -6.0, \"bytes\": 30000},\n"
        "      {\"dir\": \"Lead - Stereo\", \"name\": \"Stereo\", \"gain_db\": 0.0, \"bytes\": 40000, \"mono\": true}\n"
        "    ]},\n"
        "    {\"name\": \"Ghost\", \"dir\": \"Ghost\", \"patches\": [{\"dir\": \"X - Y\"}]}\n"
        "  ]\n}\n");

    /* Keys - Sine: one-shot, two velocity layers (quiet / loud), root C4.
     * Period 168.56 frames = 261.63 Hz. Release 50 ms, attack 0.1 ms. */
    snprintf(p, sizeof p, "%s/library/Test/Keys - Sine", ROOT); mkdir(p, 0755);
    write_wav("/tmp/sslib/library/Test/Keys - Sine/060_1.wav", 44100, 1, 168.56f, 0.25f);
    write_wav("/tmp/sslib/library/Test/Keys - Sine/060_2.wav", 44100, 1, 168.56f, 0.5f);
    write_text("/tmp/sslib/library/Test/Keys - Sine/patch.sfz",
        "// test\n<control>\ndefault_path=./\n<global>\n"
        "ampeg_attack=0.0001 ampeg_decay=0.6000 ampeg_sustain=100.0 ampeg_release=0.0500\n"
        "amp_veltrack=100.0 bend_up=200 bend_down=-200\n<group>\n"
        "<region> sample=060_1.wav lokey=36 hikey=84 lovel=1 hivel=63 pitch_keycenter=60 loop_mode=no_loop\n"
        "<region> sample=060_2.wav lokey=36 hikey=84 lovel=64 hivel=127 pitch_keycenter=60 loop_mode=no_loop\n");

    /* Pad - Loop: 0.25 s, sustain loop of exactly 100 periods of 100 frames. */
    snprintf(p, sizeof p, "%s/library/Test/Pad - Loop", ROOT); mkdir(p, 0755);
    write_wav("/tmp/sslib/library/Test/Pad - Loop/060_1.wav", 11025, 1, 100.0f, 0.5f);
    write_text("/tmp/sslib/library/Test/Pad - Loop/patch.sfz",
        "<global>\nampeg_attack=0.0001 ampeg_decay=0.6 ampeg_sustain=100 ampeg_release=0.05\n"
        "amp_veltrack=0 bend_up=1200\n<group>\n"
        "<region> sample=060_1.wav lokey=0 hikey=127 lovel=1 hivel=127 pitch_keycenter=60 "
        "loop_mode=loop_sustain loop_start=1000 loop_end=10999\n");

    /* Lead - Stereo: stereo (L sine, R silent), continuous loop, no crossfade
     * given (engine default 5 ms), panned centre. */
    snprintf(p, sizeof p, "%s/library/Test/Lead - Stereo", ROOT); mkdir(p, 0755);
    write_wav("/tmp/sslib/library/Test/Lead - Stereo/060_1.wav", 4410, 2, 100.0f, 0.5f);
    write_text("/tmp/sslib/library/Test/Lead - Stereo/patch.sfz",
        "<global>\nampeg_attack=0.0001 ampeg_decay=0.6 ampeg_sustain=100 ampeg_release=0.05\n<group>\n"
        "<region> sample=060_1.wav lokey=0 hikey=127 pitch_keycenter=60 volume=-6.02 "
        "loop_mode=loop_continuous loop_start=400 loop_end=4399\n");
}

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static plugin_api_v2_t *api;
static int16_t blk[256];

/* Render n blocks; return peak of L (or R) and count rising zero crossings of L. */
static int render(void *s, int blocks, int *peak_l, int *peak_r) {
    int zc = 0, pl = 0, pr = 0;
    static int16_t last = 0;
    for (int b = 0; b < blocks; b++) {
        api->render_block(s, blk, 128);
        for (int i = 0; i < 128; i++) {
            int l = blk[i * 2], r = blk[i * 2 + 1];
            if (abs(l) > pl) pl = abs(l);
            if (abs(r) > pr) pr = abs(r);
            if (last < 0 && l >= 0) zc++;
            last = (int16_t)l;
        }
    }
    if (peak_l) *peak_l = pl;
    if (peak_r) *peak_r = pr;
    return zc;
}

/* Render (as the host would) until the worker has published `dir`. */
static void wait_patch(void *s, const char *dir) {
    inst_t *in = (inst_t *)s;
    for (int t = 0; t < 4000; t++) {
        render(s, 1, NULL, NULL);
        const lib_synth_t *sy = cur_syn(in);
        if (in->cur && !__atomic_load_n(&in->has_pending, __ATOMIC_ACQUIRE) && sy &&
            !strcmp(sy->patches[cur_patch_idx(in)].dir, dir)) {
            char want[256];
            int found = 0;
            snprintf(want, sizeof want, "%s/%s", sy->dir, dir);
            pthread_mutex_lock(&in->mu);
            for (int i = 0; i < CACHE_MAX; i++)
                if (in->cache[i].p == in->cur && !strcmp(in->cache[i].key, want)) found = 1;
            pthread_mutex_unlock(&in->mu);
            if (found) return;
        }
        usleep(1000);
    }
    fprintf(stderr, "timeout waiting for %s\n", dir);
    assert(0);
}

static void midi(void *s, int st, int d1, int d2) {
    uint8_t m[3] = { (uint8_t)st, (uint8_t)d1, (uint8_t)d2 };
    api->on_midi(s, m, 3, 0);
}

static int active_voices(void *s) {
    inst_t *in = (inst_t *)s;
    int n = 0;
    for (int i = 0; i < MAX_VOICES; i++) n += in->voices[i].stage != ENV_OFF;
    return n;
}

/* ── Tests ───────────────────────────────────────────────────────────────── */

static void test_params(void) {
    void *s = api->create_instance(".", "");
    assert(api->get_param(s, "cutoff:base", big, sizeof big) == -1);
    api->set_param(s, "flt_mode", "Moog");
    api->get_param(s, "flt_mode", big, sizeof big); assert(!strcmp(big, "Moog"));
    api->set_param(s, "arp_rate", "3");
    api->get_param(s, "arp_rate", big, sizeof big); assert(!strcmp(big, "1/2"));
    /* Removed params answer -1. */
    assert(api->get_param(s, "octave", big, sizeof big) == -1);
    assert(api->get_param(s, "arp_pattern", big, sizeof big) == -1);
    /* Envelope preset sets A/D/S/R; touching one of them shows Custom. */
    api->set_param(s, "env_preset", "Pad");
    api->get_param(s, "attack", big, sizeof big); assert(fabs(atof(big) - 0.4) < 1e-3);
    api->get_param(s, "release", big, sizeof big); assert(fabs(atof(big) - 1.5) < 1e-3);
    api->set_param(s, "attack", "0.4");                 /* same value: stays on Pad */
    api->get_param(s, "env_preset", big, sizeof big); assert(!strcmp(big, "Pad"));
    api->set_param(s, "attack", "0.12");
    api->get_param(s, "attack", big, sizeof big); assert(fabs(atof(big) - 0.12) < 1e-4);
    api->get_param(s, "env_preset", big, sizeof big); assert(!strcmp(big, "Custom"));
    api->set_param(s, "attack", "99");                  /* clamped to 5 s */
    api->get_param(s, "attack", big, sizeof big); assert(fabs(atof(big) - 5.0) < 1e-4);
    api->set_param(s, "arp_ratchet", "40");
    api->get_param(s, "arp_ratchet", big, sizeof big); assert(!strcmp(big, "40"));
    /* Every page has exactly 8 knobs and no menu-only params. */
    api->get_param(s, "ui_hierarchy", big, sizeof big);
    assert(strstr(big, "\"Play\"") && !strstr(big, "octave") && !strstr(big, "defaults"));
    api->set_param(s, "cache", "128 MB");
    api->get_param(s, "cache", big, sizeof big); assert(!strcmp(big, "128 MB"));
    api->destroy_instance(s);
    printf("params OK\n");
}

static void test_engine(void) {
    make_library();
    setenv("SAMPLESYNTH_ROOT", ROOT, 1);
    void *s = api->create_instance(".", "");
    inst_t *in = (inst_t *)s;

    /* Library: Ghost has no folder and is skipped; patch list follows the synth. */
    assert(in->lib && in->lib->n_synths == 1);
    api->get_param(s, "synth", big, sizeof big); assert(!strcmp(big, "Test"));
    api->get_param(s, "patch", big, sizeof big); assert(!strcmp(big, "Keys - Sine"));
    int n = api->get_param(s, "chain_params", big, sizeof big);
    assert(n > 0 && strstr(big, "\"Lead - Stereo\"") && !strstr(big, "Ghost"));
    assert(api->get_error(s, big, sizeof big) == 0);

    /* First patch loads on create; patch defaults applied (veltrack 100 %,
     * Envelope = Patch takes its ampeg values). */
    wait_patch(s, "Keys - Sine");
    assert(in->cur->n_zones == 2);
    api->get_param(s, "vel_amp", big, sizeof big); assert(atof(big) > 0.99);
    api->get_param(s, "release", big, sizeof big); assert(fabs(atof(big) - 0.05) < 1e-4);
    api->get_param(s, "decay", big, sizeof big); assert(fabs(atof(big) - 0.6) < 1e-4);

    /* Pitch: C4 at root -> 261.6 Hz; C5 -> 523.3 Hz (count zero crossings over 1 s). */
    int pl, pr;
    midi(s, 0x90, 60, 127);
    render(s, 2, NULL, NULL);
    int zc = render(s, 344, &pl, &pr);                  /* 344 blocks = 0.998 s */
    printf("C4: %d crossings/s, peak %d/%d\n", zc, pl, pr);
    assert(zc >= 255 && zc <= 266);
    assert(abs(pl - pr) < pl / 50);                     /* mono centre: L == R */
    int loud = pl;
    midi(s, 0x80, 60, 0);
    render(s, 100, NULL, NULL);
    assert(active_voices(s) == 0);

    midi(s, 0x90, 72, 127);
    render(s, 2, NULL, NULL);
    zc = render(s, 170, NULL, NULL);                    /* 0.493 s: one-shot is 1 s at root, 0.5 s an octave up */
    printf("C5: %d crossings in 0.493 s\n", zc);
    assert(zc >= 250 && zc <= 262);
    render(s, 30, NULL, NULL);
    assert(active_voices(s) == 0);                      /* one-shot ended by itself */
    midi(s, 0x80, 72, 0);

    /* Velocity layers: vel 40 picks the quiet layer (0.25 vs 0.5) and vel→amp scales it. */
    midi(s, 0x90, 60, 40);
    render(s, 20, &pl, NULL);
    printf("vel 40 peak %d vs vel 127 peak %d\n", pl, loud);
    assert(pl < loud / 4);
    midi(s, 0x80, 60, 0);
    render(s, 100, NULL, NULL);

    /* Out-of-range notes use the nearest zone. */
    midi(s, 0x90, 100, 127);
    render(s, 20, &pl, NULL);
    assert(pl > 1000);
    midi(s, 0x80, 100, 0);
    render(s, 100, NULL, NULL);

    /* is_loading: "1" while a patch loads, "0" once it plays and the host has
     * had time to re-read the lists (its 1 -> 0 edge re-reads chain_params). */
    render(s, UI_HOLD + 2, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "0"));

    /* Patch change: sustain loop keeps sounding while held, then plays its tail. */
    api->set_param(s, "patch", "Pad - Loop");
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "1"));
    wait_patch(s, "Pad - Loop");
    render(s, UI_HOLD + 2, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "0"));
    in->cur_synth = 1 - in->cur_synth;                   /* a Synth change (one-synth test library) */
    render(s, 1, NULL, NULL);
    in->cur_synth = 1 - in->cur_synth;
    render(s, 1, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "1"));
    render(s, UI_HOLD + 2, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "0"));
    api->get_param(s, "vel_amp", big, sizeof big); assert(atof(big) < 0.01);
    midi(s, 0x90, 60, 100);
    render(s, 690, NULL, NULL);                          /* 2 s, file is 0.25 s */
    zc = render(s, 344, &pl, NULL);
    printf("loop held: %d crossings/s (441 expected), peak %d\n", zc, pl);
    assert(zc >= 436 && zc <= 446 && pl > 3000);
    /* Drive: full drive stays bounded and keeps the pitch; back to 0 is clean again. */
    int clean = pl, dpk;
    api->set_param(s, "drive", "1");
    render(s, 40, NULL, NULL);
    zc = render(s, 344, &dpk, NULL);
    printf("drive 1: %d crossings/s, peak %d (clean %d)\n", zc, dpk, clean);
    assert(zc >= 436 && zc <= 446 && dpk > clean / 2 && dpk < 32767);
    api->set_param(s, "drive", "0");
    render(s, 40, NULL, NULL);
    render(s, 20, &dpk, NULL);
    assert(abs(dpk - clean) < clean / 20);
    midi(s, 0x80, 60, 0);
    render(s, 200, NULL, NULL);
    assert(active_voices(s) == 0);

    /* Seam check: max sample-to-sample step stays at the sine's own slope. */
    midi(s, 0x90, 60, 100);
    render(s, 4, NULL, NULL);
    int maxstep = 0, prevs = 0, first = 1;
    for (int b = 0; b < 400; b++) {
        api->render_block(s, blk, 128);
        for (int i = 0; i < 128; i++) {
            if (!first && abs(blk[i * 2] - prevs) > maxstep) maxstep = abs(blk[i * 2] - prevs);
            prevs = blk[i * 2]; first = 0;
        }
    }
    int amp = pl;
    printf("loop seam: max step %d (sine slope %d)\n", maxstep, (int)(amp * 6.2832f / 100.0f));
    assert(maxstep <= (int)(amp * 6.2832f / 100.0f * 1.1f) + 4);
    midi(s, 0x80, 60, 0);
    render(s, 200, NULL, NULL);

    /* Pitch bend: Pad sets bend range 12 st; full up = +1 octave. */
    api->get_param(s, "bend", big, sizeof big); assert(atoi(big) == 12);
    midi(s, 0x90, 60, 100);
    midi(s, 0xE0, 0x7F, 0x7F);
    render(s, 4, NULL, NULL);
    zc = render(s, 344, NULL, NULL);
    printf("bend +12: %d crossings/s\n", zc);
    assert(zc >= 870 && zc <= 892);
    midi(s, 0xE0, 0x00, 0x40);
    midi(s, 0x80, 60, 0);
    render(s, 200, NULL, NULL);

    /* Stereo zone keeps L/R apart; continuous loop never ends; swap kills old voices fast. */
    api->set_param(s, "patch", "2");
    wait_patch(s, "Lead - Stereo");
    midi(s, 0x90, 60, 127);
    render(s, 400, &pl, &pr);
    printf("stereo: L %d R %d\n", pl, pr);
    assert(pl > 3000 && pr == 0);
    assert(active_voices(s) == 1);
    api->set_param(s, "patch", "Keys - Sine");
    wait_patch(s, "Keys - Sine");
    render(s, 4, NULL, NULL);                            /* 5 ms fade */
    assert(active_voices(s) == 0 && in->prev == NULL);
    midi(s, 0x80, 60, 0);

    /* Polyphony limit: 4 voices, a 5th steals the oldest. */
    api->set_param(s, "voices", "4");
    for (int k = 0; k < 5; k++) midi(s, 0x90, 60 + k, 100);
    render(s, 4, NULL, NULL);
    assert(active_voices(s) == 4);
    midi(s, 0xB0, 123, 0);
    render(s, 100, NULL, NULL);
    assert(active_voices(s) == 0);

    /* MIDI channel filter. */
    api->set_param(s, "midi_ch", "2");
    midi(s, 0x90, 60, 100);
    assert(active_voices(s) == 0);
    midi(s, 0x91, 60, 100);
    assert(active_voices(s) == 1);
    midi(s, 0x81, 60, 0);
    api->set_param(s, "midi_ch", "All");
    render(s, 100, NULL, NULL);

    /* State: synth/patch by name; a restored envelope wins over preset defaults. */
    api->set_param(s, "patch", "Pad - Loop");
    wait_patch(s, "Pad - Loop");
    api->set_param(s, "release", "1.0");
    api->set_param(s, "drive", "0.3");
    char st[8192];
    n = api->get_param(s, "state", st, sizeof st);
    assert(n > 0 && strstr(st, "\"patch\":\"Pad - Loop\""));
    void *s2 = api->create_instance(".", "");
    api->set_param(s2, "state", st);
    wait_patch(s2, "Pad - Loop");
    render(s2, 20, NULL, NULL);
    char st2[8192];
    api->get_param(s2, "state", st2, sizeof st2);
    if (strcmp(st, st2)) { printf("%s\n%s\n", st, st2); assert(0); }
    api->destroy_instance(s2);

    /* The host autosaves pretty-printed JSON ("key": "value", one per line),
     * and a value that looks like a key must not shadow the real key. */
    {
        char pretty[12288], *o = pretty;
        o += sprintf(o, "{\n  \"note\": \"drive\",");
        for (const char *p = st + 1; *p && o < pretty + sizeof pretty - 8; p++) {
            if (p[0] == '"' && p[1] == ':' && p[2] == '"') { o += sprintf(o, "\": \""); p += 2; }
            else if (p[0] == ',' && p[1] == '"') o += sprintf(o, ",\n  ");
            else *o++ = *p;
        }
        *o = 0;
        void *s3 = api->create_instance(".", "");
        api->set_param(s3, "state", pretty);
        wait_patch(s3, "Pad - Loop");
        render(s3, 20, NULL, NULL);
        char st3[8192];
        api->get_param(s3, "state", st3, sizeof st3);
        if (strcmp(st, st3)) { printf("%s\n%s\n", st, st3); assert(0); }
        api->destroy_instance(s3);
    }

    /* Cache: Off keeps only what is playing; patches reload from disk. */
    api->set_param(s, "cache", "Off");
    api->set_param(s, "patch", "Keys - Sine");
    wait_patch(s, "Keys - Sine");
    render(s, 4, NULL, NULL);
    api->set_param(s, "patch", "Lead - Stereo");
    wait_patch(s, "Lead - Stereo");
    int resident = 0;
    pthread_mutex_lock(&in->mu);
    for (int i = 0; i < CACHE_MAX; i++) resident += in->cache[i].p != NULL;
    pthread_mutex_unlock(&in->mu);
    printf("cache Off: %d resident\n", resident);
    assert(resident <= 2);

    /* Rescan: a new synth appears, the current patch is kept. */
    char p[512];
    snprintf(p, sizeof p, "%s/library/Ghost", ROOT); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/library/Ghost/X - Y", ROOT); mkdir(p, 0755);
    write_wav("/tmp/sslib/library/Ghost/X - Y/060_1.wav", 4410, 1, 100.0f, 0.5f);
    write_text("/tmp/sslib/library/Ghost/X - Y/patch.sfz",
        "<region> sample=060_1.wav lokey=0 hikey=127 pitch_keycenter=60\n");
    api->set_param(s, "rescan", "1");
    for (int t = 0; t < 2000 && in->lib->n_synths != 2; t++) { render(s, 1, NULL, NULL); usleep(1000); }
    assert(in->lib->n_synths == 2);
    api->get_param(s, "patch", big, sizeof big); assert(!strcmp(big, "Lead - Stereo"));
    api->set_param(s, "synth", "Ghost");                 /* turning Synth loads its patch */
    wait_patch(s, "X - Y");
    midi(s, 0x90, 60, 100);
    render(s, 10, &pl, NULL);
    assert(pl > 1000);
    midi(s, 0x80, 60, 0);

    /* Back to the first synth: its remembered patch survives the rescan. */
    api->set_param(s, "synth", "Test");
    wait_patch(s, "Lead - Stereo");
    api->destroy_instance(s);
    printf("engine OK\n");
}

/* ── Play: arpeggiator, glide, favourites, missing patch ─────────────────── */

static int log_since(inst_t *in, int from, uint8_t *out, int max) {
    int n = 0;
    for (int i = from; i < in->arp_nlog && n < max; i++) out[n++] = in->arp_log[i & 63];
    return n;
}

static void keys(void *s, int on, const int *k, int n) {
    for (int i = 0; i < n; i++) midi(s, on ? 0x90 : 0x80, k[i], on ? 100 : 0);
}

/* ── Filters / Envelopes / Mod pages: HP filter, filter envelope, pressure ─ */

static int peak_of(void *s, int blocks) { int pl = 0; render(s, blocks, &pl, NULL); return pl; }

static void all_off(void *s) { midi(s, 0xB0, 123, 0); render(s, 200, NULL, NULL); }

static void test_shape(void) {
    setenv("SAMPLESYNTH_ROOT", ROOT, 1);
    void *s = api->create_instance(".", "");
    inst_t *in = (inst_t *)s;
    api->set_param(s, "synth", "Test");
    api->set_param(s, "patch", "Pad - Loop");               /* 441 Hz sine, sustain loop */
    wait_patch(s, "Pad - Loop");
    api->set_param(s, "attack", "0");
    api->set_param(s, "sustain", "1");
    api->set_param(s, "flt_mode", "Off");
    api->set_param(s, "at_cutoff", "0");

    char ui[4096];
    assert(api->get_param(s, "ui_hierarchy", ui, sizeof ui) > 0);
    assert(strstr(ui, "\"Filters\"") && strstr(ui, "\"Envelopes\"") && strstr(ui, "\"Mod\"") && !strstr(ui, "\"Sound\""));

    /* HP: at its default (HP 12, cutoff 0) it is bypassed; at 3.5 kHz it cuts 441 Hz. */
    midi(s, 0x90, 60, 127);
    render(s, 40, NULL, NULL);
    int p0 = peak_of(s, 10);
    assert(!in->hp_was);
    api->set_param(s, "hp_cutoff", "0.75");
    render(s, 40, NULL, NULL);
    int p1 = peak_of(s, 10);
    assert(in->hp_was);
    api->set_param(s, "hp_mode", "Off");
    render(s, 40, NULL, NULL);
    int p2 = peak_of(s, 10);
    printf("HP 12 at 3.5 kHz: 441 Hz peak %d -> %d, HP Off %d\n", p0, p1, p2);
    assert(p1 * 10 < p0 && abs(p2 - p0) * 20 < p0);
    all_off(s);

    /* Filter envelope opens a closed LP 12 (100 Hz) on the attack, then closes. */
    api->set_param(s, "flt_mode", "LP 12");
    api->set_param(s, "cutoff", "0.233");
    api->set_param(s, "flt_env", "1");
    api->set_param(s, "fenv_attack", "0");
    api->set_param(s, "fenv_decay", "0.2");
    api->set_param(s, "fenv_sustain", "0");
    midi(s, 0x90, 60, 127);
    int pa = peak_of(s, 8);
    render(s, 345, NULL, NULL);
    int pb = peak_of(s, 10);
    printf("filter envelope +6 oct on LP 12 at 100 Hz: attack peak %d, after 1 s %d\n", pa, pb);
    assert(pa > 5 * pb);
    all_off(s);
    api->set_param(s, "flt_env", "-1");                     /* negative: closes further, still stable */
    api->set_param(s, "cutoff", "0.8");
    midi(s, 0x90, 60, 127);
    int pn = peak_of(s, 8);
    render(s, 345, NULL, NULL);
    assert(pn < peak_of(s, 10));
    all_off(s);
    api->set_param(s, "flt_env", "0");
    api->set_param(s, "flt_mode", "Off");

    /* Pressure > Volume: silent until the pad is pressed; poly pressure per key. */
    api->set_param(s, "at_volume", "1");
    midi(s, 0x90, 60, 127);
    render(s, 20, NULL, NULL);
    int q0 = peak_of(s, 10);
    midi(s, 0xA0, 60, 127);
    render(s, 20, NULL, NULL);
    int q1 = peak_of(s, 10);
    printf("Press>Volume 100%%: no pressure %d, full pressure %d\n", q0, q1);
    assert(q0 * 20 < p0 && q1 * 10 > p0 * 9);
    all_off(s);
    assert(in->key_at[60] == 0.0f);

    /* Arp notes follow the strongest held key's pressure; vibrato stays in tune on average. */
    api->set_param(s, "arp", "On");
    midi(s, 0x90, 60, 127);
    midi(s, 0xA0, 60, 127);
    render(s, 100, NULL, NULL);
    assert(peak_of(s, 40) * 10 > p0 * 9);
    all_off(s);
    api->set_param(s, "arp", "Off");
    api->set_param(s, "at_volume", "0");
    api->set_param(s, "at_vibrato", "1");
    midi(s, 0x90, 60, 127);
    midi(s, 0xD0, 127, 0);
    render(s, 10, NULL, NULL);
    int zc = render(s, 345, NULL, NULL);                    /* 441 Hz over 1 s, +-1 semitone */
    printf("Press>Vibrato 100%%: %d cycles in 1 s\n", zc);
    assert(zc > 420 && zc < 462);
    midi(s, 0xD0, 0, 0);
    all_off(s);
    api->destroy_instance(s);
    printf("shape OK\n");
}

static void test_play(void) {
    setenv("SAMPLESYNTH_ROOT", ROOT, 1);
    remove("/tmp/sslib/favourites.json");
    void *s = api->create_instance(".", "");
    inst_t *in = (inst_t *)s;
    api->set_param(s, "synth", "Test");
    api->set_param(s, "patch", "Pad - Loop");
    wait_patch(s, "Pad - Loop");
    uint8_t got[64];
    const int CEG[3] = { 60, 64, 67 };

    /* Free-running (no host clock: 120 BPM), 1/16 = 5512.5 frames per step. */
    api->set_param(s, "arp", "On");
    api->set_param(s, "arp_mode", "Up");
    api->set_param(s, "arp_rate", "1/16");
    api->set_param(s, "arp_gate", "50");
    keys(s, 1, CEG, 3);
    int start = in->arp_nlog, step2_block = -1;
    for (int b = 0; b < 345; b++) {                      /* 1 s */
        int before = in->arp_nlog;
        render(s, 1, NULL, NULL);
        if (step2_block < 0 && before - start == 1 && in->arp_nlog - start == 2) step2_block = b;
    }
    int n = log_since(in, start, got, 64);
    printf("arp Up 1/16, 1 s: %d steps:", n);
    for (int i = 0; i < n; i++) printf(" %d", got[i]);
    printf(" (step 2 in block %d)\n", step2_block);
    assert(n == 9);
    for (int i = 0; i < 9; i++) assert(got[i] == CEG[i % 3]);
    assert(step2_block == 43);                           /* frame 5512 = block 43, offset 8 */
    for (int k = 0; k < MAX_VOICES; k++)                 /* that voice started 8 frames in */
        if (in->voices[k].tag && in->voices[k].note == 64 && in->voices[k].stage != ENV_OFF) assert(in->voices[k].delay == 0);

    /* Keys up: the arp stops, its notes end. */
    keys(s, 0, CEG, 3);
    start = in->arp_nlog;
    render(s, 200, NULL, NULL);
    assert(in->arp_nlog == start && active_voices(s) == 0);

    /* Two octaves, Up/Down octave mode. */
    api->set_param(s, "arp_oct", "2");
    keys(s, 1, CEG, 3);
    start = in->arp_nlog;
    render(s, 345 * 2, NULL, NULL);                      /* 2 s = 17 steps */
    n = log_since(in, start, got, 64);
    const int UP2[6] = { 60, 64, 67, 72, 76, 79 };
    for (int i = 0; i < 6; i++) assert(got[i] == UP2[i]);
    keys(s, 0, CEG, 3);
    render(s, 100, NULL, NULL);
    api->set_param(s, "arp_oct", "1");

    /* Mutate replays the same variation for a given amount; ratchet adds hits. */
    uint8_t m1[64], m2[64];
    api->set_param(s, "arp_mutate", "60");
    for (int pass = 0; pass < 2; pass++) {
        keys(s, 1, CEG, 3);
        start = in->arp_nlog;
        render(s, 345, NULL, NULL);
        log_since(in, start, pass ? m2 : m1, 64);
        n = in->arp_nlog - start;
        keys(s, 0, CEG, 3);
        render(s, 100, NULL, NULL);
    }
    assert(!memcmp(m1, m2, n));
    int differs = 0;
    for (int i = 0; i < n; i++) differs |= m1[i] != CEG[i % 3];
    printf("arp mutate 60%%: %d notes, varied %s\n", n, differs ? "yes" : "no");
    assert(differs);
    api->set_param(s, "arp_mutate", "0");
    api->set_param(s, "arp_ratchet", "100");
    keys(s, 1, CEG, 3);
    start = in->arp_nlog;
    render(s, 345, NULL, NULL);
    int ratcheted = in->arp_nlog - start;
    keys(s, 0, CEG, 3);
    render(s, 100, NULL, NULL);
    printf("arp ratchet 100%%: %d hits in 9 steps\n", ratcheted);
    assert(ratcheted >= 18);
    api->set_param(s, "arp_ratchet", "0");

    /* Chord: every held note on each step. */
    api->set_param(s, "arp_mode", "Chord");
    keys(s, 1, CEG, 3);
    start = in->arp_nlog;
    render(s, 345, NULL, NULL);
    assert(in->arp_nlog - start == 27);
    keys(s, 0, CEG, 3);
    render(s, 100, NULL, NULL);
    api->set_param(s, "arp_mode", "Up");

    /* Live edits while it plays: a new Mode applies on the next step, a
     * slower Rate keeps stepping (the grid used to wait in old-rate units). */
    keys(s, 1, CEG, 3);
    render(s, 345 * 2, NULL, NULL);
    api->set_param(s, "arp_mode", "Down");
    start = in->arp_nlog;
    render(s, 345, NULL, NULL);
    n = log_since(in, start, got, 64);
    assert(n >= 8);
    for (int i = 1; i + 1 < n; i++)
        assert((got[i] == 67 && got[i + 1] == 64) || (got[i] == 64 && got[i + 1] == 60) || (got[i] == 60 && got[i + 1] == 67));
    api->set_param(s, "arp_rate", "1/4");
    start = in->arp_nlog;
    render(s, 414, NULL, NULL);                          /* 1.2 s = 2 quarter steps at 120 */
    n = in->arp_nlog - start;
    printf("arp live edits: Down after Up, then 1/4 gives %d steps in 1.2 s\n", n);
    assert(n >= 2 && n <= 3);
    keys(s, 0, CEG, 3);
    render(s, 100, NULL, NULL);
    api->set_param(s, "arp_rate", "1/16");
    api->set_param(s, "arp_mode", "Up");

    /* Latch: the chord keeps playing after release; a new chord replaces it. */
    api->set_param(s, "arp", "Latch");
    keys(s, 1, CEG, 3);
    keys(s, 0, CEG, 3);
    start = in->arp_nlog;
    render(s, 345, NULL, NULL);
    assert(in->arp_nlog - start == 9);
    midi(s, 0x90, 62, 100);
    midi(s, 0x80, 62, 0);
    render(s, 50, NULL, NULL);
    start = in->arp_nlog;
    render(s, 200, NULL, NULL);
    n = log_since(in, start, got, 64);
    for (int i = 0; i < n; i++) assert(got[i] == 62);
    api->set_param(s, "arp", "Off");                     /* off: the latched notes end */
    render(s, 200, NULL, NULL);
    assert(active_voices(s) == 0);
    midi(s, 0x90, 60, 100);                              /* and keys play directly again */
    render(s, 4, NULL, NULL);
    assert(active_voices(s) == 1 && !in->voices[0].tag);
    midi(s, 0x80, 60, 0);
    render(s, 100, NULL, NULL);
    printf("arp latch / chord / off OK\n");

    /* Glide: the next note starts an octave away and slides in Glide seconds. */
    api->set_param(s, "glide", "0.1");
    midi(s, 0x90, 60, 100);
    midi(s, 0x80, 60, 0);
    midi(s, 0x90, 72, 100);
    voice_t *gv = NULL;
    for (int k = 0; k < MAX_VOICES; k++) if (in->voices[k].note == 72 && in->voices[k].stage != ENV_OFF) gv = &in->voices[k];
    assert(gv && fabsf(gv->gl + 12.0f) < 1e-4f);
    render(s, 17, NULL, NULL);                           /* 49 ms: about halfway */
    printf("glide: -12 st, after 49 ms %.2f st\n", gv->gl);
    assert(gv->gl < -4.0f && gv->gl > -8.0f);
    render(s, 30, NULL, NULL);
    assert(gv->gl == 0.0f);
    midi(s, 0x80, 72, 0);
    api->set_param(s, "glide", "0");

    /* Favourites: add, label, load, reorder, remove; the file outlives the instance. */
    api->set_param(s, "patch", "Keys - Sine");
    wait_patch(s, "Keys - Sine");
    render(s, UI_HOLD + 2, NULL, NULL);
    api->set_param(s, "add_fav", "1");                   /* Fav labels changed: host must re-read */
    render(s, 1, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "1"));
    render(s, UI_HOLD + 2, NULL, NULL);
    api->get_param(s, "is_loading", big, sizeof big); assert(!strcmp(big, "0"));
    api->set_param(s, "patch", "Pad - Loop");
    wait_patch(s, "Pad - Loop");
    api->set_param(s, "add_fav", "1");
    api->set_param(s, "add_fav", "1");                   /* already there: selected, not doubled */
    api->get_param(s, "fav", big, sizeof big);
    printf("favourites: '%s' / '%s' / '%s'\n", in->fav_label[0], in->fav_label[1], in->fav_label[2]);
    assert(!strcmp(big, "02 Test Loop") && !strcmp(in->fav_label[0], "01 Test Sine") && !strcmp(in->fav_label[2], "03 --"));
    api->set_param(s, "fav", "01 Test Sine");            /* turning Fav loads it */
    wait_patch(s, "Keys - Sine");
    api->set_param(s, "fav_down", "1");                  /* Sine moves to slot 2, selection follows */
    assert(in->cur_fav == 1 && !strcmp(in->fav_label[0], "01 Test Loop") && !strcmp(in->fav_label[1], "02 Test Sine"));
    api->set_param(s, "fav_up", "1");
    assert(in->cur_fav == 0 && !strcmp(in->fav_label[0], "01 Test Sine"));
    api->set_param(s, "fav_remove", "1");                /* Loop moves up into slot 1 */
    assert(!strcmp(in->fav_label[0], "01 Test Loop") && !strcmp(in->fav_label[1], "02 --"));
    api->set_param(s, "patch", "Lead - Stereo");
    wait_patch(s, "Lead - Stereo");
    api->set_param(s, "add_fav", "1");
    api->get_param(s, "chain_params", big, sizeof big);
    assert(strstr(big, "\"02 Test Stereo\""));
    api->destroy_instance(s);

    s = api->create_instance(".", "");
    in = (inst_t *)s;
    printf("favourites after reload: '%s' / '%s'\n", in->fav_label[0], in->fav_label[1]);
    assert(!strcmp(in->fav_label[0], "01 Test Loop") && !strcmp(in->fav_label[1], "02 Test Stereo"));

    /* A saved patch missing from the library: first patch of the synth, reported. */
    api->set_param(s, "state", "{\"synth\":\"Test\",\"patch\":\"Gone - Away\",\"volume\":\"0.5\"}");
    wait_patch(s, "Keys - Sine");
    char err[160];
    assert(api->get_error(s, err, sizeof err) > 0);
    printf("missing patch: '%s'\n", err);
    assert(!strcmp(err, "Missing: Gone - Away"));
    api->set_param(s, "patch", "Pad - Loop");            /* a live choice clears it */
    wait_patch(s, "Pad - Loop");
    assert(api->get_error(s, err, sizeof err) == 0);
    api->destroy_instance(s);
    printf("play OK\n");
}

static void test_no_library(void) {
    setenv("SAMPLESYNTH_ROOT", "/tmp/does-not-exist", 1);
    void *s = api->create_instance(".", "");
    api->get_param(s, "synth", big, sizeof big); assert(!strcmp(big, "(no library)"));
    api->get_param(s, "patch", big, sizeof big); assert(!strcmp(big, "(none)"));
    assert(api->get_error(s, big, sizeof big) > 0); printf("no library: error \"%s\"\n", big);
    midi(s, 0x90, 60, 100);
    render(s, 10, NULL, NULL);
    api->set_param(s, "synth", "0");
    api->set_param(s, "patch", "3");
    api->set_param(s, "rescan", "1");
    render(s, 10, NULL, NULL);
    api->destroy_instance(s);
    printf("no library OK\n");
}

/* ── Filter ──────────────────────────────────────────────────────────────── */

static uint32_t rng = 12345;
static float noise(void) { rng = rng * 1664525u + 1013904223u; return (float)(int32_t)rng * (1.0f / 2147483648.0f); }

/* RMS gain (dB) of mode m on a sine, after a settling period. */
static float sine_gain_db(int m, float fc, float reso, float drive, float hz, float amp) {
    fstate_t st = { .comb = t_comb }; fcoef_t c;
    flt_reset(&st, 1);
    flt_coefs(&FMODES[m], fc, reso, 0.5f, drive, &c);
    double si = 0, so = 0;
    for (int i = 0; i < 44100; i++) {
        float x = amp * sinf(6.2831853f * hz * i / 44100.0f);
        float y = flt_tick(&FMODES[m], &st, &c, x);
        if (i >= 22050) { si += x * x; so += y * y; }
    }
    return (float)(10.0 * log10((so + 1e-30) / (si + 1e-30)));
}

/* Worst |y| over a fast cutoff sweep with loud noise + sine, at reso r and drive d. */
static float sweep_peak(int m, float r, float d) {
    fstate_t st = { .comb = t_comb }; fcoef_t c;
    flt_reset(&st, 1);
    float peak = 0;
    for (int i = 0; i < 88200; i++) {
        if ((i & 127) == 0) {
            float t = (float)i / 88200.0f;
            float pos = 0.5f + 0.5f * sinf(6.2831853f * 3.0f * t);   /* 3 sweeps/s, full range */
            flt_coefs(&FMODES[m], 20.0f * powf(1000.0f, pos), r, pos, d, &c);
            flt_guard(&st);
        }
        float x = 0.7f * noise() + 0.9f * sinf(6.2831853f * 110.0f * i / 44100.0f);
        float y = flt_tick(&FMODES[m], &st, &c, x);
        if (!isfinite(y)) return 1e9f;
        if (fabsf(y) > peak) peak = fabsf(y);
    }
    return peak;
}

/* RMS of the tail 0.5..1 s after a short noise burst at full resonance (self-oscillation). */
static float ring_rms(int m) {
    fstate_t st = { .comb = t_comb }; fcoef_t c;
    flt_reset(&st, 1);
    flt_coefs(&FMODES[m], 800, 1.0f, 0.5f, 0.0f, &c);
    double so = 0;
    for (int i = 0; i < 44100; i++) {
        float x = i < 64 ? 0.5f * noise() : 0.0f;
        float y = flt_tick(&FMODES[m], &st, &c, x);
        if (i >= 22050) so += y * y;
    }
    return (float)sqrt(so / 22050.0);
}

/* |mean| output for a DC input of 0.2 (a low-pass should pass it, AC-coupled ones block it). */
static float dc_out(int m) {
    fstate_t st = { .comb = t_comb }; fcoef_t c;
    flt_reset(&st, 1);
    flt_coefs(&FMODES[m], 1000, 0.0f, 0.5f, 0.0f, &c);
    double so = 0;
    for (int i = 0; i < 44100; i++) {
        float y = flt_tick(&FMODES[m], &st, &c, 0.2f);
        if (i >= 22050) so += y;
    }
    return (float)fabs(so / 22050.0);
}

static void test_filter(void) {
    printf("%-10s %6s %6s %6s %6s %6s %6s %6s %6s %6s\n",
           "mode", "pass", "stop", "passD", "pk r1", "pk r1D", "pk r0D", "ring", "dc", "ns");
    int bad = 0;
    for (int m = 0; m < N_FMODES; m++) {
        const fmode_t *f = &FMODES[m];
        int shaped = f->eng != FE_BBD && f->eng != FE_OFF && f->eng != FE_RES;
        /* Pass/stop band: LP fc 1 kHz (pass 100 Hz, stop 8 kHz); HP mirrored; BP at fc. */
        float pass = 0, stop = 0, passd = 0;
        switch (shaped ? f->out : -1) {
        case FO_LP: case FO_LP2:
            pass = sine_gain_db(m, 1000, 0, 0, 100, 0.25f); stop = sine_gain_db(m, 1000, 0, 0, 8000, 0.25f);
            passd = sine_gain_db(m, 1000, 0, 1, 100, 0.25f); break;
        case FO_HP:
            pass = sine_gain_db(m, 1000, 0, 0, 8000, 0.25f); stop = sine_gain_db(m, 1000, 0, 0, 100, 0.25f);
            passd = sine_gain_db(m, 1000, 0, 1, 8000, 0.25f); break;
        case FO_BP:
            pass = sine_gain_db(m, 1000, 0.5f, 0, 1000, 0.25f); stop = sine_gain_db(m, 1000, 0.5f, 0, 60, 0.25f);
            passd = sine_gain_db(m, 1000, 0.5f, 1, 1000, 0.25f); break;
        case FO_NOTCH:
            pass = sine_gain_db(m, 1000, 0, 0, 100, 0.25f); stop = sine_gain_db(m, 1000, 0, 0, 1000, 0.25f);
            passd = sine_gain_db(m, 1000, 0, 1, 100, 0.25f); break;
        default:
            pass = sine_gain_db(m, 1000, 0, 0, 220, 0.25f); stop = pass;
            passd = sine_gain_db(m, 1000, 0, 1, 220, 0.25f); break;
        }
        float p1 = sweep_peak(m, 1.0f, 0.0f), p1d = sweep_peak(m, 1.0f, 1.0f), p0d = sweep_peak(m, 0.0f, 1.0f);
        float ring = ring_rms(m), dc = dc_out(m);
        /* Cost: one voice, one second. */
        fstate_t st = { .comb = t_comb }; fcoef_t c; flt_reset(&st, 1); flt_coefs(f, 2000, 0.6f, 0.5f, 0.5f, &c);
        struct timespec t0, t1; volatile float sink = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < 44100; i++) sink += flt_tick(f, &st, &c, 0.3f * noise());
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 44100.0;
        printf("%-10s %6.1f %6.1f %6.1f %6.2f %6.2f %6.2f %6.3f %6.3f %6.0f\n",
               f->name, pass, stop, passd, p1, p1d, p0d, ring, dc, ns);

        int ok = p1 < 8.0f && p1d < 8.0f && p0d < 8.0f;          /* bounded at any setting */
        if (shaped && f->out != FO_PEAK)
            ok &= pass - stop > (f->eng == FE_OP ? 10.0f : 18.0f) || (f->out == FO_BP && pass - stop > 10.0f);
        ok &= fabsf(pass) < 6.0f || f->out == FO_NOTCH;           /* passband roughly unity */
        ok &= fabsf(passd) < 9.0f || f->out == FO_NOTCH;          /* Drive is made up */
        /* The circuits that self-oscillate in hardware do here (TB-303, SEM, Sherman don't). */
        static const char *OSC[] = { "Moog", "Voyetra", "Prophet", "OB-Xa", "Polaris", "ARP", "Juno", "100M", "OB",
                                     "Wasp", "Polivoks", "VCS3", "Steiner", "MS-20", "MS-20 OTA", "MS-20 HP", NULL };
        for (int o = 0; OSC[o]; o++) if (!strcmp(OSC[o], f->name)) ok &= ring > 0.05f;
        if (!ok) { printf("  ^ FAIL\n"); bad++; }
    }
    assert(!bad);

    /* Engine: mode change mid-note crossfades without a jump. */
    setenv("SAMPLESYNTH_ROOT", ROOT, 1);
    void *s = api->create_instance(".", "");
    inst_t *in = (inst_t *)s;
    wait_patch(s, "Keys - Sine");
    api->set_param(s, "patch", "Pad - Loop");
    wait_patch(s, "Pad - Loop");
    api->set_param(s, "cutoff", "0.6");
    midi(s, 0x90, 60, 100);
    render(s, 20, NULL, NULL);
    int maxjump = 0, prev = 0;
    for (int m = 1; m < N_FMODES; m++) {
        api->set_param(s, "flt_mode", FMODES[m].name);
        for (int b = 0; b < 8; b++) {
            api->render_block(s, blk, 128);
            for (int i = 0; i < 128; i++) {
                int d = abs(blk[i * 2] - prev);
                if (d > maxjump) maxjump = d;
                prev = blk[i * 2];
            }
        }
    }
    printf("mode sweep under a held note: max step %d (sine slope ~410)\n", maxjump);
    assert(maxjump < 1500);
    assert(in->fmode_cur == N_FMODES - 1);
    /* Closed LP 12 is much quieter than open. */
    int pl;
    api->set_param(s, "flt_mode", "LP 12");
    api->set_param(s, "cutoff", "1");
    render(s, 40, &pl, NULL);
    int open = pl;
    api->set_param(s, "cutoff", "0.05");
    render(s, 60, NULL, NULL);                           /* let the ~10 ms glide settle */
    render(s, 20, &pl, NULL);
    printf("LP 12 open peak %d, closed (35 Hz) peak %d\n", open, pl);
    assert(pl < open / 10);
    /* LPG: the held note sounds through the vactrol, and after release the voice
     * lives on until the cell goes dark, then frees itself. */
    api->set_param(s, "flt_mode", "LPG");
    api->set_param(s, "cutoff", "1");
    render(s, 60, &pl, NULL);
    int lpg_on = pl;
    midi(s, 0x80, 60, 0);
    render(s, 30, &pl, NULL);
    int lpg_tail = pl, alive = 0;
    render(s, 1400, NULL, NULL);                         /* ~4 s */
    for (int k = 0; k < MAX_VOICES; k++) alive += in->voices[k].stage != ENV_OFF;
    printf("LPG held peak %d, 87 ms after release %d, voices left after 4 s: %d\n", lpg_on, lpg_tail, alive);
    assert(lpg_on > 2000 && lpg_tail > 0 && !alive);

    /* CPU voice cap: 32 held notes fit on LP 12; switching to Sherman sheds the
     * oldest voices down to the budget, and new notes keep it there. */
    api->set_param(s, "voices", "32");
    api->set_param(s, "flt_mode", "LP 12");
    render(s, 4, NULL, NULL);
    for (int k = 0; k < 32; k++) midi(s, 0x90, 40 + k, 100);
    render(s, 4, NULL, NULL);
    int held[2] = { 0, 0 };
    float load = 0;
    for (int k = 0; k < MAX_VOICES; k++) {
        voice_t *v = &in->voices[k];
        if (v->stage == ENV_OFF || v->killing) continue;
        held[0]++;
        load += voice_cost(in, mode_cost(in), v->z->ch);
    }
    api->set_param(s, "flt_mode", "Sherman");
    render(s, 4, NULL, NULL);
    for (int k = 0; k < 4; k++) midi(s, 0x90, 80 + k, 100);
    render(s, 4, NULL, NULL);
    float load2 = 0;
    for (int k = 0; k < MAX_VOICES; k++) {
        voice_t *v = &in->voices[k];
        if (v->stage == ENV_OFF || v->killing) continue;
        held[1]++;
        load2 += voice_cost(in, mode_cost(in), v->z->ch);
    }
    printf("CPU cap: LP 12 holds %d voices (%.0f us), Sherman %d (%.0f us, budget %.0f)\n",
           held[0], load, held[1], load2, CPU_BUDGET_US);
    assert(load <= CPU_BUDGET_US && load2 <= CPU_BUDGET_US);
    assert(held[0] > held[1] && held[1] >= 6);
    midi(s, 0xB0, 123, 0);
    api->destroy_instance(s);
    printf("filter OK\n");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    api = move_plugin_init_v2(NULL);
    if (argc > 1 && !strcmp(argv[1], "filter")) {
        make_library();
        test_filter();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "dump")) {
        setenv("SAMPLESYNTH_ROOT", "/tmp/does-not-exist", 1);
        void *s = api->create_instance(".", "");
        printf("{\"chain_params\":");
        assert(api->get_param(s, "chain_params", big, sizeof big) > 0);
        printf("%s,\"ui_hierarchy\":", big);
        assert(api->get_param(s, "ui_hierarchy", big, sizeof big) > 0);
        printf("%s}\n", big);
        api->destroy_instance(s);
        return 0;
    }
    test_params();
    test_no_library();
    test_engine();
    test_play();
    test_shape();
    test_filter();
    printf("selftest OK\n");
    return 0;
}
