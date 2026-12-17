# Every module also builds on its own: cd MODULE && make test.
# Variables pass through: make test CC=clang STD=-std=c99 WERROR=-Werror
MODULES = wirebus semfs chrono fmdsp

test clean:
	@for m in $(MODULES); do (cd $$m && $(MAKE) $@) || exit 1; done

.PHONY: test clean
