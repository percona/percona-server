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

#ifndef AUDIT_LOG_FILTER_JSON_READER_FILE_READER_H_INCLUDED
#define AUDIT_LOG_FILTER_JSON_READER_FILE_READER_H_INCLUDED

#include "components/audit_log_filter/json_reader/file_reader_base.h"

#include <fcntl.h>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include "my_sys.h"

namespace audit_log_filter::json_reader {

// Only the current file needs a descriptor that survives renaming. Readers
// share it with independent offsets. Archives are opened by their stable names.
class PinnedFile {
 public:
  explicit PinnedFile(const std::string &path)
      : fd(my_open(path.c_str(), O_RDONLY, MYF(0))) {}
  ~PinnedFile() {
    if (fd >= 0) my_close(fd, MYF(0));
  }
  PinnedFile(const PinnedFile &) = delete;
  PinnedFile &operator=(const PinnedFile &) = delete;
  const File fd;
};

class FileReader final : public FileReaderBase {
 public:
  explicit FileReader(std::shared_ptr<PinnedFile> pinned)
      : m_pinned(std::move(pinned)) {}
  ~FileReader() override;

  bool init() noexcept override;
  bool open(FileInfo *file_info) noexcept override;
  void close() noexcept override;
  ReadStatus read(unsigned char *out_buffer, size_t out_buffer_size,
                  size_t *read_size) noexcept override;

 private:
  void close_file_handle() noexcept;

 private:
  std::shared_ptr<PinnedFile> m_pinned;
  my_off_t m_offset{0};
  std::FILE *m_fp{nullptr};
};

}  // namespace audit_log_filter::json_reader

#endif  // AUDIT_LOG_FILTER_JSON_READER_FILE_READER_H_INCLUDED
