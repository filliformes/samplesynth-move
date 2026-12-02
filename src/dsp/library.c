/* SampleSynth library index loader. Author: Filliformes · License: MIT
 *
 * A deliberately small JSON reader: it walks the one document shape the
 * importer writes ({"synths":[{"name","dir","patches":[{...}]}]}) and skips
 * anything else, so unknown keys added by later importer versions are harmless. */
#include "library.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct { const char *p, *end; } jcur_t;

static void ws(jcur_t *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\n' || *c->p == '\r' || *c->p == '\t')) c->p++;
}

static int peek(jcur_t *c) { ws(c); return c->p < c->end ? *c->p : 0; }

/* Read a JSON string into out (UTF-8 bytes kept, \uXXXX outside ASCII → '?'). */
static int jstr(jcur_t *c, char *out, int n) {
    if (peek(c) != '"') return 0;
    c->p++;
    int i = 0;
    while (c->p < c->end && *c->p != '"') {
        char ch = *c->p++;
        if (ch == '\\' && c->p < c->end) {
            char e = *c->p++;
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'u': {
                unsigned v = 0;
                for (int k = 0; k < 4 && c->p < c->end; k++, c->p++) {
                    char h = *c->p;
                    v = v * 16 + (unsigned)((h >= '0' && h <= '9') ? h - '0' : ((h | 32) - 'a' + 10));
                }
                ch = v < 128 ? (char)v : '?';
                break;
            }
            default: ch = e;
            }
        }
        if (out && i < n - 1) out[i++] = ch;
    }
    if (out) out[i] = 0;
    if (c->p < c->end) c->p++;
    return 1;
}

static void jskip(jcur_t *c);

static void jskip_container(jcur_t *c, char open, char close) {
    c->p++;
    while (peek(c) && peek(c) != close) {
        if (open == '{') { jstr(c, NULL, 0); if (peek(c) == ':') c->p++; }
        jskip(c);
        if (peek(c) == ',') c->p++;
    }
    if (c->p < c->end) c->p++;
}

static void jskip(jcur_t *c) {
    int ch = peek(c);
    if (ch == '"') jstr(c, NULL, 0);
    else if (ch == '{') jskip_container(c, '{', '}');
    else if (ch == '[') jskip_container(c, '[', ']');
    else while (c->p < c->end && *c->p != ',' && *c->p != '}' && *c->p != ']') c->p++;
}

static double jnum(jcur_t *c) {
    ws(c);
    char *e;
    double v = strtod(c->p, &e);
    if (e == c->p) { jskip(c); return 0; }
    c->p = e;
    return v;
}

static int jbool(jcur_t *c) {
    ws(c);
    int v = (c->end - c->p >= 4 && strncmp(c->p, "true", 4) == 0);
    jskip(c);
    return v;
}

/* Iterate an object: calls fn(key) with the cursor on the value; fn must consume it. */
#define JOBJ(c, keybuf, body)                                    \
    if (peek(c) == '{') {                                        \
        (c)->p++;                                                \
        while (peek(c) && peek(c) != '}') {                      \
            if (!jstr(c, keybuf, sizeof keybuf)) break;          \
            if (peek(c) == ':') (c)->p++;                        \
            body                                                 \
            if (peek(c) == ',') (c)->p++;                        \
        }                                                        \
        if ((c)->p < (c)->end) (c)->p++;                         \
    } else jskip(c);

#define JARR(c, body)                                            \
    if (peek(c) == '[') {                                        \
        (c)->p++;                                                \
        while (peek(c) && peek(c) != ']') {                      \
            body                                                 \
            if (peek(c) == ',') (c)->p++;                        \
        }                                                        \
        if ((c)->p < (c)->end) (c)->p++;                         \
    } else jskip(c);

static void parse_patch(jcur_t *c, lib_patch_t *p) {
    char k[32];
    JOBJ(c, k, {
        if (!strcmp(k, "dir")) jstr(c, p->dir, sizeof p->dir);
        else if (!strcmp(k, "name")) jstr(c, p->name, sizeof p->name);
        else if (!strcmp(k, "gain_db")) p->gain_db = (float)jnum(c);
        else if (!strcmp(k, "bytes")) p->bytes = (long)jnum(c);
        else if (!strcmp(k, "mono")) p->mono = jbool(c);
        else jskip(c);
    })
}

static void parse_synth(jcur_t *c, lib_synth_t *s) {
    char k[32];
    JOBJ(c, k, {
        if (!strcmp(k, "name")) jstr(c, s->name, sizeof s->name);
        else if (!strcmp(k, "dir")) jstr(c, s->dir, sizeof s->dir);
        else if (!strcmp(k, "patches")) {
            JARR(c, {
                if (s->n_patches < LIB_MAX_PATCHES) {
                    lib_patch_t *p = &s->patches[s->n_patches];
                    memset(p, 0, sizeof *p);
                    parse_patch(c, p);
                    if (p->dir[0]) s->n_patches++;
                } else jskip(c);
            })
        } else jskip(c);
    })
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

lib_t *lib_load(const char *root) {
    lib_t *lib = calloc(1, sizeof(lib_t));
    if (!lib) return NULL;
    char path[512];
    snprintf(path, sizeof path, "%s/index.json", root);
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(lib->error, sizeof lib->error, "No index.json"); return lib; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (n > 0 && n < 64L * 1024 * 1024) ? malloc((size_t)n) : NULL;
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(buf);
        snprintf(lib->error, sizeof lib->error, "Cannot read index.json");
        return lib;
    }
    fclose(f);

    jcur_t c = { buf, buf + n };
    char k[32];
    JOBJ(&c, k, {
        if (!strcmp(k, "synths")) {
            JARR(&c, {
                if (lib->n_synths < LIB_MAX_SYNTHS) {
                    lib_synth_t *s = &lib->synths[lib->n_synths];
                    memset(s, 0, sizeof *s);
                    parse_synth(&c, s);
                    if (!s->dir[0]) memcpy(s->dir, s->name, sizeof s->dir);
                    snprintf(path, sizeof path, "%s/library/%s", root, s->dir);
                    if (s->n_patches > 0 && is_dir(path)) lib->n_synths++;
                } else jskip(&c);
            })
        } else jskip(&c);
    })
    free(buf);
    if (lib->n_synths == 0 && !lib->error[0]) snprintf(lib->error, sizeof lib->error, "Library is empty");
    return lib;
}
