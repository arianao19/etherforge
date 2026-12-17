#include "fmdsp.h"

#if FMDSP_STDATOMIC
#include <stdatomic.h>
#else // private shim, kept out of the public header's namespace
#define atomic_init(object, value) ((void)(*(object) = (value)))
#define atomic_store_explicit(object, value, order) ((void)(*(object) = (value)))
#define atomic_load_explicit(object, order) (*(object))
#endif

#include <string.h>

static const int16_t sine_quarter[65] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602,
    6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static int32_t sine_256(unsigned index)
{
    unsigned quadrant = index >> 6;
    unsigned position = index & 63u;
    if (quadrant == 0)
        return sine_quarter[position];
    if (quadrant == 1)
        return sine_quarter[64 - position];
    if (quadrant == 2)
        return -sine_quarter[position];
    return -sine_quarter[64 - position];
}

static int32_t sine_phase(uint32_t phase)
{
    unsigned index = phase >> 24;
    unsigned fraction = (phase >> 16) & 0xffu;
    int32_t left = sine_256(index);
    int32_t right = sine_256((index + 1u) & 0xffu);
    return left + (int32_t)(((int64_t)(right - left) * fraction) / 256);
}

static int32_t clamp_ratio(int32_t value)
{
    if (value < 0)
        return 0;
    if (value > FMDSP_RATIO_MAX_Q16)
        return FMDSP_RATIO_MAX_Q16;
    return value;
}

static int32_t clamp_level(int32_t value)
{
    if (value < 0)
        return 0;
    if (value > FMDSP_LEVEL_MAX_Q15)
        return FMDSP_LEVEL_MAX_Q15;
    return value;
}

static bool valid_rate(uint32_t sample_rate)
{
    return sample_rate >= FMDSP_SAMPLE_RATE_MIN &&
           sample_rate <= FMDSP_SAMPLE_RATE_MAX;
}

bool fmdsp_patch_init_default(FmdspPatch *patch)
{
    if (!patch)
        return false;
    memset(patch, 0, sizeof *patch);
    for (unsigned op = 0; op < FMDSP_OPS; op++)
        patch->ratio_q16[op] = FMDSP_RATIO_ONE_Q16;
    patch->level_q15[1] = 16000;
    return true;
}

bool fmdsp_patch_validate(const FmdspPatch *patch)
{
    if (!patch || patch->attack_frames > FMDSP_ENV_MAX_FRAMES ||
        patch->release_frames > FMDSP_ENV_MAX_FRAMES)
        return false;
    for (unsigned op = 0; op < FMDSP_OPS; op++) {
        if (patch->ratio_q16[op] < 0 ||
            patch->ratio_q16[op] > FMDSP_RATIO_MAX_Q16 ||
            patch->level_q15[op] < 0 ||
            patch->level_q15[op] > FMDSP_LEVEL_MAX_Q15)
            return false;
    }
    return true;
}

bool fmdsp_patch_set_op(FmdspPatch *patch, unsigned op, int32_t ratio_q16,
                        int32_t level_q15)
{
    if (!patch || op >= FMDSP_OPS || ratio_q16 < 0 ||
        ratio_q16 > FMDSP_RATIO_MAX_Q16 || level_q15 < 0 ||
        level_q15 > FMDSP_LEVEL_MAX_Q15)
        return false;
    patch->ratio_q16[op] = ratio_q16;
    patch->level_q15[op] = level_q15;
    return true;
}

bool fmdsp_patch_set_envelope(FmdspPatch *patch, uint32_t attack_frames,
                              uint32_t release_frames)
{
    if (!patch || attack_frames > FMDSP_ENV_MAX_FRAMES ||
        release_frames > FMDSP_ENV_MAX_FRAMES)
        return false;
    patch->attack_frames = attack_frames;
    patch->release_frames = release_frames;
    return true;
}

static void publish_param(FmdspLive *live, unsigned index, int32_t value)
{
    atomic_store_explicit(&live->params[index], value, memory_order_relaxed);
}

static void publish_envelope(FmdspLive *live, int32_t attack, int32_t release)
{
    atomic_store_explicit(&live->attack_frames, attack, memory_order_relaxed);
    atomic_store_explicit(&live->release_frames, release,
                          memory_order_relaxed);
}

bool fmdsp_live_init(FmdspLive *live, const FmdspPatch *patch)
{
    if (!live || !fmdsp_patch_validate(patch))
        return false;
    for (unsigned op = 0; op < FMDSP_OPS; op++) {
        atomic_init(&live->params[op * 2], patch->ratio_q16[op]);
        atomic_init(&live->params[op * 2 + 1], patch->level_q15[op]);
    }
    atomic_init(&live->attack_frames, (int32_t)patch->attack_frames);
    atomic_init(&live->release_frames, (int32_t)patch->release_frames);
    return true;
}

bool fmdsp_live_publish(FmdspLive *live, const FmdspPatch *patch)
{
    if (!live || !fmdsp_patch_validate(patch))
        return false;
    for (unsigned op = 0; op < FMDSP_OPS; op++) {
        publish_param(live, op * 2, patch->ratio_q16[op]);
        publish_param(live, op * 2 + 1, patch->level_q15[op]);
    }
    publish_envelope(live, (int32_t)patch->attack_frames,
                     (int32_t)patch->release_frames);
    return true;
}

bool fmdsp_live_set(FmdspLive *live, unsigned op, int32_t ratio_q16,
                    int32_t level_q15)
{
    if (!live || op >= FMDSP_OPS || ratio_q16 < 0 ||
        ratio_q16 > FMDSP_RATIO_MAX_Q16 || level_q15 < 0 ||
        level_q15 > FMDSP_LEVEL_MAX_Q15)
        return false;
    publish_param(live, op * 2, ratio_q16);
    publish_param(live, op * 2 + 1, level_q15);
    return true;
}

bool fmdsp_live_set_envelope(FmdspLive *live, uint32_t attack_frames,
                             uint32_t release_frames)
{
    if (!live || attack_frames > FMDSP_ENV_MAX_FRAMES ||
        release_frames > FMDSP_ENV_MAX_FRAMES)
        return false;
    publish_envelope(live, (int32_t)attack_frames, (int32_t)release_frames);
    return true;
}

bool fmdsp_voice_init(FmdspVoice *voice, uint32_t sample_rate)
{
    if (!voice || !valid_rate(sample_rate))
        return false;
    memset(voice, 0, sizeof *voice);
    voice->sample_rate = sample_rate;
    return true;
}

void fmdsp_voice_reset(FmdspVoice *voice)
{
    if (!voice)
        return;
    memset(voice->phase, 0, sizeof voice->phase);
    voice->env_pos = 0;
    voice->env_level_q15 = 0;
    voice->releasing = false;
    voice->release_pos = 0;
    voice->release_start_q15 = 0;
}

void fmdsp_voice_release(FmdspVoice *voice)
{
    if (!voice)
        return;
    voice->releasing = true;
    voice->release_pos = 0;
    voice->release_start_q15 = voice->env_level_q15;
}

bool fmdsp_render(FmdspVoice *voice, const FmdspLive *live,
                  uint32_t base_hz_q16, int16_t *out, size_t frames)
{
    if (!voice || !live || !voice->sample_rate || (!out && frames))
        return false;
    // C11 as first published takes a non-const pointer for atomic loads
    // (const came with DR 459 in C17); a load never writes, so this is safe.
    FmdspLive *shared = (FmdspLive *)live;
    int32_t ratio[FMDSP_OPS], level[FMDSP_OPS];
    for (unsigned op = 0; op < FMDSP_OPS; op++) {
        ratio[op] = clamp_ratio(atomic_load_explicit(
            &shared->params[op * 2], memory_order_relaxed));
        level[op] = clamp_level(atomic_load_explicit(
            &shared->params[op * 2 + 1], memory_order_relaxed));
    }
    int32_t attack = atomic_load_explicit(&shared->attack_frames,
                                          memory_order_relaxed);
    int32_t release = atomic_load_explicit(&shared->release_frames,
                                           memory_order_relaxed);
    if (attack < 0)
        attack = 0;
    if (attack > FMDSP_ENV_MAX_FRAMES)
        attack = FMDSP_ENV_MAX_FRAMES;
    if (release < 0)
        release = 0;
    if (release > FMDSP_ENV_MAX_FRAMES)
        release = FMDSP_ENV_MAX_FRAMES;
    uint32_t increment[FMDSP_OPS];
    for (unsigned op = 0; op < FMDSP_OPS; op++) {
        uint64_t product = (uint64_t)base_hz_q16 * (uint64_t)ratio[op];
        increment[op] = (uint32_t)(product / voice->sample_rate);
    }
    for (size_t frame = 0; frame < frames; frame++) {
        if (voice->releasing) {
            if (voice->release_pos >= (uint32_t)release) {
                voice->env_level_q15 = 0;
            } else {
                uint32_t left = (uint32_t)release - voice->release_pos;
                voice->env_level_q15 =
                    (int32_t)(((int64_t)voice->release_start_q15 * left) /
                              (release ? release : 1));
                voice->release_pos++;
            }
        } else if (!attack) {
            voice->env_level_q15 = 32768;
        } else if (voice->env_pos < (uint32_t)attack) {
            voice->env_pos++;
            voice->env_level_q15 =
                (int32_t)(((int64_t)voice->env_pos * 32768) / attack);
        } else {
            voice->env_level_q15 = 32768;
        }
        int32_t mix = 0;
        for (unsigned pair = 0; pair < FMDSP_OPS / 2; pair++) {
            unsigned modulator = pair * 2;
            unsigned carrier = modulator + 1;
            voice->phase[modulator] += increment[modulator];
            int32_t mod_sin = sine_phase(voice->phase[modulator]);
            int32_t mod_out =
                (int32_t)(((int64_t)mod_sin * level[modulator]) / 32768);
            uint32_t mod_phase = (uint32_t)mod_out << 17;
            voice->phase[carrier] += increment[carrier];
            int32_t car_sin =
                sine_phase(voice->phase[carrier] + mod_phase);
            int32_t car_out =
                (int32_t)(((int64_t)car_sin * level[carrier]) / 32768);
            mix += car_out;
        }
        mix = (int32_t)(((int64_t)mix * voice->env_level_q15) / 32768);
        if (mix > 32767)
            mix = 32767;
        if (mix < -32768)
            mix = -32768;
        out[frame] = (int16_t)mix;
    }
    return true;
}
