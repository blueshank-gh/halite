assert(type(halite) == "table")
assert(type(halite.version) == "string")
assert(type(halite.runtime) == "table")
assert(type(halite.util) == "table")
assert(type(halite.fs) == "table")
assert(type(halite.kv) == "table")
assert(type(halite.pipe) == "table" and type(halite.pipe.pair) == "function")
assert(type(halite.hash) == "table" and type(halite.hash.sha256) == "function")
assert(type(halite.compression) == "table")
assert(type(halite.archive) == "table" and type(halite.archive.zip) == "table")
assert(type(halite.fs.open) == "function" and type(halite.fs.chmod) == "function")
assert(type(halite.buffer) == "table" and type(halite.buffer.new) == "function")
assert(type(halite.codecs) == "table" and type(halite.codecs.json) == "table")
assert(type(halite.codecs.toml) == "table" and type(halite.codecs.yaml) == "table")
if halite.sodium ~= nil then
    assert(type(halite.sodium) == "table" and type(halite.sodium.randombytes) == "function")
end

local root = assert(halite.fs.temp({ directory = true }))
local file = halite.fs.path.join(root, "runtime.txt")
assert(halite.fs.write(file, "payload-12345"))

local t0 = halite.util.now()
assert(type(t0) == "number")
halite.util.sleep(0.005)
assert(halite.util.now() >= t0)

local uuid = halite.util.uuid()
assert(type(uuid) == "string" and #uuid == 36)
assert(uuid:match("^[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]%-[0-9a-f][0-9a-f][0-9a-f][0-9a-f]%-4[0-9a-f][0-9a-f][0-9a-f]%-[89ab][0-9a-f][0-9a-f][0-9a-f]%-[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]$"))
assert(uuid ~= halite.util.uuid())

local stats = halite.runtime.stats()
assert(stats.io_workers >= 0)
assert(stats.capacity > 0)

local bad, code, message = halite.runtime.configure({ capacity = 0 })
assert(bad == nil and code == "invalid_argument" and type(message) == "string")
bad, code = halite.runtime.configure({ max_events = -1 })
assert(bad == nil and code == "invalid_argument")
bad, code = halite.runtime.configure({ io_threads = "many" })
assert(bad == nil and code == "invalid_argument")

local configured = halite.runtime.configure({
    capacity = 128,
    max_events = 16,
    max_errors = 16,
    max_error_bytes = 8192,
    io_threads = 1,
})
assert(type(configured) == "table" and configured.capacity == 128 and configured.max_events == 16)
assert(halite.runtime.configure({ io_threads = "auto" }) ~= nil)
assert(halite.runtime.configure({ io_threads = 1 }) ~= nil)

local bad_option, bad_err = halite.fs.read(file, { on_response = function() end })
assert(bad_option == nil and bad_err == "invalid_argument")
bad_option, bad_err = halite.fs.read(file, { async = "yes" })
assert(bad_option == nil and bad_err == "invalid_argument")

local op = assert(halite.fs.read(file, { async = true }))
assert(op:status() == "pending" or op:status() == "done")
assert(type(op:id()) == "number")
local data, read_err = halite.util.await(op, 5)
assert(data == "payload-12345" and read_err == nil)
assert(op:status() == "done")
assert(op:close() == false)
local closed_cb, closed_cb_err = op:on_response(function() end)
assert(closed_cb == nil and closed_cb_err == "closed")
local repeated, repeated_err = halite.util.await(op, 5)
assert(repeated == "payload-12345" and repeated_err == nil)

local seen = nil
local op_cb = assert(halite.fs.read(file, {
    async = true,
    on_response = function(value)
        seen = value
    end,
}))
local deadline = halite.util.now() + 5
while seen == nil and halite.util.now() < deadline do
    halite.runtime()
end
assert(seen == "payload-12345")
assert(op_cb:status() == "done")
assert(op_cb:close() == false)

local missing_path = halite.fs.path.join(root, "missing.txt")
local callback_error = nil
local op_err = assert(halite.fs.read(missing_path, {
    async = true,
    on_error = function(err)
        callback_error = err
    end,
}))
deadline = halite.util.now() + 5
while callback_error == nil and halite.util.now() < deadline do
    halite.runtime()
end
assert(type(callback_error) == "table")
assert(callback_error.code == "not_found" and callback_error.module == "fs")
assert(type(callback_error.message) == "string")
local error_value, await_error = halite.util.await(op_err, 5)
assert(error_value == nil and await_error.code == "not_found")
assert(op_err:status() == "error" and op_err:close() == false)
local error_value_again, await_error_again = halite.util.await(op_err, 5)
assert(error_value_again == nil and await_error_again.code == "not_found")

local reentrant_result = nil
local op_reentrant = assert(halite.fs.read(file, {
    async = true,
    on_response = function()
        local value, err = halite.runtime()
        reentrant_result = { value = value, err = err }
    end,
}))
deadline = halite.util.now() + 5
while reentrant_result == nil and halite.util.now() < deadline do
    halite.runtime()
end
assert(reentrant_result.value == nil and reentrant_result.err == "reentrant")
halite.util.await(op_reentrant, 5)

local handled_error = nil
local handler_reentrant_ok = false
assert(halite.runtime.on_error(function(err)
    handled_error = err
    local value, code = halite.runtime()
    handler_reentrant_ok = (value == nil and code == "reentrant")
end) == true)
local op_throw = assert(halite.fs.read(file, {
    async = true,
    on_response = function()
        error("callback boom")
    end,
}))
deadline = halite.util.now() + 5
while handled_error == nil and halite.util.now() < deadline do
    local _, errors = halite.runtime()
    if type(errors) == "table" and #errors > 0 then
        local found = false
        for i = 1, #errors do
            if errors[i].source == "fs response" and string.find(errors[i].message, "boom", 1, true) then
                found = true
            end
        end
        assert(found)
        handled_error = handled_error or errors[1]
    end
end
assert(handled_error ~= nil and handled_error.source == "fs response")
assert(handler_reentrant_ok)
assert(halite.runtime.on_error(nil) == true)
assert(halite.util.await(op_throw, 5) == "payload-12345")

local fallback_value, fallback_err = nil, nil
local op_fallback = assert(halite.fs.read(missing_path, {
    async = true,
    on_response = function(value, err)
        fallback_value = value
        fallback_err = err
    end,
}))
deadline = halite.util.now() + 5
while fallback_err == nil and halite.util.now() < deadline do
    halite.runtime()
end
assert(fallback_value == nil and type(fallback_err) == "table")
assert(fallback_err.code == "not_found" and fallback_err.module == "fs")

local pump_errors = {}
assert(halite.runtime.on_error(function(err)
    pump_errors[#pump_errors + 1] = err.source
    local value, code = halite.runtime()
    assert(value == nil and code == "reentrant")
end) == true)
local op_pump_throw = assert(halite.fs.read(file, {
    async = true,
    on_response = function()
        error("pump boom")
    end,
}))
assert(halite.util.await(op_pump_throw, 5) == "payload-12345")
assert(#pump_errors == 1 and pump_errors[1] == "fs response")
assert(halite.runtime.on_error(nil) == true)

halite.runtime.errors()
local queued_seen = 0
local queued_one = assert(halite.fs.read(file, {
    async = true,
    on_response = function()
        queued_seen = queued_seen + 1
        error("queued one")
    end,
}))
local queued_two = assert(halite.fs.read(file, {
    async = true,
    on_response = function()
        queued_seen = queued_seen + 1
        error("queued two")
    end,
}))
deadline = halite.util.now() + 5
while queued_seen < 2 and halite.util.now() < deadline do
    halite.runtime.poll()
    halite.util.sleep(0.001)
end
assert(queued_seen == 2)
local handler_calls = 0
assert(halite.runtime.on_error(function()
    handler_calls = handler_calls + 1
    assert(halite.runtime.on_error(nil) == true)
end) == true)
assert(halite.util.await(function()
    local pending = assert(halite.fs.read(file, { async = true }))
    return pending:await()
end, 5) == "payload-12345")
assert(handler_calls == 1)
local remaining_errors = halite.runtime.errors()
assert(type(remaining_errors) == "table" and #remaining_errors == 1)
assert(remaining_errors[1].source == "fs response")
assert(string.find(remaining_errors[1].message, "queued two", 1, true))

local coroutine_a, coroutine_b = halite.util.await(function()
    local first = assert(halite.fs.read(file, { async = true }))
    local second = assert(halite.fs.read(file, { async = true }))
    local a = first:await()
    local b = second:await()
    return a, b
end, 5)
assert(coroutine_a == "payload-12345" and coroutine_b == "payload-12345")

local coroutine_ok, coroutine_err, coroutine_traceback = halite.util.await(function()
    error("coroutine boom")
end, 5)
assert(coroutine_ok == nil and type(coroutine_err) == "string")
assert(string.find(coroutine_err, "coroutine boom", 1, true))
assert(type(coroutine_traceback) == "string")

local timeout_value, timeout_err = halite.util.await(assert(halite.fs.read(file, { async = true })), 5)
assert(timeout_value == "payload-12345")

local copy_target = halite.fs.path.join(root, "copy.bin")
local op_copy = assert(halite.fs.copy(file, copy_target, { async = true, overwrite = true }))
local cancelled = op_copy:cancel()
if cancelled then
    local value, cancel_err = halite.util.await(op_copy, 5)
    assert(value == nil and cancel_err.code == "closed")
else
    assert(halite.util.await(op_copy, 5) == true)
end

local closed_op = assert(halite.fs.read(file, { async = true }))
assert(closed_op:close() == true)
assert(closed_op:status() == "closed")
local closed_value, closed_err = halite.util.await(closed_op, 5)
assert(closed_value == nil and closed_err.code == "closed")

local function wait_idle()
    local wait_deadline = halite.util.now() + 5
    while halite.util.now() < wait_deadline do
        halite.runtime()
        local current = halite.runtime.stats()
        if current.queued == 0 and current.active == 0 and current.completions == 0 then
            return
        end
        halite.util.sleep(0.001)
    end
    error("runtime did not become idle")
end

wait_idle()
local inline_ok = halite.runtime.configure({ capacity = 128, io_threads = 0 })
assert(type(inline_ok) == "table" and inline_ok.io_workers == 0)
local inline_op = assert(halite.fs.read(file, { async = true }))
local busy_stats, busy_code = halite.runtime.configure({ io_threads = 1 })
assert(busy_stats == nil and busy_code == "busy")
assert(halite.util.await(inline_op, 5) == "payload-12345")
assert(halite.runtime.configure({ capacity = 1, io_threads = 0 }) ~= nil)
local first_queued = assert(halite.fs.read(file, { async = true }))
local second_queued, second_err = halite.fs.read(file, { async = true })
assert(second_queued == nil and second_err == "queue_full")
assert(halite.util.await(first_queued, 5) == "payload-12345")
assert(halite.runtime.configure({ capacity = 256, max_events = 16, io_threads = 2 }) ~= nil)

local concurrent = {}
for i = 1, 8 do
    concurrent[i] = assert(halite.fs.read(file, { async = true }))
end
for i = 1, #concurrent do
    assert(halite.util.await(concurrent[i], 5) == "payload-12345")
end
wait_idle()
assert(halite.runtime.configure({ io_threads = 1 }) ~= nil)

local fire_seen = nil
halite.fs.read(file, {
    async = true,
    on_response = function(value)
        fire_seen = value
    end,
})
deadline = halite.util.now() + 5
while fire_seen == nil and halite.util.now() < deadline do
    halite.runtime()
end
assert(fire_seen == "payload-12345")

assert(halite.fs.remove(root, { recursive = true }) == true)
print("runtime tests ok")
