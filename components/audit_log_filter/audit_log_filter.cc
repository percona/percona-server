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

#include "components/audit_log_filter/audit_log_filter.h"
#include "components/audit_log_filter/audit_action.h"
#include "components/audit_log_filter/audit_filter.h"
#include "components/audit_log_filter/audit_keyring.h"
#include "components/audit_log_filter/audit_log_reader.h"
#include "components/audit_log_filter/audit_psi_info.h"
#include "components/audit_log_filter/audit_rule_registry.h"
#include "components/audit_log_filter/audit_udf.h"
#include "components/audit_log_filter/log_record_formatter.h"
#include "components/audit_log_filter/log_writer.h"
#include "components/audit_log_filter/log_writer/file_handle.h"
#include "components/audit_log_filter/query_output.h"
#include "components/audit_log_filter/sys_vars.h"

#include <mysql/components/component_implementation.h>
#include <mysql/components/service_implementation.h>

#include <mysql/components/services/bits/mysql_thd_attributes_bits.h>
#include <mysql/components/services/defs/event_tracking_query_defs.h>
#include <mysql/components/services/mysql_connection_attributes_iterator.h>
#ifndef NDEBUG
#include <mysql/components/services/mysql_debug_sync_service.h>
#endif
#include <mysql/components/services/mysql_thd_attributes.h>

#include <mysql/components/services/event_tracking_authentication_service.h>
#include <mysql/components/services/event_tracking_command_service.h>
#include <mysql/components/services/event_tracking_connection_service.h>
#include <mysql/components/services/event_tracking_general_service.h>
#include <mysql/components/services/event_tracking_global_variable_service.h>
#include <mysql/components/services/event_tracking_lifecycle_service.h>
#include <mysql/components/services/event_tracking_message_service.h>
#include <mysql/components/services/event_tracking_parse_service.h>
#include <mysql/components/services/event_tracking_query_service.h>
#include <mysql/components/services/event_tracking_stored_program_service.h>
#include <mysql/components/services/event_tracking_table_access_service.h>

#include "my_sqlcommand.h"
#include "sql/mysqld.h"
#include "sql/sql_class.h"

#include <scope_guard.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <variant>

#ifdef WIN32
#define PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define PLUGIN_EXPORT extern "C"
#endif

/** Dependencies */
REQUIRES_SERVICE_PLACEHOLDER(log_builtins);
REQUIRES_SERVICE_PLACEHOLDER(log_builtins_string);
REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_attributes);
REQUIRES_SERVICE_PLACEHOLDER(mysql_string_get_data_in_charset);
REQUIRES_SERVICE_PLACEHOLDER(mysql_string_factory);
REQUIRES_PSI_MEMORY_SERVICE_PLACEHOLDER;
#ifndef NDEBUG
REQUIRES_SERVICE_PLACEHOLDER(mysql_debug_sync_service);
#endif

SERVICE_TYPE(log_builtins) *log_bi = nullptr;
SERVICE_TYPE(log_builtins_string) *log_bs = nullptr;

namespace audit_log_filter {
namespace {

/*
  Deliberately a raw pointer, and deliberately not destroyed when the server
  goes down without unloading the component.

  If the server terminates early - on an invalid --authentication-policy, say -
  it never calls audit_log_filter_deinit(), so anything with a non-trivial
  destructor here would be destroyed during static destruction instead.
  Destroying AuditLogFilter that late destroys its AuditUdf member, whose
  destructor calls AuditUdf::deinit() -> SysVars::get_comp_registry_srv(), and
  the comp_registry_srv static that returns may already have been destroyed
  itself: that aborts a debug build on the assertion inside
  get_comp_registry_srv() and is undefined behaviour in a release one
  (PS-11273).

  Leaking the instance on that path is intentional - the process is on its way
  out - so please do not turn this back into a smart pointer.
*/
AuditLogFilter *audit_log_filter{nullptr};

class EventsConsumer {
 public:
  static mysql_service_status_t notify(
      const mysql_event_tracking_authentication_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_AUTHENTICATION_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_command_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_COMMAND_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_connection_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_CONNECTION_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_general_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_GENERAL_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_global_variable_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_GLOBAL_VARIABLE_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_startup_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_SERVER_STARTUP_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_shutdown_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_SERVER_SHUTDOWN_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_message_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_MESSAGE_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      mysql_event_tracking_parse_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_PARSE_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_query_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_QUERY_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_stored_program_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_STORED_PROGRAM_CLASS,
        static_cast<const void *>(event_data));
  }
  static mysql_service_status_t notify(
      const mysql_event_tracking_table_access_data *event_data) {
    return audit_log_filter->notify_event(
        audit_event_class_t::AUDIT_TABLE_ACCESS_CLASS,
        static_cast<const void *>(event_data));
  }
};

bool init_abort_exempt_privilege() {
  my_service<SERVICE_TYPE(dynamic_privilege_register)> reg_priv_srv(
      "dynamic_privilege_register", SysVars::get_comp_registry_srv());

  if (reg_priv_srv.is_valid() &&
      reg_priv_srv->register_privilege(STRING_WITH_LEN("AUDIT_ABORT_EXEMPT")) ==
          0) {
    return true;
  }

  return false;
}

void deinit_abort_exempt_privilege() {
  my_service<SERVICE_TYPE(dynamic_privilege_register)> reg_priv_srv(
      "dynamic_privilege_register", SysVars::get_comp_registry_srv());

  if (reg_priv_srv.is_valid()) {
    reg_priv_srv->unregister_privilege(STRING_WITH_LEN("AUDIT_ABORT_EXEMPT"));
  }
}

// The session which executes the statement with this SQL command, if the
// calling thread is one
MYSQL_THD get_thd_executing(enum_sql_command sql_command) noexcept {
  MYSQL_THD thd = nullptr;
  uint32_t sql_command_id = 0;

  if (mysql_service_mysql_current_thread_reader->get(&thd) == 0 &&
      thd != nullptr &&
      !mysql_service_mysql_thd_attributes->get(thd, "sql_command_id",
                                               &sql_command_id) &&
      sql_command_id == static_cast<uint32_t>(sql_command)) {
    return thd;
  }
  return nullptr;
}

mysql_service_status_t get_sql_command(MYSQL_THD thd,
                                       mysql_cstring_with_length &sql_command) {
  return !mysql_service_mysql_thd_attributes->get(
             thd, "percona_sql_command_9.6", &sql_command) ||
         !mysql_service_mysql_thd_attributes->get(thd, "sql_command",
                                                  &sql_command);
}

bool is_stored_program_statement(MYSQL_THD thd) {
  auto *server_thd = static_cast<THD *>(thd);
  return server_thd != nullptr && server_thd->sp_runtime_ctx != nullptr;
}

/**
 * @brief Check if the statement of a session has failed already.
 *
 * The server ignores an error returned for an event of a statement which
 * is in the error state, see event_tracking_dispatch_error() in
 * sql/sql_audit.cc.
 *
 * @param thd Session
 * @return true in case the diagnostics area of the session has an error,
 *         false otherwise
 */
bool is_statement_failed(MYSQL_THD thd) {
  uint16_t da_status = 0;
  return !mysql_service_mysql_thd_attributes->get(thd, "da_status",
                                                  &da_status) &&
         (da_status & (STATUS_DA_ERROR | STATUS_DA_FATAL_ERROR)) != 0;
}

/**
 * @brief Check if the server aborts an event when its consumer asks for it.
 *
 * The server ignores an error returned for the events below and only
 * writes a warning to the error log, see the users of
 * Ignore_event_tracking_error_handler and
 * Ignore_command_start_error_handler in sql/sql_audit.cc.
 *
 * @param event_class Event class
 * @param event_data Event info
 * @return true in case the event may be aborted, false otherwise
 */
bool is_abortable_event(const audit_event_class_t event_class,
                        const void *event_data) noexcept {
  switch (event_class) {
    case audit_event_class_t::AUDIT_AUTHENTICATION_CLASS:
      return false;
    case audit_event_class_t::AUDIT_GENERAL_CLASS: {
      const auto subclass =
          static_cast<const mysql_event_tracking_general_data *>(event_data)
              ->event_subclass;
      return (subclass &
              (EVENT_TRACKING_GENERAL_ERROR | EVENT_TRACKING_GENERAL_STATUS |
               EVENT_TRACKING_GENERAL_RESULT)) == 0;
    }
    case audit_event_class_t::AUDIT_CONNECTION_CLASS: {
      const auto subclass =
          static_cast<const mysql_event_tracking_connection_data *>(event_data)
              ->event_subclass;
      return (subclass & EVENT_TRACKING_CONNECTION_DISCONNECT) == 0;
    }
    case audit_event_class_t::AUDIT_COMMAND_CLASS: {
      const auto *data =
          static_cast<const mysql_event_tracking_command_data *>(event_data);

      if ((data->event_subclass & EVENT_TRACKING_COMMAND_START) == 0) {
        return false;
      }

      // Names of the commands which cannot be aborted when they start,
      // the ones for which
      // Ignore_command_start_error_handler::ignore_command() in
      // sql/sql_audit.cc returns true: COM_QUIT, COM_PING, COM_SLEEP,
      // COM_CONNECT, COM_DELAYED_INSERT, COM_TIME and COM_END ("Error")
      static constexpr std::array<std::string_view, 7> ignored_commands{
          "Quit",           "Ping", "Sleep", "Connect",
          "Delayed insert", "Time", "Error"};
      const std::string_view command{data->command.str, data->command.length};

      return std::find(ignored_commands.cbegin(), ignored_commands.cend(),
                       command) == ignored_commands.cend();
    }
    default:
      return true;
  }
}

}  // namespace

AuditLogFilter *get_audit_log_filter_instance() noexcept {
  return audit_log_filter;
}

/*
 * Audit UDF functions
 */

#define DECLARE_AUDIT_UDF_INIT(NAME)                                      \
  PLUGIN_EXPORT                                                           \
  bool NAME##_udf_init(UDF_INIT *initid, UDF_ARGS *args, char *message) { \
    if (audit_log_filter == nullptr) {                                    \
      std::strcpy(message, "Audit log filter is unavailable");            \
      return true;                                                        \
    }                                                                     \
    audit_log_filter::AuditUdf::udf_call_started();                       \
    if (audit_log_filter::AuditUdf::NAME##_udf_init(                      \
            audit_log_filter->get_udf(), initid, args, message)) {        \
      audit_log_filter::AuditUdf::udf_call_ended();                       \
      return true;                                                        \
    }                                                                     \
    return false;                                                         \
  }

#define DECLARE_AUDIT_UDF_STR_FUNC(NAME)                                       \
  PLUGIN_EXPORT                                                                \
  char *NAME##_udf(UDF_INIT *initid, UDF_ARGS *args, char *result,             \
                   unsigned long *length, unsigned char *is_null,              \
                   unsigned char *error) {                                     \
    if (audit_log_filter == nullptr) {                                         \
      *error = 1;                                                              \
      return nullptr;                                                          \
    }                                                                          \
    return audit_log_filter::AuditUdf::NAME##_udf(audit_log_filter->get_udf(), \
                                                  initid, args, result,        \
                                                  length, is_null, error);     \
  }

#define DECLARE_AUDIT_UDF_INT_FUNC(NAME)                               \
  PLUGIN_EXPORT                                                        \
  long long NAME##_udf(UDF_INIT *initid, UDF_ARGS *args,               \
                       unsigned char *is_null, unsigned char *error) { \
    if (audit_log_filter == nullptr) {                                 \
      *error = 1;                                                      \
      return 0;                                                        \
    }                                                                  \
    return audit_log_filter::AuditUdf::NAME##_udf(                     \
        audit_log_filter->get_udf(), initid, args, is_null, error);    \
  }

#define DECLARE_AUDIT_UDF_DEINIT(NAME)                     \
  PLUGIN_EXPORT                                            \
  void NAME##_udf_deinit(UDF_INIT *initid) {               \
    audit_log_filter::AuditUdf::NAME##_udf_deinit(initid); \
    audit_log_filter::AuditUdf::udf_call_ended();          \
  }

#define DECLARE_AUDIT_STR_UDF(NAME) \
  DECLARE_AUDIT_UDF_INIT(NAME)      \
  DECLARE_AUDIT_UDF_STR_FUNC(NAME)  \
  DECLARE_AUDIT_UDF_DEINIT(NAME)

#define DECLARE_AUDIT_INT_UDF(NAME) \
  DECLARE_AUDIT_UDF_INIT(NAME)      \
  DECLARE_AUDIT_UDF_INT_FUNC(NAME)  \
  DECLARE_AUDIT_UDF_DEINIT(NAME)

DECLARE_AUDIT_STR_UDF(audit_log_filter_set_filter)
DECLARE_AUDIT_STR_UDF(audit_log_filter_remove_filter)
DECLARE_AUDIT_STR_UDF(audit_log_filter_set_user)
DECLARE_AUDIT_STR_UDF(audit_log_filter_remove_user)
DECLARE_AUDIT_STR_UDF(audit_log_filter_flush)
DECLARE_AUDIT_STR_UDF(audit_log_read)
DECLARE_AUDIT_STR_UDF(audit_log_read_bookmark)
DECLARE_AUDIT_STR_UDF(audit_log_rotate)
DECLARE_AUDIT_STR_UDF(audit_log_encryption_password_get)
DECLARE_AUDIT_STR_UDF(audit_log_encryption_password_set)
DECLARE_AUDIT_INT_UDF(audit_log_session_filter_id)

#define DECLARE_AUDIT_STR_UDF_INFO(NAME)                          \
  UdfFuncInfo {                                                   \
#NAME, STRING_RESULT, &NAME##_udf, nullptr, &NAME##_udf_init, \
        &NAME##_udf_deinit                                        \
  }
#define DECLARE_AUDIT_INT_UDF_INFO(NAME)                       \
  UdfFuncInfo {                                                \
#NAME, INT_RESULT, nullptr, &NAME##_udf, &NAME##_udf_init, \
        &NAME##_udf_deinit                                     \
  }

static std::array udfs_list{
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_filter_set_filter),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_filter_remove_filter),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_filter_set_user),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_filter_remove_user),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_filter_flush),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_read),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_read_bookmark),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_rotate),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_encryption_password_get),
    DECLARE_AUDIT_STR_UDF_INFO(audit_log_encryption_password_set),
    DECLARE_AUDIT_INT_UDF_INFO(audit_log_session_filter_id)};

/**
 * @brief Initialize the component at server start or component installation.
 *
 * @return Initialization status, 0 in case of success or non zero
 *         code otherwise
 */
mysql_service_status_t audit_log_filter_init() try {
  const auto [instruments, count] = get_memory_instruments();
  mysql_service_psi_memory_v2->register_memory(AUDIT_LOG_FILTER_PSI_CATEGORY,
                                               instruments, count);

  log_bi = mysql_service_log_builtins;
  log_bs = mysql_service_log_builtins_string;

  const auto *comp_registry_srv = SysVars::acquire_comp_registry_srv();

  auto comp_scope_guard = create_scope_guard([&] {
    if (comp_registry_srv != nullptr) {
      SysVars::deinit();
      SysVars::release_comp_registry_srv();
    }
  });

  LogComponentErr(INFORMATION_LEVEL, ER_AUDIT_INIT_STARTED);

  if (!SysVars::init() || !SysVars::validate()) {
    return 1;
  }

  auto is_keyring_initialized = audit_keyring::check_keyring_initialized();

  if (is_keyring_initialized &&
      !audit_keyring::check_generate_initial_encryption_options()) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_ENCRYPTION_PASSWORD_FAILURE);
    return 1;
  }

  SysVars::set_log_encryption_enabled(is_keyring_initialized &&
                                      SysVars::get_encryption_type() !=
                                          AuditLogEncryptionType::None);

  auto audit_udf = std::make_unique<AuditUdf>();

  if (audit_udf == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_UDF_CREATE_FAILURE);
    return 1;
  }

  if (!audit_udf->init(udfs_list.begin(), udfs_list.end())) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_UDF_INIT_FAILURE);
    return 1;
  }

  auto audit_rule_registry = std::make_unique<AuditRuleRegistry>();

  if (audit_rule_registry == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_FILTERS_INIT_FAILURE);
    return 1;
  }

  auto formatter = get_log_record_formatter(SysVars::get_format_type());

  if (formatter == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_FORMATTER_INIT_FAILURE);
    return 1;
  }

  auto log_writer = get_log_writer(std::move(formatter));

  if (log_writer == nullptr || !log_writer->init()) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_WRITER_INIT_FAILURE);
    return 1;
  }

  if (!log_writer->open()) {
    char errbuf[MYSYS_STRERROR_SIZE];
    my_strerror(errbuf, sizeof(errbuf), errno);
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_WRITER_OPEN_FAILURE, errbuf);
    return 1;
  }

  auto log_reader = std::make_unique<AuditLogReader>(*log_writer);

  if (log_reader == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_READER_INIT_FAILURE);
    return 1;
  }

  log_reader->reset();

  auto local_audit_log_filter = std::make_unique<AuditLogFilter>(
      std::move(audit_rule_registry), std::move(audit_udf),
      std::move(log_writer), std::move(log_reader));

  if (!local_audit_log_filter->init()) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_FAILURE);
    return 1;
  }

  // The server may know the privilege already, from the grants it has read
  // at startup, and registering it again does not tell, so a failed
  // initialization could not put it back as it was. Register it when
  // nothing else can fail.
  if (!init_abort_exempt_privilege()) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_PRIV_FAILURE);
    local_audit_log_filter->deinit();
    return 1;
  }

  if (SysVars::get_log_disabled()) {
    LogComponentErr(WARNING_LEVEL, ER_AUDIT_INIT_DISABLED_WARN);
  } else {
    local_audit_log_filter->send_audit_start_event();
  }

  // Disarm the scope guard only after all potentially-throwing operations
  // succeeded, so that SysVars cleanup still runs on exception.
  comp_registry_srv = nullptr;
  // deinit() clears the pointer, so there should be nothing here. Delete
  // rather than overwrite, so that initializing twice cannot leak.
  delete audit_log_filter;
  audit_log_filter = local_audit_log_filter.release();

  // On INSTALL COMPONENT the persisted values are applied before there is an
  // instance, so the sys var update callbacks could not prune. Do what they
  // asked for with the values in effect, but only once the statement has
  // succeeded. On server start the persisted values are applied only later,
  // and the update callbacks prune then.
  audit_log_filter->prune_after_install();
  return 0;
} catch (const std::exception &e) {
  LogComponentErr(ERROR_LEVEL, ER_AUDIT_INIT_EXCEPTION, e.what());
  return 1;
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Unknown exception in audit_log_filter_init");
  return 1;
}

/**
 * @brief Terminate the component at server shutdown or component
 *        deinstallation.
 *
 * @return Plugin deinit status, 0 in case of success or non zero
 *         code otherwise
 */
mysql_service_status_t audit_log_filter_deinit() try {
  if (audit_log_filter == nullptr) {
    return 0;
  }

  // UNINSTALL COMPONENT keeps a component whose deinit fails, so the UDFs
  // stay while a statement uses one, and the statement can be repeated. When
  // INSTALL COMPONENT is rolled back or the server shuts down, the component
  // is unloaded anyway, so unregister what can be and tear down the rest.
  const bool is_uninstall =
      get_thd_executing(SQLCOM_UNINSTALL_COMPONENT) != nullptr;

  if (!audit_log_filter->get_udf()->deinit(is_uninstall)) {
    if (is_uninstall) return 1;
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Audit log filter UDFs which are in use stay registered");
  }

  audit_log_filter->send_audit_stop_event();
  audit_log_filter->deinit();

  deinit_abort_exempt_privilege();

  LogComponentErr(INFORMATION_LEVEL, ER_AUDIT_DEINIT_DONE);

  SysVars::deinit();
  SysVars::release_comp_registry_srv();

  delete audit_log_filter;
  audit_log_filter = nullptr;

  return 0;
} catch (const std::exception &e) {
  LogComponentErr(ERROR_LEVEL, ER_AUDIT_DEINIT_EXCEPTION, e.what());
  return 1;
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Unknown exception in audit_log_filter_deinit");
  return 1;
}

AuditLogFilter::AuditLogFilter(
    std::unique_ptr<AuditRuleRegistry> audit_rules_registry,
    std::unique_ptr<AuditUdf> audit_udf,
    std::unique_ptr<log_writer::LogWriterBase> log_writer,
    std::unique_ptr<AuditLogReader> log_reader)
    : m_audit_rules_registry{std::move(audit_rules_registry)},
      m_audit_udf{std::move(audit_udf)},
      m_log_writer{std::move(log_writer)},
      m_log_reader{std::move(log_reader)},
      m_is_active{true} {}

bool AuditLogFilter::init() noexcept {
  const auto *reg_srv = SysVars::get_comp_registry_srv();

  if (reg_srv->acquire(
          "mysql_thd_security_context",
          reinterpret_cast<my_h_service *>(
              const_cast<SERVICE_TYPE_NO_CONST(mysql_thd_security_context) **>(
                  &m_security_context_srv))) == 1 ||
      reg_srv->acquire("mysql_security_context_options",
                       reinterpret_cast<my_h_service *>(
                           const_cast<SERVICE_TYPE_NO_CONST(
                               mysql_security_context_options) **>(
                               &m_security_context_opts_srv))) == 1 ||
      reg_srv->acquire(
          "global_grants_check",
          reinterpret_cast<my_h_service *>(
              const_cast<SERVICE_TYPE_NO_CONST(global_grants_check) **>(
                  &m_grants_check_srv))) == 1 ||
      m_security_context_srv == nullptr ||
      m_security_context_opts_srv == nullptr || m_grants_check_srv == nullptr) {
    // deinit() is not called for an object which is not initialized
    release_services();
    return false;
  }

  return true;
}

void AuditLogFilter::release_services() noexcept {
  const auto *reg_srv = SysVars::get_comp_registry_srv();

  if (m_security_context_srv != nullptr) {
    reg_srv->release(reinterpret_cast<my_h_service>(
        const_cast<SERVICE_TYPE_NO_CONST(mysql_thd_security_context) *>(
            m_security_context_srv)));
    m_security_context_srv = nullptr;
  }
  if (m_security_context_opts_srv != nullptr) {
    reg_srv->release(reinterpret_cast<my_h_service>(
        const_cast<SERVICE_TYPE_NO_CONST(mysql_security_context_options) *>(
            m_security_context_opts_srv)));
    m_security_context_opts_srv = nullptr;
  }
  if (m_grants_check_srv != nullptr) {
    reg_srv->release(reinterpret_cast<my_h_service>(
        const_cast<SERVICE_TYPE_NO_CONST(global_grants_check) *>(
            m_grants_check_srv)));
    m_grants_check_srv = nullptr;
  }
}

void AuditLogFilter::deinit() noexcept {
  m_is_active = false;
  m_log_writer->close();
  release_services();
}

void AuditLogFilter::prune_after_install() noexcept {
  if (MYSQL_THD thd = get_thd_executing(SQLCOM_INSTALL_COMPONENT);
      thd != nullptr) {
    m_install_connection_id = thd->thread_id();
  }
}

void AuditLogFilter::handle_install_end(
    const mysql_event_tracking_query_data *event) noexcept {
  const auto install_connection_id = m_install_connection_id.load();

  // The statement is nested when a stored program executes it
  if (install_connection_id == kNoInstallConnection ||
      event->connection_id != install_connection_id ||
      (event->event_subclass != EVENT_TRACKING_QUERY_STATUS_END &&
       event->event_subclass != EVENT_TRACKING_QUERY_NESTED_STATUS_END)) {
    return;
  }

  static constexpr std::string_view install_command{"install_component"};

  if (event->sql_command != nullptr &&
      std::string_view{event->sql_command} == install_command) {
    m_install_connection_id = kNoInstallConnection;

    if (event->status == 0) {
      const auto pending = SysVars::take_pending_prune();

      if (pending.logs) {
        on_audit_log_prune_requested();
      }
      if (pending.passwords) {
        on_encryption_password_prune_requested();
      }
    }
  } else if (event->event_subclass == EVENT_TRACKING_QUERY_STATUS_END) {
    // Another top level statement: the end of the install was not seen
    m_install_connection_id = kNoInstallConnection;
  }
}

int AuditLogFilter::notify_event(audit_event_class_t event_class,
                                 const void *event_data) try {
  // Before any filtering: it does not depend on what is logged
  if (event_class == audit_event_class_t::AUDIT_QUERY_CLASS) {
    handle_install_end(
        static_cast<const mysql_event_tracking_query_data *>(event_data));
  }

  if (SysVars::get_log_disabled() || !m_is_active) {
    return 0;
  }

  if (event_class == audit_event_class_t::AUDIT_SERVER_STARTUP_CLASS ||
      event_class == audit_event_class_t::AUDIT_SERVER_SHUTDOWN_CLASS) {
    return 0;
  }

  MYSQL_THD thd = nullptr;
  if (mysql_service_mysql_current_thread_reader->get(&thd) == 1 ||
      thd == nullptr) {
    return 0;
  }

  SysVars::inc_events_total();

  Security_context_handle sctx{};
  std::string user_name;
  std::string user_host;

  if (!get_security_context(thd, &sctx) ||
      !get_connection_user(sctx, user_name, user_host)) {
    return 0;
  }

  bool must_resolve_rule = false;
  if (event_class == audit_event_class_t::AUDIT_CONNECTION_CLASS) {
    auto sc =
        static_cast<const mysql_event_tracking_connection_data *>(event_data)
            ->event_subclass;
    if (sc == EVENT_TRACKING_CONNECTION_CONNECT ||
        sc == EVENT_TRACKING_CONNECTION_CHANGE_USER) {
      must_resolve_rule = true;
    }
  }

  auto current_gen = SysVars::get_filter_rule_generation();
  auto current_detach_gen = SysVars::get_filter_rule_detach_generation();
  auto current_removed_gen = SysVars::get_removed_filter_generation();
  auto *rule_cache = SysVars::get_session_filter_rule(thd);
  const bool can_cache_miss = must_resolve_rule || rule_cache != nullptr;

  // A connect or change user event attaches the session to an account. A
  // change of the user keeps the THD and its rule cache, and the new account
  // may use the same filter. Drop the replacement rule activated for the
  // previous account before the event is processed, the event itself may
  // activate the replacement rule for the new account.
  if (must_resolve_rule && rule_cache != nullptr) {
    rule_cache->replacement_rule = nullptr;
  }

  std::shared_ptr<AuditRule> filter_rule;
  bool detach_session = rule_cache != nullptr &&
                        rule_cache->detach_generation != current_detach_gen;

  if (!detach_session && rule_cache != nullptr &&
      rule_cache->removed_filter_generation != current_removed_gen) {
    if (rule_cache->rule != nullptr &&
        SysVars::is_removed_filter_id(rule_cache->rule->get_filter_id(),
                                      rule_cache->removed_filter_generation)) {
      detach_session = true;
    } else {
      rule_cache->removed_filter_generation = current_removed_gen;
    }
  }

  if (detach_session && !must_resolve_rule) {
    SysVars::set_session_filter_id(thd, 0);
    SysVars::set_session_filter_rule(thd, current_gen, current_detach_gen,
                                     current_removed_gen, nullptr);
    return 0;
  }

  if (!detach_session && !must_resolve_rule && rule_cache != nullptr &&
      rule_cache->generation == current_gen &&
      rule_cache->detach_generation == current_detach_gen &&
      rule_cache->removed_filter_generation == current_removed_gen) {
    filter_rule = rule_cache->rule;
    if (filter_rule == nullptr) {
      return 0;
    }
  } else {
    const bool first_lookup = must_resolve_rule || rule_cache == nullptr;
    bool snapshot_current;
    auto resolve = [&]() -> bool {
      std::string rule_name;
      filter_rule = m_audit_rules_registry->resolve_rule_for_user(
          user_name, user_host, &rule_name, &snapshot_current, first_lookup);

      if (filter_rule == nullptr) {
        if (rule_name.empty()) {
          return false;
        }
        LogComponentErr(ERROR_LEVEL, ER_AUDIT_FILTER_RULE_NOT_FOUND,
                        rule_name.c_str());
        return false;
      }

      return true;
    };

    auto before_load_ver = must_resolve_rule
                               ? m_audit_rules_registry->load_version()
                               : uint64_t{0};

    bool resolved = resolve();

    bool may_cache = true;
    if (must_resolve_rule) {
      // Read is_reload_in_progress BEFORE load_version so that the
      // acquire on the loads_in_progress counter establishes a
      // happens-before with the UDF thread's release-store of
      // load_version.  If we observe "not in progress", the subsequent
      // version read is guaranteed to reflect any completed reload.
      bool reload_pending = m_audit_rules_registry->is_reload_in_progress();
      auto after_load_ver = m_audit_rules_registry->load_version();

      if (after_load_ver != before_load_ver) {
        current_gen = SysVars::get_filter_rule_generation();
        resolved = resolve();
        reload_pending = m_audit_rules_registry->is_reload_in_progress();
      }

      if (reload_pending) may_cache = false;
    }

    // A transient failure can leave a prior snapshot usable until the retry.
    may_cache = may_cache && snapshot_current;

    if (!resolved) {
      SysVars::set_session_filter_id(thd, 0);
      if (!may_cache) {
        // Invalidate any prior cache (relevant for CHANGE_USER on an
        // existing session).  Store ~current_gen as a deliberate
        // generation mismatch: the cache fast path only hits when the
        // cached generation equals current_gen, so using the bitwise
        // complement forces the next event to resolve again instead of
        // reusing a stale rule or transient miss while reload is still
        // in progress.
        SysVars::set_session_filter_rule(thd, ~current_gen, current_detach_gen,
                                         current_removed_gen, nullptr);
      } else if (can_cache_miss) {
        SysVars::set_session_filter_rule(thd, current_gen, current_detach_gen,
                                         current_removed_gen, nullptr);
      }
      return 0;
    }

    // A rule cached with ~current_gen was resolved while a reload was in
    // progress, the user is resolved again only to pick up a changed
    // mapping. Keep the cached rule, and the replacement rule an event
    // activated in it, when the user still maps to the same filter: a
    // reload only creates new rule objects for it. The rule parsing depends
    // on the event mode, and the rule may have been cached while the load
    // for a changed mode was deferred or failed. A rule parsed for another
    // mode is not the same filter.
    // The same filter id does not mean the same filter. A new filter gets
    // the highest id in use plus one, so the id of a removed filter can be
    // given to another filter, and the cached rule may be the removed one,
    // cached while audit_log_filter_remove_filter() reloaded the rules. The
    // name, the definition and the event mode are compared too.
    if (!detach_session && rule_cache != nullptr &&
        rule_cache->rule != nullptr && rule_cache->generation == ~current_gen &&
        rule_cache->rule->is_same_filter(*filter_rule)) {
      filter_rule = rule_cache->rule;
    }

    // While a reload is in progress, cache the rule with ~current_gen so
    // that the next event resolves the user again. The cached rule keeps
    // the replacement rule an event activates in it.
    rule_cache = SysVars::set_session_filter_rule(
        thd, may_cache ? current_gen : ~current_gen, current_detach_gen,
        current_removed_gen, filter_rule);
  }

  SysVars::set_session_filter_id(thd, filter_rule->get_filter_id());

  if (SysVars::get_event_mode_type() == AuditLogEventModeType::Reduced) {
    switch (event_class) {
      case audit_event_class_t::AUDIT_GLOBAL_VARIABLE_CLASS:
      case audit_event_class_t::AUDIT_COMMAND_CLASS:
      case audit_event_class_t::AUDIT_QUERY_CLASS:
      case audit_event_class_t::AUDIT_STORED_PROGRAM_CLASS:
      case audit_event_class_t::AUDIT_AUTHENTICATION_CLASS:
      case audit_event_class_t::AUDIT_PARSE_CLASS:
        return 0;
      case audit_event_class_t::AUDIT_GENERAL_CLASS: {
        auto sc =
            static_cast<const mysql_event_tracking_general_data *>(event_data)
                ->event_subclass;
        if (sc == EVENT_TRACKING_GENERAL_LOG ||
            sc == EVENT_TRACKING_GENERAL_ERROR ||
            sc == EVENT_TRACKING_GENERAL_RESULT)
          return 0;
        if (sc == EVENT_TRACKING_GENERAL_STATUS &&
            is_stored_program_statement(thd))
          return 0;
        break;
      }
      case audit_event_class_t::AUDIT_CONNECTION_CLASS: {
        auto sc = static_cast<const mysql_event_tracking_connection_data *>(
                      event_data)
                      ->event_subclass;
        if (sc == EVENT_TRACKING_CONNECTION_PRE_AUTHENTICATE) return 0;
        break;
      }
      default:
        break;
    }
  }

  // Get actual event info based on event class
  auto audit_record = get_audit_record(event_class, event_data);
  if (!audit_record.has_value()) {
    return 0;
  }
  auto &record = *audit_record;

  if (std::holds_alternative<AuditRecordUnknown>(record)) {
    LogComponentErr(WARNING_LEVEL, ER_AUDIT_UNSUPPORTED_EVENT_CLASS,
                    event_class);
    return 0;
  }

  // An exception during capture, filtering, output preparation or writing
  // loses the event. Skip and Block returns do not.
  try {
    if (auto rec = std::get_if<AuditRecordGeneral>(&record)) {
      set_extended_info(thd, sctx, *rec);

      if (SysVars::get_event_mode_type() == AuditLogEventModeType::Reduced &&
          rec->extended_info.command == "Quit") {
        return 0;
      }
    }

    if (auto rec = std::get_if<AuditRecordQuery>(&record)) {
      set_extended_info(thd, sctx, *rec);
    }

    if (auto rec = std::get_if<AuditRecordMessage>(&record)) {
      set_extended_info(thd, sctx, *rec);
    }

    if (auto rec = std::get_if<AuditRecordTableAccess>(&record)) {
      set_extended_info(thd, sctx, *rec);
    }

    if (auto rec = std::get_if<AuditRecordParse>(&record)) {
      // Do not fetch sql_text here: it can rewrite the not-yet-parsed LEX.
      rec->extended_info.query_charset = get_query_charset(thd);
    }

    // An event which satisfies an 'abort' condition is not aborted when
    // the server does not abort events of this kind, when its statement
    // has failed already or when the account is exempt. Such an event is
    // written to the log.
    const auto is_aborted = [&]() {
      return is_abortable_event(event_class, event_data) &&
             !is_statement_failed(thd) && !check_abort_exempt_privilege(sctx);
    };

    // Apply filtering rule. The replacement rule an event activates is kept
    // in the session's rule cache, the rule itself is shared by all sessions
    // using the filter. Without a cache entry for the rule, e.g. when the
    // cache entry cannot be allocated, the replacement does not persist.
    const AuditRule *uncached_replacement_rule = nullptr;
    const AuditRule *&replacement_rule =
        rule_cache != nullptr && rule_cache->rule == filter_rule
            ? rule_cache->replacement_rule
            : uncached_replacement_rule;
    AuditAction filter_result = AuditEventFilter::apply(
        filter_rule.get(), record, replacement_rule, std::cref(is_aborted));

    if (filter_result == AuditAction::Skip) {
      SysVars::inc_events_filtered();
      return 0;
    }

    if (filter_result == AuditAction::Block) {
      auto ev_name = std::visit(
          [](const auto &rec) -> std::string_view {
            return rec.event_class_name;
          },
          record);
      LogComponentErr(INFORMATION_LEVEL, ER_AUDIT_BLOCKED_EVENT, ev_name.data(),
                      event_class);
      /*
        Report the abort ourselves. Without this the server falls back to
        ER_AUDIT_API_ABORT with its generic "Aborted by Audit API ('%s';%d)"
        text (sql_audit.cc, mysql_audit_notify()), which it only emits when the
        handler left no error of its own. Keep that error number - it is what
        the audit API uses for an aborted event - and only give it the wording
        documented for an audit log filter abort. The blocked event class stays
        available in the error log through ER_AUDIT_BLOCKED_EVENT above.
      */
      my_printf_error(ER_AUDIT_API_ABORT,
                      "Statement was aborted by an audit log filter.", MYF(0));
      return 1;
    }

    if (event_class == audit_event_class_t::AUDIT_CONNECTION_CLASS) {
      get_connection_attrs(thd, record);
    }

    prepare_query_output(record);
    DBUG_EXECUTE_IF("audit_log_filter_query_output_not_ready", {
      std::visit([](auto &rec) { rec.extended_info.query_output.reset(); },
                 record);
    });
    if (!query_output_is_ready(record)) {
      throw std::runtime_error("Audit query output was not prepared");
    }
    if (!m_log_writer->write(record)) {
      SysVars::inc_events_lost();
      return 0;
    }
  } catch (...) {
    SysVars::inc_events_lost();
    throw;
  }
  SysVars::inc_events_written();

  return 0;
} catch (const std::exception &e) {
  LogComponentErr(ERROR_LEVEL, ER_AUDIT_NOTIFY_EVENT_EXCEPTION, e.what());
  return 0;
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Caught unknown exception in notify_event");
  return 0;
}

void AuditLogFilter::send_audit_start_event() noexcept try {
  auto event = internal_event_tracking_audit_data{
      INTERNAL_EVENT_TRACKING_AUDIT_AUDIT, static_cast<uint32>(::server_id), 0};

  MYSQL_THD thd = nullptr;
  if (mysql_service_mysql_current_thread_reader->get(&thd) == 0 &&
      thd != nullptr) {
    event.connection_id = static_cast<unsigned long>(thd->thread_id());
  }

  auto audit_record =
      get_audit_record(audit_event_class_t::AUDIT_INTERNAL_AUDIT_CLASS, &event);
  if (!audit_record.has_value()) {
    return;
  }

  Security_context_handle sctx{};
  if (thd != nullptr && m_security_context_srv != nullptr &&
      m_security_context_opts_srv != nullptr &&
      m_security_context_srv->get(thd, &sctx) == 0 && sctx != nullptr) {
    auto load_security_context_option = [this, &sctx](const char *name,
                                                      std::string &value) {
      MYSQL_LEX_CSTRING raw_value{"", 0};
      if (m_security_context_opts_srv->get(sctx, name, &raw_value) == 0 &&
          raw_value.str != nullptr && raw_value.length > 0) {
        value.assign(raw_value.str, raw_value.length);
      } else {
        value.clear();
      }
    };

    if (auto *record = std::get_if<AuditRecordAudit>(&*audit_record)) {
      load_security_context_option("user", record->extended_info.user);
      load_security_context_option("host", record->extended_info.host);
      load_security_context_option("ip", record->extended_info.ip);
      load_security_context_option("external_user",
                                   record->extended_info.external_user);
      load_security_context_option("proxy_user",
                                   record->extended_info.proxy_user);
    }
  }

  (void)m_log_writer->write(*audit_record);
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Caught exception in send_audit_start_event");
}

void AuditLogFilter::send_audit_stop_event() noexcept try {
  auto event =
      internal_event_tracking_audit_data{INTERNAL_EVENT_TRACKING_AUDIT_NOAUDIT,
                                         static_cast<uint32>(::server_id), 0};

  MYSQL_THD thd = nullptr;
  if (mysql_service_mysql_current_thread_reader->get(&thd) == 0 &&
      thd != nullptr) {
    event.connection_id = static_cast<unsigned long>(thd->thread_id());
  }

  auto audit_record =
      get_audit_record(audit_event_class_t::AUDIT_INTERNAL_AUDIT_CLASS, &event);
  if (!audit_record.has_value()) {
    return;
  }

  (void)m_log_writer->write(*audit_record);
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Caught exception in send_audit_stop_event");
}

bool AuditLogFilter::on_audit_rule_flush_requested(
    std::string &error_message) noexcept try {
  if (!m_is_active) {
    return false;
  }

  const bool is_flushed = m_audit_rules_registry->load(error_message);

  DBUG_EXECUTE_IF("audit_log_filter_rotate_after_audit_rules_flush",
                  { m_log_writer->rotate(nullptr); });

  return is_flushed;
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Caught exception in on_audit_rule_flush_requested");
  return false;
}

void AuditLogFilter::invalidate_audit_rules() noexcept {
  if (m_is_active) {
    m_audit_rules_registry->invalidate();
  }
}

void AuditLogFilter::on_audit_log_prune_requested() noexcept {
  if (m_is_active) {
    m_log_writer->prune();
  }
}

void AuditLogFilter::on_audit_log_rotate_requested(
    log_writer::FileRotationResult *result) noexcept {
  if (m_is_active) {
    m_log_writer->rotate(result);
    m_log_writer->prune();
  }
}

bool AuditLogFilter::set_encryption_password(const std::string &password) {
  // A file open uses the active ID for both the pathname and the cipher.
  // Keep the key stable from the start of the open until its header is written.
  auto lock = m_log_writer->lock_file_snapshot();
  return audit_keyring::set_encryption_options(password);
}

void AuditLogFilter::on_encryption_password_prune_requested() noexcept try {
  if (m_is_active && SysVars::get_password_history_keep_days() > 0 &&
      audit_keyring::check_keyring_initialized()) {
    auto lock = m_log_writer->lock_file_snapshot();
    std::vector<std::string> log_names;
    if (log_writer::FileHandle::get_encrypted_log_names(SysVars::get_file_dir(),
                                                        log_names)) {
      audit_keyring::prune_encryption_options(
          SysVars::get_password_history_keep_days(), log_names);
    }
  }
} catch (...) {
  LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                  "Caught exception in on_encryption_password_prune_requested");
}

void AuditLogFilter::on_audit_log_rotation_started() noexcept {
  if (m_is_active) {
    m_log_reader->reset_before_rotation();
  }
}

void AuditLogFilter::on_audit_log_rotated() noexcept {
  if (m_is_active) {
    m_log_reader->reset_after_rotation();
  }
}

void AuditLogFilter::on_audit_log_pruned() noexcept {
  if (m_is_active) {
    m_log_reader->reset();
  }
}

void AuditLogFilter::get_connection_attrs(MYSQL_THD thd,
                                          AuditRecordVariant &audit_record) {
  my_service<SERVICE_TYPE(mysql_connection_attributes_iterator)> attrs_service(
      "mysql_connection_attributes_iterator", SysVars::get_comp_registry_srv());

  if (!attrs_service.is_valid()) {
    return;
  }

  my_h_connection_attributes_iterator iterator = nullptr;
  MYSQL_LEX_CSTRING attr_name{nullptr, 0};
  MYSQL_LEX_CSTRING attr_value{nullptr, 0};
  const char *charset_string = nullptr;

  if (attrs_service->init(thd, &iterator) == 1) {
    return;
  }

  auto &info =
      std::visit([](auto &rec) -> ExtendedInfo & { return rec.extended_info; },
                 audit_record);

  info.attrs["connection_attributes"] = {};

  while (attrs_service->get(thd, &iterator, &attr_name.str, &attr_name.length,
                            &attr_value.str, &attr_value.length,
                            &charset_string) == 0) {
    info.attrs["connection_attributes"].emplace_back(
        std::string{attr_name.str, attr_name.length},
        std::string{attr_value.str, attr_value.length});
  }

  attrs_service->deinit(iterator);
}

bool AuditLogFilter::get_connection_user(Security_context_handle &ctx,
                                         std::string &user_name,
                                         std::string &user_host) noexcept try {
  MYSQL_LEX_CSTRING user{"", 0};
  MYSQL_LEX_CSTRING host{"", 0};

  if (m_security_context_opts_srv->get(ctx, "priv_user", &user) == 1) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Can not get user name from security context");
    return false;
  }

  if (m_security_context_opts_srv->get(ctx, "priv_host", &host) == 1) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Can not get user host from security context");
    return false;
  }

  if (user.length == 0) {
    user_name.clear();
  } else {
    user_name.assign(user.str, user.length);
  }
  if (host.length == 0) {
    user_host.clear();
  } else {
    user_host.assign(host.str, host.length);
  }

  return true;
} catch (...) {
  return false;
}

bool AuditLogFilter::check_abort_exempt_privilege(
    Security_context_handle &ctx) noexcept {
  bool has_system_user_grant =
      m_grants_check_srv->has_global_grant(ctx, STRING_WITH_LEN("SYSTEM_USER"));
  bool has_abort_exempt_grant = m_grants_check_srv->has_global_grant(
      ctx, STRING_WITH_LEN("AUDIT_ABORT_EXEMPT"));

  return has_system_user_grant && has_abort_exempt_grant;
}

bool AuditLogFilter::get_security_context(
    MYSQL_THD thd, Security_context_handle *ctx) noexcept {
  if (m_security_context_srv->get(thd, ctx) == 1) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Cannot get security context");
    return false;
  }

  return true;
}

bool AuditLogFilter::get_security_context_option(Security_context_handle &ctx,
                                                 const std::string &name,
                                                 std::string &value) noexcept
    try {
  MYSQL_LEX_CSTRING val{"", 0};
  // calls mysql_security_context_imp::get
  if (m_security_context_opts_srv->get(ctx, name.c_str(), &val) != 0) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_SECURITY_CONTEXT_FIELD_FAILURE,
                    name.c_str());
    return false;
  }

  if (val.length == 0 || val.str == nullptr) {
    value.clear();
  } else {
    value.assign(val.str, val.length);
  }

  return true;
} catch (...) {
  return false;
}

std::optional<std::string> AuditLogFilter::get_sql_text(MYSQL_THD thd) {
  if (!thd) return std::nullopt;
  DBUG_EXECUTE_IF("audit_log_filter_query_capture_bad_alloc",
                  throw std::bad_alloc(););

  my_h_string hstr = nullptr;
  const auto destroy = create_scope_guard([&] {
    if (hstr != nullptr) mysql_service_mysql_string_factory->destroy(hstr);
  });
  if (mysql_service_mysql_thd_attributes->get(thd, "sql_text", &hstr) ||
      hstr == nullptr) {
    return std::nullopt;
  }

  const char *raw_buffer = nullptr;
  size_t raw_length = 0;
  CHARSET_INFO_h raw_charset = nullptr;
  if (mysql_service_mysql_string_get_data_in_charset->get_data(
          hstr, &raw_buffer, &raw_length, &raw_charset) ||
      (raw_buffer == nullptr && raw_length != 0)) {
    return std::nullopt;
  }
  // Keep client-charset bytes for filtering (or the password-obfuscated SQL).
  // The output preparation step converts them; sql_text's binary tag is not
  // the source charset. Fetch query_charset AFTER this getter can rewrite SQL.
  return raw_length == 0 ? std::string() : std::string(raw_buffer, raw_length);
}

std::string AuditLogFilter::get_query_charset(MYSQL_THD thd) {
  DBUG_EXECUTE_IF("audit_log_filter_query_charset_bad_alloc",
                  throw std::bad_alloc(););
  mysql_cstring_with_length charset{};
  if (!thd ||
      mysql_service_mysql_thd_attributes->get(thd, "query_charset", &charset) ||
      charset.str == nullptr) {
    return {};
  }
  return {charset.str, charset.length};
}

bool AuditLogFilter::set_extended_info(MYSQL_THD thd,
                                       Security_context_handle sctx,
                                       AuditRecordGeneral &record) {
  if (!thd) return false;

  /** The mysql_event_tracking_general_data struct includes error_code,
      connection_id, user, host, and ip.
    Note that the user field is formatted as "root[root] @ localhost
    [127.0.0.1]", which is inconsistent with other event types. Therefore, we
    rely on user, host, and ip provided by the services. For
    AuditRecordGeneral we need to retrieve query, sql_command, command, user,
    host, ip, external_user, and proxy_user from the corresponding services. */
  auto &extra = record.extended_info;

  extra.query = get_sql_text(thd);
  extra.query_charset = get_query_charset(thd);

  mysql_cstring_with_length sql_command;
  if (get_sql_command(thd, sql_command)) {
    extra.sql_command = {sql_command.str, sql_command.length};
  }

  // required only for AuditRecordGeneral
  mysql_cstring_with_length command;
  if (!mysql_service_mysql_thd_attributes->get(thd, "command", &command)) {
    extra.command = {command.str, command.length};
  }

  if (!sctx) return false;

  get_security_context_option(sctx, "user", extra.user);
  get_security_context_option(sctx, "host", extra.host);
  get_security_context_option(sctx, "ip", extra.ip);
  get_security_context_option(sctx, "external_user", extra.external_user);
  get_security_context_option(sctx, "proxy_user", extra.proxy_user);

  return true;
}

bool AuditLogFilter::set_extended_info(MYSQL_THD, Security_context_handle sctx,
                                       AuditRecordQuery &record) {
  auto &extra = record.extended_info;
  if (record.event->query_charset != nullptr) {
    extra.query_charset = record.event->query_charset;
  }
  if (!sctx) return false;

  get_security_context_option(sctx, "user", extra.user);
  get_security_context_option(sctx, "host", extra.host);
  get_security_context_option(sctx, "ip", extra.ip);
  get_security_context_option(sctx, "external_user", extra.external_user);
  get_security_context_option(sctx, "proxy_user", extra.proxy_user);

  return true;
}

bool AuditLogFilter::set_extended_info(MYSQL_THD thd,
                                       Security_context_handle sctx,
                                       AuditRecordMessage &record) {
  if (!thd) return false;

  auto &extra = record.extended_info;

  mysql_cstring_with_length sql_command;
  if (get_sql_command(thd, sql_command)) {
    extra.sql_command = {sql_command.str, sql_command.length};
  }

  if (!sctx) return false;

  get_security_context_option(sctx, "user", extra.user);
  get_security_context_option(sctx, "host", extra.host);
  get_security_context_option(sctx, "ip", extra.ip);
  get_security_context_option(sctx, "external_user", extra.external_user);
  get_security_context_option(sctx, "proxy_user", extra.proxy_user);

  return true;
}

bool AuditLogFilter::set_extended_info(MYSQL_THD thd,
                                       Security_context_handle sctx,
                                       AuditRecordTableAccess &record) {
  if (!thd) return false;

  /** The mysql_event_tracking_table_access_data struct contains only
    connection_id, table_database, and table_name. To obtain the other fields
    for AuditRecordTableAccess — query, sql_command, user, host, ip,
    external_user, and proxy_user — we need to retrieve them from the
    corresponding services. */
  auto &extra = record.extended_info;

  extra.query = get_sql_text(thd);
  extra.query_charset = get_query_charset(thd);

  mysql_cstring_with_length sql_command;
  if (get_sql_command(thd, sql_command)) {
    extra.sql_command = {sql_command.str, sql_command.length};
  }

  // required only for AuditRecordTableAccess
  uint32_t sql_command_id = 0;
  if (!mysql_service_mysql_thd_attributes->get(thd, "sql_command_id",
                                               &sql_command_id)) {
    extra.sql_command_id = static_cast<enum_sql_command>(sql_command_id);
  }

  if (!sctx) return false;

  get_security_context_option(sctx, "user", extra.user);
  get_security_context_option(sctx, "host", extra.host);
  get_security_context_option(sctx, "ip", extra.ip);
  get_security_context_option(sctx, "external_user", extra.external_user);
  get_security_context_option(sctx, "proxy_user", extra.proxy_user);

  return true;
}

AuditUdf *AuditLogFilter::get_udf() noexcept { return m_audit_udf.get(); }

AuditLogReader *AuditLogFilter::get_log_reader() noexcept {
  return m_log_reader.get();
}

}  // namespace audit_log_filter

BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_authentication)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter, event_tracking_command)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_connection)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter, event_tracking_general)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_global_variable)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_lifecycle)
audit_log_filter::EventsConsumer::notify,
    audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter, event_tracking_message)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter, event_tracking_parse)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter, event_tracking_query)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_stored_program)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();
BEGIN_SERVICE_IMPLEMENTATION(component_audit_log_filter,
                             event_tracking_table_access)
audit_log_filter::EventsConsumer::notify END_SERVICE_IMPLEMENTATION();

BEGIN_COMPONENT_PROVIDES(component_audit_log_filter)
PROVIDES_SERVICE(component_audit_log_filter, event_tracking_authentication),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_command),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_connection),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_general),
    PROVIDES_SERVICE(component_audit_log_filter,
                     event_tracking_global_variable),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_lifecycle),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_message),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_parse),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_query),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_stored_program),
    PROVIDES_SERVICE(component_audit_log_filter, event_tracking_table_access),
    END_COMPONENT_PROVIDES();

BEGIN_COMPONENT_REQUIRES(component_audit_log_filter)
REQUIRES_SERVICE(registry), REQUIRES_SERVICE(log_builtins),
    REQUIRES_SERVICE(log_builtins_string),
    REQUIRES_SERVICE(mysql_thd_attributes),
    REQUIRES_SERVICE(mysql_current_thread_reader),
    REQUIRES_SERVICE(mysql_string_get_data_in_charset),
    REQUIRES_SERVICE(mysql_string_factory),
    REQUIRES_SERVICE_IMPLEMENTATION(psi_memory_v2, performance_schema),
#ifndef NDEBUG
    REQUIRES_SERVICE(mysql_debug_sync_service),
#endif
    END_COMPONENT_REQUIRES();

BEGIN_COMPONENT_METADATA(component_audit_log_filter)
METADATA("mysql.author", "Percona Corporation"),
    METADATA("mysql.license", "GPL"), END_COMPONENT_METADATA();

DECLARE_COMPONENT(component_audit_log_filter, "component_audit_log_filter")
audit_log_filter::audit_log_filter_init,
    audit_log_filter::audit_log_filter_deinit END_DECLARE_COMPONENT();

DECLARE_LIBRARY_COMPONENTS &COMPONENT_REF(component_audit_log_filter)
    END_DECLARE_LIBRARY_COMPONENTS
