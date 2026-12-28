#include "halite_compression.hpp"

#include "halite_file.hpp"
#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#if defined(HALITE_ENABLE_ZLIB)
    #include <zlib.h>
#endif
#if defined(HALITE_ENABLE_ZSTD)
    #include <zstd.h>
#endif
#if defined(HALITE_ENABLE_BROTLI)
    #include <brotli/decode.h>
    #include <brotli/encode.h>
#endif

namespace halite
{
    namespace
    {
        using Error = file_detail::Error;
        using PushFn = std::function<int(lua_State*)>;

        constexpr long long k_default_max_output = 64LL * 1024 * 1024;
        constexpr long long k_max_output_limit = 1024LL * 1024 * 1024;
        constexpr std::size_t k_stream_chunk = 65536;

        enum class Codec
        {
            zlib,
            gzip,
            zstd,
            brotli
        };

        int compression_fail(lua_State* L, const std::string& code, const std::string& message)
        {
            lua_pushnil(L);
            push_error_table(L, code.c_str(), message, "compression");
            return 2;
        }

        bool get_string_arg(lua_State* L, int index, std::string& out)
        {
            if (lua_type(L, index) != LUA_TSTRING)
            {
                return false;
            }
            std::size_t length = 0;
            const char* data = lua_tolstring(L, index, &length);
            out.assign(data != nullptr ? data : "", length);
            return true;
        }

        bool is_cancelled(const std::atomic<bool>* cancelled)
        {
            return cancelled != nullptr && cancelled->load(std::memory_order_acquire);
        }

        int start_async(lua_State* L, OpOptions& options, Runtime::Job job, PushFn push)
        {
            std::shared_ptr<OperationState> state = make_operation(L, "compression", options, std::move(push));
            if (!state)
            {
                return compression_fail(L, "closed", "runtime is closed");
            }
            std::string code;
            std::string message;
            if (!start_operation(L, state, std::move(job), code, message))
            {
                return compression_fail(L, code, message);
            }
            push_operation(L, state);
            return 1;
        }

        PushFn make_string_push(const std::shared_ptr<std::string>& value)
        {
            return [value](lua_State* L) -> int {
                lua_util::push_string(L, *value);
                return 1;
            };
        }

#if defined(HALITE_ENABLE_ZLIB)
        Error zlib_error(int value, bool decompress)
        {
            if (value == Z_MEM_ERROR)
            {
                return Error{ "out_of_memory", "zlib allocation failed" };
            }
            if (value == Z_DATA_ERROR || value == Z_NEED_DICT)
            {
                return Error{ "data_error", decompress ? "invalid zlib or gzip data" : "zlib data error" };
            }
            if (value == Z_BUF_ERROR)
            {
                return Error{ "data_error", decompress ? "truncated zlib or gzip data" : "zlib buffer error" };
            }
            return Error{ "internal", "zlib operation failed" };
        }

        Error zlib_compress(const std::string& input, long long level, bool gzip, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            z_stream stream{};
            const int window_bits = gzip ? (15 + 16) : 15;
            int result = deflateInit2(&stream, static_cast<int>(level), Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
            if (result != Z_OK)
            {
                return zlib_error(result, false);
            }
            std::string output;
            char buffer[k_stream_chunk];
            std::size_t offset = 0;
            for (;;)
            {
                if (is_cancelled(cancelled))
                {
                    deflateEnd(&stream);
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (stream.avail_in == 0 && offset < input.size())
                {
                    const std::size_t chunk = std::min<std::size_t>(input.size() - offset, 0x40000000u);
                    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                    stream.avail_in = static_cast<uInt>(chunk);
                    offset += chunk;
                }
                const bool finishing = offset >= input.size() && stream.avail_in == 0;
                stream.next_out = reinterpret_cast<Bytef*>(buffer);
                stream.avail_out = static_cast<uInt>(sizeof(buffer));
                result = deflate(&stream, finishing ? Z_FINISH : Z_NO_FLUSH);
                const std::size_t produced = sizeof(buffer) - stream.avail_out;
                if (produced > 0)
                {
                    output.append(buffer, produced);
                }
                if (result == Z_STREAM_END)
                {
                    break;
                }
                if (result != Z_OK)
                {
                    deflateEnd(&stream);
                    return zlib_error(result, false);
                }
            }
            deflateEnd(&stream);
            out = std::move(output);
            return {};
        }

        Error zlib_decompress(const std::string& input, long long max_output, bool gzip, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            if (input.empty())
            {
                return Error{ "data_error", "compressed data is empty" };
            }
            z_stream stream{};
            const int window_bits = gzip ? (15 + 16) : 15;
            int result = inflateInit2(&stream, window_bits);
            if (result != Z_OK)
            {
                return zlib_error(result, true);
            }
            std::string output;
            char buffer[k_stream_chunk];
            std::size_t offset = 0;
            for (;;)
            {
                if (is_cancelled(cancelled))
                {
                    inflateEnd(&stream);
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (stream.avail_in == 0 && offset < input.size())
                {
                    const std::size_t chunk = std::min<std::size_t>(input.size() - offset, 0x40000000u);
                    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                    stream.avail_in = static_cast<uInt>(chunk);
                    offset += chunk;
                }
                stream.next_out = reinterpret_cast<Bytef*>(buffer);
                stream.avail_out = static_cast<uInt>(sizeof(buffer));
                result = inflate(&stream, Z_NO_FLUSH);
                const std::size_t produced = sizeof(buffer) - stream.avail_out;
                if (produced > 0)
                {
                    if (output.size() + produced > static_cast<std::size_t>(max_output))
                    {
                        inflateEnd(&stream);
                        return Error{ "too_large", "decompressed output exceeds max_output_bytes" };
                    }
                    output.append(buffer, produced);
                }
                if (result == Z_STREAM_END)
                {
                    const bool trailing = stream.avail_in > 0 || offset < input.size();
                    inflateEnd(&stream);
                    if (trailing)
                    {
                        return Error{ "data_error", "trailing data after compressed stream" };
                    }
                    out = std::move(output);
                    return {};
                }
                if (result != Z_OK)
                {
                    inflateEnd(&stream);
                    return zlib_error(result, true);
                }
                if (produced == 0 && stream.avail_in == 0 && offset >= input.size())
                {
                    inflateEnd(&stream);
                    return Error{ "data_error", "truncated zlib or gzip data" };
                }
            }
        }
#endif

#if defined(HALITE_ENABLE_ZSTD)
        Error zstd_compress(const std::string& input, long long level, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            if (is_cancelled(cancelled))
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            const std::size_t bound = ZSTD_compressBound(input.size());
            if (ZSTD_isError(bound))
            {
                return Error{ "too_large", "compressed size exceeds zstd limits" };
            }
            std::string output(bound, '\0');
            const std::size_t written = ZSTD_compress(output.data(), output.size(), input.data(), input.size(), static_cast<int>(level));
            if (ZSTD_isError(written))
            {
                return Error{ "internal", ZSTD_getErrorName(written) };
            }
            output.resize(written);
            if (is_cancelled(cancelled))
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            out = std::move(output);
            return {};
        }

        Error zstd_decompress(const std::string& input, long long max_output, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            if (input.empty())
            {
                return Error{ "data_error", "compressed data is empty" };
            }
            ZSTD_DStream* stream = ZSTD_createDStream();
            if (stream == nullptr)
            {
                return Error{ "out_of_memory", "could not allocate zstd decoder" };
            }
            const std::size_t init = ZSTD_initDStream(stream);
            if (ZSTD_isError(init))
            {
                ZSTD_freeDStream(stream);
                return Error{ "internal", ZSTD_getErrorName(init) };
            }
            std::string output;
            char buffer[k_stream_chunk];
            ZSTD_inBuffer in{ input.data(), input.size(), 0 };
            for (;;)
            {
                if (is_cancelled(cancelled))
                {
                    ZSTD_freeDStream(stream);
                    return Error{ "cancelled", "operation was cancelled" };
                }
                ZSTD_outBuffer out_buffer{ buffer, sizeof(buffer), 0 };
                const std::size_t result = ZSTD_decompressStream(stream, &out_buffer, &in);
                if (ZSTD_isError(result))
                {
                    const std::string message = ZSTD_getErrorName(result);
                    ZSTD_freeDStream(stream);
                    return Error{ "data_error", message };
                }
                if (out_buffer.pos > 0)
                {
                    if (output.size() + out_buffer.pos > static_cast<std::size_t>(max_output))
                    {
                        ZSTD_freeDStream(stream);
                        return Error{ "too_large", "decompressed output exceeds max_output_bytes" };
                    }
                    output.append(buffer, out_buffer.pos);
                }
                if (result == 0)
                {
                    if (in.pos >= in.size)
                    {
                        ZSTD_freeDStream(stream);
                        out = std::move(output);
                        return {};
                    }
                    continue;
                }
                if (in.pos >= in.size)
                {
                    ZSTD_freeDStream(stream);
                    return Error{ "data_error", "truncated zstd stream" };
                }
            }
        }
#endif

#if defined(HALITE_ENABLE_BROTLI)
        Error brotli_compress(const std::string& input, long long level, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            BrotliEncoderState* state = BrotliEncoderCreateInstance(nullptr, nullptr, nullptr);
            if (state == nullptr)
            {
                return Error{ "out_of_memory", "could not allocate brotli encoder" };
            }
            BrotliEncoderSetParameter(state, BROTLI_PARAM_QUALITY, static_cast<uint32_t>(level));
            std::string output;
            unsigned char buffer[k_stream_chunk];
            const unsigned char* next_in = reinterpret_cast<const unsigned char*>(input.data());
            std::size_t available_in = input.size();
            for (;;)
            {
                if (is_cancelled(cancelled))
                {
                    BrotliEncoderDestroyInstance(state);
                    return Error{ "cancelled", "operation was cancelled" };
                }
                std::size_t available_out = sizeof(buffer);
                unsigned char* next_out = buffer;
                const BROTLI_BOOL ok = BrotliEncoderCompressStream(
                    state, BROTLI_OPERATION_FINISH, &available_in, &next_in, &available_out, &next_out, nullptr);
                if (ok == BROTLI_FALSE)
                {
                    BrotliEncoderDestroyInstance(state);
                    return Error{ "internal", "brotli compression failed" };
                }
                const std::size_t produced = sizeof(buffer) - available_out;
                if (produced > 0)
                {
                    output.append(reinterpret_cast<const char*>(buffer), produced);
                }
                if (BrotliEncoderIsFinished(state) != BROTLI_FALSE)
                {
                    break;
                }
            }
            BrotliEncoderDestroyInstance(state);
            if (is_cancelled(cancelled))
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            out = std::move(output);
            return {};
        }

        Error brotli_decompress(const std::string& input, long long max_output, const std::atomic<bool>* cancelled, std::string& out)
        {
            out.clear();
            if (input.empty())
            {
                return Error{ "data_error", "compressed data is empty" };
            }
            BrotliDecoderState* state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
            if (state == nullptr)
            {
                return Error{ "out_of_memory", "could not allocate brotli decoder" };
            }
            std::string output;
            unsigned char buffer[k_stream_chunk];
            const unsigned char* next_in = reinterpret_cast<const unsigned char*>(input.data());
            std::size_t available_in = input.size();
            for (;;)
            {
                if (is_cancelled(cancelled))
                {
                    BrotliDecoderDestroyInstance(state);
                    return Error{ "cancelled", "operation was cancelled" };
                }
                std::size_t available_out = sizeof(buffer);
                unsigned char* next_out = buffer;
                const BrotliDecoderResult result = BrotliDecoderDecompressStream(state, &available_in, &next_in, &available_out, &next_out, nullptr);
                const std::size_t produced = sizeof(buffer) - available_out;
                if (produced > 0)
                {
                    if (output.size() + produced > static_cast<std::size_t>(max_output))
                    {
                        BrotliDecoderDestroyInstance(state);
                        return Error{ "too_large", "decompressed output exceeds max_output_bytes" };
                    }
                    output.append(reinterpret_cast<const char*>(buffer), produced);
                }
                if (result == BROTLI_DECODER_RESULT_SUCCESS)
                {
                    const bool trailing = available_in > 0;
                    BrotliDecoderDestroyInstance(state);
                    if (trailing)
                    {
                        return Error{ "data_error", "trailing data after brotli stream" };
                    }
                    out = std::move(output);
                    return {};
                }
                if (result == BROTLI_DECODER_RESULT_ERROR)
                {
                    BrotliDecoderDestroyInstance(state);
                    return Error{ "data_error", "invalid brotli data" };
                }
                if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && available_in == 0)
                {
                    BrotliDecoderDestroyInstance(state);
                    return Error{ "data_error", "truncated brotli stream" };
                }
            }
        }
#endif

        Error compress_data(Codec codec, const std::string& input, long long level, const std::atomic<bool>* cancelled, std::string& out)
        {
            switch (codec)
            {
                case Codec::zlib:
#if defined(HALITE_ENABLE_ZLIB)
                    return zlib_compress(input, level, false, cancelled, out);
#else
                    break;
#endif
                case Codec::gzip:
#if defined(HALITE_ENABLE_ZLIB)
                    return zlib_compress(input, level, true, cancelled, out);
#else
                    break;
#endif
                case Codec::zstd:
#if defined(HALITE_ENABLE_ZSTD)
                    return zstd_compress(input, level, cancelled, out);
#else
                    break;
#endif
                case Codec::brotli:
#if defined(HALITE_ENABLE_BROTLI)
                    return brotli_compress(input, level, cancelled, out);
#else
                    break;
#endif
            }
            return Error{ "unsupported", "compression codec is not enabled" };
        }

        Error decompress_data(Codec codec, const std::string& input, long long max_output, const std::atomic<bool>* cancelled, std::string& out)
        {
            switch (codec)
            {
                case Codec::zlib:
#if defined(HALITE_ENABLE_ZLIB)
                    return zlib_decompress(input, max_output, false, cancelled, out);
#else
                    break;
#endif
                case Codec::gzip:
#if defined(HALITE_ENABLE_ZLIB)
                    return zlib_decompress(input, max_output, true, cancelled, out);
#else
                    break;
#endif
                case Codec::zstd:
#if defined(HALITE_ENABLE_ZSTD)
                    return zstd_decompress(input, max_output, cancelled, out);
#else
                    break;
#endif
                case Codec::brotli:
#if defined(HALITE_ENABLE_BROTLI)
                    return brotli_decompress(input, max_output, cancelled, out);
#else
                    break;
#endif
            }
            return Error{ "unsupported", "compression codec is not enabled" };
        }

        int compression_compress(lua_State* L, Codec codec, long long default_level, long long min_level, long long max_level)
        {
            std::string input;
            if (!get_string_arg(L, 1, input))
            {
                return compression_fail(L, "invalid_argument", "data must be a string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return compression_fail(L, code, message);
            }
            long long level = default_level;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "level", default_level, min_level, max_level, level, present, message))
            {
                release_op_options(L, options);
                return compression_fail(L, "invalid_argument", message);
            }
            auto data = std::make_shared<std::string>(std::move(input));
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            auto perform = [data, codec, level, result](const std::atomic<bool>* cancelled) -> Error {
                return compress_data(codec, *data, level, cancelled, *result);
            };
            if (options.async)
            {
                Runtime::Job job = [perform](OperationState& op_state) {
                    const Error error = perform(&op_state.cancelled);
                    if (!error.ok())
                    {
                        if (op_state.cancelled.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        operation_fail(op_state, error.code, error.message);
                        return;
                    }
                    operation_succeed(op_state);
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            const Error error = perform(nullptr);
            if (!error.ok())
            {
                return compression_fail(L, error.code, error.message);
            }
            return push(L);
        }

        int compression_decompress(lua_State* L, Codec codec)
        {
            std::string input;
            if (!get_string_arg(L, 1, input))
            {
                return compression_fail(L, "invalid_argument", "data must be a string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return compression_fail(L, code, message);
            }
            long long max_output = k_default_max_output;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "max_output_bytes", k_default_max_output, 1, k_max_output_limit, max_output, present, message))
            {
                release_op_options(L, options);
                return compression_fail(L, "invalid_argument", message);
            }
            auto data = std::make_shared<std::string>(std::move(input));
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            auto perform = [data, codec, max_output, result](const std::atomic<bool>* cancelled) -> Error {
                return decompress_data(codec, *data, max_output, cancelled, *result);
            };
            if (options.async)
            {
                Runtime::Job job = [perform](OperationState& op_state) {
                    const Error error = perform(&op_state.cancelled);
                    if (!error.ok())
                    {
                        if (op_state.cancelled.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        operation_fail(op_state, error.code, error.message);
                        return;
                    }
                    operation_succeed(op_state);
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            const Error error = perform(nullptr);
            if (!error.ok())
            {
                return compression_fail(L, error.code, error.message);
            }
            return push(L);
        }

        int gzip_compress(lua_State* L)
        {
            return compression_compress(L, Codec::gzip, 6, 0, 9);
        }

        int gzip_decompress(lua_State* L)
        {
            return compression_decompress(L, Codec::gzip);
        }

        int zlib_compress(lua_State* L)
        {
            return compression_compress(L, Codec::zlib, 6, 0, 9);
        }

        int zlib_decompress(lua_State* L)
        {
            return compression_decompress(L, Codec::zlib);
        }

        int zstd_compress(lua_State* L)
        {
            return compression_compress(L, Codec::zstd, 3, 1, 22);
        }

        int zstd_decompress(lua_State* L)
        {
            return compression_decompress(L, Codec::zstd);
        }

        int brotli_compress(lua_State* L)
        {
            return compression_compress(L, Codec::brotli, 4, 0, 11);
        }

        int brotli_decompress(lua_State* L)
        {
            return compression_decompress(L, Codec::brotli);
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }

        void push_codec_table(lua_State* L, const char* name, lua_CFunction compress, lua_CFunction decompress)
        {
            lua_createtable(L, 0, 2);
            set_function(L, "compress", compress);
            set_function(L, "decompress", decompress);
            lua_setfield(L, -2, name);
        }
    } // namespace

    void compression_push_module(lua_State* L)
    {
        lua_createtable(L, 0, 4);
#if defined(HALITE_ENABLE_ZLIB)
        push_codec_table(L, "gzip", &gzip_compress, &gzip_decompress);
        push_codec_table(L, "zlib", &zlib_compress, &zlib_decompress);
#endif
#if defined(HALITE_ENABLE_ZSTD)
        push_codec_table(L, "zstd", &zstd_compress, &zstd_decompress);
#endif
#if defined(HALITE_ENABLE_BROTLI)
        push_codec_table(L, "brotli", &brotli_compress, &brotli_decompress);
#endif
    }
} // namespace halite
