#include "halite_kv.hpp"

#include "halite_file.hpp"
#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace halite
{
    namespace
    {
        namespace fs = std::filesystem;
        using file_detail::Error;

        constexpr std::size_t k_header_size = 16;
        constexpr std::size_t k_frame_header_size = 12;
        constexpr std::uint32_t k_format_version = 1;
        constexpr std::uint32_t k_frame_magic = 0x4B564C48u;
        constexpr std::uint8_t k_op_put = 1;
        constexpr std::uint8_t k_op_delete = 2;
        constexpr std::uint8_t k_op_clear = 3;
        constexpr std::size_t k_max_key_bytes = 1u << 20;
        constexpr std::size_t k_max_value_bytes = 256u << 20;
        constexpr std::size_t k_max_frame_payload = 300u << 20;
        constexpr std::size_t k_max_batch_ops = 1u << 20;
        constexpr std::size_t k_compact_chunk_bytes = 1u << 20;
        constexpr char k_header_magic[8] = { 'H', 'A', 'L', 'I', 'T', 'E', 'K', 'V' };

        std::uint32_t crc32(const unsigned char* data, std::size_t length)
        {
            static const std::array<std::uint32_t, 256> table = []() {
                std::array<std::uint32_t, 256> values{};
                for (std::uint32_t i = 0; i < 256; ++i)
                {
                    std::uint32_t value = i;
                    for (int bit = 0; bit < 8; ++bit)
                    {
                        value = (value & 1u) != 0 ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
                    }
                    values[i] = value;
                }
                return values;
            }();
            std::uint32_t crc = 0xFFFFFFFFu;
            for (std::size_t i = 0; i < length; ++i)
            {
                crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
            }
            return crc ^ 0xFFFFFFFFu;
        }

        void put_u32(std::string& out, std::uint32_t value)
        {
            out.push_back(static_cast<char>(value & 0xFFu));
            out.push_back(static_cast<char>((value >> 8) & 0xFFu));
            out.push_back(static_cast<char>((value >> 16) & 0xFFu));
            out.push_back(static_cast<char>((value >> 24) & 0xFFu));
        }

        std::uint32_t read_u32(const unsigned char* data)
        {
            return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) | (static_cast<std::uint32_t>(data[2]) << 16)
                | (static_cast<std::uint32_t>(data[3]) << 24);
        }

        std::string unique_token()
        {
            static std::atomic<std::uint64_t> counter{ 0 };
            const std::uint64_t value = counter.fetch_add(1, std::memory_order_relaxed);
            const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
            return std::to_string(ticks) + "-" + std::to_string(value);
        }

        void build_header(std::string& out)
        {
            out.assign(k_header_magic, sizeof(k_header_magic));
            put_u32(out, k_format_version);
            put_u32(out, 0);
        }

        struct OpInput
        {
            std::uint8_t type = k_op_put;
            std::string_view key;
            std::string_view value;
        };

        struct OwnedOp
        {
            std::uint8_t type = k_op_put;
            std::string key;
            std::string value;
        };

        bool validate_key(const std::string& key, Error& error)
        {
            if (key.empty())
            {
                error = Error{ "invalid_argument", "key must not be empty" };
                return false;
            }
            if (key.size() > k_max_key_bytes)
            {
                error = Error{ "too_large", "key exceeds max_key_bytes" };
                return false;
            }
            return true;
        }

        bool validate_value(const std::string& value, Error& error)
        {
            if (value.size() > k_max_value_bytes)
            {
                error = Error{ "too_large", "value exceeds max_value_bytes" };
                return false;
            }
            return true;
        }

        bool build_frame(const std::vector<OpInput>& ops, std::string& frame, Error& error)
        {
            error = {};
            if (ops.empty())
            {
                error = Error{ "invalid_argument", "frame requires at least one operation" };
                return false;
            }
            if (ops.size() > k_max_batch_ops)
            {
                error = Error{ "too_large", "batch exceeds the operation limit" };
                return false;
            }
            std::string payload;
            payload.reserve(4 + ops.size() * 12);
            put_u32(payload, static_cast<std::uint32_t>(ops.size()));
            for (const OpInput& op : ops)
            {
                if (op.type == k_op_clear)
                {
                    if (ops.size() != 1 || !op.key.empty() || !op.value.empty())
                    {
                        error = Error{ "internal", "invalid clear operation" };
                        return false;
                    }
                }
                else if (op.type == k_op_put)
                {
                    if (op.key.empty() || op.key.size() > k_max_key_bytes || op.value.size() > k_max_value_bytes)
                    {
                        error = Error{ "invalid_argument", "invalid put operation" };
                        return false;
                    }
                }
                else if (op.type == k_op_delete)
                {
                    if (op.key.empty() || op.key.size() > k_max_key_bytes || !op.value.empty())
                    {
                        error = Error{ "invalid_argument", "invalid delete operation" };
                        return false;
                    }
                }
                else
                {
                    error = Error{ "internal", "unknown operation type" };
                    return false;
                }
                const std::size_t needed = 9 + op.key.size() + op.value.size();
                if (payload.size() + needed > k_max_frame_payload)
                {
                    error = Error{ "too_large", "frame exceeds the payload limit" };
                    return false;
                }
                payload.push_back(static_cast<char>(op.type));
                put_u32(payload, static_cast<std::uint32_t>(op.key.size()));
                put_u32(payload, static_cast<std::uint32_t>(op.value.size()));
                if (!op.key.empty())
                {
                    payload.append(op.key.data(), op.key.size());
                }
                if (!op.value.empty())
                {
                    payload.append(op.value.data(), op.value.size());
                }
            }
            frame.clear();
            frame.reserve(k_frame_header_size + payload.size());
            put_u32(frame, k_frame_magic);
            put_u32(frame, static_cast<std::uint32_t>(payload.size()));
            put_u32(frame, crc32(reinterpret_cast<const unsigned char*>(payload.data()), payload.size()));
            frame.append(payload);
            return true;
        }

        struct KvOptions
        {
            bool create = true;
            bool read_only = false;
            bool durable = true;
            bool auto_compact = true;
            std::uint64_t compact_threshold_bytes = 0;
        };

        struct KvStoreStats
        {
            std::string path;
            std::uint64_t keys = 0;
            std::uint64_t value_bytes = 0;
            std::uint64_t log_bytes = 0;
            std::uint64_t recovered_bytes = 0;
            std::uint64_t compactions = 0;
            bool durable = true;
            bool read_only = false;
            bool open = false;
        };

        class KvStore
        {
        public:
            ~KvStore();
            KvStore() = default;
            KvStore(const KvStore&) = delete;
            KvStore& operator=(const KvStore&) = delete;

            bool open(const std::string& path_utf8, const KvOptions& options, Error& error);
            bool get(const std::string& key, std::string& value, bool& found, Error& error);
            bool has(const std::string& key, bool& found, Error& error);
            bool set(const std::string& key, const std::string& value, Error& error);
            bool erase(const std::string& key, bool& removed, Error& error);
            bool clear(Error& error);
            bool keys(const std::string& prefix, bool has_limit, std::uint64_t limit, std::vector<std::string>& out, Error& error);
            bool entries(
                const std::string& prefix, bool has_limit, std::uint64_t limit, std::vector<std::pair<std::string, std::string>>& out, Error& error);
            bool count(std::uint64_t& out, Error& error);
            bool sync(Error& error);
            bool compact(Error& error);
            bool commit_batch(const std::vector<OwnedOp>& ops, Error& error);
            bool is_open() const;
            bool close();
            KvStoreStats stats() const;

        private:
            bool check_open_locked(Error& error) const;
            bool check_writable_locked(Error& error) const;
            bool write_frame_locked(const std::vector<OpInput>& ops, Error& error);
            bool compact_locked(Error& error);
            void maybe_compact_locked();
            void apply_put_locked(std::string_view key, std::string_view value);
            void apply_delete_locked(std::string_view key);
            void apply_clear_locked();
            bool replay_locked(Error& error);

            mutable std::mutex mutex_;
            std::string path_utf8_;
            file_detail::File file_;
            file_detail::FileLock lock_;
            std::unordered_map<std::string, std::string> entries_;
            std::uint64_t live_bytes_ = 0;
            std::uint64_t log_size_ = 0;
            std::uint64_t recovered_bytes_ = 0;
            std::uint64_t compactions_ = 0;
            bool read_only_ = false;
            bool durable_ = true;
            bool auto_compact_ = true;
            std::uint64_t compact_threshold_ = 0;
            bool open_ = false;
            bool closed_ = false;
        };

        KvStore::~KvStore()
        {
            close();
        }

        bool KvStore::open(const std::string& path_utf8, const KvOptions& options, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            path_utf8_ = path_utf8;
            read_only_ = options.read_only;
            durable_ = options.durable;
            auto_compact_ = options.auto_compact;
            compact_threshold_ = options.compact_threshold_bytes;
            entries_.clear();
            live_bytes_ = 0;
            log_size_ = 0;
            recovered_bytes_ = 0;
            compactions_ = 0;

            auto fail = [&](const Error& failure) -> bool {
                file_.close();
                lock_.release();
                open_ = false;
                closed_ = true;
                error = failure;
                return false;
            };

            if (path_utf8_.empty())
            {
                return fail(Error{ "invalid_argument", "path must not be empty" });
            }
            std::filesystem::path native;
            if (!file_detail::utf8_to_path(path_utf8_, native, error))
            {
                return fail(error);
            }
            if (native.filename().empty())
            {
                return fail(Error{ "invalid_argument", "path has no file name" });
            }
            if (!lock_.acquire(path_utf8_ + ".lock", error))
            {
                return fail(error);
            }
            if (!file_detail::File::open(path_utf8_, !read_only_, !read_only_ && options.create, file_, error))
            {
                return fail(error);
            }

            const std::uint64_t file_size = file_.size();
            if (file_size == 0)
            {
                if (read_only_)
                {
                    return fail(Error{ "corrupt", "store file is empty" });
                }
                std::string header;
                build_header(header);
                if (!file_.write_at(0, header.data(), header.size(), error))
                {
                    return fail(error);
                }
                if (durable_ && !file_.sync(error))
                {
                    return fail(error);
                }
                log_size_ = k_header_size;
                open_ = true;
                closed_ = false;
                return true;
            }

            if (file_size < k_header_size)
            {
                return fail(Error{ "corrupt", "store header is truncated" });
            }
            unsigned char header[k_header_size] = {};
            std::size_t got = 0;
            if (!file_.read_at(0, header, sizeof(header), got, error) || got != sizeof(header))
            {
                if (error.ok())
                {
                    error = Error{ "io_error", "could not read store header" };
                }
                return fail(error);
            }
            if (std::memcmp(header, k_header_magic, sizeof(k_header_magic)) != 0)
            {
                return fail(Error{ "corrupt", "store header magic does not match" });
            }
            const std::uint32_t version = read_u32(header + 8);
            if (version != k_format_version)
            {
                return fail(Error{ "corrupt", "store format version is not supported" });
            }
            if (!replay_locked(error))
            {
                return fail(error);
            }
            if (recovered_bytes_ > 0 && !read_only_)
            {
                if (!file_.truncate(log_size_, error))
                {
                    return fail(error);
                }
                if (durable_ && !file_.sync(error))
                {
                    return fail(error);
                }
            }
            open_ = true;
            closed_ = false;
            return true;
        }

        bool KvStore::replay_locked(Error& error)
        {
            const std::uint64_t file_size = file_.size();
            std::uint64_t offset = k_header_size;
            while (offset < file_size)
            {
                if (file_size - offset < k_frame_header_size)
                {
                    break;
                }
                unsigned char frame_header[k_frame_header_size] = {};
                std::size_t got = 0;
                if (!file_.read_at(offset, frame_header, sizeof(frame_header), got, error) || got != sizeof(frame_header))
                {
                    if (error.ok())
                    {
                        break;
                    }
                    return false;
                }
                if (read_u32(frame_header) != k_frame_magic)
                {
                    break;
                }
                const std::uint32_t payload_size = read_u32(frame_header + 4);
                const std::uint32_t expected_crc = read_u32(frame_header + 8);
                if (payload_size == 0 || payload_size > k_max_frame_payload || payload_size > file_size - offset - k_frame_header_size)
                {
                    break;
                }
                std::vector<unsigned char> payload(payload_size);
                if (!file_.read_at(offset + k_frame_header_size, payload.data(), payload.size(), got, error) || got != payload.size())
                {
                    if (error.ok())
                    {
                        break;
                    }
                    return false;
                }
                if (crc32(payload.data(), payload.size()) != expected_crc)
                {
                    break;
                }

                struct ParsedOp
                {
                    std::uint8_t type = 0;
                    std::string_view key;
                    std::string_view value;
                };

                std::vector<ParsedOp> parsed;
                std::size_t cursor = 0;
                if (payload.size() < 4)
                {
                    break;
                }
                const std::uint32_t op_count = read_u32(payload.data());
                cursor = 4;
                if (op_count == 0 || op_count > k_max_batch_ops)
                {
                    break;
                }
                bool valid = true;
                parsed.reserve(op_count);
                for (std::uint32_t i = 0; i < op_count && valid; ++i)
                {
                    if (cursor > payload.size() || payload.size() - cursor < 9)
                    {
                        valid = false;
                        break;
                    }
                    const std::uint8_t type = payload[cursor];
                    const std::uint32_t key_length = read_u32(payload.data() + cursor + 1);
                    const std::uint32_t value_length = read_u32(payload.data() + cursor + 5);
                    cursor += 9;
                    if (key_length > k_max_key_bytes || value_length > k_max_value_bytes || key_length > payload.size() - cursor)
                    {
                        valid = false;
                        break;
                    }
                    const char* key_data = reinterpret_cast<const char*>(payload.data() + cursor);
                    cursor += key_length;
                    if (value_length > payload.size() - cursor)
                    {
                        valid = false;
                        break;
                    }
                    const char* value_data = reinterpret_cast<const char*>(payload.data() + cursor);
                    cursor += value_length;
                    if (type == k_op_put)
                    {
                        if (key_length == 0)
                        {
                            valid = false;
                        }
                    }
                    else if (type == k_op_delete)
                    {
                        if (key_length == 0 || value_length != 0)
                        {
                            valid = false;
                        }
                    }
                    else if (type == k_op_clear)
                    {
                        if (op_count != 1 || key_length != 0 || value_length != 0)
                        {
                            valid = false;
                        }
                    }
                    else
                    {
                        valid = false;
                    }
                    if (valid)
                    {
                        parsed.push_back(ParsedOp{ type, std::string_view(key_data, key_length), std::string_view(value_data, value_length) });
                    }
                }
                if (!valid || cursor != payload.size())
                {
                    break;
                }
                for (const ParsedOp& op : parsed)
                {
                    if (op.type == k_op_put)
                    {
                        apply_put_locked(op.key, op.value);
                    }
                    else if (op.type == k_op_delete)
                    {
                        apply_delete_locked(op.key);
                    }
                    else
                    {
                        apply_clear_locked();
                    }
                }
                offset += k_frame_header_size + payload_size;
            }
            log_size_ = offset;
            recovered_bytes_ = file_size - offset;
            return true;
        }

        void KvStore::apply_put_locked(std::string_view key, std::string_view value)
        {
            auto existing = entries_.find(std::string(key));
            if (existing != entries_.end())
            {
                live_bytes_ -= existing->first.size() + existing->second.size();
                existing->second.assign(value.data(), value.size());
                live_bytes_ += existing->first.size() + existing->second.size();
                return;
            }
            std::string owned_key(key.data(), key.size());
            std::string owned_value(value.data(), value.size());
            live_bytes_ += owned_key.size() + owned_value.size();
            entries_.emplace(std::move(owned_key), std::move(owned_value));
        }

        void KvStore::apply_delete_locked(std::string_view key)
        {
            auto existing = entries_.find(std::string(key));
            if (existing == entries_.end())
            {
                return;
            }
            live_bytes_ -= existing->first.size() + existing->second.size();
            entries_.erase(existing);
        }

        void KvStore::apply_clear_locked()
        {
            entries_.clear();
            live_bytes_ = 0;
        }

        bool KvStore::check_open_locked(Error& error) const
        {
            if (!open_ || closed_)
            {
                error = Error{ "closed", "store is closed" };
                return false;
            }
            return true;
        }

        bool KvStore::check_writable_locked(Error& error) const
        {
            if (!check_open_locked(error))
            {
                return false;
            }
            if (read_only_)
            {
                error = Error{ "read_only", "store is read-only" };
                return false;
            }
            return true;
        }

        bool KvStore::write_frame_locked(const std::vector<OpInput>& ops, Error& error)
        {
            std::string frame;
            if (!build_frame(ops, frame, error))
            {
                return false;
            }
            const std::uint64_t previous_size = log_size_;
            if (!file_.write_at(log_size_, frame.data(), frame.size(), error))
            {
                Error rollback_error;
                file_.truncate(previous_size, rollback_error);
                return false;
            }
            log_size_ += frame.size();
            for (const OpInput& op : ops)
            {
                if (op.type == k_op_put)
                {
                    apply_put_locked(op.key, op.value);
                }
                else if (op.type == k_op_delete)
                {
                    apply_delete_locked(op.key);
                }
                else
                {
                    apply_clear_locked();
                }
            }
            if (durable_)
            {
                if (!file_.sync(error))
                {
                    return false;
                }
            }
            return true;
        }

        void KvStore::maybe_compact_locked()
        {
            if (!auto_compact_ || read_only_ || closed_ || !open_)
            {
                return;
            }
            bool should_compact = false;
            if (compact_threshold_ > 0)
            {
                should_compact = log_size_ > compact_threshold_ && log_size_ > k_header_size;
            }
            else
            {
                should_compact = log_size_ > (64u << 10) && log_size_ > live_bytes_ * 4 + 4096;
            }
            if (should_compact)
            {
                Error ignored;
                compact_locked(ignored);
            }
        }

        bool KvStore::get(const std::string& key, std::string& value, bool& found, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            found = false;
            if (!check_open_locked(error))
            {
                return false;
            }
            auto existing = entries_.find(key);
            if (existing == entries_.end())
            {
                return true;
            }
            value = existing->second;
            found = true;
            return true;
        }

        bool KvStore::has(const std::string& key, bool& found, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            found = false;
            if (!check_open_locked(error))
            {
                return false;
            }
            found = entries_.find(key) != entries_.end();
            return true;
        }

        bool KvStore::set(const std::string& key, const std::string& value, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            if (!check_writable_locked(error) || !validate_key(key, error) || !validate_value(value, error))
            {
                return false;
            }
            std::vector<OpInput> ops{ OpInput{ k_op_put, key, value } };
            if (!write_frame_locked(ops, error))
            {
                return false;
            }
            maybe_compact_locked();
            return true;
        }

        bool KvStore::erase(const std::string& key, bool& removed, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            removed = false;
            if (!check_writable_locked(error) || !validate_key(key, error))
            {
                return false;
            }
            if (entries_.find(key) == entries_.end())
            {
                return true;
            }
            std::vector<OpInput> ops{ OpInput{ k_op_delete, key, std::string_view() } };
            if (!write_frame_locked(ops, error))
            {
                return false;
            }
            removed = true;
            maybe_compact_locked();
            return true;
        }

        bool KvStore::clear(Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            if (!check_writable_locked(error))
            {
                return false;
            }
            if (entries_.empty())
            {
                return true;
            }
            std::vector<OpInput> ops{ OpInput{ k_op_clear, std::string_view(), std::string_view() } };
            if (!write_frame_locked(ops, error))
            {
                return false;
            }
            maybe_compact_locked();
            return true;
        }

        bool KvStore::keys(const std::string& prefix, bool has_limit, std::uint64_t limit, std::vector<std::string>& out, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            out.clear();
            if (!check_open_locked(error))
            {
                return false;
            }
            if (has_limit && limit == 0)
            {
                return true;
            }
            std::vector<std::string> collected;
            collected.reserve(entries_.size());
            for (const auto& entry : entries_)
            {
                if (prefix.empty() || (entry.first.size() >= prefix.size() && entry.first.compare(0, prefix.size(), prefix) == 0))
                {
                    collected.push_back(entry.first);
                }
            }
            std::sort(collected.begin(), collected.end());
            if (has_limit && collected.size() > limit)
            {
                collected.resize(static_cast<std::size_t>(limit));
            }
            out = std::move(collected);
            return true;
        }

        bool KvStore::entries(
            const std::string& prefix, bool has_limit, std::uint64_t limit, std::vector<std::pair<std::string, std::string>>& out, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            out.clear();
            if (!check_open_locked(error))
            {
                return false;
            }
            if (has_limit && limit == 0)
            {
                return true;
            }
            std::vector<const std::pair<const std::string, std::string>*> collected;
            for (const auto& entry : entries_)
            {
                if (prefix.empty() || (entry.first.size() >= prefix.size() && entry.first.compare(0, prefix.size(), prefix) == 0))
                {
                    collected.push_back(&entry);
                }
            }
            std::sort(collected.begin(), collected.end(), [](const auto* left, const auto* right) { return left->first < right->first; });
            if (has_limit && collected.size() > limit)
            {
                collected.resize(static_cast<std::size_t>(limit));
            }
            out.reserve(collected.size());
            for (const auto* entry : collected)
            {
                out.emplace_back(entry->first, entry->second);
            }
            return true;
        }

        bool KvStore::count(std::uint64_t& out, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            out = 0;
            if (!check_open_locked(error))
            {
                return false;
            }
            out = entries_.size();
            return true;
        }

        bool KvStore::sync(Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            if (!check_open_locked(error))
            {
                return false;
            }
            if (read_only_)
            {
                return true;
            }
            return file_.sync(error);
        }

        bool KvStore::compact(Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            if (!check_writable_locked(error))
            {
                return false;
            }
            return compact_locked(error);
        }

        bool KvStore::compact_locked(Error& error)
        {
            if (!file_.sync(error))
            {
                return false;
            }
            const std::string temporary_utf8 = path_utf8_ + ".compact-" + unique_token();
            file_detail::File temporary;
            if (!file_detail::File::open(temporary_utf8, true, true, temporary, error))
            {
                return false;
            }
            auto cleanup = [&]() {
                temporary.close();
                Error ignored;
                std::filesystem::path temporary_path;
                if (file_detail::utf8_to_path(temporary_utf8, temporary_path, ignored))
                {
                    std::error_code remove_ec;
                    std::filesystem::remove(temporary_path, remove_ec);
                }
            };
            if (!temporary.truncate(0, error))
            {
                cleanup();
                return false;
            }
            std::string header;
            build_header(header);
            if (!temporary.write_at(0, header.data(), header.size(), error))
            {
                cleanup();
                return false;
            }
            std::uint64_t new_size = k_header_size;
            std::vector<OpInput> chunk;
            std::size_t chunk_bytes = 0;
            auto flush_chunk = [&]() -> bool {
                if (chunk.empty())
                {
                    return true;
                }
                std::string frame;
                if (!build_frame(chunk, frame, error))
                {
                    return false;
                }
                if (!temporary.write_at(new_size, frame.data(), frame.size(), error))
                {
                    return false;
                }
                new_size += frame.size();
                chunk.clear();
                chunk_bytes = 0;
                return true;
            };
            for (const auto& entry : entries_)
            {
                chunk.push_back(OpInput{ k_op_put, entry.first, entry.second });
                chunk_bytes += 9 + entry.first.size() + entry.second.size();
                if (chunk.size() >= k_max_batch_ops || chunk_bytes >= k_compact_chunk_bytes)
                {
                    if (!flush_chunk())
                    {
                        cleanup();
                        return false;
                    }
                }
            }
            if (!flush_chunk())
            {
                cleanup();
                return false;
            }
            if (!temporary.sync(error))
            {
                cleanup();
                return false;
            }
            temporary.close();
            file_.close();
            if (!file_detail::replace_file(temporary_utf8, path_utf8_, error))
            {
                cleanup();
                Error reopen_error;
                file_detail::File::open(path_utf8_, true, false, file_, reopen_error);
                return false;
            }
            if (!file_detail::File::open(path_utf8_, true, false, file_, error))
            {
                open_ = false;
                closed_ = true;
                lock_.release();
                return false;
            }
            log_size_ = new_size;
            recovered_bytes_ = 0;
            ++compactions_;
            return true;
        }

        bool KvStore::commit_batch(const std::vector<OwnedOp>& ops, Error& error)
        {
            std::lock_guard<std::mutex> guard(mutex_);
            error = {};
            if (!check_writable_locked(error))
            {
                return false;
            }
            if (ops.empty())
            {
                return true;
            }
            std::vector<OpInput> inputs;
            inputs.reserve(ops.size());
            for (const OwnedOp& op : ops)
            {
                if (op.type == k_op_put)
                {
                    if (!validate_key(op.key, error) || !validate_value(op.value, error))
                    {
                        return false;
                    }
                }
                else if (op.type == k_op_delete)
                {
                    if (!validate_key(op.key, error))
                    {
                        return false;
                    }
                }
                inputs.push_back(OpInput{ op.type, op.key, op.value });
            }
            if (!write_frame_locked(inputs, error))
            {
                return false;
            }
            maybe_compact_locked();
            return true;
        }

        bool KvStore::is_open() const
        {
            std::lock_guard<std::mutex> guard(mutex_);
            return open_ && !closed_;
        }

        bool KvStore::close()
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (closed_)
            {
                lock_.release();
                return false;
            }
            closed_ = true;
            open_ = false;
            if (file_.is_open())
            {
                if (!read_only_)
                {
                    Error ignored;
                    file_.sync(ignored);
                }
                file_.close();
            }
            lock_.release();
            return true;
        }

        KvStoreStats KvStore::stats() const
        {
            std::lock_guard<std::mutex> guard(mutex_);
            KvStoreStats result;
            result.path = path_utf8_;
            result.keys = entries_.size();
            result.value_bytes = live_bytes_;
            result.log_bytes = log_size_;
            result.recovered_bytes = recovered_bytes_;
            result.compactions = compactions_;
            result.durable = durable_;
            result.read_only = read_only_;
            result.open = open_ && !closed_;
            return result;
        }

        int kv_fail(lua_State* L, const std::string& code, const std::string&)
        {
            lua_pushnil(L);
            lua_pushlstring(L, code.data(), code.size());
            return 2;
        }

        int kv_fail_error(lua_State* L, const Error& error)
        {
            lua_pushnil(L);
            push_error_table(L, error.code.c_str(), error.message, "kv");
            return 2;
        }

        int kv_fail_sync(lua_State* L, const Error& error)
        {
            if (error.code == "invalid_argument" || error.code == "closed" || error.code == "read_only" || error.code == "too_large"
                || error.code == "queue_full")
            {
                return kv_fail(L, error.code, error.message);
            }
            return kv_fail_error(L, error);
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

        struct KvBox
        {
            std::shared_ptr<KvStore> store;
        };

        struct BatchState
        {
            std::shared_ptr<KvStore> store;
            std::vector<OwnedOp> ops;
            std::size_t bytes = 0;
            bool closed = false;
        };

        struct BatchBox
        {
            std::shared_ptr<BatchState> state;
        };

        void kv_box_destroy(KvBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<KvStore> store = std::move(box->store);
            box->~KvBox();
            if (store)
            {
                store->close();
            }
        }

        int kv_box_gc(lua_State* L)
        {
            kv_box_destroy(static_cast<KvBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void kv_box_luau_dtor(lua_State*, void* memory)
        {
            kv_box_destroy(static_cast<KvBox*>(memory));
        }

        void batch_box_destroy(BatchBox* box)
        {
            if (box != nullptr)
            {
                box->~BatchBox();
            }
        }

        int batch_box_gc(lua_State* L)
        {
            batch_box_destroy(static_cast<BatchBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void batch_box_luau_dtor(lua_State*, void* memory)
        {
            batch_box_destroy(static_cast<BatchBox*>(memory));
        }

        std::shared_ptr<KvStore> check_store(lua_State* L, int index)
        {
            KvBox* box = static_cast<KvBox*>(luaL_checkudata(L, index, "halite.kv"));
            return box != nullptr ? box->store : nullptr;
        }

        std::shared_ptr<BatchState> check_batch(lua_State* L, int index)
        {
            BatchBox* box = static_cast<BatchBox*>(luaL_checkudata(L, index, "halite.kv.batch"));
            return box != nullptr ? box->state : nullptr;
        }

        void push_store(lua_State* L, const std::shared_ptr<KvStore>& store)
        {
            void* memory = lua_util::new_userdata_box<KvBox>(L, &kv_box_luau_dtor);
            new (memory) KvBox{ store };
            luaL_getmetatable(L, "halite.kv");
            lua_setmetatable(L, -2);
        }

        void push_batch(lua_State* L, const std::shared_ptr<BatchState>& state)
        {
            void* memory = lua_util::new_userdata_box<BatchBox>(L, &batch_box_luau_dtor);
            new (memory) BatchBox{ state };
            luaL_getmetatable(L, "halite.kv.batch");
            lua_setmetatable(L, -2);
        }

        void push_kv_stats(lua_State* L, const KvStoreStats& stats)
        {
            lua_createtable(L, 0, 9);
            lua_pushlstring(L, stats.path.data(), stats.path.size());
            lua_setfield(L, -2, "path");
            lua_util::push_lua_unsigned(L, stats.keys);
            lua_setfield(L, -2, "keys");
            lua_util::push_lua_unsigned(L, stats.value_bytes);
            lua_setfield(L, -2, "value_bytes");
            lua_util::push_lua_unsigned(L, stats.log_bytes);
            lua_setfield(L, -2, "log_bytes");
            lua_util::push_lua_unsigned(L, stats.recovered_bytes);
            lua_setfield(L, -2, "recovered_bytes");
            lua_util::push_lua_unsigned(L, stats.compactions);
            lua_setfield(L, -2, "compactions");
            lua_pushboolean(L, stats.durable ? 1 : 0);
            lua_setfield(L, -2, "durable");
            lua_pushboolean(L, stats.read_only ? 1 : 0);
            lua_setfield(L, -2, "read_only");
            lua_pushboolean(L, stats.open ? 1 : 0);
            lua_setfield(L, -2, "open");
        }

        using PushFn = std::function<int(lua_State*)>;

        int start_kv_async(lua_State* L, OpOptions& options, Runtime::Job job, PushFn push)
        {
            std::shared_ptr<OperationState> state = make_operation(L, "kv", options, std::move(push));
            if (!state)
            {
                return kv_fail(L, "no runtime", "no runtime");
            }
            std::string code;
            std::string message;
            if (!start_operation(L, state, std::move(job), code, message))
            {
                return kv_fail(L, code, message);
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

        int kv_open(lua_State* L)
        {
            std::string path;
            if (!get_string_arg(L, 1, path) || path.empty())
            {
                return kv_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            KvOptions options;
            std::string message;
            if (!lua_isnoneornil(L, 2) && lua_type(L, 2) != LUA_TTABLE)
            {
                return kv_fail(L, "invalid_argument", "options must be a table");
            }
            if (!lua_util::option_bool(L, 2, "create", true, options.create, message)
                || !lua_util::option_bool(L, 2, "read_only", false, options.read_only, message)
                || !lua_util::option_bool(L, 2, "durable", true, options.durable, message)
                || !lua_util::option_bool(L, 2, "auto_compact", true, options.auto_compact, message))
            {
                return kv_fail(L, "invalid_argument", message);
            }
            long long threshold = 0;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "compact_threshold_bytes", 0, 0, 9007199254740992LL, threshold, present, message))
            {
                return kv_fail(L, "invalid_argument", message);
            }
            options.compact_threshold_bytes = static_cast<std::uint64_t>(threshold);
            if (options.read_only && options.create)
            {
                options.create = false;
            }
            std::shared_ptr<KvStore> store = std::make_shared<KvStore>();
            Error error;
            if (!store->open(path, options, error))
            {
                return kv_fail_error(L, error);
            }
            push_store(L, store);
            return 1;
        }

        struct GetResult
        {
            bool found = false;
            std::string value;
        };

        int kv_get(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<GetResult> result = std::make_shared<GetResult>();
            PushFn push = [result](lua_State* L) -> int {
                if (result->found)
                {
                    lua_pushlstring(L, result->value.data(), result->value.size());
                }
                else
                {
                    lua_pushnil(L);
                }
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [store, key, result](OperationState& state) {
                    Error error;
                    if (!store->get(key, result->value, result->found, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->get(key, result->value, result->found, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_set(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            std::string value;
            if (!get_string_arg(L, 3, value))
            {
                return kv_fail(L, "invalid_argument", "value must be a string");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 4, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (op_options.async)
            {
                Runtime::Job job = [store, key, value, result](OperationState& state) {
                    Error error;
                    if (!store->set(key, value, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->set(key, value, error))
            {
                return kv_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int kv_delete(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }

            struct DeleteResult
            {
                bool removed = false;
            };

            std::shared_ptr<DeleteResult> result = std::make_shared<DeleteResult>();
            PushFn push = [result](lua_State* L) -> int {
                lua_pushboolean(L, result->removed ? 1 : 0);
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [store, key, result](OperationState& state) {
                    Error error;
                    if (!store->erase(key, result->removed, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->erase(key, result->removed, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_has(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (op_options.async)
            {
                Runtime::Job job = [store, key, result](OperationState& state) {
                    Error error;
                    bool found = false;
                    if (!store->has(key, found, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = found;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->has(key, *result, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_keys(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string prefix;
            bool has_limit = false;
            std::uint64_t limit = 0;
            std::string message;
            std::string code;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            bool present = false;
            if (!lua_util::option_string(L, 2, "prefix", prefix, present, message))
            {
                release_op_options(L, op_options);
                return kv_fail(L, "invalid_argument", message);
            }
            long long parsed_limit = 0;
            if (!lua_util::option_integer(L, 2, "limit", 0, 0, 9007199254740992LL, parsed_limit, present, message))
            {
                release_op_options(L, op_options);
                return kv_fail(L, "invalid_argument", message);
            }
            has_limit = present;
            limit = static_cast<std::uint64_t>(parsed_limit);
            std::shared_ptr<std::vector<std::string>> result = std::make_shared<std::vector<std::string>>();
            PushFn push = [result](lua_State* L) -> int {
                lua_createtable(L, static_cast<int>(result->size()), 0);
                for (std::size_t i = 0; i < result->size(); ++i)
                {
                    lua_pushlstring(L, (*result)[i].data(), (*result)[i].size());
                    lua_rawseti(L, -2, static_cast<int>(i + 1));
                }
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [store, prefix, has_limit, limit, result](OperationState& state) {
                    Error error;
                    if (!store->keys(prefix, has_limit, limit, *result, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->keys(prefix, has_limit, limit, *result, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_entries(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::string prefix;
            bool present = false;
            if (!lua_util::option_string(L, 2, "prefix", prefix, present, message))
            {
                release_op_options(L, op_options);
                return kv_fail(L, "invalid_argument", message);
            }
            long long parsed_limit = 0;
            if (!lua_util::option_integer(L, 2, "limit", 0, 0, 9007199254740992LL, parsed_limit, present, message))
            {
                release_op_options(L, op_options);
                return kv_fail(L, "invalid_argument", message);
            }
            const bool has_limit = present;
            const std::uint64_t limit = static_cast<std::uint64_t>(parsed_limit);
            std::shared_ptr<std::vector<std::pair<std::string, std::string>>>
                result = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
            PushFn push = [result](lua_State* L) -> int {
                lua_createtable(L, static_cast<int>(result->size()), 0);
                for (std::size_t i = 0; i < result->size(); ++i)
                {
                    lua_createtable(L, 0, 2);
                    lua_pushlstring(L, (*result)[i].first.data(), (*result)[i].first.size());
                    lua_setfield(L, -2, "key");
                    lua_pushlstring(L, (*result)[i].second.data(), (*result)[i].second.size());
                    lua_setfield(L, -2, "value");
                    lua_rawseti(L, -2, static_cast<int>(i + 1));
                }
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [store, prefix, has_limit, limit, result](OperationState& state) {
                    Error error;
                    if (!store->entries(prefix, has_limit, limit, *result, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->entries(prefix, has_limit, limit, *result, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_count(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<std::uint64_t> result = std::make_shared<std::uint64_t>(0);
            PushFn push = [result](lua_State* L) -> int {
                lua_util::push_lua_unsigned(L, *result);
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [store, result](OperationState& state) {
                    Error error;
                    if (!store->count(*result, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->count(*result, error))
            {
                return kv_fail_sync(L, error);
            }
            return push(L);
        }

        int kv_clear(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (op_options.async)
            {
                Runtime::Job job = [store, result](OperationState& state) {
                    Error error;
                    if (!store->clear(error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->clear(error))
            {
                return kv_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int kv_sync(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (op_options.async)
            {
                Runtime::Job job = [store, result](OperationState& state) {
                    Error error;
                    if (!store->sync(error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->sync(error))
            {
                return kv_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int kv_compact(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            if (op_options.async)
            {
                Runtime::Job job = [store, result](OperationState& state) {
                    Error error;
                    if (!store->compact(error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->compact(error))
            {
                return kv_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int kv_stats(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            push_kv_stats(L, store->stats());
            return 1;
        }

        int kv_close(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            lua_pushboolean(L, store->close() ? 1 : 0);
            return 1;
        }

        int kv_is_open(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            lua_pushboolean(L, store->is_open() ? 1 : 0);
            return 1;
        }

        int batch_set(lua_State* L)
        {
            std::shared_ptr<BatchState> state = check_batch(L, 1);
            if (!state || state->closed)
            {
                return kv_fail(L, "closed", "batch is closed");
            }
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            std::string value;
            if (!get_string_arg(L, 3, value))
            {
                return kv_fail(L, "invalid_argument", "value must be a string");
            }
            Error error;
            if (!validate_key(key, error) || !validate_value(value, error))
            {
                return kv_fail_sync(L, error);
            }
            const std::size_t needed = 9 + key.size() + value.size();
            if (state->ops.size() >= k_max_batch_ops || state->bytes + needed > k_max_frame_payload)
            {
                return kv_fail(L, "too_large", "batch exceeds the payload limit");
            }
            state->bytes += needed;
            state->ops.push_back(OwnedOp{ k_op_put, std::move(key), std::move(value) });
            lua_pushvalue(L, 1);
            return 1;
        }

        int batch_delete(lua_State* L)
        {
            std::shared_ptr<BatchState> state = check_batch(L, 1);
            if (!state || state->closed)
            {
                return kv_fail(L, "closed", "batch is closed");
            }
            std::string key;
            if (!get_string_arg(L, 2, key) || key.empty())
            {
                return kv_fail(L, "invalid_argument", "key must be a non-empty string");
            }
            Error error;
            if (!validate_key(key, error))
            {
                return kv_fail_sync(L, error);
            }
            const std::size_t needed = 9 + key.size();
            if (state->ops.size() >= k_max_batch_ops || state->bytes + needed > k_max_frame_payload)
            {
                return kv_fail(L, "too_large", "batch exceeds the payload limit");
            }
            state->bytes += needed;
            state->ops.push_back(OwnedOp{ k_op_delete, std::move(key), std::string() });
            lua_pushvalue(L, 1);
            return 1;
        }

        int batch_count(lua_State* L)
        {
            std::shared_ptr<BatchState> state = check_batch(L, 1);
            if (!state)
            {
                return kv_fail(L, "invalid_argument", "invalid batch handle");
            }
            lua_util::push_lua_unsigned(L, state->ops.size());
            return 1;
        }

        int batch_close(lua_State* L)
        {
            std::shared_ptr<BatchState> state = check_batch(L, 1);
            if (!state || state->closed)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->closed = true;
            state->ops.clear();
            state->bytes = 0;
            lua_pushboolean(L, 1);
            return 1;
        }

        int batch_commit(lua_State* L)
        {
            std::shared_ptr<BatchState> state = check_batch(L, 1);
            if (!state || state->closed)
            {
                return kv_fail(L, "closed", "batch is closed");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 2, op_options, code, message))
            {
                return kv_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = make_bool_push(result);
            std::shared_ptr<KvStore> store = state->store;
            std::vector<OwnedOp> ops = std::move(state->ops);
            state->ops.clear();
            state->bytes = 0;
            state->closed = true;
            if (op_options.async)
            {
                Runtime::Job job = [store, ops = std::move(ops), result](OperationState& state) {
                    Error error;
                    if (!store->commit_batch(ops, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_kv_async(L, op_options, std::move(job), std::move(push));
            }
            Error error;
            if (!store->commit_batch(ops, error))
            {
                return kv_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int kv_batch(lua_State* L)
        {
            std::shared_ptr<KvStore> store = check_store(L, 1);
            if (!store->is_open())
            {
                return kv_fail(L, "closed", "store is closed");
            }
            std::shared_ptr<BatchState> state = std::make_shared<BatchState>();
            state->store = store;
            push_batch(L, state);
            return 1;
        }

        void ensure_kv_metatables(lua_State* L)
        {
            if (luaL_newmetatable(L, "halite.kv") != 0)
            {
                lua_pushcclosure(L, &kv_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 12);
                lua_pushcclosure(L, &kv_get, 0);
                lua_setfield(L, -2, "get");
                lua_pushcclosure(L, &kv_set, 0);
                lua_setfield(L, -2, "set");
                lua_pushcclosure(L, &kv_delete, 0);
                lua_setfield(L, -2, "delete");
                lua_pushcclosure(L, &kv_has, 0);
                lua_setfield(L, -2, "has");
                lua_pushcclosure(L, &kv_keys, 0);
                lua_setfield(L, -2, "keys");
                lua_pushcclosure(L, &kv_entries, 0);
                lua_setfield(L, -2, "entries");
                lua_pushcclosure(L, &kv_count, 0);
                lua_setfield(L, -2, "count");
                lua_pushcclosure(L, &kv_clear, 0);
                lua_setfield(L, -2, "clear");
                lua_pushcclosure(L, &kv_sync, 0);
                lua_setfield(L, -2, "sync");
                lua_pushcclosure(L, &kv_compact, 0);
                lua_setfield(L, -2, "compact");
                lua_pushcclosure(L, &kv_stats, 0);
                lua_setfield(L, -2, "stats");
                lua_pushcclosure(L, &kv_close, 0);
                lua_setfield(L, -2, "close");
                lua_pushcclosure(L, &kv_is_open, 0);
                lua_setfield(L, -2, "is_open");
                lua_pushcclosure(L, &kv_batch, 0);
                lua_setfield(L, -2, "batch");
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);

            if (luaL_newmetatable(L, "halite.kv.batch") != 0)
            {
                lua_pushcclosure(L, &batch_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 6);
                lua_pushcclosure(L, &batch_set, 0);
                lua_setfield(L, -2, "set");
                lua_pushcclosure(L, &batch_delete, 0);
                lua_setfield(L, -2, "delete");
                lua_pushcclosure(L, &batch_count, 0);
                lua_setfield(L, -2, "count");
                lua_pushcclosure(L, &batch_commit, 0);
                lua_setfield(L, -2, "commit");
                lua_pushcclosure(L, &batch_close, 0);
                lua_setfield(L, -2, "close");
                lua_pushcclosure(L, &batch_close, 0);
                lua_setfield(L, -2, "rollback");
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
        }
    } // namespace

    void kv_push_module(lua_State* L)
    {
        ensure_kv_metatables(L);
        lua_createtable(L, 0, 1);
        lua_pushcclosure(L, &kv_open, 0);
        lua_setfield(L, -2, "open");
    }
} // namespace halite
