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
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <tuple>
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
  // A null entry marks a rotation that could not be indexed.
  std::deque<std::shared_ptr<FileInfo>> files_to_read;
  bool skipped_unreadable{false};
  bool exact_bookmark{false};
  // Position of the most likely starting file for an exact bookmark.
  size_t bookmark_hint{0};
  std::string current_file_max_timestamp;
  std::shared_ptr<FileInfo> current_file;
  // Rotation count of the log file list files_to_read was taken from
  uint64_t rotation_count{0};
  // Only the first batch can omit a file observed empty at the start.
  bool skip_empty_current{false};
  std::shared_ptr<json_reader::PinnedFile> first_batch_file;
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
  // Published after a complete archive read, under m_archive_bounds_mutex.
  std::string max_timestamp;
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

  // Requests a reload of the log file list before the current log is renamed
  // on rotation
  void reset_before_rotation() noexcept;

  // Requests a reload of the log file list after the current log was rotated
  void reset_after_rotation() noexcept;

  // Loads the list of log files when it is not loaded or a reload is
  // requested. A read sequence given here starts on the list before another
  // reload or a rotation can change what the list and the descriptor of the
  // current log refer to.
  bool init(AuditLogReaderContext *session = nullptr) noexcept;
  // Recover the highest retained bookmark that could overlap the new writer.
  static std::optional<LogBookmark> recent_bookmark(
      const std::string &startup_archive);

  bool read(AuditLogReaderContext *reader_context) noexcept;

  AuditLogReaderContext *init_reader_session(
      MYSQL_THD thd, const AuditLogReaderArgs *reader_args) noexcept;

  void close_reader_session(AuditLogReaderContext *reader_context) noexcept;

 private:
  void set_files_to_read_list(AuditLogReaderContext *reader_context);

  // Starts a read sequence on the loaded list of log files, with the
  // descriptor of the current log which belongs to the list. The caller
  // holds m_reader_mutex.
  void start_session(AuditLogReaderContext *session,
                     std::shared_ptr<json_reader::PinnedFile> pinned);
  // Starts a read sequence on the loaded list of log files, unless the list
  // is to be reloaded
  bool start_session_on_loaded_files(AuditLogReaderContext *session);

  std::shared_ptr<json_reader::PinnedFile> current_handle();
  // Keeps a descriptor of the current log, opened at the given rotation
  // count, for the read sequences which start later
  void set_current_handle(std::shared_ptr<json_reader::PinnedFile> handle,
                          uint64_t rotation_count) noexcept;

 private:
  const log_writer::LogWriterBase &m_writer;
  // Ordered by the rotation time with its sequence number. Logs which have
  // these in common are ordered by their first record, then by name.
  std::map<std::tuple<LogFileTimestamp, std::string, std::string>,
           std::shared_ptr<FileInfo>>
      m_timestamp_to_file_map;
  // Immutable archives stay cached even if a concurrent rotation invalidates
  // the directory snapshot. Only complete entries with a known first timestamp
  // are cached.
  std::unordered_map<std::string, std::shared_ptr<FileInfo>> m_archives;
  std::mutex m_archive_bounds_mutex;
  std::shared_mutex m_reader_mutex;
  // Incremented when log files are rotated or pruned
  std::atomic<uint64_t> m_requested_files_version{0};
  // Version of the log files in m_timestamp_to_file_map
  std::atomic<uint64_t> m_loaded_files_version{0};
  // Incremented before the current log is renamed on rotation and after the
  // new current log is opened, odd while a rotation is in progress
  std::atomic<uint64_t> m_rotation_count{0};
  // Rotation count of the log files in m_timestamp_to_file_map
  uint64_t m_loaded_rotation_count{0};
  bool m_current_log_empty{false};
  // Read descriptor of the current log for the read sequences which start
  // before the next rotation. It is released when a rotation ends, as pruning
  // can remove the rotated log from then on. A descriptor opened before a
  // rotation started is not stored after it.
  std::shared_ptr<json_reader::PinnedFile> m_current_handle;
  // Protects m_current_handle. A rotation releases the descriptor under the
  // writer lock, which is taken after m_reader_mutex.
  std::mutex m_current_handle_mutex;
  std::atomic<bool> m_current_log_has_timestamp{false};
};

}  // namespace audit_log_filter

#endif  // AUDIT_LOG_FILTER_AUDIT_LOG_READER_H_INCLUDED
