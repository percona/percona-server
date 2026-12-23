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

#include <gtest/gtest.h>

#include "components/audit_log_filter/audit_rule_load_retry.h"

namespace audit_log_filter {
namespace {

using namespace std::chrono_literals;

TEST(AuditRuleLoadRetry, FirstLookupRetriesOnceBeforeTheDelay) {
  AuditRuleLoadRetry retry;
  const AuditRuleLoadRetry::Clock::time_point start{};
  EXPECT_TRUE(retry.may_retry(1, false, start));
  retry.record_failure(1, 0, start);
  EXPECT_FALSE(retry.may_retry(1, false, start + 999ms));
  EXPECT_TRUE(retry.may_retry(1, false, start + 1s));
  // A newly attached account does not wait after an isolated failure.
  EXPECT_TRUE(retry.may_retry(1, true, start + 1ms));
  retry.record_failure(1, 0, start + 1ms);
  // After the second failure every lookup waits for the delay.
  EXPECT_FALSE(retry.may_retry(1, true, start + 2s));
  EXPECT_FALSE(retry.may_retry(1, false, start + 2s));
  EXPECT_TRUE(retry.may_retry(1, true, start + 2001ms));
  EXPECT_TRUE(retry.may_retry(1, false, start + 2001ms));
  // An invalidation permits a new read at once, and one prompt retry again.
  EXPECT_TRUE(retry.may_retry(2, false, start + 2s));
  retry.record_failure(2, 0, start + 2s);
  EXPECT_FALSE(retry.may_retry(2, false, start + 2s + 1ms));
  EXPECT_TRUE(retry.may_retry(2, true, start + 2s + 1ms));
}

TEST(AuditRuleLoadRetry, RetryDelayDoublesForOneGeneration) {
  AuditRuleLoadRetry retry;
  AuditRuleLoadRetry::Clock::time_point now{};
  // Fail every retry of one generation which is permitted after its delay.
  for (const int delay : {1, 2, 4, 8, 16, 32, 60, 60}) {
    ASSERT_TRUE(retry.may_retry(1, false, now)) << delay;
    retry.record_failure(1, 0, now);
    now += std::chrono::seconds(delay);
    EXPECT_FALSE(retry.may_retry(1, false, now - 1ms)) << delay;
  }
  EXPECT_FALSE(retry.may_retry(1, true, now - 1ms));
  // The delay of a new generation starts from one second again.
  ASSERT_TRUE(retry.may_retry(2, false, now - 1ms));
  retry.record_failure(2, 0, now);
  EXPECT_FALSE(retry.may_retry(2, false, now + 999ms));
  EXPECT_TRUE(retry.may_retry(2, false, now + 1s));
}

TEST(AuditRuleLoadRetry,
     LogBackoffSurvivesInvalidationsAndResetsOnPublication) {
  AuditRuleLoadRetry retry;
  const AuditRuleLoadRetry::Clock::time_point start{};
  int version = 0;
  // Offer a failure every second, including fresh invalidations.
  for (int second = 0; second <= 183; ++second) {
    const bool expected = second == 0 || second == 1 || second == 3 ||
                          second == 7 || second == 15 || second == 31 ||
                          second == 63 || second == 123 || second == 183;
    EXPECT_EQ(expected,
              retry.record_failure(second + 1, version,
                                   start + std::chrono::seconds(second)))
        << second;
  }
  ++version;
  EXPECT_TRUE(retry.record_failure(185, version, start + 184s));
  EXPECT_FALSE(retry.record_failure(185, version, start + 184s + 1ms));
  EXPECT_TRUE(retry.record_failure(185, version, start + 185s));
}

}  // namespace
}  // namespace audit_log_filter
