<div align="center">
  <picture>
    <img width="500" src="./logo.png" alt="Halite">
  </picture>
</div>

<p align="center">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&amp;logoColor=white">
  <img alt="Lua 5.1, 5.2, 5.3, 5.4, 5.5, LuaJIT, and Luau" src="https://img.shields.io/badge/Lua-5.1%20%7C%205.2%20%7C%205.3%20%7C%205.4%20%7C%205.5%20%7C%20LuaJIT%20%7C%20Luau-2C2D72?logo=lua&amp;logoColor=white">
  <img alt="License: Apache-2.0" src="https://img.shields.io/badge/license-Apache--2.0-blue">
</p>

---

Halite is a Lua-agnostic storage library.\
Exposes application-level storage to Lua and keeps the storage core in C++.\
Providing runtime dispatch, filesystem access, pipes, key-value and SQLite storage, binary buffers, codecs, hashing, compression, archives, and optional libsodium helpers.

> [!CAUTION]
> Halite by design brings risks.\
> I do not recommend using this on game servers!

> [!WARNING]
> Halite is in early development.\
> No `halite.*` module is feature-complete, and breaking changes are expected.

## Build

Clone with submodules, then configure and build a preset:

```powershell
git submodule update --init --recursive
cmake --preset windows-x64
cmake --build --preset release --parallel
```

Use `linux-x64` in place of `windows-x64` on Linux.\
SQLite is vendored and built by default.\
Requirements, build options, cross-compilation, and all presets are in the [Getting Started](https://github.com/blueshank-gh/halite/wiki/Getting-Started) guide.

## Usage

```lua
local halite = require("halite")

local db = assert(halite.sqlite.open("notes.sqlite"))
assert(db:exec("CREATE TABLE IF NOT EXISTS notes (id INTEGER PRIMARY KEY, body TEXT)"))
assert(db:run("INSERT INTO notes (body) VALUES (?)", { "hello" }))
local rows = assert(db:query("SELECT id, body FROM notes"))
print(rows[1].body)
db:close()
```

Callbacks run only inside `halite.runtime()`.

## Documentation

- [Wiki](https://github.com/blueshank-gh/halite/wiki): module overview, requirements, build options, and API guides.
- [Security](https://github.com/blueshank-gh/halite/wiki/Security): trust boundaries, path isolation, limits, untrusted input, and common mistakes.
- [Examples](./examples/): runnable scripts.
- [Contributing](./CONTRIBUTING.md): development workflow and expectations.
