#pragma once

// Boost.Asio thread pool for the server's control executor. Runs one
// io_context on a fixed number of worker threads. Post handlers to io() or via
// post(); they run until stop() (or destruction) drains them.

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <cstddef>
#include <thread>
#include <utility>
#include <vector>

namespace conf {

// Resolve a configured thread count: 0 means "auto" -> hardware_concurrency
// (or 1 if the hardware value is unavailable).
std::size_t resolve_thread_count(std::size_t configured);

class ThreadPool {
 public:
  // thread_count == 0 selects hardware_concurrency (see resolve_thread_count).
  explicit ThreadPool(std::size_t thread_count = 0);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // The io_context handlers are executed on.
  boost::asio::io_context& io() noexcept { return io_; }

  // Number of worker threads currently running.
  std::size_t thread_count() const noexcept { return threads_.size(); }

  // Post a handler to the pool.
  template <class F>
  void post(F&& f) {
    boost::asio::post(io_, std::forward<F>(f));
  }

  // Stop accepting work and wait for in-flight handlers to complete. Safe to
  // call more than once. Must be called from outside the pool (not from a
  // handler running on one of its threads).
  void stop();

 private:
  boost::asio::io_context io_;
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard_;
  std::vector<std::thread> threads_;
};

}  // namespace conf
