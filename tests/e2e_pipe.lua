local pipe = halite.pipe
local util = halite.util
local fs = halite.fs
local p = fs.path

assert(type(pipe) == "table")
assert(type(pipe.pair) == "function")
assert(type(pipe.create) == "function")
assert(type(pipe.open) == "function")
assert(type(pipe.remove) == "function")

local root = assert(fs.temp({ directory = true }))
local token = p.basename(root):gsub("[^%w%-_]", "-")
local counter = 0
local function unique_name(prefix)
    counter = counter + 1
    return prefix .. "-" .. token .. "-" .. counter
end

local reader, writer = assert(pipe.pair())
assert(type(reader) == "userdata" and type(writer) == "userdata")
assert(reader:is_open() == true and writer:is_open() == true)
assert(writer:write("hello") == 5)
assert(reader:read(10) == "hello")

local wrong, wrong_err = writer:read(1)
assert(wrong == nil and wrong_err.code == "invalid_argument" and wrong_err.module == "pipe")
wrong, wrong_err = reader:write("x")
assert(wrong == nil and wrong_err.code == "invalid_argument")
assert(writer:write("") == 0)
assert(writer:close() == true)
assert(writer:close() == false and writer:is_open() == false)

local closed_value, closed_err = writer:write("x")
assert(closed_value == nil and closed_err.code == "closed")
assert(reader:read(10) == "")
assert(reader:read(10) == "")
assert(reader:close() == true)
closed_value, closed_err = reader:read(10)
assert(closed_value == nil and closed_err.code == "closed")

reader, writer = assert(pipe.pair())
local bad, bad_err = reader:read(0)
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = reader:read(-1)
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = reader:read("many")
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = reader:write(42)
assert(bad == nil and bad_err.code == "invalid_argument")
reader:close()
writer:close()

reader, writer = assert(pipe.pair())
local payload = string.rep("a\0b\255", 40000)
local write_op = assert(writer:write(payload, { async = true }))
local chunks = {}
local total = 0
while total < #payload do
    local chunk, read_err = reader:read(8192)
    assert(chunk ~= nil and read_err == nil)
    assert(#chunk > 0)
    chunks[#chunks + 1] = chunk
    total = total + #chunk
end
assert(table.concat(chunks) == payload)
assert(util.await(write_op, 5) == #payload)
assert(writer:close() == true)
assert(reader:read(16) == "")
assert(reader:close() == true)

reader, writer = assert(pipe.pair())
local read_op = assert(reader:read(16, { async = true }))
assert(writer:write("async") == 5)
assert(util.await(read_op, 5) == "async")

local seen = nil
local callback_op = assert(writer:write("cb", {
    async = true,
    on_complete = function(count)
        seen = count
    end,
}))
assert(reader:read(16) == "cb")
assert(util.await(callback_op, 5) == 2)
local deadline = util.now() + 5
while seen == nil and util.now() < deadline do
    halite.runtime()
end
assert(seen == 2)

local timeout_op = assert(reader:read(4, { async = true, timeout_ms = 50 }))
local timeout_value, timeout_err = util.await(timeout_op, 5)
assert(timeout_value == nil and timeout_err.code == "timeout" and timeout_err.module == "pipe")
writer:close()
reader:close()

reader, writer = assert(pipe.pair())
local blocked_op = assert(reader:read(4, { async = true }))
halite.runtime()
assert(reader:close() == true)
local blocked_value, blocked_err = util.await(blocked_op, 5)
assert(blocked_value == nil and blocked_err.code == "closed")
writer:close()

local function endpoint_round_trip(prefix, server_mode, client_mode)
    local name = unique_name(prefix)
    local server_op = assert(pipe.create(name, { mode = server_mode, async = true, timeout_ms = 5000 }))
    local client = assert(pipe.open(name, { mode = client_mode, timeout_ms = 5000 }))
    local server = assert(util.await(server_op, 5))
    assert(server:is_open() and client:is_open())
    if server_mode == "read" then
        assert(client:write("named") == 5)
        assert(server:read(16) == "named")
        assert(client:write("more") == 4)
        assert(server:read(16) == "more")
        assert(client:close() == true)
        assert(server:read(16) == "")
        local failed, failed_err = client:write("x")
        assert(failed == nil and failed_err.code == "closed")
        assert(server:close() == true)
    else
        assert(server:write("reply") == 5)
        assert(client:read(16) == "reply")
        assert(server:close() == true)
        assert(client:read(16) == "")
        assert(client:close() == true)
    end
    assert(pipe.remove(name) == true)
    assert(pipe.remove(name, { missing_ok = true }) == true)
end

endpoint_round_trip("halite-pipe-rw", "read", "write")
endpoint_round_trip("halite-pipe-wr", "write", "read")

local replace_name = unique_name("halite-pipe-replace")
local replace_server_op = assert(pipe.create(replace_name, { mode = "read", async = true, timeout_ms = 5000 }))
local replace_client = assert(pipe.open(replace_name, { mode = "write", timeout_ms = 5000 }))
local replace_server = assert(util.await(replace_server_op, 5))
replace_server:close()
replace_client:close()

replace_server_op = assert(pipe.create(replace_name, { mode = "read", replace = true, async = true, timeout_ms = 5000 }))
replace_client = assert(pipe.open(replace_name, { mode = "write", timeout_ms = 5000 }))
replace_server = assert(util.await(replace_server_op, 5))
replace_server:close()
replace_client:close()
assert(pipe.remove(replace_name, { missing_ok = true }) == true)

local duplicate_name = unique_name("halite-pipe-dup")
local duplicate_server_op = assert(pipe.create(duplicate_name, { mode = "read", async = true, timeout_ms = 5000 }))
local duplicate, duplicate_err = pipe.create(duplicate_name, { mode = "read", timeout_ms = 50 })
assert(duplicate == nil and duplicate_err.code == "already_exists")
local duplicate_client = assert(pipe.open(duplicate_name, { mode = "write", timeout_ms = 5000 }))
local duplicate_server = assert(util.await(duplicate_server_op, 5))
assert(duplicate_client:write("ok") == 2)
assert(duplicate_server:read(8) == "ok")
duplicate_server:close()
duplicate_client:close()
assert(util.await(assert(pipe.remove(duplicate_name, { async = true })), 5) == true)
assert(util.await(assert(pipe.remove(duplicate_name, { missing_ok = true, async = true })), 5) == true)

local timeout_name = unique_name("halite-pipe-timeout")
local wait_op = assert(pipe.create(timeout_name, { mode = "write", async = true, timeout_ms = 60 }))
local wait_value, wait_err = util.await(wait_op, 5)
assert(wait_value == nil and wait_err.code == "timeout" and wait_err.module == "pipe")
assert(util.await(assert(pipe.remove(timeout_name, { missing_ok = true, async = true })), 5) == true)

local missing_name = unique_name("halite-pipe-missing")
bad, bad_err = pipe.open(missing_name, { mode = "read", timeout_ms = 50 })
assert(bad == nil and bad_err.code == "not_found" and bad_err.module == "pipe")
bad, bad_err = pipe.create("", { mode = "read" })
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = pipe.create("a\0b", { mode = "read" })
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = pipe.create(unique_name("halite-pipe-badmode"), { mode = "sideways" })
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = pipe.create(unique_name("halite-pipe-nomode"), {})
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = pipe.open(unique_name("halite-pipe-badopt"), { mode = "read", async = "yes" })
assert(bad == nil and bad_err.code == "invalid_argument")
bad, bad_err = pipe.remove("", {})
assert(bad == nil and bad_err.code == "invalid_argument")

assert(fs.remove(root, { recursive = true, missing_ok = true }) == true)
