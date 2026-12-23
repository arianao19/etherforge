CC ?= cc
WB_DIR ?= ../wirebus
CHRONO_DIR ?= ../chrono
# -Werror opt-in (make WERROR=-Werror): new compilers add warnings.
WERROR ?=
# Old toolchains: make STD=-std=c99 (gcc < 4.7, Xcode 3); glibc < 2.17 also
# needs LDLIBS=-lrt for clock_gettime.
STD ?= -std=c11
# Windows (mingw-w64): Winsock and BCrypt; -static so the .exe files need
# no DLL beyond the system ones. BSD make expands the nested name too.
LDLIBS_Windows_NT = -static -lws2_32 -lbcrypt
LDLIBS ?= $(LDLIBS_$(OS))
CFLAGS = -O2 $(STD) -Wall -Wextra $(WERROR) -pedantic -D_FILE_OFFSET_BITS=64 $(CPPFLAGS) -I$(WB_DIR)

test_auth: test_auth.c auth.c auth.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_auth.c auth.c $(WB_DIR)/os_win.c $(LDLIBS)

test_wal: test_wal.c wal.c wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_wal.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_index: test_index.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_index.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_p9: test_p9.c p9.c index.c wal.c p9.h index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_p9.c p9.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_p9_server: test_p9_server.c p9_server.c p9.c index.c wal.c p9_server.h p9.h index.h wal.h semfsd $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_p9_server.c p9_server.c p9.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_sync: test_sync.c sync.c wal.c index.c sync.h wal.h index.h $(WB_DIR)/transport.c $(WB_DIR)/transport.h $(WB_DIR)/frame.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_sync.c sync.c wal.c index.c $(WB_DIR)/transport.c $(WB_DIR)/os_win.c $(LDLIBS)

semfsd: semfsd.c auth.c p9_server.c p9.c nfs.c sync.c index.c wal.c auth.h p9_server.h p9.h nfs.h sync.h index.h wal.h $(WB_DIR)/transport.c $(WB_DIR)/transport.h $(WB_DIR)/frame.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ semfsd.c auth.c p9_server.c p9.c nfs.c sync.c index.c wal.c $(WB_DIR)/transport.c $(WB_DIR)/os_win.c $(LDLIBS)

# Always ask chrono's own Makefile: it knows when the binary is stale.
.PHONY: chrono
chrono:
	$(MAKE) -C $(CHRONO_DIR) chrono SEMFS_DIR=../semfs

test_durable: test_durable.c semfsd.c auth.c p9_server.c p9.c nfs.c sync.c index.c wal.c auth.h p9_server.h p9.h nfs.h sync.h index.h wal.h $(WB_DIR)/transport.c $(WB_DIR)/transport.h $(WB_DIR)/frame.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_durable.c auth.c p9_server.c p9.c nfs.c sync.c index.c wal.c $(WB_DIR)/transport.c $(WB_DIR)/os_win.c $(LDLIBS)

test_daemon: test_daemon.c semfsd p9.h p9_server.h index.h wal.h auth.h $(WB_DIR)/transport.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_daemon.c p9.c index.c wal.c auth.c $(WB_DIR)/os_win.c $(LDLIBS)

test_nfs: test_nfs.c nfs.c index.c wal.c nfs.h index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_nfs.c nfs.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_nfs_daemon: test_nfs_daemon.c semfsd nfs.h p9.h index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_nfs_daemon.c p9.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_converge: test_converge.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_converge.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_model: test_model.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_model.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_reclaim: test_reclaim.c semfsd index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_reclaim.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_file: test_file.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_file.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_fuzz: test_fuzz.c auth.c sync.c p9.c index.c wal.c auth.h sync.h p9.h index.h wal.h $(WB_DIR)/transport.c $(WB_DIR)/transport.h $(WB_DIR)/frame.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_fuzz.c auth.c sync.c p9.c index.c wal.c $(WB_DIR)/transport.c $(WB_DIR)/os_win.c $(LDLIBS)

# Tiny index cap so tombstone GC and capacity limits are actually exercised.
test_gc: test_gc.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_gc.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

# libFuzzer harnesses: corpus replay under any compiler, fuzz-run under clang.
FUZZ = record commit replay
FUZZ_CC ?= clang
FUZZ_FLAGS ?= -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all
FUZZ_TIME ?= 60
FUZZ_SRCS_record = $(WB_DIR)/os_win.c
FUZZ_SRCS_commit = wal.c $(WB_DIR)/os_win.c
FUZZ_SRCS_replay = wal.c $(WB_DIR)/os_win.c

bench: bench.c auth.c auth.h index.c wal.c index.h wal.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ bench.c auth.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

bench_large: bench_large.c index.c wal.c index.h wal.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ bench_large.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_powerloss: test_powerloss.c index.c wal.c index.h wal.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_powerloss.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

test_p9_client: test_p9_client.c p9_client.c p9.c index.c wal.c p9_client.h p9.h index.h wal.h semfsd $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_p9_client.c p9_client.c p9.c index.c wal.c $(WB_DIR)/os_win.c $(LDLIBS)

# Mount timings and 9P checks for the mount tests; not part of `make test`.
bench_mount: bench_mount.c p9_client.c p9_client.h p9.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ bench_mount.c p9_client.c $(WB_DIR)/os_win.c $(LDLIBS)

# Windows: WinFsp's FUSE3 headers; semfs_fuse loads its DLL at run time.
WINFSP ?= C:/Program Files (x86)/WinFsp
semfs_fuse: semfs_fuse.c
# Calls the operations without a mount.
test_fuse_ops: test_fuse_ops.c semfs_fuse.c
semfs_fuse test_fuse_ops: p9_client.c p9_client.h p9.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	@if test "$(OS)" = Windows_NT; then \
		test -f "$(WINFSP)/inc/fuse3/fuse.h" || { echo "WinFsp not found in $(WINFSP) (skip semfs_fuse)"; exit 1; }; \
		$(CC) $(CFLAGS) -isystem "$(WINFSP)/inc/fuse3" -o $@ $@.c p9_client.c $(WB_DIR)/os_win.c $(LDLIBS); \
	elif pkg-config --exists fuse3 >/dev/null 2>&1; then \
		$(CC) $(CFLAGS) $$(pkg-config --cflags fuse3) -o $@ $@.c p9_client.c $$(pkg-config --libs fuse3); \
	elif test "$$(uname)" = OpenBSD; then \
		$(CC) $(CFLAGS) $$(pkg-config --cflags fuse) -o $@ $@.c p9_client.c $$(pkg-config --libs fuse); \
	elif test "$$(uname)" = NetBSD && test -f /usr/pkg/include/fuse/fuse.h && test -f /usr/pkg/lib/libfuse.so; then \
		$(CC) $(CFLAGS) -DSEMFS_FUSE26 -I/usr/pkg/include -L/usr/pkg/lib \
			-Wl,-rpath,/usr/pkg/lib -o $@ $@.c p9_client.c \
			-lfuse -pthread; \
	elif test "$$(uname)" = NetBSD; then \
		$(CC) $(CFLAGS) -o $@ $@.c p9_client.c -lrefuse; \
	else \
		echo "fuse3 development files not found (skip semfs_fuse)"; exit 1; \
	fi

.PHONY: test stress benchmark fuzz fuzz-run fuzz-replay
test: test_auth test_wal test_index test_gc test_converge test_model test_reclaim test_file test_p9 test_p9_server test_sync test_durable test_daemon test_nfs test_nfs_daemon test_p9_client test_fuzz fuzz-replay chrono
	./test_auth
	./test_wal
	./test_index
	./test_gc
	./test_converge
	./test_model
	./test_reclaim
	./test_file
	./test_p9
	./test_p9_server
	./test_sync
	./test_durable
	./test_daemon $(CHRONO_DIR)/chrono
	./test_nfs
	./test_nfs_daemon
	./test_p9_client
	./test_fuzz

# Long randomized runs: 2000 seeds x 1000 steps of N-node merge (~2 min).
stress: test_converge
	./test_converge 2000 1000

benchmark: bench
	./bench 4000 256
	./bench 900 4096

# Each harness as a plain program that replays its corpus: any compiler.
fuzz-replay:
	for h in $(FUZZ); do \
		case $$h in \
			record) srcs="$(FUZZ_SRCS_record)";; \
			commit) srcs="$(FUZZ_SRCS_commit)";; \
			replay) srcs="$(FUZZ_SRCS_replay)";; \
		esac; \
		$(CC) $(CFLAGS) -o fuzz/replay_$$h fuzz/standalone.c fuzz/fuzz_$$h.c \
			$$srcs $(LDLIBS) && \
		./fuzz/replay_$$h fuzz/corpus/$$h/* || exit 1; \
	done

fuzz:
	for h in $(FUZZ); do \
		case $$h in \
			record) srcs="$(FUZZ_SRCS_record)";; \
			commit) srcs="$(FUZZ_SRCS_commit)";; \
			replay) srcs="$(FUZZ_SRCS_replay)";; \
		esac; \
		$(FUZZ_CC) $(FUZZ_FLAGS) $(STD) -Wall -Wextra $(WERROR) -pedantic \
			-D_FILE_OFFSET_BITS=64 -I$(WB_DIR) -o fuzz/fuzz_$$h \
			fuzz/fuzz_$$h.c $$srcs || exit 1; \
	done

fuzz-run: fuzz
	for h in $(FUZZ); do \
		rm -rf fuzz/work/$$h && mkdir -p fuzz/work/$$h && \
		./fuzz/fuzz_$$h -max_total_time=$(FUZZ_TIME) -max_len=10000 \
			-print_final_stats=1 -artifact_prefix=fuzz/crash-$$h- \
			fuzz/work/$$h fuzz/corpus/$$h || exit 1; \
	done

.PHONY: clean
clean:
	rm -f test_fuse_ops test_auth test_wal test_index test_reclaim test_p9 test_p9_server test_sync test_durable test_daemon test_p9_client test_gc test_converge test_model test_file test_nfs test_nfs_daemon test_fuzz test_powerloss bench bench_large bench_mount semfsd semfs_fuse
	rm -f *.exe fuzz/*.exe fuzz/crash-*
	for h in $(FUZZ); do rm -f fuzz/fuzz_$$h fuzz/replay_$$h; done
	rm -rf fuzz/work
	rm -rf *.dSYM
