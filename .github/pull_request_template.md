<!-- What changes and why. Link the issue if there is one. -->

- [ ] `make test WERROR=-Werror`, the C99 run and the sanitizer run from CONTRIBUTING.md pass
- [ ] Bug fixes come with a test that fails without the fix
- [ ] Merge, sync or GC changes: `make -C semfs stress` passes
- [ ] Format or protocol changes: the spec in the module's `DESIGN.md` is updated and old WAL files still open
- [ ] Portability changes: the systems it was run on are listed above
- [ ] `CHANGELOG.md` updated under Unreleased for user-visible changes
