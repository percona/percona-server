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

#include "components/audit_log_filter/audit_log_reader.h"

#include "components/audit_log_filter/audit_keyring.h"
#include "components/audit_log_filter/audit_log_filter.h"
#include "components/audit_log_filter/audit_psi_info.h"
#include "components/audit_log_filter/json_reader/file_reader.h"
#include "components/audit_log_filter/log_writer/base.h"
#include "components/audit_log_filter/log_writer/file_name.h"
#include "components/audit_log_filter/sys_vars.h"
#include "mysql/components/services/mysql_current_thread_reader.h"

#include "rapidjson/document.h"
#include "rapidjson/reader.h"

#include "my_dbug.h"
#include "my_systime.h"
#include "mysql/components/library_mysys/my_memory.h"

#include <scope_guard.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

/**
  SAX parser handler for audit JSON logs.
  Saves "timestamp" field from the first encountered event, and stops parsing.
*/
class AuditJsonFirstTimestampHandler
    : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>,
                                          AuditJsonFirstTimestampHandler> {
 public:
  explicit AuditJsonFirstTimestampHandler(bool current) : m_current(current) {}
  bool incomplete_event() const { return m_in_event; }

  bool Default() {
    m_expect_timestamp = false;

    // We want to make sure the first parsed token is "open-array".
    // If we encounter something else first, we stop parsing.
    return m_array_open;
  }

  bool String(const char *str, rapidjson::SizeType length,
              [[maybe_unused]] bool copy) {
    if (m_expect_timestamp) {
      timestamp.assign(str, length);
      if (m_current) return false;
    }
    return Default();
  }

  bool StartObject() {
    if (++m_depth == 2 && m_array_open) m_in_event = true;
    return Default();
  }

  bool Key(const char *str, rapidjson::SizeType length,
           [[maybe_unused]] bool copy) {
    // Depth 2 means we're in "[ { ...".
    m_expect_timestamp =
        m_depth == 2 && std::string_view(str, length) == "timestamp";
    return true;
  }

  bool EndObject([[maybe_unused]] rapidjson::SizeType memberCount) {
    if (m_depth-- == 2) {
      m_in_event = false;
      if (!timestamp.empty()) return false;
    }
    return Default();
  }

  bool StartArray() {
    m_array_open = true;
    ++m_depth;
    return Default();
  }

  bool EndArray([[maybe_unused]] rapidjson::SizeType elementCount) {
    --m_depth;
    return Default();
  }

  std::string timestamp;

 private:
  bool m_current;
  bool m_in_event{false};
  int m_depth = 0;
  bool m_expect_timestamp = false;
  bool m_array_open = false;
};

}  // namespace

namespace audit_log_filter {

namespace {
/**
  Checks if a log file is encrypted. The name of an encrypted log ends with
  the ID of its encryption options and .enc. The name set with
  audit_log_filter.file may have .enc in it as well, and a rotation time with
  a sequence number before it looks like such an ID.

  The current log is named by the log writer, so it is encrypted when its
  name has more than the name set with audit_log_filter.file and .gz. It may
  have no data yet. Any other log also has to begin with the header of an
  encrypted one.
*/
bool is_encrypted_log(const std::string &name, bool is_current) {
  if (audit_keyring::get_options_id_for_file_name(name).empty()) return false;
  if (is_current) {
    const auto &configured = SysVars::get_file_name();
    return name != configured && name != configured + ".gz";
  }
  return log_writer::FileName::has_encryption_header(
             std::filesystem::path{SysVars::get_file_dir()} / name)
      .value_or(false);
}

std::shared_ptr<FileInfo> make_file_info(const std::string &name,
                                         bool is_current) {
  const bool encrypted = is_encrypted_log(name, is_current);
  const auto options_id =
      encrypted ? audit_keyring::get_options_id_for_file_name(name)
                : std::string{};
  // A compressed log has .gz in its name, but so may the name set with
  // audit_log_filter.file, now or when the log was written. The name only
  // tells that the log may be compressed, the decompressing reader looks at
  // the data.
  auto info = std::make_shared<FileInfo>(name, options_id,
                                         name.find(".gz") != std::string::npos,
                                         encrypted, is_current);
  if (encrypted) {
    info->encryption_options =
        audit_keyring::get_encryption_options(options_id);
    if (!info->encryption_options) return nullptr;
  }
  return info;
}

std::shared_ptr<FileInfo> read_file_info(
    const std::string &name, bool current,
    json_reader::AuditJsonReadStream &stream,
    std::shared_ptr<json_reader::PinnedFile> pinned = {}) {
  DBUG_EXECUTE_IF("audit_log_filter_archive_read_failure", {
    if (!current) return nullptr;
  });
  auto info = make_file_info(name, current);
  if (!info || !stream.open(info.get(), std::move(pinned))) return nullptr;
  auto close_stream = create_scope_guard([&] { stream.close(); });
  rapidjson::Reader parser;
  AuditJsonFirstTimestampHandler handler(current);
  parser.Parse(stream, handler);
  if (stream.has_error() || (!current && handler.incomplete_event()))
    return nullptr;
  info->first_timestamp = std::move(handler.timestamp);
  return info;
}

std::string local_rotation_label(std::time_t time) {
  std::tm local{};
  char label[32];
  if (!localtime_r(&time, &local) ||
      !std::strftime(label, sizeof(label), "%Y%m%dT%H%M%S", &local))
    return {};
  return label;
}

// The rotation time in a log file name, YYYYMMDDTHHMMSS, in the format of
// the timestamp of a record. Both are local time.
std::string rotation_label_as_timestamp(const std::string &label) {
  if (label.length() != 15) return {};
  return label.substr(0, 4) + '-' + label.substr(4, 2) + '-' +
         label.substr(6, 2) + ' ' + label.substr(9, 2) + ':' +
         label.substr(11, 2) + ':' + label.substr(13, 2);
}

// A backward clock step can put the highest ID before the latest timestamp.
void include_bookmark(LogBookmark &high_water, const LogBookmark &event) {
  high_water.timestamp = std::max(high_water.timestamp, event.timestamp);
  high_water.id = std::max(high_water.id, event.id);
}

// Only completely parsed top-level records can have been returned to a reader.
class LastBookmarkHandler
    : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>,
                                          LastBookmarkHandler> {
 public:
  bool StartObject() {
    if (++depth == 1) {
      event = {};
      has_id = false;
    }
    return true;
  }
  bool EndObject(rapidjson::SizeType) {
    if (depth-- == 1 && has_id && !event.timestamp.empty())
      include_bookmark(latest, event);
    return true;
  }
  bool Key(const char *s, rapidjson::SizeType len, bool) {
    const std::string_view key(s, len);
    id_key = depth == 1 && key == "id";
    ts_key = depth == 1 && key == "timestamp";
    return true;
  }
  bool String(const char *s, rapidjson::SizeType len, bool) {
    if (ts_key) event.timestamp.assign(s, len);
    return true;
  }
  bool Uint(unsigned id) { return Uint64(id); }
  bool Uint64(uint64_t id) {
    if (id_key) {
      event.id = id;
      has_id = true;
    }
    return true;
  }
  LogBookmark latest{};

 private:
  int depth{0};
  bool ts_key{false}, id_key{false}, has_id{false};
  LogBookmark event{};
};
}  // namespace

std::optional<LogBookmark> AuditLogReader::recent_bookmark(
    const std::string &startup_archive) {
  auto now =
      std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  DBUG_EXECUTE_IF("audit_log_filter_second_dst_hour", { now = 1351386900; });
  const auto current_label = local_rotation_label(now);
  LogBookmark latest{};
  json_reader::AuditJsonReadStream stream;
  const auto &configured = SysVars::get_file_name();
  const auto base = configured.substr(0, configured.find('.'));
  std::error_code dir_error;
  std::filesystem::directory_iterator it(SysVars::get_file_dir(), dir_error),
      end;
  for (; !dir_error && it != end; it.increment(dir_error)) {
    const auto &entry = *it;
    const auto name = entry.path().filename().string();
    if (!name.starts_with(base)) continue;
    LogFileTimestamp rotation{name, configured};
    if (rotation.timestamp && rotation.label < current_label) continue;
    // Only a regular file is a log, and only one is opened below
    std::error_code ec;
    if (!log_writer::FileName::is_regular_file(entry)) continue;
    if (name == startup_archive) {
      // Renaming the previous current log preserves its last write time.
      const auto written = entry.last_write_time(ec);
      if (!ec) {
        const auto mtime = std::chrono::system_clock::to_time_t(
            std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                std::chrono::file_clock::to_sys(written)));
        const auto last_write_label = local_rotation_label(mtime);
        if (mtime < now && !last_write_label.empty() &&
            last_write_label < current_label)
          continue;
      }
    }
    // The data tells a key ID from a rotation time with a sequence number
    rotation =
        LogFileTimestamp{name, configured, is_encrypted_log(name, false)};
    if (!rotation.timestamp || rotation.label < current_label) continue;
    auto info = make_file_info(name, false);
    if (!info || !stream.init() || !stream.open(info.get())) continue;
    auto close_stream = create_scope_guard([&] { stream.close(); });
    LastBookmarkHandler file;
    rapidjson::Reader parser;
    parser.Parse(stream, file);
    include_bookmark(latest, file.latest);
  }
  if (dir_error) throw std::system_error(dir_error);
  if (latest.timestamp.empty()) return std::nullopt;
  return latest;
}

void AuditLogReader::set_files_to_read_list(
    AuditLogReaderContext *const reader_context) {
  if (reader_context == nullptr) {
    return;
  }

  const auto &timestamp = reader_context->next_event_bookmark.timestamp;
  std::lock_guard lock(m_archive_bounds_mutex);
  const auto end = m_timestamp_to_file_map.cend();
  // The records of a rotated log were written before its rotation, so a
  // log which could not be indexed has no record to return when it was
  // rotated before the requested time
  const auto rotated_before_start = [&](const auto &entry) {
    const auto rotation_time =
        rotation_label_as_timestamp(std::get<0>(entry.first).label);
    return !rotation_time.empty() && rotation_time < timestamp;
  };
  // Seek by indexed file starts, and by the rotation times of the logs
  // which could not be indexed. Keep the preceding file when its successor
  // starts in the requested second, or has no known start. An exact
  // bookmark may precede a clock rollback, so it must also be able to
  // search earlier files.
  const auto ends_before_start = [&](auto it) {
    const auto &file_info = it->second;
    if (!file_info) return rotated_before_start(*it);
    const auto next = std::next(it);
    if (file_info->first_timestamp >= timestamp || next == end) return false;
    if (!next->second) return rotated_before_start(*next);
    return !next->second->first_timestamp.empty() &&
           next->second->first_timestamp < timestamp;
  };
  for (auto it = m_timestamp_to_file_map.cbegin(); it != end; ++it) {
    const auto &file_info = it->second;
    if (reader_context->files_to_read.empty()) {
      if (reader_context->exact_bookmark) {
        if (file_info && !file_info->max_timestamp.empty() &&
            file_info->max_timestamp < timestamp)
          continue;
      } else if (ends_before_start(it)) {
        continue;
      }
    }
    if (file_info && reader_context->exact_bookmark &&
        !file_info->first_timestamp.empty() &&
        file_info->first_timestamp <= timestamp)
      reader_context->bookmark_hint = reader_context->files_to_read.size();
    reader_context->files_to_read.push_back(file_info);
  }
}

void AuditLogReader::reset() noexcept { ++m_requested_files_version; }

void AuditLogReader::reset_before_rotation() noexcept {
  ++m_rotation_count;
  reset();
}

void AuditLogReader::reset_after_rotation() noexcept {
  ++m_rotation_count;
  reset();
  std::shared_ptr<json_reader::PinnedFile> released;
  std::lock_guard lock(m_current_handle_mutex);
  m_current_handle.swap(released);
}

std::shared_ptr<json_reader::PinnedFile> AuditLogReader::current_handle() {
  std::lock_guard lock(m_current_handle_mutex);
  return m_current_handle;
}

void AuditLogReader::set_current_handle(
    std::shared_ptr<json_reader::PinnedFile> handle,
    const uint64_t rotation_count) noexcept {
  std::lock_guard lock(m_current_handle_mutex);
  // Only a rotation which starts later releases a descriptor stored here
  if (m_rotation_count == rotation_count) m_current_handle.swap(handle);
}

void AuditLogReader::start_session(
    AuditLogReaderContext *const session,
    std::shared_ptr<json_reader::PinnedFile> pinned) {
  if (session == nullptr) return;
  session->rotation_count = m_loaded_rotation_count;
  session->skip_empty_current = m_current_log_empty;
  session->first_batch_file = std::move(pinned);
  set_files_to_read_list(session);
}

bool AuditLogReader::start_session_on_loaded_files(
    AuditLogReaderContext *const session) {
  std::shared_lock lock(m_reader_mutex);
  if (m_requested_files_version != m_loaded_files_version ||
      !m_current_log_has_timestamp)
    return false;
  DBUG_EXECUTE_IF("audit_log_filter_rotate_before_session_start", {
    DBUG_SET("-d,audit_log_filter_rotate_before_session_start");
    get_audit_log_filter_instance()->on_audit_log_rotate_requested();
  });
  std::shared_ptr<json_reader::PinnedFile> pinned;
  {
    std::lock_guard handle_lock(m_current_handle_mutex);
    // A rotation which started after the list was loaded releases the
    // descriptor when it ends. The read sequence starts on a reloaded list
    // then.
    if (m_rotation_count != m_loaded_rotation_count) return false;
    pinned = m_current_handle;
  }
  start_session(session, std::move(pinned));
  return true;
}

bool AuditLogReader::init(AuditLogReaderContext *const session) noexcept try {
  DBUG_EXECUTE_IF("audit_log_filter_reader_alloc_failure",
                  { throw std::bad_alloc(); });
  if (SysVars::get_format_type() != AuditLogFormatType::Json &&
      SysVars::get_format_type() != AuditLogFormatType::Jsonl)
    return true;
  std::unique_lock lock(m_reader_mutex);
  auto writer_lock = m_writer.lock_file_snapshot();
  const uint64_t requested_files_version = m_requested_files_version;
  const bool reload = requested_files_version != m_loaded_files_version;
  const uint64_t rotation_count = m_rotation_count;
  if (rotation_count % 2 != 0) return false;
  // No rotation has ended since the list was loaded, the stored descriptor
  // belongs to the list while the writer lock is held
  if (!reload && m_current_log_has_timestamp) {
    start_session(session, current_handle());
    return true;
  }
  const auto current_log = m_writer.get_current_log(writer_lock);
  const auto &current_name = current_log.name;
  if (!reload && current_log.empty && m_current_log_empty) {
    if (auto handle = current_handle()) {
      start_session(session, std::move(handle));
      return true;
    }
  }

  const auto &dir = SysVars::get_file_dir();
  std::error_code ec;
  std::unordered_set<std::string> names;
  if (reload) {
    DBUG_EXECUTE_IF("audit_log_filter_fail_directory_scan", { return false; });
    std::filesystem::directory_iterator it{dir, ec};
    for (; !ec && it != std::filesystem::directory_iterator{};
         it.increment(ec)) {
      if (it->is_regular_file(ec)) names.insert(it->path().filename().string());
      if (ec == std::errc::no_such_file_or_directory) ec.clear();
      if (ec) return false;
    }
    if (ec) return false;
  }
  // Take an independent read handle to this generation before the writer
  // can rename it. No archive parsing or key derivation needs the writer lock.
  const auto current_path = std::filesystem::path{dir} / current_name;
  std::shared_ptr<json_reader::PinnedFile> pinned;
  if (!current_name.empty() &&
      (reload ? names.contains(current_name)
              : std::filesystem::is_regular_file(current_path, ec))) {
    pinned = std::make_shared<json_reader::PinnedFile>(current_path.string());
    if (pinned->fd < 0) return false;
  }
  writer_lock.unlock();
  json_reader::AuditJsonReadStream stream;
  if (!stream.init()) return false;
  if (!reload) {
    DBUG_EXECUTE_IF("audit_log_filter_fail_current_probe", { return false; });
    if (pinned) {
      auto info = current_log.empty
                      ? make_file_info(current_name, true)
                      : read_file_info(current_name, true, stream, pinned);
      if (!info) return false;
      const bool has_timestamp = !info->first_timestamp.empty();
      DBUG_EXECUTE_IF("audit_log_filter_fail_current_insert",
                      { return false; });
      m_timestamp_to_file_map[{LogFileTimestamp{}, std::string{},
                               current_name}] = std::move(info);
      m_current_log_has_timestamp = has_timestamp;
      m_current_log_empty = current_log.empty;
    }
    start_session(session, pinned);
    if (pinned) set_current_handle(std::move(pinned), rotation_count);
    return true;
  }
  DBUG_EXECUTE_IF("audit_log_filter_change_key_during_reload", {
    if (!get_audit_log_filter_instance()->set_encryption_password(
            "reload_test_key"))
      return false;
  });
  DBUG_EXECUTE_IF("audit_log_filter_rotate_during_reader_init", {
    get_audit_log_filter_instance()->on_audit_log_rotate_requested();
  });
  DBUG_EXECUTE_IF("audit_log_filter_reset_during_reader_init", { reset(); });
  std::erase_if(m_archives, [&](const auto &entry) {
    return !names.contains(entry.first);
  });
  decltype(m_timestamp_to_file_map) files;
  const bool syslog =
      SysVars::get_handler_type() == AuditLogHandlerType::Syslog;
  // Files sharing a rotation field are ordered by their first timestamp.
  // An unreadable member makes the order of that entire group unknown.
  std::set<LogFileTimestamp> unreadable;
  bool current_ready = syslog;
  const auto &configured = SysVars::get_file_name();
  // The base name, which the name of every log file begins with
  const auto base = configured.substr(0, configured.find('.'));
  for (const auto &name : names) {
    if (!name.starts_with(base)) continue;
    // The file which the log writer has open has no rotation time, whatever
    // is in its name
    const bool open = name == current_name;
    const auto cached = open ? m_archives.end() : m_archives.find(name);
    LogFileTimestamp rotation;
    if (!open) {
      rotation = LogFileTimestamp{name, configured,
                                  cached != m_archives.end()
                                      ? cached->second->is_encrypted
                                      : is_encrypted_log(name, false)};
      // Named like a log file, but not as the log writer names one
      if (!rotation.is_log_file) continue;
      // The log which a rotation could not rename yet is closed, and the
      // log writer has another file open, as after a change of the
      // encryption password. It follows all rotated logs and precedes the
      // open one.
      if (!rotation.timestamp && !current_name.empty() &&
          name == current_log.not_rotated)
        rotation.timestamp = std::chrono::system_clock::time_point::max();
      // Any other not rotated log next to the file which the log writer has
      // open must not take its place in the list
      if (!rotation.timestamp && !current_name.empty()) continue;
    }
    const bool current = !rotation.timestamp;
    std::shared_ptr<FileInfo> info;
    if (current) {
      info = current_log.empty && name == current_name
                 ? make_file_info(name, true)
                 : read_file_info(name, true, stream,
                                  name == current_name ? pinned : nullptr);
      if (!info) return false;
      current_ready |= !info->first_timestamp.empty();
    } else {
      if (cached != m_archives.end()) {
        info = cached->second;
      } else {
        DBUG_EXECUTE_IF("audit_log_filter_trace_archive_probe", {
          std::fprintf(stderr, "Audit archive probe: %s\n", name.c_str());
        });
        info = read_file_info(name, false, stream);
        if (!info) {
          unreadable.insert(rotation);
        } else {
          if (info->first_timestamp.empty()) continue;
          m_archives.emplace(name, info);
        }
      }
    }
    files.emplace(
        std::make_tuple(
            rotation, current || !info ? std::string{} : info->first_timestamp,
            name),
        std::move(info));
  }
  if (!unreadable.empty()) {
    for (auto &[key, info] : files)
      if (unreadable.contains(std::get<0>(key))) info.reset();
    // Retry missing metadata on the next session, including a restored key.
    reset();
  }
  m_timestamp_to_file_map.swap(files);
  m_current_log_empty = current_log.empty;
  m_current_log_has_timestamp = current_ready;
  m_loaded_files_version = requested_files_version;
  m_loaded_rotation_count = rotation_count;
  // The read sequence gets the descriptor which was opened with the list. A
  // rotation since then has renamed the file, which keeps its records.
  start_session(session, pinned);
  set_current_handle(std::move(pinned), rotation_count);
  return true;
} catch (...) {
  return false;
}

bool AuditLogReader::read(AuditLogReaderContext *reader_context) noexcept try {
  std::shared_lock lock(m_reader_mutex);

  const bool skip_empty =
      std::exchange(reader_context->skip_empty_current, false);
  auto pinned = std::move(reader_context->first_batch_file);
  reader_context->is_batch_end = false;
  reader_context->audit_json_handler->iterative_parse_init();

  while (!reader_context->is_batch_end) {
    if (reader_context->current_file == nullptr) {
      if (reader_context->files_to_read.empty()) {
        if (reader_context->skipped_unreadable &&
            !reader_context->audit_json_handler->reading_started())
          return false;
        reader_context->is_session_end = true;
        reader_context->audit_json_handler->iterative_parse_close(true);
        return true;
      }

      auto &files = reader_context->files_to_read;
      reader_context->current_file = files[reader_context->bookmark_hint];
      if (!reader_context->bookmark_hint) files.pop_front();
      if (!reader_context->current_file) {
        // An exact match in a later rotation proves this gap precedes
        // the requested range. Without a match we cannot report success.
        if (!reader_context->exact_bookmark ||
            reader_context->audit_json_handler->reading_started())
          return false;
        reader_context->skipped_unreadable = true;
        continue;
      }
      if (skip_empty && reader_context->current_file->first_timestamp.empty()) {
        reader_context->current_file.reset();
        continue;
      }

      DBUG_EXECUTE_IF("audit_log_filter_fail_archive_payload_open", {
        if (!reader_context->current_file->is_current) return false;
      });
      DBUG_EXECUTE_IF("audit_log_filter_fail_empty_open", {
        if (reader_context->current_file->first_timestamp.empty()) return false;
      });
      DBUG_EXECUTE_IF("audit_log_filter_rotate_before_reader_open", {
        if (reader_context->current_file->is_current) {
          DBUG_SET("-d,audit_log_filter_rotate_before_reader_open");
          get_audit_log_filter_instance()->on_audit_log_rotate_requested();
        }
      });

      if (!reader_context->audit_json_read_stream->open(
              reader_context->current_file.get(),
              reader_context->current_file->is_current ? pinned : nullptr)) {
        return false;
      }

      // A rotation since the file list was read moved the records of the
      // current log to a file which is not in the list, and the file under
      // the current log name has only later records. The rotation count is
      // checked after the open: a rotation which starts later renames the
      // opened file, which keeps the records.
      if (!pinned && reader_context->current_file->is_current &&
          reader_context->rotation_count != m_rotation_count) {
        return false;
      }

      if (reader_context->reader == nullptr) {
        reader_context->reader = std::make_unique<rapidjson::Reader>();
      }

      // The previous log can end inside its top-level array or inside an
      // event: the current log, or a log which the log writer did not
      // close, as after a crash of the server. Its unfinished event is
      // dropped, and this log starts with a top-level array again.
      reader_context->audit_json_handler->restart_file();
      reader_context->current_file_max_timestamp.clear();
      reader_context->reader->IterativeParseInit();
    } else if (reader_context->reader == nullptr) {
      /*
        If the previous call to read() failed to open the file (returned false),
        current_file would be set but the reader not initialized.
      */
      reader_context->reader = std::make_unique<rapidjson::Reader>();
      reader_context->reader->IterativeParseInit();
    }

    while (!reader_context->reader->IterativeParseComplete()) {
      reader_context->reader->IterativeParseNext<rapidjson::kParseDefaultFlags>(
          *reader_context->audit_json_read_stream,
          *reader_context->audit_json_handler);

      if (reader_context->audit_json_read_stream->has_error()) {
        return false;
      }

      // We don't want reading to fail because of EOF during parsing.
      // This would break reading of currently open log file, as its
      // top-level array isn't closed yet.
      if (reader_context->audit_json_read_stream->check_eof_reached()) {
        break;
      }

      if (reader_context->reader->HasParseError()) {
        return false;
      }

      if (reader_context->is_batch_end) {
        break;
      }
    }

    if (reader_context->bookmark_hint) {
      // The first timestamp is only a hint. Commit to this suffix once
      // the parser finds the exact bookmark. Otherwise retry in file order:
      // the handler starts again with the file which is opened next.
      if (reader_context->audit_json_handler->reading_started()) {
        auto &files = reader_context->files_to_read;
        files.erase(files.begin(),
                    files.begin() + reader_context->bookmark_hint + 1);
      }
      reader_context->bookmark_hint = 0;
    }

    if (reader_context->audit_json_read_stream->check_eof_reached()) {
      if (!reader_context->current_file->is_current &&
          reader_context->reader->IterativeParseComplete() &&
          !reader_context->reader->HasParseError()) {
        std::lock_guard bounds_lock(m_archive_bounds_mutex);
        reader_context->current_file->max_timestamp =
            std::move(reader_context->current_file_max_timestamp);
      }
      reader_context->audit_json_read_stream->close();
      reader_context->current_file = nullptr;
    }
  }

  reader_context->audit_json_handler->iterative_parse_close(false);

  return true;
} catch (...) {
  // The UDF reports a read error and disposes of this session. In particular,
  // allocation failure while growing for a large event must not terminate
  // mysqld or leave a partially returned record.
  return false;
}

AuditLogReaderContext *AuditLogReader::init_reader_session(
    MYSQL_THD thd, const AuditLogReaderArgs *reader_args) noexcept try {
  auto reader_context = std::make_unique<AuditLogReaderContext>();

  reader_context->exact_bookmark =
      reader_args->command == AuditLogReaderArgs::Command::ReadFromBookmark;
  reader_context->next_event_bookmark.timestamp = reader_args->timestamp;
  reader_context->next_event_bookmark.id = reader_args->id;

  if (!start_session_on_loaded_files(reader_context.get()) &&
      !init(reader_context.get())) {
    return nullptr;
  }

  auto read_buff_size = SysVars::get_read_buffer_size(thd);
  auto read_buff = std::unique_ptr<char, std::function<void(char *)>>(
      static_cast<char *>(my_malloc(key_memory_audit_log_filter_read_buffer,
                                    read_buff_size, MY_ZEROFILL)),
      [](char *buff) { my_free(buff); });

  if (read_buff == nullptr) {
    return nullptr;
  }

  auto json_handler = std::make_unique<json_reader::AuditJsonHandler>(
      reader_context.get(), std::move(read_buff), read_buff_size);
  auto json_reader_stream =
      std::make_unique<json_reader::AuditJsonReadStream>();

  if (!json_reader_stream->init()) {
    return nullptr;
  }

  reader_context->audit_json_handler.swap(json_handler);
  reader_context->audit_json_read_stream.swap(json_reader_stream);

  return reader_context.release();
} catch (...) {
  return nullptr;
}

void AuditLogReader::close_reader_session(AuditLogReaderContext *reader_context
                                          [[maybe_unused]]) noexcept {}

}  // namespace audit_log_filter
