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

/** @file include/ut0flat_combiner.h
Flat combining for short operations protected by a single latch. */

#pragma once

#include <atomic>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <utility>
#include "scope_guard.h"
#include "univ.i"  // IWYU pragma: keep
#include "ut0core.h"
#include "ut0dbg.h"
#include "ut0mutex.h"
#include "ut0ut.h"

namespace ut {

/** Execute several callers' operations under one latch acquisition.

When callers contend, the first to publish a request becomes the combiner.
It acquires the latch and applies the same operation to each pending argument.
This shares the cost of acquiring the latch and lets one core keep the
protected data in its cache across successive operations.

Use one instance per latch and operation. Binding the operation to the
combiner type ensures that a caller cannot accidentally submit a different
operation to the same queue. Only the argument is published, so pass all
request-specific data through it.

Apply runs with the executing thread's TLS, including current_thd and DBUG
settings. Check callees for session-specific work before delegating. Apply
must not re-enter this combiner. Neither Apply nor the latch callbacks may
throw. Concurrent requests need not execute in arrival order.

Calls are synchronous. Each operation runs exactly once under the latch and
its effects are visible to the caller on return. The caller must keep the
argument's referents alive until then. The combiner and latch must outlive
all calls, including callers waiting for completion after the latch is free.

Adapted from Hendler, Incze, Shavit and Tzafrir (SPAA 2010),
"Flat Combining and the Synchronization-Parallelism Tradeoff".

@tparam Argument  Request argument with a non-throwing move constructor
@tparam Apply     Operation that consumes the argument under the latch, for
                  example a function pointer or a captureless lambda */
template <typename Argument, auto Apply>
class Flat_combiner {
  static_assert(std::is_nothrow_move_constructible_v<Argument>);

 public:
  /** Consume the argument under an InnoDB mutex, possibly on another thread.
  @pre The caller holds neither the mutex nor a resource the combiner needs.
  @param[in,out] mutex  Mutex shared by all calls on this combiner
  @param[in] arg        Argument for this request
  @param[in] loc        Source location for mutex acquisition diagnostics */
  void run(ib_mutex_t &mutex, Argument arg, Location loc) {
    run(
        std::move(arg),
        [&] { return mutex.trylock(loc.filename, loc.line) == 0; },
        [&] { mutex_enter_inline(&mutex, loc); }, [&] { mutex.exit(); });
  }

  /** Consume the argument using callbacks for one exclusive latch.
  All callers must supply callbacks for the same latch. Only the thread
  executing a group invokes the blocking lock and unlock callbacks for it.
  @pre The caller does not hold the latch or any resource needed by the
  combiner to acquire it or complete the operation.
  @param[in] arg       Argument for this request
  @param[in] try_lock  Return true if the latch was acquired without waiting
  @param[in] lock      Wait for and acquire the same latch
  @param[in] unlock    Release the latch held by the executing thread */
  template <typename Try, typename Lock, typename Unlock>
    requires std::is_invocable_r_v<bool, Try> && std::is_invocable_v<Lock> &&
             std::is_invocable_v<Unlock>
  void run(Argument arg, Try &&try_lock, Lock &&lock,
           Unlock &&unlock) noexcept {
    /* Avoid touching the latch's cache line when a combiner is already
    waiting for it. The relaxed load is only a hint. A direct caller may
    race with a new group but never drains it or allocates a request. */
    auto *head = m_pending.load(std::memory_order_relaxed);
    auto release = [&] { std::forward<Unlock>(unlock)(); };
    if (head == nullptr && std::forward<Try>(try_lock)()) {
      auto guard = create_scope_guard(release);
      Apply(std::move(arg));
      return;
    }

    /* A stack request needs no allocation. Publish its argument and link
    together. A failed CAS supplies the new head, so a caller racing with
    detachment can become the first submitter of the next group. */
    Request mine{head, std::move(arg)};
    while (!m_pending.compare_exchange_weak(mine.next, &mine,
                                            std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
    }
    if (mine.next != nullptr) {
      /* Only the first submitter in this group waits for the latch.
      Followers wait for completion on their own request. This avoids
      acquiring the latch just to discover the work is already done. */
      mine.wait();
      return;
    }

    {
      std::forward<Lock>(lock)();
      auto guard = create_scope_guard(release);
      /* Detach once, after acquiring the latch. This includes requests
      published while we waited without letting later arrivals extend the
      critical section. Acquire makes the published arguments and links
      visible. Walking newest first avoids reversing the list. */
      head = m_pending.exchange(nullptr, std::memory_order_acquire);
      for (auto *request = head; request != nullptr; request = request->next) {
        ut_ad((request == &mine) == (request->next == nullptr));
        Apply(std::move(request->arg));
      }
    }

    /* Wakeups may enter the kernel. A second pass keeps them outside the
    latch. Save next before finish() lets the owner reuse its stack. The
    first submitter is the tail and needs no completion signal. */
    while (head != &mine) {
      auto *next = head->next;
      head->finish();
      head = next;
    }
  }

 private:
  /** A request owned by the submitting thread until run() returns. */
  struct Request {
    /** Previous head, immutable after publication. Put the pointer first
    so a pair of 32-bit argument and state fields can share eight bytes. */
    Request *next;

    /** Argument consumed under the latch. */
    Argument arg;

    /* Match the type used for direct waits. Linux futexes use 32 bits.
    The stable libc++ ABI on the platforms below expects signed 64-bit
    words. Other types can share a wait address with unrelated requests,
    turning notify_one() into a broadcast on that address. */
#if defined(_LIBCPP_VERSION) && \
    (defined(__APPLE__) || defined(__FreeBSD__) || defined(_WIN32))
    using completion_word_t = int64_t;
#else
    using completion_word_t = int32_t;
#endif

    /** Only atomic wait needs PARKED and NOTIFYING. A yielding follower
    stays in SPINNING until the combiner publishes DONE. */
    enum : completion_word_t {
      /** No notification needed yet. */
      SPINNING,

      /** The follower may block and needs a notification. */
      PARKED,

      /** The combiner may still be using the atomic. */
      NOTIFYING,

      /** The result is visible and the request can be destroyed. */
      DONE
    };

    /** A per-request flag allows a targeted wake on direct-wait platforms. */
    std::atomic<completion_word_t> state{SPINNING};

    /** Wait until the operation and any notification have both completed. */
    void wait() {
      /* Followers only read their own flag. Use the shortest nonzero delay
      because their polls do not compete for ownership of the latch.
      innodb_sync_spin_loops is bounded by UINT32_MAX. */
      const auto spins = static_cast<uint32_t>(srv_n_spin_wait_rounds);
      for (uint32_t i = 0; i < spins; ++i) {
        if (state.load(std::memory_order_acquire) == DONE) return;
        ut_delay(1);
      }
#ifdef __cpp_lib_atomic_wait
      /* Either register for a wakeup or observe completion. A failed CAS
      acquires the result if the combiner finished while we were spinning. */
      completion_word_t expected = SPINNING;
      if (!state.compare_exchange_strong(expected, PARKED)) {
        ut_ad(expected == DONE);
        return;
      }
      state.wait(PARKED, std::memory_order_relaxed);
#endif
      /* Without atomic wait, yield to the combiner after spinning. With
      atomic wait, we may still need to wait for notify_one() to return.
      Only an acquire of DONE lets us reuse the request. */
      while (state.load(std::memory_order_acquire) != DONE) {
        std::this_thread::yield();
      }
    }

    /** Publish completion to the follower. Do not access the request after
    publishing DONE, even to notify the follower. */
    void finish() {
#ifdef __cpp_lib_atomic_wait
      /* A spinning follower can observe DONE without a system call. */
      completion_word_t expected = SPINNING;
      if (state.compare_exchange_strong(expected, DONE,
                                        std::memory_order_release,
                                        std::memory_order_relaxed)) {
        return;
      }
      ut_ad(expected == PARKED);

      /* Notifying while the value is still PARKED lets the follower check
      it and go back to sleep with no further wakeup. Storing DONE first
      lets the follower destroy its stack request before notify_one() uses
      the atomic. See Lewis Baker, WG21 P2616R4, "Motivation".

      The relaxed store is sequenced before notify_one(), so a waiter
      blocked on PARKED is eligible to wake. Only the release of DONE
      publishes the result and permits destruction of the request. */
      state.store(NOTIFYING, std::memory_order_relaxed);
      state.notify_one();
#endif
      state.store(DONE, std::memory_order_release);
    }
  };

  /** Head of the next group. Only the first submitter may detach it. */
  std::atomic<Request *> m_pending{nullptr};
};

}  // namespace ut
