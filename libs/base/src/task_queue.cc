#include "openpico/base/task_queue.h"

#include <pthread.h>

#include <algorithm>
#include <utility>

#include <boost/asio/post.hpp>

#include "openpico/base/log.h"

namespace openpico::base {

void TaskQueue::TimerHandle::Cancel() noexcept {
  if (timer_ != nullptr) {
    boost::system::error_code ignored;
    timer_->cancel();
    (void)ignored;
  }
}

TaskQueue::TaskQueue(std::string name, size_t thread_count)
    : name_(std::move(name)),
      thread_count_(std::max<size_t>(1, thread_count)),
      state_(std::make_shared<State>()) {}

TaskQueue::~TaskQueue() {
  Stop();
}

void TaskQueue::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }

  state_->io_context.restart();
  work_guard_ = std::make_unique<WorkGuard>(boost::asio::make_work_guard(state_->io_context));

  std::lock_guard<std::mutex> lock(workers_mutex_);
  workers_.reserve(thread_count_);
  worker_ids_.reserve(thread_count_);

  for (size_t i = 0; i < thread_count_; ++i) {
    workers_.emplace_back([state = state_, name = name_]() {
      if (!name.empty()) {
        std::string short_name = name.substr(0, 15);
        ::pthread_setname_np(::pthread_self(), short_name.c_str());
      }
      state->io_context.run();
    });
    worker_ids_.push_back(workers_.back().get_id());
  }
}

void TaskQueue::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  // Release work guard first so cancelled/already-posted handlers drain cleanly.
  work_guard_.reset();

  const bool on_worker = IsCurrentThread();
  if (!on_worker) {
    // Give already-queued cancellation handlers up to 100ms to finish before forced stop.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (!state_->io_context.stopped() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  state_->io_context.stop();

  std::vector<std::jthread> to_join;
  {
    std::lock_guard<std::mutex> lock(workers_mutex_);
    to_join = std::move(workers_);
    workers_.clear();
    worker_ids_.clear();
  }

  const auto current_id = std::this_thread::get_id();
  for (auto& worker : to_join) {
    if (worker.joinable()) {
      if (worker.get_id() == current_id) {
        OPENPICO_LOG_WARN("TaskQueue::Stop called from worker thread '{}'; detaching", name_);
        worker.detach();
      } else {
        worker.join();
      }
    }
  }
}

bool TaskQueue::IsCurrentThread() const noexcept {
  const auto current = std::this_thread::get_id();
  std::lock_guard<std::mutex> lock(workers_mutex_);
  for (const auto& id : worker_ids_) {
    if (id == current) {
      return true;
    }
  }
  return false;
}

void TaskQueue::Post(std::function<void()> task) {
  if (!task) {
    return;
  }
  boost::asio::post(state_->io_context, std::move(task));
}

TaskQueue::TimerHandle TaskQueue::PostDelayed(std::chrono::milliseconds delay,
                                              std::function<void()> task) {
  auto timer = std::make_shared<boost::asio::steady_timer>(state_->io_context);
  timer->expires_after(delay);
  timer->async_wait([timer, fn = std::move(task)](const boost::system::error_code& ec) mutable {
    if (!ec && fn) {
      fn();
    }
  });
  return TimerHandle(std::move(timer));
}

}  // namespace openpico::base
