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

#ifndef AUDIT_LOG_FILTER_H_INCLUDED
#define AUDIT_LOG_FILTER_H_INCLUDED

#include "components/audit_log_filter/audit_error_log.h"
#include "components/audit_log_filter/audit_event_class_internal.h"

#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/security_context.h>

#include "components/audit_log_filter/audit_record.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>

extern SERVICE_TYPE(log_builtins) * log_bi;
extern SERVICE_TYPE(log_builtins_string) * log_bs;

namespace audit_log_filter {
namespace log_writer {
class LogWriterBase;
struct FileRotationResult;
}  // namespace log_writer

class AuditRuleRegistry;
class AuditUdf;
class AuditLogReader;

class AuditLogFilter {
 public:
  AuditLogFilter() = delete;
  AuditLogFilter(std::unique_ptr<AuditRuleRegistry> audit_rules_registry,
                 std::unique_ptr<AuditUdf> audit_udf,
                 std::unique_ptr<log_writer::LogWriterBase> log_writer,
                 std::unique_ptr<AuditLogReader> log_reader);

  /**
   * @brief Init plugin components.
   *
   * @return true in case of success, false otherwise
   */
  bool init() noexcept;

  /**
   * @brief De-init plugin components.
   */
  void deinit() noexcept;

  /**
   * @brief Process audit event.
   *
   * @param event_class Event class
   * @param event Event info
   * @return Event processing status, 0 in case of success or non-zero code
   *         otherwise
   */
  int notify_event(audit_event_class_t event_class, const void *event);

  /**
   * @brief Get UDFs handler instance.
   * @return UDF handler instance
   */
  AuditUdf *get_udf() noexcept;

  /**
   * @brief Get log reader instance.
   *
   * @return Log reader instance
   */
  AuditLogReader *get_log_reader() noexcept;

  /**
   * @brief Send startup audit event to log upon component initialization.
   */
  void send_audit_start_event() noexcept;

  /**
   * @brief Send shutdown audit event to log upon component de-initialization.
   */
  void send_audit_stop_event() noexcept;

 public:
  /**
   * @brief Handle filters flush request.
   *
   * @param error_message Out-parameter for a human-readable error
   * @return true in case filters reloaded successfully, false otherwise
   */
  bool on_audit_rule_flush_requested(std::string &error_message) noexcept;

  /**
   * @brief Mark the rule registry for lazy reload on the next audit event.
   *
   * Unlike on_audit_rule_flush_requested(), this does not open tables and
   * is safe to call from contexts that hold LOCK_plugin (e.g. sysvar update
   * callbacks).
   */
  void invalidate_audit_rules() noexcept;

  /**
   * @brief Handle log files pruning request.
   */
  void on_audit_log_prune_requested() noexcept;

  /**
   * @brief Handle log files rotation request.
   */
  void on_audit_log_rotate_requested(
      log_writer::FileRotationResult *result = nullptr) noexcept;

  bool set_encryption_password(const std::string &password);

  /**
   * @brief Handle encryption password pruning request.
   */
  void on_encryption_password_prune_requested() noexcept;

  /**
   * @brief Do the pruning that the system variables update callbacks asked
   *        for before there was an instance, once the INSTALL COMPONENT
   *        statement the current session executes has succeeded.
   *
   * The callbacks ask for it when the server applies a persisted value, as
   * they do on server start, or when another session sets a variable
   * meanwhile. The server may still reject the statement after it has
   * initialized the component, and unloads the component then: a SET list is
   * checked only after the components are loaded, and a component loaded
   * later by the same statement may fail. Does nothing when the component is
   * not being installed by a statement, as on server start.
   */
  void prune_after_install() noexcept;

  /**
   * @brief Handle the start of a log rotation, before the current log is
   *        renamed.
   */
  void on_audit_log_rotation_started() noexcept;

  /**
   * @brief Handle successful log rotation event.
   */
  void on_audit_log_rotated() noexcept;

  /**
   * @brief Handle removal of rotated log files by pruning.
   */
  void on_audit_log_pruned() noexcept;

 private:
  void get_connection_attrs(MYSQL_THD thd, AuditRecordVariant &audit_record);

  /**
   * @brief Get user and host name from connection THD instance
   *
   * @param ctx Security context handle
   * @param user_name Returned user name
   * @param user_host Returned host name
   * @return true in case user and host name are fetched successfully,
   *         false otherwise
   */
  bool get_connection_user(Security_context_handle &ctx, std::string &user_name,
                           std::string &user_host) noexcept;

  /**
   * @brief Retrieves a named option from a security context.
   *
   * This function queries the security context for a specific option (e.g.,
   * "user", "host", "ip") and returns its value as a std::string. If the option
   * is missing or cannot be retrieved, the function returns false.
   *
   * @param ctx   Security context handle from which to read the option.
   * @param name  Name of the option to retrieve (e.g., "user", "host").
   * @param value Output string that receives the option value on success.
   *
   * @return true on success, false if the option cannot be retrieved.
   */
  bool get_security_context_option(Security_context_handle &ctx,
                                   const std::string &name,
                                   std::string &value) noexcept;

  /**
   * @brief Retrieves the SQL text associated with a THD.
   *
   * This function accesses the "sql_text" THD attribute and returns the query
   * text as a std::string. Failed capture is distinct from an empty query.
   *
   * @param thd Thread handle (THD) from which to extract SQL text.
   *
   * @return SQL text string, or std::nullopt on failure.
   */
  std::optional<std::string> get_sql_text(MYSQL_THD thd);
  std::string get_query_charset(MYSQL_THD thd);

  /**
   * @brief Populates extended audit information for a record.
   *
   * This function extracts relevant information from the thread handle (THD)
   * and security context and populates the `extended_info` fields of an
   * audit record. Required attributes include user, host, and IP.
   *
   * @param thd    Thread handle associated with the audit event.
   * @param sctx   Security context associated with the thread.
   * @param record Audit record to be populated.
   *
   * @return true on success, false if required information cannot be retrieved.
   */
  bool set_extended_info(MYSQL_THD thd, Security_context_handle sctx,
                         AuditRecordTableAccess &record);
  bool set_extended_info(MYSQL_THD thd, Security_context_handle sctx,
                         AuditRecordQuery &record);
  bool set_extended_info(MYSQL_THD thd, Security_context_handle sctx,
                         AuditRecordMessage &record);
  bool set_extended_info(MYSQL_THD thd, Security_context_handle sctx,
                         AuditRecordGeneral &record);

  /**
   * @brief Check if user has AUDIT_ABORT_EXEMPT privilege assigned
   *
   * @param ctx Security context handle
   * @return true in case user has AUDIT_ABORT_EXEMPT privilege,
   *         false otherwise
   */
  bool check_abort_exempt_privilege(Security_context_handle &ctx) noexcept;

  /**
   * @brief Get user's security context handle
   *
   * @param thd Server thread instance
   * @param ctx Security context handle
   * @return true in case of success, false otherwise
   */
  bool get_security_context(MYSQL_THD thd,
                            Security_context_handle *ctx) noexcept;

 private:
  /**
   * @brief Prune as prune_after_install() asked, if the event is the
   *        successful end of that INSTALL COMPONENT statement.
   *
   * @param event Query event info
   */
  void handle_install_end(
      const mysql_event_tracking_query_data *event) noexcept;

  /**
   * @brief Release the services acquired by init().
   */
  void release_services() noexcept;

  std::unique_ptr<AuditRuleRegistry> m_audit_rules_registry;
  std::unique_ptr<AuditUdf> m_audit_udf;
  std::unique_ptr<log_writer::LogWriterBase> m_log_writer;
  std::unique_ptr<AuditLogReader> m_log_reader;
  std::atomic_bool m_is_active;

  static constexpr uint64_t kNoInstallConnection =
      std::numeric_limits<uint64_t>::max();
  // The session installing the component, until its statement ends
  std::atomic<uint64_t> m_install_connection_id{kNoInstallConnection};

  SERVICE_TYPE(mysql_thd_security_context) * m_security_context_srv{nullptr};
  SERVICE_TYPE(mysql_security_context_options) * m_security_context_opts_srv{
                                                     nullptr};
  SERVICE_TYPE(global_grants_check) * m_grants_check_srv{nullptr};
};

/**
 * @brief Get audit log filter plugin instance.
 *
 * @return Audit log filter plugin instance
 */
AuditLogFilter *get_audit_log_filter_instance() noexcept;

}  // namespace audit_log_filter

#endif  // AUDIT_LOG_FILTER_H_INCLUDED
