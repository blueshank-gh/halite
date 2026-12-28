# Contributing to Halite

This file covers the build, the review rules, and what a useful report looks like.\
It is short on purpose: a clean history and a reviewable diff matter more than process.

If you want to fix something, branch, make a focused change, rebase onto the latest develop, and open a pull request.

## Build

The build targets CMake presets.\
Initialize the DynSOL submodule first, then configure the preset for your platform and build the configuration preset:

```powershell
git submodule update --init --recursive
```

```powershell
cmake --preset windows-x64
cmake --build --preset release --parallel
```

Use `windows-x86` for a 32-bit Windows build.\
On Linux:

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64-release --parallel
```

Use `linux-x64`, `linux-x86`, `linux-arm64`, or `linux-arm` with the matching `<preset>-release` build preset.\
Cross-compile 32-bit ARM on another Linux host with `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/linux-arm.cmake`.

Output is written under `build/<preset>/bin/<Config>/`, for example `build/windows-x64/bin/Release/`.\
Build `debug` when the change touches lifecycle, timing, concurrency, or recovery behavior.

## Test

The end-to-end suite lives under `tests/` and is wired into CTest.\
When you add behavior, add a test and wire it into CTest in the same change.\
State exactly what you ran to verify the change.

For a storage change, include at least one of:

- A test that reopens the store and verifies persisted data.
- A recovery test with a truncated or corrupted log tail.
- A pair, FIFO, or named-pipe read, write, EOF, timeout, or cancellation test when `halite.pipe` changes.
- A stream, seek, truncate, mapping, or metadata test when `halite.fs` file handles, links, or permissions change.
- A SQLite query, constraint, transaction, prepared statement, or escape test when `halite.sqlite` changes.
- A round-trip, limit, or malformed-input test when `halite.buffer` or `halite.codecs` changes, including JSON, TOML, and YAML cases.
- A known-vector test when `halite.hash` changes, and a format or uniqueness test when `halite.util.uuid` changes.
- A round-trip, malformed-input, or output-limit test when `halite.compression` or `halite.archive` changes.
- A tamper, size validation, or AEAD availability test when `halite.sodium` changes.
- A concurrency or cancellation test for the runtime path you touched.
- A test that proves callbacks only run inside `halite.runtime()`.

## Documentation

- Keep `README.md` short like a project front page: overview, build, one usage snippet, and links.
- Put module API guides and design notes under `wiki/`.
- Update the matching wiki page and `wiki/_Sidebar.md` when a public module or behavior changes.
- Update `wiki/Security.md` when a change affects path handling, untrusted input, resource limits, or host exposure.
- Do not add module pages for unimplemented behavior.

## Format and style

- Use ASCII punctuation in source, documentation, commit messages, and examples.
- Do not use em dashes, en dashes, curly quotes, ellipses, or emojis.
- Match the indentation and naming of the file you are editing.
- Keep comments sparse. Do not add a comment that restates the code.
- Do not mix formatting churn into a functional change.
- Keep public examples runnable or clearly marked as a design draft.
- Run `clang-format` on changed C++ files and check them with `clang-format --dry-run --Werror --style=file` before finalizing.

## Dependencies

A new dependency needs a module, a flag, and a reason.

- Tie it to a specific module or feature.
- Gate optional modules behind a build flag and document the default.
- `halite.sqlite` is built from the vendored SQLite amalgamation under `third_party/sqlite3` and is enabled by default with `HALITE_ENABLE_SQLITE=ON`.
- `halite.codecs` uses the nlohmann/json, toml++, and fkYAML submodules under `third_party/nlohmann_json`, `third_party/tomlplusplus`, and `third_party/fkyaml`.
- `halite.sodium` is optional and links libsodium when `HALITE_ENABLE_SODIUM=ON` and libsodium is found, or disables with a warning. Set `HALITE_SODIUM_ROOT` or `HALITE_REQUIRE_SODIUM=ON` as needed.
- `halite.compression` links zlib, Zstandard, and Brotli when their corresponding `HALITE_ENABLE_*` options are `ON` and the libraries are found. Each codec disables with a warning when missing. Set `HALITE_*_ROOT` or `HALITE_REQUIRE_*` as needed.
- Prefer header-only libraries and pin the version.
- Check the license before adding it and record it in `THIRD_PARTY_NOTICES.md`.
- Do not make configure download arbitrary packages.

## Reporting issues

Search existing issues first.\
Duplicates are closed.

### Bugs

A good bug report answers:

- What happened.
- What you expected instead.
- Which module and which Lua version (5.1, 5.2, 5.3, 5.4, 5.5, LuaJIT, or Luau).
- Platform and architecture, for example Windows x64, Linux x64, or Linux arm64.
- Build configuration: `release` or `debug`.
- How to reproduce it, with the smallest snippet or script you have.
- Any relevant log output, sanitized.

Do not paste keys, tokens, private URLs, or raw user payloads.\
Sanitize first.

### Feature requests

Describe the problem you are trying to solve, not just a name for a feature.\
Say which module it belongs to and whether it needs a new flag or dependency.

## Pull requests

1. Branch from the latest develop branch.
2. Make one logical change per pull request.
3. Keep unrelated formatting, renames, and refactors out of the diff.
4. Rebase before opening the pull request.
5. Build `release` and, when the change touches lifecycle, timing, or recovery, `debug`.
6. Update the docs and tests when behavior or a public name changes.
7. Explain what you verified and how.

Commit messages use the `type - description` form, for example `docs - clarify error codes`, `feature - add KV batch API`, or `fix - truncate torn log tails`.\
Do not create a release, tag, or package from a pull request.\
Maintainers handle publication.

### What gets closed

Pull requests that are primarily generated without human review, that do not build, or that claim unfinished modules are done will be closed.\
A reviewer may ask for a change instead of closing, but a second attempt starts from a clean branch and a smaller diff.

## AI and LLM usage

Limited AI use is allowed as an assistive tool.\
It is not a replacement for authorship, understanding, or review.

- Disclose AI or LLM use in the pull request or issue.
- Understand and verify what you submit. If you cannot explain it, do not ship it.
- Do not use AI output to answer reviewers for you.
- Do not open generated pull requests, issues, or trackers without human verification.

Contributors are expected to stand behind the result.

## License

Halite is licensed under the Apache License, Version 2.0.\
See [LICENSE](./LICENSE) and [NOTICE](./NOTICE).\
By contributing, you agree that your contribution is provided under the Apache License, Version 2.0.
