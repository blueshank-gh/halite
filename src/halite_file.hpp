#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace halite::file_detail
{
    struct Error
    {
        std::string code;
        std::string message;

        bool ok() const
        {
            return code.empty();
        }
    };

    bool utf8_to_path(const std::string& utf8, std::filesystem::path& out, Error& error);
    std::string path_to_utf8(const std::filesystem::path& path);
    Error error_from_code(const std::error_code& ec, const std::string& fallback_message);
    Error error_from_errno(int value, const std::string& fallback_message);
    Error error_from_win32(unsigned long value, const std::string& fallback_message);
    bool replace_file(const std::string& source_utf8, const std::string& target_utf8, Error& error);

    class File
    {
    public:
        File() = default;
        ~File();

        File(const File&) = delete;
        File& operator=(const File&) = delete;
        File(File&& other) noexcept;
        File& operator=(File&& other) noexcept;

        static bool open(const std::string& utf8_path, bool write, bool create, File& out, Error& error);

        bool is_open() const;
        bool close();
        bool read_at(std::uint64_t offset, void* data, std::size_t size, std::size_t& read_bytes, Error& error) const;
        bool write_at(std::uint64_t offset, const void* data, std::size_t size, Error& error);
        bool append(const void* data, std::size_t size, Error& error);
        bool truncate(std::uint64_t size, Error& error);
        bool sync(Error& error);
        std::uint64_t size() const;

    private:
#if defined(_WIN32)
        void* handle_ = nullptr;
#else
        int fd_ = -1;
#endif
        std::uint64_t size_ = 0;
    };

    class FileLock
    {
    public:
        FileLock() = default;
        ~FileLock();

        FileLock(const FileLock&) = delete;
        FileLock& operator=(const FileLock&) = delete;

        bool acquire(const std::string& utf8_path, Error& error);
        void release();
        bool held() const;

    private:
#if defined(_WIN32)
        void* handle_ = nullptr;
#else
        int fd_ = -1;
#endif
    };
} // namespace halite::file_detail
