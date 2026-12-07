// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Ivan Stoev
//
// This file is part of VideoServer.
//
// VideoServer is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// VideoServer is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with
// VideoServer. If not, see <https://www.gnu.org/licenses/>.

// Unit tests for thread_pool.hpp: default sizing, explicit thread count, task
// completion, cross-thread distribution, and clean/idempotent shutdown.
#include "thread_pool.hpp"
#include "test_support.hpp"

#include <atomic>
#include <latch>
#include <mutex>
#include <set>
#include <thread>

int main() {
  using namespace conf;
  using namespace test_support;

  // Default -> hardware_concurrency (>= 1); destructor joins cleanly.
  {
    ThreadPool tp;
    CHECK(tp.thread_count() >= 1);
  }

  // Explicit count honored.
  {
    ThreadPool tp(4);
    CHECK_EQ(tp.thread_count(), 4u);
  }

  // Many tasks all complete (drained by stop()).
  {
    ThreadPool tp(4);
    std::atomic<int> counter{0};
    const int N = 5000;
    for (int i = 0; i < N; ++i)
      tp.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
    tp.stop();
    CHECK_EQ(counter.load(), N);
  }

  // Work is actually distributed across distinct threads.
  {
    ThreadPool tp(4);
    std::latch ready(4);
    std::set<std::thread::id> ids;
    std::mutex m;
    for (int i = 0; i < 4; ++i) {
      tp.post([&] {
        {
          std::lock_guard<std::mutex> lk(m);
          ids.insert(std::this_thread::get_id());
        }
        ready.arrive_and_wait();
      });
    }
    tp.stop();
    CHECK_EQ(ids.size(), 4u);
  }

  // stop() is idempotent and leaves no threads.
  {
    ThreadPool tp(2);
    tp.stop();
    tp.stop();
    CHECK_EQ(tp.thread_count(), 0u);
  }

  // resolve_thread_count
  {
    CHECK(resolve_thread_count(0) >= 1);
    CHECK_EQ(resolve_thread_count(1), 1u);
    CHECK_EQ(resolve_thread_count(3), 3u);
  }

  return finish();
}
