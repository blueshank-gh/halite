local archive = halite.archive
local fs = halite.fs
local util = halite.util
local p = fs.path

assert(type(archive) == "table")
assert(type(archive.tar) == "table")
assert(type(archive.zip) == "table")

local root = assert(fs.temp({ directory = true }))
local payload = string.rep("archive payload\0\255", 500)
local entries = {
    { name = "dir/", directory = true, mode = 0x1ED, mtime = 1700000000 },
    { name = "dir/notes.txt", data = "hello archive", mode = 0x1A4, mtime = 1700000000 },
    { name = "dir/data.bin", data = payload, mode = 0x180, mtime = 1700000000 },
    { name = "empty.txt", data = "" },
}

local function verify_entries(decoded)
    assert(#decoded == #entries)
    local map = {}
    for i = 1, #decoded do
        map[decoded[i].name] = decoded[i]
    end
    for i = 1, #entries do
        local expected = entries[i]
        local actual = map[expected.name]
        assert(actual ~= nil, expected.name)
        assert(actual.data == (expected.data or ""))
        assert(actual.size == #(expected.data or ""))
        assert(actual.directory == (expected.directory == true))
        if expected.mode then
            assert(actual.mode == expected.mode)
        end
        if expected.mtime then
            assert(math.abs(actual.mtime - expected.mtime) <= 2)
        end
    end
end

local function test_format(name, fmt)
    local data = assert(fmt.write(entries))
    assert(type(data) == "string" and #data > 0)
    verify_entries(assert(fmt.read(data)))

    local async_data = assert(util.await(assert(fmt.write(entries, { async = true })), 5))
    verify_entries(assert(util.await(assert(fmt.read(async_data, { async = true })), 5)))

    local destination = p.join(root, name .. "-out")
    local extracted = assert(fmt.extract(data, destination))
    assert(#extracted == #entries)
    assert(fs.exists(p.join(destination, "dir")) == true)
    assert(fs.read(p.join(destination, "dir", "notes.txt")) == "hello archive")
    assert(fs.read(p.join(destination, "dir", "data.bin")) == payload)
    assert(fs.read(p.join(destination, "empty.txt")) == "")

    local duplicate, duplicate_err = fmt.extract(data, destination)
    assert(duplicate == nil and duplicate_err.code == "already_exists")

    local async_destination = p.join(root, name .. "-async-out")
    local async_extracted = assert(util.await(assert(fmt.extract(data, async_destination, { async = true })), 5))
    assert(#async_extracted == #entries)
    assert(fs.read(p.join(async_destination, "dir", "notes.txt")) == "hello archive")

    local overwritten = assert(fmt.extract(data, destination, { overwrite = true }))
    assert(#overwritten == #entries)

    local limited, limit_err = fmt.read(data, { max_output_bytes = 16 })
    assert(limited == nil and limit_err.code == "too_large")

    local malformed, malformed_err = fmt.read("not an archive")
    assert(malformed == nil and malformed_err.code == "data_error")

    local empty_data = assert(fmt.write({}))
    local empty_entries = assert(fmt.read(empty_data))
    assert(#empty_entries == 0)
end

test_format("tar", archive.tar)
test_format("zip", archive.zip)

local store_data = assert(archive.zip.write(entries, { compression = "store" }))
verify_entries(assert(archive.zip.read(store_data)))
if halite.compression and halite.compression.zlib then
    local deflate_data = assert(archive.zip.write(entries, { compression = "deflate", level = 6 }))
    assert(#deflate_data < #store_data)
    verify_entries(assert(archive.zip.read(deflate_data)))
    local auto_data = assert(archive.zip.write(entries))
    verify_entries(assert(archive.zip.read(auto_data)))
else
    local unsupported, unsupported_err = archive.zip.write(entries, { compression = "deflate" })
    assert(unsupported == nil and unsupported_err.code == "unsupported")
end

local long_name = string.rep("segment/", 14) .. "end.txt"
local long_entries = { { name = long_name, data = "long" } }
local tar_long = assert(archive.tar.write(long_entries))
local tar_long_read = assert(archive.tar.read(tar_long))
assert(#tar_long_read == 1 and tar_long_read[1].name == long_name)
local zip_long = assert(archive.zip.write(long_entries))
local zip_long_read = assert(archive.zip.read(zip_long))
assert(#zip_long_read == 1 and zip_long_read[1].name == long_name)

local too_long_name = string.rep("a/", 150) .. "file.txt"
local long_bad, long_err = archive.tar.write({ { name = too_long_name, data = "x" } })
assert(long_bad == nil and (long_err.code == "name_too_long" or long_err.code == "invalid_argument"))

local invalid_entries = {
    { name = "../escape.txt", data = "x" },
    { name = "/absolute.txt", data = "x" },
    { name = "back\\slash.txt", data = "x" },
    { name = "drive:name.txt", data = "x" },
    { name = "dir//double.txt", data = "x" },
}
for i = 1, #invalid_entries do
    local bad, err = archive.tar.write({ invalid_entries[i] })
    assert(bad == nil and err.code == "invalid_argument")
    bad, err = archive.zip.write({ invalid_entries[i] })
    assert(bad == nil and err.code == "invalid_argument")
end

local dir_data_bad, dir_data_err = archive.zip.write({ { name = "dir/", data = "x" } })
assert(dir_data_bad == nil and dir_data_err.code == "invalid_argument")
local duplicate_bad, duplicate_err = archive.tar.write({
    { name = "same.txt", data = "a" },
    { name = "same.txt", data = "b" },
})
assert(duplicate_bad == nil and duplicate_err.code == "invalid_argument")
local level_bad, level_err = archive.zip.write(entries, { level = 99 })
assert(level_bad == nil and level_err.code == "invalid_argument")

local extract_into_file = p.join(root, "file-destination")
assert(fs.write(extract_into_file, "x") == true)
local dest_bad, dest_err = archive.tar.extract(assert(archive.tar.write(entries)), extract_into_file)
assert(dest_bad == nil and dest_err.code == "not_directory")

assert(fs.remove(root, { recursive = true, missing_ok = true }) == true)
