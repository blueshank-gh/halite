local fs = halite.fs
local p = fs.path

local root = assert(fs.temp({ directory = true }))
local path = p.join(root, "stream.bin")

local file = assert(fs.open(path, { mode = "readwrite", create = true, truncate = true }))
assert(file:write("hello stream") == 12)
assert(file:write_at(6, "world!") == 6)
assert(file:seek(0, "set") == 0)
print(assert(file:read(64)))

local mapping = assert(file:map({ write = true, offset = 0, length = 5 }))
assert(mapping:write(0, "HELLO") == true)
assert(mapping:flush() == true)
mapping:close()
file:close()

print(assert(fs.read(path)))
assert(fs.remove(root, { recursive = true, missing_ok = true }) == true)
