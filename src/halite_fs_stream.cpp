#include "halite_fs_extra.hpp"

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
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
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
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <unistd.h>
#endif

namespace halite
{
    namespace
    {
        namespace fs = std::filesystem;
        using Error = file_detail::Error;
        using PushFn = std::function<int(lua_State*)>;

        constexpr long long k_max_stream_read_bytes = 64LL * 1024 * 1024;
        constexpr const char* k_file_metatable = "halite.fs.file";
        constexpr const char* k_map_metatable = "halite.fs.map";

        int fs_fail(lua_State* L, const std::string& code, const std::string&)
        {
            lua_pushnil(L);
            lua_pushlstring(L, code.data(), code.size());
            return 2;
        }

        int fs_fail_error(lua_State* L, const Error& error)
        {
            lua_pushnil(L);
            push_error_table(L, error.code.c_str(), error.message, "fs");
            return 2;
        }

        int fs_fail_sync(lua_State* L, const Error& error)
        {
            if (error.code == "invalid_argument" || error.code == "closed" || error.code == "queue_full")
            {
                return fs_fail(L, error.code, error.message);
            }
            return fs_fail_error(L, error);
        }

        int fail_options(lua_State* L, OpOptions& options, const std::string& message)
        {
            release_op_options(L, options);
            return fs_fail(L, "invalid_argument", message);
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

        bool is_cancelled(const std::atomic<bool>* cancelled)
        {
            return cancelled != nullptr && cancelled->load(std::memory_order_acquire);
        }

        int start_async(lua_State* L, OpOptions& options, Runtime::Job job, PushFn push)
        {
            std::shared_ptr<OperationState> state = make_operation(L, "fs", options, std::move(push));
            if (!state)
            {
                return fs_fail(L, "no runtime", "no runtime");
            }
            std::string code;
            std::string message;
            if (!start_operation(L, state, std::move(job), code, message))
            {
                return fs_fail(L, code, message);
            }
            push_operation(L, state);
            return 1;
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

        struct FileStreamState
        {
            std::mutex mutex;
            bool closed = false;
            bool readable = false;
            bool writable = false;
            bool append = false;
            std::uint64_t position = 0;
            std::uint64_t size = 0;
#if defined(_WIN32)
            HANDLE handle = INVALID_HANDLE_VALUE;
#else
            int fd = -1;
#endif

            ~FileStreamState()
            {
                close_handle_locked();
            }

            void close_handle_locked()
            {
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
                closed = true;
            }

            bool is_open() const
            {
                return !closed;
            }

            bool close()
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (closed)
                {
                    return false;
                }
                close_handle_locked();
                return true;
            }
        };

        struct FileBox
        {
            std::shared_ptr<FileStreamState> state;
        };

        struct MapState
        {
            bool closed = false;
            bool writable = false;
            void* view = nullptr;
            std::size_t map_size = 0;
            std::size_t offset = 0;
            std::size_t length = 0;
#if defined(_WIN32)
            HANDLE mapping = nullptr;
#endif

            ~MapState()
            {
                close_impl();
            }

            void close_impl()
            {
                if (closed)
                {
                    return;
                }
                closed = true;
                if (view != nullptr)
                {
#if defined(_WIN32)
                    FlushViewOfFile(view, map_size);
                    UnmapViewOfFile(view);
#else
                    if (map_size > 0)
                    {
                        ::msync(view, map_size, MS_SYNC);
                    }
                    ::munmap(view, map_size);
#endif
                    view = nullptr;
                }
#if defined(_WIN32)
                if (mapping != nullptr)
                {
                    CloseHandle(mapping);
                    mapping = nullptr;
                }
#endif
            }
        };

        struct MapBox
        {
            std::shared_ptr<MapState> state;
        };

        struct StreamResult
        {
            std::shared_ptr<FileStreamState> state;
            Error error;
        };

        void file_box_destroy(FileBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<FileStreamState> state = std::move(box->state);
            box->~FileBox();
            if (state)
            {
                state->close();
            }
        }

        int file_box_gc(lua_State* L)
        {
            file_box_destroy(static_cast<FileBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void file_box_luau_dtor(lua_State*, void* memory)
        {
            file_box_destroy(static_cast<FileBox*>(memory));
        }

        void map_box_destroy(MapBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<MapState> state = std::move(box->state);
            box->~MapBox();
            if (state)
            {
                state->close_impl();
            }
        }

        int map_box_gc(lua_State* L)
        {
            map_box_destroy(static_cast<MapBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void map_box_luau_dtor(lua_State*, void* memory)
        {
            map_box_destroy(static_cast<MapBox*>(memory));
        }

        std::shared_ptr<FileStreamState> check_file(lua_State* L, int index)
        {
            FileBox* box = static_cast<FileBox*>(luaL_checkudata(L, index, k_file_metatable));
            return box != nullptr ? box->state : nullptr;
        }

        std::shared_ptr<MapState> check_map(lua_State* L, int index)
        {
            MapBox* box = static_cast<MapBox*>(luaL_checkudata(L, index, k_map_metatable));
            return box != nullptr ? box->state : nullptr;
        }

        void push_file(lua_State* L, const std::shared_ptr<FileStreamState>& state)
        {
            void* memory = lua_util::new_userdata_box<FileBox>(L, &file_box_luau_dtor);
            new (memory) FileBox{ state };
            luaL_getmetatable(L, k_file_metatable);
            lua_setmetatable(L, -2);
        }

        void push_map(lua_State* L, const std::shared_ptr<MapState>& state)
        {
            void* memory = lua_util::new_userdata_box<MapBox>(L, &map_box_luau_dtor);
            new (memory) MapBox{ state };
            luaL_getmetatable(L, k_map_metatable);
            lua_setmetatable(L, -2);
        }

        bool create_parent_directories(const fs::path& path, Error& error)
        {
            const fs::path parent = path.parent_path();
            if (parent.empty())
            {
                return true;
            }
            std::error_code ec;
            fs::create_directories(parent, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not create parent directory");
                return false;
            }
            return true;
        }

        bool query_size_locked(FileStreamState& state, std::uint64_t& size, Error& error)
        {
            error = {};
#if defined(_WIN32)
            LARGE_INTEGER value{};
            if (!GetFileSizeEx(state.handle, &value) || value.QuadPart < 0)
            {
                error = file_detail::error_from_win32(GetLastError(), "could not read file size");
                return false;
            }
            size = static_cast<std::uint64_t>(value.QuadPart);
#else
            struct stat info{};
            if (::fstat(state.fd, &info) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not read file size");
                return false;
            }
            size = info.st_size > 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
#endif
            state.size = size;
            return true;
        }

        bool read_locked(
            FileStreamState& state, std::uint64_t offset, std::size_t count, std::string& out, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            out.clear();
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            if (count == 0)
            {
                return true;
            }
            std::string buffer(count, '\0');
            std::size_t total = 0;
#if defined(_WIN32)
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(offset);
            if (!SetFilePointerEx(state.handle, position, nullptr, FILE_BEGIN))
            {
                error = file_detail::error_from_win32(GetLastError(), "could not seek file");
                return false;
            }
            while (total < count)
            {
                if (is_cancelled(cancelled))
                {
                    error = Error{ "cancelled", "operation cancelled" };
                    return false;
                }
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(count - total, 0x40000000u));
                DWORD got = 0;
                if (!ReadFile(state.handle, buffer.data() + total, chunk, &got, nullptr))
                {
                    error = file_detail::error_from_win32(GetLastError(), "could not read file");
                    return false;
                }
                if (got == 0)
                {
                    break;
                }
                total += got;
            }
#else
            std::uint64_t cursor = offset;
            while (total < count)
            {
                if (is_cancelled(cancelled))
                {
                    error = Error{ "cancelled", "operation cancelled" };
                    return false;
                }
                const ssize_t got = ::pread(state.fd, buffer.data() + total, count - total, static_cast<off_t>(cursor));
                if (got < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    error = file_detail::error_from_errno(errno, "could not read file");
                    return false;
                }
                if (got == 0)
                {
                    break;
                }
                total += static_cast<std::size_t>(got);
                cursor += static_cast<std::uint64_t>(got);
            }
#endif
            buffer.resize(total);
            out = std::move(buffer);
            return true;
        }

        bool write_locked(FileStreamState& state, std::uint64_t offset, const std::string& data, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            if (data.empty())
            {
                return true;
            }
            std::size_t total = 0;
#if defined(_WIN32)
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(offset);
            if (!SetFilePointerEx(state.handle, position, nullptr, FILE_BEGIN))
            {
                error = file_detail::error_from_win32(GetLastError(), "could not seek file");
                return false;
            }
            while (total < data.size())
            {
                if (is_cancelled(cancelled))
                {
                    error = Error{ "cancelled", "operation cancelled" };
                    return false;
                }
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - total, 0x40000000u));
                DWORD wrote = 0;
                if (!WriteFile(state.handle, data.data() + total, chunk, &wrote, nullptr))
                {
                    error = file_detail::error_from_win32(GetLastError(), "could not write file");
                    return false;
                }
                if (wrote == 0)
                {
                    error = Error{ "io_error", "could not write file" };
                    return false;
                }
                total += wrote;
            }
#else
            std::uint64_t cursor = offset;
            while (total < data.size())
            {
                if (is_cancelled(cancelled))
                {
                    error = Error{ "cancelled", "operation cancelled" };
                    return false;
                }
                const ssize_t wrote = ::pwrite(state.fd, data.data() + total, data.size() - total, static_cast<off_t>(cursor));
                if (wrote < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    error = file_detail::error_from_errno(errno, "could not write file");
                    return false;
                }
                if (wrote == 0)
                {
                    error = Error{ "io_error", "could not write file" };
                    return false;
                }
                total += static_cast<std::size_t>(wrote);
                cursor += static_cast<std::uint64_t>(wrote);
            }
#endif
            if (offset + total > state.size)
            {
                state.size = offset + total;
            }
            return true;
        }

        bool truncate_locked(FileStreamState& state, std::uint64_t length, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
#if defined(_WIN32)
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(length);
            if (!SetFilePointerEx(state.handle, position, nullptr, FILE_BEGIN))
            {
                error = file_detail::error_from_win32(GetLastError(), "could not seek file");
                return false;
            }
            if (!SetEndOfFile(state.handle))
            {
                error = file_detail::error_from_win32(GetLastError(), "could not truncate file");
                return false;
            }
#else
            if (::ftruncate(state.fd, static_cast<off_t>(length)) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not truncate file");
                return false;
            }
#endif
            state.size = length;
            return true;
        }

        bool sync_locked(FileStreamState& state, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            if (!state.writable)
            {
                return true;
            }
#if defined(_WIN32)
            if (!FlushFileBuffers(state.handle))
            {
                error = file_detail::error_from_win32(GetLastError(), "could not sync file");
                return false;
            }
#else
            if (::fsync(state.fd) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not sync file");
                return false;
            }
#endif
            return true;
        }

        bool open_stream(
            const std::string& path_utf8, const std::string& mode, bool create, bool truncate, bool create_parents,
            std::shared_ptr<FileStreamState>& out, Error& error)
        {
            error = {};
            out.reset();
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            if (create_parents && !create_parent_directories(path, error))
            {
                return false;
            }
            std::error_code status_ec;
            const fs::file_status status = fs::status(path, status_ec);
            if (!status_ec && fs::is_directory(status))
            {
                error = Error{ "is_directory", "path is a directory" };
                return false;
            }
            const bool readable = mode == "read" || mode == "readwrite";
            const bool writable = mode != "read";
            auto state = std::make_shared<FileStreamState>();
            state->readable = readable;
            state->writable = writable;
            state->append = mode == "append";
#if defined(_WIN32)
            DWORD access = 0;
            if (readable)
            {
                access |= GENERIC_READ;
            }
            if (writable)
            {
                access |= GENERIC_WRITE;
            }
            DWORD disposition = OPEN_EXISTING;
            if (truncate)
            {
                disposition = create ? CREATE_ALWAYS : TRUNCATE_EXISTING;
            }
            else if (create && writable)
            {
                disposition = OPEN_ALWAYS;
            }
            HANDLE handle = CreateFileW(
                path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                error = file_detail::error_from_win32(GetLastError(), "could not open file");
                return false;
            }
            state->handle = handle;
            if (writable && truncate)
            {
                if (!truncate_locked(*state, 0, nullptr, error))
                {
                    state->close();
                    return false;
                }
            }
            if (!query_size_locked(*state, state->size, error))
            {
                state->close();
                return false;
            }
            if (mode == "append")
            {
                state->position = state->size;
            }
            out = std::move(state);
            return true;
#else
            int flags = 0;
            if (mode == "read")
            {
                flags = O_RDONLY;
            }
            else if (mode == "readwrite")
            {
                flags = O_RDWR;
            }
            else
            {
                flags = O_WRONLY;
            }
            if (create && writable)
            {
                flags |= O_CREAT;
            }
            if (truncate && writable)
            {
                flags |= O_TRUNC;
            }
    #ifdef O_CLOEXEC
            flags |= O_CLOEXEC;
    #endif
            int fd = -1;
            do
            {
                fd = ::open(path.c_str(), flags, 0666);
            } while (fd < 0 && errno == EINTR);
            if (fd < 0)
            {
                error = file_detail::error_from_errno(errno, "could not open file");
                return false;
            }
            struct stat info{};
            if (::fstat(fd, &info) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not inspect file");
                ::close(fd);
                return false;
            }
            if (S_ISDIR(info.st_mode))
            {
                error = Error{ "is_directory", "path is a directory" };
                ::close(fd);
                return false;
            }
            state->fd = fd;
            state->size = info.st_size > 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
            if (mode == "append")
            {
                state->position = state->size;
            }
            out = std::move(state);
            return true;
#endif
        }

        PushFn make_stream_push(const std::shared_ptr<StreamResult>& result)
        {
            return [result](lua_State* L) -> int {
                push_file(L, result->state);
                return 1;
            };
        }

        int fs_open(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return fs_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            std::string mode_value;
            bool mode_present = false;
            if (!lua_util::option_string(L, 2, "mode", mode_value, mode_present, message))
            {
                return fail_options(L, options, message);
            }
            if (!mode_present)
            {
                mode_value = "read";
            }
            const bool mode_read = mode_value == "read";
            const bool mode_write = mode_value == "write";
            const bool mode_append = mode_value == "append";
            const bool mode_readwrite = mode_value == "readwrite";
            if (!mode_read && !mode_write && !mode_append && !mode_readwrite)
            {
                return fail_options(L, options, "mode must be 'read', 'write', 'append', or 'readwrite'");
            }
            bool create = mode_write || mode_append;
            bool truncate = mode_write;
            bool create_parents = false;
            if (!lua_util::option_bool(L, 2, "create", create, create, message)
                || !lua_util::option_bool(L, 2, "truncate", truncate, truncate, message)
                || !lua_util::option_bool(L, 2, "create_parents", false, create_parents, message))
            {
                return fail_options(L, options, message);
            }
            if (mode_read && (create || truncate))
            {
                return fail_options(L, options, "create and truncate require a writable mode");
            }
            auto result = std::make_shared<StreamResult>();
            PushFn push = make_stream_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, mode_value, create, truncate, create_parents, result](OperationState& state) {
                    if (!open_stream(path, mode_value, create, truncate, create_parents, result->state, result->error))
                    {
                        if (!state.cancelled.load(std::memory_order_acquire))
                        {
                            operation_fail(state, result->error.code, result->error.message);
                        }
                        return;
                    }
                    if (state.cancelled.load(std::memory_order_acquire))
                    {
                        result->state->close();
                        return;
                    }
                    operation_succeed(state);
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            if (!open_stream(path, mode_value, create, truncate, create_parents, result->state, result->error))
            {
                return fs_fail_sync(L, result->error);
            }
            return push(L);
        }

        int file_read_common(lua_State* L, bool at_offset)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            long long offset_value = 0;
            int max_index = 2;
            int options_index = 3;
            if (at_offset)
            {
                if (!lua_util::lua_to_int64(L, 2, offset_value) || offset_value < 0)
                {
                    return fs_fail(L, "invalid_argument", "offset must be a non-negative integer");
                }
                max_index = 3;
                options_index = 4;
            }
            long long max_value = 0;
            if (!lua_util::lua_to_int64(L, max_index, max_value) || max_value < 1 || max_value > k_max_stream_read_bytes)
            {
                return fs_fail(L, "invalid_argument", "max_bytes must be an integer between 1 and 67108864");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, options_index, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            auto perform = [state, at_offset, offset_value, max_value, result](const std::atomic<bool>* cancelled) -> Error {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->closed)
                {
                    return Error{ "closed", "file is closed" };
                }
                if (!state->readable)
                {
                    return Error{ "invalid_argument", "file is not readable" };
                }
                const std::uint64_t offset = at_offset ? static_cast<std::uint64_t>(offset_value) : state->position;
                Error error;
                if (!read_locked(*state, offset, static_cast<std::size_t>(max_value), *result, cancelled, error))
                {
                    return error;
                }
                if (!at_offset)
                {
                    state->position = offset + result->size();
                }
                return {};
            };
            if (options.async)
            {
                Runtime::Job job = [perform, result, state](OperationState& op_state) {
                    (void)result;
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
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int file_read(lua_State* L)
        {
            return file_read_common(L, false);
        }

        int file_read_at(lua_State* L)
        {
            return file_read_common(L, true);
        }

        int file_write_common(lua_State* L, bool at_offset)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            long long offset_value = 0;
            int data_index = 2;
            int options_index = 3;
            if (at_offset)
            {
                if (!lua_util::lua_to_int64(L, 2, offset_value) || offset_value < 0)
                {
                    return fs_fail(L, "invalid_argument", "offset must be a non-negative integer");
                }
                data_index = 3;
                options_index = 4;
            }
            if (lua_type(L, data_index) != LUA_TSTRING)
            {
                return fs_fail(L, "invalid_argument", "data must be a string");
            }
            std::size_t length = 0;
            const char* data_text = lua_tolstring(L, data_index, &length);
            auto data = std::make_shared<std::string>(data_text != nullptr ? data_text : "", length);
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, options_index, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            auto result = std::make_shared<std::uint64_t>(0);
            PushFn push = make_count_push(result);
            auto perform = [state, at_offset, offset_value, data, result](const std::atomic<bool>* cancelled) -> Error {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->closed)
                {
                    return Error{ "closed", "file is closed" };
                }
                if (!state->writable)
                {
                    return Error{ "invalid_argument", "file is not writable" };
                }
                std::uint64_t offset = 0;
                if (at_offset)
                {
                    offset = static_cast<std::uint64_t>(offset_value);
                }
                else if (state->append)
                {
                    std::uint64_t current = 0;
                    Error error;
                    if (!query_size_locked(*state, current, error))
                    {
                        return error;
                    }
                    offset = current;
                }
                else
                {
                    offset = state->position;
                }
                Error error;
                if (!write_locked(*state, offset, *data, cancelled, error))
                {
                    return error;
                }
                if (!at_offset)
                {
                    state->position = offset + data->size();
                    if (state->position > state->size)
                    {
                        state->size = state->position;
                    }
                }
                *result = data->size();
                return {};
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
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int file_write(lua_State* L)
        {
            return file_write_common(L, false);
        }

        int file_write_at(lua_State* L)
        {
            return file_write_common(L, true);
        }

        int file_seek(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            long long offset_value = 0;
            if (!lua_util::lua_to_int64(L, 2, offset_value))
            {
                return fs_fail(L, "invalid_argument", "offset must be an integer");
            }
            std::string whence = "set";
            if (!lua_isnoneornil(L, 3))
            {
                std::string value;
                if (!get_string_arg(L, 3, value))
                {
                    return fs_fail(L, "invalid_argument", "whence must be a string");
                }
                whence = std::move(value);
            }
            if (whence != "set" && whence != "cur" && whence != "end")
            {
                return fs_fail(L, "invalid_argument", "whence must be 'set', 'cur', or 'end'");
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->closed)
            {
                return fs_fail(L, "closed", "file is closed");
            }
            std::uint64_t base = 0;
            if (whence == "cur")
            {
                base = state->position;
            }
            else if (whence == "end")
            {
                Error error;
                if (!query_size_locked(*state, base, error))
                {
                    return fs_fail_error(L, error);
                }
            }
            if (offset_value >= 0)
            {
                const std::uint64_t positive = static_cast<std::uint64_t>(offset_value);
                if (positive > std::numeric_limits<std::uint64_t>::max() - base)
                {
                    return fs_fail(L, "invalid_argument", "seek target is out of range");
                }
                state->position = base + positive;
            }
            else
            {
                const std::uint64_t magnitude = static_cast<std::uint64_t>(-(offset_value + 1)) + 1;
                if (magnitude > base)
                {
                    return fs_fail(L, "invalid_argument", "seek target is before start of file");
                }
                state->position = base - magnitude;
            }
            lua_util::push_lua_unsigned(L, state->position);
            return 1;
        }

        int file_tell(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->closed)
            {
                return fs_fail(L, "closed", "file is closed");
            }
            lua_util::push_lua_unsigned(L, state->position);
            return 1;
        }

        int file_size(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->closed)
            {
                return fs_fail(L, "closed", "file is closed");
            }
            Error error;
            std::uint64_t size = 0;
            if (!query_size_locked(*state, size, error))
            {
                return fs_fail_sync(L, error);
            }
            lua_util::push_lua_unsigned(L, size);
            return 1;
        }

        int file_truncate(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            long long length_value = 0;
            if (!lua_util::lua_to_int64(L, 2, length_value) || length_value < 0)
            {
                return fs_fail(L, "invalid_argument", "length must be a non-negative integer");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            auto result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            const std::uint64_t length = static_cast<std::uint64_t>(length_value);
            auto perform = [state, length, result](const std::atomic<bool>* cancelled) -> Error {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->closed)
                {
                    return Error{ "closed", "file is closed" };
                }
                if (!state->writable)
                {
                    return Error{ "invalid_argument", "file is not writable" };
                }
                Error error;
                if (!truncate_locked(*state, length, cancelled, error))
                {
                    return error;
                }
                *result = true;
                return {};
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
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int file_sync(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            auto result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            auto perform = [state, result](const std::atomic<bool>* cancelled) -> Error {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->closed)
                {
                    return Error{ "closed", "file is closed" };
                }
                Error error;
                if (!sync_locked(*state, cancelled, error))
                {
                    return error;
                }
                *result = true;
                return {};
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
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int file_close(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            lua_pushboolean(L, state && state->close() ? 1 : 0);
            return 1;
        }

        int file_is_open(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            lua_pushboolean(L, !state->closed ? 1 : 0);
            return 1;
        }

        int file_map(lua_State* L)
        {
            std::shared_ptr<FileStreamState> state = check_file(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid file handle");
            }
            if (!lua_isnoneornil(L, 2) && lua_type(L, 2) != LUA_TTABLE)
            {
                return fs_fail(L, "invalid_argument", "options must be a table");
            }
            bool write = false;
            long long offset_value = 0;
            long long length_value = 0;
            std::string message;
            if (!lua_util::option_bool(L, 2, "write", false, write, message))
            {
                return fs_fail(L, "invalid_argument", message);
            }
            bool present = false;
            if (!lua_util::option_integer(L, 2, "offset", 0, 0, 9007199254740992LL, offset_value, present, message)
                || !lua_util::option_integer(L, 2, "length", 0, 0, 9007199254740992LL, length_value, present, message))
            {
                return fs_fail(L, "invalid_argument", message);
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->closed)
            {
                return fs_fail(L, "closed", "file is closed");
            }
            if (!state->readable)
            {
                return fs_fail(L, "invalid_argument", "file is not readable for mapping");
            }
            if (write && !state->writable)
            {
                return fs_fail(L, "read_only", "file is not writable for a writable mapping");
            }
            std::uint64_t file_size = 0;
            Error error;
            if (!query_size_locked(*state, file_size, error))
            {
                return fs_fail_error(L, error);
            }
            if (file_size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            {
                return fs_fail(L, "too_large", "file is too large to map on this platform");
            }
            const std::uint64_t offset = static_cast<std::uint64_t>(offset_value);
            if (offset > file_size)
            {
                return fs_fail(L, "range_error", "mapping offset is past end of file");
            }
            const std::uint64_t remaining = file_size - offset;
            const std::uint64_t length = length_value == 0 ? remaining : static_cast<std::uint64_t>(length_value);
            if (length > remaining)
            {
                return fs_fail(L, "range_error", "mapping length is past end of file");
            }
            auto mapping = std::make_shared<MapState>();
            mapping->writable = write;
            mapping->offset = static_cast<std::size_t>(offset);
            mapping->length = static_cast<std::size_t>(length);
            mapping->map_size = static_cast<std::size_t>(file_size);
            if (file_size > 0)
            {
#if defined(_WIN32)
                HANDLE map_handle = CreateFileMappingW(state->handle, nullptr, write ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
                if (map_handle == nullptr)
                {
                    return fs_fail_error(L, file_detail::error_from_win32(GetLastError(), "could not create file mapping"));
                }
                void* view = MapViewOfFile(map_handle, write ? (FILE_MAP_WRITE | FILE_MAP_READ) : FILE_MAP_READ, 0, 0, 0);
                if (view == nullptr)
                {
                    const DWORD failure = GetLastError();
                    CloseHandle(map_handle);
                    return fs_fail_error(L, file_detail::error_from_win32(failure, "could not map file view"));
                }
                mapping->mapping = map_handle;
                mapping->view = view;
#else
                const int protection = write ? (PROT_READ | PROT_WRITE) : PROT_READ;
                void* view = ::mmap(nullptr, mapping->map_size, protection, MAP_SHARED, state->fd, 0);
                if (view == MAP_FAILED)
                {
                    return fs_fail_error(L, file_detail::error_from_errno(errno, "could not map file"));
                }
                mapping->view = view;
#endif
            }
            push_map(L, mapping);
            return 1;
        }

        int map_read(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid mapping handle");
            }
            long long offset_value = 0;
            long long length_value = 0;
            if (!lua_util::lua_to_int64(L, 2, offset_value) || offset_value < 0)
            {
                return fs_fail(L, "invalid_argument", "offset must be a non-negative integer");
            }
            if (!lua_util::lua_to_int64(L, 3, length_value) || length_value < 0 || length_value > k_max_stream_read_bytes)
            {
                return fs_fail(L, "invalid_argument", "length must be an integer between 0 and 67108864");
            }
            if (state->closed)
            {
                return fs_fail(L, "closed", "mapping is closed");
            }
            if (static_cast<std::uint64_t>(offset_value) > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            {
                return fs_fail(L, "range_error", "mapping read is out of range");
            }
            const std::size_t offset = static_cast<std::size_t>(offset_value);
            const std::size_t length = static_cast<std::size_t>(length_value);
            if (offset > state->length || length > state->length - offset)
            {
                return fs_fail(L, "range_error", "mapping read is out of range");
            }
            if (length == 0)
            {
                lua_pushliteral(L, "");
                return 1;
            }
            const char* data = static_cast<const char*>(state->view) + state->offset + offset;
            lua_pushlstring(L, data, length);
            return 1;
        }

        int map_write(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid mapping handle");
            }
            long long offset_value = 0;
            if (!lua_util::lua_to_int64(L, 2, offset_value) || offset_value < 0)
            {
                return fs_fail(L, "invalid_argument", "offset must be a non-negative integer");
            }
            if (lua_type(L, 3) != LUA_TSTRING)
            {
                return fs_fail(L, "invalid_argument", "data must be a string");
            }
            std::size_t data_length = 0;
            const char* data_text = lua_tolstring(L, 3, &data_length);
            if (state->closed)
            {
                return fs_fail(L, "closed", "mapping is closed");
            }
            if (!state->writable)
            {
                return fs_fail(L, "read_only", "mapping is read-only");
            }
            if (static_cast<std::uint64_t>(offset_value) > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            {
                return fs_fail(L, "range_error", "mapping write is out of range");
            }
            const std::size_t offset = static_cast<std::size_t>(offset_value);
            if (offset > state->length || data_length > state->length - offset)
            {
                return fs_fail(L, "range_error", "mapping write is out of range");
            }
            if (data_length > 0)
            {
                char* target = static_cast<char*>(state->view) + state->offset + offset;
                std::copy(data_text, data_text + data_length, target);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int map_flush(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid mapping handle");
            }
            if (state->closed)
            {
                return fs_fail(L, "closed", "mapping is closed");
            }
            if (state->view != nullptr && state->map_size > 0)
            {
#if defined(_WIN32)
                if (!FlushViewOfFile(state->view, state->map_size))
                {
                    return fs_fail_error(L, file_detail::error_from_win32(GetLastError(), "could not flush mapping"));
                }
#else
                if (::msync(state->view, state->map_size, MS_SYNC) != 0)
                {
                    return fs_fail_error(L, file_detail::error_from_errno(errno, "could not flush mapping"));
                }
#endif
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int map_close(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            if (!state || state->closed)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->close_impl();
            lua_pushboolean(L, 1);
            return 1;
        }

        int map_is_open(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            lua_pushboolean(L, state && !state->closed ? 1 : 0);
            return 1;
        }

        int map_size(lua_State* L)
        {
            std::shared_ptr<MapState> state = check_map(L, 1);
            if (!state)
            {
                return fs_fail(L, "invalid_argument", "invalid mapping handle");
            }
            if (state->closed)
            {
                return fs_fail(L, "closed", "mapping is closed");
            }
            lua_util::push_lua_unsigned(L, state->length);
            return 1;
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }

        void ensure_stream_metatables(lua_State* L)
        {
            if (luaL_newmetatable(L, k_file_metatable) != 0)
            {
                lua_pushcclosure(L, &file_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 14);
                set_function(L, "read", &file_read);
                set_function(L, "read_at", &file_read_at);
                set_function(L, "write", &file_write);
                set_function(L, "write_at", &file_write_at);
                set_function(L, "seek", &file_seek);
                set_function(L, "tell", &file_tell);
                set_function(L, "size", &file_size);
                set_function(L, "truncate", &file_truncate);
                set_function(L, "sync", &file_sync);
                set_function(L, "map", &file_map);
                set_function(L, "close", &file_close);
                set_function(L, "is_open", &file_is_open);
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
            if (luaL_newmetatable(L, k_map_metatable) != 0)
            {
                lua_pushcclosure(L, &map_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 7);
                set_function(L, "read", &map_read);
                set_function(L, "write", &map_write);
                set_function(L, "flush", &map_flush);
                set_function(L, "close", &map_close);
                set_function(L, "is_open", &map_is_open);
                set_function(L, "size", &map_size);
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
        }
    } // namespace

    void fs_push_stream(lua_State* L)
    {
        ensure_stream_metatables(L);
        set_function(L, "open", &fs_open);
    }
} // namespace halite
