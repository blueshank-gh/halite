local root = assert(halite.fs.temp({ directory = true }))
local store_path = halite.fs.path.join(root, "secrets.hkv")

local key = halite.sodium.secretbox.keygen()
local db = assert(halite.kv.open(store_path, { durable = true }))

local sealed = assert(halite.sodium.secretbox.encode("confidential note", key))
assert(db:set("note", sealed))

local loaded = assert(db:get("note"))
local plain = assert(halite.sodium.secretbox.decode(loaded, key))
print(plain)

local digest = assert(halite.sodium.hash.sha256(sealed))
print("sealed " .. tostring(#sealed) .. " bytes, sha256 " .. assert(halite.codecs.hex.encode(digest)))

assert(db:close())
assert(halite.fs.remove(root, { recursive = true }) == true)
