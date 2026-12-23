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

#include "components/audit_log_filter/json_reader/file_reader.h"

#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/audit_log_reader.h"
#include "components/audit_log_filter/sys_vars.h"
#include "my_inttypes.h"
#include "my_sys.h"

#include <cstring>
#include <filesystem>

namespace audit_log_filter::json_reader {

FileReader::~FileReader() { close_file_handle(); }

bool FileReader::init() noexcept { return true; }

bool FileReader::open(FileInfo *file_info) noexcept {
  if (m_pinned) return true;
  // FileInfo::name holds a bare file name, resolve it against the log
  // directory, which may be outside the server's working directory (datadir)
  std::string file_path;

  try {
    file_path =
        (std::filesystem::path{SysVars::get_file_dir()} / file_info->name)
            .string();
  } catch (...) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_OPEN_READ_FAILURE,
                    file_info->name.c_str());
    return false;
  }

  m_fp = fopen(file_path.c_str(), "r");

  if (m_fp == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_OPEN_READ_FAILURE,
                    file_path.c_str());
    return false;
  }

  return true;
}

void FileReader::close() noexcept { close_file_handle(); }

ReadStatus FileReader::read(unsigned char *out_buffer,
                            const size_t out_buffer_size,
                            size_t *read_size) noexcept {
  if (m_pinned) {
    *read_size =
        my_pread(m_pinned->fd, out_buffer, out_buffer_size, m_offset, MYF(0));
    if (*read_size == MY_FILE_ERROR) {
      *read_size = 0;
      return ReadStatus::Error;
    }
    m_offset += *read_size;
    return *read_size == out_buffer_size ? ReadStatus::Ok : ReadStatus::Eof;
  }
  *read_size = std::fread(out_buffer, 1, out_buffer_size, m_fp);

  if (*read_size != out_buffer_size) {
    const auto err = std::ferror(m_fp);

    if (err != 0) {
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_FILE_READ_FAILURE,
                      std::strerror(err));
      return ReadStatus::Error;
    }
  }

  return *read_size == out_buffer_size ? ReadStatus::Ok : ReadStatus::Eof;
}

void FileReader::close_file_handle() noexcept {
  if (m_fp != nullptr) {
    fclose(m_fp);
    m_fp = nullptr;
  }
}

}  // namespace audit_log_filter::json_reader
