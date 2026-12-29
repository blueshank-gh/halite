#include "halite_fs_extra.hpp"

#include "halite_file.hpp"
#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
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
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace halite
{
    namespace
    {
        namespace fs = std::filesystem;
        using Error = file_detail::Error;
        using PushFn = std::function<int(lua_State*)>;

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

        bool read_optional_bool(lua_State* L, int index, const char* name, bool& present, bool& out, std::string& message)
        {
            present = false;
            out = false;
            if (index == 0 || lua_isnoneornil(L, index))
            {
                return true;
            }
            index = lua_util::abs_index(L, index);
            lua_getfield(L, index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TBOOLEAN)
            {
                lua_pop(L, 1);
                message = std::string(name) + " must be a boolean";
                return false;
            }
            out = lua_toboolean(L, -1) != 0;
            present = true;
            lua_pop(L, 1);
            return true;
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

        bool is_cancelled(const std::atomic<bool>* cancelled)
        {
            return cancelled != nullptr && cancelled->load(std::memory_order_acquire);
        }

        bool chmod_impl(const std::string& path_utf8, std::uint32_t mode, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
#if defined(_WIN32)
            HANDLE handle = CreateFileW(
                path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                error = file_detail::error_from_win32(GetLastError(), "could not open path");
                return false;
            }
            FILE_BASIC_INFO info{};
            bool ok = GetFileInformationByHandleEx(handle, FileBasicInfo, &info, sizeof(info)) != 0;
            if (ok)
            {
                FILE_BASIC_INFO update = info;
                if ((mode & 0222u) == 0)
                {
                    update.FileAttributes |= FILE_ATTRIBUTE_READONLY;
                }
                else
                {
                    update.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
                }
                ok = SetFileInformationByHandle(handle, FileBasicInfo, &update, sizeof(update)) != 0;
            }
            const DWORD failure = ok ? 0 : GetLastError();
            CloseHandle(handle);
            if (!ok)
            {
                error = file_detail::error_from_win32(failure, "could not change permissions");
                return false;
            }
            return true;
#else
            if (::chmod(path.c_str(), static_cast<mode_t>(mode & 07777u)) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not change permissions");
                return false;
            }
            return true;
#endif
        }

        bool symlink_impl(
            const std::string& target_utf8, const std::string& link_utf8, bool directory_present, bool directory, const std::atomic<bool>* cancelled,
            Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path target;
            fs::path link;
            if (!file_detail::utf8_to_path(target_utf8, target, error) || !file_detail::utf8_to_path(link_utf8, link, error))
            {
                return false;
            }
#if defined(_WIN32)
            bool is_directory = directory;
            if (!directory_present)
            {
                std::error_code ec;
                const fs::file_status status = fs::status(target, ec);
                is_directory = !ec && fs::is_directory(status);
            }
            DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
            if (is_directory)
            {
                flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
            }
            bool ok = CreateSymbolicLinkW(link.c_str(), target.c_str(), flags) != 0;
            DWORD failure = ok ? 0 : GetLastError();
            if (!ok && failure == ERROR_INVALID_PARAMETER)
            {
                flags &= ~SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
                ok = CreateSymbolicLinkW(link.c_str(), target.c_str(), flags) != 0;
                failure = ok ? 0 : GetLastError();
            }
            if (!ok)
            {
                if (failure == ERROR_PRIVILEGE_NOT_HELD)
                {
                    error = Error{ "permission_denied", "symbolic link creation requires additional privilege" };
                }
                else
                {
                    error = file_detail::error_from_win32(failure, "could not create symbolic link");
                }
                return false;
            }
            return true;
#else
            (void)directory_present;
            (void)directory;
            if (::symlink(target.c_str(), link.c_str()) != 0)
            {
                error = file_detail::error_from_errno(errno, "could not create symbolic link");
                return false;
            }
            return true;
#endif
        }

        bool hardlink_impl(const std::string& existing_utf8, const std::string& link_utf8, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path existing;
            fs::path link;
            if (!file_detail::utf8_to_path(existing_utf8, existing, error) || !file_detail::utf8_to_path(link_utf8, link, error))
            {
                return false;
            }
            std::error_code ec;
            fs::create_hard_link(existing, link, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not create hard link");
                return false;
            }
            return true;
        }

        bool readlink_impl(const std::string& path_utf8, std::string& out, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            out.clear();
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not inspect path");
                return false;
            }
            if (!fs::exists(status))
            {
                error = Error{ "not_found", "path does not exist" };
                return false;
            }
            if (!fs::is_symlink(status))
            {
                error = Error{ "not_symlink", "path is not a symbolic link" };
                return false;
            }
            const fs::path target = fs::read_symlink(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not read symbolic link");
                return false;
            }
            out = file_detail::path_to_utf8(target);
            return true;
        }

        bool realpath_impl(const std::string& path_utf8, std::string& out, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            out.clear();
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::path canonical = fs::canonical(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not resolve canonical path");
                return false;
            }
            out = file_detail::path_to_utf8(canonical);
#if defined(_WIN32)
            if (out.rfind("\\\\?\\UNC\\", 0) == 0)
            {
                out = "\\\\" + out.substr(8);
            }
            else if (out.rfind("\\\\?\\", 0) == 0)
            {
                out = out.substr(4);
            }
#endif
            return true;
        }

        struct SpaceResult
        {
            std::uint64_t capacity = 0;
            std::uint64_t free = 0;
            std::uint64_t available = 0;
        };

        bool disk_free_impl(const std::string& path_utf8, SpaceResult& out, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (is_cancelled(cancelled))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::space_info space = fs::space(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not read filesystem space");
                return false;
            }
            out.capacity = static_cast<std::uint64_t>(space.capacity);
            out.free = static_cast<std::uint64_t>(space.free);
            out.available = static_cast<std::uint64_t>(space.available);
            return true;
        }

        PushFn make_space_push(const std::shared_ptr<SpaceResult>& value)
        {
            return [value](lua_State* L) -> int {
                lua_createtable(L, 0, 4);
                lua_util::push_lua_unsigned(L, value->capacity);
                lua_setfield(L, -2, "capacity");
                lua_util::push_lua_unsigned(L, value->free);
                lua_setfield(L, -2, "free");
                lua_util::push_lua_unsigned(L, value->available);
                lua_setfield(L, -2, "available");
                const std::uint64_t used = value->capacity >= value->free ? value->capacity - value->free : 0;
                lua_util::push_lua_unsigned(L, used);
                lua_setfield(L, -2, "used");
                return 1;
            };
        }

        int fs_chmod(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return fs_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            long long mode_value = 0;
            if (!lua_util::lua_to_int64(L, 2, mode_value) || mode_value < 0 || mode_value > 4095)
            {
                return fs_fail(L, "invalid_argument", "mode must be an integer between 0 and 4095");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            const std::uint32_t mode = static_cast<std::uint32_t>(mode_value);
            auto result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, mode, result](OperationState& state) {
                    Error error;
                    if (!chmod_impl(path, mode, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!chmod_impl(path, mode, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_symlink(lua_State* L)
        {
            std::string target;
            std::string link;
            if (!get_string_arg(L, 1, target) || target.empty() || !read_path_arg(L, 2, link))
            {
                return fs_fail(L, "invalid_argument", "target and link must be non-empty strings");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            bool directory_present = false;
            bool directory = false;
            if (!read_optional_bool(L, 3, "directory", directory_present, directory, message))
            {
                return fail_options(L, options, message);
            }
            auto result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [target, link, directory_present, directory, result](OperationState& state) {
                    Error error;
                    if (!symlink_impl(target, link, directory_present, directory, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!symlink_impl(target, link, directory_present, directory, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_hardlink(lua_State* L)
        {
            std::string existing;
            std::string link;
            if (!read_path_arg(L, 1, existing) || !read_path_arg(L, 2, link))
            {
                return fs_fail(L, "invalid_argument", "existing and link paths must be non-empty strings");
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
            if (options.async)
            {
                Runtime::Job job = [existing, link, result](OperationState& state) {
                    Error error;
                    if (!hardlink_impl(existing, link, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!hardlink_impl(existing, link, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_readlink(lua_State* L)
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
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, result](OperationState& state) {
                    Error error;
                    if (!readlink_impl(path, *result, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!readlink_impl(path, *result, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            return push(L);
        }

        int fs_realpath(lua_State* L)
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
            auto result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, result](OperationState& state) {
                    Error error;
                    if (!realpath_impl(path, *result, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!realpath_impl(path, *result, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            return push(L);
        }

        int fs_disk_free(lua_State* L)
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
            auto result = std::make_shared<SpaceResult>();
            PushFn push = make_space_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, result](OperationState& state) {
                    Error error;
                    if (!disk_free_impl(path, *result, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!disk_free_impl(path, *result, nullptr, error))
            {
                return fs_fail_error(L, error);
            }
            return push(L);
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }
    } // namespace

    void fs_push_metadata(lua_State* L)
    {
        set_function(L, "chmod", &fs_chmod);
        set_function(L, "symlink", &fs_symlink);
        set_function(L, "hardlink", &fs_hardlink);
        set_function(L, "readlink", &fs_readlink);
        set_function(L, "realpath", &fs_realpath);
        set_function(L, "disk_free", &fs_disk_free);
    }
} // namespace halite
