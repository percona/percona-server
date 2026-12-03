/* Copyright (c) 2026 Percona LLC and/or its affiliates. All rights reserved.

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

#include <gtest/gtest.h>
#include <cstdlib>
#include <filesystem>

#include "components/audit_log_filter/log_writer/file_name.h"
#include "scope_guard.h"

namespace audit_log_filter::log_writer {

TEST(AuditFileStatus, UnresolvableEntryIsSkipped) {
  namespace fs = std::filesystem;
  auto pattern =
      (fs::temp_directory_path() / "audit-file-status-XXXXXX").string();
  ASSERT_NE(nullptr, mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  auto cleanup = create_scope_guard([&] { fs::remove_all(dir); });
  fs::create_symlink("loop", dir / "loop");
  const auto entry = *fs::directory_iterator(dir);
  std::error_code ec;
  (void)entry.status(ec);
  ASSERT_EQ(std::errc::too_many_symbolic_link_levels, ec);
  EXPECT_THROW((void)entry.is_regular_file(), fs::filesystem_error);
  EXPECT_FALSE(FileName::is_regular_file(entry));
}

}  // namespace audit_log_filter::log_writer
