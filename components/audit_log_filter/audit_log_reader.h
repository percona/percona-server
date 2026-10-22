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

#ifndef AUDIT_LOG_FILTER_AUDIT_LOG_READER_H_INCLUDED
#define AUDIT_LOG_FILTER_AUDIT_LOG_READER_H_INCLUDED

#include "components/audit_log_filter/audit_encryption.h"
#include "components/audit_log_filter/json_reader/audit_json_handler.h"
#include "components/audit_log_filter/json_reader/audit_json_read_stream.h"
#include "components/audit_log_filter/log_file_timestamp.h"
#include "components/audit_log_filter/sys_vars.h"

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace audit_log_filter {

namespace log_writer {
class LogWriterBase;
}

struct AuditLogReaderArgs {
  enum class Command {
    ContinueRead,
    ReadFromBookmark,
    ReadFromTimestamp,
    CloseSeq
  };

  Command command{Command::ContinueRead};
  std::string timestamp{};
  uint64_t id{0};
  uint64_t max_array_length{0};
};

struct AuditLogReaderContext {
  LogBookmark next_event_bookmark;
  std::unique_ptr<AuditLogReaderArgs> batch_reader_args;
  std::unique_ptr<json_reader::AuditJsonHandler> audit_json_handler;
  std::unique_ptr<json_reader::AuditJsonReadStream> audit_json_read_stream;
  std::unique_ptr<rapidjson::Reader> reader;
  // Shared with AuditLogReader, which may drop a file that was removed from
  // disk while the session still refers to it
  std::deque<std::shared_ptr<FileInfo>> files_to_read;
  std::shared_ptr<FileInfo> current_file;
  // Rotation count of the log file list files_to_read was taken from
  uint64_t rotation_count{0};
  // Only the first batch can omit a file observed empty at the start.
  bool skip_empty_current{false};
  bool is_session_end{false};
  bool is_batch_end{false};
};

struct FileInfo {
  FileInfo(std::string name_, std::string encryption_options_id_,
           bool is_compressed_, bool is_encrypted_, bool is_current_)
      : name{std::move(name_)},
        encryption_options_id{std::move(encryption_options_id_)},
        is_compressed{is_compressed_},
        is_encrypted{is_encrypted_},
        is_current{is_current_},
        encryption_options{nullptr} {}
  std::string name;
  std::string first_timestamp;
  std::string encryption_options_id;
  bool is_compressed;
  bool is_encrypted;
  bool is_current;
  std::unique_ptr<encryption::EncryptionOptions> encryption_options;
};

class AuditLogReader {
 public:
  explicit AuditLogReader(const log_writer::LogWriterBase &writer)
      : m_writer{writer} {}

  // Requests a reload of the log file list
  void reset() noexcept;

  // Requests a reload of the log file list after the current log was rotated
  void reset_after_rotation() noexcept;

  bool init() noexcept;

  bool read(AuditLogReaderContext *reader_context) noexcept;

  AuditLogReaderContext *init_reader_session(
      MYSQL_THD thd, const AuditLogReaderArgs *reader_args) noexcept;

  void close_reader_session(AuditLogReaderContext *reader_context) noexcept;

 private:
  void set_files_to_read_list(AuditLogReaderContext *reader_context) noexcept;

 private:
  const log_writer::LogWriterBase &m_writer;
  std::map<LogFileTimestamp, std::shared_ptr<FileInfo>> m_timestamp_to_file_map;
  // Immutable archives stay cached even if a concurrent rotation invalidates
  // the directory snapshot. Only complete entries with a known first timestamp
  // are cached.
  std::unordered_map<std::string, std::shared_ptr<FileInfo>> m_archives;
  std::shared_mutex m_reader_mutex;
  // Incremented when log files are rotated or pruned
  std::atomic<uint64_t> m_requested_files_version{0};
  // Version of the log files in m_timestamp_to_file_map
  std::atomic<uint64_t> m_loaded_files_version{0};
  // Incremented when the current log is rotated
  std::atomic<uint64_t> m_rotation_count{0};
  // Rotation count of the log files in m_timestamp_to_file_map
  uint64_t m_loaded_rotation_count{0};
  bool m_current_log_empty{false};
  std::atomic<bool> m_current_log_has_timestamp{false};
};

}  // namespace audit_log_filter

#endif  // AUDIT_LOG_FILTER_AUDIT_LOG_READER_H_INCLUDED
