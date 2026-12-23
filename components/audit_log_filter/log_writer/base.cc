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

#include "components/audit_log_filter/log_writer/base.h"
#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/log_record_formatter.h"
#include "components/audit_log_filter/sys_vars.h"

#include "my_dbug.h"

#include <string>
#include <variant>

namespace audit_log_filter::log_writer {

LogWriterBase::LogWriterBase(
    std::unique_ptr<log_record_formatter::LogRecordFormatterBase> formatter)
    : m_formatter{std::move(formatter)} {}

LogWriterBase::~LogWriterBase() = default;

void LogWriterBase::init_formatter() noexcept { m_formatter->begin_log_file(); }

bool LogWriterBase::write(const AuditRecordVariant &record) {
  std::lock_guard<std::mutex> write_guard{m_write_mutex};

  if (!is_opened() && !try_reopen()) {
    return false;
  }

  m_formatter->discard_pending_bookmark();

  // Format event data according to audit_log_filter_format settings
  std::string record_str = std::visit(
      [this](const auto &rec) -> std::string {
        return m_formatter->apply(rec);
      },
      record);

  DBUG_EXECUTE_IF("audit_log_filter_add_record_debug_info", {
    const std::string_view event_class_name = std::visit(
        [](const auto &rec) { return rec.event_class_name; }, record);
    const std::string_view event_subclass_name = std::visit(
        [](const auto &rec) { return rec.event_subclass_name; }, record);

    if (!record_str.empty()) {
      m_formatter->apply_debug_info(event_class_name, event_subclass_name,
                                    record_str);
    }
  });

  write(record_str, true);

  // Formatting and payload allocation must succeed before advancing the
  // bookmark.
  m_formatter->publish_pending_bookmark();

  return true;
}

}  // namespace audit_log_filter::log_writer
