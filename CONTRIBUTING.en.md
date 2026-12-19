[English](CONTRIBUTING.en.md) | [Chinese](CONTRIBUTING.md)

# Contributing

## Development Environment

| Tool | Purpose | Required |
|------|---------|----------|
| Python 3.10+ | `qbt_symbolize.py`, `qnx_ftrace.py`, and unit tests | Yes |
| QNX SDP 8.0 | Cross-compile qbt, `libqmd.so`, adb, and test programs (`source <qnx-sdp-root>/qnxsdp-env.sh`) | For builds and on-target tests |
| `sshpass` | Deploy to the target | For deployment and on-target tests |
| `make` | Build entry point | For builds |
| ruff, black, clang-format, shellcheck | Style checks and formatting | Before committing |

`<qnx-sdp-root>` is a placeholder for the QNX SDP root directory.
Match the style-tool versions used by CI to avoid checks passing locally but
failing in CI:

```bash
python3 -m pip install ruff==0.17.6 black==26.12.0 clang-format==23.1.5
```

Pass target credentials through environment variables. Never include credentials
in code, scripts, documentation, or commit messages:

```bash
export TARGET_HOST=root@<target-ip>
export TARGET_PASS=<password>
```

`<password>` is a password placeholder.

## Development Workflow

1. Create a branch for your changes; do not commit directly to `main`.
2. Run the checks and tests below locally after changing code.
3. Commit, push to GitHub, and open a pull request. Merge after CI passes.

## Pre-commit Checks

```bash
make format       # Automatically format Python / C / C++ code
make lint         # ruff, black, clang-format, shellcheck
make test-unit    # Unit tests; no target required
```

With the QNX SDK and a target available, also run the on-target tests:

```bash
make deploy
make test
```

For the minimal QNX adb addition, acceptance requires a successful QNX build
(`make qnx_adb`). adb currently has no host tests; no new adb tests or CI jobs are
required. The existing tests above cover the other tools.

## Commit Conventions

Use `<type>: <description>` for commit messages, with one of these types:

| Type | Purpose |
|------|---------|
| `feat` | New feature |
| `fix` | Bug fix |
| `refactor` | Refactoring without behavior changes |
| `perf` | Performance improvement |
| `docs` | Documentation |
| `test` | Tests |
| `build` / `ci` | Build system or CI configuration |
| `chore` | Other maintenance |

Example: `feat(qmd): support selecting the report path with QMD_DUMP_FILE`.

## Code Style

| Language | Convention | Tool |
|----------|------------|------|
| Python | PEP 8, type annotations, maximum line length of 88 characters | ruff, black |
| C / C++ | 4-space indentation, maximum line length of 100 characters, function opening braces on a new line | clang-format (configured in `.clang-format`) |
| Shell | Start with `#!/usr/bin/env bash`, use `set -u`, include usage comments | shellcheck |
| Makefile | Indent recipes with tabs; put shared variables in `mk/qnx.mk` | — |
| Markdown | Avoid excessively long lines; specify a language for fenced code blocks | — |

Additional conventions:

- Write all code comments and docstrings in English. Preserve existing runtime
  messages and test fixtures according to their current interfaces; do not
  translate or otherwise alter them as part of comment translation.
- Keep the Chinese documentation and provide a sibling `.en.md` English version
  in the same directory. Keep both languages synchronized when changing usage.
- Use English placeholders, navigation labels, diagrams, and sample messages in
  English pages. Label translated output excerpts explicitly; do not present a
  translation as verbatim tool output.
- Place tests under the corresponding tool directory in `tests/`; tool
  directories contain only the tools' own source code.
- Do not commit build artifacts (already covered by `.gitignore`). Keep C / C++
  build outputs in `build/` at the repository root (the location is defined as
  `BUILD_DIR` in `mk/qnx.mk`); do not write them into source directories.
- Update the corresponding documentation under `docs/` when usage or behavior
  changes. Update the [changelog](CHANGELOG.en.md) when the version changes, and
  keep its Chinese and English versions synchronized.

## Directory Guide

- `qnx_backtrace/`, `qmd/`, `qnx_ftrace/`, `qnx_adb/`: tool source code.
- `tests/`: test programs, integration scripts, and unit tests; see
  [docs/testing.en.md](docs/testing.en.md).
- `docs/`: tool architecture, usage, and testing documentation; see
  [docs/README.en.md](docs/README.en.md).
- `mk/qnx.mk`: shared Makefile settings (toolchain and deployment commands).
- `.github/workflows/ci.yml`: CI, limited to host-side style checks and unit tests.

## CI Scope

CI neither installs the QNX SDK nor connects to a target. Validate these locally:

- Cross-compilation (`make`, `make deploy`).
- On-target tests (`test-qbt` and `test-signal` within `make test`).
