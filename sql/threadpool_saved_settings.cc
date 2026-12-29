/* Copyright (c) 2026, Percona and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/**
  @file

  Saved settings of the thread pool that is not in use.

  The built-in thread pool (--thread-handling=pool-of-threads) and the
  thread_pool plugin have system variables with the same names
  (thread_pool_*) and different meanings. Only one of them is in use, and it
  can change only with a restart. Settings saved with SET PERSIST or
  SET PERSIST_ONLY belong to the thread pool that was in use when they were
  saved.

  When the server starts with the built-in thread pool after a start without
  it, or the other way round, it moves the saved thread_pool_* settings from
  mysqld-auto.cnf to mysqld-auto-thread-pool.cnf in the same directory, and
  moves back the settings saved earlier for the thread pool that is now in
  use. Early in the startup only --thread-handling is known, so the file
  records whether the built-in thread pool is in use; settings for the plugin
  can only be saved while the plugin is loaded.

  The settings are moved in memory before any of them is applied. The files
  are written after the settings are applied, when the keyring needed for
  mysqld-auto.cnf is available:

  1. mysqld-auto-thread-pool.cnf, written to a temporary file, synced and
     renamed into place. From then on the move counts as done. The file still
     lists the settings moved back, until step 2 has written them.
  2. mysqld-auto.cnf, without the settings moved out and with the settings
     moved back.
  3. mysqld-auto-thread-pool.cnf again, without the settings moved back.

  If the server stops before step 2 or 3, the next start finishes the move:
  it removes from mysqld-auto.cnf the settings that are exactly (name, value,
  time, user, host) the ones kept for the other thread pool, and restores the
  settings that step 2 did not write. If a step fails, or the file exists but
  cannot be read, the server does not start, so that no client can change a
  saved setting before the move is finished. A run that only prints
  information (--help, --version, --validate-config) warns instead. Like
  mysqld-auto.cnf, a world-writable file is not used; it counts as a file
  that cannot be read.

  Settings are moved also with --persisted-globals-load=OFF: then the server
  still reads and writes mysqld-auto.cnf, it only does not apply its values.

  RESET PERSIST without a name also removes the settings kept for the thread
  pool that is not in use.

  Without the file, which is the first start with this feature, a saved
  setting belongs to the thread pool that has a variable of that name. The two
  names of both thread pools go with the other saved settings, and with the
  built-in thread pool if there are none.

  The file is written by the server and is meant to be readable:

    [in use]
    built-in thread pool = not in use

    [built-in: dynamic]
    thread_pool_stall_limit = 100    # saved 2026-12-18 11:05:02.123456 UTC by
  root@localhost

    [built-in: read-only]
    thread_pool_size = 8    # saved 2026-12-18 11:05:03.654321 UTC by
  root@localhost

  Like in mysqld-auto.cnf, the settings of read-only variables, applied when
  the server starts, are kept apart from the settings of dynamic ones. The
  comment keeps who saved the setting and when, for
  performance_schema.variables_info after the setting is moved back.
*/

#include <fcntl.h>
#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "lex_string.h"
#include "m_string.h"    // native_strcasecmp
#include "my_dbug.h"     // DBUG_EXECUTE_IF
#include "my_default.h"  // no_defaults
#include "my_getopt.h"
#include "my_io.h"       // FN_LIBCHAR
#include "my_sys.h"      // my_open, my_sync
#include "my_systime.h"  // my_micro_time
#include "mysql/components/services/log_builtins.h"
#include "mysql/plugin.h"  // MYSQL_DAEMON_PLUGIN
#include "mysqld_error.h"
#include "sql/conn_handler/connection_handler_manager.h"
#include "sql/mysqld.h"  // is_help_or_validate_option
#include "sql/persisted_variable.h"
#include "sql/set_var.h"     // check_priv
#include "sql/sql_class.h"   // THD
#include "sql/sql_plugin.h"  // plugin_is_ready
#include "sql/threadpool.h"

namespace {

constexpr const char *saved_settings_file_name = "mysqld-auto-thread-pool.cnf";
constexpr const char *variable_prefix = "thread_pool_";
constexpr const char *in_use_section = "in use";
constexpr const char *in_use_key = "built-in thread pool";
constexpr const char *in_use_value = "in use";
constexpr const char *not_in_use_value = "not in use";
constexpr const char *builtin_name = "built-in";
constexpr const char *plugin_name = "plugin";
constexpr const char *dynamic_kind = "dynamic";
constexpr const char *read_only_kind = "read-only";
constexpr const char *saved_comment = "saved ";
constexpr const char *utc_by = " UTC by ";
constexpr const char *time_format = "%Y-%m-%d %H:%M:%S";

/* Variables only the built-in thread pool has (sql/sys_vars.cc). */
constexpr const char *builtin_only_names[] = {
    "thread_pool_high_prio_mode", "thread_pool_high_prio_tickets",
    "thread_pool_idle_timeout",   "thread_pool_max_threads",
    "thread_pool_min_threads",    "thread_pool_oversubscribe"};
/* Variables both thread pools have. Any other thread_pool_* variable is one
   of the plugin's. */
constexpr const char *shared_names[] = {"thread_pool_size",
                                        "thread_pool_stall_limit"};

struct Saved_setting {
  std::string name;
  std::string value;
  bool read_only;
  /** When and by whom it was saved, as in st_persist_var; 0 if unknown. */
  ulonglong timestamp;
  std::string user;
  std::string host;
};

using Settings = std::vector<Saved_setting>;

struct Saved_settings {
  bool builtin_in_use = true;
  Settings builtin;
  Settings plugin;

  Settings &of(bool builtin_pool) { return builtin_pool ? builtin : plugin; }
  const Settings &of(bool builtin_pool) const {
    return builtin_pool ? builtin : plugin;
  }
};

/*
  State kept between threadpool_saved_settings_load() and _store().
  saved_settings is the file to write. Its section of the thread pool in use
  holds the settings moved back that mysqld-auto.cnf does not have yet.
*/
std::string saved_settings_path;
/* threadpool_saved_settings_load() read the saved settings. */
bool loaded = false;
Saved_settings saved_settings;
bool builtin_in_use_now = false;
bool write_saved_file = false;
bool write_persist_file_needed = false;
/* No file yet: write one if a thread pool is in use. */
bool create_if_thread_pool_in_use = false;

std::string trim(const std::string &text) {
  const auto first = text.find_first_not_of(" \t\r");
  if (first == std::string::npos) return {};
  const auto last = text.find_last_not_of(" \t\r");
  return text.substr(first, last - first + 1);
}

bool is_thread_pool_variable(const std::string &name) {
  return native_strncasecmp(name.c_str(), variable_prefix,
                            strlen(variable_prefix)) == 0;
}

template <size_t N>
bool is_one_of(const std::string &name, const char *const (&names)[N]) {
  return std::any_of(std::begin(names), std::end(names), [&](const char *n) {
    return native_strcasecmp(name.c_str(), n) == 0;
  });
}

bool same_setting(const Saved_setting &a, const Saved_setting &b) {
  return native_strcasecmp(a.name.c_str(), b.name.c_str()) == 0 &&
         a.value == b.value && a.read_only == b.read_only &&
         a.timestamp == b.timestamp && a.user == b.user && a.host == b.host;
}

bool contains_same(const Settings &list, const Saved_setting &setting) {
  return std::any_of(list.begin(), list.end(), [&](const Saved_setting &s) {
    return same_setting(s, setting);
  });
}

/** Days since 1970-01-01 of a date in the proleptic Gregorian calendar. */
long long days_from_civil(long long year, unsigned month, unsigned day) {
  year -= month <= 2;
  const long long era = (year >= 0 ? year : year - 399) / 400;
  const unsigned year_of_era = static_cast<unsigned>(year - era * 400);
  const unsigned day_of_year =
      (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned day_of_era =
      year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  return era * 146097 + static_cast<long long>(day_of_era) - 719468;
}

/** "2026-12-18 11:05:02.123456" (UTC) from microseconds since the epoch. */
std::string format_time(ulonglong timestamp) {
  const time_t seconds = static_cast<time_t>(timestamp / 1000000);
  struct tm utc {};
  gmtime_r(&seconds, &utc);
  char buffer[40];
  const size_t length = strftime(buffer, sizeof(buffer), time_format, &utc);
  if (length == 0) return {};
  snprintf(buffer + length, sizeof(buffer) - length, ".%06u",
           static_cast<unsigned>(timestamp % 1000000));
  return buffer;
}

/**
  Microseconds since the epoch from "2026-12-18 11:05:02[.123456]" (UTC);
  0 if the text is not such a time.
*/
ulonglong parse_time(const std::string &text) {
  int year, month, day, hour, minute, second, length = 0;
  if (sscanf(text.c_str(), "%4d-%2d-%2d %2d:%2d:%2d%n", &year, &month, &day,
             &hour, &minute, &second, &length) != 6 ||
      year < 1970 || month < 1 || month > 12 || day < 1 || day > 31 ||
      hour > 23 || minute > 59 || second > 60)
    return 0;
  ulonglong microseconds = 0;
  const std::string fraction = text.substr(length);
  if (!fraction.empty()) {
    if (fraction.size() != 7 || fraction[0] != '.' ||
        fraction.find_first_not_of("0123456789", 1) != std::string::npos)
      return 0;
    microseconds = std::stoull(fraction.substr(1));
  }
  const long long seconds = days_from_civil(year, month, day) * 86400 +
                            hour * 3600 + minute * 60 + second;
  return static_cast<ulonglong>(seconds) * 1000000 + microseconds;
}

/** Reads "saved <time> UTC by <user>@<host>" into the setting. */
void parse_saved_comment(const std::string &comment, Saved_setting *setting) {
  if (comment.compare(0, strlen(saved_comment), saved_comment) != 0) return;
  const std::string rest = comment.substr(strlen(saved_comment));
  const auto by = rest.find(utc_by);
  setting->timestamp =
      parse_time(by == std::string::npos ? rest.substr(0, rest.find(" UTC"))
                                         : rest.substr(0, by));
  if (by == std::string::npos) return;
  const std::string account = rest.substr(by + strlen(utc_by));
  const auto at = account.rfind('@');
  if (at == std::string::npos) return;
  setting->user = account.substr(0, at);
  setting->host = account.substr(at + 1);
}

/**
  Reads the saved settings file.

  @return 0, ENOENT if the file does not exist, or the errno of the failure
*/
int read_saved_settings(const std::string &path, Saved_settings *settings) {
  /* Like mysqld-auto.cnf: a world-writable file is not used. */
  if (check_file_permissions(path.c_str(), false, MYF(0)) == 0) return EACCES;
  const File fd = my_open(path.c_str(), O_RDONLY, MYF(0));
  if (fd < 0) return errno != 0 ? errno : EIO;
  std::string text;
  int error = 0;
  for (;;) {
    char buffer[4096];
    const size_t length =
        my_read(fd, reinterpret_cast<uchar *>(buffer), sizeof(buffer), MYF(0));
    if (length == MY_FILE_ERROR) {
      error = errno != 0 ? errno : EIO;
      break;
    }
    if (length == 0) break;
    text.append(buffer, length);
  }
  my_close(fd, MYF(0));
  if (error != 0) return error;

  std::istringstream in(text);

  std::string line;
  std::string section;
  unsigned line_number = 0;
  while (std::getline(in, line)) {
    ++line_number;
    line = trim(line);
    if (line.empty() || line[0] == '#') continue;

    if (line.front() == '[' && line.back() == ']') {
      section = trim(line.substr(1, line.size() - 2));
      continue;
    }

    const auto hash = line.find('#');
    const std::string comment =
        hash == std::string::npos ? std::string{} : trim(line.substr(hash + 1));
    const std::string setting_text = trim(line.substr(0, hash));

    const auto equals = setting_text.find('=');
    if (equals != std::string::npos) {
      const std::string key = trim(setting_text.substr(0, equals));
      const std::string value = trim(setting_text.substr(equals + 1));

      if (section == in_use_section && key == in_use_key &&
          (value == in_use_value || value == not_in_use_value)) {
        settings->builtin_in_use = value == in_use_value;
        continue;
      }

      const auto colon = section.find(':');
      if (colon != std::string::npos && is_thread_pool_variable(key)) {
        const std::string pool = trim(section.substr(0, colon));
        const std::string kind = trim(section.substr(colon + 1));
        if ((pool == builtin_name || pool == plugin_name) &&
            (kind == dynamic_kind || kind == read_only_kind)) {
          Saved_setting setting{key, value, kind == read_only_kind, 0, {}, {}};
          parse_saved_comment(comment, &setting);
          settings->of(pool == builtin_name).push_back(std::move(setting));
          continue;
        }
      }
    }
    LogErr(WARNING_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_BAD_LINE, line_number,
           path.c_str());
  }
  return 0;
}

void write_section(std::ostringstream &out, const Settings &list,
                   bool builtin_pool, bool read_only) {
  bool header_written = false;
  for (const auto &setting : list) {
    if (setting.read_only != read_only) continue;
    if (!header_written) {
      out << "\n[" << (builtin_pool ? builtin_name : plugin_name) << ": "
          << (read_only ? read_only_kind : dynamic_kind) << "]\n";
      header_written = true;
    }
    out << setting.name << " = " << setting.value;
    if (setting.timestamp != 0) {
      out << "    # " << saved_comment << format_time(setting.timestamp)
          << " UTC";
      if (!setting.user.empty() || !setting.host.empty())
        out << " by " << setting.user << "@" << setting.host;
    }
    out << "\n";
  }
}

std::string saved_settings_text(const Saved_settings &settings) {
  std::ostringstream out;
  out << "# Saved settings of the thread pool that is not in use.\n"
         "#\n"
         "# The built-in thread pool (--thread-handling=pool-of-threads) and "
         "the\n"
         "# thread_pool plugin have system variables with the same names and\n"
         "# different meanings. When the server starts with the built-in "
         "thread pool\n"
         "# after a start without it, or the other way round, it moves the\n"
         "# thread_pool_* settings saved with SET PERSIST or SET PERSIST_ONLY "
         "from\n"
         "# mysqld-auto.cnf to this file, and moves back the settings saved "
         "for the\n"
         "# thread pool that is now in use.\n"
         "#\n"
         "# RESET PERSIST without a name also removes the settings in this "
         "file.\n"
         "#\n"
         "# Written by the server. Do not edit it while the server runs.\n";
  out << "\n[" << in_use_section << "]\n"
      << in_use_key << " = "
      << (settings.builtin_in_use ? in_use_value : not_in_use_value) << "\n";
  for (const bool builtin_pool : {true, false}) {
    for (const bool read_only : {false, true})
      write_section(out, settings.of(builtin_pool), builtin_pool, read_only);
  }
  return out.str();
}

/** Syncs the directory of a file, so that a rename in it is on disk. */
bool sync_directory_of(const std::string &path) {
#ifdef _WIN32
  (void)path;
  return false;
#else
  const auto slash = path.find_last_of('/');
  const std::string directory =
      slash == std::string::npos ? "." : path.substr(0, slash + 1);
  const int fd = open(directory.c_str(), O_RDONLY);
  if (fd < 0) return true;
  const bool error = fsync(fd) != 0;
  close(fd);
  return error;
#endif
}

/**
  Writes the saved settings: to a temporary file, synced, then renamed into
  place.

  @return 0, or the errno of the failure
*/
int write_saved_settings(const std::string &path,
                         const Saved_settings &settings) {
  DBUG_EXECUTE_IF("threadpool_saved_settings_write_fails", { return EIO; });
  const std::string temporary_path = path + ".tmp";
  const std::string text = saved_settings_text(settings);

  const File fd =
      my_open(temporary_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, MYF(0));
  if (fd < 0) return errno != 0 ? errno : EIO;
  bool error = my_write(fd, reinterpret_cast<const uchar *>(text.data()),
                        text.size(), MYF(MY_NABP)) != 0;
  error = error || my_sync(fd, MYF(0)) != 0;
  int saved_errno = error ? (errno != 0 ? errno : EIO) : 0;
  if (my_close(fd, MYF(0)) != 0 && !error) {
    error = true;
    saved_errno = errno != 0 ? errno : EIO;
  }
  if (!error && my_rename(temporary_path.c_str(), path.c_str(), MYF(0)) != 0) {
    error = true;
    saved_errno = errno != 0 ? errno : EIO;
  }
  if (error) {
    my_delete(temporary_path.c_str(), MYF(0));
    return saved_errno;
  }
  /* The rename is done; a failed directory sync only weakens it. */
  (void)sync_directory_of(path);
  return 0;
}

/**
  True if the server starts with the built-in thread pool, read like the
  server reads --thread-handling. A value saved with SET PERSIST_ONLY wins over
  the configuration files and the command line.
*/
/**
  True if the server only prints information and stops (--help, --version,
  --validate-config). Such a run must not stop because of this file. The
  options are not parsed yet, so only their usual spellings are known here.
*/
bool information_only_run(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    const std::string argument = argv[i];
    if (argument == "--") break;
    if (argument == "--help" || argument == "-?" || argument == "--version" ||
        argument == "-V" || argument == "--validate-config" ||
        argument == "--validate_config" ||
        argument.rfind("--validate-config=", 0) == 0 ||
        argument.rfind("--validate_config=", 0) == 0)
      return true;
  }
  return false;
}

bool builtin_thread_pool_requested(int argc, char **argv,
                                   Persisted_variables_cache *cache) {
  std::vector<char *> arguments(argv, argv + argc);
  std::string persisted_option;
  auto *static_variables = cache->get_persisted_static_variables();
  const auto persisted = static_variables->find("thread_handling");
  /* With --persisted-globals-load=OFF the saved value is not applied. */
  if (persisted_globals_load && persisted != static_variables->end()) {
    persisted_option = "--thread_handling=" + persisted->second.value;
    arguments.push_back(persisted_option.data());
  }
  arguments.push_back(nullptr);
  int argument_count = static_cast<int>(arguments.size()) - 1;
  char **argument_list = arguments.data();

  ulong thread_handling = thread_handling_default;
  my_option options[] = {{"thread_handling", 0, "", &thread_handling, nullptr,
                          &thread_handling_typelib, GET_ENUM, REQUIRED_ARG,
                          static_cast<longlong>(thread_handling_default), 0, 0,
                          nullptr, 0, nullptr},
                         {nullptr, 0, nullptr, nullptr, nullptr, nullptr,
                          GET_NO_ARG, NO_ARG, 0, 0, 0, nullptr, 0, nullptr}};

  const bool saved_skip_unknown = my_getopt_skip_unknown;
  my_getopt_skip_unknown = true;
  /* An invalid value stops the server later, with its own error. */
  const int error = my_handle_options(&argument_count, &argument_list, options,
                                      nullptr, nullptr, true);
  my_getopt_skip_unknown = saved_skip_unknown;
  if (error != 0) thread_handling = thread_handling_default;
  return thread_handling ==
         Connection_handler_manager::scheduler_types::SCHEDULER_THREAD_POOL;
}

Saved_setting to_saved_setting(const st_persist_var &variable, bool read_only) {
  return {variable.key,       variable.value, read_only,
          variable.timestamp, variable.user,  variable.host};
}

/** Removes the saved settings that match from the cache and returns them. */
Settings take_settings(Persisted_variables_cache *cache,
                       const std::function<bool(const Saved_setting &)> &take) {
  Settings taken;

  for (auto *static_variables :
       {cache->get_persisted_static_variables(),
        cache->get_persisted_static_parse_early_variables()}) {
    for (auto it = static_variables->begin(); it != static_variables->end();) {
      st_persist_var variable = it->second;
      variable.key = it->first;
      Saved_setting setting = to_saved_setting(variable, true);
      if (is_thread_pool_variable(setting.name) && take(setting)) {
        taken.push_back(std::move(setting));
        it = static_variables->erase(it);
      } else {
        ++it;
      }
    }
  }

  auto *dynamic_variables = cache->get_persisted_dynamic_variables();
  for (auto it = dynamic_variables->begin(); it != dynamic_variables->end();) {
    Saved_setting setting = to_saved_setting(*it, false);
    if (is_thread_pool_variable(setting.name) && take(setting)) {
      taken.push_back(std::move(setting));
      it = dynamic_variables->erase(it);
    } else {
      ++it;
    }
  }

  std::sort(taken.begin(), taken.end(),
            [](const Saved_setting &a, const Saved_setting &b) {
              return a.read_only != b.read_only ? b.read_only : a.name < b.name;
            });
  return taken;
}

Settings take_all_settings(Persisted_variables_cache *cache) {
  return take_settings(cache, [](const Saved_setting &) { return true; });
}

/** True if the cache has exactly this setting. */
bool cache_has_same(Persisted_variables_cache *cache,
                    const Saved_setting &setting) {
  if (setting.read_only) {
    auto *static_variables = cache->get_persisted_static_variables();
    const auto it = static_variables->find(setting.name);
    if (it == static_variables->end()) return false;
    st_persist_var variable = it->second;
    variable.key = it->first;
    return same_setting(to_saved_setting(variable, true), setting);
  }
  for (const auto &variable : *cache->get_persisted_dynamic_variables()) {
    if (same_setting(to_saved_setting(variable, false), setting)) return true;
  }
  return false;
}

/** Puts settings into the cache, in place of saved ones of the same name. */
void put_back_settings(Persisted_variables_cache *cache,
                       const Settings &settings) {
  const ulonglong now = my_micro_time();
  auto *static_variables = cache->get_persisted_static_variables();
  auto *dynamic_variables = cache->get_persisted_dynamic_variables();
  for (const auto &setting : settings) {
    static_variables->erase(setting.name);
    for (auto it = dynamic_variables->begin();
         it != dynamic_variables->end();) {
      if (it->key == setting.name)
        it = dynamic_variables->erase(it);
      else
        ++it;
    }
    const st_persist_var variable(
        setting.name, setting.value,
        setting.timestamp != 0 ? setting.timestamp : now, setting.user,
        setting.host, false);
    if (setting.read_only)
      (*static_variables)[setting.name] = variable;
    else
      dynamic_variables->insert(variable);
  }
}

/** Writes mysqld-auto.cnf. @return true on error */
bool write_persist_file(Persisted_variables_cache *cache) {
  bool error = false;
  DBUG_EXECUTE_IF("threadpool_saved_settings_persist_write_fails",
                  { return true; });

  /* Writing mysqld-auto.cnf needs a THD; none exists yet at startup. */
  THD *thd = current_thd;
  const bool new_thd = thd == nullptr;
  if (new_thd) {
    thd = new THD;
    thd->thread_stack = reinterpret_cast<char *>(&thd);
    thd->set_new_thread_id();
    thd->store_globals();
  }
  error = cache->flush_to_file();
  if (new_thd) {
    thd->release_resources();
    delete thd;
  }
  return error;
}

/**
  The first start with this feature: a saved setting belongs to the thread
  pool that has a variable of that name. Moves out the settings of the thread
  pool not in use.
*/
void sort_out_without_file(Persisted_variables_cache *cache) {
  Settings all = take_all_settings(cache);
  saved_settings.builtin_in_use = builtin_in_use_now;
  create_if_thread_pool_in_use = true;
  if (all.empty()) return;

  bool builtin_names = false;
  bool plugin_names = false;
  for (const auto &setting : all) {
    if (is_one_of(setting.name, builtin_only_names))
      builtin_names = true;
    else if (!is_one_of(setting.name, shared_names))
      plugin_names = true;
  }
  const bool shared_are_builtin = !plugin_names || builtin_names;

  Settings builtin;
  Settings plugin;
  for (auto &setting : all) {
    const bool is_builtin =
        is_one_of(setting.name, builtin_only_names) ||
        (is_one_of(setting.name, shared_names) && shared_are_builtin);
    (is_builtin ? builtin : plugin).push_back(std::move(setting));
  }

  LogErr(INFORMATION_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_FIRST_START,
         saved_settings_path.c_str(),
         static_cast<unsigned>(builtin.size() + plugin.size()),
         static_cast<unsigned>(builtin.size()),
         static_cast<unsigned>(plugin.size()));

  put_back_settings(cache, builtin_in_use_now ? builtin : plugin);
  Settings &moved_out = builtin_in_use_now ? plugin : builtin;
  write_saved_file = true;
  write_persist_file_needed = !moved_out.empty();
  saved_settings.of(!builtin_in_use_now) = std::move(moved_out);
}

/**
  Finishes a move that an earlier start did not finish: the file was written,
  mysqld-auto.cnf (step 2) or the file again (step 3) was not.
*/
void finish_earlier_move(Persisted_variables_cache *cache) {
  const bool builtin_was_in_use = saved_settings.builtin_in_use;
  const Settings &other = saved_settings.of(!builtin_was_in_use);
  Settings &moved_back = saved_settings.of(builtin_was_in_use);

  /* Copies of the settings kept for the other thread pool: step 2 not done. */
  const Settings copies = take_settings(
      cache, [&](const Saved_setting &s) { return contains_same(other, s); });
  if (copies.empty() && moved_back.empty()) return;

  bool step_2_done = copies.empty();
  if (step_2_done && other.empty()) {
    /* Nothing was moved out; step 2 wrote the settings moved back. */
    step_2_done = std::any_of(
        moved_back.begin(), moved_back.end(),
        [&](const Saved_setting &s) { return cache_has_same(cache, s); });
  }

  unsigned restored = 0;
  if (step_2_done) {
    moved_back.clear();
    write_saved_file = true;
  } else {
    put_back_settings(cache, moved_back);
    restored = static_cast<unsigned>(moved_back.size());
    /* The file keeps them until mysqld-auto.cnf has them. */
    write_persist_file_needed = true;
  }
  LogErr(INFORMATION_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_FINISHED,
         static_cast<unsigned>(copies.size()), saved_settings_path.c_str(),
         restored);
}

}  // namespace

bool threadpool_saved_settings_load(int argc, char **argv) {
  auto *cache = Persisted_variables_cache::get_instance();
  const std::string &persist_file = cache->get_persist_filename();
  auto directory_end = persist_file.find_last_of(FN_LIBCHAR);
#ifdef FN_LIBCHAR2
  const auto directory_end2 = persist_file.find_last_of(FN_LIBCHAR2);
  if (directory_end2 != std::string::npos &&
      (directory_end == std::string::npos || directory_end2 > directory_end))
    directory_end = directory_end2;
#endif
  saved_settings_path = (directory_end == std::string::npos
                             ? std::string{}
                             : persist_file.substr(0, directory_end + 1)) +
                        saved_settings_file_name;
  /*
    Also with --persisted-globals-load=OFF: mysqld-auto.cnf is read and written
    then too, only its values are not applied. Settings saved in that run must
    still end up with the thread pool they were saved for.
  */
  if (no_defaults) return false;
  loaded = true;

  builtin_in_use_now = builtin_thread_pool_requested(argc, argv, cache);

  const int error = read_saved_settings(saved_settings_path, &saved_settings);
  if (error == ENOENT) {
    sort_out_without_file(cache);
    return false;
  }
  if (error != 0) {
    if (information_only_run(argc, argv)) {
      LogErr(WARNING_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_CANNOT_READ,
             saved_settings_path.c_str(), error);
      loaded = false;
      return false;
    }
    LogErr(ERROR_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_CANNOT_READ,
           saved_settings_path.c_str(), error);
    return true;
  }

  finish_earlier_move(cache);

  const bool builtin_was_in_use = saved_settings.builtin_in_use;
  if (builtin_was_in_use == builtin_in_use_now) return false;

  Settings taken = take_all_settings(cache);
  Settings &restored = saved_settings.of(builtin_in_use_now);
  put_back_settings(cache, restored);

  LogErr(INFORMATION_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_SWITCHED,
         builtin_in_use_now ? in_use_value : not_in_use_value,
         static_cast<unsigned>(taken.size()), saved_settings_path.c_str(),
         static_cast<unsigned>(restored.size()));

  write_saved_file = true;
  if (!taken.empty() || !restored.empty()) write_persist_file_needed = true;
  /* restored stays in the file until mysqld-auto.cnf has it. */
  saved_settings.of(builtin_was_in_use) = std::move(taken);
  saved_settings.builtin_in_use = builtin_in_use_now;
  return false;
}

bool threadpool_saved_settings_store() {
  if (!loaded || is_help_or_validate_option()) return false;

  if (create_if_thread_pool_in_use && !write_saved_file &&
      (builtin_in_use_now ||
       plugin_is_ready({STRING_WITH_LEN("thread_pool")}, MYSQL_DAEMON_PLUGIN)))
    write_saved_file = true;

  /* 1. The file: from now on the move counts as done. */
  if (write_saved_file) {
    const int error = write_saved_settings(saved_settings_path, saved_settings);
    if (error != 0) {
      LogErr(ERROR_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_CANNOT_WRITE,
             saved_settings_path.c_str(), error);
      return true;
    }
  }
  DBUG_EXECUTE_IF("threadpool_saved_settings_crash_after_saved_file",
                  DBUG_SUICIDE(););
  if (!write_persist_file_needed) return false;

  /* 2. mysqld-auto.cnf. If it fails, the next start finishes the move. */
  if (write_persist_file(Persisted_variables_cache::get_instance())) {
    LogErr(ERROR_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_PERSIST_NOT_WRITTEN,
           saved_settings_path.c_str());
    return true;
  }
  DBUG_EXECUTE_IF("threadpool_saved_settings_crash_after_persist_file",
                  DBUG_SUICIDE(););

  /* 3. The file without the settings moved back. */
  Settings &moved_back = saved_settings.of(builtin_in_use_now);
  if (!moved_back.empty()) {
    moved_back.clear();
    DBUG_EXECUTE_IF("threadpool_saved_settings_second_write_fails",
                    { DBUG_SET("+d,threadpool_saved_settings_write_fails"); });
    const int error = write_saved_settings(saved_settings_path, saved_settings);
    if (error != 0) {
      LogErr(ERROR_LEVEL, ER_THREADPOOL_SAVED_SETTINGS_CANNOT_WRITE,
             saved_settings_path.c_str(), error);
      return true;
    }
  }
  return false;
}

bool threadpool_saved_settings_reset(THD *thd) {
  if (saved_settings_path.empty()) return false;

  Saved_settings on_disk;
  const int read_error = read_saved_settings(saved_settings_path, &on_disk);
  if (read_error == ENOENT) return false;
  if (read_error != 0) {
    char errbuf[MYSYS_STRERROR_SIZE];
    my_error(ER_ERROR_ON_READ, MYF(0), saved_settings_path.c_str(), read_error,
             my_strerror(errbuf, sizeof(errbuf), read_error));
    return true;
  }
  if (on_disk.builtin.empty() && on_disk.plugin.empty()) return false;

  bool read_only = false;
  for (const bool builtin_pool : {true, false}) {
    for (const auto &setting : on_disk.of(builtin_pool))
      read_only = read_only || setting.read_only;
  }
  if (check_priv(thd, read_only)) return true;

  /* What the server knows now, also if it did not read the file at start. */
  Saved_settings empty;
  empty.builtin_in_use = threadpool_enabled();
  const int write_error = write_saved_settings(saved_settings_path, empty);
  if (write_error != 0) {
    char errbuf[MYSYS_STRERROR_SIZE];
    my_error(ER_ERROR_ON_WRITE, MYF(0), saved_settings_path.c_str(),
             write_error, my_strerror(errbuf, sizeof(errbuf), write_error));
    return true;
  }
  return false;
}
