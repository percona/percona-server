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

#define ALLOW_COMPONENT_INCLUDE  // for plugin.h
#include "components/audit_log_filter/audit_udf.h"
#include "components/audit_log_filter/audit_error_log.h"

#include "components/audit_log_filter/audit_encryption.h"
#include "components/audit_log_filter/audit_keyring.h"
#include "components/audit_log_filter/audit_log_filter.h"
#include "components/audit_log_filter/audit_log_reader.h"
#include "components/audit_log_filter/audit_psi_info.h"
#include "components/audit_log_filter/audit_rule_parser.h"
#include "components/audit_log_filter/audit_table/audit_log_filter.h"
#include "components/audit_log_filter/audit_table/audit_log_user.h"
#include "components/audit_log_filter/log_record_formatter/base.h"
#include "components/audit_log_filter/log_writer/file_handle.h"
#include "components/audit_log_filter/sys_vars.h"

#include "mysql/service_mysql_alloc.h"
#include "mysql_com.h"
#include "rapidjson/document.h"

#include <mysql/components/services/bits/my_err_bits.h>  // MYSQL_ERRMSG_SIZE
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/udf_registration.h>

#include <openssl/evp.h>

#include <boost/algorithm/string/trim.hpp>

#include <cassert>
#include <cstring>
#include <limits>
#include <regex>
#include <unordered_set>

namespace audit_log_filter {
namespace {

inline constexpr const size_t kKeyringIdLength = 766;
inline constexpr const size_t kKeyringPasswordLength = 766;

/*
  Maximum result lengths of the string functions, in characters. The server
  takes the length of the longest argument when a function does not set
  UDF_INIT::max_length, which is zero for a function without arguments.
*/

// A status message, a bookmark or a file name printed to the result buffer
inline constexpr const size_t kMessageResultLength = MYSQL_ERRMSG_SIZE - 1;

// A batch of events. This is the largest length the server takes from a
// function, and the maximum of audit_log_filter.read_buffer_size. A batch is
// longer only when a single record is: a record larger than the read buffer
// is returned whole.
inline constexpr const size_t kLogReadResultLength = MAX_BLOB_WIDTH;

// Encryption options as printed by EncryptionOptions::to_json_string(). A
// character of the password takes up to 6 characters there (\u00XX).
inline constexpr const size_t kEncryptionOptionsResultLength =
    sizeof(R"({"password":"","salt":"","iterations":})") - 1 +
    (6 * kKeyringPasswordLength) + (2 * PKCS5_SALT_LEN) +
    std::numeric_limits<int>::digits10 + 2;

const std::unordered_set<std::string> log_read_udf_allowed_args{
    "start", "timestamp", "id", "max_array_length"};

struct UserNameInfo {
  char username[audit_table::kAuditFieldLengthUsername + 1];
  char userhost[audit_table::kAuditFieldLengthUserhost + 1];
};

std::unique_ptr<UserNameInfo> check_parse_user_name_host(
    const std::string &user_name_host, char *message) {
  // user_name format is "user_name@host_name" or "%"
  auto max_username_len = audit_table::kAuditFieldLengthUsername +
                          audit_table::kAuditFieldLengthUserhost + 1;

  if (user_name_host.length() > max_username_len) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: user_name is too long, max length is %ld",
                  max_username_len);
    return nullptr;
  }

  const std::regex user_name_all_regex("^%$");
  const std::regex user_name_regex("(.*)@(.*)");
  const std::regex deprecated_account_name_characters_regex("[*|%]");
  const std::regex deprecated_host_name_characters_regex("[*|]");

  auto user_info_data = std::make_unique<UserNameInfo>();

  if (std::regex_match(user_name_host, user_name_all_regex)) {
    strncpy(user_info_data->username, user_name_host.c_str(),
            user_name_host.length() + 1);
    strncpy(user_info_data->userhost, user_name_host.c_str(),
            user_name_host.length() + 1);
  } else {
    std::smatch pieces_match;

    if (std::regex_match(user_name_host, pieces_match, user_name_regex)) {
      std::ssub_match user_name_match = pieces_match[1];
      std::ssub_match user_host_match = pieces_match[2];

      if (user_name_match.str().length() >
          audit_table::kAuditFieldLengthUsername) {
        std::snprintf(message, MYSQL_ERRMSG_SIZE,
                      "Wrong argument: user name part of user_name "
                      "is too long, max length is %ld",
                      audit_table::kAuditFieldLengthUsername);
        return nullptr;
      }

      if (user_host_match.str().length() >
          audit_table::kAuditFieldLengthUserhost) {
        std::snprintf(message, MYSQL_ERRMSG_SIZE,
                      "Wrong argument: user host part of user_name "
                      "is too long, max length is %ld",
                      audit_table::kAuditFieldLengthUserhost);
        return nullptr;
      }

      if (std::regex_search(user_name_match.str(),
                            deprecated_account_name_characters_regex)) {
        std::snprintf(message, MYSQL_ERRMSG_SIZE,
                      "Wrong argument: bad user name format");
        return nullptr;
      }

      if (std::regex_search(user_host_match.str(),
                            deprecated_host_name_characters_regex)) {
        std::snprintf(message, MYSQL_ERRMSG_SIZE,
                      "Wrong argument: bad host name format");
        return nullptr;
      }

      strncpy(user_info_data->username, user_name_match.str().c_str(),
              user_name_match.str().length() + 1);
      strncpy(user_info_data->userhost, user_host_match.str().c_str(),
              user_host_match.str().length() + 1);
    } else {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Wrong argument: wrong user_name format, it should be in "
                    "user_name@host_name format, or '%%' to represent the "
                    "default account");
      return nullptr;
    }
  }

  return user_info_data;
}

bool has_audit_admin_privilege(char *message) {
  const auto *reg_srv = SysVars::get_comp_registry_srv();

  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", reg_srv);
  my_service<SERVICE_TYPE(mysql_thd_security_context)> security_context_service(
      "mysql_thd_security_context", reg_srv);
  my_service<SERVICE_TYPE(global_grants_check)> grants_check_service(
      "global_grants_check", reg_srv);

  MYSQL_THD thd;
  Security_context_handle ctx;

  if (!security_context_service.is_valid() ||
      !grants_check_service.is_valid() || thd_reader_srv->get(&thd) ||
      security_context_service->get(thd, &ctx)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE, "ERROR: Internal error");
    return false;
  }

  if (!grants_check_service->has_global_grant(ctx,
                                              STRING_WITH_LEN("AUDIT_ADMIN"))) {
    my_error(ER_SPECIFIC_ACCESS_DENIED_ERROR, MYF(0), "AUDIT_ADMIN");
    return false;
  }

  return true;
}

bool check_timestamp_valid(std::string &timestamp_str) {
  boost::algorithm::trim(timestamp_str);

  if (timestamp_str.empty()) {
    return false;
  }

  const std::regex timestamp_full_regex(
      R"(^\d{4}\-\d{2}\-\d{2} \d{2}:\d{2}:\d{2}$)");
  if (std::regex_match(timestamp_str, timestamp_full_regex)) {
    return true;
  }

  const std::regex timestamp_no_time_regex(R"(^\d{4}\-\d{2}\-\d{2}$)");
  if (std::regex_match(timestamp_str, timestamp_no_time_regex)) {
    timestamp_str += " 00:00:00";
    return true;
  }

  return false;
}

bool reload_audit_rules_or_set_error(char *result,
                                     unsigned long *length) noexcept {
  std::string error_msg;
  if (get_audit_log_filter_instance()->on_audit_rule_flush_requested(
          error_msg)) {
    return true;
  }

  // Force the next lookup to retry loading the freshly committed table state.
  get_audit_log_filter_instance()->invalidate_audit_rules();

  if (!error_msg.empty()) {
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: %s", error_msg.c_str());
  } else {
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Could not reinitialize audit log filters");
  }

  *length = std::strlen(result);
  return false;
}

}  // namespace

AuditUdf::~AuditUdf() { deinit(); }

bool AuditUdf::init(UdfFuncInfo *begin, UdfFuncInfo *end) {
  my_service<SERVICE_TYPE(udf_registration)> udf_registration_srv(
      "udf_registration", SysVars::get_comp_registry_srv());

  for (UdfFuncInfo *it = begin; it != end; ++it) {
    assert(it->return_type == STRING_RESULT || it->return_type == INT_RESULT);

    if (udf_registration_srv->udf_register(
            it->udf_name, it->return_type,
            (it->return_type == STRING_RESULT)
                ? reinterpret_cast<Udf_func_any>(it->udf_str_func)
                : reinterpret_cast<Udf_func_any>(it->udf_int_func),
            it->init_func, it->deinit_func) == 1) {
      LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_REGISTER_FAILURE, it->udf_name);
      return false;
    }

    m_active_udf_names.emplace_back(it->udf_name);
  }

  return true;
}

void AuditUdf::deinit() noexcept {
  if (!m_active_udf_names.empty()) {
    int was_present = 0;
    my_service<SERVICE_TYPE(udf_registration)> udf_registration_srv(
        "udf_registration", SysVars::get_comp_registry_srv());

    for (const auto &name : m_active_udf_names) {
      udf_registration_srv->udf_unregister(name.c_str(), &was_present);
    }

    m_active_udf_names.clear();
  }
}

bool AuditUdf::audit_log_filter_set_filter_udf_init(AuditUdf *udf
                                                    [[maybe_unused]],
                                                    UDF_INIT *initid,
                                                    UDF_ARGS *udf_args,
                                                    char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 2) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: "
                  "audit_log_filter_set_filter(filter_name, definition)");
    return true;
  }

  if (udf_args->arg_type[0] != STRING_RESULT ||
      udf_args->arg_type[1] != STRING_RESULT) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument type: "
                  "audit_log_filter_set_filter(string, string)");
    return true;
  }

  if (udf_args->lengths[0] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  if (udf_args->lengths[1] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter definition");
    return true;
  }

  if (udf_args->lengths[0] > audit_table::kAuditFieldLengthFiltername) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: filter_name is too long, max length is %ld",
                  audit_table::kAuditFieldLengthFiltername);
    return true;
  }

  if (udf_args->lengths[1] > audit_table::kAuditFieldLengthFilter) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: definition is too long, max length is %ld",
                  audit_table::kAuditFieldLengthFilter);
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_filter UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;
  return false;
}

char *AuditUdf::audit_log_filter_set_filter_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid [[maybe_unused]],
    UDF_ARGS *udf_args, char *result, unsigned long *length,
    unsigned char *is_null, unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;
  auto rule = std::make_unique<AuditRule>(udf_args->args[0]);

  if (rule == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_INTERNAL_ERROR);
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Internal error");
    *length = std::strlen(result);
    return result;
  }

  if (!AuditRuleParser::parse(udf_args->args[1], rule.get())) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_BAD_DEFINITION,
                    udf_args->args[1]);
    if (rule->get_parse_error().empty()) {
      std::snprintf(result, MYSQL_ERRMSG_SIZE,
                    "ERROR: Incorrect rule definition");
    } else {
      std::snprintf(result, MYSQL_ERRMSG_SIZE,
                    "ERROR: Incorrect rule definition: %s",
                    rule->get_parse_error().c_str());
    }
    *length = std::strlen(result);
    return result;
  }

  audit_table::AuditLogFilter audit_log_filter{
      SysVars::get_config_database_name()};

  auto check_result = audit_log_filter.check_name_exists(udf_args->args[0]);

  if (check_result == audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_UNIQUE_CHECK_FAIL);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to check filtering rule name existence");
    *length = std::strlen(result);
    return result;
  }

  if (check_result == audit_table::TableResult::Found) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_NAME_EXISTS,
                    udf_args->args[0]);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Rule with this name already exists");
    *length = std::strlen(result);
    return result;
  }

  auto insert_result =
      audit_log_filter.insert_filter(udf_args->args[0], udf_args->args[1]);

  if (insert_result != audit_table::TableResult::Ok) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_FAILURE,
                    udf_args->args[0], udf_args->args[1]);
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Failed to insert rule");
    *length = std::strlen(result);
    return result;
  }

  std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_filter_set_filter_udf_deinit(UDF_INIT *) {}

// audit_log_filter_remove_filter(filter_name)
bool AuditUdf::audit_log_filter_remove_filter_udf_init(AuditUdf *udf
                                                       [[maybe_unused]],
                                                       UDF_INIT *initid,
                                                       UDF_ARGS *udf_args,
                                                       char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 1) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: "
                  "audit_log_filter_remove_filter(filter_name)");
    return true;
  }

  if (udf_args->arg_type[0] != STRING_RESULT) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument type: "
                  "audit_log_filter_remove_filter(string)");
    return true;
  }

  if (udf_args->lengths[0] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  if (udf_args->lengths[0] > audit_table::kAuditFieldLengthFiltername) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: filter_name is too long, max length is %ld",
                  audit_table::kAuditFieldLengthFiltername);
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_remove_filter UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;
  return false;
}

char *AuditUdf::audit_log_filter_remove_filter_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid [[maybe_unused]],
    UDF_ARGS *udf_args, char *result, unsigned long *length,
    unsigned char *is_null, unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  audit_table::AuditLogFilter audit_log_filter{
      SysVars::get_config_database_name()};
  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

  uint64_t removed_filter_id = 0;
  auto check_result =
      audit_log_filter.get_filter_id(udf_args->args[0], removed_filter_id);

  if (check_result == audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_FILTER_UDF_NAME_CHECK_FAIL);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to check filtering rule name existence");
    *length = std::strlen(result);
    return result;
  }

  if (check_result == audit_table::TableResult::NotFound) {
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
    *length = std::strlen(result);
    return result;
  }

  if (audit_log_user.delete_user_by_filter(udf_args->args[0]) ==
      audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_FILTER_UDF_REMOVE_USER_FAIL,
                    udf_args->args[0]);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to remove filter from users table");
    *length = std::strlen(result);
    return result;
  }

  if (audit_log_filter.delete_filter(udf_args->args[0]) ==
      audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_FILTER_UDF_REMOVE_FILTER_FAIL,
                    udf_args->args[0]);
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Failed to remove filter");
    *length = std::strlen(result);
    return result;
  }

  SysVars::mark_removed_filter_id(removed_filter_id);
  if (!reload_audit_rules_or_set_error(result, length)) {
    return result;
  }

  std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_filter_remove_filter_udf_deinit(UDF_INIT *) {}

// audit_log_filter_set_user(user_name, filter_name)
// user_name -> "user_name@host_name" or "%"
bool AuditUdf::audit_log_filter_set_user_udf_init(AuditUdf *udf
                                                  [[maybe_unused]],
                                                  UDF_INIT *initid,
                                                  UDF_ARGS *udf_args,
                                                  char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 2) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: "
                  "audit_log_filter_set_user(user_name, filter_name)");
    return true;
  }

  if (udf_args->arg_type[0] != STRING_RESULT ||
      udf_args->arg_type[1] != STRING_RESULT) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument type: "
                  "audit_log_filter_set_user(string, string)");
    return true;
  }

  if (udf_args->lengths[0] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty user name");
    return true;
  }

  if (udf_args->lengths[1] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  auto user_info_data = check_parse_user_name_host(udf_args->args[0], message);

  if (user_info_data == nullptr) {
    return true;
  }

  if (udf_args->lengths[1] > audit_table::kAuditFieldLengthFiltername) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: filter_name is too long, max length is %ld",
                  audit_table::kAuditFieldLengthFiltername);
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_user UDF");
    return true;
  }

  initid->ptr = reinterpret_cast<char *>(user_info_data.release());
  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_filter_set_user_udf(AuditUdf *udf [[maybe_unused]],
                                              UDF_INIT *initid,
                                              UDF_ARGS *udf_args, char *result,
                                              unsigned long *length,
                                              unsigned char *is_null,
                                              unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  audit_table::AuditLogFilter audit_log_filter{
      SysVars::get_config_database_name()};
  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

  std::string filter_name{udf_args->args[1]};

  auto filter_check_result = audit_log_filter.check_name_exists(filter_name);

  if (filter_check_result == audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_SET_USER_UDF_NAME_CHECK_FAIL);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to check filtering rule name existence");
    *length = std::strlen(result);
    return result;
  }

  if (filter_check_result == audit_table::TableResult::NotFound) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_SET_USER_UDF_UNKNOWN_NAME,
                    filter_name.c_str());
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Unknown filtering rule name '%s'",
                  filter_name.c_str());
    *length = std::strlen(result);
    return result;
  }

  auto *user_info_data = reinterpret_cast<UserNameInfo *>(initid->ptr);

  auto filter_set_result = audit_log_user.set_update_filter(
      user_info_data->username, user_info_data->userhost, filter_name);

  if (filter_set_result == audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_SET_USER_UDF_FAIL,
                    filter_name.c_str(), user_info_data->username,
                    user_info_data->userhost);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to set '%s' filtering rule for user '%s@%s'",
                  filter_name.c_str(), user_info_data->username,
                  user_info_data->userhost);
    *length = std::strlen(result);
    return result;
  }

  if (!reload_audit_rules_or_set_error(result, length)) {
    return result;
  }

  std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_filter_set_user_udf_deinit(UDF_INIT *initid) {
  if (initid != nullptr && initid->ptr != nullptr) {
    delete reinterpret_cast<UserNameInfo *>(initid->ptr);
  }
}

// audit_log_filter_remove_user(user_name)
// user_name -> "user_name@host_name" or "%"
bool AuditUdf::audit_log_filter_remove_user_udf_init(AuditUdf *udf
                                                     [[maybe_unused]],
                                                     UDF_INIT *initid,
                                                     UDF_ARGS *udf_args,
                                                     char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 1) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: "
                  "audit_log_filter_remove_user(user_name)");
    return true;
  }

  if (udf_args->arg_type[0] != STRING_RESULT) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument type: audit_log_filter_remove_user(string)");
    return true;
  }

  if (udf_args->lengths[0] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty user name");
    return true;
  }

  auto user_info_data = check_parse_user_name_host(udf_args->args[0], message);

  if (user_info_data == nullptr) {
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_remove_user UDF");
    return true;
  }

  initid->ptr = reinterpret_cast<char *>(user_info_data.release());
  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_filter_remove_user_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid,
    UDF_ARGS *udf_args [[maybe_unused]], char *result, unsigned long *length,
    unsigned char *is_null, unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

  auto *user_info_data = reinterpret_cast<UserNameInfo *>(initid->ptr);

  if (audit_log_user.delete_user_by_name_host(user_info_data->username,
                                              user_info_data->userhost) ==
      audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_USER_UDF_FAIL,
                    user_info_data->username, user_info_data->userhost);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to remove filter for user from users table");
    *length = std::strlen(result);
    return result;
  }

  if (!reload_audit_rules_or_set_error(result, length)) {
    return result;
  }

  std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_filter_remove_user_udf_deinit(UDF_INIT *initid) {
  if (initid != nullptr && initid->ptr != nullptr) {
    delete reinterpret_cast<UserNameInfo *>(initid->ptr);
  }
}

// audit_log_filter_flush()
bool AuditUdf::audit_log_filter_flush_udf_init(AuditUdf *udf [[maybe_unused]],
                                               UDF_INIT *initid,
                                               UDF_ARGS *udf_args,
                                               char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: audit_log_filter_flush()");
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_filter UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_filter_flush_udf(AuditUdf *udf [[maybe_unused]],
                                           UDF_INIT *initid [[maybe_unused]],
                                           UDF_ARGS *udf_args [[maybe_unused]],
                                           char *result, unsigned long *length,
                                           unsigned char *is_null,
                                           unsigned char *error) noexcept {
  std::string flush_error;
  if (get_audit_log_filter_instance()->on_audit_rule_flush_requested(
          flush_error)) {
    SysVars::bump_filter_rule_detach_generation();
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  } else if (!flush_error.empty()) {
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: %s", flush_error.c_str());
  } else {
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Could not reinitialize audit log filters");
  }

  *length = std::strlen(result);
  *is_null = 0;
  *error = 0;

  return result;
}

void AuditUdf::audit_log_filter_flush_udf_deinit(UDF_INIT *) {}

// audit_log_read([arg])
bool AuditUdf::audit_log_read_udf_init(AuditUdf *udf [[maybe_unused]],
                                       UDF_INIT *initid, UDF_ARGS *udf_args,
                                       char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (SysVars::get_format_type() != AuditLogFormatType::Json &&
      SysVars::get_format_type() != AuditLogFormatType::Jsonl) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Not supported for log formats other than JSON");
    return true;
  }

  if (udf_args->arg_count > 1) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: audit_log_read([arg])");
    return true;
  }

  if (udf_args->arg_count == 1 && udf_args->arg_type[0] != STRING_RESULT) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument type: audit_log_read(string)");
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_filter UDF");
    return true;
  }

  initid->max_length = kLogReadResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_read_udf(AuditUdf *udf [[maybe_unused]],
                                   UDF_INIT *initid, UDF_ARGS *udf_args,
                                   char *result, unsigned long *length,
                                   unsigned char *is_null,
                                   unsigned char *error) noexcept {
  /*
   * SELECT audit_log_read(audit_log_read_bookmark());
   * SELECT audit_log_read();
   * SELECT audit_log_read('null');
   *
   * audit_log_read() leads to error if:
   * - read sequence has not yet been initialized
   * - no more events left to be read, there was a null in prev result
   * - most recent read sequence has been closed
   */

  *is_null = 0;
  *error = 0;

  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", SysVars::get_comp_registry_srv());

  MYSQL_THD thd;

  if (thd_reader_srv->get(&thd)) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Internal error");
    *error = 1;
    return result;
  }

  auto *log_reader = get_audit_log_filter_instance()->get_log_reader();
  auto *reader_context = SysVars::get_log_reader_context(thd);
  auto reader_args = std::make_unique<AuditLogReaderArgs>();

  if (udf_args->arg_count == 1 && udf_args->args != nullptr &&
      udf_args->args[0] != nullptr) {
    // argument either JSON null or JSON hash
    rapidjson::Document json_doc;
    json_doc.Parse(udf_args->args[0]);

    if (json_doc.HasParseError()) {
      my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Bad JSON format");
      *error = 1;
      return result;
    }

    /*
      Only an object has members to validate. Testing for "not null" was not
      enough: GetObject() asserts on IsObject(), so any other JSON value -
      an array, a number, a string, a boolean - aborted a debug server and
      read a non-object as an object in a release one. Values which are
      neither an object nor null are rejected as a wrong argument below.
    */
    if (json_doc.IsObject()) {
      for (const auto &member : json_doc.GetObject()) {
        const auto *member_name = member.name.GetString();
        if (log_read_udf_allowed_args.count(member_name) == 0) {
          my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                   "Wrong JSON argument");
          *error = 1;
          return result;
        }
      }
    }

    if (json_doc.IsObject()) {
      bool has_start_tag = json_doc.HasMember("start") &&
                           json_doc["start"].IsObject() &&
                           json_doc["start"].HasMember("timestamp");
      bool has_timestamp_tag = json_doc.HasMember("timestamp");
      bool has_id_tag = json_doc.HasMember("id");

      /*
       * Starting position for reads defined ether by "start" tag or by a
       * bookmark consisting of a combination of "timestamp" and "id".
       * Only one of this two ways may be used at the same time.
       *
       * Initializing a new read sequence (via a "start" tag or a bookmark)
       * while one is already open is allowed: the open sequence is implicitly
       * closed and a fresh one is started, as documented by Oracle and as
       * upstream MySQL behaves.
       */
      if ((has_timestamp_tag != has_id_tag) ||
          (has_start_tag && has_timestamp_tag)) {
        my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                 "Wrong argument format");
        *error = 1;
        return result;
      }

      if (has_start_tag) {
        if (!json_doc["start"]["timestamp"].IsString()) {
          my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                   "Wrong JSON argument: start timestamp is not a string");
          *error = 1;
          return result;
        }

        reader_args->command = AuditLogReaderArgs::Command::ReadFromTimestamp;
        reader_args->timestamp = json_doc["start"]["timestamp"].GetString();
      } else if (has_timestamp_tag) {
        if (!json_doc["timestamp"].IsString() || !json_doc["id"].IsUint64()) {
          my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                   "Wrong JSON argument: bad bookmark format");
          *error = 1;
          return result;
        }

        reader_args->command = AuditLogReaderArgs::Command::ReadFromBookmark;
        reader_args->timestamp = json_doc["timestamp"].GetString();
        reader_args->id = json_doc["id"].GetUint64();
      }

      if ((has_start_tag || has_timestamp_tag) &&
          !check_timestamp_valid(reader_args->timestamp)) {
        my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                 "Wrong JSON argument, bad timestamp format");
        *error = 1;
        return result;
      }

      /*
       * "max_array_length" may be given at the top level or, for "start"
       * reads, nested inside the "start" object (PS-11186). A top-level value
       * takes precedence when both are present.
       */
      const rapidjson::Value *max_array_length_val = nullptr;
      if (json_doc.HasMember("max_array_length")) {
        max_array_length_val = &json_doc["max_array_length"];
      } else if (has_start_tag &&
                 json_doc["start"].HasMember("max_array_length")) {
        max_array_length_val = &json_doc["start"]["max_array_length"];
      }

      if (max_array_length_val != nullptr) {
        if (max_array_length_val->IsUint()) {
          reader_args->max_array_length = max_array_length_val->GetUint();
        } else {
          my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                   "Wrong JSON argument, bad max_array_length format");
          *error = 1;
          return result;
        }
      }
    } else if (json_doc.IsNull()) {
      reader_args->command = AuditLogReaderArgs::Command::CloseSeq;
    } else {
      my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Wrong argument format");
      *error = 1;
      return result;
    }
  } else if (reader_context == nullptr) {
    /*
      audit_log_read() without an argument and without an open read sequence:
      the sequence was never initialized, it has been closed, or it ended
      because a previous read returned null. The arguments are fine, so say
      what is actually wrong, as upstream does.
    */
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Reader not initialized.");
    *error = 1;
    return result;
  }

  if (udf_args->arg_count == 1) {
    if (reader_args->command == AuditLogReaderArgs::Command::CloseSeq) {
      if (reader_context != nullptr) {
        log_reader->close_reader_session(reader_context);
        SysVars::set_log_reader_context(thd, nullptr);
        delete reader_context;
      }

      std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
      *length = std::strlen(result);
      return result;
    }

    bool is_new_session_request = !reader_args->timestamp.empty();

    if (reader_context == nullptr && !is_new_session_request) {
      my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Wrong arguments list");
      *error = 1;
      return result;
    }

    if (is_new_session_request) {
      /*
       * A new read sequence implicitly closes an already-open one before
       * starting fresh from the requested position.
       */
      if (reader_context != nullptr) {
        log_reader->close_reader_session(reader_context);
        SysVars::set_log_reader_context(thd, nullptr);
        delete reader_context;
        reader_context = nullptr;
      }

      reader_context = log_reader->init_reader_session(thd, reader_args.get());

      if (reader_context == nullptr) {
        my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                 "Could not initialize reader session");
        *error = 1;
        return result;
      }

      SysVars::set_log_reader_context(thd, reader_context);
    }
  }

  reader_context->batch_reader_args = std::move(reader_args);

  if (!log_reader->read(reader_context)) {
    if (reader_context != nullptr) {
      log_reader->close_reader_session(reader_context);
      SysVars::set_log_reader_context(thd, nullptr);
      delete reader_context;
    }

    my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Could not read log");
    *error = 1;
    return result;
  }

  reader_context->batch_reader_args.reset(nullptr);

  initid->ptr = reader_context->audit_json_handler->get_result_buffer_ptr();
  *length = std::strlen(initid->ptr);

  if (*length == 0) {
    std::snprintf(initid->ptr, MYSQL_ERRMSG_SIZE, "[\nnull\n]");
    *length = std::strlen(initid->ptr);
  }

  return initid->ptr;
}

void AuditUdf::audit_log_read_udf_deinit(UDF_INIT *initid [[maybe_unused]]) {
  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", SysVars::get_comp_registry_srv());

  MYSQL_THD thd;

  if (!thd_reader_srv->get(&thd)) {
    auto *reader_context = SysVars::get_log_reader_context(thd);

    if (reader_context != nullptr && reader_context->is_session_end) {
      get_audit_log_filter_instance()->get_log_reader()->close_reader_session(
          reader_context);
      SysVars::set_log_reader_context(thd, nullptr);
      delete reader_context;
    }
  }
}

// audit_log_read_bookmark()
bool AuditUdf::audit_log_read_bookmark_udf_init(AuditUdf *udf [[maybe_unused]],
                                                UDF_INIT *initid,
                                                UDF_ARGS *udf_args,
                                                char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (SysVars::get_format_type() != AuditLogFormatType::Json &&
      SysVars::get_format_type() != AuditLogFormatType::Jsonl) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Not supported for log formats other than JSON");
    return true;
  }

  if (udf_args->arg_count != 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: audit_log_read_bookmark()");
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_filter UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_read_bookmark_udf(AuditUdf *udf [[maybe_unused]],
                                            UDF_INIT *initid [[maybe_unused]],
                                            UDF_ARGS *udf_args [[maybe_unused]],
                                            char *result, unsigned long *length,
                                            unsigned char *is_null,
                                            unsigned char *error) noexcept {
  auto bookmark = SysVars::get_log_bookmark();

  std::snprintf(result, MYSQL_ERRMSG_SIZE, R"({"timestamp": "%s", "id": %lu})",
                bookmark.timestamp.c_str(), bookmark.id);

  *length = std::strlen(result);
  *is_null = 0;
  *error = 0;

  return result;
}

void AuditUdf::audit_log_read_bookmark_udf_deinit(UDF_INIT *) {}

// audit_log_rotate()
bool AuditUdf::audit_log_rotate_udf_init(AuditUdf *udf [[maybe_unused]],
                                         UDF_INIT *initid, UDF_ARGS *udf_args,
                                         char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (udf_args->arg_count != 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: audit_log_rotate()");
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_filter_set_filter UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_rotate_udf(AuditUdf *udf [[maybe_unused]],
                                     UDF_INIT *initid [[maybe_unused]],
                                     UDF_ARGS *udf_args [[maybe_unused]],
                                     char *result, unsigned long *length,
                                     unsigned char *is_null,
                                     unsigned char *error) noexcept {
  log_writer::FileRotationResult rotation_result{};

  get_audit_log_filter_instance()->on_audit_log_rotate_requested(
      &rotation_result);

  if (rotation_result.error_code == 0) {
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "%s",
                  rotation_result.status_string.c_str());
  } else {
    char message[MYSQL_ERRMSG_SIZE];
    const char *reason = rotation_result.reason(message, sizeof(message));
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_UDF_FAIL, reason);
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Log rotation failed: '%s'",
                  reason);
  }

  *is_null = 0;
  *error = 0;
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_rotate_udf_deinit(UDF_INIT *) {}

bool AuditUdf::audit_log_encryption_password_get_udf_init(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid, UDF_ARGS *udf_args,
    char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (!audit_keyring::check_keyring_initialized()) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Keyring component not initialized");
    return true;
  }

  if (udf_args->arg_count > 1) {
    std::snprintf(
        message, MYSQL_ERRMSG_SIZE,
        "Wrong argument list: audit_log_encryption_password_get([keyring_id])");
    return true;
  }

  if (udf_args->arg_count == 1) {
    if (udf_args->arg_type[0] != STRING_RESULT) {
      std::snprintf(
          message, MYSQL_ERRMSG_SIZE,
          "Wrong argument type: audit_log_encryption_password_get(string)");
      return true;
    }

    if (udf_args->lengths[0] == 0) {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Wrong argument: empty keyring_id");
      return true;
    }

    if (udf_args->lengths[0] > kKeyringIdLength) {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Wrong argument: keyring_id is too long, max length is %ld",
                    kKeyringIdLength);
      return true;
    }
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_encryption_password_get UDF");
    return true;
  }

  initid->max_length = kEncryptionOptionsResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_encryption_password_get_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid, UDF_ARGS *udf_args,
    char *result, unsigned long *length, unsigned char *is_null,
    unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  // The function is called for every row of the result, release the buffer
  // of the previous row. The last one is released by the deinit function.
  my_free(initid->ptr);
  initid->ptr = nullptr;

  std::unique_ptr<encryption::EncryptionOptions> options;

  if (udf_args->arg_count == 1 && udf_args->args != nullptr &&
      udf_args->args[0] != nullptr) {
    options = audit_keyring::get_encryption_options(udf_args->args[0]);
  } else {
    options = audit_keyring::get_encryption_options();
  }

  if (options == nullptr || !options->check_valid()) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_get_udf",
             "Could not read options");
    *error = 1;
    return result;
  }

  const auto options_json_str = options->to_json_string();

  initid->ptr =
      static_cast<char *>(my_malloc(key_memory_audit_log_filter_password_buffer,
                                    options_json_str.length(), MY_ZEROFILL));

  if (initid->ptr == nullptr) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_get_udf",
             "Could not allocate result buffer");
    *error = 1;
    return result;
  }

  memcpy(initid->ptr, options_json_str.c_str(), options_json_str.length());
  *length = options_json_str.length();

  return initid->ptr;
}

void AuditUdf::audit_log_encryption_password_get_udf_deinit(UDF_INIT *initid) {
  if (initid != nullptr && initid->ptr != nullptr) {
    my_free(initid->ptr);
  }
}

bool AuditUdf::audit_log_encryption_password_set_udf_init(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid, UDF_ARGS *udf_args,
    char *message) noexcept {
  if (!has_audit_admin_privilege(message)) {
    return true;
  }

  if (!audit_keyring::check_keyring_initialized()) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Keyring component not initialized");
    return true;
  }

  if (udf_args->arg_count != 1) {
    std::snprintf(
        message, MYSQL_ERRMSG_SIZE,
        "Wrong argument list: audit_log_encryption_password_set(password)");
    return true;
  }

  if (udf_args->arg_type[0] != STRING_RESULT) {
    std::snprintf(
        message, MYSQL_ERRMSG_SIZE,
        "Wrong argument type: audit_log_encryption_password_set(string)");
    return true;
  }

  if (udf_args->lengths[0] == 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE, "Wrong argument: empty password");
    return true;
  }

  if (udf_args->lengths[0] > kKeyringPasswordLength) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: password is too long, max length is %ld",
                  kKeyringPasswordLength);
    return true;
  }

  if (!set_return_value_charset(initid) || !set_args_charset(udf_args)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Unable to set character set service for "
                  "audit_log_encryption_password_get UDF");
    return true;
  }

  initid->max_length = kMessageResultLength;
  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

char *AuditUdf::audit_log_encryption_password_set_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid [[maybe_unused]],
    UDF_ARGS *udf_args, char *result, unsigned long *length,
    unsigned char *is_null, unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  if (!get_audit_log_filter_instance()->set_encryption_password(
          udf_args->args[0])) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             "ERROR: Could not set password");
    *error = 1;
    return result;
  }

  log_writer::FileRotationResult rotation_result{};
  get_audit_log_filter_instance()->on_audit_log_rotate_requested(
      &rotation_result);
  get_audit_log_filter_instance()->on_encryption_password_prune_requested();

  if (rotation_result.error_code != 0) {
    // The password is stored and is used for the next log. When the
    // previous log could not be renamed, that log is open already, and a
    // later rotation renames the file left behind.
    char reason_buffer[MYSQL_ERRMSG_SIZE];
    const char *reason =
        rotation_result.reason(reason_buffer, sizeof(reason_buffer));
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_LOG_ROTATE_UDF_FAIL, reason);
    char message[MYSQL_ERRMSG_SIZE];
    std::snprintf(message, sizeof(message),
                  "ERROR: The password is set, but the log rotation failed: "
                  "'%s'",
                  reason);
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             message);
    *error = 1;
    return result;
  }

  std::snprintf(result, MYSQL_ERRMSG_SIZE, "OK");
  *length = std::strlen(result);

  return result;
}

void AuditUdf::audit_log_encryption_password_set_udf_deinit(UDF_INIT *) {}

bool AuditUdf::audit_log_session_filter_id_udf_init(AuditUdf *udf
                                                    [[maybe_unused]],
                                                    UDF_INIT *initid,
                                                    UDF_ARGS *udf_args,
                                                    char *message) noexcept {
  if (udf_args->arg_count != 0) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument list: audit_log_session_filter_id()");
    return true;
  }

  initid->maybe_null = false;
  initid->const_item = false;

  return false;
}

long long AuditUdf::audit_log_session_filter_id_udf(
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid [[maybe_unused]],
    UDF_ARGS *udf_args [[maybe_unused]],
    unsigned char *is_null [[maybe_unused]], unsigned char *error) noexcept {
  my_service<SERVICE_TYPE(mysql_current_thread_reader)> thd_reader_srv(
      "mysql_current_thread_reader", SysVars::get_comp_registry_srv());

  MYSQL_THD thd = nullptr;

  if (thd_reader_srv->get(&thd) == 1 || thd == nullptr) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_session_filter_id",
             "Internal error");
    *error = 1;
    return 0;
  }

  return static_cast<long long>(SysVars::get_session_filter_id(thd));
}

void AuditUdf::audit_log_session_filter_id_udf_deinit(UDF_INIT *) {}

bool AuditUdf::set_return_value_charset(
    UDF_INIT *initid, const std::string &charset_name) noexcept {
  my_service<SERVICE_TYPE(mysql_udf_metadata)> udf_metadata_srv(
      "mysql_udf_metadata", SysVars::get_comp_registry_srv());
  char *charset = const_cast<char *>(charset_name.c_str());
  return !udf_metadata_srv->result_set(initid, "charset",
                                       static_cast<void *>(charset));
}

bool AuditUdf::set_args_charset(UDF_ARGS *udf_args,
                                const std::string &charset_name) noexcept {
  my_service<SERVICE_TYPE(mysql_udf_metadata)> udf_metadata_srv(
      "mysql_udf_metadata", SysVars::get_comp_registry_srv());
  char *charset = const_cast<char *>(charset_name.c_str());
  for (uint index = 0; index < udf_args->arg_count; ++index) {
    if (udf_args->arg_type[index] == STRING_RESULT &&
        udf_metadata_srv->argument_set(udf_args, "charset", index,
                                       static_cast<void *>(charset))) {
      return false;
    }
  }

  return true;
}

}  // namespace audit_log_filter
