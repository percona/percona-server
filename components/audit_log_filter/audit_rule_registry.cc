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

#include "components/audit_log_filter/audit_rule_registry.h"
#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/audit_rule.h"
#include "components/audit_log_filter/sys_vars.h"
#include "my_dbug.h"
#include "scope_guard.h"
#include "sql/debug_sync.h"

#ifndef NDEBUG
#include <mysql/components/component_implementation.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/mysql_debug_sync_service.h>
#endif

#include <string>
#include <tuple>

#include "components/audit_log_filter/audit_rule_load_retry.h"
#include "components/audit_log_filter/audit_table/audit_log_filter.h"
#include "components/audit_log_filter/audit_table/audit_log_user.h"
#include "components/audit_log_filter/audit_table/base.h"

#ifndef NDEBUG
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_debug_sync_service);
#endif

namespace audit_log_filter {
namespace {
const std::string kDefaultUserName = "%";
const std::string kDefaultHostName = "%";

void log_load_failure(const std::string &error_msg) {
  if (error_msg.empty()) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to load filtering rules");
    return;
  }

  const std::string log_message =
      "Failed to load filtering rules: " + error_msg;
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, log_message.c_str());
}

bool read_rule_tables(audit_table::AuditLogFilter::AuditRulesContainer &rules,
                      audit_table::AuditLogUser::AuditUsersContainer &users,
                      std::string &error_message) {
  DBUG_EXECUTE_IF("audit_log_filter_fail_filters_flush", return false;);
  const auto *db = SysVars::get_config_database_name();
  audit_table::AuditLogFilter filters{db};
  audit_table::AuditLogUser accounts{db};
  auto tables = filters.open_for_read(accounts);
  if (!tables || filters.load_filters(*tables, rules, error_message) !=
                     audit_table::TableResult::Ok) {
    return false;
  }
  CONDITIONAL_SYNC_POINT("audit_log_filter_after_reading_filters");
  return accounts.load_users(tables->related, users, error_message) ==
         audit_table::TableResult::Ok;
}

// The tables are read by a child session on the thread of the caller, which
// waits for it. A session which holds any metadata lock on one of the tables
// leaves the lazy load to a later event: see is_used_by_caller().
bool caller_uses_rule_tables() {
  const auto *db = SysVars::get_config_database_name();
  return audit_table::AuditLogFilter{db}.is_used_by_caller() ||
         audit_table::AuditLogUser{db}.is_used_by_caller();
}
}  // namespace

std::shared_ptr<AuditRule> AuditRuleRegistry::get_rule(
    const std::string &rule_name) noexcept {
  std::shared_lock lock(m_registry_mutex);

  auto it = m_audit_filter_rules.find(rule_name);
  return it == m_audit_filter_rules.end() ? nullptr : it->second;
}

std::shared_ptr<AuditRule> AuditRuleRegistry::resolve_rule_for_user(
    const std::string &user_name, const std::string &host_name,
    std::string *rule_name, bool *snapshot_current,
    bool first_lookup) noexcept {
  if (rule_name != nullptr) {
    rule_name->clear();
  }

  ensure_loaded(first_lookup);
  std::shared_lock lock(m_registry_mutex);
  if (snapshot_current != nullptr) {
    *snapshot_current =
        m_loaded_generation.load() == m_requested_generation.load();
  }

  auto user_it = m_audit_users.find(std::make_pair(user_name, host_name));
  if (user_it == m_audit_users.end()) {
    user_it =
        m_audit_users.find(std::make_pair(kDefaultUserName, kDefaultHostName));
    if (user_it == m_audit_users.end()) {
      return nullptr;
    }
  }

  if (rule_name != nullptr) {
    *rule_name = user_it->second;
  }

  auto rule_it = m_audit_filter_rules.find(user_it->second);
  return rule_it == m_audit_filter_rules.end() ? nullptr : rule_it->second;
}

bool AuditRuleRegistry::lookup_rule_name(const std::string &user_name,
                                         const std::string &host_name,
                                         std::string &rule_name) noexcept {
  ensure_loaded(false);
  std::shared_lock lock(m_registry_mutex);

  if (m_audit_users.count(std::make_pair(user_name, host_name)) != 0) {
    rule_name = m_audit_users[std::make_pair(user_name, host_name)];
    return true;
  }

  if (m_audit_users.count(std::make_pair(kDefaultUserName, kDefaultHostName)) !=
      0) {
    rule_name =
        m_audit_users[std::make_pair(kDefaultUserName, kDefaultHostName)];
    return true;
  }

  return false;
}

void AuditRuleRegistry::invalidate() noexcept { ++m_requested_generation; }

void AuditRuleRegistry::ensure_loaded(bool first_lookup) noexcept {
  const auto generation = m_requested_generation.load();
  if (m_loaded_generation.load() == generation || is_reload_in_progress() ||
      m_lazy_loading.test_and_set()) {
    return;
  }
  const auto release_loader =
      create_scope_guard([this] { m_lazy_loading.clear(); });
  auto now = AuditRuleLoadRetry::Clock::now();
  DBUG_EXECUTE_IF("audit_log_filter_load_retry_delay_not_passed",
                  now = AuditRuleLoadRetry::Clock::time_point::min(););
  bool may_retry = m_retry.may_retry(generation, first_lookup, now);
  DBUG_EXECUTE_IF("audit_log_filter_retry_load_without_delay",
                  may_retry = true;);
  if (m_loaded_generation.load() == generation || !may_retry ||
      caller_uses_rule_tables()) {
    return;
  }

  const auto published_version = load_version();
  std::string error_message;
  if (!load(error_message) &&
      m_retry.record_failure(generation, published_version,
                             AuditRuleLoadRetry::Clock::now())) {
    log_load_failure(error_message);
  }
}

bool AuditRuleRegistry::load(std::string &error_message) noexcept {
  m_loads_in_progress.fetch_add(1, std::memory_order_release);
  const auto load_ticket = m_load_ticket.fetch_add(1) + 1;
#ifndef NDEBUG
  MYSQL_THD thd = nullptr;
  if (mysql_service_mysql_current_thread_reader->get(&thd) != 0) thd = nullptr;
  if (thd != nullptr) {
    mysql_service_mysql_debug_sync_service->debug_sync(
        thd, "audit_log_filter_after_load_ticket");
  }
#endif
  // Only a publication that started reading after an invalidation can serve it.
  const auto generation = m_requested_generation.load();

  audit_table::AuditLogUser::AuditUsersContainer tmp_users;
  audit_table::AuditLogFilter::AuditRulesContainer tmp_rules;
  bool is_success = read_rule_tables(tmp_rules, tmp_users, error_message);

#ifndef NDEBUG
  if (thd != nullptr) {
    mysql_service_mysql_debug_sync_service->debug_sync(
        thd, "audit_log_filter_before_rules_swap");
  }
#endif

  if (is_success) {
    std::unique_lock lock(m_registry_mutex);

#ifndef NDEBUG
    const auto previous_version = load_version();
#endif
    // A load which started later and finished first has read at least the
    // changes committed before this one started. Keep its snapshot. Direct
    // table updates require a flush after the transaction commits.
    // The ticket and the generation are taken one after the other, so a
    // load with a higher ticket may have an older generation. The load with
    // the newer generation started to read later then, and its snapshot
    // stays. A snapshot with a newer generation and a lower ticket is not
    // published either: the generation in use stays old, and the next
    // lookup loads the rules again.
    if (load_ticket > m_applied_load_ticket &&
        generation >= m_loaded_generation.load()) {
      m_audit_users.swap(tmp_users);
      m_audit_filter_rules.swap(tmp_rules);
      m_applied_load_ticket = load_ticket;
      m_loaded_generation.store(generation);
      m_load_version.fetch_add(1, std::memory_order_release);
    }

    DBUG_EXECUTE_IF("audit_log_filter_expect_unchanged_version", {
      if (load_version() != previous_version) {
        error_message = "A superseded load changed the registry version";
        is_success = false;
      }
    });
  }

  m_loads_in_progress.fetch_sub(1, std::memory_order_release);

  return is_success;
}

uint64_t AuditRuleRegistry::load_version() const noexcept {
  return m_load_version.load(std::memory_order_acquire);
}

bool AuditRuleRegistry::is_reload_in_progress() const noexcept {
  return m_loads_in_progress.load(std::memory_order_acquire) > 0;
}

}  // namespace audit_log_filter
