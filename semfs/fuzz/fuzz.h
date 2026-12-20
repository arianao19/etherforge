#ifndef SF_FUZZ_H
#define SF_FUZZ_H

// Shared by the harnesses: libFuzzer's entry point, and a check that aborts
// in every build, so a broken invariant is a crash the fuzzer keeps.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__,        \
                    __LINE__, #c);                                        \
            abort();                                                      \
        }                                                                 \
    } while (0)

#endif
