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

#define ALLOW_COMPONENT_INCLUDE  // for plugin.h
#include "components/audit_log_filter/log_writer/file.h"

#include "components/audit_log_filter/log_writer/file_writer.h"
#include "components/audit_log_filter/log_writer/file_writer_buffering.h"
#include "components/audit_log_filter/log_writer/file_writer_compressing.h"
#include "components/audit_log_filter/log_writer/file_writer_encrypting.h"

#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/audit_keyring.h"
#include "components/audit_log_filter/audit_log_filter.h"
#include "components/audit_log_filter/audit_log_reader.h"
#include "components/audit_log_filter/log_record_formatter/base.h"
#include "components/audit_log_filter/sys_vars.h"

#include "my_dbug.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <new>
#include <numeric>
#include <queue>
#include <utility>

namespace audit_log_filter::log_writer {

namespace {

// Delay of the first attempt to open the log again after a failed reopen,
// and the limit of the delay, which doubles with every failed attempt
constexpr std::chrono::seconds kReopenMinDelay{1};
constexpr std::chrono::seconds kReopenMaxDelay{60};

std::string active_file_key_id() {
  return SysVars::get_log_encryption_enabled()
             ? SysVars::get_encryption_options_id()
             : std::string{};
}

/**
 * @brief Get the path of the file that the log is written to with the
 *        current settings: audit_log_filter.file with the suffixes of a
 *        compressed and of an encrypted log.
 */
std::filesystem::path get_log_file_path(const std::string &key_id) {
  auto file_path = std::filesystem::path{SysVars::get_file_dir()} /
                   std::filesystem::path{SysVars::get_file_name()};
  if (SysVars::get_compression_type() != AuditLogCompressionType::None) {
    file_path += ".gz";
  }

  if (!key_id.empty()) {
    file_path += ".";
    file_path += audit_keyring::get_options_id_timestamp(key_id);
    file_path += ".enc";
  }

  return file_path;
}

FileWriterPtr get_file_writer(FileHandle &file_handle) {
  /*
   * ASYNCHRONOUS - (default) log using memory buffer, do not drop messages
   *                if buffer is full
   * PERFORMANCE - log using memory buffer, drop messages if buffer is full
   * SEMISYNCHRONOUS - log directly to file, do not flush and sync every event
   * SYNCHRONOUS - log directly to file, flush and sync every event.
   */
  try {
    auto strategy_type = SysVars::get_file_strategy_type();
    std::unique_ptr<FileWriterBase> writer =
        std::make_unique<FileWriter>(file_handle);

    if (SysVars::get_log_encryption_enabled()) {
      writer = std::make_unique<FileWriterEncrypting>(std::move(writer));
    }

    if (SysVars::get_compression_type() == AuditLogCompressionType::Gzip) {
      writer = std::make_unique<FileWriterCompressing>(std::move(writer));
    }

    if (strategy_type == AuditLogStrategyType::Asynchronous ||
        strategy_type == AuditLogStrategyType::Performance) {
      writer = std::make_unique<FileWriterBuffering>(
          std::move(writer), SysVars::get_buffer_size(),
          strategy_type == AuditLogStrategyType::Performance);
    }

    return writer;
  } catch (std::exception &e) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_WRITER_CREATE_FAILURE,
                    e.what());
  } catch (...) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to create Audit Log Filter file writer");
  }
  return nullptr;
}

}  // namespace

LogWriter<AuditLogHandlerType::File>::LogWriter(
    std::unique_ptr<log_record_formatter::LogRecordFormatterBase> formatter)
    : LogWriterBase{std::move(formatter)},
      m_is_log_empty{true},
      m_is_opened{false},
      m_sync_on_write{false},
      m_file_writer{nullptr} {}

LogWriter<AuditLogHandlerType::File>::~LogWriter() {
  do_close_file();

  FileRotationResult left_log_result{};
  if (!m_not_rotated_file_path.empty()) {
    // The file an earlier rotation could not rename is older than the log
    // which was written last, and is rotated first
    m_file_handle.rotate(m_not_rotated_file_path, &left_log_result);
  }
  if (left_log_result.error_code != 0) {
    char message[MYSQL_ERRMSG_SIZE];
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_INTERNAL_FAILURE,
                    left_log_result.error_code,
                    left_log_result.reason(message, sizeof(message)));
    return;
  }

  std::filesystem::path current_log_path;
  if (!FileHandle::get_not_rotated_file_path(
          SysVars::get_file_dir(), SysVars::get_file_name(),
          get_log_file_path(active_file_key_id()).filename().string(),
          current_log_path)) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_DIR_LIST_FAILURE,
                    SysVars::get_file_dir().c_str());
    return;
  }
  FileRotationResult rotation_result{};
  m_file_handle.rotate(current_log_path, &rotation_result);

  if (rotation_result.error_code != 0) {
    char message[MYSQL_ERRMSG_SIZE];
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_INTERNAL_FAILURE,
                    rotation_result.error_code,
                    rotation_result.reason(message, sizeof(message)));
  }
}

bool LogWriterFile::init() noexcept {
  m_sync_on_write =
      SysVars::get_file_strategy_type() == AuditLogStrategyType::Synchronous;
  m_file_writer = get_file_writer(m_file_handle);
  return m_file_writer != nullptr;
}

bool LogWriterFile::open() noexcept {
  assert(m_file_writer != nullptr);

  std::filesystem::path current_log_path;
  if (!FileHandle::get_not_rotated_file_path(
          SysVars::get_file_dir(), SysVars::get_file_name(),
          get_log_file_path(active_file_key_id()).filename().string(),
          current_log_path)) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_DIR_LIST_FAILURE,
                    SysVars::get_file_dir().c_str());
    return false;
  }
  FileRotationResult rotation_result{};
  m_file_handle.rotate(current_log_path, &rotation_result);

  if (rotation_result.error_code != 0) {
    char message[MYSQL_ERRMSG_SIZE];
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_INTERNAL_FAILURE,
                    rotation_result.error_code,
                    rotation_result.reason(message, sizeof(message)));
    return false;
  }

  if (SysVars::get_format_type() == AuditLogFormatType::Json ||
      SysVars::get_format_type() == AuditLogFormatType::Jsonl) {
    try {
      if (auto bookmark =
              AuditLogReader::recent_bookmark(rotation_result.status_string))
        get_formatter()->resume_record_ids(std::move(bookmark->timestamp),
                                           bookmark->id);
    } catch (const std::exception &e) {
      LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, e.what());
      return false;
    }
  }
  return do_open_file();
}

bool LogWriterFile::close() noexcept {
  std::lock_guard<std::mutex> write_guard{m_write_mutex};
  // No event opens the log again, also when it was closed already by a
  // failed reopen
  m_reopen_delay = std::chrono::seconds{0};
  return do_close_file();
}

bool LogWriterFile::do_open_file() noexcept try {
  DBUG_EXECUTE_IF("audit_log_filter_reopen_path_alloc_failure",
                  { throw std::bad_alloc(); });
  const auto key_id = active_file_key_id();
  const auto file_path = get_log_file_path(key_id);

  std::error_code ec;
  const bool file_exists = std::filesystem::exists(file_path, ec);
  if (ec) {
    const auto file_path_str = file_path.string();
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_INSPECT_FAILURE,
                    file_path_str.c_str(), ec.message().c_str());
    return false;
  }
  bool is_new_file = !file_exists;
  bool is_footer_removed = false;

  if (!is_new_file &&
      (SysVars::get_compression_type() != AuditLogCompressionType::None ||
       SysVars::get_log_encryption_enabled())) {
    // A compressed or encrypted file is finished when it is closed, the log
    // reader does not get to data appended after the end of its stream. The
    // file is here because a rotation could not rename it, keep the log
    // closed until one can.
    std::string error_message =
        "Cannot append to the compressed or encrypted audit log file ";
    error_message += file_path.string();
    error_message += ", it has to be rotated first";
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, error_message.c_str());
    errno = EEXIST;
    return false;
  }

  if (!is_new_file) {
    if (!FileHandle::remove_file_footer(
            file_path, get_formatter()->get_file_footer(), is_footer_removed)) {
      const auto file_path_str = file_path.string();
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_PREPARE_FAILURE,
                      file_path_str.c_str());
      return false;
    }
  }

  // Put back the footer of an existing file that cannot be opened, the file
  // is rotated as it is
  auto restore_footer = [&]() noexcept {
    if (is_footer_removed &&
        !FileHandle::append_file_footer(file_path,
                                        get_formatter()->get_file_footer())) {
      const auto file_path_str = file_path.string();
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_PREPARE_FAILURE,
                      file_path_str.c_str());
    }
  };

  if (!m_file_handle.open_file(file_path, SysVars::get_direct_io(),
                               SysVars::get_file_strategy_type() ==
                                   AuditLogStrategyType::Semisynchronous)) {
    // Keep errno of the failed open for the caller
    const int open_errno = errno;
    restore_footer();
    errno = open_errno;
    return false;
  }

  if (!m_file_writer->open(key_id)) {
    m_file_handle.close_file();
    // Do not leave a file without a header behind, the next open would
    // append to it
    if (is_new_file) {
      FileHandle::remove_file(file_path);
    }
    restore_footer();
    return false;
  }

  uint64_t total_size = 0;
  if (FileHandle::get_total_log_size(SysVars::get_file_dir(),
                                     SysVars::get_file_name(), total_size)) {
    SysVars::set_total_log_size(total_size);
  }
  SysVars::set_current_log_size(do_get_log_size());

  init_formatter();

  if (is_new_file) {
    do_write(get_formatter()->get_file_header(), false);
    m_is_log_empty = true;
  }

  m_is_opened = true;

  return true;
} catch (const std::bad_alloc &) {
  errno = ENOMEM;
  return false;
} catch (const std::exception &) {
  errno = EIO;
  return false;
}

bool LogWriterFile::is_opened() const noexcept { return m_is_opened; }

bool LogWriterFile::try_reopen() noexcept {
  // A log closed by close() has no delay set and stays closed
  if (m_reopen_delay == std::chrono::seconds{0} ||
      std::chrono::steady_clock::now() < m_next_reopen_time) {
    return false;
  }

  // Like a rotation of a closed log, this first renames a not rotated file
  // left behind
  do_rotate(nullptr);

  if (!m_is_opened) {
    return false;
  }

  do_prune();
  return true;
}

bool LogWriterFile::do_close_file() noexcept {
  if (!m_is_opened) {
    return true;
  }

  do_write(get_formatter()->get_file_footer(), false);
  m_file_writer->close();
  m_is_opened = false;
  // There is no current log until a new file is opened
  SysVars::set_current_log_size(0);

  return m_file_handle.close_file();
}

void LogWriterFile::write(const std::string &record,
                          const bool print_separator) {
  do_write(record, print_separator);

  // The log is rotated after a record only. The header and the footer are
  // written through do_write() while the file is being opened or closed, a
  // rotation started there would close or rotate that file again.
  auto file_size_limit = SysVars::get_rotate_on_size();
  DBUG_EXECUTE_IF("audit_log_filter_rotate_startup_record", {
    if (!get_audit_log_filter_instance() && m_is_opened) file_size_limit = 1;
  });
  bool is_size_limit_exceeded =
      file_size_limit > 0 && file_size_limit < do_get_log_size();
  DBUG_EXECUTE_IF("audit_log_filter_size_limit_exceeded",
                  { is_size_limit_exceeded = true; });

  if (is_size_limit_exceeded) {
    do_rotate(nullptr);
    do_prune();
  }
}

void LogWriterFile::do_write(const std::string &record, bool print_separator) {
  if (!print_separator || m_is_log_empty) {
    write_payload(record);
    return;
  }

  /*
    Build the separated record before writing anything: an allocation
    failure must leave the log untouched so the event is simply lost.
    A single write keeps separator and record together when the buffering
    writer drops a record because its buffer is full.
  */
  DBUG_EXECUTE_IF("audit_log_filter_write_payload_bad_alloc",
                  { throw std::bad_alloc(); });
  const auto separator = get_formatter()->get_record_separator();
  std::string payload;
  payload.reserve(separator.length() + record.length());
  payload.append(separator);
  payload.append(record);

  write_payload(payload);
}

void LogWriterFile::write_payload(const std::string &payload) noexcept {
  size_t written_size = 0;

  m_file_writer->write(payload.c_str(), payload.length());
  written_size += payload.length();

  written_size += write_padding();

  SysVars::update_current_log_size(written_size);
  SysVars::update_total_log_size(written_size);

  if (m_is_log_empty) {
    m_is_log_empty = false;
  }

  if (m_sync_on_write) {
    m_file_writer->sync();
  }
}

size_t LogWriterFile::write_padding() {
  // This function writes whitespace padding after each logged event when
  // log file encryption is enabled.
  // This is necessary in order to make newly logged events be immediately
  // available for reading by AuditLogReader. Padding pushes internal buffer of
  // encryption context over the threshold after which EVP_EncryptUpdate is
  // guaranteed to produce complete encrypted log event.

  size_t written_size = 0;

  // We add padding only for formats supported by audit log reader.
  // Currently, it's only JSON and JSONL.
  if (SysVars::get_format_type() != AuditLogFormatType::Json &&
      SysVars::get_format_type() != AuditLogFormatType::Jsonl) {
    return written_size;
  }

  // Padding is only needed for logs encrypted with certain block ciphers.
  // Without a keyring the log is not encrypted, whatever
  // audit_log_filter.encryption is set to. Padding written to such a log
  // follows its footer, which is then not found when the file is opened
  // again.
  if (!SysVars::get_log_encryption_enabled() ||
      SysVars::get_encryption_type() != AuditLogEncryptionType::Aes) {
    return written_size;
  }

  auto write_spaces = [&](size_t count) {
    static constexpr char padding[] = "                                ";
    m_file_writer->write(padding, count);
    written_size += count;
  };

  switch (SysVars::get_compression_type()) {
    case AuditLogCompressionType::None:
      // Write two AES 256 CBC blocks worth of spaces.
      write_spaces(2 * 16);
      break;
    case AuditLogCompressionType::Gzip:
      // Writes need to be done in separate chunks, each producing its own
      // gzip block. Otherwise, all spaces would get compressed.
      // Five such chunks are enough to produce needed padding.
      for (int chunk = 0; chunk < 5; ++chunk) {
        write_spaces(2);
      }
      break;
    default:
      assert(false);
  }

  return written_size;
}

CurrentLog LogWriterFile::get_current_log(
    [[maybe_unused]] const std::unique_lock<std::mutex> &lock) const {
  assert(lock.owns_lock() && lock.mutex() == &m_write_mutex);
  const auto current_log_path = m_file_handle.get_file_path();
  return {current_log_path.filename().string(), m_is_opened && m_is_log_empty,
          m_is_opened && m_not_rotated_file_path != current_log_path
              ? m_not_rotated_file_path.filename().string()
              : std::string{}};
}

uint64_t LogWriterFile::get_log_size() const noexcept {
  std::lock_guard<std::mutex> write_guard{m_write_mutex};
  return do_get_log_size();
}

uint64_t LogWriterFile::do_get_log_size() const noexcept {
  return m_file_handle.get_file_size();
}

void LogWriterFile::rotate(FileRotationResult *result) noexcept {
  std::lock_guard<std::mutex> write_guard{m_write_mutex};
  do_rotate(result);
}

void LogWriterFile::do_rotate(FileRotationResult *result) noexcept {
  FileRotationResult local_result{};
  if (result == nullptr) result = &local_result;
  std::filesystem::path current_log_path;
  // The file an earlier rotation could not rename, when it is not the open
  // one. The log goes to another file after a change of the encryption
  // password.
  std::filesystem::path left_log_path;
  try {
    // The log is closed after a failed reopen. Rotate the file left behind
    // when the failed rotation could not rename it, and no other file: the
    // directory may hold files that only look like a not rotated log.
    if (m_is_opened) current_log_path = m_file_handle.get_file_path();
    if (m_not_rotated_file_path != current_log_path)
      left_log_path = m_not_rotated_file_path;
  } catch (const std::bad_alloc &) {
    result->error_code = ENOMEM;
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_INTERNAL_FAILURE, ENOMEM,
                    "Out of memory");
    return;
  }

  auto *filter = get_audit_log_filter_instance();
  // Read sequences which open the current log from now on may open the new
  // file
  if (filter &&
      !DBUG_EVALUATE_IF("audit_log_filter_skip_rotation_started_notification",
                        true, false)) {
    filter->on_audit_log_rotation_started();
  }

  const auto notify_rotated = [filter] {
    if (filter &&
        !DBUG_EVALUATE_IF("audit_log_filter_skip_rotated_notification", true,
                          false)) {
      filter->on_audit_log_rotated();
    }
  };
  const auto log_failure = [result] {
    char message[MYSQL_ERRMSG_SIZE];
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_INTERNAL_FAILURE,
                    result->error_code,
                    result->reason(message, sizeof(message)));
  };

  if (!left_log_path.empty()) {
    // The file left behind is older than the open log, so it is rotated
    // first. The log reader lists it before the open log meanwhile.
    m_file_handle.rotate(left_log_path, result);

    if (result->error_code == 0) {
      m_not_rotated_file_path.clear();
    } else {
      log_failure();

      if (m_is_opened) {
        // The open log is not rotated ahead of the older one. It stays
        // open: a compressed or encrypted log cannot be opened again once
        // it is closed, and the events would be lost.
        notify_rotated();
        return;
      }
    }
  }

  if (m_is_opened) {
    do_close_file();
    m_file_handle.rotate(current_log_path, result);

    if (result->error_code != 0) {
      log_failure();
      m_not_rotated_file_path = std::move(current_log_path);
    } else if (m_not_rotated_file_path == current_log_path) {
      m_not_rotated_file_path.clear();
    }
  }

  if (do_open_file()) {
    m_reopen_delay = std::chrono::seconds{0};
  } else {
    const int open_errno = errno;
    // Events are lost until a later rotation or try_reopen() opens the file
    m_reopen_delay =
        std::clamp(m_reopen_delay * 2, kReopenMinDelay, kReopenMaxDelay);
    m_next_reopen_time = std::chrono::steady_clock::now() + m_reopen_delay;

    char message[256];
    std::snprintf(message, sizeof(message),
                  "Failed to open audit log file, events are not logged "
                  "until it is opened. The next attempt is made by a log "
                  "rotation or by an event written after %lld seconds",
                  static_cast<long long>(m_reopen_delay.count()));
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, message);
    if (result->error_code == 0) {
      result->error_code = open_errno == ENOMEM ? ENOMEM : EIO;
      result->status_string.clear();
      if (result->error_code != ENOMEM) {
        try {
          result->status_string = "Failed to open audit log file";
        } catch (const std::bad_alloc &) {
          result->error_code = ENOMEM;
        }
      }
    }
  }

  notify_rotated();
}

void LogWriterFile::prune() noexcept {
  std::lock_guard<std::mutex> write_guard{m_write_mutex};
  do_prune();
}

void LogWriterFile::do_prune() noexcept try {
  const auto log_max_size = SysVars::get_log_max_size();
  const auto prune_seconds = SysVars::get_log_prune_seconds();
  bool is_file_removed = false;

  if (log_max_size > 0) {
    PruneFilesList log_file_list;
    if (!FileHandle::get_prune_files(SysVars::get_file_dir(),
                                     SysVars::get_file_name(), log_file_list)) {
      LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Could not prune audit logs");
      return;
    }

    ulonglong current_logs_size = std::accumulate(
        log_file_list.begin(), log_file_list.end(), ulonglong{0},
        [](const ulonglong &a, const PruneFileInfo &b) { return a + b.size; });
    current_logs_size += do_get_log_size();

    if (current_logs_size < log_max_size) {
      return;
    }

    auto comparator = [](const PruneFileInfo &a, const PruneFileInfo &b) {
      return b.rotation < a.rotation;
    };

    DBUG_EXECUTE_IF("audit_log_filter_prune_alloc_failure",
                    { throw std::bad_alloc(); });
    std::priority_queue<PruneFileInfo, PruneFilesList, decltype(comparator)>
        file_queue{comparator, std::move(log_file_list)};

    while (current_logs_size > log_max_size && !file_queue.empty()) {
      const auto &entry = file_queue.top();

      if ((is_file_removed &&
           DBUG_EVALUATE_IF("audit_log_filter_fail_next_prune_remove", true,
                            false)) ||
          !m_file_handle.remove_file(entry)) {
        break;
      }

      is_file_removed = true;

      current_logs_size =
          (entry.size < current_logs_size) ? current_logs_size - entry.size : 0;
      file_queue.pop();
    }
  } else if (prune_seconds > 0) {
    PruneFilesList log_file_list;
    if (!FileHandle::get_prune_files(SysVars::get_file_dir(),
                                     SysVars::get_file_name(), log_file_list)) {
      LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Could not prune audit logs");
      return;
    }

    for (const auto &entry : log_file_list) {
      if (entry.age > std::chrono::seconds(prune_seconds) &&
          m_file_handle.remove_file(entry)) {
        is_file_removed = true;
      }
    }
  }

  uint64_t total_size = 0;
  if (FileHandle::get_total_log_size(SysVars::get_file_dir(),
                                     SysVars::get_file_name(), total_size)) {
    SysVars::set_total_log_size(total_size);
  }

  if (is_file_removed) {
    if (auto *filter = get_audit_log_filter_instance())
      filter->on_audit_log_pruned();
  }
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, "Could not prune audit logs");
}

}  // namespace audit_log_filter::log_writer
