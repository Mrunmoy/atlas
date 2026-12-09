# Contributing to Atlas

## Branch & PR Workflow

- `main` is protected — branch off `main` and open a Pull Request.
- Keep commits clean and descriptive (`feat(...)`, `fix(...)`, `docs(...)`, `test(...)`, `ci(...)`, `chore(...)`).
- Releases are automated via [`.github/workflows/release.yml`](.github/workflows/release.yml) and require a passing `CI` run on the exact selected `main` commit.

## Core Engineering Invariants

- **Zero dynamic allocation in Strict core:** No `new`/`malloc` anywhere in Strict static libraries (`-fno-exceptions -fno-rtti`), verified via `tools/check_no_alloc.py`.
- **Hygiene:** No relative `#include ".."` paths and no discarded `[[nodiscard]]` error returns.
- **Formatting:** Format all C++ changes with `clang-format` (`.clang-format`).
- **Specs:** Do not commit copyrighted specification PDFs — keep local copies outside version control.

## Required Checks Before Opening a PR

```bash
./tools/build.sh          # host-debug, host-sanitizers, release + no-alloc, examples, package-consumer, ARM
./tools/build.sh format   # clang-format + script syntax + static hygiene (or format-fix)
```

## Licensing

Contributions are submitted under the repository's MIT License ([`LICENSE`](LICENSE)), with SPDX license headers on all source files.
