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

#ifndef AUDIT_LOG_FILTER_LOG_FILE_TIMESTAMP_H_INCLUDED
#define AUDIT_LOG_FILTER_LOG_FILE_TIMESTAMP_H_INCLUDED

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace audit_log_filter {

/**
 * @brief Combines a timestamp and a sequence number in a sortable object.
 *
 * It orders log file names, considering the following scenarios:
 * - non-rotated files (timestamp is empty)
 * - rotated files without timestamp collisions (seq == 0)
 * - rotated files with timestamp collisions (seq != 0)
 */
struct LogFileTimestamp {
  LogFileTimestamp() = default;

  /**
   * @brief Get the rotation time from the name of a log file.
   *
   * The log writer names a file <base>[.<rotation time>]<extensions>, where
   * <base><extensions> is the value of audit_log_filter.file, and adds .gz to
   * a compressed and .<key id>.enc to an encrypted file. A file named this
   * way is rotated when it has the rotation time, whatever is in the
   * extensions: they may have a timestamp or .enc of their own.
   *
   * Only such a file is certainly written by the component
   * (is_named_after_log_file is true).
   *
   * A file with other extensions may be a log written under another
   * audit_log_filter.file. It is a rotated log when a timestamp and then
   * nothing or an extension follows the base name, unless the timestamp is
   * a key ID: one with a sequence number and followed by .enc at the end of
   * the name. Its name does not tell it from another file, such as a copy
   * of a rotated log with one more extension: it can be read as a log, but
   * must not be removed as one.
   *
   * Any other file is not a log file (is_log_file is false): one with
   * another base name, with a timestamp anywhere else in the name, or with
   * other extensions and no rotation time.
   *
   * @param path Path or name of a log file
   * @param log_file_name Value of audit_log_filter.file. When it is empty,
   *                      the name is not checked against it, and the first
   *                      timestamp in it is taken, unless it is a key ID.
   * @param may_be_encrypted false when the file is known to be not
   *                         encrypted. Its name has no key ID then: a
   *                         timestamp with a sequence number before .enc is
   *                         the rotation time of a log that was written
   *                         when audit_log_filter.file ended with .enc.
   */
  explicit LogFileTimestamp(const std::filesystem::path &path,
                            const std::string &log_file_name = {},
                            bool may_be_encrypted = true);

  friend bool operator<(const LogFileTimestamp &lhs,
                        const LogFileTimestamp &rhs) noexcept;

  /// false when the name is not one of a log file of the log_file_name
  /// given to the constructor
  bool is_log_file = true;
  /// true when the name is the one the log writer gives to a current or to
  /// a rotated log of the log_file_name given to the constructor
  bool is_named_after_log_file = false;
  std::optional<std::chrono::system_clock::time_point> timestamp;
  // Local calendar field exactly as written, independent of DST resolution.
  std::string label;
  std::size_t seq = 0;
};

}  // namespace audit_log_filter

#endif  // AUDIT_LOG_FILTER_LOG_FILE_TIMESTAMP_H_INCLUDED
