/* Host-side test harness (native gcc). Loads the DSP as a translation unit and:
 *   dump      -> prints {"chain_params":[...],"ui_hierarchy":{...}} for module.json
 *   selftest  -> state round-trip, unknown key, note render smoke test */
#include "../src/dsp/samplesynth.c"
#include <assert.h>

static char big[131072];
static char st0[64];

int main(int argc, char **argv) {
    plugin_api_v2_t *api = move_plugin_init_v2(NULL);
    void *s = api->create_instance(".", "");
    if (argc > 1 && !strcmp(argv[1], "dump")) {
        printf("{\"chain_params\":");
        assert(api->get_param(s, "chain_params", big, sizeof big) > 0);
        printf("%s,\"ui_hierarchy\":", big);
        assert(api->get_param(s, "ui_hierarchy", big, sizeof big) > 0);
        printf("%s}\n", big);
        return 0;
    }
    /* unknown key */
    assert(api->get_param(s, "cutoff:base", big, sizeof big) == -1);
    /* enum by name and index, time enum, float */
    api->set_param(s, "flt_mode", "Ladder");
    api->get_param(s, "flt_mode", big, sizeof big); assert(!strcmp(big, "Ladder"));
    api->set_param(s, "arp_rate", "3");
    api->get_param(s, "arp_rate", big, sizeof big); assert(!strcmp(big, "1/2"));
    /* unknown option names are ignored, real ones apply */
    api->get_param(s, "attack", st0, sizeof st0);
    api->set_param(s, "attack", "120 ms");
    api->get_param(s, "attack", big, sizeof big); assert(!strcmp(big, st0));
    api->set_param(s, "attack", g_time_opts[time_idx_for_ms(120.0f)]);
    api->get_param(s, "attack", big, sizeof big); printf("attack=%s\n", big);
    assert(!strcmp(big, g_time_opts[time_idx_for_ms(120.0f)]));
    api->set_param(s, "attack", g_time_opts[time_idx_for_ms(2.0f)]);   /* back to default */
    api->set_param(s, "cutoff", "0.25");
    /* state round-trip, pretty-printed like the host re-saves it */
    char st[8192];
    int n = api->get_param(s, "state", st, sizeof st);
    assert(n > 0 && n < 4096);
    printf("state (%d bytes): %.160s...\n", n, st);
    void *s2 = api->create_instance(".", "");
    char pretty[16384]; int j = 0;
    for (int i = 0; st[i]; i++) { pretty[j++] = st[i]; if (st[i] == ':') pretty[j++] = ' '; if (st[i] == ',') { pretty[j++] = '\n'; pretty[j++] = ' '; } }
    pretty[j] = 0;
    api->set_param(s2, "state", pretty);
    char st2[8192];
    api->get_param(s2, "state", st2, sizeof st2);
    assert(!strcmp(st, st2));
    /* chain_params fits the 64 KB author budget */
    n = api->get_param(s, "chain_params", big, sizeof big);
    printf("chain_params %d bytes\n", n);
    assert(n > 0 && n < 65536);
    /* render smoke test: note on, audio nonzero, note off decays to silence */
    int16_t out[256]; int peak = 0;
    uint8_t on[3] = {0x90, 60, 100}, off[3] = {0x80, 60, 0};
    api->on_midi(s, on, 3, 0);
    for (int b = 0; b < 50; b++) { api->render_block(s, out, 128); for (int i = 0; i < 256; i++) if (abs(out[i]) > peak) peak = abs(out[i]); }
    assert(peak > 1000);
    api->on_midi(s, off, 3, 0);
    for (int b = 0; b < 2000; b++) api->render_block(s, out, 128);
    peak = 0; for (int i = 0; i < 256; i++) if (abs(out[i]) > peak) peak = abs(out[i]);
    assert(peak == 0);
    api->destroy_instance(s); api->destroy_instance(s2);
    printf("selftest OK\n");
    return 0;
}
