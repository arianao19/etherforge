# Variables pass through: make test CC=clang STD=-std=c99 WERROR=-Werror
all semfs_fuse test clean install uninstall:
	@cd semfs && $(MAKE) $@

.PHONY: all semfs_fuse test clean install uninstall
