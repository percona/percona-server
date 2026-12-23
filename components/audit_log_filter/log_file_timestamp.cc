/* Copyright (c) 2025 Percona LLC and/or its affiliates. All rights reserved.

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

#include "components/audit_log_filter/log_file_timestamp.h"
#include <algorithm>
#include <ctime>
#include <regex>
#include <string>
#include <tuple>
#include "my_dbug.h"

namespace audit_log_filter {

namespace {

// A rotation time or the timestamp of a key ID, with a sequence number
const char *const kTimestampPattern =
    R"(\.(\d{4})(\d{2})(\d{2})T(\d{2})(\d{2})(\d{2})(-(\d+))?)";

/**
 * @brief Set a timestamp from a match of kTimestampPattern.
 *
 * @param match Match results
 * @param first Index of the first group of kTimestampPattern in match
 * @param[out] ts Timestamp to set
 */
void set_timestamp(const std::smatch &match, const size_t first,
                   LogFileTimestamp &ts) {
  std::tm tm = {};
  tm.tm_year = std::stoi(match[first]) - 1900;
  tm.tm_mon = std::stoi(match[first + 1]) - 1;
  tm.tm_mday = std::stoi(match[first + 2]);
  tm.tm_hour = std::stoi(match[first + 3]);
  tm.tm_min = std::stoi(match[first + 4]);
  tm.tm_sec = std::stoi(match[first + 5]);
  // For an ambiguous local timestamp mktime may choose either occurrence.
  tm.tm_isdst =
      DBUG_EVALUATE_IF("audit_log_filter_parse_daylight_rotation", 1, -1);

  // YYYYMMDDTHHMMSS
  ts.label.assign(match[first].first, match[first].first + 15);
  ts.timestamp = std::chrono::system_clock::from_time_t(std::mktime(&tm));
  ts.seq = match[first + 7].length() != 0 ? std::stoul(match[first + 7]) : 0;
}

}  // namespace

LogFileTimestamp::LogFileTimestamp(const std::filesystem::path &path,
                                   const std::string &log_file_name,
                                   const bool may_be_encrypted) {
  try {
    static const std::regex rotation_time_regex{kTimestampPattern};
    // The suffixes of a compressed and of an encrypted log
    static const std::regex suffixes_regex{
        R"((\.gz)?(\.\d{8}T\d{6}-\d+\.enc)?)"};
    // The first timestamp in a name and what follows it
    static const std::regex first_timestamp_regex{std::string{"^.*?"} +
                                                  kTimestampPattern + "(.*)"};

    const auto filename = path.filename().string();
    std::smatch match;

    // The rotation time is put before the first extension of the name
    const auto base_length =
        std::min(log_file_name.find('.'), log_file_name.length());
    const auto extensions_length = log_file_name.length() - base_length;

    // Check for the extensions of log_file_name and the suffixes at pos. A
    // file that is not encrypted has no key ID in its name.
    const auto is_name_end = [&](std::string::const_iterator pos) {
      std::smatch suffixes;
      return static_cast<size_t>(filename.cend() - pos) >= extensions_length &&
             std::equal(log_file_name.cbegin() + base_length,
                        log_file_name.cend(), pos) &&
             std::regex_match(pos + extensions_length, filename.cend(),
                              suffixes, suffixes_regex) &&
             (may_be_encrypted || !suffixes[2].matched);
    };

    if (log_file_name.empty()) {
      if (!std::regex_match(filename, match, first_timestamp_regex)) {
        return;
      }

      if (may_be_encrypted && match[8].length() != 0 && match[9] == ".enc") {
        // Only an encryption key timestamp, not a rotation timestamp
        return;
      }

      set_timestamp(match, 1, *this);
      return;
    }

    // Not a log file until its name proves to be one
    is_log_file = false;

    if (filename.compare(0, base_length, log_file_name, 0, base_length) != 0) {
      return;
    }

    const auto pos = filename.cbegin() + base_length;

    if (is_name_end(pos)) {
      // The not rotated log
      is_log_file = true;
      is_named_after_log_file = true;
      return;
    }

    // The rotation time follows the base name. A timestamp anywhere else in
    // the name is not one.
    if (!std::regex_search(pos, filename.cend(), match, rotation_time_regex,
                           std::regex_constants::match_continuous)) {
      return;
    }

    const auto time_end = pos + match.length();

    const std::string rest{time_end, filename.cend()};

    if (may_be_encrypted && match[8].length() != 0 && rest == ".enc") {
      // The key ID of a not rotated encrypted log, written when
      // audit_log_filter.file had no extension. This comes first: when
      // audit_log_filter.file ends with .enc, a log rotated in the same
      // second as another one has the same name, but it is not encrypted.
      return;
    }

    if (is_name_end(time_end)) {
      is_named_after_log_file = true;
    } else if (!rest.empty() && rest.front() != '.') {
      // A log written under another audit_log_filter.file has other
      // extensions after the rotation time
      return;
    }

    is_log_file = true;
    set_timestamp(match, 1, *this);
  } catch (...) {
    timestamp.reset();
    label.clear();
    seq = 0;
    is_log_file = false;
    is_named_after_log_file = false;
  }
}

bool operator<(const LogFileTimestamp &lhs,
               const LogFileTimestamp &rhs) noexcept {
  if (!lhs.timestamp && !rhs.timestamp) return false;
  if (!lhs.timestamp) return false;
  if (!rhs.timestamp) return true;

  return std::tie(lhs.timestamp.value(), lhs.seq) <
         std::tie(rhs.timestamp.value(), rhs.seq);
}

}  // namespace audit_log_filter
