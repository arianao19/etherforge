CC ?= cc
# -Werror opt-in (make WERROR=-Werror): new compilers add warnings.
WERROR ?=
# Old toolchains: make STD=-std=c99 (gcc < 4.7, Xcode 3); glibc < 2.17 also
# needs LDLIBS=-lrt for clock_gettime.
STD ?= -std=c11
LDLIBS ?=
CFLAGS = -O2 $(STD) -Wall -Wextra $(WERROR) -pedantic -D_FILE_OFFSET_BITS=64 $(CPPFLAGS)

test_fmdsp: test_fmdsp.c fmdsp.c fmdsp.h
	$(CC) $(CFLAGS) -o $@ test_fmdsp.c fmdsp.c $(LDLIBS)

fmdsp_cli: fmdsp_cli.c fmdsp.c fmdsp.h
	$(CC) $(CFLAGS) -o $@ fmdsp_cli.c fmdsp.c $(LDLIBS)

.PHONY: test
test: test_fmdsp fmdsp_cli
	./test_fmdsp
	sh test_cli.sh

.PHONY: clean
clean:
	rm -f test_fmdsp fmdsp_cli
	rm -rf *.dSYM
