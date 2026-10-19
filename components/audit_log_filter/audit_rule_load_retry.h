/* Copyright (c) 2026 Percona LLC and/or its affiliates. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

#ifndef AUDIT_LOG_FILTER_RULE_LOAD_RETRY_H_INCLUDED
#define AUDIT_LOG_FILTER_RULE_LOAD_RETRY_H_INCLUDED

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace audit_log_filter {

// Accessed only by the thread holding the registry's lazy-loader flag.
class AuditRuleLoadRetry {
 public:
  using Clock = std::chrono::steady_clock;

  // A failed load of a generation is retried only after its delay, whichever
  // session asks. While loads keep failing, the number of table reads does
  // not depend on the number of connections. A newly attached account gets
  // one prompt retry after the first failure of a generation, so the first
  // login after a transient error already uses the current rules.
  bool may_retry(uint64_t generation, bool first_lookup,
                 Clock::time_point now) const noexcept {
    return generation != m_failed_generation ||
           (first_lookup && !m_repeated_failure) || now >= m_retry_after;
  }

  // Return true when the lazy loader should report this failure. Invalidating
  // the registry permits a new read. Only a successful publication starts a
  // new series of diagnostics.
  bool record_failure(uint64_t generation, uint64_t published_version,
                      Clock::time_point now) noexcept {
    using namespace std::chrono_literals;
    // The delay doubles while loads of one generation keep failing. A load
    // reports each row it rejects, so this limits those messages as well.
    m_repeated_failure = generation == m_failed_generation;
    if (!m_repeated_failure) {
      m_retry_interval = 1s;
    }
    m_failed_generation = generation;
    m_retry_after = now + m_retry_interval;
    m_retry_interval = std::min(2 * m_retry_interval, 60s);

    if (published_version != m_reported_version) {
      m_log_interval = 1s;
    } else if (now < m_log_after) {
      return false;
    }
    m_reported_version = published_version;
    m_log_after = now + m_log_interval;
    m_log_interval = std::min(2 * m_log_interval, 60s);
    return true;
  }

 private:
  uint64_t m_failed_generation{0};
  bool m_repeated_failure{false};
  Clock::time_point m_retry_after{Clock::time_point::min()};
  std::chrono::seconds m_retry_interval{1};
  uint64_t m_reported_version{0};
  Clock::time_point m_log_after{Clock::time_point::min()};
  std::chrono::seconds m_log_interval{1};
};

}  // namespace audit_log_filter
#endif  // AUDIT_LOG_FILTER_RULE_LOAD_RETRY_H_INCLUDED
