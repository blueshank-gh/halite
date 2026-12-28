local reader, writer = assert(halite.pipe.pair())

local write = assert(writer:write("hello from halite", { async = true }))
local message = assert(reader:read(64))
print(message)
assert(halite.util.await(write, 5) == 17)

assert(writer:close() == true)
assert(reader:read(64) == "")
assert(reader:close() == true)
