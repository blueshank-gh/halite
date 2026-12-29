#pragma once

#include "dyn_sol/dyn_sol.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace halite
{
    namespace lua_util
    {
        inline int abs_index(lua_State* L, int index)
        {
            return index > 0 || index <= LUA_REGISTRYINDEX ? index : lua_gettop(L) + index + 1;
        }

        inline std::size_t table_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54) || defined(DYN_SOL_USE_LUA55)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
        }

        inline bool number_to_int64(lua_Number raw, long long& out)
        {
            const double value = static_cast<double>(raw);
            if (!std::isfinite(value) || value != std::floor(value))
            {
                return false;
            }
            if (value < -9007199254740992.0 || value > 9007199254740992.0)
            {
                return false;
            }
            out = static_cast<long long>(value);
            return true;
        }

        inline bool lua_to_int64(lua_State* L, int index, long long& out)
        {
            if (lua_type(L, index) != LUA_TNUMBER)
            {
                return false;
            }
#if defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54) || defined(DYN_SOL_USE_LUA55)
            if (lua_isinteger(L, index))
            {
                out = static_cast<long long>(lua_tointeger(L, index));
                return true;
            }
#endif
            return number_to_int64(lua_tonumber(L, index), out);
        }

        inline long long check_lua_int64(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUAU)
            const double value = static_cast<double>(luaL_checknumber(L, index));
            if (!std::isfinite(value) || value != std::floor(value))
            {
                luaL_argerror(L, index, "number has no integer representation");
                return 0;
            }
            if (value < -9007199254740992.0 || value > 9007199254740992.0)
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<long long>(value);
#else
            if constexpr (sizeof(lua_Integer) < sizeof(long long))
            {
                const double value = static_cast<double>(luaL_checknumber(L, index));
                if (!std::isfinite(value) || value != std::floor(value))
                {
                    luaL_argerror(L, index, "number has no integer representation");
                    return 0;
                }
                if (value < -9007199254740992.0 || value > 9007199254740992.0)
                {
                    luaL_argerror(L, index, "integer out of range");
                    return 0;
                }
                return static_cast<long long>(value);
            }
            else
            {
                return static_cast<long long>(luaL_checkinteger(L, index));
            }
#endif
        }

        inline int check_lua_int32(lua_State* L, int index)
        {
            const long long value = check_lua_int64(L, index);
            if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max())
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<int>(value);
        }

        inline void push_lua_integer(lua_State* L, long long value)
        {
#if defined(DYN_SOL_USE_LUAU)
            lua_pushnumber(L, static_cast<lua_Number>(value));
#else
            if (value >= static_cast<long long>(std::numeric_limits<lua_Integer>::min())
                && value <= static_cast<long long>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
#endif
        }

        inline void push_lua_unsigned(lua_State* L, unsigned long long value)
        {
#if defined(DYN_SOL_USE_LUAU)
            lua_pushnumber(L, static_cast<lua_Number>(value));
#else
            if (value <= static_cast<unsigned long long>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
#endif
        }

        inline void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        inline bool option_bool(lua_State* L, int table_index, const char* name, bool fallback, bool& out, std::string& error)
        {
            out = fallback;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TBOOLEAN)
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be a boolean";
                return false;
            }
            out = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            return true;
        }

        inline bool option_integer(
            lua_State* L, int table_index, const char* name, long long fallback, long long min_value, long long max_value, long long& out,
            bool& present, std::string& error)
        {
            out = fallback;
            present = false;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            long long value = 0;
            if (!lua_to_int64(L, -1, value))
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be an integer";
                return false;
            }
            lua_pop(L, 1);
            if (value < min_value || value > max_value)
            {
                error = std::string(name) + " is out of range";
                return false;
            }
            out = value;
            present = true;
            return true;
        }

        inline bool option_string(lua_State* L, int table_index, const char* name, std::string& out, bool& present, std::string& error)
        {
            out.clear();
            present = false;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TSTRING)
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be a string";
                return false;
            }
            std::size_t length = 0;
            const char* data = lua_tolstring(L, -1, &length);
            out.assign(data != nullptr ? data : "", length);
            lua_pop(L, 1);
            present = true;
            return true;
        }

        template<typename Box, typename Dtor> inline void* new_userdata_box(lua_State* L, Dtor dtor)
        {
#if defined(DYN_SOL_USE_LUAU)
            return lua_newuserdatadtor(L, sizeof(Box), dtor);
#else
            (void)dtor;
    #if defined(DYN_SOL_USE_LUA54) || defined(DYN_SOL_USE_LUA55)
            return lua_newuserdatauv(L, sizeof(Box), 0);
    #else
            return lua_newuserdata(L, sizeof(Box));
    #endif
#endif
        }

        template<typename Box> void simple_box_luau_dtor(lua_State*, void* memory)
        {
            static_cast<Box*>(memory)->~Box();
        }
    } // namespace lua_util
} // namespace halite
