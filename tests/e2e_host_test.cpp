#ifndef NOMINMAX
    #define NOMINMAX
#endif
#if defined(_WIN32)
    #include <windows.h>
#else
    #include <dlfcn.h>
    #include <unistd.h>
#endif

#include "dyn_sol/dyn_sol.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#ifndef HALITE_HOST_VERSION
    #define HALITE_HOST_VERSION 51
#endif

namespace
{
    int detect_runtime_version(const std::string& name)
    {
        std::string lower = name;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (lower.find("luau") != std::string::npos)
            return 750;
        if (lower.find("55") != std::string::npos)
            return 55;
        if (lower.find("54") != std::string::npos)
            return 54;
        if (lower.find("53") != std::string::npos)
            return 53;
        if (lower.find("52") != std::string::npos)
            return 52;
        if (lower.find("51") != std::string::npos || lower.find("jit") != std::string::npos)
            return 51;
        return 0;
    }

    const char* version_label(int version)
    {
        switch (version)
        {
            case 52:
                return "5.2";
            case 53:
                return "5.3";
            case 54:
                return "5.4";
            case 55:
                return "5.5";
            case 750:
                return "Luau";
            default:
                return "5.1/LuaJIT";
        }
    }

#if defined(_WIN32)
    using library_handle = HMODULE;

    library_handle open_library(const char* path)
    {
        return LoadLibraryA(path);
    }

    void* find_symbol(library_handle handle, const char* name)
    {
        return reinterpret_cast<void*>(GetProcAddress(handle, name));
    }
#else
    using library_handle = void*;

    library_handle open_library(const char* path)
    {
        return dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }

    void* find_symbol(library_handle handle, const char* name)
    {
        return dlsym(handle, name);
    }
#endif

    std::string executable_dir(const char* argv0)
    {
#if defined(_WIN32)
        char buffer[MAX_PATH] = {};
        DWORD len = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
        std::string path(buffer, buffer + (len < MAX_PATH ? len : MAX_PATH));
#else
        char buffer[4096] = {};
        ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        std::string path(buffer, buffer + (len > 0 ? len : 0));
        if (path.empty())
        {
            path = argv0;
        }
#endif
        const std::size_t slash = path.find_last_of("/\\");
        if (slash == std::string::npos)
        {
            return ".";
        }
        return path.substr(0, slash);
    }

    const char* env_or_null(const char* name)
    {
        const char* value = std::getenv(name);
        if (value == nullptr || value[0] == '\0')
        {
            return nullptr;
        }
        return value;
    }

    bool file_exists(const std::string& path)
    {
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr)
        {
            return false;
        }
        std::fclose(file);
        return true;
    }

    std::string guess_module(const std::string& lua_path, const std::string& exe_dir)
    {
        std::string lower = lua_path;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        std::string tag = "vjit";
        if (lower.find("luau") != std::string::npos)
            tag = "vluau";
        else if (lower.find("55") != std::string::npos)
            tag = "v55";
        else if (lower.find("54") != std::string::npos)
            tag = "v54";
        else if (lower.find("53") != std::string::npos)
            tag = "v53";
        else if (lower.find("52") != std::string::npos)
            tag = "v52";
        else if (lower.find("51") != std::string::npos || lower.find("jit") != std::string::npos)
            tag = "vjit";

#if defined(_WIN32)
    #if defined(_WIN64)
        const char* arch = "win64";
    #else
        const char* arch = "win86";
    #endif
        const char* ext = ".dll";
#else
    #if defined(__aarch64__)
        const char* arch = "linuxarm64";
    #elif defined(__arm__)
        const char* arch = "linuxarm";
    #else
        const char* arch = "linux64";
    #endif
        const char* ext = ".so";
#endif
        const std::string candidate = exe_dir + "/halite_" + tag + "_" + arch + ext;
        if (file_exists(candidate))
        {
            return candidate;
        }
        return std::string();
    }

#if HALITE_HOST_VERSION == 750 || defined(DYN_SOL_USE_LUAU)
    int luau_collectgarbage(lua_State* L)
    {
        const char* option = lua_tostring(L, 1);
        if (option == nullptr || std::strcmp(option, "collect") == 0 || std::strcmp(option, "step") == 0)
        {
            lua_gc(L, LUA_GCCOLLECT, 0);
        }
        lua_pushinteger(L, 0);
        return 1;
    }

    void install_luau_shims(lua_State* L)
    {
        lua_pushcclosure(L, &luau_collectgarbage, 0);
        lua_setglobal(L, "collectgarbage");
    }
#endif
} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    std::string lua_path;
    std::string module_path;
    std::string script_path;
    bool want_gmod_close = false;
    int cycles = 1;

    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--lua") == 0 && i + 1 < argc)
        {
            lua_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--module") == 0 && i + 1 < argc)
        {
            module_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--script") == 0 && i + 1 < argc)
        {
            script_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--gmod-close") == 0)
        {
            want_gmod_close = true;
        }
        else if (std::strcmp(argv[i], "--cycles") == 0 && i + 1 < argc)
        {
            cycles = std::atoi(argv[++i]);
        }
    }
    if (cycles < 1)
    {
        std::printf("FAIL: --cycles must be positive\n");
        return 1;
    }

    if (lua_path.empty())
    {
        if (const char* env = env_or_null("HALITE_TEST_LUA"))
            lua_path = env;
    }
    if (module_path.empty())
    {
        if (const char* env = env_or_null("HALITE_TEST_MODULE"))
            module_path = env;
    }
    if (script_path.empty())
    {
        if (const char* env = env_or_null("HALITE_TEST_SCRIPT"))
            script_path = env;
    }

    if (lua_path.empty())
    {
        std::printf("SKIP: no Lua shared library provided. Pass --lua, -DHALITE_TEST_LUA, or HALITE_TEST_LUA.\n");
        return 0;
    }
    std::string lua_name = lua_path;
    const std::size_t lua_name_slash = lua_name.find_last_of("/\\");
    if (lua_name_slash != std::string::npos)
    {
        lua_name = lua_name.substr(lua_name_slash + 1);
    }
    const int runtime_version = detect_runtime_version(lua_name);
    if (runtime_version != 0 && runtime_version != HALITE_HOST_VERSION)
    {
        std::printf(
            "SKIP: this host and its DynSOL table are built for the Lua %s ABI; %s is a Lua %s runtime.\n", version_label(HALITE_HOST_VERSION),
            lua_path.c_str(), version_label(runtime_version));
        return 0;
    }
    if (script_path.empty())
    {
        std::printf("FAIL: no script provided. Pass --script or HALITE_TEST_SCRIPT.\n");
        return 1;
    }

    const std::string exe_dir = executable_dir(argv[0]);
    if (module_path.empty())
    {
        module_path = guess_module(lua_path, exe_dir);
    }
    if (module_path.empty())
    {
        std::printf("FAIL: no module provided. Pass --module or HALITE_TEST_MODULE.\n");
        return 1;
    }

    std::string error;
    if (!dyn_sol::load_from_path(lua_path.c_str(), &error) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: could not bind Lua from %s: %s\n", lua_path.c_str(), error.c_str());
        return 1;
    }

    std::printf("lua:    %s\n", lua_path.c_str());
    std::printf("module: %s\n", module_path.c_str());
    std::printf("script: %s\n", script_path.c_str());

    library_handle module = open_library(module_path.c_str());
    if (module == nullptr)
    {
        std::printf("FAIL: could not load module %s\n", module_path.c_str());
        return 1;
    }
    using open_function = int (*)(lua_State*);
    open_function module_open = reinterpret_cast<open_function>(find_symbol(module, "luaopen_halite"));
    if (module_open == nullptr)
    {
        std::printf("FAIL: module does not export luaopen_halite\n");
        return 1;
    }

    std::ifstream script_stream(script_path, std::ios::binary);
    if (!script_stream)
    {
        std::printf("FAIL: could not open script %s\n", script_path.c_str());
        return 1;
    }
    const std::string script_source((std::istreambuf_iterator<char>(script_stream)), std::istreambuf_iterator<char>());
    const std::string chunk_name = "@" + script_path;

    for (int cycle = 0; cycle < cycles; ++cycle)
    {
        lua_State* L = luaL_newstate();
        if (L == nullptr)
        {
            std::printf("FAIL: luaL_newstate returned null\n");
            return 1;
        }
        luaL_openlibs(L);
#if HALITE_HOST_VERSION == 750 || defined(DYN_SOL_USE_LUAU)
        install_luau_shims(L);
#endif
        const int results = module_open(L);
        if (results != 1)
        {
            std::printf("FAIL: luaopen_halite did not return the module table\n");
            lua_close(L);
            return 1;
        }
        lua_pop(L, 1);

        lua_getglobal(L, "halite");
        const bool halite_present = lua_istable(L, -1) != 0;
        lua_pop(L, 1);
        if (!halite_present)
        {
            std::printf("FAIL: global halite table was not installed\n");
            lua_close(L);
            return 1;
        }

        lua_pushstring(L, module_path.c_str());
        lua_setglobal(L, "HALITE_MODULE_PATH");

        if (luaL_loadbuffer(L, script_source.data(), script_source.size(), chunk_name.c_str()) != 0)
        {
            const char* message = lua_tolstring(L, -1, nullptr);
            std::printf("FAIL: could not load script: %s\n", message != nullptr ? message : "<non-string error>");
            lua_close(L);
            return 1;
        }
        if (lua_pcall(L, 0, 0, 0) != 0)
        {
            const char* message = lua_tolstring(L, -1, nullptr);
            std::printf("FAIL: script error: %s\n", message != nullptr ? message : "<non-string error>");
            lua_close(L);
            return 1;
        }

        if (want_gmod_close)
        {
            using close_function = int (*)(lua_State*);
            close_function module_close = reinterpret_cast<close_function>(find_symbol(module, "gmod13_close"));
            if (cycle == 0)
            {
                std::printf("gmod-close: %s\n", module_close != nullptr ? "invoked" : "not exported");
            }
            if (module_close != nullptr)
            {
                module_close(L);
            }
        }
        lua_close(L);
    }

    std::printf("E2E_PASS\n");
    return 0;
}
