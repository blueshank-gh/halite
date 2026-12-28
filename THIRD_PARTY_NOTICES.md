# Third-party notices

`halite` uses the following third-party libraries.\
DynSOL, nlohmann/json, toml++, and fkYAML are git submodules, and SQLite is vendored as a source amalgamation.\
libsodium, zlib, Zstandard, and Brotli are optional compiled dependencies.\
The upstream license text is included with each submodule and vendored library.

## DynSOL (submodule)

- Path: `third_party/dyn_sol`
- Branch: `develop`
- Commit: `0a4adb25021445c69dcc4a5b7da657644e9f1e7c`
- License: Apache-2.0
- Copyright: 2026 BlueShank
- Upstream: https://github.com/blueshank-gh/dyn_sol
- License file: `third_party/dyn_sol/LICENSE`
- Third-party notices: `third_party/dyn_sol/THIRD_PARTY_NOTICES.md`

## nlohmann/json (submodule)

- Path: `third_party/nlohmann_json`
- Version: v3.12.0
- Commit: `55f93686c01528224f448c19128836e7df245f72`
- License: MIT
- Copyright: 2013-2025 Niels Lohmann
- Upstream: https://github.com/nlohmann/json
- License file: `third_party/nlohmann_json/LICENSE.MIT`

## toml++ (submodule)

- Path: `third_party/tomlplusplus`
- Version: 3.4.0
- Commit: `30172438cee64926dc41fdd9c11fb3ba5b2ba9de`
- Files: `toml.hpp`
- License: MIT
- Copyright: Mark Gillard
- Upstream: https://github.com/marzer/tomlplusplus
- License file: `third_party/tomlplusplus/LICENSE`

## fkYAML (submodule)

- Path: `third_party/fkyaml`
- Version: 0.5.0
- Commit: `5cc0747068b94708aa0986cacd200aa74be4f9e8`
- Files: `single_include/fkYAML/node.hpp`, `single_include/fkYAML/fkyaml_fwd.hpp`
- License: MIT
- Copyright: 2023-2026 Kensuke Fukutani
- Upstream: https://github.com/fktn-k/fkYAML
- License file: `third_party/fkyaml/LICENSE.txt`

## SQLite

- Path: `third_party/sqlite3`
- Version: 3.47.0
- Files: `sqlite3.c`, `sqlite3.h`
- License: Public domain
- Author: D. Richard Hipp and SQLite contributors
- Upstream: https://www.sqlite.org/
- License text: see the dedication notice at the top of `sqlite3.h`

## libsodium (not vendored)

libsodium is an optional compiled dependency for `halite.sodium`.\
It is not vendored. Provide it through the build environment, system packages, or `HALITE_SODIUM_ROOT`.\
The module is gated by the CMake option `HALITE_ENABLE_SODIUM`, which defaults to `ON` and disables with a warning when libsodium is not found.

- License: ISC
- Copyright: 2013-2024 Frank Denis and libsodium contributors
- Upstream: https://github.com/jedisct1/libsodium
- License file: not vendored, see the upstream `LICENSE` file

## zlib (not vendored)

zlib is an optional compiled dependency for `halite.compression.gzip`, `halite.compression.zlib`, and zip deflate.\
It is not vendored. Provide it through the build environment, system packages, or `HALITE_ZLIB_ROOT`.\
The codecs are gated by the CMake option `HALITE_ENABLE_ZLIB`, which defaults to `ON` and disables with a warning when zlib is not found.

- License: zlib
- Copyright: 1995-2024 Jean-loup Gailly and Mark Adler
- Upstream: https://github.com/madler/zlib
- License file: not vendored, see the upstream `LICENSE` file

## Zstandard (not vendored)

Zstandard is an optional compiled dependency for `halite.compression.zstd`.\
It is not vendored. Provide it through the build environment, system packages, or `HALITE_ZSTD_ROOT`.\
The codec is gated by the CMake option `HALITE_ENABLE_ZSTD`, which defaults to `ON` and disables with a warning when Zstandard is not found.

- License: BSD-3-Clause
- Copyright: Meta Platforms, Inc. and affiliates
- Upstream: https://github.com/facebook/zstd
- License file: not vendored, see the upstream `LICENSE` file

## Brotli (not vendored)

Brotli is an optional compiled dependency for `halite.compression.brotli`.\
It is not vendored. Provide it through the build environment, system packages, or `HALITE_BROTLI_ROOT`.\
The codec is gated by the CMake option `HALITE_ENABLE_BROTLI`, which defaults to `ON` and disables with a warning when Brotli is not found.

- License: MIT
- Copyright: 2013 Google Inc. and Brotli contributors
- Upstream: https://github.com/google/brotli
- License file: not vendored, see the upstream `LICENSE` file
