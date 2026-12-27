// Phase 4: unified Python/import task service.
//
// One TaskService owns every asynchronous plugin action (generic Python actions
// and full staged-import tasks), the per-plugin enable/disable admission gate
// and the cancellation/commit arbitration. All task state transitions happen
// under one service mutex, which makes requestCancel()/tryEnterCommit()/finish()
// atomic with respect to each other (see docs/PLUGINIZATION_PLAN.md §4.2).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "util/config_store.h"
#include "util/error.h"

namespace kforge::plugin
{

/// @brief Lifecycle state of one asynchronous task.
enum class TaskState
{
    Queued,     ///< Accepted but not started yet.
    Running,    ///< Runner is executing.
    Succeeded,  ///< Runner returned a result.
    Failed,     ///< Runner returned an error or threw.
    Cancelled,  ///< Cancellation was requested and the runner stopped.
};

/// @brief Fine-grained phase within a running task.
enum class TaskPhase
{
    None,       ///< Generic actions: state "running", no sub-phase.
    Queued,     ///< Accepted but not started yet.
    Staging,    ///< Staged-import: plugin writes its private staging dir (cancellable).
    Committing, ///< Staged-import: host validation/merge/commit (not cancellable).
};

/// @brief Returns the stable name of a task state.
/// @param state The state to name.
/// @return A static string such as "running" or "succeeded".
const char* task_state_name(TaskState state);
/// @brief Returns the stable name of a task phase.
/// @param phase The phase to name.
/// @return A static string such as "staging" or "committing".
const char* task_phase_name(TaskPhase phase);
/// @brief Tests whether a state is terminal.
/// @param state The state to test.
/// @return `true` for succeeded, failed, or cancelled.
bool task_state_is_terminal(TaskState state);

/// @brief Public snapshot of one task; copies are safe to hand to HTTP handlers.
struct TaskRecord
{
    std::string task_id;
    std::string plugin_id;
    std::string action;
    TaskState state{TaskState::Queued};
    TaskPhase phase{TaskPhase::Queued};
    bool cancelable{false};
    bool cancel_requested{false};
    int revision{0};  ///< Plugin state revision captured when the task was created.
    std::int64_t created_at_ms{0};
    std::int64_t started_at_ms{0};
    std::int64_t finished_at_ms{0};
    std::optional<nlohmann::json> result;
    std::string error;
    bool uncertain{false};
    std::optional<std::string> client_request_id;
    std::uint64_t event_revision{};
    bool short_read_result{};
    bool result_expired{};
    bool result_omitted{};
};

/// @brief Lightweight update published to the observer.
struct TaskUpdate
{
    std::string id;
    TaskState state{};
    TaskPhase phase{};
    bool cancelable{};
    bool cancel_requested{};
    std::uint64_t revision{};
};

/// @brief Outcome of a cancellation request.
enum class CancelStatus
{
    CancelRequested,   ///< The task was asked to stop.
    AlreadyRequested,  ///< A cancellation was already pending.
    NotCancelable,     ///< The task cannot be cancelled in its current phase.
    Terminal,          ///< The task already finished.
    NotFound,          ///< No task with that id exists.
};
/// @brief Returns the stable name of a cancellation status.
/// @param status The status to name.
/// @return A static machine-readable string.
const char* cancel_status_name(CancelStatus status);

/// @brief Cancellation response: status plus the latest task snapshot.
struct CancelReply
{
    CancelStatus status{CancelStatus::NotFound};
    TaskRecord task;
};

/// @brief Result of admission + registration.
///
/// `code` is a stable machine-readable reason: "disabled", "busy", "stopped",
/// "invalid", "start_failed".
struct SubmitReply
{
    bool ok{false};
    std::string code;
    std::string error;
    std::string task_id;
    TaskState state{TaskState::Queued};
};

/// @brief Resource limits applied by the task service.
struct TaskLimits
{
    std::size_t max_retained{256};          ///< Terminal records kept (oldest evicted first).
    std::size_t max_global_concurrent{16};  ///< Owned workers across all plugins, including finalization.
    std::size_t max_per_plugin_concurrent{4};
    std::size_t max_short_result_bytes{16u * 1024u * 1024u};
};

/// @brief Admission state of one plugin.
struct PluginState
{
    bool enabled{true};
    int revision{0};
};

/// @brief Result of enabling or disabling a plugin.
struct PluginStateReply
{
    bool ok{false};
    std::string code;  ///< "revision_conflict", "stopped", "persist_failed"
    std::string error;
    bool enabled{true};
    int revision{0};
    std::vector<std::string> cancel_requested;  ///< Tasks newly asked to cancel.
};

/// @brief Unified Python/import task service.
///
/// One TaskService owns every asynchronous plugin action (generic Python actions
/// and full staged-import tasks), the per-plugin enable/disable admission gate,
/// and the cancellation/commit arbitration. All task state transitions happen
/// under one service mutex, which makes requestCancel()/tryEnterCommit()/finish()
/// atomic with respect to each other (see docs/PLUGINIZATION_PLAN.md §4.2).
class TaskService
{
    struct Task;

public:
    /// @brief Context handed to a Runner.
    ///
    /// It is the only way a task observes cancellation and publishes
    /// staged-import phases / commit intent.
    class Context
    {
    public:
        /// @brief True once cancellation was requested for this task.
        ///
        /// Also true when the service is shutting down (global fallback, same as
        /// PluginManager::execute).
        /// @return `true` when the runner should stop.
        bool cancelled() const noexcept;
        /// @brief Returns whether a cancellation is pending for this task.
        /// @return `true` when cancel was requested.
        bool cancel_requested() const noexcept;

        /// @brief Atomically crosses from "staging" to "committing".
        ///
        /// Staging is cancellable; committing is not. Returns false when a cancel
        /// won the race — the caller must not write anything.
        /// @return `true` when the task entered the commit phase.
        bool try_enter_commit();
        /// @brief Publishes a sub-phase for progress display (no-op after commit).
        /// @param phase The phase to display.
        void set_phase(TaskPhase phase);
        /// @brief Marks a failed result as "repository may have changed".
        ///
        /// Used for write actions interrupted by timeout/overflow/shutdown.
        /// @param uncertain Whether the repository state is uncertain.
        void set_uncertain(bool uncertain);

        /// @brief Returns the plugin state revision captured at task creation.
        /// @return The captured revision.
        int revision() const noexcept;
        /// @brief Returns the owning plugin id.
        /// @return The plugin id.
        const std::string& plugin_id() const noexcept;
        /// @brief Returns the action id being executed.
        /// @return The action id.
        const std::string& action() const noexcept;

    private:
        friend class TaskService;
        Context(TaskService* service, std::shared_ptr<Task> task);
        TaskService* service_;
        std::shared_ptr<Task> task_;
    };

    /// @brief Executes one task.
    ///
    /// Must observe Context::cancelled() and must return a JSON result on
    /// success (the task then becomes "succeeded").
    using Runner = std::function<util::Result<nlohmann::json>(Context&)>;

    /// @brief Optional observer notified after every task update.
    using Observer = std::function<void(const TaskUpdate&)>;
    /// @brief Constructs the service.
    /// @param config Optional config store; nullptr keeps enable state in memory.
    /// @param limits Resource limits.
    /// @param observer Optional update observer.
    explicit TaskService(util::ConfigStore* config = nullptr, TaskLimits limits = {}, Observer observer = {});
    ~TaskService();

    TaskService(const TaskService&) = delete;
    TaskService& operator=(const TaskService&) = delete;

    /// @brief Admits and starts a task.
    ///
    /// Rejects when the plugin is disabled, the concurrency caps are reached, or
    /// the service was shut down.
    /// @param plugin_id Owning plugin id.
    /// @param action Action id.
    /// @param cancelable Whether the task may be cancelled.
    /// @param runner The function that executes the task.
    /// @param client_request_id Optional idempotency key from the caller.
    /// @param short_read_result Whether the result is a short read payload.
    /// @return Admission and registration result.
    SubmitReply submit(const std::string& plugin_id, const std::string& action,
                       bool cancelable, Runner runner,
                       std::optional<std::string> client_request_id = std::nullopt,
                       bool short_read_result = false,
                       bool blocks_db_reset = false);

    /// @brief Closes admission for database-reset-blocking tasks (e.g. staged imports),
    /// requests cancellation on cancellable pre-commit tasks, and waits for all
    /// in-flight/committing reset-blocking tasks to finish through final publish.
    /// Does not hold writer, file, or task-exit locks while waiting.
    /// Returns false (and restores admission) if timeout expires before draining.
    [[nodiscard]] bool begin_reset_drain(
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);
    [[nodiscard]] bool begin_reset_drain_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);
    /// @brief Re-opens admission for database-reset-blocking tasks after reset finishes.
    void end_reset_drain() noexcept;

    /// @brief Returns one task record, if it still exists.
    /// @param task_id The task id.
    /// @return The record, or nullopt.
    std::optional<TaskRecord> get(const std::string& task_id) const;
    /// @brief Lists all retained tasks for one plugin.
    /// @param plugin_id The plugin id.
    /// @return Task records in service order.
    std::vector<TaskRecord> list_for_plugin(const std::string& plugin_id) const;

    /// @brief Registers a cancel request.
    ///
    /// Never writes a terminal state; the cancelled terminal state is published
    /// by finish() after the runner has stopped.
    /// @param task_id The task to cancel.
    /// @return Cancellation status and the latest record.
    CancelReply cancel(const std::string& task_id);

    /// @brief Blocks until the task is terminal and its runner has returned.
    /// @param task_id The task to wait for.
    /// @return The final record, or nullopt when the record was evicted.
    std::optional<TaskRecord> wait_terminal(const std::string& task_id);

    /// @brief Returns the admission state of one plugin.
    /// @param plugin_id The plugin id.
    /// @return Enabled flag and revision.
    PluginState plugin_state(const std::string& plugin_id) const;
    /// @brief Tests whether admission is open for one plugin.
    /// @param plugin_id The plugin id.
    /// @return `true` when the plugin is enabled.
    bool is_plugin_enabled(const std::string& plugin_id) const;
    /// @brief Returns the admission revision of one plugin.
    /// @param plugin_id The plugin id.
    /// @return The revision used for CAS updates.
    int plugin_revision(const std::string& plugin_id) const;

    /// @brief Enables or disables admission for one plugin.
    ///
    /// Persisted to plugins.<id>.enabled. Disabling closes admission under the
    /// same lock and then requests cancellation for cancellable, non-committing
    /// tasks; the reply lists only the newly requested task ids.
    /// @param plugin_id The plugin id.
    /// @param enabled Whether admission should be open.
    /// @param if_revision Optional CAS guard.
    /// @return The new state, or a conflict/stop/persist error.
    PluginStateReply set_plugin_enabled(const std::string& plugin_id, bool enabled,
                                        std::optional<int> if_revision = std::nullopt);

    /// @brief Closes admission and waits for every worker to finish.
    ///
    /// Requests cancellation on cancellable tasks, then waits for every worker.
    /// Idempotent. Terminal records are kept.
    void shutdown_all();
    /// @brief Returns `true` once shutdown_all() ran.
    /// @return The stopped flag.
    bool is_stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }
    /// @brief Returns the number of live worker threads.
    /// @return The worker count.
    std::size_t worker_count() const;

private:
    friend struct TaskServiceTestAccess;

    struct PluginStateEntry
    {
        bool enabled{true};
        int revision{0};
    };

    // All record/state mutations (and finish/CAS) use mutex_.
    mutable std::mutex mutex_;
    std::condition_variable finished_cv_;  // task completion and shutdown convergence
    bool shutdown_joining_{false};  // protected by mutex_
    bool shutdown_finished_{false};
    bool reset_paused_{false};      // protected by mutex_: blocks new reset-blocking tasks
    std::atomic<bool> stopped_{false};
    util::ConfigStore* config_{nullptr};
    TaskLimits limits_;
    Observer observer_;

    std::unordered_map<std::string, std::shared_ptr<Task>> tasks_;
    mutable std::unordered_map<std::string, PluginStateEntry> plugin_states_;
    std::size_t terminal_count_{0};
    std::size_t short_result_bytes_{0};
    std::size_t active_global_{0};
    std::unordered_map<std::string, std::size_t> active_per_plugin_;
    std::uint64_t next_sequence_{0};
    struct Worker
    {
        std::shared_ptr<Task> task;
        std::thread thread;
    };
    // Separate from mutex_: worker ownership/start/reaping/shutdown are serialized,
    // but joining must never hold the mutex needed by run_task()/finish().
    mutable std::mutex workers_mutex_;
    std::vector<Worker> workers_;
    // Empty in production: launch the lambda directly with std::thread. Tests
    // inject a factory to cover start failure and shutdown interleaving.
    std::function<std::thread(std::function<void()>)> launch_worker_;

    PluginStateEntry& plugin_state_locked(const std::string& plugin_id) const;
    void reap_completed_workers();  // requires workers_mutex_, never mutex_
    void run_task(std::shared_ptr<Task> task, Runner runner);
    void finish(const std::shared_ptr<Task>& task, TaskState outcome,
                std::optional<nlohmann::json> result, std::string error, bool uncertain);
    bool enter_commit(const std::shared_ptr<Task>& task);
    void set_task_phase(const std::shared_ptr<Task>& task, TaskPhase phase);
    void set_task_uncertain(const std::shared_ptr<Task>& task, bool uncertain);
    void evict_terminal_locked();
    void evict_short_results_locked();
    bool persist_enabled(const std::string& plugin_id, bool enabled);
    TaskRecord snapshot_locked(const Task& task, bool summary = false) const;
    void notify_update(const TaskUpdate& update) const noexcept;
};

}  // namespace kforge::plugin
