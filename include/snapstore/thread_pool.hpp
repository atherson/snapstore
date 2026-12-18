#pragma once
// Fixed-size thread pool built on std::jthread + std::stop_token.
//
// Shutdown semantics: the destructor requests stop, but workers keep running until the queue
// is empty, so every task submitted before destruction is executed. Exceptions thrown by a
// task are captured in its std::future.

#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <vector>

namespace snapstore {

class ThreadPool {
public:
    explicit ThreadPool(unsigned threads) {
        if (threads == 0) threads = 1;
        workers_.reserve(threads);
        for (unsigned i = 0; i < threads; ++i)
            workers_.emplace_back([this](std::stop_token st) { run(st); });
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    ~ThreadPool() {
        for (auto& w : workers_) w.request_stop();
        // workers_ is declared last, so the jthreads join (draining the queue) before the
        // mutex / condition variable / queue are destroyed.
    }

    template <class F>
    [[nodiscard]] auto submit(F&& f) -> std::future<std::invoke_result_t<std::decay_t<F>>> {
        using R = std::invoke_result_t<std::decay_t<F>>;
        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
        auto fut = task->get_future();
        {
            std::lock_guard lk(mutex_);
            queue_.emplace_back([task] { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }

    [[nodiscard]] std::size_t size() const noexcept { return workers_.size(); }

private:
    void run(std::stop_token st) {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lk(mutex_);
                cv_.wait(lk, st, [this] { return !queue_.empty(); });
                if (queue_.empty()) return;  // stop requested and nothing left to drain
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            job();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::jthread> workers_;
};

}  // namespace snapstore
