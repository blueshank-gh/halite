local fs = halite.fs
local p = fs.path

local root = assert(fs.temp({ directory = true }))
local destination = p.join(root, "archive-out")
local entries = {
    { name = "notes/", directory = true },
    { name = "notes/readme.txt", data = "hello archive" },
    { name = "data.bin", data = "\0\1\2\255" },
}

local bytes = assert(halite.archive.zip.write(entries))
local decoded = assert(halite.archive.zip.read(bytes))
print("entries", #decoded)
assert(halite.archive.zip.extract(bytes, destination) ~= nil)
print(assert(fs.read(p.join(destination, "notes", "readme.txt"))))
assert(fs.remove(root, { recursive = true, missing_ok = true }) == true)
