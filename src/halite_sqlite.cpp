#include "halite_sqlite.hpp"

#include "halite_lua_util.hpp"
#include "halite_runtime.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace halite
{
    namespace
    {
        constexpr long long k_default_max_rows = 100000;
        constexpr std::size_t k_max_parameters = 65536;
        constexpr std::size_t k_max_escape_bytes = 64ULL * 1024 * 1024;

        struct SqliteError
        {
            std::string code;
            std::string message;

            bool ok() const
            {
                return code.empty();
            }
        };

        struct SqlValue
        {
            enum class Type
            {
                Null,
                Integer,
                Real,
                Text,
                Blob
            };

            Type type = Type::Null;
            std::int64_t integer = 0;
            double real = 0.0;
            std::string bytes;
        };

        struct ParamSet
        {
            bool named = false;
            std::vector<SqlValue> positional;
            std::vector<std::pair<std::string, SqlValue>> named_params;
        };

        struct QueryResult
        {
            std::vector<std::string> columns;
            std::vector<std::vector<SqlValue>> rows;
        };

        struct RunResult
        {
            std::int64_t changes = 0;
            std::int64_t last_insert_rowid = 0;
        };

        struct SqliteOpenOptions
        {
            bool read_only = false;
            bool create = true;
            bool uri = false;
            bool foreign_keys = true;
            long long busy_timeout_ms = 5000;
            std::string journal_mode;
        };

        struct SqlCallOptions
        {
            OpOptions op;
            bool array_rows = false;
            long long max_rows = k_default_max_rows;
        };

        char g_null_sentinel = 0;

        void push_sqlite_null(lua_State* L)
        {
            lua_pushlightuserdata(L, &g_null_sentinel);
        }

        bool is_sqlite_null(lua_State* L, int index)
        {
            return lua_type(L, index) == LUA_TLIGHTUSERDATA && lua_touserdata(L, index) == &g_null_sentinel;
        }

        struct BlobBox
        {
            std::string value;
        };

        void ensure_blob_metatable(lua_State* L);

        int blob_box_gc(lua_State* L)
        {
            BlobBox* box = static_cast<BlobBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~BlobBox();
            }
            return 0;
        }

        void ensure_blob_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "halite.sqlite.blob") != 0)
            {
                lua_pushcclosure(L, &blob_box_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void push_blob_value(lua_State* L, const std::string& value)
        {
            ensure_blob_metatable(L);
            void* memory = lua_util::new_userdata_box<BlobBox>(L, &lua_util::simple_box_luau_dtor<BlobBox>);
            new (memory) BlobBox{ value };
            luaL_getmetatable(L, "halite.sqlite.blob");
            lua_setmetatable(L, -2);
        }

        bool get_blob_value(lua_State* L, int index, std::string& out)
        {
            if (lua_type(L, index) != LUA_TUSERDATA)
            {
                return false;
            }
            index = lua_util::abs_index(L, index);
            if (!lua_getmetatable(L, index))
            {
                return false;
            }
            luaL_getmetatable(L, "halite.sqlite.blob");
            const bool match = lua_rawequal(L, -1, -2) != 0;
            lua_pop(L, 2);
            if (!match)
            {
                return false;
            }
            BlobBox* box = static_cast<BlobBox*>(lua_touserdata(L, index));
            if (box == nullptr)
            {
                return false;
            }
            out = box->value;
            return true;
        }

        std::string ascii_lower(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return value;
        }

        std::string sqlite_code_name(int rc)
        {
            switch (rc & 0xFF)
            {
                case SQLITE_BUSY:
                case SQLITE_LOCKED:
                    return "busy";
                case SQLITE_CONSTRAINT:
                    return "constraint";
                case SQLITE_READONLY:
                    return "read_only";
                case SQLITE_MISUSE:
                    return "misuse";
                case SQLITE_RANGE:
                    return "range";
                case SQLITE_TOOBIG:
                    return "too_large";
                case SQLITE_FULL:
                    return "no_space";
                case SQLITE_IOERR:
                    return "io_error";
                case SQLITE_CORRUPT:
                case SQLITE_NOTADB:
                    return "corrupt";
                case SQLITE_CANTOPEN:
                    return "open_error";
                case SQLITE_MISMATCH:
                    return "type_mismatch";
                case SQLITE_INTERRUPT:
                    return "interrupted";
                case SQLITE_NOMEM:
                    return "out_of_memory";
                case SQLITE_ABORT:
                    return "aborted";
                case SQLITE_ERROR:
                    return "sql_error";
                default:
                    return "sqlite_error";
            }
        }

        SqliteError make_sqlite_error(const std::string& code, const std::string& message)
        {
            return SqliteError{ code, message };
        }

        SqliteError sqlite_error(sqlite3* db, int rc, const std::string& fallback)
        {
            std::string message;
            if (db != nullptr)
            {
                const char* text = sqlite3_errmsg(db);
                if (text != nullptr && text[0] != '\0' && std::strcmp(text, "not an error") != 0)
                {
                    message = text;
                }
            }
            if (message.empty())
            {
                const char* text = sqlite3_errstr(rc);
                if (text != nullptr)
                {
                    message = text;
                }
            }
            if (message.empty())
            {
                message = fallback;
            }
            return SqliteError{ sqlite_code_name(rc), message };
        }

        int sqlite_fail(lua_State* L, const std::string& code, const std::string&)
        {
            lua_pushnil(L);
            lua_pushlstring(L, code.data(), code.size());
            return 2;
        }

        int sqlite_fail_error(lua_State* L, const SqliteError& error)
        {
            lua_pushnil(L);
            push_error_table(L, error.code.c_str(), error.message, "sqlite");
            return 2;
        }

        int sqlite_fail_sync(lua_State* L, const SqliteError& error)
        {
            if (error.code == "invalid_argument" || error.code == "closed" || error.code == "queue_full")
            {
                return sqlite_fail(L, error.code, error.message);
            }
            return sqlite_fail_error(L, error);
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

        bool parse_sql_value(lua_State* L, int index, SqlValue& out, std::string& message)
        {
            const int type = lua_type(L, index);
            if (type == LUA_TNIL || is_sqlite_null(L, index))
            {
                out = SqlValue{};
                return true;
            }
            if (type == LUA_TBOOLEAN)
            {
                out = SqlValue{};
                out.type = SqlValue::Type::Integer;
                out.integer = lua_toboolean(L, index) != 0 ? 1 : 0;
                return true;
            }
            if (type == LUA_TNUMBER)
            {
                out = SqlValue{};
#if defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54) || defined(DYN_SOL_USE_LUA55)
                if (lua_isinteger(L, index))
                {
                    out.type = SqlValue::Type::Integer;
                    out.integer = static_cast<std::int64_t>(lua_tointeger(L, index));
                    return true;
                }
#endif
                const double value = static_cast<double>(lua_tonumber(L, index));
                if (std::isfinite(value) && std::floor(value) == value && value >= -9223372036854775808.0 && value < 9223372036854775808.0)
                {
                    out.type = SqlValue::Type::Integer;
                    out.integer = static_cast<std::int64_t>(value);
                }
                else
                {
                    out.type = SqlValue::Type::Real;
                    out.real = value;
                }
                return true;
            }
            if (type == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* data = lua_tolstring(L, index, &length);
                out = SqlValue{};
                out.type = SqlValue::Type::Text;
                out.bytes.assign(data != nullptr ? data : "", length);
                return true;
            }
            if (type == LUA_TUSERDATA)
            {
                std::string data;
                if (get_blob_value(L, index, data))
                {
                    out = SqlValue{};
                    out.type = SqlValue::Type::Blob;
                    out.bytes = std::move(data);
                    return true;
                }
            }
            message = "parameter values must be nil, boolean, number, string, halite.sqlite.null, or halite.sqlite.blob";
            return false;
        }

        bool parse_params(lua_State* L, int index, ParamSet& out, std::string& message)
        {
            out = ParamSet{};
            if (index <= 0 || lua_isnoneornil(L, index))
            {
                return true;
            }
            if (lua_type(L, index) != LUA_TTABLE)
            {
                message = "params must be a table or nil";
                return false;
            }
            index = lua_util::abs_index(L, index);
            bool has_named = false;
            bool has_array = false;
            long long max_array_key = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                const int key_type = lua_type(L, -2);
                if (key_type == LUA_TSTRING)
                {
                    has_named = true;
                }
                else if (key_type == LUA_TNUMBER)
                {
                    long long key = 0;
                    if (!lua_util::lua_to_int64(L, -2, key) || key < 1 || key > static_cast<long long>(k_max_parameters))
                    {
                        lua_pop(L, 2);
                        message = "params array keys must be positive integers";
                        return false;
                    }
                    has_array = true;
                    max_array_key = std::max(max_array_key, key);
                }
                else
                {
                    lua_pop(L, 2);
                    message = "params keys must be strings or positive integers";
                    return false;
                }
                lua_pop(L, 1);
            }
            if (has_named && has_array)
            {
                message = "params cannot mix array and named keys";
                return false;
            }
            if (has_named)
            {
                out.named = true;
                lua_pushnil(L);
                while (lua_next(L, index) != 0)
                {
                    std::size_t key_length = 0;
                    const char* key_data = lua_tolstring(L, -2, &key_length);
                    std::string key(key_data != nullptr ? key_data : "", key_length);
                    if (key.empty() || key.find('\0') != std::string::npos)
                    {
                        lua_pop(L, 2);
                        message = "parameter names must be non-empty and contain no null bytes";
                        return false;
                    }
                    SqlValue value;
                    if (!parse_sql_value(L, -1, value, message))
                    {
                        lua_pop(L, 2);
                        return false;
                    }
                    out.named_params.emplace_back(std::move(key), std::move(value));
                    lua_pop(L, 1);
                }
                return true;
            }
            out.positional.reserve(static_cast<std::size_t>(max_array_key));
            for (long long i = 1; i <= max_array_key; ++i)
            {
                lua_rawgeti(L, index, static_cast<int>(i));
                SqlValue value;
                if (!parse_sql_value(L, -1, value, message))
                {
                    lua_pop(L, 1);
                    return false;
                }
                lua_pop(L, 1);
                out.positional.push_back(std::move(value));
            }
            return true;
        }

        bool parse_sql_call_options(lua_State* L, int index, SqlCallOptions& out, std::string& code, std::string& message)
        {
            out = SqlCallOptions{};
            if (index <= 0)
            {
                index = lua_gettop(L) + 1;
            }
            if (!parse_op_options(L, index, out.op, code, message))
            {
                return false;
            }
            std::string row_mode;
            bool present = false;
            if (!lua_util::option_string(L, index, "row_mode", row_mode, present, message))
            {
                release_op_options(L, out.op);
                code = "invalid_argument";
                return false;
            }
            if (present)
            {
                if (row_mode != "named" && row_mode != "array")
                {
                    release_op_options(L, out.op);
                    code = "invalid_argument";
                    message = "row_mode must be \"named\" or \"array\"";
                    return false;
                }
                out.array_rows = row_mode == "array";
            }
            long long max_rows = k_default_max_rows;
            bool max_present = false;
            if (!lua_util::option_integer(L, index, "max_rows", k_default_max_rows, 0, 9007199254740992LL, max_rows, max_present, message))
            {
                release_op_options(L, out.op);
                code = "invalid_argument";
                return false;
            }
            out.max_rows = max_rows;
            return true;
        }

        bool is_sql_option_key(const std::string& key)
        {
            return key == "async" || key == "on_response" || key == "on_error" || key == "row_mode" || key == "max_rows";
        }

        bool is_sql_options_table(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TTABLE)
            {
                return false;
            }
            index = lua_util::abs_index(L, index);
            bool has_key = false;
            bool only_options = true;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    only_options = false;
                    lua_pop(L, 2);
                    break;
                }
                std::size_t length = 0;
                const char* data = lua_tolstring(L, -2, &length);
                const std::string key(data != nullptr ? data : "", length);
                if (!is_sql_option_key(key))
                {
                    only_options = false;
                    lua_pop(L, 2);
                    break;
                }
                has_key = true;
                lua_pop(L, 1);
            }
            return only_options && has_key;
        }

        bool parse_open_options(lua_State* L, int index, SqliteOpenOptions& out, std::string& message)
        {
            out = SqliteOpenOptions{};
            if (!lua_isnoneornil(L, index) && lua_type(L, index) != LUA_TTABLE)
            {
                message = "options must be a table";
                return false;
            }
            if (!lua_util::option_bool(L, index, "read_only", false, out.read_only, message)
                || !lua_util::option_bool(L, index, "create", true, out.create, message)
                || !lua_util::option_bool(L, index, "uri", false, out.uri, message)
                || !lua_util::option_bool(L, index, "foreign_keys", true, out.foreign_keys, message))
            {
                return false;
            }
            long long busy_timeout = 5000;
            bool present = false;
            if (!lua_util::option_integer(L, index, "busy_timeout_ms", 5000, 0, 2147483647LL, busy_timeout, present, message))
            {
                return false;
            }
            out.busy_timeout_ms = busy_timeout;
            std::string journal_mode;
            if (!lua_util::option_string(L, index, "journal_mode", journal_mode, present, message))
            {
                return false;
            }
            if (present)
            {
                journal_mode = ascii_lower(journal_mode);
                if (journal_mode != "delete" && journal_mode != "truncate" && journal_mode != "persist" && journal_mode != "memory"
                    && journal_mode != "wal" && journal_mode != "off")
                {
                    message = "journal_mode must be delete, truncate, persist, memory, wal, or off";
                    return false;
                }
                out.journal_mode = journal_mode;
            }
            if (out.read_only)
            {
                out.create = false;
            }
            return true;
        }

        bool prepare_single_statement(sqlite3* db, const std::string& sql, sqlite3_stmt*& out, SqliteError& error)
        {
            out = nullptr;
            error = {};
            if (sql.empty())
            {
                error = make_sqlite_error("invalid_argument", "SQL must not be empty");
                return false;
            }
            if (sql.find('\0') != std::string::npos)
            {
                error = make_sqlite_error("invalid_argument", "SQL must not contain a null byte");
                return false;
            }
            if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                error = make_sqlite_error("too_large", "SQL text exceeds the SQLite limit");
                return false;
            }
            const char* end = sql.data() + sql.size();
            const char* tail = nullptr;
            sqlite3_stmt* statement = nullptr;
            int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &statement, &tail);
            if (rc != SQLITE_OK)
            {
                error = sqlite_error(db, rc, "could not prepare statement");
                if (statement != nullptr)
                {
                    sqlite3_finalize(statement);
                }
                return false;
            }
            if (statement == nullptr)
            {
                error = make_sqlite_error("invalid_argument", "SQL must not be empty");
                return false;
            }
            while (tail != nullptr && tail < end)
            {
                const char* cursor = tail;
                sqlite3_stmt* extra = nullptr;
                const char* next_tail = nullptr;
                rc = sqlite3_prepare_v2(db, cursor, static_cast<int>(end - cursor), &extra, &next_tail);
                if (rc != SQLITE_OK)
                {
                    error = sqlite_error(db, rc, "could not prepare statement");
                    sqlite3_finalize(statement);
                    if (extra != nullptr)
                    {
                        sqlite3_finalize(extra);
                    }
                    return false;
                }
                if (extra != nullptr)
                {
                    sqlite3_finalize(extra);
                    sqlite3_finalize(statement);
                    error = make_sqlite_error("invalid_argument", "query accepts a single statement");
                    return false;
                }
                if (next_tail == nullptr || next_tail <= tail)
                {
                    break;
                }
                tail = next_tail;
            }
            out = statement;
            return true;
        }

        bool bind_params(sqlite3* db, sqlite3_stmt* statement, const ParamSet& params, SqliteError& error)
        {
            auto bind_item = [&](int index, const SqlValue& value) -> bool {
                int rc = SQLITE_OK;
                switch (value.type)
                {
                    case SqlValue::Type::Null:
                        rc = sqlite3_bind_null(statement, index);
                        break;
                    case SqlValue::Type::Integer:
                        rc = sqlite3_bind_int64(statement, index, value.integer);
                        break;
                    case SqlValue::Type::Real:
                        rc = sqlite3_bind_double(statement, index, value.real);
                        break;
                    case SqlValue::Type::Text:
                        if (value.bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                        {
                            error = make_sqlite_error("too_large", "parameter exceeds the SQLite length limit");
                            return false;
                        }
                        rc = sqlite3_bind_text(statement, index, value.bytes.data(), static_cast<int>(value.bytes.size()), SQLITE_TRANSIENT);
                        break;
                    case SqlValue::Type::Blob:
                        if (value.bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                        {
                            error = make_sqlite_error("too_large", "parameter exceeds the SQLite length limit");
                            return false;
                        }
                        rc = sqlite3_bind_blob(statement, index, value.bytes.data(), static_cast<int>(value.bytes.size()), SQLITE_TRANSIENT);
                        break;
                }
                if (rc != SQLITE_OK)
                {
                    error = sqlite_error(db, rc, "could not bind parameter");
                    return false;
                }
                return true;
            };

            if (!params.named)
            {
                const int expected = sqlite3_bind_parameter_count(statement);
                if (static_cast<int>(params.positional.size()) != expected)
                {
                    error = make_sqlite_error(
                        "invalid_argument", "expected " + std::to_string(expected) + " parameters, got " + std::to_string(params.positional.size()));
                    return false;
                }
                for (std::size_t i = 0; i < params.positional.size(); ++i)
                {
                    if (!bind_item(static_cast<int>(i) + 1, params.positional[i]))
                    {
                        return false;
                    }
                }
                return true;
            }

            for (const auto& entry : params.named_params)
            {
                int index = sqlite3_bind_parameter_index(statement, entry.first.c_str());
                if (index == 0)
                {
                    for (const char prefix : { ':', '$', '@' })
                    {
                        const std::string candidate = std::string(1, prefix) + entry.first;
                        index = sqlite3_bind_parameter_index(statement, candidate.c_str());
                        if (index != 0)
                        {
                            break;
                        }
                    }
                }
                if (index == 0)
                {
                    error = make_sqlite_error("invalid_argument", "unknown parameter: " + entry.first);
                    return false;
                }
                if (!bind_item(index, entry.second))
                {
                    return false;
                }
            }
            return true;
        }

        SqlValue read_column(sqlite3_stmt* statement, int column)
        {
            SqlValue value;
            switch (sqlite3_column_type(statement, column))
            {
                case SQLITE_INTEGER:
                    value.type = SqlValue::Type::Integer;
                    value.integer = sqlite3_column_int64(statement, column);
                    break;
                case SQLITE_FLOAT:
                    value.type = SqlValue::Type::Real;
                    value.real = sqlite3_column_double(statement, column);
                    break;
                case SQLITE_TEXT:
                {
                    const unsigned char* text = sqlite3_column_text(statement, column);
                    const int bytes = sqlite3_column_bytes(statement, column);
                    value.type = SqlValue::Type::Text;
                    if (text != nullptr && bytes > 0)
                    {
                        value.bytes.assign(reinterpret_cast<const char*>(text), static_cast<std::size_t>(bytes));
                    }
                    break;
                }
                case SQLITE_BLOB:
                {
                    const void* blob = sqlite3_column_blob(statement, column);
                    const int bytes = sqlite3_column_bytes(statement, column);
                    value.type = SqlValue::Type::Blob;
                    if (blob != nullptr && bytes > 0)
                    {
                        value.bytes.assign(static_cast<const char*>(blob), static_cast<std::size_t>(bytes));
                    }
                    break;
                }
                default:
                    value.type = SqlValue::Type::Null;
                    break;
            }
            return value;
        }

        bool step_query(
            sqlite3* db, sqlite3_stmt* statement, long long max_rows, QueryResult& out, const std::atomic<bool>* cancelled, SqliteError& error)
        {
            out = QueryResult{};
            const int columns = sqlite3_column_count(statement);
            out.columns.reserve(static_cast<std::size_t>(columns));
            for (int i = 0; i < columns; ++i)
            {
                const char* name = sqlite3_column_name(statement, i);
                out.columns.emplace_back(name != nullptr ? name : "");
            }
            for (;;)
            {
                if (cancelled != nullptr && cancelled->load(std::memory_order_acquire))
                {
                    sqlite3_interrupt(db);
                    error = make_sqlite_error("cancelled", "operation cancelled");
                    return false;
                }
                const int rc = sqlite3_step(statement);
                if (rc == SQLITE_ROW)
                {
                    if (max_rows > 0 && static_cast<long long>(out.rows.size()) >= max_rows)
                    {
                        error = make_sqlite_error("too_many_rows", "result exceeds max_rows");
                        return false;
                    }
                    std::vector<SqlValue> row;
                    row.reserve(static_cast<std::size_t>(columns));
                    for (int i = 0; i < columns; ++i)
                    {
                        row.push_back(read_column(statement, i));
                    }
                    out.rows.push_back(std::move(row));
                }
                else if (rc == SQLITE_DONE)
                {
                    return true;
                }
                else
                {
                    error = sqlite_error(db, rc, "could not step statement");
                    return false;
                }
            }
        }

        bool step_run(sqlite3* db, sqlite3_stmt* statement, RunResult& out, const std::atomic<bool>* cancelled, SqliteError& error)
        {
            out = RunResult{};
            for (;;)
            {
                if (cancelled != nullptr && cancelled->load(std::memory_order_acquire))
                {
                    sqlite3_interrupt(db);
                    error = make_sqlite_error("cancelled", "operation cancelled");
                    return false;
                }
                const int rc = sqlite3_step(statement);
                if (rc == SQLITE_ROW)
                {
                    continue;
                }
                if (rc == SQLITE_DONE)
                {
                    break;
                }
                error = sqlite_error(db, rc, "could not step statement");
                return false;
            }
            out.changes = sqlite3_changes64(db);
            out.last_insert_rowid = sqlite3_last_insert_rowid(db);
            return true;
        }

        int progress_cancel(void* userdata)
        {
            return userdata != nullptr && static_cast<const std::atomic<bool>*>(userdata)->load(std::memory_order_acquire) ? 1 : 0;
        }

        struct ProgressScope
        {
            sqlite3* db = nullptr;

            ProgressScope(sqlite3* handle, const std::atomic<bool>* cancelled)
                : db(handle)
            {
                if (db != nullptr && cancelled != nullptr)
                {
                    sqlite3_progress_handler(db, 1000, &progress_cancel, const_cast<std::atomic<bool>*>(cancelled));
                }
            }

            ~ProgressScope()
            {
                if (db != nullptr)
                {
                    sqlite3_progress_handler(db, 0, nullptr, nullptr);
                }
            }

            ProgressScope(const ProgressScope&) = delete;
            ProgressScope& operator=(const ProgressScope&) = delete;
        };

        class SqliteDb
        {
        public:
            ~SqliteDb();
            SqliteDb() = default;
            SqliteDb(const SqliteDb&) = delete;
            SqliteDb& operator=(const SqliteDb&) = delete;

            mutable std::mutex mutex;
            std::atomic<sqlite3*> handle{ nullptr };
            bool closed = false;
            bool read_only = false;
            bool foreign_keys = true;
            long long busy_timeout_ms = 5000;
            std::string path;

            bool check_open(SqliteError& error) const
            {
                if (closed || handle.load() == nullptr)
                {
                    error = make_sqlite_error("closed", "database is closed");
                    return false;
                }
                return true;
            }

            bool exec(const std::string& sql, const std::atomic<bool>* cancelled, SqliteError& error);
            bool query(
                const std::string& sql, const ParamSet& params, long long max_rows, QueryResult& out, const std::atomic<bool>* cancelled,
                SqliteError& error);
            bool run(const std::string& sql, const ParamSet& params, RunResult& out, const std::atomic<bool>* cancelled, SqliteError& error);
            bool close();
            bool is_open() const;
        };

        SqliteDb::~SqliteDb()
        {
            close();
        }

        bool SqliteDb::exec(const std::string& sql, const std::atomic<bool>* cancelled, SqliteError& error)
        {
            std::lock_guard<std::mutex> guard(mutex);
            error = {};
            if (!check_open(error))
            {
                return false;
            }
            if (sql.find('\0') != std::string::npos)
            {
                error = make_sqlite_error("invalid_argument", "SQL must not contain a null byte");
                return false;
            }
            ProgressScope progress(handle.load(), cancelled);
            char* message = nullptr;
            const int rc = sqlite3_exec(handle.load(), sql.c_str(), nullptr, nullptr, &message);
            if (rc != SQLITE_OK)
            {
                error = sqlite_error(handle.load(), rc, "could not execute SQL");
                if (message != nullptr)
                {
                    error.message = message;
                    sqlite3_free(message);
                }
                return false;
            }
            if (message != nullptr)
            {
                sqlite3_free(message);
            }
            return true;
        }

        bool SqliteDb::query(
            const std::string& sql, const ParamSet& params, long long max_rows, QueryResult& out, const std::atomic<bool>* cancelled,
            SqliteError& error)
        {
            std::lock_guard<std::mutex> guard(mutex);
            error = {};
            if (!check_open(error))
            {
                return false;
            }
            sqlite3* db = handle.load();
            ProgressScope progress(db, cancelled);
            sqlite3_stmt* statement = nullptr;
            if (!prepare_single_statement(db, sql, statement, error))
            {
                return false;
            }
            bool ok = bind_params(db, statement, params, error);
            if (ok)
            {
                ok = step_query(db, statement, max_rows, out, cancelled, error);
            }
            sqlite3_finalize(statement);
            return ok;
        }

        bool SqliteDb::run(const std::string& sql, const ParamSet& params, RunResult& out, const std::atomic<bool>* cancelled, SqliteError& error)
        {
            std::lock_guard<std::mutex> guard(mutex);
            error = {};
            if (!check_open(error))
            {
                return false;
            }
            sqlite3* db = handle.load();
            ProgressScope progress(db, cancelled);
            sqlite3_stmt* statement = nullptr;
            if (!prepare_single_statement(db, sql, statement, error))
            {
                return false;
            }
            bool ok = bind_params(db, statement, params, error);
            if (ok)
            {
                ok = step_run(db, statement, out, cancelled, error);
            }
            sqlite3_finalize(statement);
            return ok;
        }

        bool SqliteDb::close()
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (closed)
            {
                return false;
            }
            closed = true;
            sqlite3* db = handle.exchange(nullptr);
            if (db != nullptr)
            {
                sqlite3_close_v2(db);
            }
            return true;
        }

        bool SqliteDb::is_open() const
        {
            std::lock_guard<std::mutex> guard(mutex);
            return !closed && handle.load() != nullptr;
        }

        std::shared_ptr<SqliteDb> open_database(const std::string& path, const SqliteOpenOptions& options, SqliteError& error)
        {
            error = {};
            if (path.empty())
            {
                error = make_sqlite_error("invalid_argument", "path must not be empty");
                return nullptr;
            }
            if (path.find('\0') != std::string::npos)
            {
                error = make_sqlite_error("invalid_argument", "path contains a null byte");
                return nullptr;
            }
            int flags = SQLITE_OPEN_FULLMUTEX;
            if (options.read_only)
            {
                flags |= SQLITE_OPEN_READONLY;
            }
            else
            {
                flags |= SQLITE_OPEN_READWRITE;
                if (options.create)
                {
                    flags |= SQLITE_OPEN_CREATE;
                }
            }
            if (options.uri)
            {
                flags |= SQLITE_OPEN_URI;
            }
            sqlite3* handle = nullptr;
            const int rc = sqlite3_open_v2(path.c_str(), &handle, flags, nullptr);
            if (rc != SQLITE_OK)
            {
                error = sqlite_error(handle, rc, "could not open database");
                if (handle != nullptr)
                {
                    sqlite3_close_v2(handle);
                }
                return nullptr;
            }
            auto fail = [&](const SqliteError& failure) -> std::shared_ptr<SqliteDb> {
                sqlite3_close_v2(handle);
                error = failure;
                return nullptr;
            };
            const int busy_rc = sqlite3_busy_timeout(handle, static_cast<int>(options.busy_timeout_ms));
            if (busy_rc != SQLITE_OK)
            {
                return fail(sqlite_error(handle, busy_rc, "could not set busy timeout"));
            }
            auto exec_pragma = [&](const std::string& sql) -> bool {
                char* message = nullptr;
                const int pragma_rc = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message);
                if (pragma_rc != SQLITE_OK)
                {
                    error = sqlite_error(handle, pragma_rc, "could not configure database");
                    if (message != nullptr)
                    {
                        error.message = message;
                        sqlite3_free(message);
                    }
                    return false;
                }
                if (message != nullptr)
                {
                    sqlite3_free(message);
                }
                return true;
            };
            if (!exec_pragma(std::string("PRAGMA foreign_keys = ") + (options.foreign_keys ? "ON" : "OFF")))
            {
                sqlite3_close_v2(handle);
                return nullptr;
            }
            if (!options.journal_mode.empty() && !exec_pragma("PRAGMA journal_mode = " + options.journal_mode))
            {
                sqlite3_close_v2(handle);
                return nullptr;
            }
            std::shared_ptr<SqliteDb> db = std::make_shared<SqliteDb>();
            db->handle.store(handle);
            db->read_only = options.read_only;
            db->foreign_keys = options.foreign_keys;
            db->busy_timeout_ms = options.busy_timeout_ms;
            db->path = path;
            return db;
        }

        struct StatementState
        {
            std::shared_ptr<SqliteDb> db;
            sqlite3_stmt* stmt = nullptr;
            int param_count = 0;
            int column_count = 0;
            std::string sql;
            bool closed = false;

            ~StatementState()
            {
                finalize();
            }

            void finalize()
            {
                std::lock_guard<std::mutex> guard(db->mutex);
                if (stmt != nullptr)
                {
                    sqlite3_finalize(stmt);
                    stmt = nullptr;
                }
                closed = true;
            }
        };

        bool statement_query(
            StatementState& state, const ParamSet& params, long long max_rows, QueryResult& out, const std::atomic<bool>* cancelled,
            SqliteError& error)
        {
            SqliteDb& db = *state.db;
            std::lock_guard<std::mutex> guard(db.mutex);
            error = {};
            sqlite3* handle = db.handle.load();
            if (state.closed || state.stmt == nullptr || db.closed || handle == nullptr)
            {
                error = make_sqlite_error("closed", "statement is closed");
                return false;
            }
            ProgressScope progress(handle, cancelled);
            sqlite3_reset(state.stmt);
            sqlite3_clear_bindings(state.stmt);
            bool ok = bind_params(handle, state.stmt, params, error);
            if (ok)
            {
                ok = step_query(handle, state.stmt, max_rows, out, cancelled, error);
            }
            sqlite3_reset(state.stmt);
            return ok;
        }

        bool statement_run(StatementState& state, const ParamSet& params, RunResult& out, const std::atomic<bool>* cancelled, SqliteError& error)
        {
            SqliteDb& db = *state.db;
            std::lock_guard<std::mutex> guard(db.mutex);
            error = {};
            sqlite3* handle = db.handle.load();
            if (state.closed || state.stmt == nullptr || db.closed || handle == nullptr)
            {
                error = make_sqlite_error("closed", "statement is closed");
                return false;
            }
            ProgressScope progress(handle, cancelled);
            sqlite3_reset(state.stmt);
            sqlite3_clear_bindings(state.stmt);
            bool ok = bind_params(handle, state.stmt, params, error);
            if (ok)
            {
                ok = step_run(handle, state.stmt, out, cancelled, error);
            }
            sqlite3_reset(state.stmt);
            return ok;
        }

        struct SqliteBox
        {
            std::shared_ptr<SqliteDb> db;
        };

        struct StatementBox
        {
            std::shared_ptr<StatementState> state;
        };

        void sqlite_box_destroy(SqliteBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<SqliteDb> db = std::move(box->db);
            box->~SqliteBox();
            if (db)
            {
                db->close();
            }
        }

        int sqlite_box_gc(lua_State* L)
        {
            sqlite_box_destroy(static_cast<SqliteBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void sqlite_box_luau_dtor(lua_State*, void* memory)
        {
            sqlite_box_destroy(static_cast<SqliteBox*>(memory));
        }

        void statement_box_destroy(StatementBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<StatementState> state = std::move(box->state);
            box->~StatementBox();
            if (state)
            {
                state->finalize();
            }
        }

        int statement_box_gc(lua_State* L)
        {
            statement_box_destroy(static_cast<StatementBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void statement_box_luau_dtor(lua_State*, void* memory)
        {
            statement_box_destroy(static_cast<StatementBox*>(memory));
        }

        std::shared_ptr<SqliteDb> check_db(lua_State* L, int index)
        {
            SqliteBox* box = static_cast<SqliteBox*>(luaL_checkudata(L, index, "halite.sqlite.db"));
            return box != nullptr ? box->db : nullptr;
        }

        std::shared_ptr<StatementState> check_statement(lua_State* L, int index)
        {
            StatementBox* box = static_cast<StatementBox*>(luaL_checkudata(L, index, "halite.sqlite.stmt"));
            return box != nullptr ? box->state : nullptr;
        }

        void push_db(lua_State* L, const std::shared_ptr<SqliteDb>& db)
        {
            void* memory = lua_util::new_userdata_box<SqliteBox>(L, &sqlite_box_luau_dtor);
            new (memory) SqliteBox{ db };
            luaL_getmetatable(L, "halite.sqlite.db");
            lua_setmetatable(L, -2);
        }

        void push_statement(lua_State* L, const std::shared_ptr<StatementState>& state)
        {
            void* memory = lua_util::new_userdata_box<StatementBox>(L, &statement_box_luau_dtor);
            new (memory) StatementBox{ state };
            luaL_getmetatable(L, "halite.sqlite.stmt");
            lua_setmetatable(L, -2);
        }

        void push_sql_value(lua_State* L, const SqlValue& value)
        {
            switch (value.type)
            {
                case SqlValue::Type::Null:
                    push_sqlite_null(L);
                    break;
                case SqlValue::Type::Integer:
                    lua_util::push_lua_integer(L, value.integer);
                    break;
                case SqlValue::Type::Real:
                    lua_pushnumber(L, static_cast<lua_Number>(value.real));
                    break;
                case SqlValue::Type::Text:
                case SqlValue::Type::Blob:
                    lua_pushlstring(L, value.bytes.data(), value.bytes.size());
                    break;
            }
        }

        int push_query_result(lua_State* L, const QueryResult& result, bool array_rows)
        {
            lua_createtable(L, static_cast<int>(result.rows.size()), 0);
            for (std::size_t i = 0; i < result.rows.size(); ++i)
            {
                const std::vector<SqlValue>& row = result.rows[i];
                if (array_rows)
                {
                    lua_createtable(L, static_cast<int>(row.size()), 0);
                    for (std::size_t column = 0; column < row.size(); ++column)
                    {
                        push_sql_value(L, row[column]);
                        lua_rawseti(L, -2, static_cast<int>(column) + 1);
                    }
                }
                else
                {
                    lua_createtable(L, 0, static_cast<int>(row.size()));
                    for (std::size_t column = 0; column < row.size(); ++column)
                    {
                        const std::string& name = result.columns[column];
                        lua_pushlstring(L, name.data(), name.size());
                        push_sql_value(L, row[column]);
                        lua_settable(L, -3);
                    }
                }
                lua_rawseti(L, -2, static_cast<int>(i) + 1);
            }
            return 1;
        }

        int push_run_result(lua_State* L, const RunResult& result)
        {
            lua_createtable(L, 0, 2);
            lua_util::push_lua_integer(L, result.changes);
            lua_setfield(L, -2, "changes");
            lua_util::push_lua_integer(L, result.last_insert_rowid);
            lua_setfield(L, -2, "last_insert_rowid");
            return 1;
        }

        using PushFn = std::function<int(lua_State*)>;

        int start_sqlite_async(lua_State* L, OpOptions& options, Runtime::Job job, PushFn push)
        {
            std::shared_ptr<OperationState> state = make_operation(L, "sqlite", options, std::move(push));
            if (!state)
            {
                return sqlite_fail(L, "no runtime", "no runtime");
            }
            std::string code;
            std::string message;
            if (!start_operation(L, state, std::move(job), code, message))
            {
                return sqlite_fail(L, code, message);
            }
            push_operation(L, state);
            return 1;
        }

        int sqlite_blob(lua_State* L)
        {
            std::string data;
            if (!get_string_arg(L, 1, data))
            {
                return sqlite_fail(L, "invalid_argument", "blob data must be a string");
            }
            push_blob_value(L, data);
            return 1;
        }

        int sqlite_open(lua_State* L)
        {
            std::string path;
            if (!get_string_arg(L, 1, path) || path.empty())
            {
                return sqlite_fail(L, "invalid_argument", "path must be a non-empty string");
            }
            SqliteOpenOptions options;
            std::string message;
            if (!parse_open_options(L, 2, options, message))
            {
                return sqlite_fail(L, "invalid_argument", message);
            }
            SqliteError error;
            std::shared_ptr<SqliteDb> db = open_database(path, options, error);
            if (!db)
            {
                return sqlite_fail_error(L, error);
            }
            push_db(L, db);
            return 1;
        }

        int db_exec(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            std::string sql;
            if (!get_string_arg(L, 2, sql))
            {
                return sqlite_fail(L, "invalid_argument", "SQL must be a string");
            }
            OpOptions op_options;
            std::string code;
            std::string message;
            if (!parse_op_options(L, 3, op_options, code, message))
            {
                return sqlite_fail(L, code, message);
            }
            std::shared_ptr<bool> result = std::make_shared<bool>(false);
            PushFn push = [result](lua_State* L) -> int {
                lua_pushboolean(L, *result ? 1 : 0);
                return 1;
            };
            if (op_options.async)
            {
                Runtime::Job job = [db, sql, result](OperationState& state) {
                    SqliteError error;
                    if (!db->exec(sql, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        *result = true;
                        operation_succeed(state);
                    }
                };
                return start_sqlite_async(L, op_options, std::move(job), std::move(push));
            }
            SqliteError error;
            if (!db->exec(sql, nullptr, error))
            {
                return sqlite_fail_sync(L, error);
            }
            *result = true;
            return push(L);
        }

        int db_query(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            std::string sql;
            if (!get_string_arg(L, 2, sql))
            {
                return sqlite_fail(L, "invalid_argument", "SQL must be a string");
            }
            int params_index = 0;
            int options_index = 0;
            if (lua_gettop(L) >= 4 && !lua_isnoneornil(L, 4))
            {
                params_index = 3;
                options_index = 4;
            }
            else if (lua_gettop(L) >= 3 && is_sql_options_table(L, 3))
            {
                options_index = 3;
            }
            else if (lua_gettop(L) >= 3)
            {
                params_index = 3;
            }
            ParamSet params;
            std::string message;
            if (params_index != 0 && !parse_params(L, params_index, params, message))
            {
                return sqlite_fail(L, "invalid_argument", message);
            }
            SqlCallOptions call_options;
            std::string code;
            std::string message2;
            if (!parse_sql_call_options(L, options_index, call_options, code, message2))
            {
                return sqlite_fail(L, code, message2);
            }
            std::shared_ptr<QueryResult> result = std::make_shared<QueryResult>();
            const bool array_rows = call_options.array_rows;
            PushFn push = [result, array_rows](lua_State* L) -> int { return push_query_result(L, *result, array_rows); };
            if (call_options.op.async)
            {
                Runtime::Job job = [db, sql, params = std::move(params), max_rows = call_options.max_rows, result](OperationState& state) {
                    SqliteError error;
                    if (!db->query(sql, params, max_rows, *result, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_sqlite_async(L, call_options.op, std::move(job), std::move(push));
            }
            SqliteError error;
            if (!db->query(sql, params, call_options.max_rows, *result, nullptr, error))
            {
                return sqlite_fail_sync(L, error);
            }
            return push(L);
        }

        int db_run(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            std::string sql;
            if (!get_string_arg(L, 2, sql))
            {
                return sqlite_fail(L, "invalid_argument", "SQL must be a string");
            }
            int params_index = 0;
            int options_index = 0;
            if (lua_gettop(L) >= 4 && !lua_isnoneornil(L, 4))
            {
                params_index = 3;
                options_index = 4;
            }
            else if (lua_gettop(L) >= 3 && is_sql_options_table(L, 3))
            {
                options_index = 3;
            }
            else if (lua_gettop(L) >= 3)
            {
                params_index = 3;
            }
            ParamSet params;
            std::string message;
            if (params_index != 0 && !parse_params(L, params_index, params, message))
            {
                return sqlite_fail(L, "invalid_argument", message);
            }
            SqlCallOptions call_options;
            std::string code;
            std::string message2;
            if (!parse_sql_call_options(L, options_index, call_options, code, message2))
            {
                return sqlite_fail(L, code, message2);
            }
            std::shared_ptr<RunResult> result = std::make_shared<RunResult>();
            PushFn push = [result](lua_State* L) -> int { return push_run_result(L, *result); };
            if (call_options.op.async)
            {
                Runtime::Job job = [db, sql, params = std::move(params), result](OperationState& state) {
                    SqliteError error;
                    if (!db->run(sql, params, *result, &state.cancelled, error))
                    {
                        operation_fail(state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(state);
                    }
                };
                return start_sqlite_async(L, call_options.op, std::move(job), std::move(push));
            }
            SqliteError error;
            if (!db->run(sql, params, *result, nullptr, error))
            {
                return sqlite_fail_sync(L, error);
            }
            return push(L);
        }

        int db_prepare(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            std::string sql;
            if (!get_string_arg(L, 2, sql))
            {
                return sqlite_fail(L, "invalid_argument", "SQL must be a string");
            }
            SqliteError error;
            std::shared_ptr<StatementState> state;
            {
                std::lock_guard<std::mutex> guard(db->mutex);
                error = {};
                if (!db->check_open(error))
                {
                    return sqlite_fail_sync(L, error);
                }
                sqlite3* handle = db->handle.load();
                sqlite3_stmt* statement = nullptr;
                if (!prepare_single_statement(handle, sql, statement, error))
                {
                    return sqlite_fail_sync(L, error);
                }
                state = std::make_shared<StatementState>();
                state->db = db;
                state->stmt = statement;
                state->param_count = sqlite3_bind_parameter_count(statement);
                state->column_count = sqlite3_column_count(statement);
                state->sql = sql;
            }
            push_statement(L, state);
            return 1;
        }

        int db_escape(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            if (db->handle.load() == nullptr)
            {
                return sqlite_fail(L, "closed", "database is closed");
            }
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                return sqlite_fail(L, "invalid_argument", "value must be a string");
            }
            std::size_t length = 0;
            const char* text = lua_tolstring(L, 2, &length);
            if (length > k_max_escape_bytes)
            {
                return sqlite_fail(L, "invalid_argument", "value exceeds the 64 MiB escape limit");
            }
            const std::string_view input(text != nullptr ? text : "", length);
            if (input.find('\0') != std::string_view::npos)
            {
                return sqlite_fail(L, "invalid_argument", "value must not contain a null byte, bind binary data as a parameter");
            }
            std::string escaped;
            escaped.reserve(input.size() + 16);
            for (char character : input)
            {
                if (character == '\'')
                {
                    escaped += "''";
                }
                else
                {
                    escaped.push_back(character);
                }
            }
            lua_pushlstring(L, escaped.data(), escaped.size());
            return 1;
        }

        int db_interrupt(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            sqlite3* handle = db->handle.load();
            if (handle == nullptr)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            sqlite3_interrupt(handle);
            lua_pushboolean(L, 1);
            return 1;
        }

        int db_close(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            lua_pushboolean(L, db->close() ? 1 : 0);
            return 1;
        }

        int db_is_open(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            lua_pushboolean(L, db->is_open() ? 1 : 0);
            return 1;
        }

        int db_info(lua_State* L)
        {
            std::shared_ptr<SqliteDb> db = check_db(L, 1);
            std::lock_guard<std::mutex> guard(db->mutex);
            lua_createtable(L, 0, 6);
            lua_pushlstring(L, db->path.data(), db->path.size());
            lua_setfield(L, -2, "path");
            lua_pushboolean(L, (!db->closed && db->handle.load() != nullptr) ? 1 : 0);
            lua_setfield(L, -2, "open");
            lua_pushboolean(L, db->read_only ? 1 : 0);
            lua_setfield(L, -2, "read_only");
            lua_pushboolean(L, db->foreign_keys ? 1 : 0);
            lua_setfield(L, -2, "foreign_keys");
            lua_util::push_lua_integer(L, db->busy_timeout_ms);
            lua_setfield(L, -2, "busy_timeout_ms");
            lua_pushstring(L, sqlite3_libversion());
            lua_setfield(L, -2, "sqlite_version");
            return 1;
        }

        int stmt_query(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            int params_index = 0;
            int options_index = 0;
            if (lua_gettop(L) >= 3 && !lua_isnoneornil(L, 3))
            {
                params_index = 2;
                options_index = 3;
            }
            else if (lua_gettop(L) >= 2 && is_sql_options_table(L, 2))
            {
                options_index = 2;
            }
            else if (lua_gettop(L) >= 2)
            {
                params_index = 2;
            }
            ParamSet params;
            std::string message;
            if (params_index != 0 && !parse_params(L, params_index, params, message))
            {
                return sqlite_fail(L, "invalid_argument", message);
            }
            SqlCallOptions call_options;
            std::string code;
            std::string message2;
            if (!parse_sql_call_options(L, options_index, call_options, code, message2))
            {
                return sqlite_fail(L, code, message2);
            }
            std::shared_ptr<QueryResult> result = std::make_shared<QueryResult>();
            const bool array_rows = call_options.array_rows;
            PushFn push = [result, array_rows](lua_State* L) -> int { return push_query_result(L, *result, array_rows); };
            if (call_options.op.async)
            {
                Runtime::Job job = [state, params = std::move(params), max_rows = call_options.max_rows, result](OperationState& op_state) {
                    SqliteError error;
                    if (!statement_query(*state, params, max_rows, *result, &op_state.cancelled, error))
                    {
                        operation_fail(op_state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(op_state);
                    }
                };
                return start_sqlite_async(L, call_options.op, std::move(job), std::move(push));
            }
            SqliteError error;
            if (!statement_query(*state, params, call_options.max_rows, *result, nullptr, error))
            {
                return sqlite_fail_sync(L, error);
            }
            return push(L);
        }

        int stmt_run(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            int params_index = 0;
            int options_index = 0;
            if (lua_gettop(L) >= 3 && !lua_isnoneornil(L, 3))
            {
                params_index = 2;
                options_index = 3;
            }
            else if (lua_gettop(L) >= 2 && is_sql_options_table(L, 2))
            {
                options_index = 2;
            }
            else if (lua_gettop(L) >= 2)
            {
                params_index = 2;
            }
            ParamSet params;
            std::string message;
            if (params_index != 0 && !parse_params(L, params_index, params, message))
            {
                return sqlite_fail(L, "invalid_argument", message);
            }
            SqlCallOptions call_options;
            std::string code;
            std::string message2;
            if (!parse_sql_call_options(L, options_index, call_options, code, message2))
            {
                return sqlite_fail(L, code, message2);
            }
            std::shared_ptr<RunResult> result = std::make_shared<RunResult>();
            PushFn push = [result](lua_State* L) -> int { return push_run_result(L, *result); };
            if (call_options.op.async)
            {
                Runtime::Job job = [state, params = std::move(params), result](OperationState& op_state) {
                    SqliteError error;
                    if (!statement_run(*state, params, *result, &op_state.cancelled, error))
                    {
                        operation_fail(op_state, error.code, error.message);
                    }
                    else
                    {
                        operation_succeed(op_state);
                    }
                };
                return start_sqlite_async(L, call_options.op, std::move(job), std::move(push));
            }
            SqliteError error;
            if (!statement_run(*state, params, *result, nullptr, error))
            {
                return sqlite_fail_sync(L, error);
            }
            return push(L);
        }

        int stmt_close(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            {
                std::lock_guard<std::mutex> guard(state->db->mutex);
                if (state->closed)
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                state->closed = true;
                if (state->stmt != nullptr)
                {
                    sqlite3_finalize(state->stmt);
                    state->stmt = nullptr;
                }
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int stmt_param_count(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            lua_util::push_lua_integer(L, state->param_count);
            return 1;
        }

        int stmt_column_count(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            lua_util::push_lua_integer(L, state->column_count);
            return 1;
        }

        int stmt_sql(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            lua_pushlstring(L, state->sql.data(), state->sql.size());
            return 1;
        }

        int stmt_is_closed(lua_State* L)
        {
            std::shared_ptr<StatementState> state = check_statement(L, 1);
            std::lock_guard<std::mutex> guard(state->db->mutex);
            lua_pushboolean(L, (state->closed || state->db->closed) ? 1 : 0);
            return 1;
        }

        void ensure_sqlite_metatables(lua_State* L)
        {
            ensure_blob_metatable(L);

            if (luaL_newmetatable(L, "halite.sqlite.db") != 0)
            {
                lua_pushcclosure(L, &sqlite_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 10);
                lua_pushcclosure(L, &db_exec, 0);
                lua_setfield(L, -2, "exec");
                lua_pushcclosure(L, &db_query, 0);
                lua_setfield(L, -2, "query");
                lua_pushcclosure(L, &db_run, 0);
                lua_setfield(L, -2, "run");
                lua_pushcclosure(L, &db_prepare, 0);
                lua_setfield(L, -2, "prepare");
                lua_pushcclosure(L, &db_escape, 0);
                lua_setfield(L, -2, "escape");
                lua_pushcclosure(L, &db_interrupt, 0);
                lua_setfield(L, -2, "interrupt");
                lua_pushcclosure(L, &db_close, 0);
                lua_setfield(L, -2, "close");
                lua_pushcclosure(L, &db_is_open, 0);
                lua_setfield(L, -2, "is_open");
                lua_pushcclosure(L, &db_info, 0);
                lua_setfield(L, -2, "info");
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);

            if (luaL_newmetatable(L, "halite.sqlite.stmt") != 0)
            {
                lua_pushcclosure(L, &statement_box_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_createtable(L, 0, 7);
                lua_pushcclosure(L, &stmt_query, 0);
                lua_setfield(L, -2, "query");
                lua_pushcclosure(L, &stmt_run, 0);
                lua_setfield(L, -2, "run");
                lua_pushcclosure(L, &stmt_close, 0);
                lua_setfield(L, -2, "close");
                lua_pushcclosure(L, &stmt_param_count, 0);
                lua_setfield(L, -2, "param_count");
                lua_pushcclosure(L, &stmt_column_count, 0);
                lua_setfield(L, -2, "column_count");
                lua_pushcclosure(L, &stmt_sql, 0);
                lua_setfield(L, -2, "sql");
                lua_pushcclosure(L, &stmt_is_closed, 0);
                lua_setfield(L, -2, "is_closed");
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
        }
    } // namespace

    void sqlite_push_module(lua_State* L)
    {
        ensure_sqlite_metatables(L);
        lua_createtable(L, 0, 4);
        lua_pushcclosure(L, &sqlite_open, 0);
        lua_setfield(L, -2, "open");
        lua_pushcclosure(L, &sqlite_blob, 0);
        lua_setfield(L, -2, "blob");
        push_sqlite_null(L);
        lua_setfield(L, -2, "null");
        lua_pushstring(L, sqlite3_libversion());
        lua_setfield(L, -2, "version");
    }
} // namespace halite
