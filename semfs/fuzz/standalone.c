// Replays files through a harness without libFuzzer, so the corpus runs
// under any C11 compiler: fuzz/replay_NAME FILE...

#include "fuzz.h"

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) {
            perror(argv[i]);
            return 1;
        }
        size_t len = 0, cap = 4096;
        uint8_t *buf = malloc(cap);
        size_t n;
        while (buf && (n = fread(buf + len, 1, cap - len, f)) > 0)
            if ((len += n) == cap)
                buf = realloc(buf, cap *= 2);
        if (!buf || ferror(f)) {
            perror(argv[i]);
            return 1;
        }
        fclose(f);
        // An exact copy, so a read past the end is one past the input.
        uint8_t *exact = malloc(len ? len : 1);
        if (!exact)
            return 1;
        for (size_t j = 0; j < len; j++)
            exact[j] = buf[j];
        free(buf);
        LLVMFuzzerTestOneInput(exact, len);
        free(exact);
    }
    printf("%s: %d inputs\n", argv[0], argc - 1);
    return 0;
}
