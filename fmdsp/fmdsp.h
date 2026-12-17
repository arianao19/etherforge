#ifndef FMDSP_H
#define FMDSP_H

// Lock-free parameter hand-off. Only relaxed loads/stores of aligned int32
// are used, which every supported CPU performs single-copy atomically, so
// compilers without <stdatomic.h> (C99, gcc < 4.9) fall back to volatile.
// Some C11 compilers ship without the header (clang 3.4 on FreeBSD 9).
#if defined(__has_include)
#if !__has_include(<stdatomic.h>)
#define FMDSP_NO_STDATOMIC_H 1
#endif
#endif
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L &&        \
    !defined(__STDC_NO_ATOMICS__) && !defined(FMDSP_NO_STDATOMIC_H) &&  \
    (defined(__clang__) || !defined(__GNUC__) ||                       \
     __GNUC__ * 100 + __GNUC_MINOR__ >= 409)
#define FMDSP_ATOMIC _Atomic
#define FMDSP_STDATOMIC 1
#else
#define FMDSP_ATOMIC volatile
#define FMDSP_STDATOMIC 0
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    FMDSP_OPS = 6,
    FMDSP_PARAM_COUNT = FMDSP_OPS * 2,
    FMDSP_RATIO_ONE_Q16 = 65536,
    FMDSP_RATIO_MAX_Q16 = 32 * 65536,
    FMDSP_LEVEL_MAX_Q15 = 32767,
    FMDSP_SAMPLE_RATE_MIN = 8000,
    FMDSP_SAMPLE_RATE_MAX = 192000,
    FMDSP_ENV_MAX_FRAMES = 10000000
};

typedef struct {
    int32_t ratio_q16[FMDSP_OPS];
    int32_t level_q15[FMDSP_OPS];
    uint32_t attack_frames;
    uint32_t release_frames;
} FmdspPatch;

typedef struct {
    FMDSP_ATOMIC int32_t params[FMDSP_PARAM_COUNT];
    FMDSP_ATOMIC int32_t attack_frames;
    FMDSP_ATOMIC int32_t release_frames;
} FmdspLive;

typedef struct {
    uint32_t sample_rate;
    uint32_t phase[FMDSP_OPS];
    uint32_t env_pos;
    int32_t env_level_q15;
    bool releasing;
    uint32_t release_pos;
    int32_t release_start_q15;
} FmdspVoice;

// A patch is the sound only; the sample rate belongs to the voice.
bool fmdsp_patch_init_default(FmdspPatch *patch);
bool fmdsp_patch_validate(const FmdspPatch *patch);
bool fmdsp_patch_set_op(FmdspPatch *patch, unsigned op, int32_t ratio_q16,
                        int32_t level_q15);
bool fmdsp_patch_set_envelope(FmdspPatch *patch, uint32_t attack_frames,
                              uint32_t release_frames);
bool fmdsp_live_init(FmdspLive *live, const FmdspPatch *patch);
bool fmdsp_live_publish(FmdspLive *live, const FmdspPatch *patch);
bool fmdsp_live_set(FmdspLive *live, unsigned op, int32_t ratio_q16,
                    int32_t level_q15);
bool fmdsp_live_set_envelope(FmdspLive *live, uint32_t attack_frames,
                             uint32_t release_frames);
bool fmdsp_voice_init(FmdspVoice *voice, uint32_t sample_rate);
void fmdsp_voice_reset(FmdspVoice *voice);
void fmdsp_voice_release(FmdspVoice *voice);
bool fmdsp_render(FmdspVoice *voice, const FmdspLive *live,
                  uint32_t base_hz_q16, int16_t *out, size_t frames);

#endif
