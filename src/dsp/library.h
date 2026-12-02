/* SampleSynth library index (index.json written by tools/sfm_import.py).
 * Author: Filliformes · License: MIT
 *
 * Loaded on the loader/worker thread only, never on the audio callback.
 * The audio callback only READS a published lib_t. */
#ifndef SAMPLESYNTH_LIBRARY_H
#define SAMPLESYNTH_LIBRARY_H

#define LIB_MAX_SYNTHS   64
#define LIB_MAX_PATCHES  128     /* per synth: the host's MAX_ENUM_OPTIONS */
#define LIB_NAME_LEN     64

typedef struct {
    char  dir[LIB_NAME_LEN];     /* folder name = display name = state key */
    char  name[LIB_NAME_LEN];
    float gain_db;               /* level-match trim from the importer */
    long  bytes;
    int   mono;
} lib_patch_t;

typedef struct {
    char        name[LIB_NAME_LEN];
    char        dir[LIB_NAME_LEN];
    int         n_patches;
    lib_patch_t patches[LIB_MAX_PATCHES];
} lib_synth_t;

typedef struct {
    int         n_synths;
    lib_synth_t synths[LIB_MAX_SYNTHS];
    char        error[128];      /* empty when the index loaded fine */
} lib_t;

/* Parse <root>/index.json. Synths whose folder is missing under <root>/library
 * are skipped (a partial push still sends the full index). Always returns a
 * heap lib_t (possibly with n_synths == 0 and error set); free with free(). */
lib_t *lib_load(const char *root);

#endif
