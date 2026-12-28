#include "halite_runtime.hpp"

#include "halite_lua_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <utility>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <bcrypt.h>
#endif

namespace halite
{
    namespace
    {
        thread_local bool t_in_runtime = false;

        constexpr const char* k_runtime_registry_key = "halite.runtime.sentinel";
        constexpr const char* k_sentinel_metatable = "halite.runtime.sentinel";
        constexpr const char* k_operation_metatable = "halite.operation";
        constexpr const char* k_await_context_metatable = "halite.await.context";

        struct RuntimeSentinel
        {
            std::shared_ptr<Runtime> runtime;
        };

        struct OperationBox
        {
            std::shared_ptr<OperationState> state;
        };

        struct AwaitContext
        {
            lua_State* co = nullptr;
            bool alive = true;
            bool pending = false;
            int nargs = 0;
        };

        struct AwaitContextBox
        {
            std::shared_ptr<AwaitContext> context;
        };

        struct RuntimeCallbackGuard
        {
            bool previous = false;

            RuntimeCallbackGuard()
                : previous(t_in_runtime)
            {
                t_in_runtime = true;
            }

            ~RuntimeCallbackGuard()
            {
                t_in_runtime = previous;
            }
        };

        int operation_await_thunk(lua_State* L);

        bool is_valid_ref(int ref)
        {
            return ref != LUA_NOREF && ref != LUA_REFNIL;
        }

        std::string truncate_message(std::string text)
        {
            if (text.size() > k_max_callback_error_message_bytes)
            {
                text.resize(k_max_callback_error_message_bytes);
            }
            return text;
        }

        void retire_operation_box(OperationBox* box)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<OperationState> state = std::move(box->state);
            box->~OperationBox();
            if (!state)
            {
                return;
            }
            if (auto runtime = state->runtime.lock())
            {
                runtime->retire_operation(state);
            }
            else
            {
                state->cancelled.store(true, std::memory_order_release);
                state->closed.store(true, std::memory_order_release);
            }
        }

        int operation_box_gc(lua_State* L)
        {
            retire_operation_box(static_cast<OperationBox*>(lua_touserdata(L, 1)));
            return 0;
        }

        void operation_box_luau_dtor(lua_State*, void* memory)
        {
            retire_operation_box(static_cast<OperationBox*>(memory));
        }

        void runtime_sentinel_destroy(RuntimeSentinel* box, lua_State* L)
        {
            if (box == nullptr)
            {
                return;
            }
            std::shared_ptr<Runtime> runtime = std::move(box->runtime);
            box->~RuntimeSentinel();
            if (runtime)
            {
                runtime->shutdown(L);
            }
        }

        int runtime_sentinel_gc(lua_State* L)
        {
            runtime_sentinel_destroy(static_cast<RuntimeSentinel*>(lua_touserdata(L, 1)), L);
            return 0;
        }

        void runtime_sentinel_luau_dtor(lua_State*, void* memory)
        {
            runtime_sentinel_destroy(static_cast<RuntimeSentinel*>(memory), nullptr);
        }

        void ensure_sentinel_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, k_sentinel_metatable) != 0)
            {
                lua_pushcclosure(L, &runtime_sentinel_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        RuntimeSentinel* fetch_sentinel(lua_State* L)
        {
            lua_getfield(L, LUA_REGISTRYINDEX, k_runtime_registry_key);
            RuntimeSentinel* box = nullptr;
            if (lua_type(L, -1) == LUA_TUSERDATA)
            {
                box = static_cast<RuntimeSentinel*>(lua_touserdata(L, -1));
            }
            lua_pop(L, 1);
            return box;
        }

        int push_operation_success(lua_State* L, OperationState& state)
        {
            if (!state.push_success)
            {
                lua_pushboolean(L, 1);
                return 1;
            }
            const int top = lua_gettop(L);
            try
            {
                return state.push_success(L);
            }
            catch (const std::exception& exception)
            {
                lua_settop(L, top);
                push_error_table(L, "internal", exception.what(), state.module.c_str());
                return 1;
            }
            catch (...)
            {
                lua_settop(L, top);
                push_error_table(L, "internal", "operation result error", state.module.c_str());
                return 1;
            }
        }

        void push_operation_error(lua_State* L, const OperationState& state, bool with_nil)
        {
            if (with_nil)
            {
                lua_pushnil(L);
            }
            push_error_table(L, state.error_code.c_str(), state.error_message, state.module.c_str());
        }

        void invoke_await_callback(lua_State* L, OperationState& state, int ref, int status)
        {
            const int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            int nargs = 0;
            if (status == 1)
            {
                nargs = push_operation_success(L, state);
            }
            else
            {
                push_operation_error(L, state, true);
                nargs = 2;
            }
            pcall_callback(L, nargs, 0, "await");
            lua_settop(L, top);
        }

        void invoke_result_callback(lua_State* L, OperationState& state, int ref, int status)
        {
            const int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            int nargs = 0;
            if (status == 1)
            {
                nargs = push_operation_success(L, state);
            }
            else
            {
                push_operation_error(L, state, false);
                nargs = 1;
            }
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        int operation_await_thunk(lua_State* L)
        {
            OperationBox* box = static_cast<OperationBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            std::shared_ptr<OperationState> state = box != nullptr ? box->state : nullptr;
            if (lua_type(L, 1) != LUA_TFUNCTION)
            {
                lua_pushliteral(L, "await requires a resume function");
                lua_error(L);
                return 0;
            }
            if (!state || state->closed.load() || state->cancelled.load())
            {
                const int top = lua_gettop(L);
                lua_pushvalue(L, 1);
                lua_pushnil(L);
                push_error_table(L, "closed", "operation is closed", state ? state->module.c_str() : "halite");
                pcall_callback(L, 2, 0, "await");
                lua_settop(L, top);
                return 0;
            }
            const int status = state->status.load(std::memory_order_acquire);
            if (status == 1 || status == 2)
            {
                const int top = lua_gettop(L);
                lua_pushvalue(L, 1);
                int nargs = 0;
                if (status == 1)
                {
                    nargs = push_operation_success(L, *state);
                }
                else
                {
                    push_operation_error(L, *state, true);
                    nargs = 2;
                }
                pcall_callback(L, nargs, 0, "await");
                lua_settop(L, top);
                return 0;
            }
            unref_ref(L, state->await_ref);
            lua_pushvalue(L, 1);
            state->await_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            return 0;
        }

        int await_context_gc(lua_State* L)
        {
            AwaitContextBox* box = static_cast<AwaitContextBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~AwaitContextBox();
            }
            return 0;
        }

        void ensure_await_context_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, k_await_context_metatable) != 0)
            {
                lua_pushcclosure(L, &await_context_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void push_await_context(lua_State* L, const std::shared_ptr<AwaitContext>& context)
        {
            ensure_await_context_metatable(L);
            void* memory = lua_util::new_userdata_box<AwaitContextBox>(L, &lua_util::simple_box_luau_dtor<AwaitContextBox>);
            new (memory) AwaitContextBox{ context };
            luaL_getmetatable(L, k_await_context_metatable);
            lua_setmetatable(L, -2);
        }

        int await_resume(lua_State* L)
        {
            AwaitContextBox* box = static_cast<AwaitContextBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            std::shared_ptr<AwaitContext> context = box != nullptr ? box->context : nullptr;
            if (!context || !context->alive || context->pending)
            {
                return 0;
            }
            const int nargs = lua_gettop(L);
            if (nargs > 0)
            {
                lua_xmove(L, context->co, nargs);
            }
            context->nargs = nargs;
            context->pending = true;
            return 0;
        }

        int resume_coroutine(lua_State* co, int nargs)
        {
#if defined(DYN_SOL_USE_LUAU)
            return lua_resume(co, nullptr, nargs);
#elif defined(DYN_SOL_USE_LUA54)
            int nresults = 0;
            return lua_resume(co, nullptr, nargs, &nresults);
#elif defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53)
            return lua_resume(co, nullptr, nargs);
#else
            return lua_resume(co, nargs);
#endif
        }

        void extract_coroutine_error(lua_State* co, std::string& message, std::string& traceback)
        {
            message = "coroutine error";
            if (co != nullptr && lua_gettop(co) >= 1)
            {
                message = lua_error_message(co, -1);
            }
            traceback = message;
            if (co != nullptr)
            {
                lua_getglobal(co, "debug");
                if (lua_istable(co, -1))
                {
                    lua_getfield(co, -1, "traceback");
                    if (lua_isfunction(co, -1))
                    {
                        lua_pushlstring(co, message.data(), message.size());
                        if (lua_pcall(co, 1, 1, 0) == 0)
                        {
                            traceback = lua_error_message(co, -1);
                        }
                    }
                }
                lua_settop(co, 0);
            }
        }

        void pump_runtime_once(lua_State* L)
        {
            if (t_in_runtime)
            {
                return;
            }
            std::shared_ptr<Runtime> runtime = get_runtime(L);
            if (!runtime)
            {
                return;
            }
            RuntimeCallbackGuard guard;
            runtime->pump(L, runtime->pump_max_events);
        }

        void wait_for_await_work(
            lua_State* L, const std::shared_ptr<Runtime>& runtime, bool has_timeout, std::chrono::steady_clock::time_point deadline)
        {
            if (runtime)
            {
                runtime->wait_for_work(has_timeout, deadline, false);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        bool parse_timeout(lua_State* L, int index, bool clamp_negative, bool& has_timeout, double& timeout)
        {
            has_timeout = false;
            timeout = 0.0;
            if (lua_isnoneornil(L, index))
            {
                return true;
            }
            if (lua_type(L, index) != LUA_TNUMBER)
            {
                return false;
            }
            timeout = static_cast<double>(lua_tonumber(L, index));
            if (!std::isfinite(timeout))
            {
                return false;
            }
            if (timeout < 0.0)
            {
                if (!clamp_negative)
                {
                    return false;
                }
                timeout = 0.0;
            }
            has_timeout = true;
            return true;
        }

        std::chrono::steady_clock::time_point deadline_from_timeout(bool has_timeout, double timeout)
        {
            if (!has_timeout)
            {
                return std::chrono::steady_clock::time_point{};
            }
            return std::chrono::steady_clock::now()
                + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(timeout));
        }

        int await_operation_blocking(lua_State* L, OperationState* state)
        {
            bool has_timeout = false;
            double timeout = 0.0;
            if (!parse_timeout(L, 2, false, has_timeout, timeout))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            const auto deadline = deadline_from_timeout(has_timeout, timeout);
            std::shared_ptr<Runtime> runtime = state->runtime.lock();
            for (;;)
            {
                if (state->closed.load() || state->cancelled.load())
                {
                    lua_pushnil(L);
                    push_error_table(L, "closed", "operation is closed", state->module.c_str());
                    return 2;
                }
                const int status = state->status.load(std::memory_order_acquire);
                if (status == 1)
                {
                    return push_operation_success(L, *state);
                }
                if (status == 2)
                {
                    push_operation_error(L, *state, true);
                    return 2;
                }
                if (has_timeout && std::chrono::steady_clock::now() >= deadline)
                {
                    lua_pushnil(L);
                    push_error_table(L, "timeout", "await timeout", "util");
                    return 2;
                }
                if (runtime && !runtime->closed.load())
                {
                    RuntimeCallbackGuard guard;
                    runtime->pump(L, runtime->pump_max_events);
                }
                if (state->closed.load() || state->cancelled.load())
                {
                    lua_pushnil(L);
                    push_error_table(L, "closed", "operation is closed", state->module.c_str());
                    return 2;
                }
                const int after = state->status.load(std::memory_order_acquire);
                if (after == 1)
                {
                    return push_operation_success(L, *state);
                }
                if (after == 2)
                {
                    push_operation_error(L, *state, true);
                    return 2;
                }
                if (has_timeout && std::chrono::steady_clock::now() >= deadline)
                {
                    lua_pushnil(L);
                    push_error_table(L, "timeout", "await timeout", "util");
                    return 2;
                }
                wait_for_await_work(L, runtime, has_timeout, deadline);
            }
        }

        void push_stats_table(lua_State* L, const RuntimeStats& stats, bool include_drained, std::size_t drained)
        {
            lua_createtable(L, 0, 12);
            lua_util::push_lua_unsigned(L, stats.queued);
            lua_setfield(L, -2, "queued");
            lua_util::push_lua_unsigned(L, stats.active);
            lua_setfield(L, -2, "active");
            lua_util::push_lua_unsigned(L, stats.completions);
            lua_setfield(L, -2, "completions");
            lua_util::push_lua_unsigned(L, stats.capacity);
            lua_setfield(L, -2, "capacity");
            lua_util::push_lua_unsigned(L, stats.max_events);
            lua_setfield(L, -2, "max_events");
            lua_util::push_lua_unsigned(L, stats.io_workers);
            lua_setfield(L, -2, "io_workers");
            lua_util::push_lua_unsigned(L, stats.operations);
            lua_setfield(L, -2, "operations");
            lua_util::push_lua_unsigned(L, stats.errors_pending);
            lua_setfield(L, -2, "errors_pending");
            lua_util::push_lua_unsigned(L, stats.errors_dropped);
            lua_setfield(L, -2, "errors_dropped");
            lua_util::push_lua_unsigned(L, stats.errors_total);
            lua_setfield(L, -2, "errors_total");
            if (include_drained)
            {
                lua_util::push_lua_unsigned(L, drained);
                lua_setfield(L, -2, "drained");
            }
        }

        void push_callback_error_table(lua_State* L, const CallbackError& error)
        {
            lua_createtable(L, 0, 2);
            lua_pushlstring(L, error.source.data(), error.source.size());
            lua_setfield(L, -2, "source");
            lua_pushlstring(L, error.message.data(), error.message.size());
            lua_setfield(L, -2, "message");
        }

        int push_and_dispatch_errors(lua_State* L, Runtime& runtime)
        {
            std::vector<CallbackError> batch;
            {
                std::lock_guard<std::mutex> lock(runtime.state_mutex);
                batch.swap(runtime.errors);
                runtime.errors_bytes = 0;
            }
            lua_createtable(L, static_cast<int>(batch.size()), 0);
            const int array_index = lua_gettop(L);
            for (std::size_t i = 0; i < batch.size(); ++i)
            {
                push_callback_error_table(L, batch[i]);
                lua_rawseti(L, array_index, static_cast<int>(i + 1));
                const int handler_ref = runtime.on_error_ref;
                if (is_valid_ref(handler_ref))
                {
                    const int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, handler_ref);
                    if (lua_isfunction(L, -1))
                    {
                        push_callback_error_table(L, batch[i]);
                        pcall_callback(L, 1, 0, "on_error");
                    }
                    lua_settop(L, top);
                }
            }
            return 1;
        }

        bool parse_pump_options(lua_State* L, int index, std::size_t default_max_events, std::size_t& max_events, std::string& error)
        {
            max_events = default_max_events;
            if (lua_isnoneornil(L, index))
            {
                return true;
            }
            if (lua_type(L, index) != LUA_TTABLE)
            {
                error = "options must be a table";
                return false;
            }
            long long value = 0;
            bool present = false;
            if (!lua_util::option_integer(
                    L, index, "max_events", static_cast<long long>(default_max_events), 1, static_cast<long long>(k_limit_max_events), value, present,
                    error))
            {
                return false;
            }
            if (present)
            {
                max_events = static_cast<std::size_t>(value);
            }
            return true;
        }

        std::size_t auto_io_workers()
        {
            const unsigned int budget = std::thread::hardware_concurrency();
            if (budget <= 1)
            {
                return 0;
            }
            if (budget == 2)
            {
                return 1;
            }
            return std::min<std::size_t>(8, std::max<std::size_t>(1, budget / 2));
        }
    } // namespace

    void unref_ref(lua_State* L, int& ref)
    {
        if (L != nullptr && is_valid_ref(ref))
        {
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        ref = LUA_NOREF;
    }

    std::string lua_error_message(lua_State* L, int index)
    {
        if (L == nullptr)
        {
            return "<no lua state>";
        }
        index = lua_util::abs_index(L, index);
        const int type = lua_type(L, index);
        if (type == LUA_TSTRING || type == LUA_TNUMBER)
        {
            std::size_t length = 0;
            const char* text = lua_tolstring(L, index, &length);
            if (text != nullptr)
            {
                return std::string(text, length);
            }
        }
        switch (type)
        {
            case LUA_TNIL:
                return "nil";
            case LUA_TBOOLEAN:
                return lua_toboolean(L, index) ? "true" : "false";
            case LUA_TTABLE:
                return "<table error>";
            case LUA_TFUNCTION:
                return "<function error>";
            case LUA_TUSERDATA:
            case LUA_TLIGHTUSERDATA:
                return "<userdata error>";
            case LUA_TTHREAD:
                return "<thread error>";
            default:
                return "<non-string error>";
        }
    }

    void push_error_table(lua_State* L, const char* code, const std::string& message, const char* module)
    {
        lua_createtable(L, 0, module != nullptr ? 3 : 2);
        const char* safe_code = code != nullptr && code[0] != '\0' ? code : "internal";
        lua_pushstring(L, safe_code);
        lua_setfield(L, -2, "code");
        lua_pushlstring(L, message.data(), message.size());
        lua_setfield(L, -2, "message");
        if (module != nullptr && module[0] != '\0')
        {
            lua_pushstring(L, module);
            lua_setfield(L, -2, "module");
        }
    }

    void report_callback_error(lua_State* L, const char* source, const std::string& message)
    {
        const char* label = source != nullptr && source[0] != '\0' ? source : "callback";
        std::string text = truncate_message(message);
        if (auto runtime = get_runtime(L))
        {
            if (runtime->push_error(CallbackError{ std::string(label), text }))
            {
                std::fprintf(stderr, "halite: %s: %s\n", label, text.c_str());
                std::fflush(stderr);
            }
        }
    }

    bool pcall_callback(lua_State* L, int nargs, int nresults, const char* source)
    {
        if (lua_pcall(L, nargs, nresults, 0) == 0)
        {
            return true;
        }
        const std::string message = lua_error_message(L, -1);
        lua_pop(L, 1);
        report_callback_error(L, source, message);
        return false;
    }

    void operation_succeed(OperationState& state)
    {
        state.completed.store(true, std::memory_order_release);
        state.status.store(1, std::memory_order_release);
    }

    void operation_fail(OperationState& state, const std::string& code, const std::string& message)
    {
        state.error_code = code;
        state.error_message = message;
        state.completed.store(true, std::memory_order_release);
        state.status.store(2, std::memory_order_release);
    }

    bool parse_op_options(lua_State* L, int index, OpOptions& options, std::string& error_code, std::string& error_message)
    {
        options = OpOptions{};
        if (lua_isnoneornil(L, index))
        {
            return true;
        }
        if (lua_type(L, index) != LUA_TTABLE)
        {
            error_code = "invalid_argument";
            error_message = "options must be a table";
            return false;
        }
        index = lua_util::abs_index(L, index);
        if (!lua_util::option_bool(L, index, "async", false, options.async, error_message))
        {
            error_code = "invalid_argument";
            return false;
        }
        auto read_callback = [&](const char* name, int& out_ref) -> bool {
            lua_getfield(L, index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TFUNCTION)
            {
                lua_pop(L, 1);
                error_code = "invalid_argument";
                error_message = std::string(name) + " must be a function";
                return false;
            }
            out_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            return true;
        };
        if (!read_callback("on_complete", options.on_complete_ref) || !read_callback("on_error", options.on_error_ref))
        {
            release_op_options(L, options);
            return false;
        }
        if (!options.async && (is_valid_ref(options.on_complete_ref) || is_valid_ref(options.on_error_ref)))
        {
            release_op_options(L, options);
            error_code = "invalid_argument";
            error_message = "on_complete and on_error require async = true";
            return false;
        }
        return true;
    }

    void release_op_options(lua_State* L, OpOptions& options)
    {
        unref_ref(L, options.on_complete_ref);
        unref_ref(L, options.on_error_ref);
    }

    std::shared_ptr<OperationState> make_operation(lua_State* L, const char* module, OpOptions& options, std::function<int(lua_State*)> push_success)
    {
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            release_op_options(L, options);
            return nullptr;
        }
        return runtime->create_operation(module, options, std::move(push_success));
    }

    bool start_operation(
        lua_State* L, const std::shared_ptr<OperationState>& state, Runtime::Job job, std::string& error_code, std::string& error_message)
    {
        if (!state)
        {
            error_code = "closed";
            error_message = "runtime is closed";
            return false;
        }
        std::shared_ptr<Runtime> runtime = state->runtime.lock();
        if (!runtime)
        {
            state->closed.store(true, std::memory_order_release);
            unref_ref(L, state->await_ref);
            unref_ref(L, state->on_complete_ref);
            unref_ref(L, state->on_error_ref);
            error_code = "closed";
            error_message = "runtime is closed";
            return false;
        }
        if (!runtime->enqueue_operation(state, std::move(job), error_code, error_message))
        {
            runtime->release_operation_refs(L, *state);
            runtime->remove_operation(state->id);
            state->closed.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }

    void push_operation(lua_State* L, const std::shared_ptr<OperationState>& state)
    {
        void* memory = lua_util::new_userdata_box<OperationBox>(L, &operation_box_luau_dtor);
        new (memory) OperationBox{ state };
        luaL_getmetatable(L, k_operation_metatable);
        lua_setmetatable(L, -2);
    }

    OperationState* test_operation_state(lua_State* L, int index)
    {
        if (L == nullptr || lua_type(L, index) != LUA_TUSERDATA)
        {
            return nullptr;
        }
        index = lua_util::abs_index(L, index);
        if (!lua_getmetatable(L, index))
        {
            return nullptr;
        }
        luaL_getmetatable(L, k_operation_metatable);
        const bool match = lua_rawequal(L, -1, -2) != 0;
        lua_pop(L, 2);
        if (!match)
        {
            return nullptr;
        }
        OperationBox* box = static_cast<OperationBox*>(lua_touserdata(L, index));
        return box != nullptr ? box->state.get() : nullptr;
    }

    OperationState* check_operation_state(lua_State* L, int index)
    {
        OperationBox* box = static_cast<OperationBox*>(luaL_checkudata(L, index, k_operation_metatable));
        return box != nullptr ? box->state.get() : nullptr;
    }

    Runtime::Runtime()
    {
        owner_thread_id = std::this_thread::get_id();
    }

    Runtime::~Runtime()
    {
        shutdown(nullptr);
    }

    void Runtime::start()
    {
        owner_thread_id = std::this_thread::get_id();
        std::lock_guard<std::mutex> lock(state_mutex);
        if (closed.load())
        {
            return;
        }
        ++worker_generation;
        const std::uint64_t generation = worker_generation;
        std::shared_ptr<Runtime> self = shared_from_this();
        for (std::size_t i = 0; i < io_workers; ++i)
        {
            workers.emplace_back([self, generation]() { self->worker_loop(generation); });
        }
    }

    void Runtime::worker_loop(std::uint64_t generation)
    {
        for (;;)
        {
            QueuedJob queued;
            {
                std::unique_lock<std::mutex> lock(state_mutex);
                state_cv.wait(lock, [&]() { return closed.load() || worker_generation != generation || !jobs.empty(); });
                if (closed.load() || worker_generation != generation)
                {
                    return;
                }
                queued = std::move(jobs.front());
                jobs.pop_front();
                ++active_jobs;
            }
            execute_job(queued);
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                --active_jobs;
                state_cv.notify_all();
            }
        }
    }

    void Runtime::execute_job(QueuedJob& queued)
    {
        std::shared_ptr<OperationState> state = queued.state;
        if (!state || state->cancelled.load(std::memory_order_acquire))
        {
            return;
        }
        try
        {
            queued.job(*state);
        }
        catch (const std::exception& exception)
        {
            operation_fail(*state, "internal", exception.what());
        }
        catch (...)
        {
            operation_fail(*state, "internal", "storage job failed");
        }
        if (state->cancelled.load(std::memory_order_acquire))
        {
            return;
        }
        if (state->status.load(std::memory_order_acquire) == 0)
        {
            operation_fail(*state, "internal", "storage job produced no result");
        }
        state->completed.store(true, std::memory_order_release);
        post_completion(state);
    }

    std::shared_ptr<OperationState> Runtime::create_operation(const char* module, OpOptions& options, std::function<int(lua_State*)> push_success)
    {
        std::shared_ptr<OperationState> state = std::make_shared<OperationState>();
        state->id = next_operation_id.fetch_add(1, std::memory_order_relaxed);
        state->runtime = shared_from_this();
        state->module = module != nullptr ? module : "halite";
        state->push_success = std::move(push_success);
        state->on_complete_ref = options.on_complete_ref;
        state->on_error_ref = options.on_error_ref;
        options.on_complete_ref = LUA_NOREF;
        options.on_error_ref = LUA_NOREF;
        std::lock_guard<std::mutex> lock(state_mutex);
        operations[state->id] = state;
        return state;
    }

    bool Runtime::enqueue_operation(const std::shared_ptr<OperationState>& state, Job job, std::string& error_code, std::string& error_message)
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        if (closed.load())
        {
            error_code = "closed";
            error_message = "runtime is closed";
            return false;
        }
        if (!state || state->closed.load() || state->cancelled.load())
        {
            error_code = "closed";
            error_message = "operation is closed";
            return false;
        }
        const std::size_t pending = jobs.size() + inline_jobs.size() + active_jobs + completions.size();
        if (pending >= queue_capacity)
        {
            error_code = "queue_full";
            error_message = "runtime queue is full";
            return false;
        }
        QueuedJob queued{ state, std::move(job) };
        if (io_workers == 0)
        {
            inline_jobs.push_back(std::move(queued));
        }
        else
        {
            jobs.push_back(std::move(queued));
        }
        state_cv.notify_all();
        return true;
    }

    void Runtime::post_completion(const std::shared_ptr<OperationState>& state)
    {
        if (!state)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(state_mutex);
        if (closed.load())
        {
            return;
        }
        completions.push_back(state);
        state_cv.notify_all();
    }

    void Runtime::retire_operation(const std::shared_ptr<OperationState>& state)
    {
        if (!state)
        {
            return;
        }
        if (state->retired.exchange(true))
        {
            return;
        }
        std::lock_guard<std::mutex> lock(state_mutex);
        if (closed.load())
        {
            state->closed.store(true, std::memory_order_release);
            if (state->status.load(std::memory_order_acquire) == 0)
            {
                state->cancelled.store(true, std::memory_order_release);
            }
            return;
        }
        retired.push_back(state);
        state_cv.notify_all();
    }

    void Runtime::release_operation_refs(lua_State* L, OperationState& state)
    {
        unref_ref(L, state.await_ref);
        unref_ref(L, state.on_complete_ref);
        unref_ref(L, state.on_error_ref);
    }

    void Runtime::remove_operation(std::uint64_t id)
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        operations.erase(id);
    }

    void Runtime::drain_retired(lua_State* L)
    {
        std::vector<std::shared_ptr<OperationState>> batch;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            batch.swap(retired);
        }
        for (const std::shared_ptr<OperationState>& state : batch)
        {
            if (!state)
            {
                continue;
            }
            const bool closed = state->closed.load(std::memory_order_acquire);
            const bool pending = state->status.load(std::memory_order_acquire) == 0;
            const bool has_continuation = is_valid_ref(state->await_ref) || is_valid_ref(state->on_complete_ref) || is_valid_ref(state->on_error_ref);
            if (closed || (pending && !has_continuation))
            {
                if (pending)
                {
                    state->cancelled.store(true, std::memory_order_release);
                }
                state->closed.store(true, std::memory_order_release);
                release_operation_refs(L, *state);
                remove_operation(state->id);
            }
        }
    }

    void Runtime::dispatch_operation(lua_State* L, OperationState& state)
    {
        if (state.closed.load(std::memory_order_acquire) || state.cancelled.load(std::memory_order_acquire))
        {
            release_operation_refs(L, state);
            if (state.retired.load(std::memory_order_acquire))
            {
                remove_operation(state.id);
            }
            return;
        }
        const int status = state.status.load(std::memory_order_acquire);
        if (status != 1 && status != 2)
        {
            return;
        }
        const int await_ref = state.await_ref;
        state.await_ref = LUA_NOREF;
        if (is_valid_ref(await_ref))
        {
            invoke_await_callback(L, state, await_ref, status);
            if (L != nullptr)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, await_ref);
            }
        }
        const int complete_ref = state.on_complete_ref;
        state.on_complete_ref = LUA_NOREF;
        const int error_ref = state.on_error_ref;
        state.on_error_ref = LUA_NOREF;
        if (status == 1)
        {
            if (is_valid_ref(complete_ref))
            {
                invoke_result_callback(L, state, complete_ref, 1);
                if (L != nullptr)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, complete_ref);
                }
            }
            if (is_valid_ref(error_ref) && L != nullptr)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, error_ref);
            }
        }
        else
        {
            if (is_valid_ref(error_ref))
            {
                invoke_result_callback(L, state, error_ref, 2);
                if (L != nullptr)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, error_ref);
                }
            }
            if (is_valid_ref(complete_ref) && L != nullptr)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, complete_ref);
            }
        }
        if (state.retired.load(std::memory_order_acquire))
        {
            remove_operation(state.id);
        }
    }

    std::size_t Runtime::pump(lua_State* L, std::size_t max_events)
    {
        if (closed.load())
        {
            return 0;
        }
        drain_retired(L);

        std::size_t inline_ran = 0;
        for (; inline_ran < max_events; ++inline_ran)
        {
            QueuedJob queued;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                if (inline_jobs.empty())
                {
                    break;
                }
                queued = std::move(inline_jobs.front());
                inline_jobs.pop_front();
                ++active_jobs;
            }
            execute_job(queued);
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                --active_jobs;
                state_cv.notify_all();
            }
        }

        std::vector<std::shared_ptr<OperationState>> batch;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            while (!completions.empty() && batch.size() < max_events)
            {
                batch.push_back(std::move(completions.front()));
                completions.pop_front();
            }
            state_cv.notify_all();
        }
        std::size_t drained = 0;
        for (const std::shared_ptr<OperationState>& state : batch)
        {
            if (!state)
            {
                continue;
            }
            dispatch_operation(L, *state);
            ++drained;
        }
        drain_retired(L);
        return drained;
    }

    bool Runtime::configure(
        std::size_t capacity, std::size_t max_events, std::size_t max_errors, std::size_t max_error_bytes, std::size_t new_io_workers,
        std::string& error_code, std::string& error_message)
    {
        error_code.clear();
        error_message.clear();
        if (capacity < 1 || capacity > k_limit_capacity)
        {
            error_code = "invalid_argument";
            error_message = "capacity is out of range";
            return false;
        }
        if (max_events < 1 || max_events > k_limit_max_events)
        {
            error_code = "invalid_argument";
            error_message = "max_events is out of range";
            return false;
        }
        if (max_errors < 1 || max_errors > k_limit_max_errors)
        {
            error_code = "invalid_argument";
            error_message = "max_errors is out of range";
            return false;
        }
        if (max_error_bytes < 1 || max_error_bytes > k_limit_max_error_bytes)
        {
            error_code = "invalid_argument";
            error_message = "max_error_bytes is out of range";
            return false;
        }
        if (new_io_workers > 64)
        {
            error_code = "invalid_argument";
            error_message = "io_threads is out of range";
            return false;
        }

        std::vector<std::thread> old_workers;
        bool workers_changed = false;
        std::uint64_t generation = 0;
        {
            std::unique_lock<std::mutex> lock(state_mutex);
            if (closed.load())
            {
                error_code = "closed";
                error_message = "runtime is closed";
                return false;
            }
            if (new_io_workers != io_workers)
            {
                if (!jobs.empty() || !inline_jobs.empty() || active_jobs > 0)
                {
                    error_code = "busy";
                    error_message = "cannot change io_threads while operations are pending";
                    return false;
                }
                ++worker_generation;
                generation = worker_generation;
                old_workers.swap(workers);
                io_workers = new_io_workers;
                workers_changed = true;
                state_cv.notify_all();
            }
            queue_capacity = capacity;
            pump_max_events = max_events;
            max_callback_errors = max_errors;
            max_callback_error_bytes = max_error_bytes;
        }

        for (std::thread& worker : old_workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }

        if (workers_changed && io_workers > 0)
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (closed.load())
            {
                return true;
            }
            try
            {
                std::shared_ptr<Runtime> self = shared_from_this();
                for (std::size_t i = 0; i < io_workers; ++i)
                {
                    workers.emplace_back([self, generation]() { self->worker_loop(generation); });
                }
            }
            catch (const std::exception& exception)
            {
                io_workers = 0;
                error_code = "thread_error";
                error_message = exception.what();
                return false;
            }
        }
        return true;
    }

    bool Runtime::wait_for_work(bool has_timeout, std::chrono::steady_clock::time_point deadline, bool include_errors)
    {
        std::unique_lock<std::mutex> lock(state_mutex);
        auto ready = [&]() { return closed.load() || !inline_jobs.empty() || !completions.empty() || (include_errors && !errors.empty()); };
        if (has_timeout)
        {
            state_cv.wait_until(lock, deadline, ready);
        }
        else
        {
            state_cv.wait(lock, ready);
        }
        if (closed.load())
        {
            return false;
        }
        return ready();
    }

    RuntimeStats Runtime::stats()
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        RuntimeStats result;
        result.queued = jobs.size() + inline_jobs.size();
        result.active = active_jobs;
        result.completions = completions.size();
        result.capacity = queue_capacity;
        result.max_events = pump_max_events;
        result.io_workers = io_workers;
        result.operations = operations.size();
        result.errors_pending = errors.size();
        result.errors_dropped = errors_dropped;
        result.errors_total = errors_total;
        return result;
    }

    bool Runtime::push_error(CallbackError error)
    {
        error.message = truncate_message(std::move(error.message));
        std::lock_guard<std::mutex> lock(state_mutex);
        if (closed.load())
        {
            return false;
        }
        ++errors_total;
        const std::size_t added = error.source.size() + error.message.size();
        if (errors.size() >= max_callback_errors || added > max_callback_error_bytes || errors_bytes > max_callback_error_bytes - added)
        {
            ++errors_dropped;
            return false;
        }
        errors.push_back(std::move(error));
        errors_bytes += added;
        state_cv.notify_all();
        return true;
    }

    std::vector<CallbackError> Runtime::take_errors()
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        std::vector<CallbackError> batch;
        batch.swap(errors);
        errors_bytes = 0;
        return batch;
    }

    void Runtime::shutdown(lua_State* L)
    {
        std::vector<std::thread> old_workers;
        std::vector<std::shared_ptr<OperationState>> live_operations;
        int error_handler = LUA_NOREF;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            closed.store(true, std::memory_order_release);
            ++worker_generation;
            old_workers.swap(workers);
            for (const auto& entry : operations)
            {
                if (std::shared_ptr<OperationState> state = entry.second.lock())
                {
                    live_operations.push_back(state);
                }
            }
            operations.clear();
            jobs.clear();
            inline_jobs.clear();
            completions.clear();
            retired.clear();
            errors.clear();
            errors_bytes = 0;
            error_handler = on_error_ref;
            on_error_ref = LUA_NOREF;
            for (const std::shared_ptr<OperationState>& state : live_operations)
            {
                state->cancelled.store(true, std::memory_order_release);
                state->closed.store(true, std::memory_order_release);
            }
            state_cv.notify_all();
        }
        for (std::thread& worker : old_workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        for (const std::shared_ptr<OperationState>& state : live_operations)
        {
            if (L != nullptr)
            {
                release_operation_refs(L, *state);
            }
        }
        if (L != nullptr && is_valid_ref(error_handler))
        {
            luaL_unref(L, LUA_REGISTRYINDEX, error_handler);
        }
        owner = nullptr;
    }

    std::shared_ptr<Runtime> ensure_runtime(lua_State* L)
    {
        if (std::shared_ptr<Runtime> existing = get_runtime(L))
        {
            return existing;
        }
        std::shared_ptr<Runtime> runtime = std::make_shared<Runtime>();
        runtime->owner = L;
        runtime->start();
        ensure_operation_metatable(L);
        ensure_sentinel_metatable(L);
        void* memory = lua_util::new_userdata_box<RuntimeSentinel>(L, &runtime_sentinel_luau_dtor);
        new (memory) RuntimeSentinel{ runtime };
        luaL_getmetatable(L, k_sentinel_metatable);
        lua_setmetatable(L, -2);
        lua_setfield(L, LUA_REGISTRYINDEX, k_runtime_registry_key);
        return runtime;
    }

    std::shared_ptr<Runtime> get_runtime(lua_State* L)
    {
        RuntimeSentinel* box = fetch_sentinel(L);
        if (box != nullptr && box->runtime && !box->runtime->closed.load(std::memory_order_acquire))
        {
            return box->runtime;
        }
        return nullptr;
    }

    void destroy_runtime(lua_State* L)
    {
        if (L == nullptr)
        {
            return;
        }
        RuntimeSentinel* box = fetch_sentinel(L);
        if (box != nullptr && box->runtime)
        {
            box->runtime->shutdown(L);
        }
    }

    bool in_runtime_callback()
    {
        return t_in_runtime;
    }

    void set_in_runtime_callback(bool value)
    {
        t_in_runtime = value;
    }

    void ensure_operation_metatable(lua_State* L)
    {
        if (luaL_newmetatable(L, k_operation_metatable) != 0)
        {
            lua_pushcclosure(L, &operation_box_gc, 0);
            lua_setfield(L, -2, "__gc");
            lua_createtable(L, 0, 8);
            lua_pushcclosure(L, &operation_await, 0);
            lua_setfield(L, -2, "await");
            lua_pushcclosure(L, &operation_on_complete, 0);
            lua_setfield(L, -2, "on_complete");
            lua_pushcclosure(L, &operation_on_error, 0);
            lua_setfield(L, -2, "on_error");
            lua_pushcclosure(L, &operation_cancel, 0);
            lua_setfield(L, -2, "cancel");
            lua_pushcclosure(L, &operation_close, 0);
            lua_setfield(L, -2, "close");
            lua_pushcclosure(L, &operation_id, 0);
            lua_setfield(L, -2, "id");
            lua_pushcclosure(L, &operation_status, 0);
            lua_setfield(L, -2, "status");
            lua_setfield(L, -2, "__index");
        }
        lua_pop(L, 1);
    }

    int operation_await(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire) || state->cancelled.load(std::memory_order_acquire))
        {
            lua_pushnil(L);
            push_error_table(L, "closed", "operation is closed", state->module.c_str());
            return 2;
        }
        const int status = state->status.load(std::memory_order_acquire);
        if (status == 1)
        {
            return push_operation_success(L, *state);
        }
        if (status == 2)
        {
            push_operation_error(L, *state, true);
            return 2;
        }
        lua_pushvalue(L, 1);
        lua_pushcclosure(L, &operation_await_thunk, 1);
        return lua_yield(L, 1);
    }

    int operation_on_complete(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire))
        {
            lua_pushnil(L);
            push_error_table(L, "closed", "operation is closed", state->module.c_str());
            return 2;
        }
        const int type = lua_type(L, 2);
        if (type != LUA_TFUNCTION && !lua_isnoneornil(L, 2) && !(type == LUA_TBOOLEAN && lua_toboolean(L, 2) == 0))
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "callback must be a function, nil, or false", "halite");
            return 2;
        }
        unref_ref(L, state->on_complete_ref);
        if (type == LUA_TFUNCTION)
        {
            lua_pushvalue(L, 2);
            state->on_complete_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (state->completed.load(std::memory_order_acquire))
            {
                if (std::shared_ptr<Runtime> runtime = state->runtime.lock())
                {
                    runtime->post_completion(state->shared_from_this());
                }
            }
        }
        lua_pushvalue(L, 1);
        return 1;
    }

    int operation_on_error(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire))
        {
            lua_pushnil(L);
            push_error_table(L, "closed", "operation is closed", state->module.c_str());
            return 2;
        }
        const int type = lua_type(L, 2);
        if (type != LUA_TFUNCTION && !lua_isnoneornil(L, 2) && !(type == LUA_TBOOLEAN && lua_toboolean(L, 2) == 0))
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "callback must be a function, nil, or false", "halite");
            return 2;
        }
        unref_ref(L, state->on_error_ref);
        if (type == LUA_TFUNCTION)
        {
            lua_pushvalue(L, 2);
            state->on_error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (state->completed.load(std::memory_order_acquire))
            {
                if (std::shared_ptr<Runtime> runtime = state->runtime.lock())
                {
                    runtime->post_completion(state->shared_from_this());
                }
            }
        }
        lua_pushvalue(L, 1);
        return 1;
    }

    int operation_cancel(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire) || state->status.load(std::memory_order_acquire) != 0)
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        state->cancelled.store(true, std::memory_order_release);
        state->closed.store(true, std::memory_order_release);
        if (std::shared_ptr<Runtime> runtime = state->runtime.lock())
        {
            runtime->release_operation_refs(L, *state);
            runtime->remove_operation(state->id);
        }
        else
        {
            unref_ref(L, state->await_ref);
            unref_ref(L, state->on_complete_ref);
            unref_ref(L, state->on_error_ref);
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    int operation_close(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire))
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        state->closed.store(true, std::memory_order_release);
        if (state->status.load(std::memory_order_acquire) == 0)
        {
            state->cancelled.store(true, std::memory_order_release);
        }
        if (std::shared_ptr<Runtime> runtime = state->runtime.lock())
        {
            runtime->release_operation_refs(L, *state);
            runtime->remove_operation(state->id);
        }
        else
        {
            state->on_complete_ref = LUA_NOREF;
            state->on_error_ref = LUA_NOREF;
            state->await_ref = LUA_NOREF;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    int operation_id(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        lua_util::push_lua_unsigned(L, state->id);
        return 1;
    }

    int operation_status(lua_State* L)
    {
        OperationState* state = check_operation_state(L, 1);
        if (state == nullptr)
        {
            lua_pushnil(L);
            push_error_table(L, "invalid_argument", "invalid operation handle", "halite");
            return 2;
        }
        if (state->closed.load(std::memory_order_acquire))
        {
            lua_pushstring(L, "closed");
            return 1;
        }
        const int status = state->status.load(std::memory_order_acquire);
        if (status == 1)
        {
            lua_pushstring(L, "done");
        }
        else if (status == 2)
        {
            lua_pushstring(L, "error");
        }
        else
        {
            lua_pushstring(L, "pending");
        }
        return 1;
    }

    int runtime_poll(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        std::size_t max_events = runtime->pump_max_events;
        std::string error;
        if (!parse_pump_options(L, 1, runtime->pump_max_events, max_events, error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::size_t drained = 0;
        {
            RuntimeCallbackGuard guard;
            drained = runtime->pump(L, max_events);
        }
        push_stats_table(L, runtime->stats(), true, drained);
        return 1;
    }

    int runtime_errors(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_newtable(L);
            return 1;
        }
        push_and_dispatch_errors(L, *runtime);
        return 1;
    }

    int runtime_call(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        std::size_t max_events = runtime->pump_max_events;
        std::string error;
        if (!parse_pump_options(L, 1, runtime->pump_max_events, max_events, error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::size_t drained = 0;
        {
            RuntimeCallbackGuard guard;
            drained = runtime->pump(L, max_events);
        }
        push_stats_table(L, runtime->stats(), true, drained);
        push_and_dispatch_errors(L, *runtime);
        return 2;
    }

    int runtime_configure(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        if (!lua_istable(L, 1))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, "options must be a table");
            return 3;
        }
        const RuntimeStats current = runtime->stats();
        std::string error;
        long long value = 0;
        bool present = false;
        std::size_t capacity = current.capacity;
        std::size_t max_events = current.max_events;
        std::size_t max_errors = k_default_max_errors;
        std::size_t max_error_bytes = k_default_max_error_bytes;
        {
            std::lock_guard<std::mutex> lock(runtime->state_mutex);
            max_errors = runtime->max_callback_errors;
            max_error_bytes = runtime->max_callback_error_bytes;
        }
        if (!lua_util::option_integer(
                L, 1, "capacity", static_cast<long long>(capacity), 1, static_cast<long long>(k_limit_capacity), value, present, error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, error.c_str());
            return 3;
        }
        if (present)
        {
            capacity = static_cast<std::size_t>(value);
        }
        if (!lua_util::option_integer(
                L, 1, "max_events", static_cast<long long>(max_events), 1, static_cast<long long>(k_limit_max_events), value, present, error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, error.c_str());
            return 3;
        }
        if (present)
        {
            max_events = static_cast<std::size_t>(value);
        }
        if (!lua_util::option_integer(
                L, 1, "max_errors", static_cast<long long>(max_errors), 1, static_cast<long long>(k_limit_max_errors), value, present, error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, error.c_str());
            return 3;
        }
        if (present)
        {
            max_errors = static_cast<std::size_t>(value);
        }
        if (!lua_util::option_integer(
                L, 1, "max_error_bytes", static_cast<long long>(max_error_bytes), 1, static_cast<long long>(k_limit_max_error_bytes), value, present,
                error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, error.c_str());
            return 3;
        }
        if (present)
        {
            max_error_bytes = static_cast<std::size_t>(value);
        }

        std::size_t io_workers = current.io_workers;
        lua_getfield(L, 1, "io_threads");
        const int io_type = lua_type(L, -1);
        if (io_type == LUA_TNIL)
        {
            lua_pop(L, 1);
        }
        else if (io_type == LUA_TSTRING)
        {
            std::size_t length = 0;
            const char* text = lua_tolstring(L, -1, &length);
            const std::string mode(text != nullptr ? text : "", length);
            lua_pop(L, 1);
            if (mode != "auto")
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "io_threads must be \"auto\" or an integer from 0 to 64");
                return 3;
            }
            io_workers = auto_io_workers();
        }
        else if (io_type == LUA_TNUMBER)
        {
            long long parsed = 0;
            if (!lua_util::lua_to_int64(L, -1, parsed) || parsed < 0 || parsed > 64)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "io_threads must be \"auto\" or an integer from 0 to 64");
                return 3;
            }
            lua_pop(L, 1);
            io_workers = static_cast<std::size_t>(parsed);
        }
        else
        {
            lua_pop(L, 1);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, "io_threads must be \"auto\" or an integer from 0 to 64");
            return 3;
        }

        std::string configure_code;
        std::string configure_message;
        if (!runtime->configure(capacity, max_events, max_errors, max_error_bytes, io_workers, configure_code, configure_message))
        {
            lua_pushnil(L);
            lua_pushstring(L, configure_code.c_str());
            lua_pushstring(L, configure_message.c_str());
            return 3;
        }
        push_stats_table(L, runtime->stats(), false, 0);
        return 1;
    }

    int runtime_stats(lua_State* L)
    {
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            RuntimeStats empty;
            empty.capacity = 0;
            empty.max_events = 0;
            empty.io_workers = 0;
            push_stats_table(L, empty, false, 0);
            return 1;
        }
        push_stats_table(L, runtime->stats(), false, 0);
        return 1;
    }

    int runtime_wait(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        bool has_timeout = false;
        double timeout = 0.0;
        if (!parse_timeout(L, 1, false, has_timeout, timeout))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        const auto deadline = deadline_from_timeout(has_timeout, timeout);
        const bool woke = runtime->wait_for_work(has_timeout, deadline, true);
        lua_pushboolean(L, woke ? 1 : 0);
        return 1;
    }

    int runtime_on_error(lua_State* L)
    {
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        const int type = lua_type(L, 1);
        if (type == LUA_TNIL || (type == LUA_TBOOLEAN && lua_toboolean(L, 1) == 0))
        {
            unref_ref(L, runtime->on_error_ref);
            lua_pushboolean(L, 0);
            return 1;
        }
        if (type != LUA_TFUNCTION)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        unref_ref(L, runtime->on_error_ref);
        lua_pushvalue(L, 1);
        runtime->on_error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_pushboolean(L, 1);
        return 1;
    }

    int util_now(lua_State* L)
    {
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        lua_pushnumber(L, static_cast<lua_Number>(seconds));
        return 1;
    }

    int util_sleep(lua_State* L)
    {
        double seconds = 0.0;
        if (!lua_isnoneornil(L, 1))
        {
            if (lua_type(L, 1) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            seconds = static_cast<double>(lua_tonumber(L, 1));
            if (!std::isfinite(seconds))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (seconds < 0.0)
            {
                seconds = 0.0;
            }
        }
        std::this_thread::sleep_for(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds)));
        return 0;
    }

    int util_uuid(lua_State* L)
    {
        unsigned char bytes[16] = {};
#if defined(_WIN32)
        if (BCryptGenRandom(nullptr, bytes, static_cast<ULONG>(sizeof(bytes)), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        {
            lua_pushnil(L);
            lua_pushstring(L, "internal");
            return 2;
        }
#else
        std::ifstream source("/dev/urandom", std::ios::binary);
        if (!source)
        {
            lua_pushnil(L);
            lua_pushstring(L, "internal");
            return 2;
        }
        source.read(reinterpret_cast<char*>(bytes), static_cast<std::streamsize>(sizeof(bytes)));
        if (source.gcount() != static_cast<std::streamsize>(sizeof(bytes)))
        {
            lua_pushnil(L);
            lua_pushstring(L, "internal");
            return 2;
        }
#endif
        bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
        bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
        static constexpr char hex_digits[] = "0123456789abcdef";
        char text[36] = {};
        int position = 0;
        for (int i = 0; i < 16; ++i)
        {
            if (i == 4 || i == 6 || i == 8 || i == 10)
            {
                text[position++] = '-';
            }
            text[position++] = hex_digits[(bytes[i] >> 4) & 0x0F];
            text[position++] = hex_digits[bytes[i] & 0x0F];
        }
        lua_pushlstring(L, text, 36);
        return 1;
    }

    int util_await(lua_State* L)
    {
        if (t_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        if (OperationState* operation = test_operation_state(L, 1))
        {
            return await_operation_blocking(L, operation);
        }
        if (!lua_isfunction(L, 1))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool has_timeout = false;
        double timeout = 0.0;
        if (!parse_timeout(L, 2, true, has_timeout, timeout))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::shared_ptr<Runtime> runtime = get_runtime(L);
        if (!runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        const auto deadline = deadline_from_timeout(has_timeout, timeout);

        lua_State* co = lua_newthread(L);
        int coroutine_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        std::shared_ptr<AwaitContext> context = std::make_shared<AwaitContext>();
        context->co = co;
        lua_pushvalue(L, 1);
        lua_xmove(L, co, 1);

        int status = resume_coroutine(co, 0);
        for (;;)
        {
            if (status == 0)
            {
                const int nresults = lua_gettop(co);
                if (nresults > 0)
                {
                    lua_xmove(co, L, nresults);
                }
                context->alive = false;
                unref_ref(L, coroutine_ref);
                return nresults;
            }
            if (status != LUA_YIELD)
            {
                context->alive = false;
                std::string message;
                std::string traceback;
                extract_coroutine_error(co, message, traceback);
                unref_ref(L, coroutine_ref);
                lua_pushnil(L);
                lua_pushlstring(L, message.data(), message.size());
                lua_pushlstring(L, traceback.data(), traceback.size());
                return 3;
            }
            if (lua_gettop(co) < 1 || !lua_isfunction(co, -1))
            {
                context->alive = false;
                lua_settop(co, 0);
                unref_ref(L, coroutine_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid yield");
                return 2;
            }
            lua_xmove(co, L, 1);
            push_await_context(L, context);
            lua_pushcclosure(L, &await_resume, 1);
            const int thunk_top = lua_gettop(L);
            if (lua_pcall(L, 1, 0, 0) != 0)
            {
                const std::string message = lua_error_message(L, -1);
                lua_pop(L, 1);
                lua_settop(L, thunk_top - 2);
                context->alive = false;
                unref_ref(L, coroutine_ref);
                lua_pushnil(L);
                lua_pushlstring(L, message.data(), message.size());
                return 2;
            }
            while (!context->pending)
            {
                pump_runtime_once(L);
                if (context->pending)
                {
                    break;
                }
                if (has_timeout && std::chrono::steady_clock::now() >= deadline)
                {
                    context->alive = false;
                    unref_ref(L, coroutine_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "timeout");
                    return 2;
                }
                wait_for_await_work(L, runtime, has_timeout, deadline);
            }
            const int nargs = context->nargs;
            context->pending = false;
            context->nargs = 0;
            status = resume_coroutine(co, nargs);
        }
    }

    void push_runtime_module(lua_State* L)
    {
        lua_createtable(L, 0, 6);
        lua_pushcclosure(L, &runtime_poll, 0);
        lua_setfield(L, -2, "poll");
        lua_pushcclosure(L, &runtime_errors, 0);
        lua_setfield(L, -2, "errors");
        lua_pushcclosure(L, &runtime_configure, 0);
        lua_setfield(L, -2, "configure");
        lua_pushcclosure(L, &runtime_stats, 0);
        lua_setfield(L, -2, "stats");
        lua_pushcclosure(L, &runtime_wait, 0);
        lua_setfield(L, -2, "wait");
        lua_pushcclosure(L, &runtime_on_error, 0);
        lua_setfield(L, -2, "on_error");
        lua_createtable(L, 0, 1);
        lua_pushcclosure(L, &runtime_call, 0);
        lua_setfield(L, -2, "__call");
        lua_setmetatable(L, -2);
    }

    void push_util_module(lua_State* L)
    {
        lua_createtable(L, 0, 4);
        lua_pushcclosure(L, &util_now, 0);
        lua_setfield(L, -2, "now");
        lua_pushcclosure(L, &util_sleep, 0);
        lua_setfield(L, -2, "sleep");
        lua_pushcclosure(L, &util_await, 0);
        lua_setfield(L, -2, "await");
        lua_pushcclosure(L, &util_uuid, 0);
        lua_setfield(L, -2, "uuid");
    }

    int module_close(lua_State* L)
    {
        destroy_runtime(L);
        return 0;
    }
} // namespace halite
