local hash = halite.hash
local hex = halite.codecs.hex.encode

assert(type(hash) == "table")
assert(type(hash.crc32) == "function")
assert(type(hash.crc32c) == "function")
assert(type(hash.adler32) == "function")
assert(type(hash.sha256) == "function")

assert(hash.crc32("") == 0)
assert(hash.crc32c("") == 0)
assert(hash.adler32("") == 1)
assert(hash.crc32("123456789") == 3421780262)
assert(hash.crc32c("123456789") == 3808858755)
assert(hash.adler32("Wikipedia") == 300286872)

assert(hash.crc32("56789", hash.crc32("1234")) == hash.crc32("123456789"))
assert(hash.crc32c("56789", hash.crc32c("1234")) == hash.crc32c("123456789"))
assert(hash.adler32("pedia", hash.adler32("Wiki")) == hash.adler32("Wikipedia"))

local empty_digest = hash.sha256("")
assert(#empty_digest == 32)
assert(hex(empty_digest) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
assert(hex(hash.sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")

local binary = "\0\1\2\255" .. string.rep("x", 1000)
assert(#hash.sha256(binary) == 32)
assert(hash.crc32(binary) == hash.crc32(string.rep("x", 1000), hash.crc32("\0\1\2\255")))

local value, err = hash.crc32()
assert(value == nil and err.code == "invalid_argument" and err.module == "hash")
value, err = hash.crc32("data", -1)
assert(value == nil and err.code == "invalid_argument")
value, err = hash.crc32("data", 4294967296)
assert(value == nil and err.code == "invalid_argument")
value, err = hash.crc32c("data", "seed")
assert(value == nil and err.code == "invalid_argument")
value, err = hash.adler32("data", 4294967296)
assert(value == nil and err.code == "invalid_argument")
value, err = hash.sha256(123)
assert(value == nil and err.code == "invalid_argument")
