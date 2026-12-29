#include "halite_fs.hpp"

#include "halite_file.hpp"
#include "halite_fs_extra.hpp"
#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <unistd.h>
#endif

namespace halite
{
    namespace
    {
        namespace fs = std::filesystem;
        using file_detail::Error;

        constexpr long long k_default_max_read_bytes = 64LL * 1024 * 1024;

        struct WriteOptions
        {
            bool append = false;
            bool atomic = false;
            bool create_parents = false;
            bool sync = false;
        };

        struct StatResult
        {
            std::string type;
            std::uint64_t size = 0;
            double mtime = 0.0;
            double atime = 0.0;
            double ctime = 0.0;
            std::uint32_t mode = 0;
            bool read_only = false;
        };

        struct ListEntry
        {
            std::string name;
            std::string path;
            std::string type;
            std::uint64_t size = 0;
            double mtime = 0.0;
            std::uint32_t mode = 0;
            bool read_only = false;
        };

        int fs_fail(lua_State* L, const std::string& code, const std::string&)
        {
            lua_pushnil(L);
            lua_pushlstring(L, code.data(), code.size());
            return 2;
        }

        int fs_error(lua_State* L, const std::string& code, const std::string& message)
        {
            lua_pushnil(L);
            push_error_table(L, code.c_str(), message, "fs");
            return 2;
        }

        int fs_fail_error(lua_State* L, const Error& error)
        {
            return fs_error(L, error.code, error.message);
        }

        int fs_fail_sync(lua_State* L, const Error& error)
        {
            if (error.code == "invalid_argument" || error.code == "closed" || error.code == "queue_full")
            {
                return fs_fail(L, error.code, error.message);
            }
            return fs_fail_error(L, error);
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

        int fail_options(lua_State* L, OpOptions& options, const std::string& message)
        {
            release_op_options(L, options);
            return fs_fail(L, "invalid_argument", message);
        }

        std::string unique_token()
        {
            static std::atomic<std::uint64_t> counter{ 0 };
            const std::uint64_t value = counter.fetch_add(1, std::memory_order_relaxed);
            const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
#if defined(_WIN32)
            const unsigned long process_id = GetCurrentProcessId();
#else
            const unsigned long process_id = static_cast<unsigned long>(getpid());
#endif
            return std::to_string(process_id) + "-" + std::to_string(ticks) + "-" + std::to_string(value);
        }

        std::string native_to_forward_slashes(std::string value)
        {
            for (char& c : value)
            {
                if (c == '\\')
                {
                    c = '/';
                }
            }
            return value;
        }

        bool ensure_parent_directories(const fs::path& path, Error& error)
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

        bool platform_stat(const fs::path& path, bool follow_symlinks, StatResult& out, Error& error)
        {
            error = {};
#if defined(_WIN32)
            DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
            if (!follow_symlinks)
            {
                flags |= FILE_FLAG_OPEN_REPARSE_POINT;
            }
            HANDLE handle = CreateFileW(
                path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                error = file_detail::error_from_win32(GetLastError(), "could not stat path");
                return false;
            }
            FILE_BASIC_INFO basic{};
            FILE_STANDARD_INFO standard{};
            bool ok = GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) != 0;
            const bool directory = ok && (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool reparse = ok && (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (ok && !directory && !(!follow_symlinks && reparse))
            {
                ok = GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) != 0;
            }
            const DWORD failed = ok ? 0 : GetLastError();
            CloseHandle(handle);
            if (!ok)
            {
                error = file_detail::error_from_win32(failed, "could not stat path");
                return false;
            }
            if (!follow_symlinks && reparse)
            {
                out.type = "symlink";
            }
            else if (directory)
            {
                out.type = "directory";
            }
            else if (reparse)
            {
                out.type = "symlink";
            }
            else
            {
                out.type = "file";
            }
            out.size = standard.EndOfFile.QuadPart > 0 ? static_cast<std::uint64_t>(standard.EndOfFile.QuadPart) : 0;
            auto to_unix_seconds = [](const LARGE_INTEGER& value) -> double {
                return static_cast<double>(value.QuadPart - 116444736000000000LL) / 10000000.0;
            };
            out.mtime = to_unix_seconds(basic.LastWriteTime);
            out.atime = to_unix_seconds(basic.LastAccessTime);
            out.ctime = to_unix_seconds(basic.ChangeTime);
            out.read_only = (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
            if (out.type == "directory")
            {
                out.mode = out.read_only ? 0555u : 0777u;
            }
            else
            {
                out.mode = out.read_only ? 0444u : 0666u;
            }
            return true;
#else
            struct stat info{};
            const int result = follow_symlinks ? ::stat(path.c_str(), &info) : ::lstat(path.c_str(), &info);
            if (result != 0)
            {
                error = file_detail::error_from_errno(errno, "could not stat path");
                return false;
            }
            if (S_ISLNK(info.st_mode))
            {
                out.type = "symlink";
            }
            else if (S_ISDIR(info.st_mode))
            {
                out.type = "directory";
            }
            else if (S_ISREG(info.st_mode))
            {
                out.type = "file";
            }
            else
            {
                out.type = "other";
            }
            out.size = info.st_size > 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
    #if defined(__APPLE__)
            out.mtime = static_cast<double>(info.st_mtimespec.tv_sec) + static_cast<double>(info.st_mtimespec.tv_nsec) / 1000000000.0;
            out.atime = static_cast<double>(info.st_atimespec.tv_sec) + static_cast<double>(info.st_atimespec.tv_nsec) / 1000000000.0;
            out.ctime = static_cast<double>(info.st_ctimespec.tv_sec) + static_cast<double>(info.st_ctimespec.tv_nsec) / 1000000000.0;
    #else
            out.mtime = static_cast<double>(info.st_mtim.tv_sec) + static_cast<double>(info.st_mtim.tv_nsec) / 1000000000.0;
            out.atime = static_cast<double>(info.st_atim.tv_sec) + static_cast<double>(info.st_atim.tv_nsec) / 1000000000.0;
            out.ctime = static_cast<double>(info.st_ctim.tv_sec) + static_cast<double>(info.st_ctim.tv_nsec) / 1000000000.0;
    #endif
            out.mode = static_cast<std::uint32_t>(info.st_mode & 07777);
            out.read_only = (info.st_mode & 0222) == 0;
            return true;
#endif
        }

        bool read_file_impl(const std::string& path_utf8, std::uint64_t max_bytes, std::string& out, Error& error)
        {
            error = {};
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status status = fs::status(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not open file");
                return false;
            }
            if (!fs::exists(status))
            {
                error = Error{ "not_found", "file does not exist" };
                return false;
            }
            if (fs::is_directory(status))
            {
                error = Error{ "is_directory", "path is a directory" };
                return false;
            }
            file_detail::File file;
            if (!file_detail::File::open(path_utf8, false, false, file, error))
            {
                return false;
            }
            const std::uint64_t size = file.size();
            if (max_bytes > 0 && size > max_bytes)
            {
                error = Error{ "too_large", "file exceeds max_bytes" };
                return false;
            }
            out.assign(static_cast<std::size_t>(size), '\0');
            if (size > 0)
            {
                std::size_t got = 0;
                if (!file.read_at(0, out.data(), out.size(), got, error))
                {
                    return false;
                }
                if (got != out.size())
                {
                    error = Error{ "io_error", "short read from file" };
                    return false;
                }
            }
            return true;
        }

        bool write_file_impl(
            const std::string& path_utf8, const std::string& data, const WriteOptions& options, const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            if (cancelled != nullptr && cancelled->load(std::memory_order_acquire))
            {
                error = Error{ "cancelled", "operation cancelled" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            if (path.filename().empty())
            {
                error = Error{ "invalid_argument", "path has no file name" };
                return false;
            }
            if (options.create_parents && !ensure_parent_directories(path, error))
            {
                return false;
            }
            if (options.atomic)
            {
                const fs::path parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
                const std::string filename = file_detail::path_to_utf8(path.filename());
                fs::path temporary;
                for (int attempt = 0; attempt < 16; ++attempt)
                {
                    temporary = parent / (filename + ".halite-tmp-" + unique_token());
                    std::error_code exists_ec;
                    const bool exists = fs::exists(temporary, exists_ec);
                    if (!exists_ec && !exists)
                    {
                        break;
                    }
                }
                const std::string temporary_utf8 = file_detail::path_to_utf8(temporary);
                file_detail::File file;
                if (!file_detail::File::open(temporary_utf8, true, true, file, error))
                {
                    return false;
                }
                if (!file.truncate(0, error))
                {
                    file.close();
                    std::error_code cleanup_ec;
                    fs::remove(temporary, cleanup_ec);
                    return false;
                }
                if (!file.write_at(0, data.data(), data.size(), error))
                {
                    file.close();
                    std::error_code cleanup_ec;
                    fs::remove(temporary, cleanup_ec);
                    return false;
                }
                if (options.sync && !file.sync(error))
                {
                    file.close();
                    std::error_code cleanup_ec;
                    fs::remove(temporary, cleanup_ec);
                    return false;
                }
                file.close();
                if (!file_detail::replace_file(temporary_utf8, path_utf8, error))
                {
                    std::error_code cleanup_ec;
                    fs::remove(temporary, cleanup_ec);
                    return false;
                }
                return true;
            }

            file_detail::File file;
            if (!file_detail::File::open(path_utf8, true, true, file, error))
            {
                return false;
            }
            std::uint64_t offset = 0;
            if (options.append)
            {
                offset = file.size();
            }
            else if (!file.truncate(0, error))
            {
                return false;
            }
            if (!data.empty() && !file.write_at(offset, data.data(), data.size(), error))
            {
                return false;
            }
            if (options.sync && !file.sync(error))
            {
                return false;
            }
            file.close();
            return true;
        }

        bool list_path_impl(const std::string& path_utf8, bool recursive, bool details, std::vector<ListEntry>& entries, Error& error)
        {
            error = {};
            fs::path base;
            if (!file_detail::utf8_to_path(path_utf8, base, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status base_status = fs::status(base, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not open directory");
                return false;
            }
            if (!fs::exists(base_status))
            {
                error = Error{ "not_found", "directory does not exist" };
                return false;
            }
            if (!fs::is_directory(base_status))
            {
                error = Error{ "not_directory", "path is not a directory" };
                return false;
            }

            auto add_entry = [&](const fs::path& entry_path, const fs::path& relative) -> bool {
                ListEntry item;
                item.name = file_detail::path_to_utf8(entry_path.filename());
                if (recursive)
                {
                    item.path = native_to_forward_slashes(file_detail::path_to_utf8(relative));
                }
                else
                {
                    item.path = item.name;
                }
                if (details)
                {
                    StatResult stat;
                    if (!platform_stat(entry_path, false, stat, error))
                    {
                        return false;
                    }
                    item.type = stat.type;
                    item.size = stat.size;
                    item.mtime = stat.mtime;
                    item.mode = stat.mode;
                    item.read_only = stat.read_only;
                }
                entries.push_back(std::move(item));
                return true;
            };

            if (recursive)
            {
                fs::recursive_directory_iterator iterator(base, fs::directory_options::none, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not open directory");
                    return false;
                }
                const fs::recursive_directory_iterator end;
                while (iterator != end)
                {
                    const fs::path entry_path = iterator->path();
                    const fs::path relative = entry_path.lexically_relative(base);
                    if (!add_entry(entry_path, relative))
                    {
                        return false;
                    }
                    iterator.increment(ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not read directory");
                        return false;
                    }
                }
            }
            else
            {
                fs::directory_iterator iterator(base, fs::directory_options::none, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not open directory");
                    return false;
                }
                const fs::directory_iterator end;
                while (iterator != end)
                {
                    const fs::path entry_path = iterator->path();
                    if (!add_entry(entry_path, entry_path.filename()))
                    {
                        return false;
                    }
                    iterator.increment(ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not read directory");
                        return false;
                    }
                }
            }
            std::sort(entries.begin(), entries.end(), [](const ListEntry& left, const ListEntry& right) { return left.path < right.path; });
            return true;
        }

        bool mkdir_impl(const std::string& path_utf8, bool parents, Error& error)
        {
            error = {};
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            if (parents)
            {
                const bool created = fs::create_directories(path, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not create directory");
                    return false;
                }
                if (!created)
                {
                    const fs::file_status status = fs::status(path, ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not stat directory");
                        return false;
                    }
                    if (!fs::is_directory(status))
                    {
                        error = Error{ "not_directory", "path exists and is not a directory" };
                        return false;
                    }
                }
                return true;
            }
            const bool created = fs::create_directory(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not create directory");
                return false;
            }
            if (!created)
            {
                const fs::file_status status = fs::status(path, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not stat directory");
                    return false;
                }
                if (fs::is_directory(status))
                {
                    error = Error{ "already_exists", "directory already exists" };
                }
                else
                {
                    error = Error{ "not_directory", "path exists and is not a directory" };
                }
                return false;
            }
            return true;
        }

        bool remove_impl(const std::string& path_utf8, bool recursive, bool missing_ok, Error& error)
        {
            error = {};
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(path, ec);
            if (ec)
            {
                if (ec == std::errc::no_such_file_or_directory)
                {
                    if (missing_ok)
                    {
                        return true;
                    }
                    error = Error{ "not_found", "path does not exist" };
                    return false;
                }
                error = file_detail::error_from_code(ec, "could not stat path");
                return false;
            }
            if (!fs::exists(status))
            {
                if (missing_ok)
                {
                    return true;
                }
                error = Error{ "not_found", "path does not exist" };
                return false;
            }
            if (recursive)
            {
                fs::remove_all(path, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not remove path");
                    return false;
                }
                return true;
            }
            fs::remove(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not remove path");
                return false;
            }
            return true;
        }

        bool rename_impl(const std::string& old_utf8, const std::string& new_utf8, bool overwrite, Error& error)
        {
            error = {};
            fs::path old_path;
            fs::path new_path;
            if (!file_detail::utf8_to_path(old_utf8, old_path, error) || !file_detail::utf8_to_path(new_utf8, new_path, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status old_status = fs::symlink_status(old_path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not stat source path");
                return false;
            }
            if (!fs::exists(old_status))
            {
                error = Error{ "not_found", "source path does not exist" };
                return false;
            }
            const bool destination_exists = fs::exists(new_path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not stat destination path");
                return false;
            }
            if (destination_exists && !overwrite)
            {
                error = Error{ "already_exists", "destination path exists" };
                return false;
            }
            fs::rename(old_path, new_path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not rename path");
                return false;
            }
            return true;
        }

        bool copy_impl(
            const std::string& source_utf8, const std::string& destination_utf8, bool overwrite, bool recursive, bool create_parents,
            const std::atomic<bool>* cancelled, Error& error)
        {
            error = {};
            fs::path source;
            fs::path destination;
            if (!file_detail::utf8_to_path(source_utf8, source, error) || !file_detail::utf8_to_path(destination_utf8, destination, error))
            {
                return false;
            }
            std::error_code ec;
            const fs::file_status source_status = fs::symlink_status(source, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not stat source path");
                return false;
            }
            if (!fs::exists(source_status))
            {
                error = Error{ "not_found", "source path does not exist" };
                return false;
            }
            const bool destination_exists = fs::exists(destination, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not stat destination path");
                return false;
            }
            if (fs::is_directory(source_status))
            {
                if (!recursive)
                {
                    error = Error{ "is_directory", "source is a directory; set recursive = true" };
                    return false;
                }
                if (destination_exists)
                {
                    if (!overwrite)
                    {
                        error = Error{ "already_exists", "destination path exists" };
                        return false;
                    }
                    fs::remove_all(destination, ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not replace destination directory");
                        return false;
                    }
                }
                if (create_parents && !ensure_parent_directories(destination, error))
                {
                    return false;
                }
                fs::create_directory(destination, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not create destination directory");
                    return false;
                }
                fs::recursive_directory_iterator iterator(source, fs::directory_options::none, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not read source directory");
                    return false;
                }
                const fs::recursive_directory_iterator end;
                while (iterator != end)
                {
                    if (cancelled != nullptr && cancelled->load(std::memory_order_acquire))
                    {
                        error = Error{ "cancelled", "operation cancelled" };
                        return false;
                    }
                    const fs::path entry_path = iterator->path();
                    const fs::path relative = entry_path.lexically_relative(source);
                    const fs::path target = destination / relative;
                    const fs::file_status entry_status = iterator->symlink_status(ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not stat source entry");
                        return false;
                    }
                    if (fs::is_directory(entry_status))
                    {
                        fs::create_directory(target, ec);
                        if (ec)
                        {
                            error = file_detail::error_from_code(ec, "could not create destination directory");
                            return false;
                        }
                    }
                    else if (fs::is_symlink(entry_status))
                    {
                        if (fs::exists(target, ec))
                        {
                            fs::remove(target, ec);
                        }
                        fs::copy_symlink(entry_path, target, ec);
                        if (ec)
                        {
                            error = file_detail::error_from_code(ec, "could not copy symbolic link");
                            return false;
                        }
                    }
                    else
                    {
                        fs::copy_file(entry_path, target, fs::copy_options::overwrite_existing, ec);
                        if (ec)
                        {
                            error = file_detail::error_from_code(ec, "could not copy file");
                            return false;
                        }
                    }
                    iterator.increment(ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not read source directory");
                        return false;
                    }
                }
                return true;
            }

            if (destination_exists)
            {
                if (fs::is_directory(destination, ec))
                {
                    error = Error{ "is_directory", "destination is a directory" };
                    return false;
                }
                if (!overwrite)
                {
                    error = Error{ "already_exists", "destination path exists" };
                    return false;
                }
            }
            if (create_parents && !ensure_parent_directories(destination, error))
            {
                return false;
            }
            if (fs::is_symlink(source_status))
            {
                if (destination_exists)
                {
                    fs::remove(destination, ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not replace destination path");
                        return false;
                    }
                }
                fs::copy_symlink(source, destination, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not copy symbolic link");
                    return false;
                }
                return true;
            }
            const fs::copy_options copy_options = overwrite ? fs::copy_options::overwrite_existing : fs::copy_options::none;
            fs::copy_file(source, destination, copy_options, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not copy file");
                return false;
            }
            return true;
        }

        bool truncate_impl(const std::string& path_utf8, std::uint64_t length, Error& error)
        {
            error = {};
            fs::path path;
            if (!file_detail::utf8_to_path(path_utf8, path, error))
            {
                return false;
            }
            std::error_code ec;
            fs::resize_file(path, length, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not truncate file");
                return false;
            }
            return true;
        }

        bool temp_path_impl(const std::string& directory_utf8, bool directory, std::string& out, Error& error)
        {
            error = {};
            fs::path base;
            if (directory_utf8.empty())
            {
                std::error_code ec;
                base = fs::temp_directory_path(ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not locate the temporary directory");
                    return false;
                }
            }
            else
            {
                if (!file_detail::utf8_to_path(directory_utf8, base, error))
                {
                    return false;
                }
                std::error_code ec;
                const fs::file_status status = fs::status(base, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not stat temporary directory");
                    return false;
                }
                if (!fs::is_directory(status))
                {
                    error = Error{ "not_directory", "temporary directory is not a directory" };
                    return false;
                }
            }
            for (int attempt = 0; attempt < 32; ++attempt)
            {
                std::error_code ec;
                const fs::path candidate = base / ("halite-" + unique_token());
                if (directory)
                {
                    const bool created = fs::create_directory(candidate, ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not create temporary directory");
                        return false;
                    }
                    if (!created)
                    {
                        continue;
                    }
                }
                else
                {
                    const bool exists = fs::exists(candidate, ec);
                    if (ec)
                    {
                        error = file_detail::error_from_code(ec, "could not check temporary path");
                        return false;
                    }
                    if (exists)
                    {
                        continue;
                    }
                    file_detail::File file;
                    if (!file_detail::File::open(file_detail::path_to_utf8(candidate), true, true, file, error))
                    {
                        return false;
                    }
                    file.close();
                }
                const fs::path absolute = fs::absolute(candidate, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not resolve temporary path");
                    return false;
                }
                out = file_detail::path_to_utf8(absolute);
                return true;
            }
            error = Error{ "io_error", "could not allocate a temporary name" };
            return false;
        }

        using PushFn = std::function<int(lua_State*)>;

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
                lua_pushlstring(L, value->data(), value->size());
                return 1;
            };
        }

        void push_stat_table(lua_State* L, const StatResult& stat)
        {
            lua_createtable(L, 0, 7);
            lua_pushlstring(L, stat.type.data(), stat.type.size());
            lua_setfield(L, -2, "type");
            lua_util::push_lua_unsigned(L, stat.size);
            lua_setfield(L, -2, "size");
            lua_pushnumber(L, static_cast<lua_Number>(stat.mtime));
            lua_setfield(L, -2, "mtime");
            lua_pushnumber(L, static_cast<lua_Number>(stat.atime));
            lua_setfield(L, -2, "atime");
            lua_pushnumber(L, static_cast<lua_Number>(stat.ctime));
            lua_setfield(L, -2, "ctime");
            lua_util::push_lua_unsigned(L, stat.mode);
            lua_setfield(L, -2, "mode");
            lua_pushboolean(L, stat.read_only ? 1 : 0);
            lua_setfield(L, -2, "read_only");
        }

        PushFn make_stat_push(const std::shared_ptr<StatResult>& value)
        {
            return [value](lua_State* L) -> int {
                push_stat_table(L, *value);
                return 1;
            };
        }

        PushFn make_list_push(const std::shared_ptr<std::vector<ListEntry>>& value, bool details)
        {
            return [value, details](lua_State* L) -> int {
                lua_createtable(L, static_cast<int>(value->size()), 0);
                for (std::size_t i = 0; i < value->size(); ++i)
                {
                    const ListEntry& entry = (*value)[i];
                    if (!details)
                    {
                        lua_pushlstring(L, entry.path.data(), entry.path.size());
                    }
                    else
                    {
                        lua_createtable(L, 0, 7);
                        lua_pushlstring(L, entry.name.data(), entry.name.size());
                        lua_setfield(L, -2, "name");
                        lua_pushlstring(L, entry.path.data(), entry.path.size());
                        lua_setfield(L, -2, "path");
                        lua_pushlstring(L, entry.type.data(), entry.type.size());
                        lua_setfield(L, -2, "type");
                        lua_util::push_lua_unsigned(L, entry.size);
                        lua_setfield(L, -2, "size");
                        lua_pushnumber(L, static_cast<lua_Number>(entry.mtime));
                        lua_setfield(L, -2, "mtime");
                        lua_util::push_lua_unsigned(L, entry.mode);
                        lua_setfield(L, -2, "mode");
                        lua_pushboolean(L, entry.read_only ? 1 : 0);
                        lua_setfield(L, -2, "read_only");
                    }
                    lua_rawseti(L, -2, static_cast<int>(i + 1));
                }
                return 1;
            };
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

        int fs_read(lua_State* L)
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
            long long max_bytes = k_default_max_read_bytes;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "max_bytes", k_default_max_read_bytes, 0, 9007199254740992LL, max_bytes, present, message))
            {
                return fail_options(L, options, message);
            }
            const std::uint64_t limit = static_cast<std::uint64_t>(max_bytes);
            std::shared_ptr<std::string> result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, limit, result](OperationState& state) {
                    Error error;
                    if (!read_file_impl(path, limit, *result, error))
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
            if (!read_file_impl(path, limit, *result, error))
            {
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int fs_write_common(lua_State* L, bool force_append, bool allow_append_option)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return fs_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                return fs_fail(L, "invalid_argument", "data must be a string");
            }
            std::size_t data_length = 0;
            const char* data_text = lua_tolstring(L, 2, &data_length);
            std::shared_ptr<std::string> data = std::make_shared<std::string>(data_text != nullptr ? data_text : "", data_length);
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            WriteOptions write_options;
            write_options.append = force_append;
            bool append_flag = false;
            if (!lua_util::option_bool(L, 3, "append", force_append, append_flag, message))
            {
                return fail_options(L, options, message);
            }
            if (allow_append_option)
            {
                write_options.append = append_flag;
            }
            if (!lua_util::option_bool(L, 3, "atomic", false, write_options.atomic, message)
                || !lua_util::option_bool(L, 3, "create_parents", false, write_options.create_parents, message)
                || !lua_util::option_bool(L, 3, "sync", false, write_options.sync, message))
            {
                return fail_options(L, options, message);
            }
            if (write_options.append && write_options.atomic)
            {
                return fail_options(L, options, "append and atomic cannot be combined");
            }
            std::shared_ptr<bool> ok = std::make_shared<bool>(false);
            PushFn push = make_bool_push(ok);
            if (options.async)
            {
                Runtime::Job job = [path, data, write_options, ok](OperationState& state) {
                    Error error;
                    if (!write_file_impl(path, *data, write_options, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *ok = true;
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            if (!write_file_impl(path, *data, write_options, nullptr, error))
            {
                return fs_fail_sync(L, error);
            }
            *ok = true;
            return push(L);
        }

        int fs_write(lua_State* L)
        {
            return fs_write_common(L, false, true);
        }

        int fs_append(lua_State* L)
        {
            return fs_write_common(L, true, false);
        }

        int fs_exists(lua_State* L)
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
            auto check = [](const std::string& path_utf8, Error& error) -> bool {
                fs::path native;
                if (!file_detail::utf8_to_path(path_utf8, native, error))
                {
                    return false;
                }
                std::error_code ec;
                const bool exists = fs::exists(native, ec);
                if (ec)
                {
                    error = file_detail::error_from_code(ec, "could not check path");
                    return false;
                }
                return exists;
            };
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, check, result](OperationState& state) {
                    Error error;
                    bool ok = false;
                    try
                    {
                        ok = check(path, error);
                    }
                    catch (const std::exception& exception)
                    {
                        error = Error{ "internal", exception.what() };
                        ok = false;
                    }
                    if (!error.ok())
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = ok;
                        operation_succeed(state);
                    }
                };
                return start_async(L, options, std::move(job), std::move(push));
            }
            Error error;
            const bool exists = check(path, error);
            if (!error.ok())
            {
                return fs_fail_sync(L, error);
            }
            *result = exists;
            return push(L);
        }

        int fs_stat(lua_State* L)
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
            bool follow_symlinks = true;
            if (!lua_util::option_bool(L, 2, "follow_symlinks", true, follow_symlinks, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<StatResult> result = std::make_shared<StatResult>();
            PushFn push = make_stat_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, follow_symlinks, result](OperationState& state) {
                    Error error;
                    fs::path native;
                    if (!file_detail::utf8_to_path(path, native, error) || !platform_stat(native, follow_symlinks, *result, error))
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
            fs::path native;
            if (!file_detail::utf8_to_path(path, native, error) || !platform_stat(native, follow_symlinks, *result, error))
            {
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int fs_list(lua_State* L)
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
            bool recursive = false;
            bool details = false;
            if (!lua_util::option_bool(L, 2, "recursive", false, recursive, message)
                || !lua_util::option_bool(L, 2, "details", false, details, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<std::vector<ListEntry>> result = std::make_shared<std::vector<ListEntry>>();
            PushFn push = make_list_push(result, details);
            if (options.async)
            {
                Runtime::Job job = [path, recursive, details, result](OperationState& state) {
                    Error error;
                    if (!list_path_impl(path, recursive, details, *result, error))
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
            if (!list_path_impl(path, recursive, details, *result, error))
            {
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        int fs_mkdir(lua_State* L)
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
            bool parents = false;
            if (!lua_util::option_bool(L, 2, "parents", false, parents, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, parents, result](OperationState& state) {
                    Error error;
                    if (!mkdir_impl(path, parents, error))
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
            if (!mkdir_impl(path, parents, error))
            {
                return fs_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_remove(lua_State* L)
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
            bool recursive = false;
            bool missing_ok = false;
            if (!lua_util::option_bool(L, 2, "recursive", false, recursive, message)
                || !lua_util::option_bool(L, 2, "missing_ok", false, missing_ok, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, recursive, missing_ok, result](OperationState& state) {
                    Error error;
                    if (!remove_impl(path, recursive, missing_ok, error))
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
            if (!remove_impl(path, recursive, missing_ok, error))
            {
                return fs_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_rename(lua_State* L)
        {
            std::string old_path;
            std::string new_path;
            if (!read_path_arg(L, 1, old_path) || !read_path_arg(L, 2, new_path))
            {
                return fs_fail(L, "invalid_argument", "old and new paths must be non-empty strings");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            bool overwrite = false;
            if (!lua_util::option_bool(L, 3, "overwrite", false, overwrite, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [old_path, new_path, overwrite, result](OperationState& state) {
                    Error error;
                    if (!rename_impl(old_path, new_path, overwrite, error))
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
            if (!rename_impl(old_path, new_path, overwrite, error))
            {
                return fs_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_copy(lua_State* L)
        {
            std::string source;
            std::string destination;
            if (!read_path_arg(L, 1, source) || !read_path_arg(L, 2, destination))
            {
                return fs_fail(L, "invalid_argument", "source and destination paths must be non-empty strings");
            }
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            bool overwrite = false;
            bool recursive = false;
            bool create_parents = false;
            if (!lua_util::option_bool(L, 3, "overwrite", false, overwrite, message)
                || !lua_util::option_bool(L, 3, "recursive", false, recursive, message)
                || !lua_util::option_bool(L, 3, "create_parents", false, create_parents, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [source, destination, overwrite, recursive, create_parents, result](OperationState& state) {
                    Error error;
                    if (!copy_impl(source, destination, overwrite, recursive, create_parents, &state.cancelled, error))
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
            if (!copy_impl(source, destination, overwrite, recursive, create_parents, nullptr, error))
            {
                return fs_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_truncate(lua_State* L)
        {
            std::string path;
            if (!read_path_arg(L, 1, path))
            {
                return fs_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            long long length = 0;
            if (!lua_util::lua_to_int64(L, 2, length) || length < 0)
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
            const std::uint64_t target = static_cast<std::uint64_t>(length);
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (options.async)
            {
                Runtime::Job job = [path, target, result](OperationState& state) {
                    Error error;
                    if (!truncate_impl(path, target, error))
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
            if (!truncate_impl(path, target, error))
            {
                return fs_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int fs_temp(lua_State* L)
        {
            OpOptions options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 1, options, code, message))
            {
                return fs_fail(L, code, message);
            }
            bool directory = false;
            std::string dir;
            bool present = false;
            if (!lua_util::option_bool(L, 1, "directory", false, directory, message) || !lua_util::option_string(L, 1, "dir", dir, present, message))
            {
                return fail_options(L, options, message);
            }
            std::shared_ptr<std::string> result = std::make_shared<std::string>();
            PushFn push = make_string_push(result);
            if (options.async)
            {
                Runtime::Job job = [dir, directory, result](OperationState& state) {
                    Error error;
                    if (!temp_path_impl(dir, directory, *result, error))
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
            if (!temp_path_impl(dir, directory, *result, error))
            {
                return fs_fail_sync(L, error);
            }
            return push(L);
        }

        std::string sanitize_segment(const std::string& segment)
        {
            std::string result;
            result.reserve(segment.size());
            for (unsigned char byte : segment)
            {
                const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '.'
                    || byte == '_' || byte == '-';
                result.push_back(allowed ? static_cast<char>(byte) : '_');
            }
            std::size_t end = result.size();
            while (end > 0 && result[end - 1] == '.')
            {
                result[end - 1] = '_';
                --end;
            }
            const std::size_t dot = result.find('.');
            const std::string stem = dot == std::string::npos ? result : result.substr(0, dot);
            std::string upper = stem;
            for (char& character : upper)
            {
                if (character >= 'a' && character <= 'z')
                {
                    character = static_cast<char>(character - 'a' + 'A');
                }
            }
            bool reserved = upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL";
            if (!reserved && upper.size() == 4 && (upper.compare(0, 3, "COM") == 0 || upper.compare(0, 3, "LPT") == 0) && upper[3] >= '1'
                && upper[3] <= '9')
            {
                reserved = true;
            }
            if (reserved)
            {
                if (dot == std::string::npos)
                {
                    result.push_back('_');
                }
                else
                {
                    result.insert(dot, 1, '_');
                }
            }
            return result;
        }

        bool lexical_canonical_path(const std::string& value, fs::path& out, Error& error)
        {
            error = {};
            if (value.empty())
            {
                error = Error{ "invalid_argument", "path must be a non-empty string" };
                return false;
            }
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return false;
            }
            std::error_code ec;
            fs::path absolute = fs::absolute(path, ec);
            if (ec)
            {
                error = file_detail::error_from_code(ec, "could not resolve absolute path");
                return false;
            }
            out = absolute.lexically_normal();
            while (!out.has_filename() && out.has_parent_path() && out != out.root_path())
            {
                out = out.parent_path();
            }
            return true;
        }

        bool path_component_equal(const fs::path& left, const fs::path& right)
        {
#if defined(_WIN32)
            const std::wstring& left_text = left.native();
            const std::wstring& right_text = right.native();
            return CompareStringOrdinal(
                       left_text.data(), static_cast<int>(left_text.size()), right_text.data(), static_cast<int>(right_text.size()), TRUE)
                == CSTR_EQUAL;
#else
            return left.native() == right.native();
#endif
        }

        bool path_is_within(const fs::path& root, const fs::path& candidate)
        {
            auto root_it = root.begin();
            auto candidate_it = candidate.begin();
            for (; root_it != root.end(); ++root_it, ++candidate_it)
            {
                if (candidate_it == candidate.end())
                {
                    return false;
                }
                if (!path_component_equal(*root_it, *candidate_it))
                {
                    return false;
                }
            }
            return true;
        }

        int path_sanitize(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            std::string result;
            bool first = true;
            std::size_t start = 0;
            while (start <= value.size())
            {
                const std::size_t slash = value.find('/', start);
                const std::size_t end = slash == std::string::npos ? value.size() : slash;
                if (end > start)
                {
                    if (!first)
                    {
                        result.push_back('/');
                    }
                    result.append(sanitize_segment(value.substr(start, end - start)));
                    first = false;
                }
                if (slash == std::string::npos)
                {
                    break;
                }
                start = slash + 1;
            }
            if (result.empty())
            {
                result = "_";
            }
            lua_pushlstring(L, result.data(), result.size());
            return 1;
        }

        int path_canonical(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            fs::path canonical;
            Error error;
            if (!lexical_canonical_path(value, canonical, error))
            {
                return fs_fail_error(L, error);
            }
            const std::string text = file_detail::path_to_utf8(canonical);
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_within(lua_State* L)
        {
            std::string root_text;
            std::string path_text;
            if (!get_string_arg(L, 1, root_text) || root_text.empty() || !get_string_arg(L, 2, path_text) || path_text.empty())
            {
                return fs_error(L, "invalid_argument", "root and path must be non-empty strings");
            }
            fs::path root_path;
            fs::path candidate_path;
            Error error;
            if (!lexical_canonical_path(root_text, root_path, error) || !lexical_canonical_path(path_text, candidate_path, error))
            {
                return fs_fail_error(L, error);
            }
            lua_pushboolean(L, path_is_within(root_path, candidate_path) ? 1 : 0);
            return 1;
        }

        int path_join(lua_State* L)
        {
            fs::path result;
            bool first = true;
            const int count = lua_gettop(L);
            for (int i = 1; i <= count; ++i)
            {
                std::string part;
                if (!get_string_arg(L, i, part))
                {
                    return fs_error(L, "invalid_argument", "path segments must be strings");
                }
                if (part.empty())
                {
                    continue;
                }
                Error error;
                fs::path piece;
                if (!file_detail::utf8_to_path(part, piece, error))
                {
                    return fs_fail_error(L, error);
                }
                if (first)
                {
                    result = piece;
                    first = false;
                }
                else
                {
                    result /= piece;
                }
            }
            const std::string text = file_detail::path_to_utf8(result.lexically_normal());
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_normalize(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            const std::string text = file_detail::path_to_utf8(path.lexically_normal());
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_absolute(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            std::error_code ec;
            const fs::path absolute = fs::absolute(path, ec);
            if (ec)
            {
                return fs_fail_error(L, file_detail::error_from_code(ec, "could not resolve absolute path"));
            }
            const std::string text = file_detail::path_to_utf8(absolute);
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_is_absolute(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            lua_pushboolean(L, path.is_absolute() ? 1 : 0);
            return 1;
        }

        int path_dirname(lua_State* L)
        {
            std::string value;
            if (!read_path_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a non-empty string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            fs::path parent = path.parent_path();
            if (parent.empty())
            {
                parent = ".";
            }
            const std::string text = file_detail::path_to_utf8(parent);
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_basename(lua_State* L)
        {
            std::string value;
            if (!read_path_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a non-empty string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            const std::string text = file_detail::path_to_utf8(path.filename());
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        int path_extension(lua_State* L)
        {
            std::string value;
            if (!get_string_arg(L, 1, value))
            {
                return fs_error(L, "invalid_argument", "path must be a string");
            }
            Error error;
            fs::path path;
            if (!file_detail::utf8_to_path(value, path, error))
            {
                return fs_fail_error(L, error);
            }
            const std::string text = file_detail::path_to_utf8(path.extension());
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }
    } // namespace

    void fs_push_module(lua_State* L)
    {
        lua_createtable(L, 0, 20);
        lua_pushcclosure(L, &fs_read, 0);
        lua_setfield(L, -2, "read");
        lua_pushcclosure(L, &fs_write, 0);
        lua_setfield(L, -2, "write");
        lua_pushcclosure(L, &fs_append, 0);
        lua_setfield(L, -2, "append");
        lua_pushcclosure(L, &fs_exists, 0);
        lua_setfield(L, -2, "exists");
        lua_pushcclosure(L, &fs_stat, 0);
        lua_setfield(L, -2, "stat");
        lua_pushcclosure(L, &fs_list, 0);
        lua_setfield(L, -2, "list");
        lua_pushcclosure(L, &fs_mkdir, 0);
        lua_setfield(L, -2, "mkdir");
        lua_pushcclosure(L, &fs_remove, 0);
        lua_setfield(L, -2, "remove");
        lua_pushcclosure(L, &fs_rename, 0);
        lua_setfield(L, -2, "rename");
        lua_pushcclosure(L, &fs_copy, 0);
        lua_setfield(L, -2, "copy");
        lua_pushcclosure(L, &fs_truncate, 0);
        lua_setfield(L, -2, "truncate");
        lua_pushcclosure(L, &fs_temp, 0);
        lua_setfield(L, -2, "temp");

        lua_createtable(L, 0, 10);
        lua_pushcclosure(L, &path_join, 0);
        lua_setfield(L, -2, "join");
        lua_pushcclosure(L, &path_normalize, 0);
        lua_setfield(L, -2, "normalize");
        lua_pushcclosure(L, &path_absolute, 0);
        lua_setfield(L, -2, "absolute");
        lua_pushcclosure(L, &path_canonical, 0);
        lua_setfield(L, -2, "canonical");
        lua_pushcclosure(L, &path_sanitize, 0);
        lua_setfield(L, -2, "sanitize");
        lua_pushcclosure(L, &path_within, 0);
        lua_setfield(L, -2, "within");
        lua_pushcclosure(L, &path_is_absolute, 0);
        lua_setfield(L, -2, "is_absolute");
        lua_pushcclosure(L, &path_dirname, 0);
        lua_setfield(L, -2, "dirname");
        lua_pushcclosure(L, &path_basename, 0);
        lua_setfield(L, -2, "basename");
        lua_pushcclosure(L, &path_extension, 0);
        lua_setfield(L, -2, "extension");
        lua_setfield(L, -2, "path");
        fs_push_metadata(L);
        fs_push_stream(L);
    }
} // namespace halite
