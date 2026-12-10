/* Copyright (c) 2026, Percona and/or its affiliates.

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
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include <gtest/gtest.h>

#include <string>

#include "mysql/binlog/event/binlog_event.h"

namespace mysql::binlog::event::unittests {

/*
  PS-11613: get_event_type_as_string() returned "Unknown" for
  HEARTBEAT_LOG_EVENT_V2 because the type was missing from the lookup table.
*/
TEST(EventTypeAsStringTest, HeartbeatV1AndV2AreNamedHeartbeat) {
  EXPECT_EQ("Heartbeat", get_event_type_as_string(HEARTBEAT_LOG_EVENT));
  EXPECT_EQ("Heartbeat", get_event_type_as_string(HEARTBEAT_LOG_EVENT_V2));
}

/*
  Every event type from HEARTBEAT_LOG_EVENT up to the last MySQL event type is
  a contiguous range of types in active use. None of them may fall back to
  "Unknown"; this guards against new types being added to Log_event_type
  without a matching entry in the name table.
*/
TEST(EventTypeAsStringTest, RecentEventTypesHaveNames) {
  const std::string &unknown = get_event_type_as_string(UNKNOWN_EVENT);
  ASSERT_EQ("Unknown", unknown);

  for (int type = HEARTBEAT_LOG_EVENT; type < MYSQL_END_EVENT; ++type) {
    const auto event_type = static_cast<Log_event_type>(type);
    EXPECT_NE(unknown, get_event_type_as_string(event_type))
        << "Log_event_type " << type << " has no name";
  }
}

/* Values outside the enum must still fall back to "Unknown". */
TEST(EventTypeAsStringTest, OutOfRangeTypeIsUnknown) {
  EXPECT_EQ("Unknown",
            get_event_type_as_string(static_cast<Log_event_type>(
                static_cast<int>(ENUM_END_EVENT) + 1)));
}

}  // namespace mysql::binlog::event::unittests
