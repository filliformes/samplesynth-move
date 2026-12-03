/* On-device test: dlopen the deployed dsp.so, walk every synth and patch of
 * the real library, and report load time, output level and render cost.
 * Runs as its own process next to the Move firmware (it does not touch the
 * live audio). Build: aarch64-linux-gnu-gcc -O2 tests/device_test.c -ldl -lm
 *
 *   ./device_test /data/UserData/schwung/modules/sound_generators/samplesynth/dsp.so */
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint32_t api_version;
    int sample_rate, frames_per_block;
    uint8_t *mapped_memory;
    int audio_out_offset, audio_in_offset;
    void (*log)(const char *);
    int (*midi_send_internal)(const uint8_t *, int);
    int (*midi_send_external)(const uint8_t *, int);
    int (*get_clock_status)(void);
    void *mod_emit_value, *mod_clear_source, *mod_host_ctx;
    float (*get_bpm)(void);
    int (*midi_inject_to_move)(const uint8_t *, int);
    int (*slot_recv_channel)(void *);
    double (*get_beat_position)(void);
} host_t;

typedef struct {
    uint32_t api_version;
    void *(*create_instance)(const char *, const char *);
    void (*destroy_instance)(void *);
    void (*on_midi)(void *, const uint8_t *, int, int);
    void (*set_param)(void *, const char *, const char *);
    int (*get_param)(void *, const char *, char *, int);
    int (*get_error)(void *, char *, int);
    void (*render_block)(void *, int16_t *, int);
} api_t;

static api_t *api;
static void *inst;
static int16_t blk[256];
static double max_us, sum_us;
static long n_blocks;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

/* Render n blocks; track peak, RMS and per-block cost. */
static void render(int n, int *peak, double *rms) {
    double acc = 0;
    int pk = 0;
    for (int b = 0; b < n; b++) {
        double t0 = now();
        api->render_block(inst, blk, 128);
        double us = (now() - t0) * 1e6;
        if (us > max_us) max_us = us;
        sum_us += us;
        n_blocks++;
        for (int i = 0; i < 256; i++) {
            int v = abs(blk[i]);
            if (v > pk) pk = v;
            acc += (double)blk[i] * blk[i];
        }
    }
    if (peak) *peak = pk;
    if (rms) *rms = sqrt(acc / (n * 256.0)) / 32768.0;
}

static void midi(int st, int d1, int d2) {
    uint8_t m[3] = { (uint8_t)st, (uint8_t)d1, (uint8_t)d2 };
    api->on_midi(inst, m, 3, 0);
}

static int get(const char *k, char *buf, int n) { return api->get_param(inst, k, buf, n); }

/* Render like the host until the requested patch is playing. Returns seconds or -1. */
static double wait_ready(void) {
    char st[32];
    double t0 = now();
    for (int i = 0; i < 20000; i++) {
        render(1, NULL, NULL);
        if (get("status", st, sizeof st) > 0 && !strcmp(st, "ready")) return now() - t0;
        usleep(2900);
    }
    return -1;
}

static const int CHORD[] = { 36, 48, 55, 60, 64, 67, 72, 84 };

int main(int argc, char **argv) {
    const char *so = argc > 1 ? argv[1] : "./dsp.so";
    const char *only = argc > 2 ? argv[2] : NULL;    /* optional synth name */
    setvbuf(stdout, NULL, _IONBF, 0);
    void *h = dlopen(so, RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 1; }
    api_t *(*init)(const host_t *) = (api_t *(*)(const host_t *))dlsym(h, "move_plugin_init_v2");
    if (!init) { printf("no move_plugin_init_v2\n"); return 1; }
    static host_t host = { 2, 44100, 128 };
    api = init(&host);
    printf("dlopen OK, api_version %u\n", api->api_version);

    double t0 = now();
    inst = api->create_instance("/data/UserData/schwung/modules/sound_generators/samplesynth", "");
    printf("create_instance %.1f ms\n", (now() - t0) * 1e3);
    char buf[256], err[256];
    if (api->get_error(inst, err, sizeof err) > 0) printf("error: %s\n", err);
    wait_ready();

    int fails = 0, patches = 0;
    double worst_load = 0;
    for (int si = 0; si < 64; si++) {
        snprintf(buf, sizeof buf, "%d", si);
        api->set_param(inst, "synth", buf);
        char synth[64];
        get("synth", synth, sizeof synth);
        if (si > 0 && !strcmp(synth, buf)) break;
        static char last_synth[64];
        if (si > 0 && !strcmp(synth, last_synth)) break;        /* index past the end: unchanged */
        snprintf(last_synth, sizeof last_synth, "%s", synth);
        if (only && strcmp(synth, only)) continue;
        printf("\n== %s\n%-40s %8s %7s %7s %6s %8s\n", synth, "patch", "load ms", "peak", "rms dB", "zones?", "max us");
        char last_patch[128] = "";
        for (int pi = 0; pi < 128; pi++) {
            snprintf(buf, sizeof buf, "%d", pi);
            api->set_param(inst, "patch", buf);
            char patch[128];
            get("patch", patch, sizeof patch);
            if (pi > 0 && !strcmp(patch, last_patch)) break;
            snprintf(last_patch, sizeof last_patch, "%s", patch);
            double lt = wait_ready();
            if (lt > worst_load) worst_load = lt;
            max_us = 0;
            for (int k = 0; k < 8; k++) midi(0x90, CHORD[k], 100);
            int pk; double rms;
            render(172, &pk, &rms);                       /* 0.5 s */
            for (int k = 0; k < 8; k++) midi(0x80, CHORD[k], 0);
            render(80, NULL, NULL);
            midi(0xB0, 123, 0);
            render(40, NULL, NULL);
            int e = api->get_error(inst, err, sizeof err) > 0;
            double db = rms > 0 ? 20 * log10(rms) : -120;
            int bad = lt < 0 || pk < 300 || e;
            fails += bad;
            patches++;
            printf("%-40.40s %8.0f %7d %7.1f %6s %8.0f%s%s%s\n", patch, lt * 1e3, pk, db, pk >= 300 ? "yes" : "NO",
                   max_us, bad ? "  <-- " : "", e ? err : "", lt < 0 ? "timeout" : "");
        }
    }

    /* CPU worst case: 16 held voices through the heaviest filter, then each family. */
    api->set_param(inst, "voices", "16");
    api->set_param(inst, "cutoff", "0.55");
    api->set_param(inst, "reso", "0.7");
    api->set_param(inst, "drive", "0.5");                 /* worst case: Drive on too */
    const char *modes[] = { "Off", "LP 12", "Moog", "OB-Xa", "Juno", "Wasp", "Polivoks", "TB-303", "VCS3",
                            "Steiner", "MS-20", "MS-20 OTA", "Sherman", "LPG", "BBD Comb+", "Resonator" };
    printf("\n16 held voices + Drive, avg / max render_block (us, budget 2902):\n");
    for (int m = 0; m < (int)(sizeof modes / sizeof modes[0]); m++) {
        api->set_param(inst, "flt_mode", modes[m]);
        for (int k = 0; k < 16; k++) midi(0x90, 36 + k * 3, 100);
        render(20, NULL, NULL);
        max_us = 0; sum_us = 0; n_blocks = 0;
        render(345, NULL, NULL);                          /* 1 s */
        printf("  %-10s %6.0f / %6.0f\n", modes[m], sum_us / n_blocks, max_us);
        midi(0xB0, 123, 0);
        render(60, NULL, NULL);
    }

    /* 32 voices (the Voices ceiling) on the heaviest modes. */
    const char *heavy[] = { "Off", "Moog", "OB-Xa", "Wasp", "TB-303", "VCS3", "Sherman" };
    api->set_param(inst, "voices", "32");
    printf("\n32 held voices + Drive, avg / max render_block (us, budget 2902):\n");
    for (int m = 0; m < (int)(sizeof heavy / sizeof heavy[0]); m++) {
        api->set_param(inst, "flt_mode", heavy[m]);
        for (int k = 0; k < 32; k++) midi(0x90, 30 + k * 2, 100);
        render(20, NULL, NULL);
        max_us = 0; sum_us = 0; n_blocks = 0;
        render(345, NULL, NULL);
        printf("  %-10s %6.0f / %6.0f\n", heavy[m], sum_us / n_blocks, max_us);
        midi(0xB0, 123, 0);
        render(60, NULL, NULL);
    }

    /* Filter envelope and HP filter: their cost on top of LP 12, 16 voices. */
    struct { const char *hp_mode, *hp_cut, *env; } fx[] = {
        { "Off", "0", "0" }, { "Off", "0", "0.5" },
        { "HP 6", "0.3", "0" }, { "HP 12", "0.3", "0" }, { "Ladder HP", "0.3", "0" }, { "MS-20 HP", "0.3", "0" },
        { "HP 12", "0.3", "0.5" }, { "MS-20 HP", "0.3", "0.5" },
    };
    api->set_param(inst, "voices", "16");
    api->set_param(inst, "flt_mode", "LP 12");
    api->set_param(inst, "at_vibrato", "0.5");             /* pressure path on too */
    printf("\nLP 12, 16 held voices: HP mode / Env Amount, avg / max render_block (us):\n");
    for (int m = 0; m < (int)(sizeof fx / sizeof fx[0]); m++) {
        api->set_param(inst, "hp_mode", fx[m].hp_mode);
        api->set_param(inst, "hp_cutoff", fx[m].hp_cut);
        api->set_param(inst, "flt_env", fx[m].env);
        for (int k = 0; k < 16; k++) midi(0x90, 36 + k * 3, 100);
        midi(0xD0, 100, 0);
        render(20, NULL, NULL);
        max_us = 0; sum_us = 0; n_blocks = 0;
        render(345, NULL, NULL);
        printf("  %-10s env %-4s %6.0f / %6.0f\n", fx[m].hp_mode, fx[m].env, sum_us / n_blocks, max_us);
        midi(0xB0, 123, 0);
        midi(0xD0, 0, 0);
        render(60, NULL, NULL);
    }

    /* Worst case under the cap: Sherman + MS-20 HP + envelope, 32 voices asked. */
    api->set_param(inst, "voices", "32");
    api->set_param(inst, "flt_mode", "Sherman");
    api->set_param(inst, "hp_mode", "MS-20 HP");
    api->set_param(inst, "flt_env", "0.5");
    for (int k = 0; k < 32; k++) midi(0x90, 30 + k * 2, 100);
    render(20, NULL, NULL);
    max_us = 0; sum_us = 0; n_blocks = 0;
    render(345, NULL, NULL);
    printf("  Sherman + MS-20 HP + env, 32 asked: %6.0f / %6.0f\n", sum_us / n_blocks, max_us);
    midi(0xB0, 123, 0);
    render(60, NULL, NULL);

    api->destroy_instance(inst);
    printf("\n%d patches, %d problem(s), slowest load %.0f ms\n", patches, fails, worst_load * 1e3);
    return fails ? 2 : 0;
}
