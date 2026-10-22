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

#include "base.h"
#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/sys_vars.h"

#define ALLOW_COMPONENT_INCLUDE  // for my_io.h and plugin.h
#include "my_base.h"
#include "sql/handler.h"
#include "sql/mdl.h"
#include "sql/sql_class.h"
#include "sql/sql_lex.h"

#include <cstddef>
#include <cstring>
#include <memory>

#include "my_sqlcommand.h"
#include "mysql/components/services/log_builtins.h"
#include "mysql/my_loglevel.h"
#include "mysql/service_thd_alloc.h"
#include "mysqld_error.h"

namespace audit_log_filter::audit_table {

AuditTableBase::AuditTableBase(std::string db_name)
    : m_db_name{std::move(db_name)} {}

TableAccessContext::~TableAccessContext() {
  if (ta_session != nullptr) {
    my_service<SERVICE_TYPE(table_access_factory_v1)> ta_factory_srv(
        "table_access_factory_v1", SysVars::get_comp_registry_srv());
    ta_factory_srv->destroy(ta_session);
  }
}

bool TableAccessContext::set_string(size_t field,
                                    const std::string &value) const {
  const auto *registry = SysVars::get_comp_registry_srv();
  my_service<SERVICE_TYPE(mysql_charset)> charset("mysql_charset", registry);
  my_service<SERVICE_TYPE(mysql_string_factory)> strings("mysql_string_factory",
                                                         registry);
  my_service<SERVICE_TYPE(mysql_string_copy_converter)> converter(
      "mysql_string_copy_converter", registry);
  my_service<SERVICE_TYPE(field_varchar_access_v1)> fields(
      "field_varchar_access_v1", registry);
  HStringContainer str{strings};
  const auto utf8 = charset->get_utf8mb4();
  unsigned int errors = 0;
  return str.get() != nullptr &&
         !converter->copy_convert(str.get(), value.data(), value.size(), utf8,
                                  utf8, &errors) &&
         errors == 0 && !fields->set(ta_session, ta_table, field, str.get());
}

bool AuditTableBase::finish_scan(SERVICE_TYPE(table_access_scan_v1) * scan,
                                 const OpenAuditTable &context, int scan_status,
                                 std::string &error_message) noexcept {
  const int end_status = scan->end(context.ta_session, context.ta_table);
  if (scan_status != HA_ERR_END_OF_FILE) {
    error_message = std::string("Failed to scan ") + get_table_name() +
                    " (handler error " + std::to_string(scan_status) + ")";
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, error_message.c_str());
    return false;
  }
  if (end_status != 0) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_TABLE_FULL_SCAN_END_FAILURE,
                    get_table_name());
    return false;
  }
  return true;
}

bool AuditTableBase::is_locked_by(MYSQL_THD thd, TA_lock_type access) noexcept {
  // The child session requests MDL_SHARED_READ to read and MDL_SHARED_WRITE
  // to write. These are the weakest granted locks each of them waits for.
  const auto blocking_lock =
      access == TA_READ ? MDL_SHARED_NO_READ_WRITE : MDL_SHARED_READ_ONLY;
  return thd != nullptr && thd->mdl_context.owns_equal_or_stronger_lock(
                               MDL_key::TABLE, m_db_name.c_str(),
                               get_table_name(), blocking_lock);
}

bool AuditTableBase::is_used_by_caller() noexcept {
  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", SysVars::get_comp_registry_srv());
  MYSQL_THD thd = nullptr;
  // Every lock on a table is at least as strong as MDL_SHARED.
  return !thd_reader_srv->get(&thd) && thd != nullptr &&
         thd->mdl_context.owns_equal_or_stronger_lock(
             MDL_key::TABLE, m_db_name.c_str(), get_table_name(), MDL_SHARED);
}

std::unique_ptr<TableAccessContext> AuditTableBase::open_table(
    TA_lock_type access, AuditTableBase *related) noexcept {
  auto ta_context = std::make_unique<TableAccessContext>();

  if (ta_context == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to init table access context");
    return nullptr;
  }

  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", SysVars::get_comp_registry_srv());
  my_service<SERVICE_TYPE(table_access_factory_v1)> ta_factory_srv(
      "table_access_factory_v1", SysVars::get_comp_registry_srv());
  my_service<SERVICE_TYPE(table_access_v1)> table_access_srv(
      "table_access_v1", SysVars::get_comp_registry_srv());

  MYSQL_THD parent = nullptr;
  thd_reader_srv->get(&parent);

  for (auto *table : {this, related}) {
    if (table != nullptr && table->is_locked_by(parent, access)) {
      const std::string message =
          "Cannot open " + table->m_db_name + "." + table->get_table_name() +
          ": the session holds a lock on the table which blocks the access";
      LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, message.c_str());
      return nullptr;
    }
  }

  ta_context->ta_session = ta_factory_srv->create(parent, related ? 2 : 1);
  if (ta_context->ta_session == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to init table access service");
    return nullptr;
  }

  const auto add = [&](AuditTableBase &table) {
    const char *name = table.get_table_name();
    return table_access_srv->add(
        ta_context->ta_session, table.m_db_name.c_str(),
        table.m_db_name.length(), name, strlen(name), access);
  };
  const auto ticket = add(*this);
  size_t related_ticket = 0;
  if (related != nullptr) {
    related_ticket = add(*related);
    // create() installs a private child THD which inherits the caller's
    // isolation, see Table_access_impl::Table_access_impl(). Both InnoDB
    // scans need one committed read view even if the caller uses READ
    // UNCOMMITTED. Set it before opening either table.
    MYSQL_THD child = nullptr;
    if (thd_reader_srv->get(&child) || child == nullptr || child == parent) {
      LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Could not obtain the audit table reader thread");
      return nullptr;
    }
    child->tx_isolation = ISO_REPEATABLE_READ;
    // InnoDB chooses a nonlocking read for a plain SELECT.
    child->lex->sql_command = SQLCOM_SELECT;
  }

  if (table_access_srv->begin(ta_context->ta_session) != 0) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to start table access transaction");
    return nullptr;
  }

  const auto get = [&](AuditTableBase &table, size_t index,
                       OpenAuditTable &out) {
    out.ta_session = ta_context->ta_session;
    out.ta_table = table_access_srv->get(out.ta_session, index);
    if (out.ta_table == nullptr) {
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_TABLE_OPEN_FAILURE,
                      table.get_table_name());
      return false;
    }
    if (table_access_srv->check(out.ta_session, out.ta_table,
                                table.get_table_field_def(),
                                table.get_table_field_count())) {
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_TABLE_CHECK_FIELDS_FAILURE,
                      table.get_table_name());
      return false;
    }
    return true;
  };

  if (!get(*this, ticket, *ta_context) ||
      (related && !get(*related, related_ticket, ta_context->related))) {
    return nullptr;
  }
  return ta_context;
}

}  // namespace audit_log_filter::audit_table
