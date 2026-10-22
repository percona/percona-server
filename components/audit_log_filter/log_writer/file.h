/* Copyright (c) 2022 Percona LLC and/or its affiliates. All rights reserved.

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

#ifndef AUDIT_LOG_FILTER_LOG_WRITER_FILE_H_INCLUDED
#define AUDIT_LOG_FILTER_LOG_WRITER_FILE_H_INCLUDED

#include "base.h"
#include "file_handle.h"

#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>

namespace audit_log_filter::log_writer {

class FileWriterBase;

using FileWriterPtr = std::unique_ptr<FileWriterBase>;

template <>
class LogWriter<AuditLogHandlerType::File> : public LogWriterBase {
 public:
  LogWriter() = delete;
  explicit LogWriter(
      std::unique_ptr<log_record_formatter::LogRecordFormatterBase> formatter);
  ~LogWriter() override;

  /**
   * @brief Init log writer.
   *
   * @return true in case of success, false otherwise
   */
  bool init() noexcept override;

  /**
   * @brief Open log writer.
   *
   * @return true in case of success, false otherwise
   */
  bool open() noexcept override;

  /**
   * @brief Close log writer.
   *
   * @return true in case of success, false otherwise
   */
  bool close() noexcept override;

  /**
   * @brief Write audit record to log, and rotate the log when it has grown
   *        over audit_log_filter.rotate_on_size.
   *
   * @param record String representation of audit record
   * @param print_separator Add lor record separator before a record
   *                        if set to true
   */
  void write(const std::string &record, bool print_separator) override;

  /**
   * @brief Get current log file size in bytes.
   *
   * @return Current log file size in bytes
   */
  [[nodiscard]] uint64_t get_log_size() const noexcept override;
  [[nodiscard]] CurrentLog get_current_log(
      const std::unique_lock<std::mutex> &lock) const override;

  /**
   * @brief Prune outdated log files.
   */
  void prune() noexcept override;

 protected:
  /**
   * @brief Check if the log file is open, called with m_write_mutex held.
   *        The file stays closed after a failed reopen on rotation until a
   *        later rotation or @ref try_reopen opens it.
   *
   * @return true in case the log file is open, false otherwise
   */
  [[nodiscard]] bool is_opened() const noexcept override;

  /**
   * @brief Open the log file again after a failed reopen on rotation, called
   *        with m_write_mutex held before a record is written. An attempt is
   *        made only when the delay since the last failed one has passed. The
   *        delay doubles with every failed attempt, so a log that cannot be
   *        opened for long does not slow down every event and does not flood
   *        the error log.
   *
   * @return true in case the log file is open now, false otherwise
   */
  [[nodiscard]] bool try_reopen() noexcept override;

 private:
  /**
   * @brief Rotate log file.
   *
   * @param result File rotation result
   */
  void rotate(FileRotationResult *result) noexcept override;

  /**
   * @brief Implement actual file opening logic.
   *
   * @return true in case file opened successfully, false otherwise
   */
  bool do_open_file() noexcept;

  /**
   * @brief Implement actual file closing logic.
   *
   * @return true in case file closed successfully, false otherwise
   */
  bool do_close_file() noexcept;

  /**
   * @brief Implement actual file writing logic.
   *
   * @param record String representation of audit record
   * @param print_separator Add lor record separator before a record
   *                        if set to true
   * @throw std::exception if the separated record cannot be allocated;
   *        nothing is written in that case
   */
  void do_write(const std::string &record, bool print_separator);

  /**
   * @brief Write a complete payload to the log and account for it.
   *
   * @param payload Bytes to write
   */
  void write_payload(const std::string &payload) noexcept;

  /**
   * @brief Get current log file size while m_write_mutex is held.
   *
   * @return Current log file size in bytes
   */
  [[nodiscard]] uint64_t do_get_log_size() const noexcept;

  /**
   * @brief Write whitespace padding.
   *
   * @return Number of written bytes
   */
  size_t write_padding();

  /**
   * @brief Implement actual file rotation logic.
   *
   * @param result File rotation result
   */
  void do_rotate(FileRotationResult *result) noexcept;

  /**
   * @brief Prune outdated log files while m_write_mutex is held.
   */
  void do_prune() noexcept;

 private:
  bool m_is_log_empty;
  bool m_is_opened;
  /// Log file that a rotation closed and could not rename, empty if there
  /// is none. The log is opened again in this file, stays closed until the
  /// file is renamed, or goes to another file when the encryption password
  /// has changed. A rotation renames it before the open log.
  std::filesystem::path m_not_rotated_file_path;
  /// Delay of the next reopen attempt after the last failed one, zero when
  /// the last open succeeded
  std::chrono::seconds m_reopen_delay{0};
  /// Earliest time of the next reopen attempt made by @ref try_reopen
  std::chrono::steady_clock::time_point m_next_reopen_time{};
  bool m_sync_on_write;
  FileWriterPtr m_file_writer{};
  FileHandle m_file_handle;
};

using LogWriterFile = LogWriter<AuditLogHandlerType::File>;

}  // namespace audit_log_filter::log_writer

#endif  // AUDIT_LOG_FILTER_LOG_WRITER_FILE_H_INCLUDED
