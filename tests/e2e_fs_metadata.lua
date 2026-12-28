local fs = halite.fs
local util = halite.util
local p = fs.path

assert(type(fs.chmod) == "function")
assert(type(fs.symlink) == "function")
assert(type(fs.hardlink) == "function")
assert(type(fs.readlink) == "function")
assert(type(fs.realpath) == "function")
assert(type(fs.disk_free) == "function")

local root = assert(fs.temp({ directory = true }))
local source = p.join(root, "source.txt")
local linked = p.join(root, "linked.txt")
assert(fs.write(source, "metadata payload") == true)
assert(fs.append(source, "!") == true)

local stat = assert(fs.stat(source))
assert(stat.type == "file")
assert(stat.size == 17)
assert(type(stat.mode) == "number" and stat.mode > 0)
assert(type(stat.read_only) == "boolean")
local async_stat = assert(util.await(assert(fs.stat(source, { async = true })), 5))
assert(async_stat.size == 17 and async_stat.mode == stat.mode)

assert(fs.chmod(source, 0x124) == true)
stat = assert(fs.stat(source))
assert(stat.read_only == true)
assert(fs.chmod(source, 0x180) == true)
stat = assert(fs.stat(source))
assert(stat.read_only == false)
assert(util.await(assert(fs.chmod(source, 0x1A4, { async = true })), 5) == true)
stat = assert(fs.stat(source))
assert(stat.read_only == false)

local bad, err = fs.chmod(source, -1)
assert(bad == nil and err.code == "invalid_argument" and err.module == "fs")
bad, err = fs.chmod(source, 4096)
assert(bad == nil and err.code == "invalid_argument")

assert(fs.hardlink(source, linked) == true)
assert(fs.remove(source) == true)
assert(fs.read(linked) == "metadata payload!")
assert(util.await(assert(fs.hardlink(linked, p.join(root, "async-link.txt"), { async = true })), 5) == true)
assert(fs.read(p.join(root, "async-link.txt")) == "metadata payload!")
local duplicate_link, duplicate_link_err = fs.hardlink(linked, linked)
assert(duplicate_link == nil and duplicate_link_err.code == "already_exists")

local missing_link, missing_err = fs.hardlink(p.join(root, "missing.txt"), p.join(root, "never.txt"))
assert(missing_link == nil and missing_err.code == "not_found")

local target = p.join(root, "target.txt")
assert(fs.write(target, "symlink target") == true)
local link_path = p.join(root, "link.txt")
local link, link_err = fs.symlink(target, link_path)
if link then
    assert(fs.exists(link_path) == true)
    assert(fs.readlink(link_path) == target)
    assert(fs.read(link_path) == "symlink target")
    local link_stat = assert(fs.stat(link_path))
    assert(link_stat.type == "file")
    local link_stat_no_follow = assert(fs.stat(link_path, { follow_symlinks = false }))
    assert(link_stat_no_follow.type == "symlink")
    assert(fs.readlink(target) == nil)
    local value, rerr = fs.readlink(target)
    assert(value == nil and rerr.code == "not_symlink")
    local resolved = assert(fs.realpath(link_path))
    assert(resolved == assert(fs.realpath(target)))
    assert(util.await(assert(fs.readlink(link_path, { async = true })), 5) == target)
    assert(fs.remove(link_path) == true)
else
    assert(link_err.code == "permission_denied" or link_err.code == "unsupported")
end

local dir_link = p.join(root, "dir-link")
local dir_target = p.join(root, "dir-target")
assert(fs.mkdir(dir_target) == true)
local dir_link_ok = fs.symlink(dir_target, dir_link, { directory = true })
if dir_link_ok then
    assert(fs.readlink(dir_link) == dir_target)
    assert(fs.stat(dir_link).type == "directory")
    assert(fs.remove(dir_link) == true)
else
    assert(dir_link_ok.error == nil)
end

local resolved_root = assert(fs.realpath(root))
assert(type(resolved_root) == "string" and fs.exists(resolved_root) == true)
local resolved_file = assert(fs.realpath(target))
assert(type(resolved_file) == "string" and fs.exists(resolved_file) == true)
local resolved_missing, resolved_err = fs.realpath(p.join(root, "missing"))
assert(resolved_missing == nil and resolved_err.code == "not_found")

local space = assert(fs.disk_free(root))
assert(type(space.capacity) == "number" and space.capacity > 0)
assert(type(space.free) == "number" and space.free <= space.capacity)
assert(type(space.available) == "number" and space.available <= space.capacity)
assert(space.used == space.capacity - space.free)
local async_space = assert(util.await(assert(fs.disk_free(root, { async = true })), 5))
assert(async_space.capacity == space.capacity)

assert(fs.remove(root, { recursive = true, missing_ok = true }) == true)
