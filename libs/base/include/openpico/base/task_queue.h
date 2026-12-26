#pragma once

#include <atomic>
#include <chrono>
#include <functional>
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
  std::unique_ptr<WorkGuard> work_guard_;
  mutable std::mutex workers_mutex_;
  std::vector<std::jthread> workers_;
  std::vector<std::thread::id> worker_ids_;
  std::atomic<bool> running_{false};
};

}  // namespace openpico::base
