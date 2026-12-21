/*****************************************************************************

Copyright (c) 2026, Percona LLC.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License, version 2.0,
as published by the Free Software Foundation.

This program is designed to work with certain software (including
but not limited to OpenSSL) that is licensed under separate terms,
as designated in a particular file or component or in included license
documentation.  The authors of MySQL hereby grant you an additional
permission to link the program and your derivative works with the
separately licensed software that they have either included with
the program or referenced in the documentation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License, version 2.0, for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

*****************************************************************************/

#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include "storage/innobase/include/ut0flat_combiner.h"

TEST(ut0flat_combiner, publish_results_before_stack_reuse) {
  struct Argument {
    Argument(unsigned &counter, unsigned &out)
        : count(&counter), result(&out) {}
    Argument(Argument &&) = default;

    unsigned *count;
    unsigned *result;
  };
  constexpr auto increment = [](Argument arg) {
    auto &counter = *arg.count;
    *arg.result = ++counter;
  };
  ut::Flat_combiner<Argument, increment> combiner;
  std::mutex mutex;
  unsigned count = 0;
  std::array<std::thread, 16> threads;
  std::atomic<unsigned> ready{0};
  mutex.lock();
  for (auto &thread : threads) {
    thread = std::thread([&] {
      ++ready;
      for (unsigned j = 0; j < 1000; ++j) {
        unsigned result = 0;
        combiner.run(
            {count, result}, [&] { return mutex.try_lock(); },
            [&] { mutex.lock(); }, [&] { mutex.unlock(); });
        ASSERT_NE(result, 0U);
      }
    });
  }
  while (ready < threads.size()) std::this_thread::yield();
  mutex.unlock();
  for (auto &thread : threads) thread.join();
  EXPECT_EQ(count, threads.size() * 1000);
}
