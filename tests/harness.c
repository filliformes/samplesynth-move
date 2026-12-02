/* Host-side test harness (native gcc). Loads the DSP as a translation unit and:
 *   dump      -> prints {"chain_params":[...],"ui_hierarchy":{...}} for module.json
 *   selftest  -> params, state, then the sample engine on a synthetic library
 * Build: gcc tests/harness.c src/dsp/library.c src/dsp/patch.c -lm -lpthread */
#include "../src/dsp/samplesynth.c"
#include <assert.h>
#include <sys/stat.h>
#include <unistd.h>

static char big[131072];
static char st0[64];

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
    api->set_param(s, "flt_mode", "Ladder");
    api->get_param(s, "flt_mode", big, sizeof big); assert(!strcmp(big, "Ladder"));
    api->set_param(s, "arp_rate", "3");
    api->get_param(s, "arp_rate", big, sizeof big); assert(!strcmp(big, "1/2"));
    api->get_param(s, "attack", st0, sizeof st0);
    api->set_param(s, "attack", "120 ms");
    api->get_param(s, "attack", big, sizeof big); assert(!strcmp(big, st0));
    api->set_param(s, "attack", g_time_opts[time_idx_for_ms(120.0f)]);
    api->get_param(s, "attack", big, sizeof big);
    assert(!strcmp(big, g_time_opts[time_idx_for_ms(120.0f)]));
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

    /* First patch loads on create; preset defaults applied (veltrack 100 %). */
    wait_patch(s, "Keys - Sine");
    assert(in->cur->n_zones == 2);
    api->get_param(s, "vel_amp", big, sizeof big); assert(atof(big) > 0.99);
    api->get_param(s, "release", big, sizeof big); printf("preset release = %s\n", big);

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

    /* Octave shifts the played note and its zone choice. Out-of-range notes use the nearest zone. */
    midi(s, 0x90, 100, 127);
    render(s, 20, &pl, NULL);
    assert(pl > 1000);
    midi(s, 0x80, 100, 0);
    render(s, 100, NULL, NULL);

    /* Patch change: sustain loop keeps sounding while held, then plays its tail. */
    api->set_param(s, "patch", "Pad - Loop");
    wait_patch(s, "Pad - Loop");
    api->get_param(s, "vel_amp", big, sizeof big); assert(atof(big) < 0.01);
    midi(s, 0x90, 60, 100);
    render(s, 690, NULL, NULL);                          /* 2 s, file is 0.25 s */
    zc = render(s, 344, &pl, NULL);
    printf("loop held: %d crossings/s (441 expected), peak %d\n", zc, pl);
    assert(zc >= 436 && zc <= 446 && pl > 3000);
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
    api->set_param(s, "release", g_time_opts[time_idx_for_ms(1000.0f)]);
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
    api->set_param(s, "synth", "Ghost");                 /* Load on Synth: on */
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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    api = move_plugin_init_v2(NULL);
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
    printf("selftest OK\n");
    return 0;
}
