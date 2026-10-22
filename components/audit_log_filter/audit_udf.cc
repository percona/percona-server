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
#include "mysql/components/services/log_builtins.h"
#include "mysql/my_loglevel.h"

#include "my_dbug.h"
#include "mysql/service_mysql_alloc.h"
#include "mysql/strings/m_ctype.h"
#include "mysql_com.h"
#include "rapidjson/document.h"
#include "sql/malloc_allocator.h"

#include <mysql/components/services/bits/my_err_bits.h>  // MYSQL_ERRMSG_SIZE
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/udf_registration.h>

#include <openssl/evp.h>

#include <boost/algorithm/string/trim.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <regex>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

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

bool is_well_formed_utf8mb4(const char *data, size_t length) {
  if (length == 0) return true;
  int error;
  my_charset_utf8mb4_bin.cset->well_formed_len(&my_charset_utf8mb4_bin, data,
                                               data + length, length, &error);
  return error == 0;
}

bool is_valid_utf8_arg(const UDF_ARGS *args, unsigned int index) {
  return args->args[index] == nullptr ||
         is_well_formed_utf8mb4(args->args[index], args->lengths[index]);
}

struct UserNameInfo {
  char username[audit_table::kAuditFieldUsernameBytes + 1];
  char userhost[audit_table::kAuditFieldLengthUserhost + 1];
};

std::unique_ptr<UserNameInfo> check_parse_user_name_host(
    const std::string &user_name_host, char *message) {
  // user_name format is "user_name@host_name" or "%"
  if (user_name_host.find('\0') != std::string::npos) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: user_name contains a NUL byte");
    return nullptr;
  }

  if (!is_well_formed_utf8mb4(user_name_host.data(), user_name_host.size())) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: user_name is not valid utf8mb4");
    return nullptr;
  }

  auto max_username_len = audit_table::kAuditFieldLengthUsername +
                          audit_table::kAuditFieldLengthUserhost + 1;

  auto char_length = [](const std::string &text) {
    return my_charset_utf8mb4_bin.cset->numchars(
        &my_charset_utf8mb4_bin, text.data(), text.data() + text.size());
  };
  if (char_length(user_name_host) > max_username_len) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: user_name is too long, max length is %ld",
                  max_username_len);
    return nullptr;
  }

  // Built once, a user name which is not a constant is parsed for each row
  static const std::regex user_name_all_regex("^%$");
  static const std::regex user_name_regex("(.*)@(.*)");
  static const std::regex deprecated_account_name_characters_regex("[*|%]");
  static const std::regex deprecated_host_name_characters_regex("[*|]");

  auto user_info_data = std::make_unique<UserNameInfo>();

  if (std::regex_match(user_name_host, user_name_all_regex)) {
    strncpy(user_info_data->username, user_name_host.c_str(),
            user_name_host.length() + 1);
    strncpy(user_info_data->userhost, user_name_host.c_str(),
            user_name_host.length() + 1);
  } else {
    std::smatch pieces_match;

    if (std::regex_match(user_name_host, pieces_match, user_name_regex)) {
      const std::string user_name = pieces_match[1].str();
      std::ssub_match user_host_match = pieces_match[2];

      if (char_length(user_name) > audit_table::kAuditFieldLengthUsername) {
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

      if (std::regex_search(user_name,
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

      strncpy(user_info_data->username, user_name.c_str(),
              user_name.length() + 1);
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

/*
  An argument which is not a constant is NULL in the _init function and is
  checked by the UDF function. There a NULL value is reported as empty, the
  same as an empty constant is reported by the _init function.
*/
bool is_empty_arg(const UDF_ARGS *udf_args, unsigned int arg_index) noexcept {
  return udf_args->args[arg_index] == nullptr ||
         udf_args->lengths[arg_index] == 0;
}

/*
  A NULL constant and a prepared statement parameter, which has no value
  yet when the statement is reprepared for execution, are NULL with a zero
  length in the _init function, so the UDF function checks them.
*/
bool is_empty_constant_arg(const UDF_ARGS *udf_args,
                           unsigned int arg_index) noexcept {
  return udf_args->args[arg_index] != nullptr &&
         udf_args->lengths[arg_index] == 0;
}

/*
  Names and passwords are stored and looked up as C strings, so a value with
  a NUL byte would be used truncated.
*/
bool has_nul_byte(const UDF_ARGS *udf_args, unsigned int arg_index) noexcept {
  return udf_args->args[arg_index] != nullptr &&
         std::memchr(udf_args->args[arg_index], '\0',
                     udf_args->lengths[arg_index]) != nullptr;
}

char *set_error_result(char *result, unsigned long *length,
                       const char *error) noexcept {
  static constexpr char prefix[] = "ERROR: ";
  std::snprintf(result, MYSQL_ERRMSG_SIZE, "%s%.*s", prefix,
                static_cast<int>(MYSQL_ERRMSG_SIZE - sizeof(prefix)), error);
  *length = std::strlen(result);
  return result;
}

/*
  The length of an argument which is not a constant is its maximum length in
  the _init function, so _init checks the length of constants only and the
  UDF function checks the length of each value.
*/
bool is_constant_arg_too_long(const UDF_ARGS *udf_args, unsigned int arg_index,
                              size_t max_length) noexcept {
  return udf_args->args[arg_index] != nullptr &&
         udf_args->lengths[arg_index] > max_length;
}

char *set_too_long_result(char *result, unsigned long *length,
                          const char *arg_name, size_t max_length) noexcept {
  std::snprintf(result, MYSQL_ERRMSG_SIZE,
                "ERROR: Wrong argument: %s is too long, max length is %zu",
                arg_name, max_length);
  *length = std::strlen(result);
  return result;
}

char *set_wrong_argument_result(char *result, unsigned long *length,
                                const char *error) noexcept {
  std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Wrong argument: %s", error);
  *length = std::strlen(result);
  return result;
}

/*
  The server passes a constant argument to the _init function in its own
  character set, but converts the arguments passed to the UDF function to
  the character set requested with set_args_charset(). For the lifetime of
  this object the constant string arguments are replaced with their utf8mb4
  conversions, so that the _init function checks, and caches, the values
  the UDF function gets. Must be used before set_args_charset().
*/
class ConstantArgsConverter {
 public:
  explicit ConstantArgsConverter(UDF_ARGS *udf_args) noexcept
      : m_udf_args{udf_args} {}

  ConstantArgsConverter(const ConstantArgsConverter &) = delete;
  ConstantArgsConverter &operator=(const ConstantArgsConverter &) = delete;

  ~ConstantArgsConverter() {
    for (const auto &[arg_index, arg, arg_length] : m_original_args) {
      m_udf_args->args[arg_index] = arg;
      m_udf_args->lengths[arg_index] = arg_length;
    }
  }

  bool convert(char *message) noexcept {
    unsigned int index = m_udf_args->arg_count;
    bool invalid = false;
    try {
      if (convert_args(index, invalid)) return true;
    } catch (...) {
    }
    if (invalid) {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Wrong argument: argument %u is not valid utf8mb4",
                    index + 1);
    } else if (index < m_udf_args->arg_count) {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Unable to convert argument %u to utf8mb4", index + 1);
    } else {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Unable to convert the arguments to utf8mb4");
    }
    return false;
  }

 private:
  bool convert_args(unsigned int &index, bool &invalid) {
    const auto *reg_srv = SysVars::get_comp_registry_srv();
    my_service<SERVICE_TYPE(mysql_udf_metadata)> udf_metadata_srv(
        "mysql_udf_metadata", reg_srv);
    my_service<SERVICE_TYPE(mysql_charset)> charset_srv("mysql_charset",
                                                        reg_srv);
    my_service<SERVICE_TYPE(mysql_string_factory)> string_srv(
        "mysql_string_factory", reg_srv);
    my_service<SERVICE_TYPE(mysql_string_copy_converter)> convert_srv(
        "mysql_string_copy_converter", reg_srv);
    my_service<SERVICE_TYPE(mysql_string_get_data_in_charset)> data_srv(
        "mysql_string_get_data_in_charset", reg_srv);

    if (!udf_metadata_srv.is_valid() || !charset_srv.is_valid() ||
        !string_srv.is_valid() || !convert_srv.is_valid() ||
        !data_srv.is_valid()) {
      return false;
    }

    // The arguments point to the values, which must not move
    m_values.reserve(m_udf_args->arg_count);

    for (index = 0; index < m_udf_args->arg_count; ++index) {
      if (m_udf_args->arg_type[index] != STRING_RESULT ||
          m_udf_args->args[index] == nullptr) {
        continue;
      }

      DBUG_EXECUTE_IF("audit_log_filter_fail_constant_conversion", {
        if (index == 1) return false;
      });
      void *collation_name = nullptr;

      if (udf_metadata_srv->argument_get(m_udf_args, "collation", index,
                                         &collation_name)) {
        return false;
      }

      CHARSET_INFO_h arg_charset =
          charset_srv->get(static_cast<const char *>(collation_name));

      if (arg_charset == nullptr) {
        return false;
      }

      audit_table::HStringContainer converted{string_srv};
      uint errors = 0;
      const char *data = nullptr;
      size_t data_length = 0;
      CHARSET_INFO_h data_charset = nullptr;

      if (converted.get() == nullptr ||
          convert_srv->copy_convert(converted.get(), m_udf_args->args[index],
                                    m_udf_args->lengths[index], arg_charset,
                                    charset_srv->get_utf8mb4(), &errors) ||
          data_srv->get_data(converted.get(), &data, &data_length,
                             &data_charset)) {
        return false;
      }

      if (errors != 0 || !is_well_formed_utf8mb4(data, data_length)) {
        invalid = true;
        return false;
      }
      m_values.emplace_back(data, data_length);
      m_original_args.emplace_back(index, m_udf_args->args[index],
                                   m_udf_args->lengths[index]);
      m_udf_args->args[index] = m_values.back().data();
      m_udf_args->lengths[index] = m_values.back().length();
    }

    return true;
  }

  UDF_ARGS *m_udf_args;
  std::vector<std::string> m_values;
  std::vector<std::tuple<unsigned int, char *, unsigned long>> m_original_args;
};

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

// The UDF calls counted by AuditUdf::udf_call_started()
std::atomic<int> udf_calls_in_progress{0};

#ifndef NDEBUG
std::atomic<int> password_result_buffer_count{0};
#endif

/*
  The result buffer of audit_log_encryption_password_get(), allocated by its
  _init function and freed by its _deinit function. Debug builds count the
  buffers, so that deinit() can check that none of them leaked.
*/
struct PasswordResultBuffer {
  PasswordResultBuffer() noexcept
      : value{Malloc_allocator<char>{
            key_memory_audit_log_filter_password_buffer}} {
#ifndef NDEBUG
    ++password_result_buffer_count;
#endif
  }

#ifndef NDEBUG
  ~PasswordResultBuffer() { --password_result_buffer_count; }
#endif

  static PasswordResultBuffer *create() noexcept {
    void *memory = my_malloc(key_memory_audit_log_filter_password_buffer,
                             sizeof(PasswordResultBuffer), MYF(0));
    return memory == nullptr ? nullptr : new (memory) PasswordResultBuffer;
  }

  static void destroy(PasswordResultBuffer *buffer) noexcept {
    if (buffer == nullptr) return;
    buffer->~PasswordResultBuffer();
    my_free(buffer);
  }

  std::basic_string<char, std::char_traits<char>, Malloc_allocator<char>> value;
};

}  // namespace

AuditUdf::~AuditUdf() { deinit(); }

namespace {
bool register_udf(SERVICE_TYPE(udf_registration) * service,
                  const UdfFuncInfo &udf) {
  const auto func = udf.return_type == STRING_RESULT
                        ? reinterpret_cast<Udf_func_any>(udf.udf_str_func)
                        : reinterpret_cast<Udf_func_any>(udf.udf_int_func);
  if (service->udf_register(udf.udf_name, udf.return_type, func, udf.init_func,
                            udf.deinit_func)) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_REGISTER_FAILURE, udf.udf_name);
    return false;
  }
  return true;
}
}  // namespace

bool AuditUdf::init(UdfFuncInfo *begin, UdfFuncInfo *end) {
  my_service<SERVICE_TYPE(udf_registration)> service(
      "udf_registration", SysVars::get_comp_registry_srv());
  m_registered_udfs.reserve(end - begin);
  for (auto *udf = begin; udf != end; ++udf) {
    if (!register_udf(service, *udf)) return false;
    m_registered_udfs.push_back(udf);
  }
  return true;
}

void AuditUdf::udf_call_started() noexcept { ++udf_calls_in_progress; }

void AuditUdf::udf_call_ended() noexcept {
  [[maybe_unused]] const auto calls = udf_calls_in_progress--;
  assert(calls > 0);
}

bool AuditUdf::deinit(bool keep_if_in_use) noexcept {
  if (m_registered_udfs.empty()) return true;

  // The server unregisters a UDF only when no statement uses it. Check all
  // of them first, so that the UDFs do not go away when one is in use.
  if (keep_if_in_use &&
      (udf_calls_in_progress > 0 ||
       DBUG_EVALUATE_IF("audit_log_filter_busy_udf", true, false))) {
    return false;
  }

  my_service<SERVICE_TYPE(udf_registration)> service(
      "udf_registration", SysVars::get_comp_registry_srv());

  // The check does not see a statement which uses a UDF outside of the
  // counted call: the server marks the UDF as used before it calls _init
  // and until after _deinit. Move the UDFs which the server does not
  // unregister to the front.
  auto in_use_end = m_registered_udfs.begin();
  for (auto it = m_registered_udfs.begin(); it != m_registered_udfs.end();
       ++it) {
    int was_present = 0;
    // Simulates a statement which still uses audit_log_filter_flush()
    const bool simulate_in_use = DBUG_EVALUATE_IF(
        "audit_log_filter_unregister_busy_udf",
        std::strcmp((*it)->udf_name, "audit_log_filter_flush") == 0, false);

    if (simulate_in_use ||
        (service->udf_unregister((*it)->udf_name, &was_present) &&
         was_present)) {
      std::iter_swap(in_use_end++, it);
    }
  }

  if (in_use_end != m_registered_udfs.begin()) {
    if (!keep_if_in_use) {
      // The component is unloaded anyway, so there is no later attempt, and
      // registering the UDFs again would leave more of them behind.
      m_registered_udfs.clear();
      return false;
    }

    // The component stays installed, with all its UDFs. One which cannot be
    // registered again, as its name was taken in the meantime, is no longer
    // a UDF of the component, and is missing until the component is
    // installed again.
    for (auto it = in_use_end; it != m_registered_udfs.end();) {
      const bool simulate_failure = DBUG_EVALUATE_IF(
          "audit_log_filter_register_udf_failure",
          std::strcmp((*it)->udf_name, "audit_log_rotate") == 0, false);

      if (!simulate_failure && register_udf(service, **it)) {
        ++it;
      } else {
        it = m_registered_udfs.erase(it);
      }
    }
    return false;
  }

  m_registered_udfs.clear();
  assert(password_result_buffer_count == 0);
  return true;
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

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (is_empty_constant_arg(udf_args, 0)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  if (is_empty_constant_arg(udf_args, 1)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter definition");
    return true;
  }

  if (is_constant_arg_too_long(udf_args, 0,
                               audit_table::kAuditFieldLengthFiltername)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: filter_name is too long, max length is %ld",
                  audit_table::kAuditFieldLengthFiltername);
    return true;
  }

  if (is_constant_arg_too_long(udf_args, 1,
                               audit_table::kAuditFieldLengthFilter)) {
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

  if (is_empty_arg(udf_args, 0)) {
    return set_wrong_argument_result(result, length, "empty filter name");
  }

  if (is_empty_arg(udf_args, 1)) {
    return set_wrong_argument_result(result, length, "empty filter definition");
  }

  if (has_nul_byte(udf_args, 0)) {
    return set_wrong_argument_result(result, length,
                                     "filter name contains a NUL byte");
  }
  if (!is_valid_utf8_arg(udf_args, 0)) {
    return set_wrong_argument_result(result, length,
                                     "filter name is not valid utf8mb4");
  }

  if (has_nul_byte(udf_args, 1)) {
    return set_wrong_argument_result(result, length,
                                     "filter definition contains a NUL byte");
  }
  if (!is_valid_utf8_arg(udf_args, 1)) {
    return set_wrong_argument_result(result, length,
                                     "filter definition is not valid utf8mb4");
  }

  if (udf_args->lengths[0] > audit_table::kAuditFieldLengthFiltername) {
    return set_too_long_result(result, length, "filter_name",
                               audit_table::kAuditFieldLengthFiltername);
  }

  if (udf_args->lengths[1] > audit_table::kAuditFieldLengthFilter) {
    return set_too_long_result(result, length, "definition",
                               audit_table::kAuditFieldLengthFilter);
  }

  const std::string filter_name{udf_args->args[0], udf_args->lengths[0]};
  const std::string filter_definition{udf_args->args[1], udf_args->lengths[1]};

  auto rule = std::make_unique<AuditRule>(filter_name.c_str());

  if (rule == nullptr) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_INTERNAL_ERROR);
    std::snprintf(result, MYSQL_ERRMSG_SIZE, "ERROR: Internal error");
    *length = std::strlen(result);
    return result;
  }

  if (!AuditRuleParser::parse(filter_definition.c_str(), rule.get())) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_BAD_DEFINITION,
                    filter_definition.c_str());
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

  auto check_result = audit_log_filter.check_name_exists(filter_name);

  if (check_result == audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_UNIQUE_CHECK_FAIL);
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to check filtering rule name existence");
    *length = std::strlen(result);
    return result;
  }

  if (check_result == audit_table::TableResult::Found) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_NAME_EXISTS,
                    filter_name.c_str());
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Rule with this name already exists");
    *length = std::strlen(result);
    return result;
  }

  auto insert_result =
      audit_log_filter.insert_filter(filter_name, filter_definition);

  if (insert_result != audit_table::TableResult::Ok) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_UDF_SET_FILTER_FAILURE,
                    filter_name.c_str(), filter_definition.c_str());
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

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (is_empty_constant_arg(udf_args, 0)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  if (is_constant_arg_too_long(udf_args, 0,
                               audit_table::kAuditFieldLengthFiltername)) {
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

  if (is_empty_arg(udf_args, 0)) {
    return set_wrong_argument_result(result, length, "empty filter name");
  }

  if (has_nul_byte(udf_args, 0)) {
    return set_wrong_argument_result(result, length,
                                     "filter name contains a NUL byte");
  }
  if (!is_valid_utf8_arg(udf_args, 0)) {
    return set_wrong_argument_result(result, length,
                                     "filter name is not valid utf8mb4");
  }

  if (udf_args->lengths[0] > audit_table::kAuditFieldLengthFiltername) {
    return set_too_long_result(result, length, "filter_name",
                               audit_table::kAuditFieldLengthFiltername);
  }

  const std::string filter_name{udf_args->args[0], udf_args->lengths[0]};

  audit_table::AuditLogFilter audit_log_filter{
      SysVars::get_config_database_name()};
  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

  uint64_t removed_filter_id = 0;
  auto check_result =
      audit_log_filter.get_filter_id(filter_name, removed_filter_id);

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

  if (audit_log_user.delete_user_by_filter(filter_name) ==
      audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_FILTER_UDF_REMOVE_USER_FAIL,
                    filter_name.c_str());
    std::snprintf(result, MYSQL_ERRMSG_SIZE,
                  "ERROR: Failed to remove filter from users table");
    *length = std::strlen(result);
    return result;
  }

  if (audit_log_filter.delete_filter(filter_name) ==
      audit_table::TableResult::Fail) {
    LogComponentErr(ERROR_LEVEL, ER_AUDIT_REMOVE_FILTER_UDF_REMOVE_FILTER_FAIL,
                    filter_name.c_str());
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

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (is_empty_constant_arg(udf_args, 0)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty user name");
    return true;
  }

  if (is_empty_constant_arg(udf_args, 1)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty filter name");
    return true;
  }

  // A user name which is not a constant is parsed for each row
  std::unique_ptr<UserNameInfo> user_info_data;

  if (udf_args->args[0] != nullptr) {
    user_info_data = check_parse_user_name_host(
        std::string{udf_args->args[0], udf_args->lengths[0]}, message);

    if (user_info_data == nullptr) {
      return true;
    }
  }

  if (is_constant_arg_too_long(udf_args, 1,
                               audit_table::kAuditFieldLengthFiltername)) {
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

  std::unique_ptr<UserNameInfo> row_user_info_data;
  auto *user_info_data = reinterpret_cast<UserNameInfo *>(initid->ptr);

  if (user_info_data == nullptr) {
    if (is_empty_arg(udf_args, 0)) {
      return set_wrong_argument_result(result, length, "empty user name");
    }

    char message[MYSQL_ERRMSG_SIZE];
    row_user_info_data = check_parse_user_name_host(
        std::string{udf_args->args[0], udf_args->lengths[0]}, message);

    if (row_user_info_data == nullptr) {
      return set_error_result(result, length, message);
    }

    user_info_data = row_user_info_data.get();
  }

  if (is_empty_arg(udf_args, 1)) {
    return set_wrong_argument_result(result, length, "empty filter name");
  }

  if (has_nul_byte(udf_args, 1)) {
    return set_wrong_argument_result(result, length,
                                     "filter name contains a NUL byte");
  }
  if (!is_valid_utf8_arg(udf_args, 1)) {
    return set_wrong_argument_result(result, length,
                                     "filter name is not valid utf8mb4");
  }

  if (udf_args->lengths[1] > audit_table::kAuditFieldLengthFiltername) {
    return set_too_long_result(result, length, "filter_name",
                               audit_table::kAuditFieldLengthFiltername);
  }

  audit_table::AuditLogFilter audit_log_filter{
      SysVars::get_config_database_name()};
  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

  std::string filter_name{udf_args->args[1], udf_args->lengths[1]};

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

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (is_empty_constant_arg(udf_args, 0)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Wrong argument: empty user name");
    return true;
  }

  // A user name which is not a constant is parsed for each row
  std::unique_ptr<UserNameInfo> user_info_data;

  if (udf_args->args[0] != nullptr) {
    user_info_data = check_parse_user_name_host(
        std::string{udf_args->args[0], udf_args->lengths[0]}, message);

    if (user_info_data == nullptr) {
      return true;
    }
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
    AuditUdf *udf [[maybe_unused]], UDF_INIT *initid, UDF_ARGS *udf_args,
    char *result, unsigned long *length, unsigned char *is_null,
    unsigned char *error) noexcept {
  *is_null = 0;
  *error = 0;

  std::unique_ptr<UserNameInfo> row_user_info_data;
  auto *user_info_data = reinterpret_cast<UserNameInfo *>(initid->ptr);

  if (user_info_data == nullptr) {
    if (is_empty_arg(udf_args, 0)) {
      return set_wrong_argument_result(result, length, "empty user name");
    }

    char message[MYSQL_ERRMSG_SIZE];
    row_user_info_data = check_parse_user_name_host(
        std::string{udf_args->args[0], udf_args->lengths[0]}, message);

    if (row_user_info_data == nullptr) {
      return set_error_result(result, length, message);
    }

    user_info_data = row_user_info_data.get();
  }

  audit_table::AuditLogUser audit_log_user{SysVars::get_config_database_name()};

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

  // A NULL value is not the JSON null which closes the read sequence, and
  // rapidjson takes a NUL byte for the end of the JSON text
  if (udf_args->arg_count == 1 &&
      (udf_args->args[0] == nullptr || has_nul_byte(udf_args, 0) ||
       !is_valid_utf8_arg(udf_args, 0))) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_read", "Bad JSON format");
    *error = 1;
    return result;
  }

  if (udf_args->arg_count == 1) {
    // argument either JSON null or JSON hash
    rapidjson::Document json_doc;
    json_doc.Parse(udf_args->args[0], udf_args->lengths[0]);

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
        const std::string member_name(member.name.GetString(),
                                      member.name.GetStringLength());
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
        const auto &timestamp = json_doc["start"]["timestamp"];
        reader_args->timestamp.assign(timestamp.GetString(),
                                      timestamp.GetStringLength());
      } else if (has_timestamp_tag) {
        if (!json_doc["timestamp"].IsString() || !json_doc["id"].IsUint64()) {
          my_error(ER_UDF_ERROR, MYF(0), "audit_log_read",
                   "Wrong JSON argument: bad bookmark format");
          *error = 1;
          return result;
        }

        reader_args->command = AuditLogReaderArgs::Command::ReadFromBookmark;
        const auto &timestamp = json_doc["timestamp"];
        reader_args->timestamp.assign(timestamp.GetString(),
                                      timestamp.GetStringLength());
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
  }

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (udf_args->arg_count == 1) {
    if (is_empty_constant_arg(udf_args, 0)) {
      std::snprintf(message, MYSQL_ERRMSG_SIZE,
                    "Wrong argument: empty keyring_id");
      return true;
    }

    if (is_constant_arg_too_long(udf_args, 0, kKeyringIdLength)) {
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

  // The result buffer of all rows
  auto *result_buffer = PasswordResultBuffer::create();

  if (result_buffer == nullptr) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE,
                  "Could not allocate result buffer");
    return true;
  }

  initid->ptr = reinterpret_cast<char *>(result_buffer);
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

  std::unique_ptr<encryption::EncryptionOptions> options;

  if (udf_args->arg_count == 1) {
    const char *arg_error = nullptr;
    char message[MYSQL_ERRMSG_SIZE];

    if (is_empty_arg(udf_args, 0)) {
      arg_error = "Wrong argument: empty keyring_id";
    } else if (has_nul_byte(udf_args, 0)) {
      arg_error = "Wrong argument: keyring_id contains a NUL byte";
    } else if (!is_valid_utf8_arg(udf_args, 0)) {
      arg_error = "Wrong argument: keyring_id is not valid utf8mb4";
    } else if (udf_args->lengths[0] > kKeyringIdLength) {
      std::snprintf(message, sizeof(message),
                    "Wrong argument: keyring_id is too long, max length is %zu",
                    kKeyringIdLength);
      arg_error = message;
    }

    if (arg_error != nullptr) {
      my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_get_udf",
               arg_error);
      *error = 1;
      return result;
    }

    options = audit_keyring::get_encryption_options(
        std::string{udf_args->args[0], udf_args->lengths[0]});
  } else {
    options = audit_keyring::get_encryption_options();
  }

  if (options == nullptr || !options->check_valid()) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_get_udf",
             "Could not read options");
    *error = 1;
    return result;
  }

  auto *result_buffer = reinterpret_cast<PasswordResultBuffer *>(initid->ptr);

  try {
    result_buffer->value = options->to_json_string();
  } catch (...) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_get_udf",
             "Could not allocate result buffer");
    *error = 1;
    return result;
  }

  *length = result_buffer->value.length();

  return result_buffer->value.data();
}

void AuditUdf::audit_log_encryption_password_get_udf_deinit(UDF_INIT *initid) {
  if (initid != nullptr) {
    PasswordResultBuffer::destroy(
        reinterpret_cast<PasswordResultBuffer *>(initid->ptr));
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

  ConstantArgsConverter constant_args{udf_args};

  if (!constant_args.convert(message)) {
    return true;
  }

  if (is_empty_constant_arg(udf_args, 0)) {
    std::snprintf(message, MYSQL_ERRMSG_SIZE, "Wrong argument: empty password");
    return true;
  }

  if (is_constant_arg_too_long(udf_args, 0, kKeyringPasswordLength)) {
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

  if (is_empty_arg(udf_args, 0)) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             "Wrong argument: empty password");
    *error = 1;
    return result;
  }

  if (has_nul_byte(udf_args, 0)) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             "Wrong argument: password contains a NUL byte");
    *error = 1;
    return result;
  }

  if (!is_valid_utf8_arg(udf_args, 0)) {
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             "Wrong argument: password is not valid utf8mb4");
    *error = 1;
    return result;
  }

  if (udf_args->lengths[0] > kKeyringPasswordLength) {
    char message[MYSQL_ERRMSG_SIZE];
    std::snprintf(message, sizeof(message),
                  "Wrong argument: password is too long, max length is %zu",
                  kKeyringPasswordLength);
    my_error(ER_UDF_ERROR, MYF(0), "audit_log_encryption_password_set_udf",
             message);
    *error = 1;
    return result;
  }

  if (!get_audit_log_filter_instance()->set_encryption_password(
          std::string{udf_args->args[0], udf_args->lengths[0]})) {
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
