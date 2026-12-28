local path = arg and arg[1] or "notes.hkv"
local db = assert(halite.kv.open(path, { durable = true }))

local batch = assert(db:batch())
batch:set("note:2", "buy rocks"):set("note:3", "polish selenite")
assert(batch:commit())

assert(db:set("note:1", "collect halite"))

local entries = assert(db:entries({ prefix = "note:" }))
for i = 1, #entries do
    print(entries[i].key .. " = " .. entries[i].value)
end

print("entries: " .. tostring(db:count()))
assert(db:delete("note:2"))
assert(db:sync())
assert(db:close())
