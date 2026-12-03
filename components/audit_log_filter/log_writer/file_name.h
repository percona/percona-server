/* Copyright (c) 2023 Percona LLC and/or its affiliates. All rights reserved.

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

#ifndef AUDIT_LOG_FILTER_LOG_WRITER_FILE_NAME_H_INCLUDED
#define AUDIT_LOG_FILTER_LOG_WRITER_FILE_NAME_H_INCLUDED

#include <filesystem>
#include <optional>
#include <string>
#include "components/audit_log_filter/log_file_timestamp.h"
#include "my_dbug.h"

namespace audit_log_filter::log_writer {

class FileName {
 private:
  FileName(bool is_compressed, bool is_encrypted,
           std::string base_file_name_str, std::string key_id_str,
           const LogFileTimestamp &rotation_time)
      : m_is_compressed{is_compressed},
        m_is_encrypted{is_encrypted},
        m_base_name{std::move(base_file_name_str)},
        m_keyring_key_id{std::move(key_id_str)},
        m_rotation_time{rotation_time} {}

 public:
  // Directory entries may have an unreadable target.
  static bool is_regular_file(const std::filesystem::directory_entry &entry) {
    std::error_code ec;
    DBUG_EXECUTE_IF("audit_log_filter_symlink_status_error", {
      if (entry.is_symlink(ec)) return false;
    });
    return entry.is_regular_file(ec);
  }

  /**
   * @brief Parse the name of a log file.
   *
   * @param filename Path or name of a log file
   * @param log_file_name Value of audit_log_filter.file, it tells a rotation
   *                      time from a timestamp in the name set there. May be
   *                      empty when it is not known.
   * @param may_be_encrypted false when the file is known to be not
   *                         encrypted, its name has no key ID then
   */
  static FileName from_path(std::filesystem::path filename,
                            const std::string &log_file_name = {},
                            bool may_be_encrypted = true) noexcept;

  /**
   * @brief Check if a file begins with the header of an encrypted log.
   *
   * @param path Path to the file
   * @return true in case the file has the header, false in case it has not,
   *         no value in case the file could not be read
   */
  [[nodiscard]] static std::optional<bool> has_encryption_header(
      const std::filesystem::path &path) noexcept;

  [[nodiscard]] bool is_compressed() const noexcept;
  [[nodiscard]] bool is_encrypted() const noexcept;
  [[nodiscard]] bool is_rotated() const noexcept;

  /**
   * @brief Check if the file is named as the log writer names a log of the
   *        log_file_name given to @ref from_path. A rotated log with another
   *        name may be a log written under another audit_log_filter.file,
   *        or any other file, such as a copy of a log.
   */
  [[nodiscard]] bool is_named_after_log_file() const noexcept;

  [[nodiscard]] const std::string &get_base_name() const noexcept;
  [[nodiscard]] const LogFileTimestamp &get_rotation_time() const noexcept;

 private:
  bool m_is_compressed;
  bool m_is_encrypted;
  std::string m_base_name;
  std::string m_keyring_key_id;
  LogFileTimestamp m_rotation_time;
};

}  // namespace audit_log_filter::log_writer

#endif  // AUDIT_LOG_FILTER_LOG_WRITER_FILE_NAME_H_INCLUDED
