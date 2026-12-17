#define _POSIX_C_SOURCE 200809L
#include "fmdsp.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s --frames N [--rate HZ] [--freq HZ] "
            "[--attack N] [--release N] [--release-at N] "
            "[--op OP:RATIO_Q16:LEVEL_Q15]... [--out PATH]\n",
            program);
}

static bool parse_u64(const char *text, uint64_t max, uint64_t *value)
{
    if (!text || !*text || !value)
        return false;
    uint64_t result = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return false;
        result = result * 10u + (uint64_t)(*text - '0');
        if (result > max)
            return false;
    }
    *value = result;
    return true;
}

static bool parse_uint_field(const char **cursor, uint64_t max,
                             uint64_t *value)
{
    const char *start = *cursor;
    const char *end = strchr(start, ':');
    size_t len = end ? (size_t)(end - start) : strlen(start);
    if (!len || len >= 32)
        return false;
    char token[32];
    memcpy(token, start, len);
    token[len] = 0;
    if (!parse_u64(token, max, value))
        return false;
    *cursor = end ? end + 1 : start + len;
    return true;
}

static bool parse_op(const char *text, FmdspPatch *patch)
{
    uint64_t op = 0, ratio = 0, level = 0;
    const char *cursor = text;
    if (!parse_uint_field(&cursor, FMDSP_OPS - 1, &op) || !*cursor ||
        !parse_uint_field(&cursor, FMDSP_RATIO_MAX_Q16, &ratio) ||
        !*cursor ||
        !parse_uint_field(&cursor, FMDSP_LEVEL_MAX_Q15, &level) ||
        *cursor)
        return false;
    return fmdsp_patch_set_op(patch, (unsigned)op, (int32_t)ratio,
                              (int32_t)level);
}

static bool render_range(FmdspVoice *voice, const FmdspLive *live,
                         uint32_t base_hz_q16, uint64_t frames, FILE *out)
{
    int16_t block[256];
    uint8_t bytes[256 * 2];
    while (frames) {
        size_t count = frames > 256 ? 256 : (size_t)frames;
        if (!fmdsp_render(voice, live, base_hz_q16, block, count))
            return false;
        for (size_t i = 0; i < count; i++) {
            uint16_t sample = (uint16_t)block[i];
            bytes[i * 2] = (uint8_t)(sample & 0xffu);
            bytes[i * 2 + 1] = (uint8_t)(sample >> 8);
        }
        if (fwrite(bytes, 1, count * 2, out) != count * 2)
            return false;
        frames -= count;
    }
    return true;
}

int main(int argc, char **argv)
{
    uint64_t frames = 0, rate = 48000, freq = 440;
    uint64_t attack = 0, release = 0, release_at = 0;
    bool has_frames = false, has_release_at = false;
    const char *output_path = NULL;
    FmdspPatch patch;
    if (!fmdsp_patch_init_default(&patch))
        return 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--frames")) {
            if (++i >= argc || !parse_u64(argv[i], UINT32_MAX, &frames) ||
                !frames) {
                usage(argv[0]);
                return 2;
            }
            has_frames = true;
        } else if (!strcmp(argv[i], "--rate")) {
            if (++i >= argc || !parse_u64(argv[i], FMDSP_SAMPLE_RATE_MAX,
                                           &rate) ||
                rate < FMDSP_SAMPLE_RATE_MIN) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--freq")) {
            if (++i >= argc || !parse_u64(argv[i], UINT32_MAX >> 16, &freq) ||
                !freq) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--attack")) {
            if (++i >= argc || !parse_u64(argv[i], FMDSP_ENV_MAX_FRAMES,
                                           &attack)) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--release")) {
            if (++i >= argc || !parse_u64(argv[i], FMDSP_ENV_MAX_FRAMES,
                                           &release)) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--release-at")) {
            if (++i >= argc || !parse_u64(argv[i], UINT32_MAX, &release_at)) {
                usage(argv[0]);
                return 2;
            }
            has_release_at = true;
        } else if (!strcmp(argv[i], "--op")) {
            if (++i >= argc || !parse_op(argv[i], &patch)) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--out")) {
            if (++i >= argc) {
                usage(argv[0]);
                return 2;
            }
            output_path = argv[i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (!has_frames) {
        usage(argv[0]);
        return 2;
    }
    FmdspLive live;
    FmdspVoice voice;
    if (!fmdsp_voice_init(&voice, (uint32_t)rate) ||
        !fmdsp_patch_validate(&patch) ||
        !fmdsp_patch_set_envelope(&patch, (uint32_t)attack,
                                  (uint32_t)release)) {
        usage(argv[0]);
        return 2;
    }
    if (!fmdsp_live_init(&live, &patch))
        return 1;
    FILE *out = output_path ? fopen(output_path, "wb") : stdout;
    if (!out) {
        perror("fopen");
        return 1;
    }
    bool ok = true;
    uint32_t base = (uint32_t)(freq << 16);
    uint64_t first = frames;
    if (has_release_at && release_at < frames)
        first = release_at;
    if (!render_range(&voice, &live, base, first, out))
        ok = false;
    if (ok && has_release_at && release_at <= frames) {
        fmdsp_voice_release(&voice);
        if (!render_range(&voice, &live, base, frames - first, out))
            ok = false;
    }
    if (output_path) {
        if (fclose(out) != 0)
            ok = false;
    } else if (fflush(out) != 0) {
        ok = false;
    }
    return ok ? 0 : 1;
}
