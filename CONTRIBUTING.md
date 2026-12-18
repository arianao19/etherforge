# Contributing

English | [Bahasa Indonesia](CONTRIBUTING.id.md)

Patches, bug reports and questions are welcome. Start with [docs/WALKTHROUGH.md](docs/WALKTHROUGH.md); it shows where things live and which rules a change has to keep.

## Reporting a bug

Include the platform (`uname -a`), compiler (`cc --version`), the exact command, and its full output. For a WAL that will not open, say whether the machine lost power or the process was killed, and keep a copy of the file.

Security problems (for example in `semfs/auth.c` or the sync path): report them privately through "Report a vulnerability" under the Security tab, not in a public issue. See [SECURITY.md](SECURITY.md).

## Rules for code

- C11 with a C99 fallback, POSIX.1-2008 only (FUSE is the single optional exception). No compiler extensions, no new dependencies.
- No heap on hot paths. New state goes into fixed arrays sized by a macro that `CPPFLAGS` can change.
- Fail closed: return `bool` or an enum, reject bad input before changing any state, and never write a WAL record that replay would reject.
- Integers on the wire and on disk are big-endian (9P is little-endian, as its spec requires), written byte by byte. Never `memcpy` a struct to the wire.
- Zero a struct with `memset`, not `= {0}`: gcc before 4.7 warns about it under `-Wextra`, and old compilers are supported.
- Match the surrounding style: 4-space indent, `snake_case`, module prefix (`sf_`, `wb_`, `chrono_`), lines up to about 80 columns.
- Comments say why, not what. A known limit is written as `shortcut: <limit>, <when to replace>`.
- Keep a change small and about one thing.

## Tests

Every bug fix comes with a test that fails without the fix. Test files `#undef NDEBUG` so their `assert`s always run.

Before sending a patch, run from the repository root:

```sh
make test WERROR=-Werror
make clean && make test STD=-std=c99 WERROR=-Werror
make clean && make test CC="cc -fsanitize=address,undefined -fno-sanitize-recover=all -g"
make clean
```

If you touched merge, sync or GC code, also run `make -C semfs stress`. If you touched portability code, run the suite on at least one Linux and one BSD or macOS system and say which ones in the patch description. CI runs Linux and macOS (C11, C99, sanitizers) and FreeBSD.

## Documentation

English is the primary language; each document has an Indonesian translation next to it (`*.id.md`). Update the English file with your change. Updating the translation too is welcome; if you cannot, say so in the patch and a maintainer will.

Formats and protocols are specified in the module docs (`semfs/DESIGN.md`, `wirebus/DESIGN.md`). A change to a format must update the spec in the same patch and must keep old WAL files readable.

## License

By contributing you agree that your contribution is released under the [0BSD license](LICENSE).
