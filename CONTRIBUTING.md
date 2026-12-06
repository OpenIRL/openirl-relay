# Contributing

Thanks for helping improve OpenIRL Relay. This file covers how to build, test
and submit a change.

## Before you start

- Search the existing issues first.
- For a bug, open an issue with the bug report template first, unless the fix
  is a few lines.
- For a feature or a behaviour change, open an issue to discuss it before
  writing code.
- Security problems go through [`SECURITY.md`](SECURITY.md), not the issue
  tracker.

## Contribution terms

Code contributions require a Contributor License Agreement, which is not
published yet. Until it is, pull requests cannot be merged: please open an
issue instead. See [`LICENSING.md`](LICENSING.md), section 3.

## Build and test

You need Linux (the plugin host uses `memfd_create`), a C++20 compiler, CMake,
Ninja, pkg-config and the development packages for OpenSSL, libsodium and
SQLite. The patched libsrt lives in the `srt` submodule.

```sh
git clone --recurse-submodules https://github.com/OpenIRL/openirl-relay.git
cd openirl-relay
```

Build libsrt once, then the relay and its tests. The exact commands are in
[`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md#native-build--tests).

macOS builds and runs the suite too; tests that need Linux are reported as
skipped.

### Sanitizers

CI runs the suite three times: a release build, AddressSanitizer with
UndefinedBehaviorSanitizer, and ThreadSanitizer. Run the one that matches your
change before you open a pull request:

```sh
PKG_CONFIG_PATH=/opt/srt/lib/pkgconfig cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DRELAY_SANITIZE="address;undefined" -DCMAKE_PREFIX_PATH=/opt/srt
cmake --build build/asan
ctest --test-dir build/asan --output-on-failure
```

Use `-DRELAY_SANITIZE=thread` for ThreadSanitizer. Code that touches threads,
the stream registry or the plugin host should pass under it.

### What a change needs

- A bug fix comes with a test that fails without the fix.
- New behaviour comes with tests for the success path and the error paths.
- Tests do not sleep for a fixed time to wait for a thread. Use
  `relay::test::wait_until` from `tests/test_support.hpp`.
- The suite passes with `--gtest_shuffle --gtest_repeat=3`.
- A change to ingest, egress or the stats contract also passes the end-to-end
  smoke test, `scripts/e2e-srt.sh` (see
  [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md#end-to-end-smoke-test)).

## Code style

- C++20, warnings as errors in CI (`-DRELAY_WERROR=ON`).
- Follow the style of the file you are editing.
- Comments state what the code does or guarantees. Keep them short.

## Commits

Commits follow [Conventional Commits](https://www.conventionalcommits.org/):

```
<type>[optional scope]: <description>

[optional body]

[optional footer(s)]
```

- The description is in English, imperative, lower case, without a trailing
  period: `fix(api): reject non-string stream names`.
- Use the body to explain why when it is not obvious.
- Mark breaking changes with `!` after the type or scope and a
  `BREAKING CHANGE:` footer. Reference issues in footers.
- Scopes used so far include `api`, `srt`, `plugin` and `stats`.

| Type | Use for |
| --- | --- |
| `feat` | a new feature |
| `fix` | a bug fix |
| `refactor` | restructured code that neither fixes a bug nor adds a feature |
| `perf` | a refactor that improves performance |
| `style` | changes that do not affect the meaning of the code (formatting, whitespace) |
| `test` | adding or correcting tests |
| `docs` | documentation only |
| `build` | the build system, dependencies or the project version |
| `ci` | CI configuration |
| `ops` | infrastructure, deployment, backup or recovery |
| `chore` | other changes that do not modify source or test files |
| `revert` | reverting a previous commit |

## Pull requests

- Branch from the current `main` and keep one topic per pull request.
- Fill in the pull request template. Before you open the pull request, check
  that:
  - [ ] tests cover the change, including the error paths,
  - [ ] `ctest` passes, and threading changes also pass under
        `RELAY_SANITIZE=thread`,
  - [ ] streaming changes pass the end-to-end smoke test,
  - [ ] commits follow Conventional Commits,
  - [ ] no stream key, API key or license credential goes into new logs,
        errors or public responses,
  - [ ] the README and `docs/` are updated if behaviour or configuration
        changed,
  - [ ] the `Unreleased` section of `CHANGELOG.md` is updated for user-facing
        changes.
- CI must be green. A maintainer reviews and merges.
