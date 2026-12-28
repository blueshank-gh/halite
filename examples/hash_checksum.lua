local hash = halite.hash
local hex = halite.codecs.hex.encode

local digest = assert(hash.sha256("hello from halite"))
print("sha256", hex(digest))
print("crc32", assert(hash.crc32("hello from halite")))
print("crc32c", assert(hash.crc32c("hello from halite")))
print("uuid", assert(halite.util.uuid()))
