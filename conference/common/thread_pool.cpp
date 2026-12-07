#include "thread_pool.hpp"

namespace conf {

std::size_t resolve_thread_count(std::size_t configured) {
  if (configured != 0) return configured;
  unsigned hw = std::thread::hardware_concurrency();
  return hw == 0 ? 1 : static_cast<std::size_t>(hw);
}

ThreadPool::ThreadPool(std::size_t thread_count)
    : guard_(boost::asio::make_work_guard(io_.get_executor())) {
  std::size_t n = resolve_thread_count(thread_count);
  threads_.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    threads_.emplace_back([this] { io_.run(); });
  }
}

ThreadPool::~ThreadPool() { stop(); }

void ThreadPool::stop() {
  guard_.reset();  // allow run() to return once the queue drains
  for (auto& t : threads_) {
    if (t.joinable()) t.join();
  }
  threads_.clear();
}

}  // namespace conf
