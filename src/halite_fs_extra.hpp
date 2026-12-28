#pragma once

#include "dyn_sol/dyn_sol.hpp"

namespace halite
{
    void fs_push_metadata(lua_State* L);
    void fs_push_stream(lua_State* L);
} // namespace halite
