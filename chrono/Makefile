CC ?= cc
SEMFS_DIR ?= ../semfs
WB_DIR ?= ../wirebus
# -Werror opt-in (make WERROR=-Werror): new compilers add warnings.
WERROR ?=
# Old toolchains: make STD=-std=c99 (gcc < 4.7, Xcode 3); glibc < 2.17 also
# needs LDLIBS=-lrt for clock_gettime.
STD ?= -std=c11
# Windows (mingw-w64): Winsock and BCrypt; -static so the .exe files need
# no DLL beyond the system ones. BSD make expands the nested name too.
LDLIBS_Windows_NT = -static -lws2_32 -lbcrypt
LDLIBS ?= $(LDLIBS_$(OS))
CFLAGS = -O2 $(STD) -Wall -Wextra $(WERROR) -pedantic -D_FILE_OFFSET_BITS=64 $(CPPFLAGS) -I$(SEMFS_DIR) -I$(WB_DIR)

chrono: chrono_main.c chrono_wal.c chrono.c chrono_wal.h chrono.h $(WB_DIR)/monotime.h $(SEMFS_DIR)/wal.c $(SEMFS_DIR)/wal.h $(SEMFS_DIR)/index.c $(SEMFS_DIR)/index.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ chrono_main.c chrono_wal.c chrono.c $(SEMFS_DIR)/wal.c $(SEMFS_DIR)/index.c $(WB_DIR)/os_win.c $(LDLIBS)

test_chrono: test_chrono.c chrono.c chrono.h $(WB_DIR)/monotime.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_chrono.c chrono.c $(WB_DIR)/os_win.c $(LDLIBS)

test_chrono_wal: test_chrono_wal.c chrono_wal.c chrono.c chrono_wal.h chrono.h $(WB_DIR)/monotime.h $(SEMFS_DIR)/wal.c $(SEMFS_DIR)/index.c $(SEMFS_DIR)/wal.h $(SEMFS_DIR)/index.h $(WB_DIR)/os_win.c $(WB_DIR)/os.h
	$(CC) $(CFLAGS) -o $@ test_chrono_wal.c chrono_wal.c chrono.c $(SEMFS_DIR)/wal.c $(SEMFS_DIR)/index.c $(WB_DIR)/os_win.c $(LDLIBS)

.PHONY: test
test: test_chrono test_chrono_wal chrono
	./test_chrono
	./test_chrono_wal
	sh test_cli.sh

.PHONY: clean
clean:
	rm -f chrono test_chrono test_chrono_wal
	rm -f *.exe
	rm -rf *.dSYM
