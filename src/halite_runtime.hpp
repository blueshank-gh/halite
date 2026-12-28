#pragma once

#include "dyn_sol/dyn_sol.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace halite
{
    constexpr std::size_t k_default_capacity = 4096;
    constexpr std::size_t k_limit_capacity = 1u << 20;
    constexpr std::size_t k_default_max_events = 512;
    constexpr std::size_t k_limit_max_events = 65536;
    constexpr std::size_t k_default_max_errors = 256;
    constexpr std::size_t k_limit_max_errors = 65536;
    constexpr std::size_t k_default_max_error_bytes = 1024 * 1024;
    constexpr std::size_t k_limit_max_error_bytes = 64 * 1024 * 1024;
    constexpr std::size_t k_max_callback_error_message_bytes = 16384;

    struct RuntimeStats
    {
        std::size_t queued = 0;
        std::size_t active = 0;
        std::size_t completions = 0;
        std::size_t capacity = k_default_capacity;
        std::size_t max_events = k_default_max_events;
        std::size_t io_workers = 1;
        std::size_t operations = 0;
        std::size_t errors_pending = 0;
        std::size_t errors_dropped = 0;
        std::size_t errors_total = 0;
    };

    struct CallbackError
    {
        std::string source;
        std::string message;
    };

    struct Runtime;

    struct OperationState : std::enable_shared_from_this<OperationState>
    {
        std::uint64_t id = 0;
        std::weak_ptr<Runtime> runtime;
        std::string module;

        // 0 pending, 1 success, 2 error. Written by the worker, read with acquire.
        std::atomic<int> status{ 0 };
        std::atomic<bool> cancelled{ false };
        std::atomic<bool> completed{ false };

        std::function<int(lua_State*)> push_success;
        std::string error_code;
        std::string error_message;

        // Owner-thread registry references.
        int on_complete_ref = LUA_NOREF;
        int on_error_ref = LUA_NOREF;
        int await_ref = LUA_NOREF;

        std::atomic<bool> closed{ false };
        std::atomic<bool> retired{ false };
    };

    struct OpOptions
    {
        bool async = false;
        int on_complete_ref = LUA_NOREF;
        int on_error_ref = LUA_NOREF;
    };

    struct Runtime : std::enable_shared_from_this<Runtime>
    {
        using Job = std::function<void(OperationState&)>;

        struct QueuedJob
        {
            std::shared_ptr<OperationState> state;
            Job job;
        };

        Runtime();
        ~Runtime();

        Runtime(const Runtime&) = delete;
        Runtime& operator=(const Runtime&) = delete;

        lua_State* owner = nullptr;
        std::thread::id owner_thread_id;
        std::atomic<bool> closed{ false };
        std::atomic<std::uint64_t> next_operation_id{ 1 };

        mutable std::mutex state_mutex;
        std::condition_variable state_cv;

        std::deque<QueuedJob> jobs;
        std::deque<QueuedJob> inline_jobs;
        std::deque<std::shared_ptr<OperationState>> completions;
        std::vector<std::shared_ptr<OperationState>> retired;
        std::unordered_map<std::uint64_t, std::weak_ptr<OperationState>> operations;

        std::vector<std::thread> workers;
        std::uint64_t worker_generation = 0;
        std::size_t io_workers = 1;
        std::size_t active_jobs = 0;

        std::size_t queue_capacity = k_default_capacity;
        std::size_t pump_max_events = k_default_max_events;

        std::vector<CallbackError> errors;
        std::size_t errors_bytes = 0;
        std::size_t max_callback_errors = k_default_max_errors;
        std::size_t max_callback_error_bytes = k_default_max_error_bytes;
        std::size_t errors_dropped = 0;
        std::size_t errors_total = 0;
        int on_error_ref = LUA_NOREF;

        void start();
        void shutdown(lua_State* L);

        void execute_job(QueuedJob& queued);
        void worker_loop(std::uint64_t generation);

        std::shared_ptr<OperationState> create_operation(const char* module, OpOptions& options, std::function<int(lua_State*)> push_success);
        bool enqueue_operation(const std::shared_ptr<OperationState>& state, Job job, std::string& error_code, std::string& error_message);
        void post_completion(const std::shared_ptr<OperationState>& state);
        void retire_operation(const std::shared_ptr<OperationState>& state);
        void release_operation_refs(lua_State* L, OperationState& state);
        void remove_operation(std::uint64_t id);

        std::size_t pump(lua_State* L, std::size_t max_events);
        void drain_retired(lua_State* L);
        void dispatch_operation(lua_State* L, OperationState& state);

        bool configure(
            std::size_t capacity, std::size_t max_events, std::size_t max_errors, std::size_t max_error_bytes, std::size_t new_io_workers,
            std::string& error_code, std::string& error_message);
        bool wait_for_work(bool has_timeout, std::chrono::steady_clock::time_point deadline, bool include_errors);
        RuntimeStats stats();
        bool push_error(CallbackError error);
        std::vector<CallbackError> take_errors();
    };

    void unref_ref(lua_State* L, int& ref);
    bool pcall_callback(lua_State* L, int nargs, int nresults, const char* source);
    std::string lua_error_message(lua_State* L, int index);
    void report_callback_error(lua_State* L, const char* source, const std::string& message);

    void push_error_table(lua_State* L, const char* code, const std::string& message, const char* module = nullptr);
    void operation_succeed(OperationState& state);
    void operation_fail(OperationState& state, const std::string& code, const std::string& message);

    bool parse_op_options(lua_State* L, int index, OpOptions& options, std::string& error_code, std::string& error_message);
    void release_op_options(lua_State* L, OpOptions& options);
    std::shared_ptr<OperationState> make_operation(lua_State* L, const char* module, OpOptions& options, std::function<int(lua_State*)> push_success);
    bool start_operation(
        lua_State* L, const std::shared_ptr<OperationState>& state, Runtime::Job job, std::string& error_code, std::string& error_message);
    void push_operation(lua_State* L, const std::shared_ptr<OperationState>& state);
    OperationState* test_operation_state(lua_State* L, int index);
    OperationState* check_operation_state(lua_State* L, int index);

    std::shared_ptr<Runtime> ensure_runtime(lua_State* L);
    std::shared_ptr<Runtime> get_runtime(lua_State* L);
    void destroy_runtime(lua_State* L);
    bool in_runtime_callback();
    void set_in_runtime_callback(bool value);

    void ensure_operation_metatable(lua_State* L);
    void push_runtime_module(lua_State* L);
    void push_util_module(lua_State* L);
    int module_open(lua_State* L);
    int module_close(lua_State* L);

    int runtime_poll(lua_State* L);
    int runtime_call(lua_State* L);
    int runtime_errors(lua_State* L);
    int runtime_configure(lua_State* L);
    int runtime_stats(lua_State* L);
    int runtime_wait(lua_State* L);
    int runtime_on_error(lua_State* L);

    int operation_await(lua_State* L);
    int operation_on_complete(lua_State* L);
    int operation_on_error(lua_State* L);
    int operation_cancel(lua_State* L);
    int operation_close(lua_State* L);
    int operation_id(lua_State* L);
    int operation_status(lua_State* L);

    int util_now(lua_State* L);
    int util_sleep(lua_State* L);
    int util_await(lua_State* L);
    int util_uuid(lua_State* L);
} // namespace halite
