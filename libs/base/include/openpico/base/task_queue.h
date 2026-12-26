#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

namespace openpico::base {

// Boost 1.90 Asio-backed serial (or pooled) async execution queue with clean RAII stop.
class TaskQueue : public std::enable_shared_from_this<TaskQueue> {
 public:
  class TimerHandle {
   public:
    TimerHandle() = default;
    explicit TimerHandle(std::shared_ptr<boost::asio::steady_timer> timer)
        : timer_(std::move(timer)) {}

    void Cancel() noexcept;
    [[nodiscard]] bool Valid() const noexcept { return timer_ != nullptr; }

   private:
    std::shared_ptr<boost::asio::steady_timer> timer_;
  };

  explicit TaskQueue(std::string name = "openpico-io", size_t thread_count = 1);
  ~TaskQueue();

  TaskQueue(const TaskQueue&) = delete;
  TaskQueue& operator=(const TaskQueue&) = delete;

  void Start();
  void Stop();
  // Blocks (bounded) until any in-progress Stop() finishes joining worker threads.
  // Safe to call from non-worker threads before direct fallback socket/acceptor close.
  bool WaitUntilStopped(std::chrono::milliseconds max_wait = std::chrono::milliseconds(500)) const;

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool IsCurrentThread() const noexcept;
  [[nodiscard]] const std::string& Name() const noexcept { return name_; }

  [[nodiscard]] boost::asio::io_context& IoContext() noexcept { return state_->io_context; }
  [[nodiscard]] boost::asio::any_io_executor Executor() noexcept {
    return state_->io_context.get_executor();
  }

  void Post(std::function<void()> task);
  TimerHandle PostDelayed(std::chrono::milliseconds delay, std::function<void()> task);

 private:
  struct State {
    boost::asio::io_context io_context;
  };
  using WorkGuard = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;

  std::string name_;
  size_t thread_count_ = 1;
  std::shared_ptr<State> state_;
  std::mutex lifecycle_mutex_;
  std::unique_ptr<WorkGuard> work_guard_;
  mutable std::mutex workers_mutex_;
  std::vector<std::jthread> workers_;
  std::vector<std::thread::id> worker_ids_;
  mutable std::mutex stopped_mutex_;
  mutable std::condition_variable stopped_cv_;
  std::atomic<bool> workers_active_{false};
  std::atomic<bool> running_{false};
};

// Waits for a promise posted to a TaskQueue strand with a bounded timeout and early exit if the
// TaskQueue stops before running the handler (preventing Close()/Stop() circular deadlocks).
[[nodiscard]] bool WaitForTaskQueueFuture(
    const TaskQueue& queue, std::future<void>& fut,
    std::chrono::milliseconds max_wait = std::chrono::milliseconds(500));

}  // namespace openpico::base
