local path = arg and arg[1] or "config.json"

local config = {
    name = "halite",
    enabled = true,
    limits = { max_rows = 1000 },
}

if halite.fs.exists(path) then
    local text = assert(halite.fs.read(path))
    config = assert(halite.codecs.json.decode(text))
end

config.updated = true
local encoded = assert(halite.codecs.json.encode(config, { pretty = true }))
assert(halite.fs.write(path, encoded .. "\n", { atomic = true }))

local buffer = halite.buffer.new()
buffer:write_u32(0x12345678, { endian = "be" })
buffer:write_string(tostring(config.name))
print(buffer:hex())
assert(halite.fs.write(path .. ".bin", buffer:tostring(), { atomic = true }))
