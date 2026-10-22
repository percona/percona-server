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

#ifndef AUDIT_LOG_FILTER_LOG_WRITER_BASE_H_INCLUDED
#define AUDIT_LOG_FILTER_LOG_WRITER_BASE_H_INCLUDED

#include "components/audit_log_filter/audit_record.h"

#include <memory>
#include <mutex>

namespace audit_log_filter {
namespace log_record_formatter {
class LogRecordFormatterBase;
}

namespace log_writer {

struct FileRotationResult;

enum class AuditLogHandlerType {
  File,
  Syslog,
  TypesCount  // This item must be last in the list
};

enum class AuditLogStrategyType {
  Asynchronous,
  Performance,
  Semisynchronous,
  Synchronous,
  // This item must be last in the list
  StrategiesCount
};

enum class AuditLogCompressionType {
  None,
  Gzip,
  TypesCount  // This item must be last in the list
};

enum class AuditLogEncryptionType {
  None,
  Aes,
  TypesCount  // This item must be last in the list
};

struct CurrentLog {
  std::string name;
  bool empty{false};
  // A closed log next to the open one, which a rotation could not rename
  // yet. Its records precede those of the open log.
  std::string not_rotated{};
};

class LogWriterBase {
 public:
  explicit LogWriterBase(
      std::unique_ptr<log_record_formatter::LogRecordFormatterBase> formatter);

  virtual ~LogWriterBase();

  /**
   * @brief Init log writer.
   *
   * @return true in case of success, false otherwise
   */
  virtual bool init() noexcept = 0;

  /**
   * @brief Open log writer.
   *
   * @return true in case of success, false otherwise
   */
  virtual bool open() noexcept = 0;

  /**
   * @brief Close log writer.
   *
   * @return true in case of success, false otherwise
   */
  virtual bool close() noexcept = 0;

  /**
   * @brief Write audit record to log.
   *
   * @param record Audit record represented as an instance of
   *               @ref AuditRecordVariant
   * @return false if the log is not open, for example after a failed reopen
   *         on rotation, and cannot be opened now. Nothing is written in that
   *         case, and the caller counts the event as lost.
   * @throw std::exception if the record cannot be formatted, for example
   *        when memory cannot be allocated. Nothing is written in that case,
   *        and the caller counts the event as lost.
   */
  bool write(const AuditRecordVariant &record);

  /**
   * @brief Write audit record to log.
   *
   * @param record String representation of audit record
   * @param print_separator Add lor record separator before a record
   *                        if set to true
   * @throw std::exception only before anything is written; once output has
   *        started the write does not fail with an exception.
   */
  virtual void write(const std::string &record, bool print_separator) = 0;

  /**
   * @brief Rotate log file.
   *
   * @param result File rotation result
   */
  virtual void rotate(FileRotationResult *result [[maybe_unused]]) noexcept {}

  /**
   * @brief Prune outdated log files.
   */
  virtual void prune() noexcept = 0;

  /**
   * @brief Get current log file size in bytes.
   *
   * @return Current log file size in bytes
   */
  [[nodiscard]] virtual uint64_t get_log_size() const noexcept = 0;

  // Hold this lock while capturing directory names and opening the current
  // file. Archive parsing and decryption happen after the lock is released.
  [[nodiscard]] std::unique_lock<std::mutex> lock_file_snapshot() const {
    return std::unique_lock(m_write_mutex);
  }
  [[nodiscard]] virtual CurrentLog get_current_log(
      const std::unique_lock<std::mutex> &) const {
    return {};
  }

  /**
   * @brief Get log formatter associated with the log writer.
   *
   * @return Pointer to log formatter instance
   */
  [[nodiscard]] log_record_formatter::LogRecordFormatterBase *
  get_formatter() noexcept {
    return m_formatter.get();
  }

 protected:
  /**
   * @brief Init log formatter.
   */
  void init_formatter() noexcept;

  /**
   * @brief Check if the log is open for writing, called with m_write_mutex
   *        held.
   *
   * @return true in case records can be written, false otherwise
   */
  [[nodiscard]] virtual bool is_opened() const noexcept { return true; }

  /**
   * @brief Try to open a log that is not open, called with m_write_mutex
   *        held before a record is written.
   *
   * @return true in case the log is open now, false otherwise
   */
  [[nodiscard]] virtual bool try_reopen() noexcept { return false; }

  /**
   * @brief Mutex serializing record formatting with writer state changes.
   */
  mutable std::mutex m_write_mutex;

 private:
  std::unique_ptr<log_record_formatter::LogRecordFormatterBase> m_formatter;
};

template <AuditLogHandlerType HandlerType>
class LogWriter;

}  // namespace log_writer
}  // namespace audit_log_filter

#endif  // AUDIT_LOG_FILTER_LOG_WRITER_BASE_H_INCLUDED
