local compression = halite.compression
local util = halite.util

assert(type(compression) == "table")

local payload = string.rep("halite compression payload\0\255", 2000) .. "tail"
local empty = ""

local function round_trip(name, codec, default_level)
    local compressed = assert(codec.compress(payload, { level = default_level }))
    assert(type(compressed) == "string" and #compressed < #payload)
    local decompressed = assert(codec.decompress(compressed))
    assert(decompressed == payload)

    local async_compressed = assert(util.await(assert(codec.compress(payload, { level = default_level, async = true })), 5))
    assert(type(async_compressed) == "string")
    local async_decompressed = assert(util.await(assert(codec.decompress(async_compressed, { async = true })), 5))
    assert(async_decompressed == payload)

    local empty_compressed = assert(codec.compress(empty))
    assert(assert(codec.decompress(empty_compressed)) == empty)

    local malformed, malformed_err = codec.decompress("this is not compressed data")
    assert(malformed == nil and malformed_err.module == "compression")
    assert(malformed_err.code == "data_error" or malformed_err.code == "invalid_argument")

    local truncated, truncated_err = codec.decompress(compressed:sub(1, math.max(1, math.floor(#compressed / 2))))
    assert(truncated == nil and truncated_err.code == "data_error")

    local limited, limit_err = codec.decompress(compressed, { max_output_bytes = 16 })
    assert(limited == nil and limit_err.code == "too_large")

    local bad_level, level_err = codec.compress(payload, { level = 999 })
    assert(bad_level == nil and level_err.code == "invalid_argument")
end

local count = 0
if compression.gzip then
    count = count + 1
    round_trip("gzip", compression.gzip, 6)
end
if compression.zlib then
    count = count + 1
    round_trip("zlib", compression.zlib, 6)
end
if compression.zstd then
    count = count + 1
    round_trip("zstd", compression.zstd, 3)
end
if compression.brotli then
    count = count + 1
    round_trip("brotli", compression.brotli, 4)
end

if compression.gzip and compression.zlib then
    local gzip_data = assert(compression.gzip.compress(payload))
    local wrong, wrong_err = compression.zlib.decompress(gzip_data)
    assert(wrong == nil and wrong_err.code == "data_error")
    local zlib_data = assert(compression.zlib.compress(payload))
    wrong, wrong_err = compression.gzip.decompress(zlib_data)
    assert(wrong == nil and wrong_err.code == "data_error")
end

if compression.zstd then
    local empty_compressed = assert(compression.zstd.compress(""))
    assert(assert(compression.zstd.decompress(empty_compressed)) == "")
end
