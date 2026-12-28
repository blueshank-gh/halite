local fs = halite.fs
local p = fs.path
local util = halite.util

local root = assert(fs.temp({ directory = true }))
assert(type(root) == "string")

local joined = p.join("alpha", "beta", "gamma.txt")
assert(p.basename(joined) == "gamma.txt")
assert(p.dirname(p.join("alpha", "beta")) == "alpha")
assert(p.extension("archive.tar.gz") == ".gz")
assert(p.extension("noext") == "")
assert(p.normalize("a/./b/../c") == p.join("a", "c"))
assert(p.is_absolute(root) == true)
assert(p.is_absolute("relative/path") == false)
assert(p.absolute("relative/path") ~= "relative/path")

assert(p.sanitize("") == "_")
assert(p.sanitize("///") == "_")
assert(p.sanitize("../../etc/passwd") == "__/__/etc/passwd")
assert(p.sanitize("/absolute/path") == "absolute/path")
assert(p.sanitize("hello world/file?.txt") == "hello_world/file_.txt")
assert(p.sanitize("a\\b:c*d") == "a_b_c_d")
assert(p.sanitize("CON.txt") == "CON_.txt")
assert(p.sanitize("dir/..") == "dir/__")
assert(p.sanitize("...") == "___")
local sanitize_bad, sanitize_err = p.sanitize(123)
assert(sanitize_bad == nil and sanitize_err.code == "invalid_argument" and sanitize_err.module == "fs")

local canonical_root = p.canonical(root)
assert(p.is_absolute(canonical_root) == true)
assert(p.canonical(p.join(root, "nested", "..")) == canonical_root)
assert(p.canonical(p.join("relative", "..", "target")) == p.canonical("target"))
local canonical_bad, canonical_err = p.canonical("")
assert(canonical_bad == nil and canonical_err.code == "invalid_argument")
canonical_bad, canonical_err = p.canonical("bad\0path")
assert(canonical_bad == nil and canonical_err.code == "invalid_argument")

assert(p.within(canonical_root, canonical_root) == true)
assert(p.within(canonical_root, p.join(canonical_root, "sub", "file.txt")) == true)
assert(p.within(canonical_root, p.canonical(p.join(canonical_root, "sub", "..", "file.txt"))) == true)
assert(p.within(canonical_root, p.canonical(p.join(canonical_root, "..", "sibling.txt"))) == false)
assert(p.within(canonical_root, p.canonical(p.join(canonical_root, "..", p.basename(canonical_root) .. "-sibling"))) == false)
local within_bad, within_err = p.within("", canonical_root)
assert(within_bad == nil and within_err.code == "invalid_argument")
within_bad, within_err = p.within(canonical_root, nil)
assert(within_bad == nil and within_err.code == "invalid_argument")

local hello = p.join(root, "hello.txt")
assert(fs.write(hello, "hello\nworld") == true)
assert(fs.exists(hello) == true)
assert(fs.exists(p.join(root, "absent.txt")) == false)

local data, err = fs.read(hello)
assert(data == "hello\nworld" and err == nil)

local binary = p.join(root, "binary.bin")
local payload = "a\0b\1\2\3\255z"
assert(fs.write(binary, payload) == true)
assert(fs.read(binary) == payload)
assert(fs.append(binary, "tail") == true)
assert(fs.read(binary) == payload .. "tail")

assert(fs.write(hello, "abc") == true)
assert(fs.read(hello) == "abc")

local nested = p.join(root, "deep", "er", "file.txt")
local bad_write, bad_write_err = fs.write(nested, "nested")
assert(bad_write == nil and bad_write_err.code == "not_found")
assert(fs.write(nested, "nested", { create_parents = true, sync = true }) == true)
assert(fs.read(nested) == "nested")

local stat = assert(fs.stat(nested))
assert(stat.type == "file" and stat.size == 6)
assert(type(stat.mtime) == "number" and stat.mtime > 0)
local dir_stat = assert(fs.stat(root))
assert(dir_stat.type == "directory")
local missing_stat, missing_err = fs.stat(p.join(root, "missing"))
assert(missing_stat == nil and missing_err.code == "not_found")
local max_value, max_err = fs.read(nested, { max_bytes = 2 })
assert(max_value == nil and max_err.code == "too_large")

local names = assert(fs.list(root))
assert(type(names) == "table" and #names >= 2)
for i = 2, #names do
    assert(names[i - 1] < names[i])
end
local details = assert(fs.list(root, { details = true }))
assert(type(details[1]) == "table" and details[1].name ~= nil and details[1].type ~= nil)
local deep_list = assert(fs.list(p.join(root, "deep"), { recursive = true }))
local found_nested = false
for i = 1, #deep_list do
    if deep_list[i] == "er/file.txt" then
        found_nested = true
    end
end
assert(found_nested)

local dir1 = p.join(root, "dir1")
assert(fs.mkdir(dir1) == true)
local again, again_err = fs.mkdir(dir1)
assert(again == nil and again_err.code == "already_exists")
assert(fs.mkdir(dir1, { parents = true }) == true)
local file_as_dir, file_as_dir_err = fs.mkdir(hello)
assert(file_as_dir == nil and type(file_as_dir_err) == "table")

local renamed = p.join(root, "renamed.txt")
assert(fs.rename(hello, renamed) == true)
assert(fs.exists(renamed) == true and fs.exists(hello) == false)
local collide, collide_err = fs.rename(renamed, binary)
assert(collide == nil and collide_err.code == "already_exists")
assert(fs.rename(renamed, binary, { overwrite = true }) == true)
assert(fs.read(binary) == "abc")

local copied = p.join(root, "copied.txt")
assert(fs.copy(binary, copied) == true)
assert(fs.read(copied) == "abc")
local copy_again, copy_again_err = fs.copy(binary, copied)
assert(copy_again == nil and copy_again_err.code == "already_exists")
assert(fs.copy(binary, copied, { overwrite = true }) == true)

local dir_copy = p.join(root, "dir-copy")
local dir_copy_fail, dir_copy_err = fs.copy(dir1, dir_copy)
assert(dir_copy_fail == nil and dir_copy_err.code == "is_directory")
assert(fs.copy(p.join(root, "deep"), dir_copy, { recursive = true, create_parents = true }) == true)
assert(fs.read(p.join(dir_copy, "er", "file.txt")) == "nested")
local async_copy_ok = util.await(assert(fs.copy(p.join(root, "deep"), p.join(root, "deep2"), { async = true, recursive = true })), 5)
assert(async_copy_ok == true)
assert(fs.read(p.join(root, "deep2", "er", "file.txt")) == "nested")

local trunc = p.join(root, "trunc.bin")
assert(fs.write(trunc, "0123456789") == true)
assert(fs.truncate(trunc, 4) == true)
assert(fs.read(trunc) == "0123")
assert(fs.truncate(trunc, 6) == true)
local extended = assert(fs.read(trunc))
assert(#extended == 6 and string.sub(extended, 1, 4) == "0123")

local atomic = p.join(root, "atomic.txt")
assert(fs.write(atomic, "atomic-content", { atomic = true, sync = true }) == true)
assert(fs.read(atomic) == "atomic-content")
assert(fs.write(atomic, "second", { atomic = true }) == true)
assert(fs.read(atomic) == "second")
local root_entries = assert(fs.list(root))
for i = 1, #root_entries do
    assert(not string.find(root_entries[i], ".halite-tmp-", 1, true))
end

local temp_file = assert(fs.temp())
assert(fs.exists(temp_file) == true)
assert(fs.stat(temp_file).type == "file")
assert(fs.remove(temp_file) == true)
local temp_in_root = assert(fs.temp({ directory = true, dir = root }))
assert(fs.stat(temp_in_root).type == "directory")
assert(fs.remove(temp_in_root) == true)

local removed, remove_err = fs.remove(p.join(root, "never-existed"))
assert(removed == nil and remove_err.code == "not_found")
assert(fs.remove(p.join(root, "never-existed"), { missing_ok = true }) == true)
assert(fs.remove(copied) == true)

local non_empty, non_empty_err = fs.remove(p.join(root, "deep"))
assert(non_empty == nil and non_empty_err.code == "directory_not_empty")
assert(fs.remove(p.join(root, "deep"), { recursive = true }) == true)
assert(fs.exists(p.join(root, "deep")) == false)

local dir_read, dir_read_err = fs.read(root)
assert(dir_read == nil and dir_read_err.code == "is_directory")

local nul_path, nul_err = fs.read("bad\0path")
assert(nul_path == nil and nul_err.code == "invalid_argument")
local no_path, no_path_err = fs.write("", "x")
assert(no_path == nil and no_path_err.code == "invalid_argument")

local async_data = util.await(assert(fs.read(binary, { async = true })), 5)
assert(async_data == "abc")
local async_ok = util.await(assert(fs.write(p.join(root, "async.txt"), "async", { async = true })), 5)
assert(async_ok == true)
assert(fs.read(p.join(root, "async.txt")) == "async")
local async_fail, async_fail_err = util.await(assert(fs.read(p.join(root, "nope"), { async = true })), 5)
assert(async_fail == nil and async_fail_err.code == "not_found")

local callback_value = nil
assert(fs.read(binary, {
    async = true,
    on_complete = function(value)
        callback_value = value
    end,
}))
local deadline = util.now() + 5
while callback_value == nil and util.now() < deadline do
    halite.runtime()
end
assert(callback_value == "abc")

assert(fs.remove(root, { recursive = true }) == true)
print("fs tests ok")
