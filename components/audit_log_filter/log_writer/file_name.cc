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

#include "components/audit_log_filter/log_writer/file_name.h"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <regex>
#include <string_view>

namespace audit_log_filter::log_writer {

FileName FileName::from_path(std::filesystem::path filename,
                             const std::string &log_file_name,
                             const bool may_be_encrypted) noexcept {
  LogFileTimestamp timestamp;
  try {
    // From the whole name: LogFileTimestamp knows the suffixes removed below
    timestamp = LogFileTimestamp(filename, log_file_name, may_be_encrypted);
  } catch (...) {
  }

  bool is_compressed{false};
  bool is_encrypted{false};
  std::string key_id_str;

  if (filename.has_extension() && filename.extension().compare(".enc") == 0) {
    is_encrypted = true;
    filename.replace_extension();
    key_id_str = filename.extension().string();
    filename.replace_extension();
  }

  if (filename.has_extension() && filename.extension().compare(".gz") == 0) {
    is_compressed = true;
    filename.replace_extension();
  }

  while (filename.has_extension()) {
    filename.replace_extension();
  }

  return FileName{is_compressed, is_encrypted, filename.string(),
                  std::move(key_id_str), std::move(timestamp)};
}

std::optional<bool> FileName::has_encryption_header(
    const std::filesystem::path &path) noexcept {
  static constexpr std::string_view kEncryptionMagic{"Salted__"};
  char magic[kEncryptionMagic.size()];

  auto *file = std::fopen(path.c_str(), "rb");

  if (file == nullptr) {
    return std::nullopt;
  }

  const auto size = std::fread(magic, 1, sizeof(magic), file);
  const bool is_read = std::ferror(file) == 0;
  std::fclose(file);

  if (!is_read) {
    return std::nullopt;
  }

  return std::string_view{magic, size} == kEncryptionMagic;
}

bool FileName::is_compressed() const noexcept { return m_is_compressed; }

bool FileName::is_encrypted() const noexcept { return m_is_encrypted; }

bool FileName::is_rotated() const noexcept {
  return m_rotation_time.timestamp.has_value();
}

bool FileName::is_named_after_log_file() const noexcept {
  return m_rotation_time.is_named_after_log_file;
}

const std::string &FileName::get_base_name() const noexcept {
  return m_base_name;
}

const LogFileTimestamp &FileName::get_rotation_time() const noexcept {
  return m_rotation_time;
}

}  // namespace audit_log_filter::log_writer
