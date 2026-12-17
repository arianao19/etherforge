CC ?= cc
# -Werror opt-in (make WERROR=-Werror): new compilers add warnings.
WERROR ?=
# Old toolchains: make STD=-std=c99 (gcc < 4.7, Xcode 3); glibc < 2.17 also
# needs LDLIBS=-lrt for clock_gettime.
STD ?= -std=c11
LDLIBS ?=
CFLAGS = -O2 $(STD) -Wall -Wextra $(WERROR) -pedantic $(CPPFLAGS)

probe: probe.c frame.h monotime.h transport.h transport.c
	$(CC) $(CFLAGS) -o $@ probe.c transport.c $(LDLIBS)

test_frame: test_frame.c frame.h monotime.h
	$(CC) $(CFLAGS) -o $@ test_frame.c $(LDLIBS)

test_transport: test_transport.c transport.c transport.h frame.h
	$(CC) $(CFLAGS) -o $@ test_transport.c transport.c $(LDLIBS)

.PHONY: test
test: test_frame test_transport probe
	./test_frame
	./test_transport

.PHONY: test-probe
test-probe: probe
	sh test_probe.sh

.PHONY: clean
clean:
	rm -f probe test_frame test_transport
	rm -rf *.dSYM
