local fs = halite.fs
local kv = halite.kv
local p = fs.path
local util = halite.util

local root = assert(fs.temp({ directory = true }))
local source = p.join(root, "source.bin")
assert(fs.write(source, string.rep("payload-", 64 * 1024)))

local ops = {}
for i = 1, 8 do
    ops[i] = assert(fs.copy(source, p.join(root, "copy-" .. i .. ".bin"), { async = true, overwrite = true }))
end
ops[1]:cancel()
for i = 2, 4 do
    assert(util.await(ops[i], 10) == true)
end

local db = assert(kv.open(p.join(root, "store.hkv"), { durable = false }))
assert(db:set("lifecycle", "pending"))
for i = 1, 16 do
    assert(db:set("key:" .. i, string.rep("v", 256), { async = true }) ~= nil)
end
if halite.sqlite then
    local sqlite_db = assert(halite.sqlite.open(p.join(root, "shutdown.sqlite")))
    assert(sqlite_db:exec("CREATE TABLE pending (x INTEGER)") == true)
    assert(sqlite_db:exec("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 20000) SELECT count(*) FROM c", { async = true }) ~= nil)
    for i = 1, 8 do
        assert(sqlite_db:run("INSERT INTO pending VALUES (?)", { i }, { async = true }) ~= nil)
    end
end
local pipe_reader, pipe_writer = assert(halite.pipe.pair())
assert(pipe_reader:read(16, { async = true }) ~= nil)
keepalive_pipe_reader = pipe_reader
keepalive_pipe_writer = pipe_writer
local remaining = {}
for i = 5, 8 do
    remaining[#remaining + 1] = ops[i]
end
assert(#remaining == 4)
