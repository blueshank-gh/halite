#include "halite_file.hpp"

#include <cerrno>
#include <cstdio>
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
    #include <fcntl.h>
    #include <sys/file.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace halite::file_detail
{
    namespace
    {
        Error make_error(const char* code, const std::string& message)
        {
            return Error{ code, message.empty() ? std::string("i/o error") : message };
        }

        Error classify(std::error_code ec, const std::string& fallback_message)
        {
            if (!ec)
            {
                return make_error("io_error", fallback_message);
            }
            const std::error_condition condition = ec.default_error_condition();
            std::string code = "io_error";
            if (condition == std::errc::no_such_file_or_directory)
            {
                code = "not_found";
            }
            else if (condition == std::errc::file_exists)
            {
                code = "already_exists";
            }
            else if (condition == std::errc::permission_denied || condition == std::errc::operation_not_permitted)
            {
                code = "permission_denied";
            }
            else if (condition == std::errc::directory_not_empty)
            {
                code = "directory_not_empty";
            }
            else if (condition == std::errc::is_a_directory)
            {
                code = "is_directory";
            }
            else if (condition == std::errc::not_a_directory)
            {
                code = "not_directory";
            }
            else if (condition == std::errc::file_too_large)
            {
                code = "too_large";
            }
            else if (condition == std::errc::no_space_on_device)
            {
                code = "no_space";
            }
            else if (condition == std::errc::too_many_files_open)
            {
                code = "too_many_open";
            }
            else if (condition == std::errc::filename_too_long)
            {
                code = "name_too_long";
            }
            else if (condition == std::errc::invalid_argument)
            {
                code = "invalid_argument";
            }
            else if (condition == std::errc::read_only_file_system)
            {
                code = "read_only";
            }
            std::string message = ec.message();
            if (message.empty())
            {
                message = fallback_message;
            }
            return Error{ code, message };
        }

#if defined(_WIN32)
        constexpr std::uint64_t k_unix_epoch_filetime = 116444736000000000ULL;

        bool seek_handle(HANDLE handle, std::uint64_t offset)
        {
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(offset);
            return SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) != 0;
        }
#endif
    } // namespace

    bool utf8_to_path(const std::string& utf8, std::filesystem::path& out, Error& error)
    {
        error = {};
        if (utf8.find('\0') != std::string::npos)
        {
            error = make_error("invalid_argument", "path contains a null byte");
            return false;
        }
        if (utf8.empty())
        {
            out.clear();
            return true;
        }
#if defined(_WIN32)
        const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (needed <= 0)
        {
            error = make_error("invalid_argument", "path is not valid UTF-8");
            return false;
        }
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed) <= 0)
        {
            error = make_error("invalid_argument", "path is not valid UTF-8");
            return false;
        }
        out = std::filesystem::path(std::move(wide));
#else
        out = std::filesystem::path(utf8);
#endif
        return true;
    }

    std::string path_to_utf8(const std::filesystem::path& path)
    {
#if defined(_WIN32)
        const std::wstring& wide = path.native();
        if (wide.empty())
        {
            return std::string();
        }
        const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        if (needed <= 0)
        {
            return std::string();
        }
        std::string result(static_cast<std::size_t>(needed), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), result.data(), needed, nullptr, nullptr) <= 0)
        {
            return std::string();
        }
        return result;
#else
        return path.native();
#endif
    }

    Error error_from_code(const std::error_code& ec, const std::string& fallback_message)
    {
        return classify(ec, fallback_message);
    }

    Error error_from_errno(int value, const std::string& fallback_message)
    {
        return classify(std::error_code(value, std::generic_category()), fallback_message);
    }

    Error error_from_win32(unsigned long value, const std::string& fallback_message)
    {
#if defined(_WIN32)
        return classify(std::error_code(static_cast<int>(value), std::system_category()), fallback_message);
#else
        (void)value;
        return make_error("io_error", fallback_message);
#endif
    }

    bool replace_file(const std::string& source_utf8, const std::string& target_utf8, Error& error)
    {
        error = {};
        std::filesystem::path source;
        std::filesystem::path target;
        if (!utf8_to_path(source_utf8, source, error) || !utf8_to_path(target_utf8, target, error))
        {
            return false;
        }
#if defined(_WIN32)
        if (!MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            error = error_from_win32(GetLastError(), "could not replace file");
            return false;
        }
#else
        if (std::rename(source.c_str(), target.c_str()) != 0)
        {
            error = error_from_errno(errno, "could not replace file");
            return false;
        }
#endif
        return true;
    }

    File::~File()
    {
        close();
    }

    File::File(File&& other) noexcept
    {
#if defined(_WIN32)
        handle_ = other.handle_;
        other.handle_ = nullptr;
#else
        fd_ = other.fd_;
        other.fd_ = -1;
#endif
        size_ = other.size_;
        other.size_ = 0;
    }

    File& File::operator=(File&& other) noexcept
    {
        if (this != &other)
        {
            close();
#if defined(_WIN32)
            handle_ = other.handle_;
            other.handle_ = nullptr;
#else
            fd_ = other.fd_;
            other.fd_ = -1;
#endif
            size_ = other.size_;
            other.size_ = 0;
        }
        return *this;
    }

    bool File::open(const std::string& utf8_path, bool write, bool create, File& out, Error& error)
    {
        error = {};
        out.close();
        std::filesystem::path path;
        if (!utf8_to_path(utf8_path, path, error))
        {
            return false;
        }
#if defined(_WIN32)
        const DWORD access = write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
        const DWORD disposition = create ? (write ? OPEN_ALWAYS : OPEN_EXISTING) : OPEN_EXISTING;
        HANDLE handle = CreateFileW(
            path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            error = error_from_win32(GetLastError(), "could not open file");
            return false;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0)
        {
            error = error_from_win32(GetLastError(), "could not read file size");
            CloseHandle(handle);
            return false;
        }
        out.handle_ = handle;
        out.size_ = static_cast<std::uint64_t>(size.QuadPart);
#else
        int flags = write ? O_RDWR : O_RDONLY;
        if (create && write)
        {
            flags |= O_CREAT;
        }
        int fd = -1;
        do
        {
            fd = ::open(path.c_str(), flags, 0644);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0)
        {
            error = error_from_errno(errno, "could not open file");
            return false;
        }
        struct stat info{};
        if (fstat(fd, &info) != 0)
        {
            error = error_from_errno(errno, "could not read file size");
            ::close(fd);
            return false;
        }
        out.fd_ = fd;
        out.size_ = info.st_size > 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
#endif
        return true;
    }

    bool File::is_open() const
    {
#if defined(_WIN32)
        return handle_ != nullptr;
#else
        return fd_ >= 0;
#endif
    }

    bool File::close()
    {
        bool was_open = is_open();
#if defined(_WIN32)
        if (handle_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
#else
        if (fd_ >= 0)
        {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        size_ = 0;
        return was_open;
    }

    bool File::read_at(std::uint64_t offset, void* data, std::size_t size, std::size_t& read_bytes, Error& error) const
    {
        error = {};
        read_bytes = 0;
        if (!is_open())
        {
            error = make_error("closed", "file is closed");
            return false;
        }
        if (size == 0)
        {
            return true;
        }
        if (data == nullptr)
        {
            error = make_error("invalid_argument", "read buffer is null");
            return false;
        }
        if (offset > size_ || size > size_ - offset)
        {
            return true;
        }
#if defined(_WIN32)
        HANDLE handle = static_cast<HANDLE>(handle_);
        if (!seek_handle(handle, offset))
        {
            error = error_from_win32(GetLastError(), "could not seek file");
            return false;
        }
        char* cursor = static_cast<char*>(data);
        std::size_t remaining = size;
        while (remaining > 0)
        {
            const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
            DWORD got = 0;
            if (!ReadFile(handle, cursor, chunk, &got, nullptr))
            {
                error = error_from_win32(GetLastError(), "could not read file");
                return false;
            }
            if (got == 0)
            {
                break;
            }
            cursor += got;
            remaining -= got;
            read_bytes += got;
        }
#else
        char* cursor = static_cast<char*>(data);
        std::size_t remaining = size;
        std::uint64_t position = offset;
        while (remaining > 0)
        {
            const ssize_t got = pread(fd_, cursor, remaining, static_cast<off_t>(position));
            if (got < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                error = error_from_errno(errno, "could not read file");
                return false;
            }
            if (got == 0)
            {
                break;
            }
            cursor += got;
            remaining -= static_cast<std::size_t>(got);
            read_bytes += static_cast<std::size_t>(got);
            position += static_cast<std::uint64_t>(got);
        }
#endif
        return true;
    }

    bool File::write_at(std::uint64_t offset, const void* data, std::size_t size, Error& error)
    {
        error = {};
        if (!is_open())
        {
            error = make_error("closed", "file is closed");
            return false;
        }
        if (size == 0)
        {
            return true;
        }
        if (data == nullptr)
        {
            error = make_error("invalid_argument", "write buffer is null");
            return false;
        }
#if defined(_WIN32)
        HANDLE handle = static_cast<HANDLE>(handle_);
        if (!seek_handle(handle, offset))
        {
            error = error_from_win32(GetLastError(), "could not seek file");
            return false;
        }
        const char* cursor = static_cast<const char*>(data);
        std::size_t remaining = size;
        while (remaining > 0)
        {
            const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
            DWORD wrote = 0;
            if (!WriteFile(handle, cursor, chunk, &wrote, nullptr))
            {
                error = error_from_win32(GetLastError(), "could not write file");
                return false;
            }
            if (wrote == 0)
            {
                error = make_error("io_error", "could not write file");
                return false;
            }
            cursor += wrote;
            remaining -= wrote;
        }
#else
        const char* cursor = static_cast<const char*>(data);
        std::size_t remaining = size;
        std::uint64_t position = offset;
        while (remaining > 0)
        {
            const ssize_t wrote = pwrite(fd_, cursor, remaining, static_cast<off_t>(position));
            if (wrote < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                error = error_from_errno(errno, "could not write file");
                return false;
            }
            if (wrote == 0)
            {
                error = make_error("io_error", "could not write file");
                return false;
            }
            cursor += wrote;
            remaining -= static_cast<std::size_t>(wrote);
            position += static_cast<std::uint64_t>(wrote);
        }
#endif
        if (offset + size > size_)
        {
            size_ = offset + size;
        }
        return true;
    }

    bool File::append(const void* data, std::size_t size, Error& error)
    {
        return write_at(size_, data, size, error);
    }

    bool File::truncate(std::uint64_t size, Error& error)
    {
        error = {};
        if (!is_open())
        {
            error = make_error("closed", "file is closed");
            return false;
        }
#if defined(_WIN32)
        HANDLE handle = static_cast<HANDLE>(handle_);
        if (!seek_handle(handle, size))
        {
            error = error_from_win32(GetLastError(), "could not seek file");
            return false;
        }
        if (!SetEndOfFile(handle))
        {
            error = error_from_win32(GetLastError(), "could not truncate file");
            return false;
        }
#else
        if (ftruncate(fd_, static_cast<off_t>(size)) != 0)
        {
            error = error_from_errno(errno, "could not truncate file");
            return false;
        }
#endif
        size_ = size;
        return true;
    }

    bool File::sync(Error& error)
    {
        error = {};
        if (!is_open())
        {
            error = make_error("closed", "file is closed");
            return false;
        }
#if defined(_WIN32)
        if (!FlushFileBuffers(static_cast<HANDLE>(handle_)))
        {
            error = error_from_win32(GetLastError(), "could not sync file");
            return false;
        }
#else
        if (fsync(fd_) != 0)
        {
            error = error_from_errno(errno, "could not sync file");
            return false;
        }
#endif
        return true;
    }

    std::uint64_t File::size() const
    {
        return size_;
    }

    FileLock::~FileLock()
    {
        release();
    }

    bool FileLock::acquire(const std::string& utf8_path, Error& error)
    {
        error = {};
        release();
        std::filesystem::path path;
        if (!utf8_to_path(utf8_path, path, error))
        {
            return false;
        }
#if defined(_WIN32)
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            const DWORD value = GetLastError();
            if (value == ERROR_SHARING_VIOLATION || value == ERROR_LOCK_VIOLATION)
            {
                error = make_error("busy", "store is already open");
            }
            else
            {
                error = error_from_win32(value, "could not acquire store lock");
            }
            return false;
        }
        handle_ = handle;
#else
        int fd = -1;
        do
        {
            fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0)
        {
            error = error_from_errno(errno, "could not open store lock");
            return false;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0)
        {
            if (errno == EWOULDBLOCK || errno == EAGAIN)
            {
                error = make_error("busy", "store is already open");
            }
            else
            {
                error = error_from_errno(errno, "could not acquire store lock");
            }
            ::close(fd);
            return false;
        }
        fd_ = fd;
#endif
        return true;
    }

    void FileLock::release()
    {
#if defined(_WIN32)
        if (handle_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
#else
        if (fd_ >= 0)
        {
            flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    bool FileLock::held() const
    {
#if defined(_WIN32)
        return handle_ != nullptr;
#else
        return fd_ >= 0;
#endif
    }
} // namespace halite::file_detail
