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

#include "file_writer.h"

#define ALLOW_COMPONENT_INCLUDE  // for plugin.h
#include "file_handle.h"

#include "my_dbug.h"

namespace audit_log_filter::log_writer {

FileWriter::FileWriter(FileHandle &file_handle) : m_file_handle{file_handle} {}

bool FileWriter::open(const std::string &) noexcept {
  DBUG_EXECUTE_IF("audit_log_filter_file_writer_open_failure",
                  { return false; });
  return true;  // nothing to do
}

void FileWriter::close() noexcept { m_file_handle.flush(); }

void FileWriter::write(const char *record, size_t size) noexcept {
  m_file_handle.write_file(record, size);
}

void FileWriter::sync() noexcept { m_file_handle.sync(); }

}  // namespace audit_log_filter::log_writer
