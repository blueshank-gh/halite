#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
    #define _POSIX_C_SOURCE 200809L
#endif

#include "halite_pipe.hpp"

#include "halite_file.hpp"
#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <cerrno>
    #include <fcntl.h>
    #include <poll.h>
    #include <pthread.h>
    #include <signal.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <time.h>
    #include <unistd.h>
#endif

namespace halite
{
    namespace
    {
        using Error = file_detail::Error;
        using PushFn = std::function<int(lua_State*)>;

        constexpr long long k_max_read_bytes = 64LL * 1024 * 1024;
        constexpr long long k_max_timeout_ms = 604800000LL;
        constexpr const char* k_stream_metatable = "halite.pipe.stream";

        enum class PipeMode
        {
            read,
            write,
            readwrite
        };

        struct PipeControl
        {
            const std::atomic<bool>* cancelled = nullptr;
            bool has_deadline = false;
            std::chrono::steady_clock::time_point deadline{};
        };

        bool control_cancelled(const PipeControl& control)
        {
            return control.cancelled != nullptr && control.cancelled->load(std::memory_order_acquire);
        }

        bool control_expired(const PipeControl& control)
        {
            return control.has_deadline && std::chrono::steady_clock::now() >= control.deadline;
        }

        PipeControl make_control(long long timeout_ms, const std::atomic<bool>* cancelled)
        {
            PipeControl control;
            control.cancelled = cancelled;
            if (timeout_ms > 0)
            {
                control.has_deadline = true;
                control.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            }
            return control;
        }

        struct PipeStreamState
        {
            std::atomic<bool> closed{ false };
            std::atomic<int> active_ops{ 0 };
            std::atomic<bool> handle_closed{ false };
            bool can_read = false;
            bool can_write = false;
            std::mutex read_mutex;
            std::mutex write_mutex;
#if defined(_WIN32)
            HANDLE handle = INVALID_HANDLE_VALUE;
#else
            int fd = -1;
#endif

            ~PipeStreamState()
            {
                close_handle();
            }

            bool begin_operation(std::string& code, std::string& message)
            {
                if (closed.load(std::memory_order_acquire))
                {
                    code = "closed";
                    message = "stream is closed";
                    return false;
                }
                active_ops.fetch_add(1, std::memory_order_acq_rel);
                if (closed.load(std::memory_order_acquire))
                {
                    end_operation();
                    code = "closed";
                    message = "stream is closed";
                    return false;
                }
                return true;
            }

            void end_operation()
            {
                if (active_ops.fetch_sub(1, std::memory_order_acq_rel) == 1 && closed.load(std::memory_order_acquire))
                {
                    close_handle();
                }
            }

            bool close()
            {
                const bool was_open = !closed.exchange(true, std::memory_order_acq_rel);
                if (was_open && active_ops.load(std::memory_order_acquire) == 0)
                {
                    close_handle();
                }
                return was_open;
            }

            void close_handle()
            {
                if (handle_closed.exchange(true, std::memory_order_acq_rel))
                {
                    return;
                }
#if defined(_WIN32)
                if (handle != INVALID_HANDLE_VALUE && handle != nullptr)
                {
                    CloseHandle(handle);
                    handle = INVALID_HANDLE_VALUE;
                }
#else
                if (fd >= 0)
                {
                    ::close(fd);
                    fd = -1;
                }
#endif
            }
        };

        struct PipeStreamBox
        {
            std::shared_ptr<PipeStreamState> state;
        };

        struct StreamResult
        {
            std::shared_ptr<PipeStreamState> stream;
        };

        int pipe_fail(lua_State* L, const std::string& code, const std::string&)
        {
            lua_pushnil(L);
            lua_pushlstring(L, code.data(), code.size());
            return 2;
        }

        int pipe_fail_error(lua_State* L, const Error& error)
        {
            lua_pushnil(L);
            push_error_table(L, error.code.c_str(), error.message, "pipe");
            return 2;
        }

        int release_pipe_fail(lua_State* L, OpOptions& options, const std::string& message)
        {
            release_op_options(L, options);
            return pipe_fail(L, "invalid_argument", message);
        }

        int release_pipe_fail_code(lua_State* L, OpOptions& options, const std::string& code)
        {
            release_op_options(L, options);
            return pipe_fail(L, code, code);
        }

        int release_pipe_fail_sync(lua_State* L, OpOptions& options, const Error& error)
        {
            release_op_options(L, options);
            if (error.code == "invalid_argument" || error.code == "closed" || error.code == "queue_full")
            {
                return pipe_fail(L, error.code, error.message);
            }
            return pipe_fail_error(L, error);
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

        bool read_path_arg(lua_State* L, int index, std::string& out)
        {
            return get_string_arg(L, index, out) && !out.empty();
        }

        void pipe_stream_destroy(PipeStreamBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<PipeStreamState> state = std::move(box->state);
            box->~PipeStreamBox();
            if (state)
            {
                state->close();
            }
        }

        int pipe_stream_gc(lua_State* L)
        {
            pipe_stream_destroy(static_cast<PipeStreamBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void pipe_stream_luau_dtor(lua_State*, void* memory)
        {
            pipe_stream_destroy(static_cast<PipeStreamBox*>(memory));
        }

        std::shared_ptr<PipeStreamState> check_stream(lua_State* L, int index)
        {
            PipeStreamBox* box = static_cast<PipeStreamBox*>(luaL_checkudata(L, index, k_stream_metatable));
            return box != nullptr ? box->state : nullptr;
        }

        void push_stream(lua_State* L, const std::shared_ptr<PipeStreamState>& state)
        {
            void* memory = lua_util::new_userdata_box<PipeStreamBox>(L, &pipe_stream_luau_dtor);
            new (memory) PipeStreamBox{ state };
            luaL_getmetatable(L, k_stream_metatable);
            lua_setmetatable(L, -2);
        }

        PushFn make_stream_push(const std::shared_ptr<StreamResult>& result)
        {
            return [result](lua_State* L) -> int {
                push_stream(L, result->stream);
                return 1;
            };
        }

        PushFn make_bool_push(const std::shared_ptr<bool>& value)
        {
            return [value](lua_State* L) -> int {
                lua_pushboolean(L, *value ? 1 : 0);
                return 1;
            };
        }

        PushFn make_string_push(const std::shared_ptr<std::string>& value)
        {
            return [value](lua_State* L) -> int {
                lua_util::push_string(L, *value);
                return 1;
            };
        }

        PushFn make_count_push(const std::shared_ptr<std::uint64_t>& value)
        {
            return [value](lua_State* L) -> int {
                lua_util::push_lua_unsigned(L, *value);
                return 1;
            };
        }

        int start_pipe_async(lua_State* L, OpOptions& options, Runtime::Job job, PushFn push)
        {
            std::shared_ptr<OperationState> state = make_operation(L, "pipe", options, std::move(push));
            if (!state)
            {
                return pipe_fail(L, "no runtime", "no runtime");
            }
            std::string code;
            std::string message;
            if (!start_operation(L, state, std::move(job), code, message))
            {
                return pipe_fail(L, code, message);
            }
            push_operation(L, state);
            return 1;
        }

        bool parse_mode(lua_State* L, int index, PipeMode& mode, std::string& message)
        {
            std::string value;
            bool present = false;
            if (!lua_util::option_string(L, index, "mode", value, present, message))
            {
                return false;
            }
            if (!present)
            {
                message = "mode is required";
                return false;
            }
            if (value == "read")
            {
                mode = PipeMode::read;
                return true;
            }
            if (value == "write")
            {
                mode = PipeMode::write;
                return true;
            }
            if (value == "readwrite")
            {
                mode = PipeMode::readwrite;
                return true;
            }
            message = "mode must be 'read', 'write', or 'readwrite'";
            return false;
        }

#if defined(_WIN32)
        struct WinHandle
        {
            HANDLE value = INVALID_HANDLE_VALUE;

            WinHandle() = default;

            explicit WinHandle(HANDLE handle)
                : value(handle)
            {
            }

            ~WinHandle()
            {
                reset();
            }

            WinHandle(const WinHandle&) = delete;
            WinHandle& operator=(const WinHandle&) = delete;

            void reset(HANDLE handle = INVALID_HANDLE_VALUE)
            {
                if (value != INVALID_HANDLE_VALUE && value != nullptr)
                {
                    CloseHandle(value);
                }
                value = handle;
            }

            HANDLE release()
            {
                const HANDLE result = value;
                value = INVALID_HANDLE_VALUE;
                return result;
            }
        };

        std::string win32_message(DWORD value, const std::string& fallback)
        {
            if (value == 0)
            {
                return fallback;
            }
            std::error_code ec(static_cast<int>(value), std::system_category());
            std::string message = ec.message();
            if (message.empty())
            {
                message = fallback;
            }
            return message;
        }

        Error win32_pipe_error(DWORD value, const std::string& fallback, const char* override_code = nullptr)
        {
            const std::string message = win32_message(value, fallback);
            if (override_code != nullptr)
            {
                return Error{ override_code, message };
            }
            std::string code = "io_error";
            switch (value)
            {
                case ERROR_FILE_NOT_FOUND:
                case ERROR_PATH_NOT_FOUND:
                    code = "not_found";
                    break;
                case ERROR_ACCESS_DENIED:
                    code = "permission_denied";
                    break;
                case ERROR_PIPE_BUSY:
                    code = "busy";
                    break;
                case ERROR_BROKEN_PIPE:
                case ERROR_NO_DATA:
                case ERROR_PIPE_NOT_CONNECTED:
                    code = "broken_pipe";
                    break;
                case ERROR_INVALID_NAME:
                case ERROR_INVALID_PARAMETER:
                    code = "invalid_argument";
                    break;
                case ERROR_SEM_TIMEOUT:
                case ERROR_TIMEOUT:
                    code = "timeout";
                    break;
                case ERROR_NOT_ENOUGH_MEMORY:
                case ERROR_OUTOFMEMORY:
                    code = "out_of_memory";
                    break;
                case ERROR_DISK_FULL:
                case ERROR_HANDLE_DISK_FULL:
                    code = "no_space";
                    break;
                case ERROR_TOO_MANY_OPEN_FILES:
                    code = "too_many_open";
                    break;
                case ERROR_OPERATION_ABORTED:
                    code = "cancelled";
                    break;
                default:
                    break;
            }
            return Error{ code, message };
        }

        bool make_pipe_name(const std::string& utf8, std::wstring& out, Error& error)
        {
            error = {};
            std::filesystem::path path;
            if (!file_detail::utf8_to_path(utf8, path, error))
            {
                return false;
            }
            const std::wstring raw = path.native();
            if (raw.empty())
            {
                error = Error{ "invalid_argument", "path must be a non-empty string" };
                return false;
            }
            const std::wstring prefix = L"\\\\.\\pipe\\";
            std::wstring name;
            if (raw.rfind(prefix, 0) == 0)
            {
                name = raw.substr(prefix.size());
                out = raw;
            }
            else
            {
                if (raw.find(L'/') != std::wstring::npos || raw.find(L'\\') != std::wstring::npos)
                {
                    error = Error{ "invalid_argument", "named pipe path must be a bare name or start with \\\\.\\pipe\\" };
                    return false;
                }
                name = raw;
                out = prefix + raw;
            }
            if (name.empty() || name.size() > 240 || out.size() > 256 || name.find(L'\\') != std::wstring::npos
                || name.find(L'/') != std::wstring::npos)
            {
                error = Error{ "invalid_argument", "invalid named pipe name" };
                return false;
            }
            return true;
        }

        std::wstring unique_pair_name()
        {
            static std::atomic<std::uint64_t> counter{ 0 };
            const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
            const std::uint64_t value = counter.fetch_add(1, std::memory_order_relaxed);
            std::wstring name = L"\\\\.\\pipe\\halite-pair-";
            name += std::to_wstring(GetCurrentProcessId());
            name += L"-";
            name += std::to_wstring(static_cast<unsigned long long>(ticks));
            name += L"-";
            name += std::to_wstring(static_cast<unsigned long long>(value));
            return name;
        }

        enum class OverlapOutcome
        {
            completed,
            closed,
            cancelled,
            timeout,
            failed
        };

        struct OverlapResult
        {
            OverlapOutcome outcome = OverlapOutcome::failed;
            DWORD bytes = 0;
            DWORD error = 0;
        };

        void cancel_overlapped(HANDLE handle, OVERLAPPED& overlapped)
        {
            CancelIoEx(handle, &overlapped);
            DWORD bytes = 0;
            GetOverlappedResult(handle, &overlapped, &bytes, TRUE);
        }

        OverlapResult wait_overlapped(
            HANDLE handle, OVERLAPPED& overlapped, HANDLE event, const PipeControl& control, const std::atomic<bool>* closed)
        {
            for (;;)
            {
                if (closed != nullptr && closed->load(std::memory_order_acquire))
                {
                    cancel_overlapped(handle, overlapped);
                    return OverlapResult{ OverlapOutcome::closed, 0, ERROR_OPERATION_ABORTED };
                }
                if (control_cancelled(control))
                {
                    cancel_overlapped(handle, overlapped);
                    return OverlapResult{ OverlapOutcome::cancelled, 0, ERROR_OPERATION_ABORTED };
                }
                if (control_expired(control))
                {
                    cancel_overlapped(handle, overlapped);
                    return OverlapResult{ OverlapOutcome::timeout, 0, ERROR_TIMEOUT };
                }
                const DWORD wait = WaitForSingleObject(event, 20);
                if (wait == WAIT_OBJECT_0)
                {
                    DWORD bytes = 0;
                    if (!GetOverlappedResult(handle, &overlapped, &bytes, FALSE))
                    {
                        return OverlapResult{ OverlapOutcome::failed, 0, GetLastError() };
                    }
                    return OverlapResult{ OverlapOutcome::completed, bytes, 0 };
                }
                if (wait != WAIT_TIMEOUT)
                {
                    const DWORD wait_error = GetLastError();
                    return OverlapResult{ OverlapOutcome::failed, 0, wait_error != 0 ? wait_error : ERROR_GEN_FAILURE };
                }
            }
        }

        bool is_read_eof_error(DWORD error)
        {
            return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF || error == ERROR_NO_DATA;
        }

        Error connect_named_pipe(HANDLE handle, const PipeControl& control)
        {
            WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (event.value == nullptr || event.value == INVALID_HANDLE_VALUE)
            {
                return win32_pipe_error(GetLastError(), "could not create pipe event");
            }
            OVERLAPPED overlapped{};
            overlapped.hEvent = event.value;
            const BOOL ok = ConnectNamedPipe(handle, &overlapped);
            const DWORD error = ok ? 0 : GetLastError();
            if (ok || error == ERROR_PIPE_CONNECTED)
            {
                return {};
            }
            if (error != ERROR_IO_PENDING)
            {
                return win32_pipe_error(error, "could not connect named pipe");
            }
            const OverlapResult result = wait_overlapped(handle, overlapped, event.value, control, nullptr);
            if (result.outcome == OverlapOutcome::closed)
            {
                return Error{ "closed", "pipe was closed" };
            }
            if (result.outcome == OverlapOutcome::cancelled)
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            if (result.outcome == OverlapOutcome::timeout)
            {
                return Error{ "timeout", "pipe peer wait timed out" };
            }
            if (result.outcome == OverlapOutcome::completed || result.error == ERROR_PIPE_CONNECTED)
            {
                return {};
            }
            return win32_pipe_error(result.error, "could not connect named pipe");
        }

        Error create_named_pipe_handle(const std::wstring& name, PipeMode mode, HANDLE& out)
        {
            out = INVALID_HANDLE_VALUE;
            DWORD open_mode = FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
            if (mode == PipeMode::read)
            {
                open_mode |= PIPE_ACCESS_INBOUND;
            }
            else if (mode == PipeMode::write)
            {
                open_mode |= PIPE_ACCESS_OUTBOUND;
            }
            else
            {
                open_mode |= PIPE_ACCESS_DUPLEX;
            }
            HANDLE handle = CreateNamedPipeW(name.c_str(), open_mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const DWORD error = GetLastError();
                if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY)
                {
                    return win32_pipe_error(error, "named pipe already exists", "already_exists");
                }
                return win32_pipe_error(error, "could not create named pipe");
            }
            out = handle;
            return {};
        }

        Error open_named_pipe_handle(const std::wstring& name, PipeMode mode, HANDLE& out)
        {
            out = INVALID_HANDLE_VALUE;
            DWORD access = 0;
            if (mode != PipeMode::write)
            {
                access |= GENERIC_READ;
            }
            if (mode != PipeMode::read)
            {
                access |= GENERIC_WRITE;
            }
            HANDLE handle = CreateFileW(name.c_str(), access, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const DWORD error = GetLastError();
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                {
                    return Error{ "not_found", "named pipe does not exist" };
                }
                if (error == ERROR_PIPE_BUSY)
                {
                    return Error{ "busy", "named pipe is busy" };
                }
                if (error == ERROR_ACCESS_DENIED)
                {
                    return Error{ "permission_denied", "named pipe access denied" };
                }
                return win32_pipe_error(error, "could not open named pipe");
            }
            out = handle;
            return {};
        }

        Error pipe_pair_impl(std::shared_ptr<PipeStreamState>& reader, std::shared_ptr<PipeStreamState>& writer)
        {
            reader.reset();
            writer.reset();
            const std::wstring name = unique_pair_name();
            WinHandle server(CreateNamedPipeW(
                name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr));
            if (server.value == INVALID_HANDLE_VALUE || server.value == nullptr)
            {
                return win32_pipe_error(GetLastError(), "could not create pipe pair");
            }
            WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (event.value == nullptr || event.value == INVALID_HANDLE_VALUE)
            {
                return win32_pipe_error(GetLastError(), "could not create pipe event");
            }
            OVERLAPPED overlapped{};
            overlapped.hEvent = event.value;
            const BOOL connect_ok = ConnectNamedPipe(server.value, &overlapped);
            const DWORD connect_error = connect_ok ? 0 : GetLastError();
            if (!connect_ok && connect_error != ERROR_IO_PENDING && connect_error != ERROR_PIPE_CONNECTED)
            {
                return win32_pipe_error(connect_error, "could not connect pipe pair");
            }
            WinHandle client(CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
            if (client.value == INVALID_HANDLE_VALUE || client.value == nullptr)
            {
                const DWORD error = GetLastError();
                if (!connect_ok && connect_error == ERROR_IO_PENDING)
                {
                    cancel_overlapped(server.value, overlapped);
                }
                return win32_pipe_error(error, "could not connect pipe pair");
            }
            if (!connect_ok && connect_error == ERROR_IO_PENDING)
            {
                const DWORD wait = WaitForSingleObject(event.value, INFINITE);
                if (wait != WAIT_OBJECT_0)
                {
                    const DWORD wait_error = GetLastError();
                    cancel_overlapped(server.value, overlapped);
                    return win32_pipe_error(wait_error != 0 ? wait_error : ERROR_GEN_FAILURE, "could not connect pipe pair");
                }
                DWORD bytes = 0;
                if (!GetOverlappedResult(server.value, &overlapped, &bytes, FALSE))
                {
                    const DWORD error = GetLastError();
                    if (error != ERROR_PIPE_CONNECTED)
                    {
                        return win32_pipe_error(error, "could not connect pipe pair");
                    }
                }
            }
            auto read_state = std::make_shared<PipeStreamState>();
            read_state->handle = server.release();
            read_state->can_read = true;
            read_state->can_write = false;
            auto write_state = std::make_shared<PipeStreamState>();
            write_state->handle = client.release();
            write_state->can_read = false;
            write_state->can_write = true;
            reader = std::move(read_state);
            writer = std::move(write_state);
            return {};
        }

        Error pipe_read_impl(PipeStreamState& stream, std::size_t max_bytes, const PipeControl& control, std::string& out)
        {
            out.clear();
            if (!stream.can_read)
            {
                return Error{ "invalid_argument", "stream is not readable" };
            }
            std::string code;
            std::string message;
            if (!stream.begin_operation(code, message))
            {
                return Error{ code, message };
            }

            struct OperationGuard
            {
                PipeStreamState& state;

                ~OperationGuard()
                {
                    state.end_operation();
                }
            } guard{ stream };

            std::lock_guard<std::mutex> lock(stream.read_mutex);
            if (stream.closed.load(std::memory_order_acquire))
            {
                return Error{ "closed", "stream is closed" };
            }
            if (control_cancelled(control))
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            if (control_expired(control))
            {
                return Error{ "timeout", "read timed out" };
            }
            WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (event.value == nullptr || event.value == INVALID_HANDLE_VALUE)
            {
                return win32_pipe_error(GetLastError(), "could not create pipe event");
            }
            std::string buffer(max_bytes, '\0');
            OVERLAPPED overlapped{};
            overlapped.hEvent = event.value;
            DWORD bytes = 0;
            const BOOL ok = ReadFile(stream.handle, buffer.data(), static_cast<DWORD>(max_bytes), &bytes, &overlapped);
            const DWORD error = ok ? 0 : GetLastError();
            if (!ok && error != ERROR_IO_PENDING)
            {
                if (is_read_eof_error(error))
                {
                    return {};
                }
                return win32_pipe_error(error, "read failed");
            }
            if (!ok)
            {
                const OverlapResult result = wait_overlapped(stream.handle, overlapped, event.value, control, &stream.closed);
                if (result.outcome == OverlapOutcome::closed)
                {
                    return Error{ "closed", "stream is closed" };
                }
                if (result.outcome == OverlapOutcome::cancelled)
                {
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (result.outcome == OverlapOutcome::timeout)
                {
                    return Error{ "timeout", "read timed out" };
                }
                if (result.outcome == OverlapOutcome::failed)
                {
                    if (is_read_eof_error(result.error))
                    {
                        return {};
                    }
                    return win32_pipe_error(result.error, "read failed");
                }
                bytes = result.bytes;
            }
            if (bytes > max_bytes)
            {
                bytes = static_cast<DWORD>(max_bytes);
            }
            out.assign(buffer.data(), bytes);
            return {};
        }

        Error pipe_write_impl(PipeStreamState& stream, const std::string& data, const PipeControl& control, std::uint64_t& written)
        {
            written = 0;
            if (!stream.can_write)
            {
                return Error{ "invalid_argument", "stream is not writable" };
            }
            std::string code;
            std::string message;
            if (!stream.begin_operation(code, message))
            {
                return Error{ code, message };
            }

            struct OperationGuard
            {
                PipeStreamState& state;

                ~OperationGuard()
                {
                    state.end_operation();
                }
            } guard{ stream };

            std::lock_guard<std::mutex> lock(stream.write_mutex);
            if (stream.closed.load(std::memory_order_acquire))
            {
                return Error{ "closed", "stream is closed" };
            }
            if (control_cancelled(control))
            {
                return Error{ "cancelled", "operation was cancelled" };
            }
            if (control_expired(control))
            {
                return Error{ "timeout", "write timed out" };
            }
            if (data.empty())
            {
                return {};
            }
            WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (event.value == nullptr || event.value == INVALID_HANDLE_VALUE)
            {
                return win32_pipe_error(GetLastError(), "could not create pipe event");
            }
            std::size_t offset = 0;
            while (offset < data.size())
            {
                if (stream.closed.load(std::memory_order_acquire))
                {
                    return Error{ "closed", "stream is closed" };
                }
                if (control_cancelled(control))
                {
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (control_expired(control))
                {
                    return Error{ "timeout", "write timed out" };
                }
                const std::size_t chunk = std::min<std::size_t>(data.size() - offset, 65536);
                ResetEvent(event.value);
                OVERLAPPED overlapped{};
                overlapped.hEvent = event.value;
                DWORD bytes = 0;
                const BOOL ok = WriteFile(stream.handle, data.data() + offset, static_cast<DWORD>(chunk), &bytes, &overlapped);
                const DWORD error = ok ? 0 : GetLastError();
                if (!ok && error != ERROR_IO_PENDING)
                {
                    return win32_pipe_error(error, "write failed");
                }
                if (!ok)
                {
                    const OverlapResult result = wait_overlapped(stream.handle, overlapped, event.value, control, &stream.closed);
                    if (result.outcome == OverlapOutcome::closed)
                    {
                        return Error{ "closed", "stream is closed" };
                    }
                    if (result.outcome == OverlapOutcome::cancelled)
                    {
                        return Error{ "cancelled", "operation was cancelled" };
                    }
                    if (result.outcome == OverlapOutcome::timeout)
                    {
                        return Error{ "timeout", "write timed out" };
                    }
                    if (result.outcome == OverlapOutcome::failed)
                    {
                        return win32_pipe_error(result.error, "write failed");
                    }
                    bytes = result.bytes;
                }
                if (bytes == 0)
                {
                    return Error{ "io_error", "write completed without progress" };
                }
                offset += bytes;
                written = offset;
            }
            return {};
        }
#else
        Error pipe_posix_error(int value, const std::string& fallback)
        {
            if (value == EPIPE)
            {
                return Error{ "broken_pipe", "peer closed the pipe" };
            }
            if (value == ETIMEDOUT)
            {
                return Error{ "timeout", "operation timed out" };
            }
            return file_detail::error_from_errno(value, fallback);
        }

        bool set_fd_flags(int fd, Error& error)
        {
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags < 0)
            {
                error = pipe_posix_error(errno, "could not read descriptor flags");
                return false;
            }
            if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            {
                error = pipe_posix_error(errno, "could not set nonblocking mode");
                return false;
            }
    #ifdef FD_CLOEXEC
            const int fd_flags = ::fcntl(fd, F_GETFD, 0);
            if (fd_flags >= 0 && ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0)
            {
                error = pipe_posix_error(errno, "could not set close-on-exec");
                return false;
            }
    #endif
            return true;
        }

        Error pipe_pair_impl(std::shared_ptr<PipeStreamState>& reader, std::shared_ptr<PipeStreamState>& writer)
        {
            reader.reset();
            writer.reset();
            int fds[2] = { -1, -1 };
            if (::pipe(fds) != 0)
            {
                return pipe_posix_error(errno, "could not create pipe");
            }
            Error error;
            if (!set_fd_flags(fds[0], error) || !set_fd_flags(fds[1], error))
            {
                ::close(fds[0]);
                ::close(fds[1]);
                return error;
            }
            auto read_state = std::make_shared<PipeStreamState>();
            read_state->fd = fds[0];
            read_state->can_read = true;
            read_state->can_write = false;
            auto write_state = std::make_shared<PipeStreamState>();
            write_state->fd = fds[1];
            write_state->can_read = false;
            write_state->can_write = true;
            reader = std::move(read_state);
            writer = std::move(write_state);
            return {};
        }

        Error validate_fifo_path(const std::string& utf8, std::filesystem::path& path)
        {
            Error error;
            if (!file_detail::utf8_to_path(utf8, path, error))
            {
                return error;
            }
            struct stat info{};
            if (::stat(path.c_str(), &info) != 0)
            {
                return pipe_posix_error(errno, "could not inspect FIFO path");
            }
            if (S_ISDIR(info.st_mode))
            {
                return Error{ "is_directory", "path is a directory" };
            }
            if (!S_ISFIFO(info.st_mode))
            {
                return Error{ "not_fifo", "path is not a FIFO" };
            }
            return {};
        }

        Error create_fifo_path(const std::string& utf8, bool replace, std::filesystem::path& native_path, bool& created)
        {
            created = false;
            Error error;
            if (!file_detail::utf8_to_path(utf8, native_path, error))
            {
                return error;
            }
            struct stat info{};
            if (::lstat(native_path.c_str(), &info) == 0)
            {
                if (!replace)
                {
                    return Error{ "already_exists", "FIFO path already exists" };
                }
                if (!S_ISFIFO(info.st_mode))
                {
                    return Error{ "already_exists", "path exists and is not a FIFO" };
                }
                if (::unlink(native_path.c_str()) != 0)
                {
                    return pipe_posix_error(errno, "could not replace FIFO");
                }
            }
            else if (errno != ENOENT)
            {
                return pipe_posix_error(errno, "could not inspect FIFO path");
            }
            if (::mkfifo(native_path.c_str(), 0666) != 0)
            {
                const int failure = errno;
                if (failure == EEXIST)
                {
                    return Error{ "already_exists", "FIFO path already exists" };
                }
                return pipe_posix_error(failure, "could not create FIFO");
            }
            created = true;
            return {};
        }

        Error remove_fifo_path(const std::string& utf8, bool missing_ok)
        {
            Error error;
            std::filesystem::path path;
            if (!file_detail::utf8_to_path(utf8, path, error))
            {
                return error;
            }
            struct stat info{};
            if (::lstat(path.c_str(), &info) != 0)
            {
                const int failure = errno;
                if (failure == ENOENT)
                {
                    if (missing_ok)
                    {
                        return {};
                    }
                    return Error{ "not_found", "FIFO does not exist" };
                }
                return pipe_posix_error(failure, "could not inspect FIFO path");
            }
            if (S_ISDIR(info.st_mode))
            {
                return Error{ "is_directory", "path is a directory" };
            }
            if (!S_ISFIFO(info.st_mode))
            {
                return Error{ "not_fifo", "path is not a FIFO" };
            }
            if (::unlink(path.c_str()) != 0)
            {
                const int failure = errno;
                if (failure == ENOENT && missing_ok)
                {
                    return {};
                }
                return pipe_posix_error(failure, "could not remove FIFO");
            }
            return {};
        }

        Error open_posix_endpoint(const std::string& utf8, PipeMode mode, const PipeControl& control, std::shared_ptr<PipeStreamState>& out)
        {
            out.reset();
            Error error;
            std::filesystem::path path;
            if (!file_detail::utf8_to_path(utf8, path, error))
            {
                return error;
            }
            int flags = O_NONBLOCK;
    #ifdef O_CLOEXEC
            flags |= O_CLOEXEC;
    #endif
            if (mode == PipeMode::read)
            {
                flags |= O_RDONLY;
            }
            else if (mode == PipeMode::write)
            {
                flags |= O_WRONLY;
            }
            else
            {
                flags |= O_RDWR;
            }
            int fd = -1;
            if (mode == PipeMode::write)
            {
                for (;;)
                {
                    if (control_cancelled(control))
                    {
                        return Error{ "cancelled", "operation was cancelled" };
                    }
                    if (control_expired(control))
                    {
                        return Error{ "timeout", "FIFO peer wait timed out" };
                    }
                    fd = ::open(path.c_str(), flags);
                    if (fd >= 0)
                    {
                        break;
                    }
                    const int failure = errno;
                    if (failure == EINTR)
                    {
                        continue;
                    }
                    if (failure == ENXIO)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        continue;
                    }
                    return pipe_posix_error(failure, "could not open FIFO");
                }
            }
            else
            {
                for (;;)
                {
                    if (control_cancelled(control))
                    {
                        return Error{ "cancelled", "operation was cancelled" };
                    }
                    if (control_expired(control))
                    {
                        return Error{ "timeout", "FIFO open timed out" };
                    }
                    fd = ::open(path.c_str(), flags);
                    if (fd >= 0)
                    {
                        break;
                    }
                    const int failure = errno;
                    if (failure == EINTR)
                    {
                        continue;
                    }
                    return pipe_posix_error(failure, "could not open FIFO");
                }
            }
            auto state = std::make_shared<PipeStreamState>();
            state->fd = fd;
            state->can_read = mode != PipeMode::write;
            state->can_write = mode != PipeMode::read;
            out = std::move(state);
            return {};
        }

        ssize_t write_no_sigpipe(int fd, const void* data, std::size_t size, int& out_error)
        {
            out_error = 0;
            sigset_t block_set;
            sigset_t old_set;
            sigemptyset(&block_set);
            sigaddset(&block_set, SIGPIPE);
            const bool masked = pthread_sigmask(SIG_BLOCK, &block_set, &old_set) == 0;
            const ssize_t result = ::write(fd, data, size);
            const int failure = result < 0 ? errno : 0;
            if (masked && result < 0 && failure == EPIPE)
            {
                struct timespec timeout{ 0, 0 };
                sigtimedwait(&block_set, nullptr, &timeout);
            }
            if (masked)
            {
                pthread_sigmask(SIG_SETMASK, &old_set, nullptr);
            }
            out_error = failure;
            return result;
        }

        Error pipe_read_impl(PipeStreamState& stream, std::size_t max_bytes, const PipeControl& control, std::string& out)
        {
            out.clear();
            if (!stream.can_read)
            {
                return Error{ "invalid_argument", "stream is not readable" };
            }
            std::string code;
            std::string message;
            if (!stream.begin_operation(code, message))
            {
                return Error{ code, message };
            }

            struct OperationGuard
            {
                PipeStreamState& state;

                ~OperationGuard()
                {
                    state.end_operation();
                }
            } guard{ stream };

            std::lock_guard<std::mutex> lock(stream.read_mutex);
            if (stream.closed.load(std::memory_order_acquire))
            {
                return Error{ "closed", "stream is closed" };
            }
            std::string buffer(max_bytes, '\0');
            for (;;)
            {
                if (stream.closed.load(std::memory_order_acquire))
                {
                    return Error{ "closed", "stream is closed" };
                }
                if (control_cancelled(control))
                {
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (control_expired(control))
                {
                    return Error{ "timeout", "read timed out" };
                }
                struct pollfd descriptor{};
                descriptor.fd = stream.fd;
                descriptor.events = POLLIN;
                const int ready = ::poll(&descriptor, 1, 20);
                if (ready < 0)
                {
                    const int failure = errno;
                    if (failure == EINTR)
                    {
                        continue;
                    }
                    return pipe_posix_error(failure, "poll failed");
                }
                if (ready == 0)
                {
                    continue;
                }
                if ((descriptor.revents & POLLNVAL) != 0)
                {
                    return Error{ "closed", "stream is closed" };
                }
                if ((descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
                {
                    const ssize_t got = ::read(stream.fd, buffer.data(), max_bytes);
                    if (got > 0)
                    {
                        out.assign(buffer.data(), static_cast<std::size_t>(got));
                        return {};
                    }
                    if (got == 0)
                    {
                        return {};
                    }
                    const int failure = errno;
                    if (failure == EINTR || failure == EAGAIN || failure == EWOULDBLOCK)
                    {
                        continue;
                    }
                    if (failure == ECONNRESET)
                    {
                        return Error{ "broken_pipe", "peer closed the pipe" };
                    }
                    return pipe_posix_error(failure, "read failed");
                }
            }
        }

        Error pipe_write_impl(PipeStreamState& stream, const std::string& data, const PipeControl& control, std::uint64_t& written)
        {
            written = 0;
            if (!stream.can_write)
            {
                return Error{ "invalid_argument", "stream is not writable" };
            }
            std::string code;
            std::string message;
            if (!stream.begin_operation(code, message))
            {
                return Error{ code, message };
            }

            struct OperationGuard
            {
                PipeStreamState& state;

                ~OperationGuard()
                {
                    state.end_operation();
                }
            } guard{ stream };

            std::lock_guard<std::mutex> lock(stream.write_mutex);
            if (stream.closed.load(std::memory_order_acquire))
            {
                return Error{ "closed", "stream is closed" };
            }
            if (data.empty())
            {
                return {};
            }
            std::size_t offset = 0;
            while (offset < data.size())
            {
                if (stream.closed.load(std::memory_order_acquire))
                {
                    return Error{ "closed", "stream is closed" };
                }
                if (control_cancelled(control))
                {
                    return Error{ "cancelled", "operation was cancelled" };
                }
                if (control_expired(control))
                {
                    return Error{ "timeout", "write timed out" };
                }
                struct pollfd descriptor{};
                descriptor.fd = stream.fd;
                descriptor.events = POLLOUT;
                const int ready = ::poll(&descriptor, 1, 20);
                if (ready < 0)
                {
                    const int failure = errno;
                    if (failure == EINTR)
                    {
                        continue;
                    }
                    return pipe_posix_error(failure, "poll failed");
                }
                if (ready == 0)
                {
                    continue;
                }
                if ((descriptor.revents & POLLNVAL) != 0)
                {
                    return Error{ "closed", "stream is closed" };
                }
                if ((descriptor.revents & (POLLERR | POLLHUP)) != 0)
                {
                    return Error{ "broken_pipe", "peer closed the pipe" };
                }
                if ((descriptor.revents & POLLOUT) != 0)
                {
                    const std::size_t chunk = std::min<std::size_t>(data.size() - offset, 65536);
                    int failure = 0;
                    const ssize_t sent = write_no_sigpipe(stream.fd, data.data() + offset, chunk, failure);
                    if (sent > 0)
                    {
                        offset += static_cast<std::size_t>(sent);
                        written = offset;
                        continue;
                    }
                    if (sent == 0)
                    {
                        return Error{ "io_error", "write completed without progress" };
                    }
                    if (failure == EINTR || failure == EAGAIN || failure == EWOULDBLOCK)
                    {
                        continue;
                    }
                    if (failure == EPIPE)
                    {
                        return Error{ "broken_pipe", "peer closed the pipe" };
                    }
                    return pipe_posix_error(failure, "write failed");
                }
            }
            return {};
        }

        struct FifoCleanup
        {
            std::string path;
            std::atomic<bool> armed{ false };

            ~FifoCleanup()
            {
                if (armed.load(std::memory_order_acquire))
                {
                    ::unlink(path.c_str());
                }
            }

            void arm(const std::filesystem::path& native_path)
            {
                path = native_path.native();
                armed.store(true, std::memory_order_release);
            }

            void release()
            {
                armed.store(false, std::memory_order_release);
            }
        };
#endif

        Error pipe_remove_impl(const std::string& path, bool missing_ok)
        {
#if defined(_WIN32)
            (void)missing_ok;
            std::wstring name;
            Error error;
            if (!make_pipe_name(path, name, error))
            {
                return error;
            }
            return {};
#else
            return remove_fifo_path(path, missing_ok);
#endif
        }

        int pipe_pair(lua_State* L)
        {
            std::shared_ptr<PipeStreamState> reader;
            std::shared_ptr<PipeStreamState> writer;
            const Error error = pipe_pair_impl(reader, writer);
            if (!error.ok())
            {
                return pipe_fail_error(L, error);
            }
            push_stream(L, reader);
            push_stream(L, writer);
            return 2;
        }

        int pipe_create(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return pipe_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return pipe_fail(L, code, message);
            }
            PipeMode mode = PipeMode::read;
            if (!parse_mode(L, 2, mode, message))
            {
                return release_pipe_fail(L, options, message);
            }
            bool replace = false;
            if (!lua_util::option_bool(L, 2, "replace", false, replace, message))
            {
                return release_pipe_fail(L, options, message);
            }
            long long timeout_ms = 0;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "timeout_ms", 0, 0, k_max_timeout_ms, timeout_ms, present, message))
            {
                return release_pipe_fail(L, options, message);
            }
            auto result = std::make_shared<StreamResult>();
            PushFn push = make_stream_push(result);
#if defined(_WIN32)
            std::wstring name;
            Error error;
            if (!make_pipe_name(path, name, error))
            {
                return release_pipe_fail_sync(L, options, error);
            }
            HANDLE raw = INVALID_HANDLE_VALUE;
            error = create_named_pipe_handle(name, mode, raw);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            WinHandle holder(raw);
            if (options.async)
            {
                auto shared_handle = std::make_shared<WinHandle>();
                shared_handle->value = holder.release();
                Runtime::Job job = [shared_handle, mode, timeout_ms, result](OperationState& state) {
                    PipeControl control = make_control(timeout_ms, &state.cancelled);
                    const Error connect_error = connect_named_pipe(shared_handle->value, control);
                    if (!connect_error.ok())
                    {
                        if (!state.cancelled.load(std::memory_order_acquire))
                        {
                            operation_fail(state, connect_error.code, connect_error.message);
                        }
                        return;
                    }
                    if (state.cancelled.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    auto stream = std::make_shared<PipeStreamState>();
                    stream->handle = shared_handle->release();
                    stream->can_read = mode != PipeMode::write;
                    stream->can_write = mode != PipeMode::read;
                    result->stream = std::move(stream);
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            {
                PipeControl control = make_control(timeout_ms, nullptr);
                error = connect_named_pipe(holder.value, control);
                if (!error.ok())
                {
                    return release_pipe_fail_sync(L, options, error);
                }
                auto stream = std::make_shared<PipeStreamState>();
                stream->handle = holder.release();
                stream->can_read = mode != PipeMode::write;
                stream->can_write = mode != PipeMode::read;
                result->stream = std::move(stream);
                return push(L);
            }
#else
            std::filesystem::path native_path;
            bool created = false;
            Error error = create_fifo_path(path, replace, native_path, created);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            auto cleanup = std::make_shared<FifoCleanup>();
            if (created)
            {
                cleanup->arm(native_path);
            }
            if (options.async)
            {
                Runtime::Job job = [path, mode, timeout_ms, result, cleanup](OperationState& state) {
                    PipeControl control = make_control(timeout_ms, &state.cancelled);
                    const Error open_error = open_posix_endpoint(path, mode, control, result->stream);
                    if (!open_error.ok())
                    {
                        if (!state.cancelled.load(std::memory_order_acquire))
                        {
                            operation_fail(state, open_error.code, open_error.message);
                        }
                        return;
                    }
                    if (state.cancelled.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    cleanup->release();
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            {
                PipeControl control = make_control(timeout_ms, nullptr);
                error = open_posix_endpoint(path, mode, control, result->stream);
                if (!error.ok())
                {
                    return release_pipe_fail_sync(L, options, error);
                }
                cleanup->release();
                return push(L);
            }
#endif
        }

        int pipe_open(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return pipe_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return pipe_fail(L, code, message);
            }
            PipeMode mode = PipeMode::read;
            if (!parse_mode(L, 2, mode, message))
            {
                return release_pipe_fail(L, options, message);
            }
            long long timeout_ms = 0;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "timeout_ms", 0, 0, k_max_timeout_ms, timeout_ms, present, message))
            {
                return release_pipe_fail(L, options, message);
            }
            auto result = std::make_shared<StreamResult>();
            PushFn push = make_stream_push(result);
#if defined(_WIN32)
            std::wstring name;
            Error error;
            if (!make_pipe_name(path, name, error))
            {
                return release_pipe_fail_sync(L, options, error);
            }
            HANDLE raw = INVALID_HANDLE_VALUE;
            error = open_named_pipe_handle(name, mode, raw);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            auto stream = std::make_shared<PipeStreamState>();
            stream->handle = raw;
            stream->can_read = mode != PipeMode::write;
            stream->can_write = mode != PipeMode::read;
            result->stream = std::move(stream);
            if (options.async)
            {
                Runtime::Job job = [](OperationState& state) { operation_succeed(state); };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            return push(L);
#else
            std::filesystem::path native_path;
            Error error = validate_fifo_path(path, native_path);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            if (options.async)
            {
                Runtime::Job job = [path, mode, timeout_ms, result](OperationState& state) {
                    PipeControl control = make_control(timeout_ms, &state.cancelled);
                    const Error open_error = open_posix_endpoint(path, mode, control, result->stream);
                    if (!open_error.ok())
                    {
                        if (!state.cancelled.load(std::memory_order_acquire))
                        {
                            operation_fail(state, open_error.code, open_error.message);
                        }
                        return;
                    }
                    if (state.cancelled.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            {
                PipeControl control = make_control(timeout_ms, nullptr);
                error = open_posix_endpoint(path, mode, control, result->stream);
                if (!error.ok())
                {
                    return release_pipe_fail_sync(L, options, error);
                }
                return push(L);
            }
#endif
        }

        int pipe_remove(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return pipe_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return pipe_fail(L, code, message);
            }
            bool missing_ok = false;
            if (!lua_util::option_bool(L, 2, "missing_ok", false, missing_ok, message))
            {
                return release_pipe_fail(L, options, message);
            }
            auto result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, missing_ok, result](OperationState& state) {
                    const Error error = pipe_remove_impl(path, missing_ok);
                    if (!error.ok())
                    {
                        operation_fail(state, error.code, error.message);
                        return;
                    }
                    *result = true;
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            const Error error = pipe_remove_impl(path, missing_ok);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            *result = true;
            return push(L);
        }

        int pipe_stream_read(lua_State* L)
        {
            std::shared_ptr<PipeStreamState> stream = check_stream(L, 1);
            if (!stream)
            {
                return pipe_fail(L, "invalid_argument", "invalid pipe stream");
            }
            long long max_bytes = 0;
            if (!lua_util::lua_to_int64(L, 2, max_bytes) || max_bytes < 1 || max_bytes > k_max_read_bytes)
            {
                return pipe_fail(L, "invalid_argument", "max_bytes must be an integer between 1 and 67108864");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return pipe_fail(L, code, message);
            }
            if (!stream->can_read)
            {
                return release_pipe_fail(L, options, "stream is not readable");
            }
            if (stream->closed.load(std::memory_order_acquire))
            {
                return release_pipe_fail_code(L, options, "closed");
            }
            long long timeout_ms = 0;
            bool present = false;
            if (!lua_util::option_integer(L, 3, "timeout_ms", 0, 0, k_max_timeout_ms, timeout_ms, present, message))
            {
                return release_pipe_fail(L, options, message);
            }
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            if (options.async)
            {
                Runtime::Job job = [stream, max_bytes, timeout_ms, result](OperationState& state) {
                    PipeControl control = make_control(timeout_ms, &state.cancelled);
                    const Error error = pipe_read_impl(*stream, static_cast<std::size_t>(max_bytes), control, *result);
                    if (!error.ok())
                    {
                        if (state.cancelled.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        operation_fail(state, error.code, error.message);
                        return;
                    }
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            const PipeControl control = make_control(timeout_ms, nullptr);
            const Error error = pipe_read_impl(*stream, static_cast<std::size_t>(max_bytes), control, *result);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            return push(L);
        }

        int pipe_stream_write(lua_State* L)
        {
            std::shared_ptr<PipeStreamState> stream = check_stream(L, 1);
            if (!stream)
            {
                return pipe_fail(L, "invalid_argument", "invalid pipe stream");
            }
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                return pipe_fail(L, "invalid_argument", "data must be a string");
            }
            std::size_t length = 0;
            const char* data_text = lua_tolstring(L, 2, &length);
            auto data = std::make_shared<std::string>(data_text != nullptr ? data_text : "", length);
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return pipe_fail(L, code, message);
            }
            if (!stream->can_write)
            {
                return release_pipe_fail(L, options, "stream is not writable");
            }
            if (stream->closed.load(std::memory_order_acquire))
            {
                return release_pipe_fail_code(L, options, "closed");
            }
            long long timeout_ms = 0;
            bool present = false;
            if (!lua_util::option_integer(L, 3, "timeout_ms", 0, 0, k_max_timeout_ms, timeout_ms, present, message))
            {
                return release_pipe_fail(L, options, message);
            }
            auto result = std::make_shared<std::uint64_t>(0);
            PushFn push = make_count_push(result);
            if (options.async)
            {
                Runtime::Job job = [stream, data, timeout_ms, result](OperationState& state) {
                    PipeControl control = make_control(timeout_ms, &state.cancelled);
                    const Error error = pipe_write_impl(*stream, *data, control, *result);
                    if (!error.ok())
                    {
                        if (state.cancelled.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        operation_fail(state, error.code, error.message);
                        return;
                    }
                    operation_succeed(state);
                };
                return start_pipe_async(L, options, std::move(job), std::move(push));
            }
            const PipeControl control = make_control(timeout_ms, nullptr);
            const Error error = pipe_write_impl(*stream, *data, control, *result);
            if (!error.ok())
            {
                return release_pipe_fail_sync(L, options, error);
            }
            return push(L);
        }

        int pipe_stream_close(lua_State* L)
        {
            std::shared_ptr<PipeStreamState> stream = check_stream(L, 1);
            const bool closed = stream ? stream->close() : false;
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int pipe_stream_is_open(lua_State* L)
        {
            std::shared_ptr<PipeStreamState> stream = check_stream(L, 1);
            const bool open = stream && !stream->closed.load(std::memory_order_acquire);
            lua_pushboolean(L, open ? 1 : 0);
            return 1;
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }

        void ensure_pipe_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, k_stream_metatable) != 0)
            {
                lua_pushcclosure(L, &pipe_stream_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 4);
                set_function(L, "read", &pipe_stream_read);
                set_function(L, "write", &pipe_stream_write);
                set_function(L, "close", &pipe_stream_close);
                set_function(L, "is_open", &pipe_stream_is_open);
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
        }
    } // namespace

    void pipe_push_module(lua_State* L)
    {
        ensure_pipe_metatable(L);
        lua_createtable(L, 0, 4);
        set_function(L, "pair", &pipe_pair);
        set_function(L, "create", &pipe_create);
        set_function(L, "open", &pipe_open);
        set_function(L, "remove", &pipe_remove);
    }
} // namespace halite
