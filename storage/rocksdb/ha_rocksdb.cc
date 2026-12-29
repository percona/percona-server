/*
   Portions Copyright (c) 2016-Present, Facebook, Inc.
   Portions Copyright (c) 2012,2013 Monty Program Ab

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA */

#ifdef USE_PRAGMA_IMPLEMENTATION
#pragma implementation  // gcc: Class implementation
#endif

#define MYSQL_SERVER 1

/* The C++ file's header */
#include "./ha_rocksdb.h"

#ifdef TARGET_OS_LINUX
#include <errno.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#endif

/* C++ standard header files */
#include <inttypes.h>
#include <signal.h>
#include <unistd.h>
#include <algorithm>
#include <cassert>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

/* ICU header files */
#include <unicode/uregex.h>

/* MySQL includes */
#include "my_sys.h"
#include "mysql/thread_pool_priv.h"
#include "mysqld_error.h"
#include "mysys_err.h"
#include "scope_guard.h"
#include "sql-common/json_dom.h"
#include "sql/dd/cache/dictionary_client.h"  // dd::cache::Dictionary_client
#include "sql/dd/dd.h"                       // dd::get_dictionary
#include "sql/dd/dictionary.h"               // dd::Dictionary
#include "sql/debug_sync.h"
#include "sql/derror.h"
#include "sql/mysqld.h"
#include "sql/sql_audit.h"
#include "sql/sql_lex.h"
#include "sql/sql_partition.h"
#include "sql/sql_table.h"
#include "sql/sql_thd_internal_api.h"
#include "sql/strfunc.h"
#include "sql/table.h"
#include "sql/xa.h"

/* RocksDB includes */
#include "env/composite_env_wrapper.h"
#include "monitoring/histogram.h"
#include "rocksdb/compaction_filter.h"
#include "rocksdb/convenience.h"
#include "rocksdb/env.h"
#include "rocksdb/memory_allocator.h"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include "rocksdb/persistent_cache.h"
#include "rocksdb/rate_limiter.h"
#include "rocksdb/slice_transform.h"
#include "rocksdb/sst_file_manager.h"
#include "rocksdb/sst_file_reader.h"
#include "rocksdb/thread_status.h"
#include "rocksdb/trace_reader_writer.h"
#include "rocksdb/utilities/checkpoint.h"
#include "rocksdb/utilities/memory_util.h"
#include "rocksdb/utilities/options_util.h"
#include "rocksdb/utilities/sim_cache.h"
#include "rocksdb/utilities/write_batch_with_index.h"
#include "util/stop_watch.h"
#include "utilities/fault_injection_fs.h"
#include "utilities/transactions/transaction_base.h"

/* MyRocks includes */
#include "./event_listener.h"
#include "./ha_rocksdb_proto.h"
#include "./ha_rockspart.h"
#include "./logger.h"
#include "./rdb_bulk_load.h"
#include "./rdb_cf_manager.h"
#include "./rdb_cf_options.h"
#include "./rdb_converter.h"
#include "./rdb_datadic.h"
#include "./rdb_i_s.h"
#include "./rdb_index_merge.h"
#include "./rdb_iterator.h"
#include "./rdb_mutex_wrapper.h"
#include "./rdb_psi.h"
#include "./rdb_sst_partitioner_factory.h"
#include "./rdb_threads.h"
#include "./sql_dd.h"
#include "rdb_compact_filter.h"

#ifdef MYSQL_DYNAMIC_PLUGIN
// MySQL 8.0 logger service interface
static SERVICE_TYPE(registry) *reg_srv = nullptr;
SERVICE_TYPE(log_builtins) *log_bi = nullptr;
SERVICE_TYPE(log_builtins_string) *log_bs = nullptr;
#endif

namespace myrocks {

static st_global_stats global_stats;
static st_export_stats export_stats;
static st_memory_stats memory_stats;
static st_io_stall_stats io_stall_stats;
Rdb_compaction_stats compaction_stats;

const std::string DEFAULT_CF_NAME("default");
const std::string DEFAULT_SYSTEM_CF_NAME("__system__");
const std::string DEFAULT_TMP_CF_NAME("__tmp__");
const std::string DEFAULT_TMP_SYSTEM_CF_NAME("__tmp_system__");
const std::string PER_INDEX_CF_NAME("$per_index_cf");
static const std::string DEFAULT_SK_CF_NAME("default_sk");
const std::string TRUNCATE_TABLE_PREFIX("#truncate_tmp#");
static const std::string TMP_SCHEMA_NAME("#sqltmp");

static std::vector<std::string> rdb_tables_to_recalc;

static Rdb_exec_time st_rdb_exec_time;

static int mysql_value_to_bool(struct st_mysql_value *value,
                               bool *return_value);

/**
  Updates row counters based on the table type and operation type.
*/
void ha_rocksdb::update_row_stats(const operation_type &type, ulonglong count) {
  assert(type < ROWS_MAX);
  // Find if we are modifying system databases.
  if (table->s && m_tbl_def->m_is_mysql_system_table) {
    global_stats.system_rows[type].add(count);
  } else {
    global_stats.rows[type].add(count);
  }
}

void ha_rocksdb::inc_covered_sk_lookup() {
  global_stats.covered_secondary_key_lookups.inc();
}

static handler *rocksdb_create_handler(my_core::handlerton *hton,
                                       my_core::TABLE_SHARE *table_arg,
                                       bool partitioned,
                                       my_core::MEM_ROOT *mem_root);

static rocksdb::CompactRangeOptions getCompactRangeOptions(
    int concurrency = 0,
    rocksdb::BottommostLevelCompaction bottommost_level_compaction =
        rocksdb::BottommostLevelCompaction::kForceOptimized) {
  rocksdb::CompactRangeOptions compact_range_options;
  compact_range_options.bottommost_level_compaction =
      bottommost_level_compaction;
  compact_range_options.exclusive_manual_compaction = false;
  if (concurrency > 0) {
    compact_range_options.max_subcompactions = concurrency;
  }
  return compact_range_options;
}

///////////////////////////////////////////////////////////
// Parameters and settings
///////////////////////////////////////////////////////////
static char *rocksdb_default_cf_options = nullptr;
static char *rocksdb_override_cf_options = nullptr;
static char *rocksdb_update_cf_options = nullptr;
static bool rocksdb_use_default_sk_cf = false;
static bool rocksdb_allow_unsafe_alter = false;

///////////////////////////////////////////////////////////
// Globals
///////////////////////////////////////////////////////////
handlerton *rocksdb_hton;

static rocksdb::TransactionDB *rdb = nullptr;
static rocksdb::HistogramImpl *commit_latency_stats = nullptr;

static std::shared_ptr<rocksdb::Statistics> rocksdb_stats;
static std::shared_ptr<Rdb_tbl_prop_coll_factory> properties_collector_factory;

static Rdb_dict_manager_selector dict_manager;
static Rdb_cf_manager cf_manager;
static Rdb_ddl_manager ddl_manager;
static Rdb_hton_init_state hton_init_state;

/**
  MyRocks background thread control
  N.B. This is besides RocksDB's own background threads
       (@see rocksdb::CancelAllBackgroundWork())
*/

static Rdb_background_thread rdb_bg_thread;

static Rdb_index_stats_thread rdb_is_thread;

static Rdb_manual_compaction_thread rdb_mc_thread;

static Rdb_drop_index_thread rdb_drop_idx_thread;

static const char *rdb_get_error_messages(int error);

static void rocksdb_flush_all_memtables() {
  const Rdb_cf_manager &cf_manager = rdb_get_cf_manager();

  if (!cf_manager.is_initialized()) return;

  // RocksDB will fail the flush if the CF is deleted,
  // but here we don't handle return status
  for (const auto &cf_handle : cf_manager.get_all_cf()) {
    rdb->Flush(rocksdb::FlushOptions(), cf_handle.get());
  }
}

// A stub sysvar update function that does nothing. Used instead of nullptr to
// indicate that the sysvar is not read-only.
static void rocksdb_rw_sysvar_update_noop(THD *const, SYS_VAR *const,
                                          void *const, const void *const) {}

static int rocksdb_delete_column_family(THD *const /* thd */,
                                        struct SYS_VAR *const /* var */,
                                        void *const /* var_ptr */,
                                        struct st_mysql_value *const value) {
  assert(value != nullptr);

  char buff[STRING_BUFFER_USUAL_SIZE];
  int len = sizeof(buff);

  const char *const cf = value->val_str(value, buff, &len);
  if (cf == nullptr) return HA_EXIT_SUCCESS;

  std::string cf_name = std::string(cf);
  // Forbid to remove these built-in CFs. The temporary-table CFs are in use
  // by cached ids and handles while the server runs.
  if (cf_name == DEFAULT_SYSTEM_CF_NAME || cf_name == DEFAULT_CF_NAME ||
      cf_name == DEFAULT_TMP_CF_NAME || cf_name == DEFAULT_TMP_SYSTEM_CF_NAME ||
      cf_name.empty() ||
      (cf_name == DEFAULT_SK_CF_NAME && rocksdb_use_default_sk_cf)) {
    my_error(ER_CANT_DROP_CF, MYF(0), cf);
    return HA_EXIT_FAILURE;
  }

  auto &cf_manager = rdb_get_cf_manager();
  int ret = 0;

  {
    auto local_dict_manager = dict_manager.get_dict_manager_selector_non_const(
        false /*is_tmp_table*/);
    std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
    ret = cf_manager.drop_cf(&ddl_manager, local_dict_manager, cf_name);
  }

  if (ret == HA_EXIT_SUCCESS) {
    rdb_drop_idx_thread.signal();
  } else {
    my_error(ER_CANT_DROP_CF, MYF(0), cf);
  }

  return ret;
}

///////////////////////////////////////////////////////////
// Hash map: table name => open table handler
///////////////////////////////////////////////////////////

namespace  // anonymous namespace = not visible outside this source file
{

class Rdb_open_tables_map {
 private:
  /* Hash table used to track the handlers of open tables */
  std::unordered_map<std::string, Rdb_table_handler *> m_table_map;

  /* The mutex used to protect the hash table */
  mutable Rds_mysql_mutex m_mutex;

 public:
  void init() {
    m_table_map.clear();
    m_mutex.init(rdb_psi_open_tbls_mutex_key, MY_MUTEX_INIT_FAST);
  }

  void free() {
    m_table_map.clear();
    m_mutex.destroy();
  }

  size_t count() { return m_table_map.size(); }

  Rdb_table_handler *get_table_handler(const char *const table_name);
  void release_table_handler(Rdb_table_handler *const table_handler);

  std::vector<std::string> get_table_names(void) const;
};

}  // anonymous namespace

static Rdb_open_tables_map rdb_open_tables;

static std::string rdb_normalize_dir(std::string dir) {
  while (dir.size() > 0 && dir.back() == '/') {
    dir.resize(dir.size() - 1);
  }
  return dir;
}

static int rocksdb_create_checkpoint(const char *checkpoint_dir_raw) {
  assert(checkpoint_dir_raw);

  const auto checkpoint_dir = rdb_normalize_dir(checkpoint_dir_raw);
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "creating checkpoint in directory: %s\n",
                  checkpoint_dir.c_str());
  rocksdb::Checkpoint *checkpoint;
  auto status = rocksdb::Checkpoint::Create(rdb, &checkpoint);
  if (status.ok()) {
    RDB_CRASH_POINT("checkpoint");
    status = checkpoint->CreateCheckpoint(checkpoint_dir.c_str());
    delete checkpoint;
    if (status.ok()) {
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "created checkpoint in directory: %s\n",
                      checkpoint_dir.c_str());
      return HA_EXIT_SUCCESS;
    } else {
      my_error(ER_GET_ERRMSG, MYF(0), status.code(), status.ToString().c_str(),
               rocksdb_hton_name);
    }
  } else {
    my_error(ER_GET_ERRMSG, MYF(0), status.code(), status.ToString().c_str(),
             rocksdb_hton_name);
  }

  return HA_EXIT_FAILURE;
}

static int rocksdb_remove_checkpoint(const char *checkpoint_dir_raw) {
  const auto checkpoint_dir = rdb_normalize_dir(checkpoint_dir_raw);
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "deleting temporary checkpoint in directory : %s\n",
                  checkpoint_dir.c_str());
  const auto status = rocksdb::DestroyDB(checkpoint_dir, rocksdb::Options());
  if (status.ok()) {
    return HA_EXIT_SUCCESS;
  }
  my_error(ER_GET_ERRMSG, MYF(0), status.code(), status.ToString().c_str(),
           rocksdb_hton_name);
  return HA_EXIT_FAILURE;
}

static int rocksdb_create_checkpoint_validate(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const save MY_ATTRIBUTE((__unused__)),
    struct st_mysql_value *const value) {
  char buf[FN_REFLEN];
  int len = sizeof(buf);
  const char *const checkpoint_dir_raw = value->val_str(value, buf, &len);
  if (checkpoint_dir_raw) {
    return rocksdb_create_checkpoint(checkpoint_dir_raw);
  }
  return HA_EXIT_FAILURE;
}

static int rocksdb_create_temporary_checkpoint_validate(
    THD *const thd, struct SYS_VAR *const var, void *const save,
    struct st_mysql_value *const value);

static void rocksdb_disable_file_deletions_update(
    my_core::THD *const thd, my_core::SYS_VAR *const /* unused */,
    void *const var_ptr, const void *const save);

static void rocksdb_max_compaction_history_update(
    my_core::THD *const thd, my_core::SYS_VAR *const /* unused */,
    void *const var_ptr, const void *const save);

static rocksdb::Status delete_range(rocksdb::ColumnFamilyHandle *cfh,
                                    const rocksdb::Range &range);

static int rocksdb_force_flush_memtable_now(
    THD *const thd, struct SYS_VAR *const var, void *const var_ptr,
    struct st_mysql_value *const value) {
  bool parsed_value = false;
  if (mysql_value_to_bool(value, &parsed_value) != 0) {
    return 1;
  } else if (!parsed_value) {
    // Setting to OFF is a no-op and this supports mtr tests
    return HA_EXIT_SUCCESS;
  }

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Manual memtable flush.");
  rocksdb_flush_all_memtables();
  return HA_EXIT_SUCCESS;
}

static int rocksdb_compact_lzero() {
  // NO_LINT_DEBUG
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "RocksDB: compact L0.");

  const Rdb_cf_manager &cf_manager = rdb_get_cf_manager();
  rocksdb::CompactionOptions c_options = rocksdb::CompactionOptions();
  rocksdb::ColumnFamilyMetaData metadata;
  rocksdb::ColumnFamilyDescriptor cf_descr;

  static constexpr int max_attempts = 3;
  int i, num_errors = 0;

  for (const auto &cf_handle : cf_manager.get_all_cf()) {
    for (i = 0; i < max_attempts; i++) {
      rdb->GetColumnFamilyMetaData(cf_handle.get(), &metadata);
      cf_handle->GetDescriptor(&cf_descr);
      c_options.output_file_size_limit = cf_descr.options.target_file_size_base;

      // Lets RocksDB use the configured compression for this level
      c_options.compression = rocksdb::kDisableCompressionOption;

      uint64_t base_level;
      if (!rdb->GetIntProperty(cf_handle.get(),
                               rocksdb::DB::Properties::kBaseLevel,
                               &base_level)) {
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: compact L0 cannot get base level");
        break;
      }

      if (base_level == 0) {
        LogPluginErrMsg(
            ERROR_LEVEL, ER_LOG_PRINTF_MSG,
            "MyRocks: compact L0 cannot flush to base level when 0");
        break;
      }

      assert(metadata.levels[0].level == 0);
      std::vector<std::string> file_names;
      for (const auto &file : metadata.levels[0].files) {
        file_names.emplace_back(file.db_path + file.name);
      }

      if (file_names.empty()) {
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: no files in L0");
        break;
      }

      rocksdb::Status s;
      s = rdb->CompactFiles(c_options, cf_handle.get(), file_names, base_level);

      if (!s.ok()) {
        std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
            cf_manager.get_cf(cf_handle->GetID());

        // If the CF handle has been removed from cf_manager, it is not an
        // error. We are done with this CF and proceed to the next CF.
        if (!cfh) {
          LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                          "cf %s has been dropped during CompactFiles.",
                          cf_handle->GetName().c_str());
          break;
        }

        // Due to a race, it's possible for CompactFiles to collide
        // with auto compaction, causing an error to return
        // regarding file not found. In that case, retry.
        if (s.IsInvalidArgument()) {
          continue;
        }

        if (!s.ok() && !s.IsAborted()) {
          rdb_handle_io_error(s, RDB_IO_ERROR_GENERAL);
          return HA_EXIT_FAILURE;
        }
        break;
      }
    }
    if (i == max_attempts) {
      num_errors++;
    }
  }

  return num_errors == 0 ? HA_EXIT_SUCCESS : HA_EXIT_FAILURE;
}

static int rocksdb_compact_lzero_now(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)),
    struct st_mysql_value *const value) {
  bool parsed_value = false;

  if (mysql_value_to_bool(value, &parsed_value) != 0) {
    return 1;
  } else if (!parsed_value) {
    // Setting to OFF is a no-op and this supports mtr tests
    return HA_EXIT_SUCCESS;
  }

  return rocksdb_compact_lzero();
}

static int rocksdb_force_flush_memtable_and_lzero_now(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)),
    struct st_mysql_value *const value) {
  bool parsed_value = false;

  if (mysql_value_to_bool(value, &parsed_value) != 0) {
    return 1;
  } else if (!parsed_value) {
    // Setting to OFF is a no-op and this supports mtr tests
    return HA_EXIT_SUCCESS;
  }

  // NO_LINT_DEBUG
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "RocksDB: Manual memtable and L0 flush.");
  rocksdb_flush_all_memtables();

  // Try to avoid https://github.com/facebook/mysql-5.6/issues/1200
  my_sleep(1000000);

  return rocksdb_compact_lzero();
}

static int rocksdb_cancel_manual_compactions(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)),
    struct st_mysql_value *const value MY_ATTRIBUTE((__unused__))) {
  rdb_mc_thread.cancel_all_pending_manual_compaction_requests();
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "RocksDB: Stopping all Manual Compactions.");
  rdb->GetBaseDB()->DisableManualCompaction();
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "RocksDB: Enabling Manual Compactions.");
  rdb->GetBaseDB()->EnableManualCompaction();
  return HA_EXIT_SUCCESS;
}

static void rocksdb_drop_index_wakeup_thread(
    my_core::THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save);

static bool rocksdb_pause_background_work = false;
static Rds_mysql_mutex rdb_block_cache_resize_mutex;
static Rds_mysql_mutex rdb_bottom_pri_background_compactions_resize_mutex;

/*
  Serialises the IngestExternalFiles() calls of bulk loads (PS-10353).

  RocksDB registers every ingestion job as one pseudo-compaction per output
  level that spans the whole key range of all the files of the job
  (ExternalSstFileIngestionJob::RegisterRange() in
  rocksdb/db/external_sst_file_ingestion_job.cc:542, called from
  DBImpl::IngestExternalFiles() in rocksdb/db/db_impl/db_impl.cc:6047, at
  RocksDB commit bbf8e6f42). The index ids of a table are not contiguous (ADD
  INDEX, partitions), so the files of two concurrent bulk loads can interleave
  without overlapping, and each job then sees the range of the other as a
  running compaction. It cannot place its files at Lmax and is refused with
  "Global seqno is required, but disabled"
  (external_sst_file_ingestion_job.cc:1146), because MyRocks ingests with
  allow_global_seqno=false. Running one ingest at a time removes this.

  The mutex is held only around the IngestExternalFiles() calls, never across
  the compactions, memtable flushes and backoff sleeps of the ingest retry
  (ingest_bulk_load_files()), so each wait is short: the sessions ahead hold it
  for one IngestExternalFiles() call each (which itself may wait for a write
  stall inside RocksDB). The wait is not killable.

  Lock order: the caller may hold MDL and no MyRocks mutex
  (Rdb_bulk_load_manager::m_mutex, the transaction list, dictionary and
  drop-index mutexes are all released before commit_bulk_load() ingests).
  Inside the mutex RocksDB takes its DB mutex and may call
  Rdb_event_listener::OnExternalFileIngested() and
  Rdb_sst_partitioner_factory::CreatePartitioner(), which take the
  Rdb_ddl_manager rwlock or the partitioner index-id mutex, never this mutex;
  no holder of those locks waits for this mutex. Nothing inside the ingest waits
  for MDL.
*/
static Rds_mysql_mutex rdb_bulk_load_ingest_mutex;

static void rocksdb_set_pause_background_work(
    my_core::THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  const bool pause_requested = *static_cast<const bool *>(save);
  if (rocksdb_pause_background_work != pause_requested) {
    if (pause_requested) {
      rdb->PauseBackgroundWork();
    } else {
      rdb->ContinueBackgroundWork();
    }
    rocksdb_pause_background_work = pause_requested;
  }
}

static void rocksdb_set_compaction_options(THD *thd, struct SYS_VAR *var,
                                           void *var_ptr, const void *save);

static void rocksdb_set_table_stats_sampling_pct(THD *thd, struct SYS_VAR *var,
                                                 void *var_ptr,
                                                 const void *save);

static void rocksdb_update_table_stats_use_table_scan(
    THD *const /* thd */, struct SYS_VAR *const /* var */, void *const var_ptr,
    const void *const save);

static void rocksdb_update_table_stats_skip_system_cf(
    THD *const /* thd */, struct SYS_VAR *const /* var */, void *const var_ptr,
    const void *const save) {
  bool old_val = *static_cast<const bool *>(var_ptr);
  bool new_val = *static_cast<const bool *>(save);

  if (old_val == new_val) {
    return;
  }

  if (properties_collector_factory) {
    properties_collector_factory->SetSkipSystemCF(new_val);
  }

  *static_cast<bool *>(var_ptr) = new_val;
}

static int rocksdb_index_stats_thread_renice(
    THD *const /* thd */, struct SYS_VAR *const /* var */, void *const save,
    struct st_mysql_value *const value);

static void rocksdb_set_rate_limiter_bytes_per_sec(THD *thd,
                                                   struct SYS_VAR *var,
                                                   void *var_ptr,
                                                   const void *save);

static void rocksdb_set_sst_mgr_rate_bytes_per_sec(THD *thd,
                                                   struct SYS_VAR *var,
                                                   void *var_ptr,
                                                   const void *save);

static void rocksdb_set_max_trash_db_ratio_pct(THD *thd, struct SYS_VAR *var,
                                               void *var_ptr, const void *save);

static void rocksdb_set_delayed_write_rate(THD *thd, struct SYS_VAR *var,
                                           void *var_ptr, const void *save);

static void rocksdb_set_max_latest_deadlocks(THD *thd, struct SYS_VAR *var,
                                             void *var_ptr, const void *save);

static int rocksdb_validate_update_cf_options(THD *thd, struct SYS_VAR *var,
                                              void *save,
                                              st_mysql_value *value);

static void rocksdb_set_update_cf_options(THD *thd, struct SYS_VAR *var,
                                          void *var_ptr, const void *save);

static int rocksdb_check_bulk_load(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static int rocksdb_check_bulk_load_allow_unsorted(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static int rocksdb_check_bulk_load_fail_if_not_bottommost_level(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static int rocksdb_check_bulk_load_use_sst_partitioner(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static int rocksdb_check_bulk_load_unique_key_check(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static void rocksdb_set_max_background_jobs(THD *thd, struct SYS_VAR *const var,
                                            void *const var_ptr,
                                            const void *const save);
static void rocksdb_set_max_background_compactions(THD *thd,
                                                   struct SYS_VAR *const var,
                                                   void *const var_ptr,
                                                   const void *const save);

static void rocksdb_set_bytes_per_sync(THD *thd, struct SYS_VAR *const var,
                                       void *const var_ptr,
                                       const void *const save);
static void rocksdb_set_wal_bytes_per_sync(THD *thd, struct SYS_VAR *const var,
                                           void *const var_ptr,
                                           const void *const save);
static int rocksdb_validate_set_block_cache_size(THD *thd,
                                                 struct SYS_VAR *const var,
                                                 void *var_ptr,
                                                 struct st_mysql_value *value);
static int rocksdb_tracing(THD *const thd MY_ATTRIBUTE((__unused__)),
                           struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
                           void *const save, struct st_mysql_value *const value,
                           bool trace_block_cache_access = true);
static int rocksdb_validate_max_bottom_pri_background_compactions(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *var_ptr,
    struct st_mysql_value *value);
static int handle_rocksdb_corrupt_data_error(THD *thd);
//////////////////////////////////////////////////////////////////////////////
// Options definitions
//////////////////////////////////////////////////////////////////////////////
static const constexpr ulong RDB_MAX_LOCK_WAIT_SECONDS = 1024 * 1024 * 1024;
static const constexpr ulong RDB_MAX_ROW_LOCKS = 1024 * 1024 * 1024;
static const constexpr ulong RDB_DEFAULT_ROW_LOCKS = 1024 * 1024;
static const constexpr ulong RDB_DEFAULT_BULK_LOAD_SIZE = 1000;
static const constexpr int RDB_DEFAULT_MAX_BACKGROUND_JOBS = 2;
static const constexpr ulong RDB_DEFAULT_BLOCK_SIZE = 0x4000;  // 16K
static const constexpr ulong RDB_DEFAULT_MAX_TOTAL_WAL_SIZE =
    0x80000000;  // 2GB
static const constexpr ulong RDB_DEFAULT_TABLE_CACHE_NUMSHARDBITS = 6;
static const constexpr ulong RDB_MAX_BULK_LOAD_SIZE = 1024 * 1024 * 1024;
static const constexpr size_t RDB_DEFAULT_MERGE_BUF_SIZE = 64 * 1024 * 1024;
static const constexpr size_t RDB_MIN_MERGE_BUF_SIZE = 100;
static const constexpr size_t RDB_DEFAULT_MERGE_COMBINE_READ_SIZE =
    1024 * 1024 * 1024;
static const constexpr size_t RDB_MIN_MERGE_COMBINE_READ_SIZE = 100;
static const constexpr size_t RDB_DEFAULT_MERGE_TMP_FILE_REMOVAL_DELAY = 0;
static const constexpr size_t RDB_MIN_MERGE_TMP_FILE_REMOVAL_DELAY = 0;
static const constexpr int64 RDB_DEFAULT_BLOCK_CACHE_SIZE = 512 * 1024 * 1024;
static const constexpr int64 RDB_MIN_BLOCK_CACHE_SIZE = 1024;
static const constexpr int RDB_MAX_CHECKSUMS_PCT = 100;
static const constexpr uint32_t
    RDB_DEFAULT_FORCE_COMPUTE_MEMTABLE_STATS_CACHETIME = 60 * 1000 * 1000;
static const constexpr ulong RDB_DEADLOCK_DETECT_DEPTH = 50;
static const constexpr uint ROCKSDB_MAX_BOTTOM_PRI_BACKGROUND_COMPACTIONS = 64;
static const constexpr uint64_t RDB_DEFAULT_MAX_COMPACTION_HISTORY = 64;

static long long rocksdb_block_cache_size = RDB_DEFAULT_BLOCK_CACHE_SIZE;
static long long rocksdb_sim_cache_size = 0;
static bool rocksdb_use_hyper_clock_cache = false;
static bool rocksdb_charge_memory = false;
static bool rocksdb_use_write_buffer_manager = false;
static double rocksdb_cache_high_pri_pool_ratio = 0.0;
static unsigned long long rocksdb_max_trash_db_ratio_pct =
    DEFAULT_MAX_TRASH_DB_RATIO_PCT;
static bool rocksdb_cache_dump = false;
/* Use unsigned long long instead of uint64_t because of MySQL compatibility */
static unsigned long long  // NOLINT(runtime/int)
    rocksdb_rate_limiter_bytes_per_sec = 0;
static unsigned long long  // NOLINT(runtime/int)
    rocksdb_sst_mgr_rate_bytes_per_sec = DEFAULT_SST_MGR_RATE_BYTES_PER_SEC;
static uint32_t rocksdb_max_latest_deadlocks = RDB_DEADLOCK_DETECT_DEPTH;
static unsigned long  // NOLINT(runtime/int)
    rocksdb_persistent_cache_size_mb = 0;
static ulong rocksdb_info_log_level = rocksdb::InfoLogLevel::ERROR_LEVEL;
static char *rocksdb_wal_dir = nullptr;
static char *rocksdb_persistent_cache_path = nullptr;
static char *rocksdb_wsenv_path = nullptr;
static bool rocksdb_use_io_uring = false;
static ulong rocksdb_index_type =
    rocksdb::BlockBasedTableOptions::kBinarySearch;
static uint32_t rocksdb_flush_log_at_trx_commit = 1;
static uint32_t rocksdb_debug_optimizer_n_rows = 0;
static bool rocksdb_force_compute_memtable_stats = true;
static uint32_t rocksdb_force_compute_memtable_stats_cachetime =
    RDB_DEFAULT_FORCE_COMPUTE_MEMTABLE_STATS_CACHETIME;
static bool rocksdb_debug_optimizer_no_zero_cardinality = true;
static uint32_t rocksdb_debug_cardinality_multiplier = 0;
static uint32_t rocksdb_wal_recovery_mode =
    static_cast<uint32_t>(rocksdb::WALRecoveryMode::kPointInTimeRecovery);
static bool rocksdb_track_and_verify_wals_in_manifest = true;
static uint32_t rocksdb_stats_level = 0;
static char *rocksdb_compact_cf_name = nullptr;
static char *rocksdb_delete_cf_name = nullptr;
static char *rocksdb_checkpoint_name = nullptr;
static char *rocksdb_block_cache_trace_options_str = nullptr;
static char *rocksdb_trace_options_str = nullptr;
static bool rocksdb_signal_drop_index_thread = false;
static bool rocksdb_ignore_unknown_options = true;
static bool rocksdb_collect_sst_properties = true;
static bool rocksdb_force_flush_memtable_now_var = true;
static bool rocksdb_force_flush_memtable_and_lzero_now_var = false;
static bool rocksdb_compact_lzero_now_var = false;
static bool rocksdb_debug_unsynced_data_loss = false;
#ifndef NDEBUG
/* Set when rocksdb_debug_unsynced_data_loss wrapped the file system. */
static std::shared_ptr<rocksdb::FaultInjectionTestFS> rdb_unsynced_loss_fs;
#endif
static bool rocksdb_cancel_manual_compactions_var = false;
static bool rocksdb_enable_ttl = true;
static bool rocksdb_enable_ttl_read_filtering = true;
static int rocksdb_debug_ttl_rec_ts = 0;
static int rocksdb_debug_ttl_snapshot_ts = 0;
static int rocksdb_debug_ttl_read_filter_ts = 0;
static bool rocksdb_debug_ttl_ignore_pk = false;
static bool rocksdb_reset_stats = false;
static uint64_t rocksdb_compaction_sequential_deletes = 0;
static uint64_t rocksdb_compaction_sequential_deletes_window = 0;
static long long rocksdb_compaction_sequential_deletes_file_size = 0LL;
#if defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) && ROCKSDB_INCLUDE_VALIDATE_TABLES
static uint32_t rocksdb_validate_tables = 1;
#endif  // defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) &&
        // ROCKSDB_INCLUDE_VALIDATE_TABLES
static char *rocksdb_datadir = nullptr;
static int rocksdb_max_bottom_pri_background_compactions = 0;
static int rocksdb_block_cache_numshardbits = -1;
static uint32_t rocksdb_table_stats_sampling_pct =
    RDB_DEFAULT_TBL_STATS_SAMPLE_PCT;
static uint32_t rocksdb_table_stats_recalc_threshold_pct = 10;
static unsigned long long rocksdb_table_stats_recalc_threshold_count = 100ul;
static bool rocksdb_table_stats_use_table_scan = 0;
static bool rocksdb_table_stats_skip_system_cf = false;
static int32_t rocksdb_table_stats_background_thread_nice_value =
    THREAD_PRIO_MAX;
static unsigned long long rocksdb_table_stats_max_num_rows_scanned = 0ul;
static bool rocksdb_enable_bulk_load_api = true;
static bool rocksdb_skip_bulk_load_notify_ddl = false;
static uint rocksdb_bulk_load_history_size = RDB_BULK_LOAD_HISTORY_DEFAULT_SIZE;
static bool rocksdb_enable_remove_orphaned_dropped_cfs = true;
static bool rpl_skip_tx_api_var = false;
static bool rocksdb_print_snapshot_conflict_queries = false;
static bool rocksdb_allow_to_start_after_corruption = false;
static ulong rocksdb_write_policy = rocksdb::TxnDBWritePolicy::WRITE_COMMITTED;
static char *rocksdb_read_free_rpl_tables;
std::mutex rocksdb_read_free_rpl_tables_mutex;
#if defined(HAVE_PSI_INTERFACE)
Regex_list_handler rdb_read_free_regex_handler(key_rwlock_read_free_rpl_tables);
#else
Regex_list_handler rdb_read_free_regex_handler;
#endif
enum read_free_rpl_type { OFF = 0, PK_ONLY, PK_SK };
static ulong rocksdb_read_free_rpl = read_free_rpl_type::OFF;
enum corrupt_data_action { ERROR = 0, ABORT_SERVER, WARNING };
static ulong rocksdb_corrupt_data_action = corrupt_data_action::ERROR;
enum invalid_create_option_action { LOG = 0, PUSH_WARNING, PUSH_ERROR };
static ulong rocksdb_invalid_create_option_action =
    invalid_create_option_action::LOG;
enum class io_error_action : ulong { ABORT_SERVER = 0, IGNORE_ERROR };
static ulong rocksdb_io_error_action =
    static_cast<ulong>(io_error_action::ABORT_SERVER);
static uint32_t rocksdb_stats_recalc_rate = 0;
static bool rocksdb_no_create_column_family = false;
static uint32_t rocksdb_debug_manual_compaction_delay = 0;
static uint32_t rocksdb_max_manual_compactions = 0;
static bool rocksdb_rollback_on_timeout = false;
static bool rocksdb_enable_insert_with_update_caching = true;
/* Use unsigned long long instead of uint64_t because of MySQL compatibility */
static unsigned long long rocksdb_max_compaction_history = 0;
static bool rocksdb_skip_locks_if_skip_unique_check = false;
static bool rocksdb_alter_column_default_inplace = false;
static bool rocksdb_alter_table_comment_inplace = false;
static bool rocksdb_partial_index_blind_delete = true;
bool rocksdb_partial_index_ignore_killed = true;
bool rocksdb_enable_instant_ddl = false;
bool rocksdb_enable_instant_ddl_for_append_column = false;
bool rocksdb_enable_instant_ddl_for_column_default_changes = false;
bool rocksdb_enable_instant_ddl_for_table_comment_changes = false;
bool rocksdb_enable_instant_ddl_for_drop_index_changes = false;
bool rocksdb_column_default_value_as_expression = true;
bool rocksdb_enable_tmp_table = false;
bool rocksdb_enable_delete_range_for_drop_index = false;
unsigned long long rocksdb_converter_record_cached_length = 0;
static bool rocksdb_debug_skip_bloom_filter_check_on_iterator_bounds = 0;
char max_timestamp_uint64[ROCKSDB_SIZEOF_TTL_RECORD];
static unsigned long long rocksdb_write_batch_mem_free_threshold = 0;

enum file_checksums_type {
  CHECKSUMS_OFF = 0,
  CHECKSUMS_WRITE_ONLY,
  CHECKSUMS_WRITE_AND_VERIFY
};
static ulong rocksdb_file_checksums = file_checksums_type::CHECKSUMS_OFF;

static std::atomic<uint64_t> rocksdb_row_lock_deadlocks(0);
static std::atomic<uint64_t> rocksdb_row_lock_wait_timeouts(0);
static std::atomic<uint64_t> rocksdb_snapshot_conflict_errors(0);
static std::atomic<uint64_t> rocksdb_bulk_load_ingest_retried(0);
static std::atomic<uint64_t> rocksdb_bulk_load_ingest_retry_exhausted(0);
static std::atomic<uint64_t> rocksdb_wal_group_syncs(0);
static std::atomic<uint64_t> rocksdb_manual_compactions_processed(0);
static std::atomic<uint64_t> rocksdb_manual_compactions_cancelled(0);
static std::atomic<uint64_t> rocksdb_manual_compactions_running(0);
static std::atomic<uint64_t> rocksdb_manual_compactions_pending(0);
#ifndef NDEBUG
static std::atomic<uint64_t> rocksdb_num_get_for_update_calls(0);
#endif

std::atomic<uint64_t> rocksdb_partial_index_groups_sorted(0);
std::atomic<uint64_t> rocksdb_partial_index_groups_materialized(0);
std::atomic<uint64_t> rocksdb_partial_index_rows_sorted(0);
std::atomic<uint64_t> rocksdb_partial_index_rows_materialized(0);

// RocksDB contracts
extern "C" {
bool RocksDbIOUringEnable() { return rocksdb_use_io_uring; }
}

static int rocksdb_trace_block_cache_access(
    THD *const thd, struct SYS_VAR *const var, void *const save,
    struct st_mysql_value *const value) {
  return rocksdb_tracing(thd, var, save, value,
                         /* trace_block_cache_accecss = */ true);
}

static int rocksdb_trace_queries(THD *const thd, struct SYS_VAR *const var,
                                 void *const save,
                                 struct st_mysql_value *const value) {
  return rocksdb_tracing(thd, var, save, value,
                         /* trace_block_cache_accecss = */ false);
}

static int rocksdb_tracing(THD *const thd MY_ATTRIBUTE((__unused__)),
                           struct SYS_VAR *const var, void *const save,
                           struct st_mysql_value *const value,
                           bool trace_block_cache_access) {
  int len = 0;
  const char *const trace_opt_str_raw = value->val_str(value, nullptr, &len);
  if (trace_opt_str_raw == nullptr) {
    return HA_EXIT_FAILURE;
  }

  std::string trace_folder =
      trace_block_cache_access ? "/block_cache_traces" : "/queries_traces";
  rocksdb::Status s;
  if (rdb == nullptr) {
    return HA_EXIT_FAILURE;
  }
  int rc __attribute__((__unused__));
  std::string trace_opt_str(trace_opt_str_raw);
  if (trace_opt_str.empty()) {
    // End tracing block cache accesses or queries.
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Stop tracing block cache accesses or queries.\n");
    s = trace_block_cache_access ? rdb->EndBlockCacheTrace() : rdb->EndTrace();

    if (!s.ok()) {
      rc = ha_rocksdb::rdb_error_to_mysql(s);
      return HA_EXIT_FAILURE;
    }
    *static_cast<const char **>(save) = trace_opt_str_raw;
    return HA_EXIT_SUCCESS;
  }

  // Start tracing block cache accesses or queries.
  std::stringstream ss(trace_opt_str);
  std::vector<std::string> trace_opts_strs;
  while (ss.good()) {
    std::string substr;
    getline(ss, substr, ':');
    trace_opts_strs.push_back(substr);
  }
  rocksdb::TraceOptions trace_opt;
  try {
    if (trace_opts_strs.size() != 3) {
      throw std::invalid_argument("Incorrect number of arguments.");
    }
    trace_opt.sampling_frequency = std::stoull(trace_opts_strs[0]);
    trace_opt.max_trace_file_size = std::stoull(trace_opts_strs[1]);
  } catch (const std::exception &e) {
    LogPluginErrMsg(
        INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
        "Failed to parse trace option string: %s. The correct "
        "format is sampling_frequency:max_trace_file_size:trace_file_name. "
        "sampling_frequency and max_trace_file_size are positive integers. "
        "The block accesses or quries are saved to the "
        "rocksdb_datadir%s/trace_file_name.\n",
        trace_opt_str.c_str(), trace_folder.c_str());
    return HA_EXIT_FAILURE;
  }
  const std::string &trace_file_name = trace_opts_strs[2];
  if (trace_file_name.find('/') != std::string::npos) {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Start tracing failed (trace option string: %s). The file "
                    "name contains directory separator.\n",
                    trace_opt_str.c_str());
    return HA_EXIT_FAILURE;
  }
  const std::string trace_dir = std::string(rocksdb_datadir) + trace_folder;
  s = rdb->GetEnv()->CreateDirIfMissing(trace_dir);
  if (!s.ok()) {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Start tracing failed (trace option string: %s). Failed to "
                    "create the trace directory %s: %s\n",
                    trace_opt_str.c_str(), trace_dir.c_str(),
                    s.ToString().c_str());
    return HA_EXIT_FAILURE;
  }
  const auto trace_file_path = rdb_concat_paths(trace_dir, trace_file_name);
  s = rdb->GetEnv()->FileExists(trace_file_path);
  if (s.ok() || !s.IsNotFound()) {
    LogPluginErrMsg(
        INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
        "Start tracing failed (trace option string: %s). The trace "
        "file either already exists or we encountered an error "
        "when calling rdb->GetEnv()->FileExists. The returned status string "
        "is: %s\n",
        trace_opt_str.c_str(), s.ToString().c_str());
    return HA_EXIT_FAILURE;
  }
  std::unique_ptr<rocksdb::TraceWriter> trace_writer;
  const rocksdb::EnvOptions env_option(rdb->GetDBOptions());
  s = rocksdb::NewFileTraceWriter(rdb->GetEnv(), env_option, trace_file_path,
                                  &trace_writer);
  if (!s.ok()) {
    rc = ha_rocksdb::rdb_error_to_mysql(s);
    return HA_EXIT_FAILURE;
  }
  if (trace_block_cache_access) {
    s = rdb->StartBlockCacheTrace(trace_opt, std::move(trace_writer));
  } else {
    s = rdb->StartTrace(trace_opt, std::move(trace_writer));
  }
  if (!s.ok()) {
    rc = ha_rocksdb::rdb_error_to_mysql(s);
    return HA_EXIT_FAILURE;
  }
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Start tracing block cache accesses or queries. Sampling "
                  "frequency: %" PRIu64
                  ", "
                  "Maximum trace file size: %" PRIu64 ", Trace file path %s.\n",
                  trace_opt.sampling_frequency, trace_opt.max_trace_file_size,
                  trace_file_path.c_str());
  // Save the trace option.
  *static_cast<const char **>(save) = trace_opt_str_raw;
  return HA_EXIT_SUCCESS;
}

static int handle_rocksdb_corrupt_data_error(THD *thd) {
  switch (rocksdb_corrupt_data_action) {
    case corrupt_data_action::ABORT_SERVER:
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Aborting on HA_ERR_ROCKSDB_CORRUPT_DATA error.");
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failed query - db: %s , query: %s", thd->db().str,
                      thd->query().str);
      rdb_persist_corruption_marker();
      abort();
    case corrupt_data_action::WARNING:
      LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                      "Hit error HA_ERR_ROCKSDB_CORRUPT_DATA.");
      return 0;
    default:
      return HA_ERR_ROCKSDB_CORRUPT_DATA;
  }
}

static std::unique_ptr<rocksdb::DBOptions> rdb_init_rocksdb_db_options(void) {
  auto o = std::unique_ptr<rocksdb::DBOptions>(new rocksdb::DBOptions());

  o->create_if_missing = true;
  o->listeners.push_back(std::make_shared<Rdb_event_listener>(&ddl_manager));
  o->info_log_level = rocksdb::InfoLogLevel::INFO_LEVEL;
  o->max_background_jobs = RDB_DEFAULT_MAX_BACKGROUND_JOBS;
  o->max_subcompactions = DEFAULT_SUBCOMPACTIONS;
  o->max_open_files = -2;  // auto-tune to 50% open_files_limit
  o->max_total_wal_size = RDB_DEFAULT_MAX_TOTAL_WAL_SIZE;
  o->table_cache_numshardbits = RDB_DEFAULT_TABLE_CACHE_NUMSHARDBITS;

  o->two_write_queues = true;
  o->manual_wal_flush = true;
  o->enforce_single_del_contracts = false;
  return o;
}

static std::unique_ptr<rocksdb::BlockBasedTableOptions>
rdb_init_rocksdb_tbl_options(void) {
  auto o = std::unique_ptr<rocksdb::BlockBasedTableOptions>(
      new rocksdb::BlockBasedTableOptions());
  o->block_size = RDB_DEFAULT_BLOCK_SIZE;
  return o;
}

/* DBOptions contains Statistics and needs to be destructed last */
static std::unique_ptr<rocksdb::BlockBasedTableOptions> rocksdb_tbl_options =
    rdb_init_rocksdb_tbl_options();
static std::unique_ptr<rocksdb::DBOptions> rocksdb_db_options =
    rdb_init_rocksdb_db_options();

static std::shared_ptr<rocksdb::RateLimiter> rocksdb_rate_limiter;

enum class Rdb_gap_lock_raise_mode : ulong { OFF, WARNING, ERROR };

static const char *gap_lock_raise_names[] = {"OFF", "WARNING", "ERROR", NullS};
static TYPELIB gap_lock_raise_typelib = {
    array_elements(gap_lock_raise_names) - 1, "gap_lock_raise_typelib",
    gap_lock_raise_names, nullptr};

/* This enum needs to be kept up to date with rocksdb::TxnDBWritePolicy */
static const char *write_policy_names[] = {"write_committed", "write_prepared",
                                           "write_unprepared", NullS};

static TYPELIB write_policy_typelib = {array_elements(write_policy_names) - 1,
                                       "write_policy_typelib",
                                       write_policy_names, nullptr};

/* This array needs to be kept up to date with myrocks::read_free_rpl_type */
static const char *read_free_rpl_names[] = {"OFF", "PK_ONLY", "PK_SK", NullS};

static TYPELIB read_free_rpl_typelib = {array_elements(read_free_rpl_names) - 1,
                                        "read_free_rpl_typelib",
                                        read_free_rpl_names, nullptr};

/* This array needs to be kept up to date with
 * myrocks::rocksdb_file_checksum_type */
static const char *file_checksums_names[] = {
    "CHECKSUMS_OFF", "CHECKSUMS_WRITE_ONLY", "CHECKSUMS_WRITE_AND_VERIFY",
    NullS};

static TYPELIB file_checksums_typelib = {
    array_elements(file_checksums_names) - 1, "file_checksums_typelib",
    file_checksums_names, nullptr};

/* This enum needs to be kept up to date with rocksdb::InfoLogLevel */
static const char *info_log_level_names[] = {"debug_level", "info_level",
                                             "warn_level",  "error_level",
                                             "fatal_level", NullS};

static TYPELIB info_log_level_typelib = {
    array_elements(info_log_level_names) - 1, "info_log_level_typelib",
    info_log_level_names, nullptr};

/* This enum needs to be kept up to date with rocksdb::BottommostLevelCompaction
 */
static const char *bottommost_level_compaction_names[] = {
    "kSkip", "kIfHaveCompactionFilter", "kForce", "kForceOptimized", NullS};

static TYPELIB bottommost_level_compaction_typelib = {
    array_elements(bottommost_level_compaction_names) - 1,
    "bottommost_level_compaction_typelib", bottommost_level_compaction_names,
    nullptr};

/* This enum needs to be kept up to date with corrupt_data_action */
static const char *corrupt_data_action_names[] = {"ERROR", "ABORT_SERVER",
                                                  "WARNING", NullS};

static TYPELIB corrupt_data_action_typelib = {
    array_elements(corrupt_data_action_names) - 1,
    "corrupt_data_action_typelib", corrupt_data_action_names, nullptr};

/* This enum needs to be kept up to date with invalid_create_option_action */
static const char *invalid_create_option_action_names[] = {
    "LOG", "PUSH_WARNING", "PUSH_ERROR", NullS};

static TYPELIB invalid_create_option_action_typelib = {
    array_elements(invalid_create_option_action_names) - 1,
    "invalid_create_option_action_typelib", invalid_create_option_action_names,
    nullptr};

/* This enum needs to be kept up to date with io_error_action */
static const char *io_error_action_names[] = {"ABORT_SERVER", "IGNORE_ERROR",
                                              NullS};

static TYPELIB io_error_action_typelib = {
    array_elements(io_error_action_names) - 1, "io_error_action_typelib",
    io_error_action_names, nullptr};

static void rocksdb_set_rocksdb_info_log_level(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  assert(save != nullptr);

  rocksdb_info_log_level = *static_cast<const uint64_t *>(save);
  rocksdb_db_options->info_log->SetInfoLogLevel(
      static_cast<rocksdb::InfoLogLevel>(rocksdb_info_log_level));

  DBUG_EXECUTE_IF("rocksdb_test_log_message", {
    const std::string payload(2048, 'x');
    rocksdb::Warn(rocksdb_db_options->info_log,
                  "MyRocks logger regression: %s %d %s", payload.c_str(), 42,
                  "complete");
  });
}

static void rocksdb_set_rocksdb_stats_level(THD *const thd,
                                            struct SYS_VAR *const var,
                                            void *const var_ptr,
                                            const void *const save) {
  assert(save != nullptr);

  rocksdb_db_options->statistics->set_stats_level(
      static_cast<rocksdb::StatsLevel>(*static_cast<const uint64_t *>(save)));
  // Actual stats level is defined at rocksdb dbopt::statistics::stats_level_
  // so adjusting rocksdb_stats_level here to make sure it points to
  // the correct stats level.
  rocksdb_stats_level = rocksdb_db_options->statistics->get_stats_level();
}

static void rocksdb_set_reset_stats(my_core::THD *const /* unused */,
                                    my_core::SYS_VAR *const /* unused */,
                                    void *const var_ptr,
                                    const void *const save) {
  assert(save != nullptr);
  assert(rdb != nullptr);
  assert(rocksdb_stats != nullptr);

  *static_cast<bool *>(var_ptr) = *static_cast<const bool *>(save);

  if (rocksdb_reset_stats) {
    rocksdb::Status s = rdb->ResetStats();

    // RocksDB will always return success. Let's document this assumption here
    // as well so that we'll get immediately notified when contract changes.
    assert(s == rocksdb::Status::OK());

    s = rocksdb_stats->Reset();
    assert(s == rocksdb::Status::OK());
  }
}

enum rocksdb_flush_log_at_trx_commit_type : unsigned int {
  FLUSH_LOG_NEVER = 0,
  FLUSH_LOG_SYNC,
  FLUSH_LOG_BACKGROUND,
  FLUSH_LOG_MAX /* must be last */
};

static int rocksdb_validate_flush_log_at_trx_commit(
    THD *const thd,
    struct SYS_VAR *const var, /* in: pointer to system variable */
    void *var_ptr,             /* out: immediate result for update function */
    struct st_mysql_value *const value /* in: incoming value */);
static int rocksdb_check_write_disable_wal(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value);

static int rocksdb_validate_protection_bytes_per_key(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *var_ptr,
    struct st_mysql_value *value) {
  assert(value != nullptr);

  long long new_value;

  /* value is NULL */
  if (value->val_int(value, &new_value)) {
    return HA_EXIT_FAILURE;
  }

  if (new_value != 0 && new_value != 1 && new_value != 2 && new_value != 4 &&
      new_value != 8) {
    return HA_EXIT_FAILURE;
  }

  *static_cast<unsigned long *>(var_ptr) =
      static_cast<unsigned long>(new_value);

  return HA_EXIT_SUCCESS;
}

static void rocksdb_set_bulk_load_history_size(
    THD *thd MY_ATTRIBUTE((unused)), struct SYS_VAR *var MY_ATTRIBUTE((unused)),
    void *var_ptr MY_ATTRIBUTE((unused)), const void *save) {
  const uint32_t new_val = *static_cast<const uint32_t *>(save);
  rocksdb_bulk_load_history_size = new_val;
  rdb_set_bulk_load_history_size(new_val);
}

static int rocksdb_compact_column_family(THD *const thd,
                                         struct SYS_VAR *const var,
                                         void *const var_ptr,
                                         struct st_mysql_value *const value);

static const char *index_type_names[] = {"kBinarySearch", "kHashSearch", NullS};

static TYPELIB index_type_typelib = {array_elements(index_type_names) - 1,
                                     "index_type_typelib", index_type_names,
                                     nullptr};

// TODO: 0 means don't wait at all, and we don't support it yet?
static MYSQL_THDVAR_ULONG(lock_wait_timeout,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                          "Number of seconds to wait for lock", nullptr,
                          nullptr, /*default*/ 1, /*min*/ 1,
                          /*max*/ RDB_MAX_LOCK_WAIT_SECONDS, 0);

static MYSQL_THDVAR_ENUM(
    gap_lock_raise_error, PLUGIN_VAR_RQCMDARG,
    "Controls MyRocks queries that may require unsupported gap locks: OFF "
    "allows them, WARNING allows them with a warning, ERROR rejects them. "
    "Default is ERROR.",
    nullptr, nullptr, static_cast<ulong>(Rdb_gap_lock_raise_mode::ERROR),
    &gap_lock_raise_typelib);

static MYSQL_THDVAR_BOOL(deadlock_detect, PLUGIN_VAR_RQCMDARG,
                         "Enables deadlock detection", nullptr, nullptr, false);

static MYSQL_THDVAR_ULONG(deadlock_detect_depth, PLUGIN_VAR_RQCMDARG,
                          "Number of transactions deadlock detection will "
                          "traverse through before assuming deadlock",
                          nullptr, nullptr,
                          /*default*/ RDB_DEADLOCK_DETECT_DEPTH,
                          /*min*/ 2,
                          /*max*/ ULONG_MAX, 0);

static MYSQL_THDVAR_BOOL(
    commit_time_batch_for_recovery, PLUGIN_VAR_RQCMDARG,
    "TransactionOptions::commit_time_batch_for_recovery for RocksDB", nullptr,
    nullptr, false);

static MYSQL_THDVAR_BOOL(
    trace_sst_api, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Generate trace output in the log for each call to the SstFileWriter",
    nullptr, nullptr, false);

static MYSQL_THDVAR_BOOL(
    bulk_load, PLUGIN_VAR_RQCMDARG,
    "Use bulk-load mode for inserts. This disables "
    "unique_checks and enables rocksdb_commit_in_the_middle.",
    rocksdb_check_bulk_load, nullptr, false);

static MYSQL_THDVAR_BOOL(bulk_load_allow_sk, PLUGIN_VAR_RQCMDARG,
                         "Allow bulk loading of sk keys during bulk-load. "
                         "Can be changed only when bulk load is disabled.",
                         /* Intentionally reuse unsorted's check function */
                         rocksdb_check_bulk_load_allow_unsorted, nullptr,
                         false);

static MYSQL_THDVAR_BOOL(bulk_load_allow_unsorted, PLUGIN_VAR_RQCMDARG,
                         "Allow unsorted input during bulk-load. "
                         "Can be changed only when bulk load is disabled.",
                         rocksdb_check_bulk_load_allow_unsorted, nullptr,
                         false);

static MYSQL_THDVAR_BOOL(
    bulk_load_enable_unique_key_check, PLUGIN_VAR_RQCMDARG,
    "Check the violation of unique key constraint during bulk-load. "
    "Can be changed only when bulk load is disabled.",
    rocksdb_check_bulk_load_unique_key_check, nullptr, false);

static MYSQL_THDVAR_BOOL(
    bulk_load_fail_if_not_bottommost_level, PLUGIN_VAR_RQCMDARG,
    "Fail the bulk load if a sst file created from bulk load "
    "cannot fit in the rocksdb bottommost level. "
    "Turn off this variable could have severe performance impact. "
    "Can be changed only when bulk load is disabled.",
    rocksdb_check_bulk_load_fail_if_not_bottommost_level, nullptr, false);

static MYSQL_THDVAR_BOOL(
    bulk_load_use_sst_partitioner, PLUGIN_VAR_RQCMDARG,
    "Use sst partitioner to split sst files to ensure bulk load sst files "
    "can be ingested to bottommost level",
    rocksdb_check_bulk_load_use_sst_partitioner, nullptr, false);

static MYSQL_SYSVAR_BOOL(enable_bulk_load_api, rocksdb_enable_bulk_load_api,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Enables using SstFileWriter for bulk loading",
                         nullptr, nullptr, rocksdb_enable_bulk_load_api);

static MYSQL_SYSVAR_BOOL(
    enable_pipelined_write,
    *reinterpret_cast<bool *>(&rocksdb_db_options->enable_pipelined_write),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::enable_pipelined_write for RocksDB", nullptr, nullptr,
    rocksdb_db_options->enable_pipelined_write);

static MYSQL_SYSVAR_BOOL(
    skip_bulk_load_notify_ddl, rocksdb_skip_bulk_load_notify_ddl,
    PLUGIN_VAR_RQCMDARG,
    "skips checking ddl operations conflict with active bulk loading", nullptr,
    nullptr, false);

static MYSQL_THDVAR_UINT(bulk_load_compression_parallel_threads,
                         PLUGIN_VAR_RQCMDARG,
                         "The number of parallel worker threads to compress "
                         "SST data blocks during bulk load",
                         nullptr, nullptr, /*default*/ 1, /*min*/ 1,
                         /*max*/ 1024, 0);

static MYSQL_SYSVAR_BOOL(enable_remove_orphaned_dropped_cfs,
                         rocksdb_enable_remove_orphaned_dropped_cfs,
                         PLUGIN_VAR_RQCMDARG,
                         "Enables removing dropped cfs from metadata if it "
                         "doesn't exist in cf manager",
                         nullptr, nullptr,
                         rocksdb_enable_remove_orphaned_dropped_cfs);

static MYSQL_THDVAR_STR(tmpdir, PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_MEMALLOC,
                        "Directory for temporary files during DDL operations.",
                        nullptr, nullptr, "");

static MYSQL_THDVAR_BOOL(
    commit_in_the_middle, PLUGIN_VAR_RQCMDARG,
    "Commit rows implicitly every rocksdb_bulk_load_size, on bulk load/insert, "
    "update and delete",
    nullptr, nullptr, false);

#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR

static MYSQL_THDVAR_BOOL(
    blind_delete_primary_key, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Deleting rows by primary key lookup, without reading rows (Blind Deletes)."
    " Blind delete is disabled if the table has secondary key",
    nullptr, nullptr, false);

static MYSQL_THDVAR_BOOL(
    enable_iterate_bounds, PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Enable rocksdb iterator upper/lower bounds in read options.", nullptr,
    nullptr, true);

static MYSQL_THDVAR_BOOL(
    check_iterate_bounds, PLUGIN_VAR_OPCMDARG,
    "Check rocksdb iterator upper/lower bounds during iterating.", nullptr,
    nullptr, true);

static const char *const DEFAULT_READ_FREE_RPL_TABLES = ".*";

static uint32_t get_regex_flags() {
  return lower_case_table_names ? UREGEX_CASE_INSENSITIVE : 0;
}

static int rocksdb_validate_read_free_rpl_tables(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  char buff[STRING_BUFFER_USUAL_SIZE];
  int length = sizeof(buff);
  const char *wlist_buf = value->val_str(value, buff, &length);
  if (wlist_buf)
    wlist_buf = thd->strmake(wlist_buf, length);  // make a temp copy
  const auto wlist = wlist_buf ? wlist_buf : DEFAULT_READ_FREE_RPL_TABLES;

#if defined(HAVE_PSI_INTERFACE)
  Regex_list_handler regex_handler(key_rwlock_read_free_rpl_tables);
#else
  Regex_list_handler regex_handler;
#endif

  if (!regex_handler.set_patterns(wlist, get_regex_flags())) {
    warn_about_bad_patterns(&regex_handler, "rocksdb_read_free_rpl_tables");
    return HA_EXIT_FAILURE;
  }

  *static_cast<const char **>(save) = wlist;
  return HA_EXIT_SUCCESS;
}

static void rocksdb_update_read_free_rpl_tables(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *var_ptr,
    const void *save) {
  const auto wlist = *static_cast<const char *const *>(save);
  assert(wlist != nullptr);

  // This is bound to succeed since we've already checked for bad patterns in
  // rocksdb_validate_read_free_rpl_tables
  rdb_read_free_regex_handler.set_patterns(wlist, get_regex_flags());

  // update all table defs
  struct Rdb_read_free_rpl_updater : public Rdb_tables_scanner {
    int add_table(Rdb_tbl_def *tdef) override {
      tdef->check_and_set_read_free_rpl_table();
      return HA_EXIT_SUCCESS;
    }
  } updater;
  ddl_manager.scan_for_tables(&updater);

  *static_cast<const char **>(var_ptr) = *static_cast<char *const *>(save);
}

static void rocksdb_set_max_bottom_pri_background_compactions_internal(
    int val) {
  // Set lower priority for compactions
  if (val > 0) {
    // This creates background threads in rocksdb with BOTTOM priority pool.
    // Compactions for bottommost level use threads in the BOTTOM pool, and
    // the threads in the BOTTOM pool run with lower OS priority (19 in Linux).
    rdb->GetEnv()->SetBackgroundThreads(val, rocksdb::Env::Priority::BOTTOM);
    rdb->GetEnv()->LowerThreadPoolCPUPriority(rocksdb::Env::Priority::BOTTOM);
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Set %d compaction thread(s) with "
                    "lower scheduling priority.",
                    val);
  }
}

static MYSQL_SYSVAR_STR(
    read_free_rpl_tables, rocksdb_read_free_rpl_tables,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
    "Regex that describes set of tables that will use read-free replication "
    "on the slave (i.e. not lookup a row during replication)",
    rocksdb_validate_read_free_rpl_tables, rocksdb_update_read_free_rpl_tables,
    DEFAULT_READ_FREE_RPL_TABLES);

static MYSQL_SYSVAR_ENUM(
    read_free_rpl, rocksdb_read_free_rpl,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
    "Use read-free replication on the slave (i.e. no row lookup during "
    "replication). Default is OFF, PK_SK will enable it on all tables with "
    "primary key. PK_ONLY will enable it on tables where the only key is the "
    "primary key (i.e. no secondary keys).",
    nullptr, nullptr, read_free_rpl_type::OFF, &read_free_rpl_typelib);
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR

static MYSQL_SYSVAR_BOOL(
    rpl_skip_tx_api, rpl_skip_tx_api_var, PLUGIN_VAR_RQCMDARG,
    "Use write batches for replication thread instead of tx api", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_ENUM(
    corrupt_data_action, rocksdb_corrupt_data_action, PLUGIN_VAR_RQCMDARG,
    "Control behavior when hitting data corruption. We can fail the query, "
    "crash the server or pass the query and give users a warning. ",
    nullptr, nullptr, corrupt_data_action::ERROR, &corrupt_data_action_typelib);

static MYSQL_SYSVAR_ENUM(
    invalid_create_option_action, rocksdb_invalid_create_option_action,
    PLUGIN_VAR_RQCMDARG,
    "Control behavior when creating the table hits some error. We can log the "
    "error only, pass the query and give users a warning, or fail the query.",
    nullptr, nullptr, invalid_create_option_action::LOG,
    &invalid_create_option_action_typelib);

static MYSQL_SYSVAR_ENUM(
    io_error_action, rocksdb_io_error_action, PLUGIN_VAR_RQCMDARG,
    "Control behavior when hitting I/O error. By default MyRocks aborts server "
    "and refuses to start. Setting IGNORE_ERROR suppresses an error instead.",
    nullptr, nullptr, static_cast<ulong>(io_error_action::ABORT_SERVER),
    &io_error_action_typelib);

static MYSQL_THDVAR_BOOL(skip_bloom_filter_on_read,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Skip using bloom filter for reads", nullptr, nullptr,
                         false);

static MYSQL_THDVAR_ULONG(max_row_locks, PLUGIN_VAR_RQCMDARG,
                          "Maximum number of locks a transaction can have",
                          nullptr, nullptr,
                          /*default*/ RDB_DEFAULT_ROW_LOCKS,
                          /*min*/ 1,
                          /*max*/ RDB_MAX_ROW_LOCKS, 0);

static MYSQL_THDVAR_ULONGLONG(
    write_batch_max_bytes, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Maximum size of write batch in bytes. 0 means no limit.", nullptr, nullptr,
    /* default */ 0, /* min */ 0, /* max */ SIZE_T_MAX, 1);

static MYSQL_SYSVAR_ULONGLONG(
    write_batch_mem_free_threshold, rocksdb_write_batch_mem_free_threshold,
    PLUGIN_VAR_RQCMDARG,
    "Destructs the writebatch if the memory allocated is "
    "above the size in bytes. 0 means no limit.",
    nullptr, nullptr,
    /* default */ rocksdb_write_batch_mem_free_threshold,
    /* min */ 0, /* max */ SIZE_T_MAX, 0);

static MYSQL_THDVAR_ULONGLONG(
    write_batch_flush_threshold,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Maximum size of write batch in bytes before flushing. Only valid if "
    "rocksdb_write_policy is WRITE_UNPREPARED. 0 means no limit.",
    nullptr, nullptr, /* default */ 0, /* min */ 0, /* max */ SIZE_T_MAX, 1);

static MYSQL_THDVAR_BOOL(
    lock_scanned_rows, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Take and hold locks on rows that are scanned but not updated", nullptr,
    nullptr, false);

static MYSQL_THDVAR_ULONG(bulk_load_size,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                          "Max #records in a batch for bulk-load mode", nullptr,
                          nullptr,
                          /*default*/ RDB_DEFAULT_BULK_LOAD_SIZE,
                          /*min*/ 1,
                          /*max*/ RDB_MAX_BULK_LOAD_SIZE, 0);

static MYSQL_THDVAR_BOOL(
    bulk_load_partial_index, PLUGIN_VAR_RQCMDARG,
    "Materialize partial index during bulk load, instead of leaving it empty.",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_UINT(
    bulk_load_history_size, rocksdb_bulk_load_history_size, PLUGIN_VAR_RQCMDARG,
    "the number of completed bulk load sessions to be kept", nullptr,
    rocksdb_set_bulk_load_history_size,
    RDB_BULK_LOAD_HISTORY_DEFAULT_SIZE /* default value */, 0 /* min value */,
    1024 /* max value */, 0);

static MYSQL_THDVAR_ULONGLONG(
    merge_buf_size, PLUGIN_VAR_RQCMDARG,
    "Size to allocate for merge sort buffers written out to disk "
    "during inplace index creation.",
    nullptr, nullptr,
    /* default (64MB) */ RDB_DEFAULT_MERGE_BUF_SIZE,
    /* min (100B) */ RDB_MIN_MERGE_BUF_SIZE,
    /* max */ SIZE_T_MAX, 1);

static MYSQL_THDVAR_ULONGLONG(
    merge_combine_read_size, PLUGIN_VAR_RQCMDARG,
    "Size that we have to work with during combine (reading from disk) phase "
    "of "
    "external sort during fast index creation.",
    nullptr, nullptr,
    /* default (1GB) */ RDB_DEFAULT_MERGE_COMBINE_READ_SIZE,
    /* min (100B) */ RDB_MIN_MERGE_COMBINE_READ_SIZE,
    /* max */ SIZE_T_MAX, 1);

static MYSQL_THDVAR_ULONGLONG(
    merge_tmp_file_removal_delay_ms, PLUGIN_VAR_RQCMDARG,
    "Fast index creation creates a large tmp file on disk during index "
    "creation.  Removing this large file all at once when index creation is "
    "complete can cause trim stalls on Flash.  This variable specifies a "
    "duration to sleep (in milliseconds) between calling chsize() to truncate "
    "the file in chunks.  The chunk size is  the same as merge_buf_size.",
    nullptr, nullptr,
    /* default (0ms) */ RDB_DEFAULT_MERGE_TMP_FILE_REMOVAL_DELAY,
    /* min (0ms) */ RDB_MIN_MERGE_TMP_FILE_REMOVAL_DELAY,
    /* max */ SIZE_T_MAX, 1);

static MYSQL_THDVAR_INT(
    manual_compaction_threads, PLUGIN_VAR_RQCMDARG,
    "How many rocksdb threads to run for manual compactions", nullptr, nullptr,
    /* default rocksdb.dboption max_subcompactions */ 0,
    /* min */ 0, /* max */ 128, 0);

static MYSQL_THDVAR_ENUM(
    manual_compaction_bottommost_level, PLUGIN_VAR_RQCMDARG,
    "Option for bottommost level compaction during manual "
    "compaction",
    nullptr, nullptr,
    /* default */
    (ulong)rocksdb::BottommostLevelCompaction::kForceOptimized,
    &bottommost_level_compaction_typelib);

static MYSQL_SYSVAR_BOOL(
    create_if_missing,
    *static_cast<bool *>(&rocksdb_db_options->create_if_missing),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::create_if_missing for RocksDB", nullptr, nullptr,
    rocksdb_db_options->create_if_missing);

static void concurrent_prepare_update(THD *thd, SYS_VAR *var, void *var_ptr,
                                      const void *save) {
  push_warning(thd, Sql_condition::SL_WARNING, HA_ERR_WRONG_COMMAND,
               "Using rocksdb_concurrent_prepare is deprecated and the "
               "parameter may be removed in future releases.");
}

static MYSQL_SYSVAR_BOOL(
    concurrent_prepare,
    *static_cast<bool *>(&rocksdb_db_options->two_write_queues),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DEPRECATED, use rocksdb_two_write_queries instead.", nullptr,
    concurrent_prepare_update, rocksdb_db_options->two_write_queues);

static MYSQL_SYSVAR_BOOL(
    two_write_queues,
    *static_cast<bool *>(&rocksdb_db_options->two_write_queues),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::two_write_queues for RocksDB", nullptr, nullptr,
    rocksdb_db_options->two_write_queues);

static MYSQL_SYSVAR_BOOL(
    manual_wal_flush,
    *static_cast<bool *>(&rocksdb_db_options->manual_wal_flush),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::manual_wal_flush for RocksDB", nullptr, nullptr,
    rocksdb_db_options->manual_wal_flush);

static MYSQL_SYSVAR_ENUM(write_policy, rocksdb_write_policy,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "DBOptions::write_policy for RocksDB", nullptr,
                         nullptr, rocksdb::TxnDBWritePolicy::WRITE_COMMITTED,
                         &write_policy_typelib);

static MYSQL_SYSVAR_BOOL(
    create_missing_column_families,
    *static_cast<bool *>(&rocksdb_db_options->create_missing_column_families),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::create_missing_column_families for RocksDB", nullptr, nullptr,
    rocksdb_db_options->create_missing_column_families);

static MYSQL_SYSVAR_BOOL(
    error_if_exists, *static_cast<bool *>(&rocksdb_db_options->error_if_exists),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::error_if_exists for RocksDB", nullptr, nullptr,
    rocksdb_db_options->error_if_exists);

static MYSQL_SYSVAR_BOOL(
    paranoid_checks, *static_cast<bool *>(&rocksdb_db_options->paranoid_checks),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::paranoid_checks for RocksDB", nullptr, nullptr,
    rocksdb_db_options->paranoid_checks);

static MYSQL_SYSVAR_ULONGLONG(
    rate_limiter_bytes_per_sec, rocksdb_rate_limiter_bytes_per_sec,
    PLUGIN_VAR_RQCMDARG, "DBOptions::rate_limiter bytes_per_sec for RocksDB",
    nullptr, rocksdb_set_rate_limiter_bytes_per_sec, /* default */ 0L,
    /* min */ 0L, /* max */ MAX_RATE_LIMITER_BYTES_PER_SEC, 0);

static MYSQL_SYSVAR_ULONGLONG(
    sst_mgr_rate_bytes_per_sec, rocksdb_sst_mgr_rate_bytes_per_sec,
    PLUGIN_VAR_RQCMDARG,
    "DBOptions::sst_file_manager rate_bytes_per_sec for RocksDB", nullptr,
    rocksdb_set_sst_mgr_rate_bytes_per_sec,
    /* default */ DEFAULT_SST_MGR_RATE_BYTES_PER_SEC,
    /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(
    max_trash_db_ratio_pct, rocksdb_max_trash_db_ratio_pct, PLUGIN_VAR_RQCMDARG,
    "Specify max_trash_db_ratio of the SstFileManager in percent", nullptr,
    rocksdb_set_max_trash_db_ratio_pct,
    /* default */ DEFAULT_MAX_TRASH_DB_RATIO_PCT,
    /* min */ 0L,
    /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_UINT64_T(delayed_write_rate,
                             rocksdb_db_options->delayed_write_rate,
                             PLUGIN_VAR_RQCMDARG,
                             "DBOptions::delayed_write_rate", nullptr,
                             rocksdb_set_delayed_write_rate,
                             rocksdb_db_options->delayed_write_rate, 0,
                             UINT64_MAX, 0);

static MYSQL_SYSVAR_UINT(max_latest_deadlocks, rocksdb_max_latest_deadlocks,
                         PLUGIN_VAR_RQCMDARG,
                         "Maximum number of recent "
                         "deadlocks to store",
                         nullptr, rocksdb_set_max_latest_deadlocks,
                         rocksdb::kInitialMaxDeadlocks, 0, UINT32_MAX, 0);

static MYSQL_SYSVAR_ENUM(
    info_log_level, rocksdb_info_log_level, PLUGIN_VAR_RQCMDARG,
    "Filter level for info logs to be written mysqld error log. "
    "Valid values include 'debug_level', 'info_level', 'warn_level'"
    "'error_level' and 'fatal_level'.",
    nullptr, rocksdb_set_rocksdb_info_log_level,
    rocksdb::InfoLogLevel::ERROR_LEVEL, &info_log_level_typelib);

static MYSQL_THDVAR_INT(
    perf_context_level, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "Perf Context Level for rocksdb internal timer stat collection", nullptr,
    nullptr,
    /* default */ rocksdb::PerfLevel::kUninitialized,
    /* min */ rocksdb::PerfLevel::kUninitialized,
    /* max */ rocksdb::PerfLevel::kOutOfBounds - 1, 0);

static MYSQL_SYSVAR_UINT(
    wal_recovery_mode, rocksdb_wal_recovery_mode, PLUGIN_VAR_RQCMDARG,
    "DBOptions::wal_recovery_mode for RocksDB. Default is kPointInTimeRecovery",
    nullptr, nullptr,
    /* default */ (uint)rocksdb::WALRecoveryMode::kPointInTimeRecovery,
    /* min */ (uint)rocksdb::WALRecoveryMode::kTolerateCorruptedTailRecords,
    /* max */ (uint)rocksdb::WALRecoveryMode::kSkipAnyCorruptedRecords, 0);

static MYSQL_SYSVAR_BOOL(
    track_and_verify_wals_in_manifest,
    *reinterpret_cast<bool *>(&rocksdb_track_and_verify_wals_in_manifest),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::track_and_verify_wals_in_manifest for RocksDB", nullptr,
    nullptr, true);

static MYSQL_SYSVAR_UINT(
    stats_level, rocksdb_stats_level, PLUGIN_VAR_RQCMDARG,
    "Statistics Level for RocksDB. Default is 1 (kExceptHistogramOrTimers)",
    nullptr, rocksdb_set_rocksdb_stats_level,
    /* default */ (uint)rocksdb::StatsLevel::kExceptHistogramOrTimers,
    /* min */ (uint)rocksdb::StatsLevel::kExceptTickers,
    /* max */ (uint)rocksdb::StatsLevel::kAll, 0);

static MYSQL_SYSVAR_ULONG(compaction_readahead_size,
                          rocksdb_db_options->compaction_readahead_size,
                          PLUGIN_VAR_RQCMDARG,
                          "DBOptions::compaction_readahead_size for RocksDB",
                          nullptr, nullptr,
                          rocksdb_db_options->compaction_readahead_size,
                          /* min */ 0L, /* max */ ULONG_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    allow_concurrent_memtable_write,
    *static_cast<bool *>(&rocksdb_db_options->allow_concurrent_memtable_write),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::allow_concurrent_memtable_write for RocksDB", nullptr, nullptr,
    false);

static MYSQL_SYSVAR_BOOL(
    enable_write_thread_adaptive_yield,
    *static_cast<bool *>(
        &rocksdb_db_options->enable_write_thread_adaptive_yield),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::enable_write_thread_adaptive_yield for RocksDB", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_INT(max_open_files, rocksdb_db_options->max_open_files,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "DBOptions::max_open_files for RocksDB", nullptr,
                        nullptr, rocksdb_db_options->max_open_files,
                        /* min */ -2, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_INT(max_file_opening_threads,
                        rocksdb_db_options->max_file_opening_threads,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "DBOptions::max_file_opening_threads for RocksDB",
                        nullptr, nullptr,
                        rocksdb_db_options->max_file_opening_threads,
                        /* min */ 1, /* max */ 1 << 18, 0);

static MYSQL_SYSVAR_UINT64_T(max_total_wal_size,
                             rocksdb_db_options->max_total_wal_size,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "DBOptions::max_total_wal_size for RocksDB",
                             nullptr, nullptr,
                             rocksdb_db_options->max_total_wal_size,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_BOOL(use_fsync,
                         *static_cast<bool *>(&rocksdb_db_options->use_fsync),
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "DBOptions::use_fsync for RocksDB", nullptr, nullptr,
                         rocksdb_db_options->use_fsync);

static MYSQL_SYSVAR_STR(wal_dir, rocksdb_wal_dir,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "DBOptions::wal_dir for RocksDB", nullptr, nullptr,
                        rocksdb_db_options->wal_dir.c_str());

static MYSQL_SYSVAR_STR(
    persistent_cache_path, rocksdb_persistent_cache_path,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "Path for BlockBasedTableOptions::persistent_cache for RocksDB", nullptr,
    nullptr, "");

static MYSQL_SYSVAR_ULONG(
    persistent_cache_size_mb, rocksdb_persistent_cache_size_mb,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "Size of cache in MB for BlockBasedTableOptions::persistent_cache "
    "for RocksDB",
    nullptr, nullptr, rocksdb_persistent_cache_size_mb,
    /* min */ 0L, /* max */ ULONG_MAX, 0);

static MYSQL_SYSVAR_STR(wsenv_path, rocksdb_wsenv_path,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Path for RocksDB WSEnv", nullptr, nullptr, "");

static MYSQL_SYSVAR_UINT64_T(
    delete_obsolete_files_period_micros,
    rocksdb_db_options->delete_obsolete_files_period_micros,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::delete_obsolete_files_period_micros for RocksDB", nullptr,
    nullptr, rocksdb_db_options->delete_obsolete_files_period_micros,
    /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_INT(max_background_jobs,
                        rocksdb_db_options->max_background_jobs,
                        PLUGIN_VAR_RQCMDARG,
                        "DBOptions::max_background_jobs for RocksDB", nullptr,
                        rocksdb_set_max_background_jobs,
                        rocksdb_db_options->max_background_jobs,
                        /* min */ -1, /* max */ MAX_BACKGROUND_JOBS, 0);

static MYSQL_SYSVAR_INT(max_background_flushes,
                        rocksdb_db_options->max_background_flushes,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "DBOptions::max_background_flushes for RocksDB",
                        nullptr, nullptr,
                        rocksdb_db_options->max_background_flushes,
                        /* min */ -1, /* max */ 64, 0);

static MYSQL_SYSVAR_INT(max_background_compactions,
                        rocksdb_db_options->max_background_compactions,
                        PLUGIN_VAR_RQCMDARG,
                        "DBOptions::max_background_compactions for RocksDB",
                        nullptr, rocksdb_set_max_background_compactions,
                        rocksdb_db_options->max_background_compactions,
                        /* min */ -1, /* max */ 64, 0);

static MYSQL_SYSVAR_INT(
    max_bottom_pri_background_compactions,
    rocksdb_max_bottom_pri_background_compactions, PLUGIN_VAR_RQCMDARG,
    "Creating specified number of threads, setting lower "
    "CPU priority, and letting Lmax compactions use them. "
    "Maximum total compaction concurrency continues to be capped to "
    "rocksdb_max_background_compactions or "
    "rocksdb_max_background_jobs. In addition to that, Lmax "
    "compaction concurrency is capped to "
    "rocksdb_max_bottom_pri_background_compactions. Default value is 0, "
    "which means all compactions are under concurrency of "
    "rocksdb_max_background_compactions|jobs. If you set very low "
    "rocksdb_max_bottom_pri_background_compactions (e.g. 1 or 2), compactions "
    "may not be able to keep up. Since Lmax normally has "
    "90 percent of data, it is recommended to set closer number to "
    "rocksdb_max_background_compactions|jobs. This option is helpful to "
    "give more CPU resources to other threads (e.g. query processing).",
    rocksdb_validate_max_bottom_pri_background_compactions, nullptr, 0,
    /* min */ 0, /* max */ ROCKSDB_MAX_BOTTOM_PRI_BACKGROUND_COMPACTIONS, 0);

static MYSQL_SYSVAR_UINT(max_subcompactions,
                         rocksdb_db_options->max_subcompactions,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "DBOptions::max_subcompactions for RocksDB", nullptr,
                         nullptr, rocksdb_db_options->max_subcompactions,
                         /* min */ 1, /* max */ MAX_SUBCOMPACTIONS, 0);

static MYSQL_SYSVAR_ULONG(max_log_file_size,
                          rocksdb_db_options->max_log_file_size,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                          "DBOptions::max_log_file_size for RocksDB", nullptr,
                          nullptr, rocksdb_db_options->max_log_file_size,
                          /* min */ 0L, /* max */ LONG_MAX, 0);

static MYSQL_SYSVAR_ULONG(log_file_time_to_roll,
                          rocksdb_db_options->log_file_time_to_roll,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                          "DBOptions::log_file_time_to_roll for RocksDB",
                          nullptr, nullptr,
                          rocksdb_db_options->log_file_time_to_roll,
                          /* min */ 0L, /* max */ LONG_MAX, 0);

static MYSQL_SYSVAR_ULONG(keep_log_file_num,
                          rocksdb_db_options->keep_log_file_num,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                          "DBOptions::keep_log_file_num for RocksDB", nullptr,
                          nullptr, rocksdb_db_options->keep_log_file_num,
                          /* min */ 1L, /* max */ LONG_MAX, 0);

static MYSQL_SYSVAR_UINT64_T(max_manifest_file_size,
                             rocksdb_db_options->max_manifest_file_size,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "DBOptions::max_manifest_file_size for RocksDB",
                             nullptr, nullptr,
                             rocksdb_db_options->max_manifest_file_size,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_INT(table_cache_numshardbits,
                        rocksdb_db_options->table_cache_numshardbits,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "DBOptions::table_cache_numshardbits for RocksDB",
                        nullptr, nullptr,
                        rocksdb_db_options->table_cache_numshardbits,
                        /* min */ 0, /* max */ 19, 0);

static MYSQL_SYSVAR_INT(block_cache_numshardbits,
                        rocksdb_block_cache_numshardbits,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Block cache numshardbits for RocksDB", nullptr,
                        nullptr,
                        /* default */ -1, /* min */ -1, /* max */ 8, 0);

static MYSQL_SYSVAR_UINT64_T(wal_ttl_seconds,
                             rocksdb_db_options->WAL_ttl_seconds,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "DBOptions::WAL_ttl_seconds for RocksDB", nullptr,
                             nullptr, rocksdb_db_options->WAL_ttl_seconds,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_UINT64_T(wal_size_limit_mb,
                             rocksdb_db_options->WAL_size_limit_MB,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "DBOptions::WAL_size_limit_MB for RocksDB",
                             nullptr, nullptr,
                             rocksdb_db_options->WAL_size_limit_MB,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_ULONG(manifest_preallocation_size,
                          rocksdb_db_options->manifest_preallocation_size,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                          "DBOptions::manifest_preallocation_size for RocksDB",
                          nullptr, nullptr,
                          rocksdb_db_options->manifest_preallocation_size,
                          /* min */ 0L, /* max */ LONG_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    use_direct_reads,
    *static_cast<bool *>(&rocksdb_db_options->use_direct_reads),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::use_direct_reads for RocksDB", nullptr, nullptr,
    rocksdb_db_options->use_direct_reads);

static MYSQL_SYSVAR_BOOL(
    use_direct_io_for_flush_and_compaction,
    *static_cast<bool *>(
        &rocksdb_db_options->use_direct_io_for_flush_and_compaction),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::use_direct_io_for_flush_and_compaction for RocksDB", nullptr,
    nullptr, rocksdb_db_options->use_direct_io_for_flush_and_compaction);

static MYSQL_SYSVAR_BOOL(
    allow_mmap_reads,
    *static_cast<bool *>(&rocksdb_db_options->allow_mmap_reads),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::allow_mmap_reads for RocksDB", nullptr, nullptr,
    rocksdb_db_options->allow_mmap_reads);

static MYSQL_SYSVAR_BOOL(
    allow_mmap_writes,
    *static_cast<bool *>(&rocksdb_db_options->allow_mmap_writes),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::allow_mmap_writes for RocksDB", nullptr, nullptr,
    rocksdb_db_options->allow_mmap_writes);

static MYSQL_SYSVAR_BOOL(
    is_fd_close_on_exec,
    *static_cast<bool *>(&rocksdb_db_options->is_fd_close_on_exec),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::is_fd_close_on_exec for RocksDB", nullptr, nullptr,
    rocksdb_db_options->is_fd_close_on_exec);

static MYSQL_SYSVAR_UINT(stats_dump_period_sec,
                         rocksdb_db_options->stats_dump_period_sec,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "DBOptions::stats_dump_period_sec for RocksDB",
                         nullptr, nullptr,
                         rocksdb_db_options->stats_dump_period_sec,
                         /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    advise_random_on_open,
    *static_cast<bool *>(&rocksdb_db_options->advise_random_on_open),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::advise_random_on_open for RocksDB", nullptr, nullptr,
    rocksdb_db_options->advise_random_on_open);

static MYSQL_SYSVAR_ULONG(db_write_buffer_size,
                          rocksdb_db_options->db_write_buffer_size,
                          PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                          "DBOptions::db_write_buffer_size for RocksDB",
                          nullptr, nullptr,
                          rocksdb_db_options->db_write_buffer_size,
                          /* min */ 0L, /* max */ LONG_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    use_adaptive_mutex,
    *static_cast<bool *>(&rocksdb_db_options->use_adaptive_mutex),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::use_adaptive_mutex for RocksDB", nullptr, nullptr,
    rocksdb_db_options->use_adaptive_mutex);

static MYSQL_SYSVAR_UINT64_T(bytes_per_sync, rocksdb_db_options->bytes_per_sync,
                             PLUGIN_VAR_RQCMDARG,
                             "DBOptions::bytes_per_sync for RocksDB", nullptr,
                             rocksdb_set_bytes_per_sync,
                             rocksdb_db_options->bytes_per_sync,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_UINT64_T(wal_bytes_per_sync,
                             rocksdb_db_options->wal_bytes_per_sync,
                             PLUGIN_VAR_RQCMDARG,
                             "DBOptions::wal_bytes_per_sync for RocksDB",
                             nullptr, rocksdb_set_wal_bytes_per_sync,
                             rocksdb_db_options->wal_bytes_per_sync,
                             /* min */ 0L, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    enable_thread_tracking,
    *static_cast<bool *>(&rocksdb_db_options->enable_thread_tracking),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "DBOptions::enable_thread_tracking for RocksDB", nullptr, nullptr, true);

static MYSQL_SYSVAR_LONGLONG(block_cache_size, rocksdb_block_cache_size,
                             PLUGIN_VAR_RQCMDARG,
                             "block_cache size for RocksDB",
                             rocksdb_validate_set_block_cache_size, nullptr,
                             /* default */ RDB_DEFAULT_BLOCK_CACHE_SIZE,
                             /* min */ RDB_MIN_BLOCK_CACHE_SIZE,
                             /* max */ LLONG_MAX,
                             /* Block size */ RDB_MIN_BLOCK_CACHE_SIZE);

static MYSQL_SYSVAR_LONGLONG(sim_cache_size, rocksdb_sim_cache_size,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "Simulated cache size for RocksDB", nullptr,
                             nullptr,
                             /* default */ 0,
                             /* min */ 0,
                             /* max */ LLONG_MAX,
                             /* Block size */ 0);

static MYSQL_SYSVAR_BOOL(use_io_uring, rocksdb_use_io_uring,
                         PLUGIN_VAR_RQCMDARG, "Use io_uring for RocksDB",
                         nullptr, nullptr, rocksdb_use_io_uring);

static MYSQL_SYSVAR_BOOL(
    use_hyper_clock_cache, rocksdb_use_hyper_clock_cache,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "Use HyperClockCache instead of default LRUCache for RocksDB", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_BOOL(cache_dump, rocksdb_cache_dump,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Include RocksDB block cache content in core dump.",
                         nullptr, nullptr, true);

static MYSQL_SYSVAR_DOUBLE(cache_high_pri_pool_ratio,
                           rocksdb_cache_high_pri_pool_ratio,
                           PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                           "Specify the size of block cache high-pri pool",
                           nullptr, nullptr, /* default */ 0.0, /* min */ 0.0,
                           /* max */ 1.0, 0);

static MYSQL_SYSVAR_BOOL(
    cache_index_and_filter_blocks,
    *static_cast<bool *>(&rocksdb_tbl_options->cache_index_and_filter_blocks),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "BlockBasedTableOptions::cache_index_and_filter_blocks for RocksDB",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(
    cache_index_and_filter_with_high_priority,
    *reinterpret_cast<bool *>(
        &rocksdb_tbl_options->cache_index_and_filter_blocks_with_high_priority),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "cache_index_and_filter_blocks_with_high_priority for RocksDB", nullptr,
    nullptr, true);

// When pin_l0_filter_and_index_blocks_in_cache is true, RocksDB will  use the
// LRU cache, but will always keep the filter & idndex block's handle checked
// out (=won't call ShardedLRUCache::Release), plus the parsed out objects
// the LRU cache will never push flush them out, hence they're pinned.
//
// This fixes the mutex contention between :ShardedLRUCache::Lookup and
// ShardedLRUCache::Release which reduced the QPS ratio (QPS using secondary
// index / QPS using PK).
static MYSQL_SYSVAR_BOOL(
    pin_l0_filter_and_index_blocks_in_cache,
    *static_cast<bool *>(
        &rocksdb_tbl_options->pin_l0_filter_and_index_blocks_in_cache),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "pin_l0_filter_and_index_blocks_in_cache for RocksDB", nullptr, nullptr,
    true);

static MYSQL_SYSVAR_ENUM(index_type, rocksdb_index_type,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "BlockBasedTableOptions::index_type for RocksDB",
                         nullptr, nullptr,
                         (uint64_t)rocksdb_tbl_options->index_type,
                         &index_type_typelib);

static MYSQL_SYSVAR_BOOL(
    no_block_cache, *static_cast<bool *>(&rocksdb_tbl_options->no_block_cache),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "BlockBasedTableOptions::no_block_cache for RocksDB", nullptr, nullptr,
    rocksdb_tbl_options->no_block_cache);

static MYSQL_SYSVAR_UINT64_T(block_size, rocksdb_tbl_options->block_size,
                             PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                             "BlockBasedTableOptions::block_size for RocksDB",
                             nullptr, nullptr, rocksdb_tbl_options->block_size,
                             /* min */ 1024L,
                             /* max */ std::numeric_limits<uint32_t>::max(), 0);

static MYSQL_SYSVAR_BOOL(charge_memory, rocksdb_charge_memory,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "For experiment only. Turn on memory "
                         "charging feature of RocksDB",
                         nullptr, nullptr, false);

static MYSQL_SYSVAR_BOOL(use_write_buffer_manager,
                         rocksdb_use_write_buffer_manager,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "For experiment only. Use write buffer manager",
                         nullptr, nullptr, false);

static MYSQL_SYSVAR_INT(
    block_size_deviation, rocksdb_tbl_options->block_size_deviation,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "BlockBasedTableOptions::block_size_deviation for RocksDB", nullptr,
    nullptr, rocksdb_tbl_options->block_size_deviation,
    /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_INT(
    block_restart_interval, rocksdb_tbl_options->block_restart_interval,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "BlockBasedTableOptions::block_restart_interval for RocksDB", nullptr,
    nullptr, rocksdb_tbl_options->block_restart_interval,
    /* min */ 1, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    whole_key_filtering,
    *static_cast<bool *>(&rocksdb_tbl_options->whole_key_filtering),
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "BlockBasedTableOptions::whole_key_filtering for RocksDB", nullptr, nullptr,
    rocksdb_tbl_options->whole_key_filtering);

static MYSQL_SYSVAR_STR(default_cf_options, rocksdb_default_cf_options,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "default cf options for RocksDB", nullptr, nullptr,
                        "block_based_table_factory={cache_index_and_filter_"
                        "blocks=1;filter_policy=bloomfilter:10:false;whole_key_"
                        "filtering=1};level_compaction_dynamic_level_bytes="
                        "true;optimize_filters_for_hits=true;compaction_pri="
                        "kMinOverlappingRatio;compression=kLZ4Compression;"
                        "bottommost_compression=kLZ4Compression;");

static MYSQL_SYSVAR_STR(override_cf_options, rocksdb_override_cf_options,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "option overrides per cf for RocksDB", nullptr, nullptr,
                        "");

static MYSQL_SYSVAR_STR(update_cf_options, rocksdb_update_cf_options,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC |
                            PLUGIN_VAR_NOCMDOPT,
                        "Option updates per column family for RocksDB",
                        rocksdb_validate_update_cf_options,
                        rocksdb_set_update_cf_options, nullptr);

static MYSQL_SYSVAR_BOOL(use_default_sk_cf, rocksdb_use_default_sk_cf,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Use default_sk for secondary keys", nullptr, nullptr,
                         false);

static MYSQL_SYSVAR_BOOL(allow_unsafe_alter, rocksdb_allow_unsafe_alter,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Enable crash unsafe INPLACE ADD|DROP partition.",
                         nullptr, nullptr, false);

static MYSQL_SYSVAR_UINT(flush_log_at_trx_commit,
                         rocksdb_flush_log_at_trx_commit, PLUGIN_VAR_RQCMDARG,
                         "Sync on transaction commit. Similar to "
                         "innodb_flush_log_at_trx_commit. 1: sync on commit, "
                         "0,2: not sync on commit",
                         rocksdb_validate_flush_log_at_trx_commit, nullptr,
                         /* default */ FLUSH_LOG_SYNC,
                         /* min */ FLUSH_LOG_NEVER,
                         /* max */ FLUSH_LOG_BACKGROUND, 0);

static MYSQL_THDVAR_BOOL(write_disable_wal,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "WriteOptions::disableWAL for RocksDB",
                         rocksdb_check_write_disable_wal, nullptr,
                         rocksdb::WriteOptions().disableWAL);
static MYSQL_THDVAR_BOOL(write_disable_wal_save, PLUGIN_VAR_INVISIBLE,
                         "WriteOptions::disableWAL shadow", nullptr, nullptr,
                         rocksdb::WriteOptions().disableWAL);

static MYSQL_THDVAR_BOOL(
    write_ignore_missing_column_families,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "WriteOptions::ignore_missing_column_families for RocksDB", nullptr,
    nullptr, rocksdb::WriteOptions().ignore_missing_column_families);

static MYSQL_THDVAR_ULONG(protection_bytes_per_key, PLUGIN_VAR_RQCMDARG,
                          "WriteOptions::protection_bytes_per_key for RocksDB",
                          rocksdb_validate_protection_bytes_per_key, nullptr,
                          0 /* default */, 0 /* min */, ULONG_MAX /* max */, 0);

static MYSQL_THDVAR_BOOL(skip_fill_cache,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Skip filling block cache on read requests", nullptr,
                         nullptr, false);

static MYSQL_THDVAR_BOOL(
    unsafe_for_binlog, PLUGIN_VAR_RQCMDARG,
    "Allowing statement based binary logging which may break consistency",
    nullptr, nullptr, false);

static MYSQL_THDVAR_UINT(records_in_range,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Used to override the result of records_in_range(). "
                         "Set to a positive number to override",
                         nullptr, nullptr, 0,
                         /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_THDVAR_UINT(force_index_records_in_range,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Used to override the result of records_in_range() "
                         "when FORCE INDEX is used.",
                         nullptr, nullptr, 0,
                         /* min */ 0, /* max */ INT_MAX, 0);

// PS-10110: hard cap on rocksdb_records_in_range_dive_threshold, so this
// hintable, session-settable variable cannot turn every records_in_range()
// call into an effectively unbounded scan of the index.
static constexpr uint64_t RDB_RECORDS_IN_RANGE_DIVE_MAX_ROWS = 1000000;

static MYSQL_THDVAR_UINT(
    records_in_range_dive_threshold,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
    "If the row estimate for records_in_range() is below this value, refine "
    "it by scanning the index range, reading at most this many keys. RocksDB "
    "size approximations work at data block granularity and may return 0 for "
    "narrow ranges that contain many rows. Set to 0 to disable the "
    "refinement.",
    nullptr, nullptr, 100,
    /* min */ 0, /* max */ RDB_RECORDS_IN_RANGE_DIVE_MAX_ROWS, 0);

static MYSQL_SYSVAR_UINT(
    debug_optimizer_n_rows, rocksdb_debug_optimizer_n_rows,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY | PLUGIN_VAR_NOSYSVAR,
    "Test only to override rocksdb estimates of table size in a memtable",
    nullptr, nullptr, 0, /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_BOOL(force_compute_memtable_stats,
                         rocksdb_force_compute_memtable_stats,
                         PLUGIN_VAR_RQCMDARG,
                         "Force to always compute memtable stats", nullptr,
                         nullptr, true);

static MYSQL_SYSVAR_UINT(
    force_compute_memtable_stats_cachetime,
    rocksdb_force_compute_memtable_stats_cachetime, PLUGIN_VAR_RQCMDARG,
    "Time in usecs to cache memtable estimates", nullptr, nullptr,
    /* default */ RDB_DEFAULT_FORCE_COMPUTE_MEMTABLE_STATS_CACHETIME,
    /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    debug_optimizer_no_zero_cardinality,
    rocksdb_debug_optimizer_no_zero_cardinality, PLUGIN_VAR_RQCMDARG,
    "In case if cardinality is zero, overrides it with some value", nullptr,
    nullptr, true);

static MYSQL_SYSVAR_UINT(debug_cardinality_multiplier,
                         rocksdb_debug_cardinality_multiplier,
                         PLUGIN_VAR_RQCMDARG,
                         "Cardinality multiplier used in tests", nullptr,
                         nullptr, /* default */ 2,
                         /* min */ 1, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_STR(compact_cf, rocksdb_compact_cf_name,
                        PLUGIN_VAR_RQCMDARG, "Compact column family",
                        rocksdb_compact_column_family,
                        rocksdb_rw_sysvar_update_noop, "");

static MYSQL_SYSVAR_STR(delete_cf, rocksdb_delete_cf_name, PLUGIN_VAR_RQCMDARG,
                        "Delete column family", rocksdb_delete_column_family,
                        rocksdb_rw_sysvar_update_noop, "");

static MYSQL_SYSVAR_STR(create_checkpoint, rocksdb_checkpoint_name,
                        PLUGIN_VAR_RQCMDARG, "Checkpoint directory",
                        rocksdb_create_checkpoint_validate,
                        rocksdb_rw_sysvar_update_noop, "");

static MYSQL_THDVAR_STR(create_temporary_checkpoint,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC |
                            PLUGIN_VAR_NOCMDOPT,
                        "Temporary checkpoint directory",
                        rocksdb_create_temporary_checkpoint_validate, nullptr,
                        nullptr);

static MYSQL_SYSVAR_BOOL(signal_drop_index_thread,
                         rocksdb_signal_drop_index_thread, PLUGIN_VAR_RQCMDARG,
                         "Wake up drop index thread", nullptr,
                         rocksdb_drop_index_wakeup_thread, false);

static MYSQL_SYSVAR_BOOL(pause_background_work, rocksdb_pause_background_work,
                         PLUGIN_VAR_RQCMDARG,
                         "Disable all rocksdb background operations", nullptr,
                         rocksdb_set_pause_background_work, false);

static MYSQL_THDVAR_BOOL(disable_file_deletions,
                         PLUGIN_VAR_NOCMDARG | PLUGIN_VAR_RQCMDARG,
                         "Prevent file deletions", nullptr,
                         rocksdb_disable_file_deletions_update, false);

static MYSQL_SYSVAR_BOOL(
    enable_ttl, rocksdb_enable_ttl, PLUGIN_VAR_RQCMDARG,
    "Enable expired TTL records to be dropped during compaction.", nullptr,
    nullptr, true);

static MYSQL_SYSVAR_BOOL(
    enable_ttl_read_filtering, rocksdb_enable_ttl_read_filtering,
    PLUGIN_VAR_RQCMDARG,
    "For tables with TTL, expired records are skipped/filtered out during "
    "processing and in query results. Disabling this will allow these records "
    "to be seen, but as a result rows may disappear in the middle of "
    "transactions as they are dropped during compaction. Use with caution.",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_INT(
    debug_ttl_rec_ts, rocksdb_debug_ttl_rec_ts, PLUGIN_VAR_RQCMDARG,
    "For debugging purposes only.  Overrides the TTL of records to "
    "now() + debug_ttl_rec_ts.  The value can be +/- to simulate "
    "a record inserted in the past vs a record inserted in the 'future'. "
    "A value of 0 denotes that the variable is not set. This variable is a "
    "no-op in non-debug builds.",
    nullptr, nullptr, 0, /* min */ -3600, /* max */ 3600, 0);

static MYSQL_SYSVAR_INT(
    debug_ttl_snapshot_ts, rocksdb_debug_ttl_snapshot_ts, PLUGIN_VAR_RQCMDARG,
    "For debugging purposes only.  Sets the snapshot during compaction to "
    "now() + debug_set_ttl_snapshot_ts.  The value can be +/- to simulate "
    "a snapshot in the past vs a snapshot created in the 'future'. "
    "A value of 0 denotes that the variable is not set. This variable is a "
    "no-op in non-debug builds.",
    nullptr, nullptr, 0, /* min */ -3600, /* max */ 3600, 0);

static MYSQL_SYSVAR_INT(
    debug_ttl_read_filter_ts, rocksdb_debug_ttl_read_filter_ts,
    PLUGIN_VAR_RQCMDARG,
    "For debugging purposes only.  Overrides the TTL read filtering time to "
    "time + debug_ttl_read_filter_ts. A value of 0 denotes that the variable "
    "is not set. This variable is a no-op in non-debug builds.",
    nullptr, nullptr, 0, /* min */ -3600, /* max */ 3600, 0);

static MYSQL_SYSVAR_BOOL(
    debug_ttl_ignore_pk, rocksdb_debug_ttl_ignore_pk, PLUGIN_VAR_RQCMDARG,
    "For debugging purposes only. If true, compaction filtering will not occur "
    "on PK TTL data. This variable is a no-op in non-debug builds.",
    nullptr, nullptr, false);

static MYSQL_SYSVAR_UINT(
    max_manual_compactions, rocksdb_max_manual_compactions, PLUGIN_VAR_RQCMDARG,
    "Maximum number of pending + ongoing number of manual compactions.",
    nullptr, nullptr, /* default */ 10, /* min */ 0, /* max */ UINT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    rollback_on_timeout, rocksdb_rollback_on_timeout, PLUGIN_VAR_OPCMDARG,
    "Whether to roll back the complete transaction or a single statement on "
    "lock wait timeout (a single statement by default)",
    NULL, NULL, false);

static MYSQL_SYSVAR_UINT(
    debug_manual_compaction_delay, rocksdb_debug_manual_compaction_delay,
    PLUGIN_VAR_RQCMDARG,
    "For debugging purposes only. Sleeping specified seconds "
    "for simulating long running compactions.",
    nullptr, nullptr, 0, /* min */ 0, /* max */ UINT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    reset_stats, rocksdb_reset_stats, PLUGIN_VAR_RQCMDARG,
    "Reset the RocksDB internal statistics without restarting the DB.", nullptr,
    rocksdb_set_reset_stats, false);

static MYSQL_SYSVAR_BOOL(ignore_unknown_options, rocksdb_ignore_unknown_options,
                         PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
                         "Enable ignoring unknown options passed to RocksDB",
                         nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(collect_sst_properties, rocksdb_collect_sst_properties,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Enables collecting SST file properties on each flush",
                         nullptr, nullptr, rocksdb_collect_sst_properties);

static MYSQL_SYSVAR_BOOL(
    force_flush_memtable_now, rocksdb_force_flush_memtable_now_var,
    PLUGIN_VAR_RQCMDARG,
    "Forces memstore flush which may block all write requests so be careful",
    rocksdb_force_flush_memtable_now, rocksdb_rw_sysvar_update_noop, false);

static MYSQL_SYSVAR_BOOL(compact_lzero_now, rocksdb_compact_lzero_now_var,
                         PLUGIN_VAR_RQCMDARG, "Compacts all L0 files.",
                         rocksdb_compact_lzero_now,
                         rocksdb_rw_sysvar_update_noop, false);

static MYSQL_SYSVAR_BOOL(
    force_flush_memtable_and_lzero_now,
    rocksdb_force_flush_memtable_and_lzero_now_var, PLUGIN_VAR_RQCMDARG,
    "Acts similar to force_flush_memtable_now, but also compacts all L0 files.",
    rocksdb_force_flush_memtable_and_lzero_now, rocksdb_rw_sysvar_update_noop,
    false);

static MYSQL_SYSVAR_BOOL(cancel_manual_compactions,
                         rocksdb_cancel_manual_compactions_var,
                         PLUGIN_VAR_RQCMDARG,
                         "Cancelling all ongoing manual compactions.",
                         rocksdb_cancel_manual_compactions,
                         rocksdb_rw_sysvar_update_noop, false);

static MYSQL_SYSVAR_UINT64_T(compaction_sequential_deletes,
                             rocksdb_compaction_sequential_deletes,
                             PLUGIN_VAR_RQCMDARG,
                             "RocksDB will trigger compaction for the file if "
                             "it has more than this number sequential deletes "
                             "per window",
                             nullptr, rocksdb_set_compaction_options,
                             DEFAULT_COMPACTION_SEQUENTIAL_DELETES,
                             /* min */ 0,
                             /* max */ MAX_COMPACTION_SEQUENTIAL_DELETES, 0);

static MYSQL_SYSVAR_UINT64_T(
    compaction_sequential_deletes_window,
    rocksdb_compaction_sequential_deletes_window, PLUGIN_VAR_RQCMDARG,
    "Size of the window for counting rocksdb_compaction_sequential_deletes",
    nullptr, rocksdb_set_compaction_options,
    DEFAULT_COMPACTION_SEQUENTIAL_DELETES_WINDOW,
    /* min */ 0, /* max */ MAX_COMPACTION_SEQUENTIAL_DELETES_WINDOW, 0);

static MYSQL_SYSVAR_LONGLONG(
    compaction_sequential_deletes_file_size,
    rocksdb_compaction_sequential_deletes_file_size, PLUGIN_VAR_RQCMDARG,
    "Minimum file size required for compaction_sequential_deletes", nullptr,
    rocksdb_set_compaction_options, 0L,
    /* min */ -1LL, /* max */ LLONG_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    compaction_sequential_deletes_count_sd,
    rocksdb_compaction_sequential_deletes_count_sd, PLUGIN_VAR_RQCMDARG,
    "Counting SingleDelete as rocksdb_compaction_sequential_deletes", nullptr,
    nullptr, rocksdb_compaction_sequential_deletes_count_sd);

static MYSQL_SYSVAR_BOOL(
    print_snapshot_conflict_queries, rocksdb_print_snapshot_conflict_queries,
    PLUGIN_VAR_RQCMDARG,
    "Logging queries that got snapshot conflict errors into *.err log", nullptr,
    nullptr, rocksdb_print_snapshot_conflict_queries);

static MYSQL_THDVAR_INT(checksums_pct,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                        "How many percentages of rows to be checksummed",
                        nullptr, nullptr, RDB_MAX_CHECKSUMS_PCT,
                        /* min */ 0, /* max */ RDB_MAX_CHECKSUMS_PCT, 0);

static MYSQL_THDVAR_BOOL(store_row_debug_checksums,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Include checksums when writing index/table records",
                         nullptr, nullptr, false /* default value */);

static MYSQL_THDVAR_BOOL(verify_row_debug_checksums,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Verify checksums when reading index/table records",
                         nullptr, nullptr, false /* default value */);

/*
  Crash-point enumeration hook (see rdb_crash_point()). It models a process
  crash (abort), not a power loss: data already handed to the OS survives.
  Caveats for test writers:
  - The counter is a session variable, so SET GLOBAL arms every session
    created afterwards, including replication applier and event threads,
    not only the test connection. Use SET SESSION.
  - A WAL flush ("flush_wal") that belongs to a binlog group commit runs on
    the group-commit leader and is counted in the leader's counter, so with
    concurrent sessions it is not necessarily counted in the session that
    issued the statement.
  - Only threads with a THD are counted. Background threads (compaction,
    drop index, periodic WAL sync) are never affected.
  - In release builds the variable exists but has no effect.
*/
static MYSQL_THDVAR_UINT(
    debug_crash_on_nth_durable_write, PLUGIN_VAR_RQCMDARG,
    "For testing, debug builds only: the N-th durable write made by this "
    "session's thread (transaction prepare/commit, write batch commit, "
    "bulk load ingest, WAL flush or checkpoint) aborts the server before it is "
    "executed, after logging "
    "which point fired. Every counted write decrements the value; 0 "
    "disables the hook. A no-op in non-debug builds.",
    nullptr, nullptr, /* default */ 0, /* min */ 0, /* max */ INT_MAX, 0);

static MYSQL_SYSVAR_BOOL(
    debug_unsynced_data_loss, rocksdb_debug_unsynced_data_loss,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "For testing, debug builds only: keep writes to RocksDB files in memory "
    "until they are synced, so that a crash loses them as a power cut "
    "would. A crash fired by rocksdb_debug_crash_on_nth_durable_write also "
    "removes the files whose directory entries were not synced. A no-op in "
    "non-debug builds.",
    nullptr, nullptr, false);

static MYSQL_THDVAR_BOOL(master_skip_tx_api,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_HINTUPDATEABLE,
                         "Skipping holding any lock on row access. "
                         "Not effective on slave.",
                         nullptr, nullptr, false);

#if defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) && ROCKSDB_INCLUDE_VALIDATE_TABLES
static MYSQL_SYSVAR_UINT(
    validate_tables, rocksdb_validate_tables,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "Verify all DD tables match all RocksDB tables (0 means no verification, "
    "1 means verify and fail on error, and 2 means verify but continue",
    nullptr, nullptr, 1 /* default value */, 0 /* min value */,
    2 /* max value */, 0);
#endif  // defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) &&
        // ROCKSDB_INCLUDE_VALIDATE_TABLES

static MYSQL_SYSVAR_STR(datadir, rocksdb_datadir,
                        PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
                        "RocksDB data directory", nullptr, nullptr,
                        "./.rocksdb");

static MYSQL_SYSVAR_UINT(
    table_stats_sampling_pct, rocksdb_table_stats_sampling_pct,
    PLUGIN_VAR_RQCMDARG,
    "Percentage of entries to sample when collecting statistics about table "
    "properties. Specify either 0 to sample everything or percentage "
    "[" STRINGIFY_ARG(RDB_TBL_STATS_SAMPLE_PCT_MIN) ".." STRINGIFY_ARG(
        RDB_TBL_STATS_SAMPLE_PCT_MAX) "]. "
                                      "By default " STRINGIFY_ARG(
                                          RDB_DEFAULT_TBL_STATS_SAMPLE_PCT) "% "
                                                                            "of"
                                                                            " e"
                                                                            "nt"
                                                                            "ri"
                                                                            "es"
                                                                            " a"
                                                                            "re"
                                                                            " "
                                                                            "sa"
                                                                            "mp"
                                                                            "le"
                                                                            "d"
                                                                            ".",
    nullptr, rocksdb_set_table_stats_sampling_pct, /* default */
    RDB_DEFAULT_TBL_STATS_SAMPLE_PCT, /* everything */ 0,
    /* max */ RDB_TBL_STATS_SAMPLE_PCT_MAX, 0);

static MYSQL_SYSVAR_UINT(table_stats_recalc_threshold_pct,
                         rocksdb_table_stats_recalc_threshold_pct,
                         PLUGIN_VAR_RQCMDARG,
                         "Percentage of number of modified rows over total "
                         "number of rows to trigger stats recalculation",
                         nullptr, nullptr, /* default */
                         rocksdb_table_stats_recalc_threshold_pct,
                         /* everything */ 0,
                         /* max */ RDB_TBL_STATS_RECALC_THRESHOLD_PCT_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(
    table_stats_recalc_threshold_count,
    rocksdb_table_stats_recalc_threshold_count, PLUGIN_VAR_RQCMDARG,
    "Number of modified rows to trigger stats recalculation", nullptr,
    nullptr, /* default */
    rocksdb_table_stats_recalc_threshold_count,
    /* everything */ 0,
    /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_INT(
    table_stats_background_thread_nice_value,
    rocksdb_table_stats_background_thread_nice_value,
    PLUGIN_VAR_RQCMDARG
#ifdef __APPLE__
        | PLUGIN_VAR_READONLY
#endif
    ,
    "nice value for index stats", rocksdb_index_stats_thread_renice, nullptr,
    /* default */ rocksdb_table_stats_background_thread_nice_value,
    /* min */ THREAD_PRIO_MIN, /* max */ THREAD_PRIO_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(
    table_stats_max_num_rows_scanned, rocksdb_table_stats_max_num_rows_scanned,
    PLUGIN_VAR_RQCMDARG,
    "The maximum number of rows to scan in table scan based "
    "cardinality calculation",
    nullptr, nullptr, /* default */
    0, /* everything */ 0,
    /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_UINT(
    stats_recalc_rate, rocksdb_stats_recalc_rate, PLUGIN_VAR_RQCMDARG,
    "The number of indexes per second to recalculate statistics for. 0 to "
    "disable background recalculation.",
    nullptr, nullptr, 0 /* default value */, 0 /* min value */,
    UINT_MAX /* max value */, 0);

static MYSQL_SYSVAR_BOOL(table_stats_use_table_scan,
                         rocksdb_table_stats_use_table_scan,
                         PLUGIN_VAR_RQCMDARG,
                         "Enable table scan based index calculation.", nullptr,
                         rocksdb_update_table_stats_use_table_scan,
                         rocksdb_table_stats_use_table_scan);

static MYSQL_SYSVAR_BOOL(table_stats_skip_system_cf,
                         rocksdb_table_stats_skip_system_cf,
                         PLUGIN_VAR_RQCMDARG,
                         "skip recording table stats for system column family",
                         nullptr, rocksdb_update_table_stats_skip_system_cf,
                         rocksdb_table_stats_skip_system_cf);

static MYSQL_SYSVAR_BOOL(
    allow_to_start_after_corruption, rocksdb_allow_to_start_after_corruption,
    PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
    "Allow server to start successfully when RocksDB corruption is detected.",
    nullptr, nullptr, false);

static MYSQL_SYSVAR_BOOL(
    no_create_column_family, rocksdb_no_create_column_family,
    PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
    "Do not allow creation of new Column Families through index comments.",
    nullptr, nullptr, false);

static MYSQL_SYSVAR_BOOL(
    enable_insert_with_update_caching,
    rocksdb_enable_insert_with_update_caching, PLUGIN_VAR_OPCMDARG,
    "Whether to enable optimization where we cache the read from a failed "
    "insertion attempt in INSERT ON DUPLICATE KEY UPDATE",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_STR(
    trace_block_cache_access, rocksdb_block_cache_trace_options_str,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
    "Block cache trace option string. The format is "
    "sampling_frequency:max_trace_file_size:trace_file_name. "
    "sampling_frequency and max_trace_file_size are positive integers. The "
    "block accesses are saved to the "
    "rocksdb_datadir/block_cache_traces/trace_file_name.",
    rocksdb_trace_block_cache_access, nullptr, "");

static MYSQL_SYSVAR_STR(
    trace_queries, rocksdb_trace_options_str,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
    "Trace option string. The format is "
    "sampling_frequency:max_trace_file_size:trace_file_name. "
    "sampling_frequency and max_trace_file_size are positive integers. The "
    "queries are saved to the "
    "rocksdb_datadir/queries_traces/trace_file_name.",
    rocksdb_trace_queries, nullptr, "");

static MYSQL_SYSVAR_ULONGLONG(
    max_compaction_history, rocksdb_max_compaction_history, PLUGIN_VAR_OPCMDARG,
    "Track history for at most this many completed compactions. "
    "The history is in the INFORMATION_SCHEMA.ROCKSDB_COMPACTION_HISTORY "
    "table.",
    nullptr, rocksdb_max_compaction_history_update,
    RDB_DEFAULT_MAX_COMPACTION_HISTORY, 0ULL /* min */, UINT64_MAX /* max */,
    0 /* blk */);

static MYSQL_SYSVAR_BOOL(skip_locks_if_skip_unique_check,
                         rocksdb_skip_locks_if_skip_unique_check,
                         PLUGIN_VAR_RQCMDARG,
                         "Skip row locking when unique checks are disabled.",
                         nullptr, nullptr, false);

static MYSQL_SYSVAR_BOOL(
    alter_column_default_inplace, rocksdb_alter_column_default_inplace,
    PLUGIN_VAR_RQCMDARG,
    "Allow inplace alter for alter column default operation", nullptr, nullptr,
    true);

static MYSQL_THDVAR_ULONGLONG(
    partial_index_sort_max_mem, PLUGIN_VAR_RQCMDARG,
    "Maximum memory to use when sorting an unmaterialized group for partial "
    "indexes. 0 means no limit.",
    nullptr, nullptr,
    /* default */ 0, /* min */ 0, /* max */ SIZE_T_MAX, 1);

static MYSQL_SYSVAR_BOOL(
    partial_index_blind_delete, rocksdb_partial_index_blind_delete,
    PLUGIN_VAR_RQCMDARG,
    "If OFF, always read from partial index to check if key exists before "
    "deleting. Otherwise, delete marker is unconditionally written.",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(
    partial_index_ignore_killed, rocksdb_partial_index_ignore_killed,
    PLUGIN_VAR_RQCMDARG,
    "If ON, partial index materialization will ignore the killed flag and "
    "continue materialization until completion. If queries are killed during "
    "materialization due to timeout, then the work done so far is wasted, and "
    "it is likely that killed query will be retried later, hitting the same "
    "problem.",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(enable_instant_ddl, rocksdb_enable_instant_ddl,
                         PLUGIN_VAR_RQCMDARG,
                         "Enable instant ddl during alter table if possible. "
                         "If false, no DDL can be executed as instant",
                         nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(
    enable_instant_ddl_for_append_column,
    rocksdb_enable_instant_ddl_for_append_column, PLUGIN_VAR_RQCMDARG,
    "Enable instant ddl for append column during alter table", nullptr, nullptr,
    false);
static MYSQL_SYSVAR_BOOL(
    enable_instant_ddl_for_column_default_changes,
    rocksdb_enable_instant_ddl_for_column_default_changes, PLUGIN_VAR_RQCMDARG,
    "Enable instant ddl for column default during alter table", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_BOOL(
    enable_instant_ddl_for_table_comment_changes,
    rocksdb_enable_instant_ddl_for_table_comment_changes, PLUGIN_VAR_RQCMDARG,
    "Enable instant ddl for table comment changes during alter table", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_BOOL(
    enable_instant_ddl_for_drop_index_changes,
    rocksdb_enable_instant_ddl_for_drop_index_changes, PLUGIN_VAR_RQCMDARG,
    "Enable instant ddl for index drop changes during alter table", nullptr,
    nullptr, false);

static MYSQL_SYSVAR_BOOL(enable_tmp_table, rocksdb_enable_tmp_table,
                         PLUGIN_VAR_READONLY, "Allow rocksdb tmp tables",
                         nullptr, nullptr, false);

static MYSQL_SYSVAR_BOOL(enable_delete_range_for_drop_index,
                         rocksdb_enable_delete_range_for_drop_index,
                         PLUGIN_VAR_RQCMDARG,
                         "Enable drop table/index by delete range", nullptr,
                         nullptr, false);

static MYSQL_SYSVAR_BOOL(alter_table_comment_inplace,
                         rocksdb_alter_table_comment_inplace,
                         PLUGIN_VAR_RQCMDARG,
                         "Allow inplace alter for alter table comment", nullptr,
                         nullptr, false);

static MYSQL_SYSVAR_BOOL(column_default_value_as_expression,
                         rocksdb_column_default_value_as_expression,
                         PLUGIN_VAR_RQCMDARG,
                         "allow column default value expressed in function",
                         nullptr, nullptr, true);

static MYSQL_SYSVAR_ULONGLONG(
    converter_record_cached_length, rocksdb_converter_record_cached_length,
    PLUGIN_VAR_RQCMDARG,
    "Maximum number of bytes to cache on table handler for encoding table "
    "record data. 0 means no limit.",
    nullptr, nullptr, /* default */ rocksdb_converter_record_cached_length,
    /* min */ 0, /* max */ UINT64_MAX, 0);

static MYSQL_SYSVAR_ENUM(
    file_checksums, rocksdb_file_checksums,
    PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
    "Whether to write and check RocksDB file-level checksums. "
    "CHECKSUMS_OFF: nothing, CHECKSUMS_WRITE_ONLY: write checksums but "
    "skips verification, CHECKSUMS_WRITE_AND_VERIFY: "
    "write checksums, and verify on DB::open",
    nullptr, nullptr, file_checksums_type::CHECKSUMS_OFF,
    &file_checksums_typelib);

static MYSQL_SYSVAR_BOOL(
    debug_skip_bloom_filter_check_on_iterator_bounds,
    rocksdb_debug_skip_bloom_filter_check_on_iterator_bounds,
    PLUGIN_VAR_RQCMDARG,
    "Allow iterator bounds to be set up for rocksdb even when the query range "
    "conditions would otherwise allow bloom filters to be used.",
    nullptr, nullptr, false);

static MYSQL_THDVAR_BOOL(
    enable_autoinc_compat_mode, PLUGIN_VAR_RQCMDARG,
    "if enabled, allow simple inserts generate consecutive autoinc values, "
    "similar to behavior as innodb_autoinc_lock_mode = 2",
    nullptr, nullptr, false);

static const int ROCKSDB_ASSUMED_KEY_VALUE_DISK_SIZE = 100;

static struct SYS_VAR *rocksdb_system_variables[] = {
    MYSQL_SYSVAR(gap_lock_raise_error),
    MYSQL_SYSVAR(lock_wait_timeout),
    MYSQL_SYSVAR(deadlock_detect),
    MYSQL_SYSVAR(deadlock_detect_depth),
    MYSQL_SYSVAR(commit_time_batch_for_recovery),
    MYSQL_SYSVAR(max_row_locks),
    MYSQL_SYSVAR(write_batch_max_bytes),
    MYSQL_SYSVAR(write_batch_mem_free_threshold),
    MYSQL_SYSVAR(write_batch_flush_threshold),
    MYSQL_SYSVAR(lock_scanned_rows),
    MYSQL_SYSVAR(bulk_load),
    MYSQL_SYSVAR(bulk_load_allow_sk),
    MYSQL_SYSVAR(bulk_load_allow_unsorted),
    MYSQL_SYSVAR(bulk_load_fail_if_not_bottommost_level),
    MYSQL_SYSVAR(bulk_load_use_sst_partitioner),
    MYSQL_SYSVAR(bulk_load_enable_unique_key_check),
    MYSQL_SYSVAR(bulk_load_compression_parallel_threads),
    MYSQL_SYSVAR(bulk_load_history_size),
    MYSQL_SYSVAR(trace_sst_api),
    MYSQL_SYSVAR(commit_in_the_middle),
    MYSQL_SYSVAR(blind_delete_primary_key),
    MYSQL_SYSVAR(enable_iterate_bounds),
    MYSQL_SYSVAR(check_iterate_bounds),
#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
    MYSQL_SYSVAR(read_free_rpl_tables),
    MYSQL_SYSVAR(read_free_rpl),
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
    MYSQL_SYSVAR(rpl_skip_tx_api),
    MYSQL_SYSVAR(bulk_load_size),
    MYSQL_SYSVAR(bulk_load_partial_index),
    MYSQL_SYSVAR(merge_buf_size),
    MYSQL_SYSVAR(enable_bulk_load_api),
    MYSQL_SYSVAR(enable_pipelined_write),
    MYSQL_SYSVAR(skip_bulk_load_notify_ddl),
    MYSQL_SYSVAR(enable_remove_orphaned_dropped_cfs),
    MYSQL_SYSVAR(tmpdir),
    MYSQL_SYSVAR(merge_combine_read_size),
    MYSQL_SYSVAR(merge_tmp_file_removal_delay_ms),
    MYSQL_SYSVAR(skip_bloom_filter_on_read),

    MYSQL_SYSVAR(create_if_missing),
    MYSQL_SYSVAR(concurrent_prepare),
    MYSQL_SYSVAR(two_write_queues),
    MYSQL_SYSVAR(manual_wal_flush),
    MYSQL_SYSVAR(write_policy),
    MYSQL_SYSVAR(create_missing_column_families),
    MYSQL_SYSVAR(error_if_exists),
    MYSQL_SYSVAR(paranoid_checks),
    MYSQL_SYSVAR(rate_limiter_bytes_per_sec),
    MYSQL_SYSVAR(sst_mgr_rate_bytes_per_sec),
    MYSQL_SYSVAR(max_trash_db_ratio_pct),
    MYSQL_SYSVAR(delayed_write_rate),
    MYSQL_SYSVAR(max_latest_deadlocks),
    MYSQL_SYSVAR(info_log_level),
    MYSQL_SYSVAR(max_open_files),
    MYSQL_SYSVAR(max_file_opening_threads),
    MYSQL_SYSVAR(max_total_wal_size),
    MYSQL_SYSVAR(use_fsync),
    MYSQL_SYSVAR(wal_dir),
    MYSQL_SYSVAR(persistent_cache_path),
    MYSQL_SYSVAR(persistent_cache_size_mb),
    MYSQL_SYSVAR(wsenv_path),
    MYSQL_SYSVAR(delete_obsolete_files_period_micros),
    MYSQL_SYSVAR(max_background_jobs),
    MYSQL_SYSVAR(max_background_flushes),
    MYSQL_SYSVAR(max_background_compactions),
    MYSQL_SYSVAR(max_bottom_pri_background_compactions),
    MYSQL_SYSVAR(max_log_file_size),
    MYSQL_SYSVAR(max_subcompactions),
    MYSQL_SYSVAR(log_file_time_to_roll),
    MYSQL_SYSVAR(keep_log_file_num),
    MYSQL_SYSVAR(max_manifest_file_size),
    MYSQL_SYSVAR(table_cache_numshardbits),
    MYSQL_SYSVAR(block_cache_numshardbits),
    MYSQL_SYSVAR(wal_ttl_seconds),
    MYSQL_SYSVAR(wal_size_limit_mb),
    MYSQL_SYSVAR(manifest_preallocation_size),
    MYSQL_SYSVAR(use_direct_reads),
    MYSQL_SYSVAR(use_direct_io_for_flush_and_compaction),
    MYSQL_SYSVAR(allow_mmap_reads),
    MYSQL_SYSVAR(allow_mmap_writes),
    MYSQL_SYSVAR(is_fd_close_on_exec),
    MYSQL_SYSVAR(stats_dump_period_sec),
    MYSQL_SYSVAR(advise_random_on_open),
    MYSQL_SYSVAR(db_write_buffer_size),
    MYSQL_SYSVAR(use_adaptive_mutex),
    MYSQL_SYSVAR(bytes_per_sync),
    MYSQL_SYSVAR(wal_bytes_per_sync),
    MYSQL_SYSVAR(enable_thread_tracking),
    MYSQL_SYSVAR(perf_context_level),
    MYSQL_SYSVAR(wal_recovery_mode),
    MYSQL_SYSVAR(track_and_verify_wals_in_manifest),
    MYSQL_SYSVAR(stats_level),
    MYSQL_SYSVAR(compaction_readahead_size),
    MYSQL_SYSVAR(allow_concurrent_memtable_write),
    MYSQL_SYSVAR(enable_write_thread_adaptive_yield),

    MYSQL_SYSVAR(block_cache_size),
    MYSQL_SYSVAR(sim_cache_size),
    MYSQL_SYSVAR(use_io_uring),
    MYSQL_SYSVAR(use_hyper_clock_cache),
    MYSQL_SYSVAR(cache_high_pri_pool_ratio),
    MYSQL_SYSVAR(cache_dump),
    MYSQL_SYSVAR(cache_index_and_filter_blocks),
    MYSQL_SYSVAR(cache_index_and_filter_with_high_priority),
    MYSQL_SYSVAR(pin_l0_filter_and_index_blocks_in_cache),
    MYSQL_SYSVAR(index_type),
    MYSQL_SYSVAR(no_block_cache),
    MYSQL_SYSVAR(block_size),
    MYSQL_SYSVAR(charge_memory),
    MYSQL_SYSVAR(use_write_buffer_manager),
    MYSQL_SYSVAR(block_size_deviation),
    MYSQL_SYSVAR(block_restart_interval),
    MYSQL_SYSVAR(whole_key_filtering),

    MYSQL_SYSVAR(default_cf_options),
    MYSQL_SYSVAR(override_cf_options),
    MYSQL_SYSVAR(update_cf_options),
    MYSQL_SYSVAR(use_default_sk_cf),
    MYSQL_SYSVAR(allow_unsafe_alter),

    MYSQL_SYSVAR(flush_log_at_trx_commit),
    MYSQL_SYSVAR(write_disable_wal),
    MYSQL_SYSVAR(write_disable_wal_save),
    MYSQL_SYSVAR(write_ignore_missing_column_families),
    MYSQL_SYSVAR(protection_bytes_per_key),

    MYSQL_SYSVAR(skip_fill_cache),
    MYSQL_SYSVAR(unsafe_for_binlog),

    MYSQL_SYSVAR(records_in_range),
    MYSQL_SYSVAR(force_index_records_in_range),
    MYSQL_SYSVAR(records_in_range_dive_threshold),
    MYSQL_SYSVAR(debug_optimizer_n_rows),
    MYSQL_SYSVAR(force_compute_memtable_stats),
    MYSQL_SYSVAR(force_compute_memtable_stats_cachetime),
    MYSQL_SYSVAR(debug_optimizer_no_zero_cardinality),
    MYSQL_SYSVAR(debug_cardinality_multiplier),

    MYSQL_SYSVAR(compact_cf),
    MYSQL_SYSVAR(delete_cf),
    MYSQL_SYSVAR(signal_drop_index_thread),
    MYSQL_SYSVAR(pause_background_work),
    MYSQL_SYSVAR(ignore_unknown_options),
    MYSQL_SYSVAR(collect_sst_properties),
    MYSQL_SYSVAR(force_flush_memtable_now),
    MYSQL_SYSVAR(force_flush_memtable_and_lzero_now),
    MYSQL_SYSVAR(compact_lzero_now),
    MYSQL_SYSVAR(cancel_manual_compactions),
    MYSQL_SYSVAR(enable_ttl),
    MYSQL_SYSVAR(enable_ttl_read_filtering),
    MYSQL_SYSVAR(debug_ttl_rec_ts),
    MYSQL_SYSVAR(debug_ttl_snapshot_ts),
    MYSQL_SYSVAR(debug_ttl_read_filter_ts),
    MYSQL_SYSVAR(debug_ttl_ignore_pk),
    MYSQL_SYSVAR(reset_stats),

    MYSQL_SYSVAR(compaction_sequential_deletes),
    MYSQL_SYSVAR(compaction_sequential_deletes_window),
    MYSQL_SYSVAR(compaction_sequential_deletes_file_size),
    MYSQL_SYSVAR(compaction_sequential_deletes_count_sd),
    MYSQL_SYSVAR(print_snapshot_conflict_queries),

    MYSQL_SYSVAR(datadir),
    MYSQL_SYSVAR(create_checkpoint),
    MYSQL_SYSVAR(create_temporary_checkpoint),
    MYSQL_SYSVAR(disable_file_deletions),

    MYSQL_SYSVAR(checksums_pct),
    MYSQL_SYSVAR(store_row_debug_checksums),
    MYSQL_SYSVAR(verify_row_debug_checksums),
    MYSQL_SYSVAR(debug_crash_on_nth_durable_write),
    MYSQL_SYSVAR(debug_unsynced_data_loss),
    MYSQL_SYSVAR(master_skip_tx_api),

#if defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) && ROCKSDB_INCLUDE_VALIDATE_TABLES
    MYSQL_SYSVAR(validate_tables),
#endif  // defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) &&
        // ROCKSDB_INCLUDE_VALIDATE_TABLES
    MYSQL_SYSVAR(table_stats_sampling_pct),
    MYSQL_SYSVAR(table_stats_recalc_threshold_pct),
    MYSQL_SYSVAR(table_stats_recalc_threshold_count),
    MYSQL_SYSVAR(table_stats_max_num_rows_scanned),
    MYSQL_SYSVAR(table_stats_use_table_scan),
    MYSQL_SYSVAR(table_stats_skip_system_cf),
    MYSQL_SYSVAR(table_stats_background_thread_nice_value),

    MYSQL_SYSVAR(allow_to_start_after_corruption),
    MYSQL_SYSVAR(no_create_column_family),
    MYSQL_SYSVAR(stats_recalc_rate),
    MYSQL_SYSVAR(debug_manual_compaction_delay),
    MYSQL_SYSVAR(max_manual_compactions),
    MYSQL_SYSVAR(manual_compaction_threads),
    MYSQL_SYSVAR(manual_compaction_bottommost_level),
    MYSQL_SYSVAR(rollback_on_timeout),

    MYSQL_SYSVAR(enable_insert_with_update_caching),
    MYSQL_SYSVAR(trace_block_cache_access),
    MYSQL_SYSVAR(trace_queries),
    MYSQL_SYSVAR(max_compaction_history),
    MYSQL_SYSVAR(skip_locks_if_skip_unique_check),
    MYSQL_SYSVAR(alter_column_default_inplace),
    MYSQL_SYSVAR(partial_index_sort_max_mem),
    MYSQL_SYSVAR(partial_index_blind_delete),
    MYSQL_SYSVAR(partial_index_ignore_killed),
    MYSQL_SYSVAR(enable_instant_ddl),
    MYSQL_SYSVAR(enable_instant_ddl_for_append_column),
    MYSQL_SYSVAR(enable_instant_ddl_for_column_default_changes),
    MYSQL_SYSVAR(enable_instant_ddl_for_table_comment_changes),
    MYSQL_SYSVAR(enable_instant_ddl_for_drop_index_changes),
    MYSQL_SYSVAR(enable_tmp_table),
    MYSQL_SYSVAR(alter_table_comment_inplace),
    MYSQL_SYSVAR(column_default_value_as_expression),
    MYSQL_SYSVAR(enable_delete_range_for_drop_index),
    MYSQL_SYSVAR(corrupt_data_action),
    MYSQL_SYSVAR(invalid_create_option_action),
    MYSQL_SYSVAR(io_error_action),
    MYSQL_SYSVAR(converter_record_cached_length),
    MYSQL_SYSVAR(file_checksums),
    MYSQL_SYSVAR(debug_skip_bloom_filter_check_on_iterator_bounds),
    MYSQL_SYSVAR(enable_autoinc_compat_mode),
    nullptr};

static bool is_tmp_table(const std::string &tablename) {
  if (tablename.find(TMP_SCHEMA_NAME) == 0) {
    // should land this case only if rocksdb_enable_tmp_table is enabled.
    assert(rocksdb_enable_tmp_table);
    return true;
  } else {
    return false;
  }
}

static int rocksdb_compact_column_family(THD *const thd,
                                         struct SYS_VAR *const var,
                                         void *const var_ptr,
                                         struct st_mysql_value *const value) {
  char buff[STRING_BUFFER_USUAL_SIZE];
  int len = sizeof(buff);

  assert(value != nullptr);

  if (const char *const cf = value->val_str(value, buff, &len)) {
    DBUG_EXECUTE_IF("rocksdb_compact_column_family", {
      static constexpr char act[] =
          "now signal ready_to_mark_cf_dropped_in_compact_column_family "
          "wait_for mark_cf_dropped_done_in_compact_column_family";
      assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
    });

    std::string cf_name = std::string(cf);
    // use rocksdb_compact_cf="" or "default" to compact default CF
    if (cf_name.empty()) cf_name = DEFAULT_CF_NAME;

    auto cfh = cf_manager.get_cf(cf_name);
    if (cfh != nullptr && rdb != nullptr) {
      rocksdb::BottommostLevelCompaction bottommost_level_compaction =
          (rocksdb::BottommostLevelCompaction)THDVAR(
              thd, manual_compaction_bottommost_level);

      int mc_id = rdb_mc_thread.request_manual_compaction(
          cfh, nullptr, nullptr, THDVAR(thd, manual_compaction_threads),
          bottommost_level_compaction);
      if (mc_id == -1) {
        my_error(ER_INTERNAL_ERROR, MYF(0),
                 "Can't schedule more manual compactions. "
                 "Increase rocksdb_max_manual_compactions or stop issuing "
                 "more manual compactions.");
        return HA_EXIT_FAILURE;
      } else if (mc_id < 0) {
        return HA_EXIT_FAILURE;
      }

      auto grd =
          create_scope_guard([&]() { rdb_mc_thread.set_client_done(mc_id); });
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "Manual compaction of column family: %s\n", cf);
      // Checking thd state every short cycle (100ms). This is for allowing to
      // exiting this function without waiting for CompactRange to finish.
      Rdb_manual_compaction_thread::Manual_compaction_request::mc_state
          mc_status;
      do {
        my_sleep(100000);
        mc_status = rdb_mc_thread.manual_compaction_state(mc_id);
      } while (!thd->killed &&
               (mc_status == Rdb_manual_compaction_thread::
                                 Manual_compaction_request::PENDING ||
                mc_status == Rdb_manual_compaction_thread::
                                 Manual_compaction_request::RUNNING));

      bool mc_timeout = false;
      if (thd->killed) {
        // Cancelling pending or running manual compaction with 60s timeout
        mc_timeout = rdb_mc_thread.cancel_manual_compaction_request(mc_id, 600);
      }

      mc_status = rdb_mc_thread.manual_compaction_state(mc_id);
      if (mc_status !=
          Rdb_manual_compaction_thread::Manual_compaction_request::SUCCESS) {
        std::string msg = "Manual Compaction Failed. Reason: ";
        if (thd->killed) {
          msg += "Cancelled by client.";
        } else if (mc_status == Rdb_manual_compaction_thread::
                                    Manual_compaction_request::CANCEL) {
          msg += "Cancelled by server.";
        } else {
          msg += "General failures.";
        }
        if (mc_timeout) {
          msg += " (timeout)";
        }
        my_error(ER_INTERNAL_ERROR, MYF(0), msg.c_str());
        return HA_EXIT_FAILURE;
      }
    }
  }
  return HA_EXIT_SUCCESS;
}

/*
 * Serializes an xid to a string so that it can
 * be used as a rocksdb transaction name
 */
static std::string rdb_xid_to_string(const XID &src) {
  assert(src.get_gtrid_length() >= 0 && src.get_gtrid_length() <= MAXGTRIDSIZE);
  assert(src.get_bqual_length() >= 0 && src.get_bqual_length() <= MAXBQUALSIZE);

  std::string buf;
  buf.reserve(RDB_XIDHDR_LEN + src.get_gtrid_length() + src.get_bqual_length());

  /*
   * expand formatID to fill 8 bytes if it doesn't already
   * then reinterpret bit pattern as unsigned and store in network order
   */
  uchar fidbuf[RDB_FORMATID_SZ];
  int64 signed_fid8 = src.get_format_id();
  const uint64 raw_fid8 = *reinterpret_cast<uint64 *>(&signed_fid8);
  rdb_netbuf_store_uint64(fidbuf, raw_fid8);
  buf.append(reinterpret_cast<const char *>(fidbuf), RDB_FORMATID_SZ);

  buf.push_back(src.get_gtrid_length());
  buf.push_back(src.get_bqual_length());
  buf.append(src.get_data(),
             (src.get_gtrid_length()) + (src.get_bqual_length()));
  return buf;
}

/*
  Prepared XA transactions.

  The server keeps an externally coordinated (XA) transaction prepared across
  a restart only if an engine reports it as prepared in the transaction
  coordinator (TC) (handlerton::recover_prepared_in_tc) or it is found in the
  last binary log. RocksDB knows only that a transaction is prepared, so
  MyRocks keeps a marker per XA transaction in the __system__ column family
  (Rdb_key_def::XA_PREPARED):
  - written at XA PREPARE before the transaction is prepared in RocksDB, with
    the row locks that recovery cannot derive from the transaction's writes,
    so it is durable whenever the prepared transaction is;
  - marked prepared in TC when XA PREPARE completes in TC
    (set_prepared_in_tc, after the binary log write);
  - deleted after the transaction is committed or rolled back.
*/
static Rdb_dict_manager *rdb_xa_dict_manager() {
  return dict_manager.get_dict_manager_selector_non_const(
      false /*is_tmp_table*/);
}

namespace {
/* Calls a function for each key that a write batch writes. */
class Rdb_xa_write_keys : public rocksdb::WriteBatch::Handler {
 public:
  using Fn = std::function<rocksdb::Status(uint32_t, const rocksdb::Slice &)>;
  explicit Rdb_xa_write_keys(Fn fn) : m_fn(std::move(fn)) {}

  rocksdb::Status PutCF(uint32_t cf_id, const rocksdb::Slice &key,
                        const rocksdb::Slice &) override {
    return m_fn(cf_id, key);
  }
  rocksdb::Status PutEntityCF(uint32_t cf_id, const rocksdb::Slice &key,
                              const rocksdb::Slice &) override {
    return m_fn(cf_id, key);
  }
  rocksdb::Status DeleteCF(uint32_t cf_id, const rocksdb::Slice &key) override {
    return m_fn(cf_id, key);
  }
  rocksdb::Status SingleDeleteCF(uint32_t cf_id,
                                 const rocksdb::Slice &key) override {
    return m_fn(cf_id, key);
  }
  // Merges (auto-increment values in the __system__ column family) and
  // range deletes do not lock rows.
  rocksdb::Status MergeCF(uint32_t, const rocksdb::Slice &,
                          const rocksdb::Slice &) override {
    return rocksdb::Status::OK();
  }
  rocksdb::Status DeleteRangeCF(uint32_t, const rocksdb::Slice &,
                                const rocksdb::Slice &) override {
    return rocksdb::Status::OK();
  }
  rocksdb::Status MarkBeginPrepare(bool) override {
    return rocksdb::Status::OK();
  }
  rocksdb::Status MarkEndPrepare(const rocksdb::Slice &) override {
    return rocksdb::Status::OK();
  }
  rocksdb::Status MarkNoop(bool) override { return rocksdb::Status::OK(); }
  rocksdb::Status MarkRollback(const rocksdb::Slice &) override {
    return rocksdb::Status::OK();
  }
  rocksdb::Status MarkCommit(const rocksdb::Slice &) override {
    return rocksdb::Status::OK();
  }

 private:
  const Fn m_fn;
};
}  // namespace

/*
  Row locks of a prepared XA transaction that recovery cannot derive from its
  writes, serialized for the marker: locks without a write in the
  transaction's write batch, such as the unique secondary key prefixes that
  MyRocks locks to enforce uniqueness, and locking reads.

  Under write_unprepared the write batch keeps only the writes that are not
  flushed yet. Recovery tracks the keys of every batch the transaction wrote,
  so written_keys, the keys it wrote (if known), are left out as well.
*/
using Rdb_xa_key_set = std::set<std::pair<uint32_t, std::string>>;

static void rdb_xa_append_lock(std::string *const locks, uint32_t cf_id,
                               bool exclusive, const rocksdb::Slice &key) {
  uchar buf[sizeof(uint32)];
  rdb_netbuf_store_uint32(buf, cf_id);
  locks->append(reinterpret_cast<const char *>(buf), sizeof(buf));
  locks->push_back(exclusive ? 1 : 0);
  rdb_netbuf_store_uint32(buf, key.size());
  locks->append(reinterpret_cast<const char *>(buf), sizeof(buf));
  locks->append(key.data(), key.size());
}

static std::string rdb_xa_locks_to_keep(
    rocksdb::Transaction *const trx, const Rdb_xa_key_set *const written_keys) {
  Rdb_xa_key_set written;
  Rdb_xa_write_keys collect(
      [&written](uint32_t cf_id, const rocksdb::Slice &key) {
        written.emplace(cf_id, key.ToString());
        return rocksdb::Status::OK();
      });
  (void)trx->GetWriteBatch()->GetWriteBatch()->Iterate(&collect);
  if (written_keys != nullptr) {
    written.insert(written_keys->begin(), written_keys->end());
  }

  std::string locks;
#ifndef NDEBUG
  uint n_locks = 0;
#endif
  const rocksdb::LockTracker &tracker =
      static_cast<rocksdb::TransactionBaseImpl *>(trx)->GetTrackedLocks();
  const std::unique_ptr<rocksdb::LockTracker::ColumnFamilyIterator> cf_it(
      tracker.GetColumnFamilyIterator());
  while (cf_it->HasNext()) {
    const rocksdb::ColumnFamilyId cf_id = cf_it->Next();
    const std::unique_ptr<rocksdb::LockTracker::KeyIterator> key_it(
        tracker.GetKeyIterator(cf_id));
    while (key_it->HasNext()) {
      const std::string &key = key_it->Next();
      if (written.count({cf_id, key}) != 0) continue;
      const rocksdb::PointLockStatus status =
          tracker.GetPointLockStatus(cf_id, key);
      if (!status.locked) continue;
      rdb_xa_append_lock(&locks, cf_id, status.exclusive, key);
#ifndef NDEBUG
      n_locks++;
#endif
    }
  }
  DBUG_EXECUTE_IF("myrocks_xa_log_marker_locks", {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "XA marker keeps %u row locks", n_locks);
  });
  return locks;
}

/* Write the marker of a prepared XA transaction. @return true on error */
[[nodiscard]] static bool rdb_xa_marker_write(const std::string &name,
                                              uint flags,
                                              const std::string &locks,
                                              bool sync) {
  Rdb_dict_manager *const dm = rdb_xa_dict_manager();
  auto wb = Rdb_dict_manager::begin();
  dm->add_xa_prepared(wb, name, flags, locks);
  return dm->commit(wb, sync) != HA_EXIT_SUCCESS;
}

/*
  Delete the marker of a finished XA transaction. Not synced: a later
  durable write makes the delete durable too, and recovery removes markers
  of transactions that are no longer prepared.
*/
static void rdb_xa_marker_delete(const std::string &name) {
  DBUG_EXECUTE_IF("myrocks_crash_before_xa_marker_delete", DBUG_SUICIDE(););
  Rdb_dict_manager *const dm = rdb_xa_dict_manager();
  auto wb = Rdb_dict_manager::begin();
  dm->delete_xa_prepared(wb, name);
  (void)dm->commit(wb, false /*sync*/);
}

/*
  Write the engine log to the OS after XA COMMIT or XA ROLLBACK finished a
  prepared XA transaction, as rocksdb_set_prepared_in_tc() does for its XA
  PREPARE. With rocksdb_flush_log_at_trx_commit=2, manual_wal_flush keeps the
  completion in a RocksDB buffer, and a process crash would bring back the
  acknowledged transaction as prepared. With the binary log
  (HA_IGNORE_DURABILITY in its group commit) recovery finishes it from the
  binary log; with 1 the completion is synced, and with 0 it is written by
  the background thread, as any commit.

  @return true on error
*/
[[nodiscard]] static bool rdb_xa_flush_completion(THD *const thd) {
  if (rocksdb_flush_log_at_trx_commit != FLUSH_LOG_BACKGROUND ||
      (thd != nullptr &&
       thd_get_durability_property(thd) == HA_IGNORE_DURABILITY)) {
    return false;
  }
  const rocksdb::Status s = rdb->FlushWAL(false);
  if (!s.ok()) {
    rdb_log_status_error(s);
    return true;
  }
  return false;
}

///////////////////////////////////////////////////////////////////////////////////////////

/*
  Drop index thread's control
*/

static void rocksdb_drop_index_wakeup_thread(
    my_core::THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  if (*static_cast<const bool *>(save)) {
    rdb_drop_idx_thread.signal();
  }
}

static uint32_t rocksdb_perf_context_level(THD *const thd) {
  assert(thd != nullptr);

  const int session_perf_context_level = THDVAR(thd, perf_context_level);
  if (session_perf_context_level > rocksdb::PerfLevel::kUninitialized) {
    return session_perf_context_level;
  }

  /*
    Fallback to global thdvar, if session specific one was not set to a valid
    value.
  */

  const int global_perf_context_level = THDVAR(nullptr, perf_context_level);
  if (global_perf_context_level > rocksdb::PerfLevel::kUninitialized) {
    return global_perf_context_level;
  }

  return rocksdb::PerfLevel::kDisable;
}

rocksdb::IngestExternalFileOptions
rocksdb_bulk_load_ingest_external_file_options(THD *const thd) {
  rocksdb::IngestExternalFileOptions opts;
  opts.move_files = true;
  opts.snapshot_consistency = false;
  opts.allow_global_seqno = false;
  opts.allow_blocking_flush = false;
  opts.fail_if_not_bottommost_level =
      THDVAR(thd, bulk_load_fail_if_not_bottommost_level);
  return opts;
}

std::string dump_ingest_external_file_options(
    const rocksdb::IngestExternalFileOptions &opts) {
  std::ostringstream s;
  s << "{move_files=" << opts.move_files
    << ",failed_move_fall_back_to_copy=" << opts.failed_move_fall_back_to_copy
    << ",snapshot_consistency=" << opts.snapshot_consistency
    << ",allow_global_seqno=" << opts.allow_global_seqno
    << ",allow_blocking_flush=" << opts.allow_blocking_flush
    << ",ingest_behind=" << opts.ingest_behind
    << ",write_global_seqno=" << opts.write_global_seqno
    << ",verify_checksums_before_ingest=" << opts.verify_checksums_before_ingest
    << ",verify_checksums_readahead_size="
    << opts.verify_checksums_readahead_size
    << ",verify_file_checksum=" << opts.verify_file_checksum
    << ",fail_if_not_bottommost_level=" << opts.fail_if_not_bottommost_level
    << "}";
  return s.str();
}

/*
  Very short (functor-like) interface to be passed to
  Rdb_transaction::walk_tx_list()
*/

interface Rdb_tx_list_walker {
  virtual ~Rdb_tx_list_walker() {}
  virtual void process_tran(const Rdb_transaction *const) = 0;
};

/*
  This is a helper class that is passed to RocksDB to get notifications when
  a snapshot gets created.
*/

class Rdb_snapshot_notifier : public rocksdb::TransactionNotifier {
  Rdb_transaction *m_owning_tx;

  void SnapshotCreated(const rocksdb::Snapshot *snapshot) override;

 public:
  Rdb_snapshot_notifier(const Rdb_snapshot_notifier &) = delete;
  Rdb_snapshot_notifier &operator=(const Rdb_snapshot_notifier &) = delete;

  explicit Rdb_snapshot_notifier(Rdb_transaction *const owning_tx)
      : m_owning_tx(owning_tx) {}

  // If the owning Rdb_transaction gets destructed we need to not reference
  // it anymore.
  void detach() { m_owning_tx = nullptr; }
};

[[nodiscard]] static bool is_autocommit(const THD &thd) {
  return !my_core::thd_test_options(&thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN);
}

// The global list of currently-active MyRocks transactions, implemented as a
// doubly-linked intrusive linked list. The list is sorted with the oldest
// snapshot timestamp transaction at the head. The tail of the list contains
// transactions that did not have yet a snapshot opened and there is a pointer
// to the newest transaction with a snapshot in the middle of the list.
// Transactions without snapshots are inserted to the tail, and reinserted to
// the middle as they acquire their first snapshots.
class [[nodiscard]] Rdb_transaction_list final {
 private:
  static Rds_mysql_mutex mutex;
  static Rdb_transaction *head;
  static Rdb_transaction *tail;
  static Rdb_transaction *newest_tx_with_snapshot;

  static void do_erase(Rdb_transaction *tx);
  static void fixup_newest_snapshot_after_erase(
      const Rdb_transaction *erased_tx);
  static void do_insert_without_snapshot(Rdb_transaction *tx);
  [[nodiscard]] static std::int64_t oldest_timestamp_locked();

 public:
  static void init() { mutex.init(key_mutex_tx_list, MY_MUTEX_INIT_FAST); }

  static void shutdown() {
    assert(head == nullptr);
    assert(tail == nullptr);
    assert(newest_tx_with_snapshot == nullptr);
    mutex.destroy();
  }

  static void insert_without_snapshot(Rdb_transaction *tx);
  static void erase(Rdb_transaction *tx);
  static void reinsert_with_snapshot(Rdb_transaction *tx, std::int64_t ts);
  static void reinsert_without_snapshot(Rdb_transaction *tx);

  static void for_each(Rdb_tx_list_walker &walker);

  /**
    Take a prepared transaction by its XID name, to finish it by XID.

    The server publishes a detached XA transaction (XA PREPARE with
    xa_detach_on_prepare=ON, or a disconnect) before it asks the engine to
    detach it from the session, so another session can finish it while the
    owning session object still points to it. Under the list mutex, which
    detach_prepared_tx() holds too, make every session object forget the
    transaction. The caller then finishes and deletes it.

    @return the prepared transaction, now owned by the caller, or nullptr
  */
  [[nodiscard]] static rocksdb::Transaction *take_prepared_tx_by_name(
      const std::string &name);

  static void lock() { RDB_MUTEX_LOCK_CHECK(mutex); }
  static void unlock() { RDB_MUTEX_UNLOCK_CHECK(mutex); }

  [[nodiscard]] static std::int64_t oldest_timestamp();

#ifndef NDEBUG
  static std::int64_t check_node(const Rdb_transaction *tx, std::int64_t ts);
  [[nodiscard]] static bool contains(const Rdb_transaction *tx);
#endif

  Rdb_transaction_list() = delete;
  Rdb_transaction_list(const Rdb_transaction_list &) = delete;
  Rdb_transaction_list(Rdb_transaction_list &&) = delete;
  Rdb_transaction_list &operator=(const Rdb_transaction_list &) = delete;
  Rdb_transaction_list &operator=(Rdb_transaction_list &&) = delete;
  ~Rdb_transaction_list() = delete;
};

Rds_mysql_mutex Rdb_transaction_list::mutex;
Rdb_transaction *Rdb_transaction_list::head{nullptr};
Rdb_transaction *Rdb_transaction_list::tail{nullptr};
Rdb_transaction *Rdb_transaction_list::newest_tx_with_snapshot{nullptr};

// Bump an atomic counter that can be read from multiple threads but written
// only by one thread. More efficient than
// fetch_add(1, std::memory_order_relaxed);
template <typename T>
void private_ctr_inc(T &ctr) noexcept {
  ctr.store(ctr.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// Decrement an atomic counter that can be read from multiple threads but
// written only by one thread. More efficient than
// fetch_sub(1, std::memory_order_relaxed);
template <typename T>
void private_ctr_dec(T &ctr) noexcept {
  ctr.store(ctr.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

/*
  Memory a write batch keeps after it is cleared: its buffer keeps its
  capacity, also after a rollback to a savepoint shrank its data.
*/
static size_t rdb_write_batch_memory(const rocksdb::WriteBatch &batch) {
  return batch.Data().capacity();
}

/* Whether to free a write batch instead of reusing it */
static bool rdb_should_free_write_batch(size_t memory) {
  const bool free = rocksdb_write_batch_mem_free_threshold > 0 &&
                    memory > rocksdb_write_batch_mem_free_threshold;
  DBUG_EXECUTE_IF("myrocks_trace_write_batch_mem_free", {
    if (free) {
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "Freeing a write batch of %zu bytes", memory);
    }
  });
  return free;
}

/* This is the base class for transactions when interacting with rocksdb.
 */
class Rdb_transaction {
 private:
  friend class Rdb_transaction_list;

  // Accesses from other threads protected by Rdb_transaction_list::mutex
  Rdb_transaction *next{nullptr};
  Rdb_transaction *prev{nullptr};

  /** The timestamp of the earliest snapshot in the transaction, which does not
  change even if the snapshot gets renewed or released. It is used to ensure
  that the TTL filtering returns the same set of the rows throughout the
  transaction lifetime. Zero if the transaction hasn't acquired a snapshot
  yet. Writes and reads from other threads are protected by
  Rdb_transaction_list::mutex. */
  std::int64_t m_earliest_snapshot_ts = 0;

  std::atomic<std::size_t> m_num_ongoing_bulk_load = 0;

 protected:
  /// The timestamp of the current snapshot in the transaction
  std::atomic<std::int64_t> m_snapshot_ts = 0;

  std::atomic<ulonglong> m_write_count = 0;
  std::atomic<ulonglong> m_insert_count = 0;
  std::atomic<ulonglong> m_update_count = 0;
  std::atomic<ulonglong> m_delete_count = 0;
  // per row data
  std::atomic<ulonglong> m_row_lock_count = 0;

  // Read from other threads, does not change after constructing the object
  THD *const m_thd;

  /*
    This is used by transactions started with "START TRANSACTION WITH "
    "CONSISTENT [ROCKSDB] SNAPSHOT". When tx_read_only is turned on,
    snapshot has to be created via DB::GetSnapshot(), not via Transaction
    API. Read from other threads.
  */
  std::atomic<bool> m_tx_read_only{false};

  // Cached value of @@rocksdb_lock_wait_timeout
  std::atomic<int> m_timeout_sec = 0;

  // The remaining fields cannot be accessed from other threads
  std::unordered_map<GL_INDEX_ID, ulonglong> m_auto_incr_map;

  bool m_is_delayed_snapshot = false;

 private:
  std::unordered_set<Rdb_tbl_def *> modified_tables;

  /*
    Number of write operations this transaction had when we took the last
    savepoint (the idea is not to take another savepoint if we haven't made
    any changes)
  */
  ulonglong m_writes_at_last_savepoint;

  bool m_ddl_transaction = false;

 protected:
  Rdb_io_perf *m_tbl_io_perf;

  /* Maximum number of locks the transaction can have */
  ulonglong m_max_row_locks;

  bool m_rollback_only = false;

  std::shared_ptr<Rdb_snapshot_notifier> m_notifier;

  rocksdb::ReadOptions m_read_opts;

  // This should be used only when updating binlog information.
  [[nodiscard]] virtual rocksdb::WriteBatchBase &get_write_batch() = 0;
  virtual bool commit_no_binlog() = 0;
  virtual rocksdb::Iterator *get_iterator(
      const rocksdb::ReadOptions &options,
      rocksdb::ColumnFamilyHandle *column_family) = 0;

  /*
    @detail
      This function takes in the WriteBatch of the transaction to add
      all the AUTO_INCREMENT merges. It does so by iterating through
      m_auto_incr_map and then constructing key/value pairs to call merge upon.

    @param wb
   */
  [[nodiscard]] rocksdb::Status merge_auto_incr_map(
      rocksdb::WriteBatchBase &wb) {
    // Iterate through the merge map merging all keys into data dictionary.
    rocksdb::Status s;
    for (auto &it : m_auto_incr_map) {
      s = dict_manager.get_dict_manager_selector_const(it.first.cf_id)
              ->put_auto_incr_val(wb, it.first, it.second);
      if (!s.ok()) {
        return s;
      }
    }
    m_auto_incr_map.clear();
    return s;
  }

  void reset_ddl_transaction() { m_ddl_transaction = false; }

 protected:
  /*
    The following two are helper functions to be overloaded by child classes.
    They should provide RocksDB's savepoint semantics.
  */
  virtual void do_set_savepoint() = 0;
  virtual rocksdb::Status do_pop_savepoint() = 0;
  virtual void do_rollback_to_savepoint() = 0;

 public:
  /*
    Tracks the number of tables in use through external_lock.
    This should not be reset during start_tx().
  */
  int64_t m_n_mysql_tables_in_use = 0;

  /*
    for distinction between rdb_transaction_impl and rdb_writebatch_impl
    when using walk tx list. Safe to call from other threads.
  */
  virtual bool is_writebatch_trx() const = 0;

  int set_status_error(THD *const thd, const rocksdb::Status &s,
                       const Rdb_key_def &kd,
                       const Rdb_tbl_def *const tbl_def) {
    assert(!s.ok());
    assert(tbl_def != nullptr);

    if (s.IsTimedOut()) {
      /*
        SQL layer has weird expectations. If we return an error when
        doing a read in DELETE IGNORE, it will ignore the error ("because it's
        an IGNORE command!) but then will fail an assert, because "error code
        was returned, but no error happened".  Do what InnoDB's
        convert_error_code_to_mysql() does: force a statement
        rollback before returning HA_ERR_LOCK_WAIT_TIMEOUT:
        */
      thd->mark_transaction_to_rollback(
          static_cast<bool>(rocksdb_rollback_on_timeout));

      rocksdb_row_lock_wait_timeouts++;

      return HA_ERR_LOCK_WAIT_TIMEOUT;
    }

    if (s.IsDeadlock()) {
      thd->mark_transaction_to_rollback(true /* whole transaction */);
      rocksdb_row_lock_deadlocks++;
      return HA_ERR_LOCK_DEADLOCK;
    } else if (s.IsBusy()) {
      rocksdb_snapshot_conflict_errors++;
      if (rocksdb_print_snapshot_conflict_queries) {
        char user_host_buff[MAX_USER_HOST_SIZE + 1];
        make_user_name(thd->security_context(), user_host_buff);
        LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                        "Got snapshot conflict errors: User: %s Query: %.*s",
                        user_host_buff, static_cast<int>(thd->query().length),
                        thd->query().str);
      }
      return HA_ERR_ROCKSDB_STATUS_BUSY;
    }

    if (s.IsIOError() || s.IsCorruption()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_GENERAL);
    }

    return ha_rocksdb::rdb_error_to_mysql(s);
  }

  // Safe to call from other threads
  THD *get_thd() const { return m_thd; }

  /* Used for tracking io_perf counters */
  void io_perf_start(Rdb_io_perf *const io_perf) {
    /*
      Since perf_context is tracked per thread, it is difficult and expensive
      to maintain perf_context on a per table basis. Therefore, roll all
      perf_context data into the first table used in a query. This works well
      for single table queries and is probably good enough for queries that hit
      multiple tables.

      perf_context stats gathering is started when the table lock is acquired
      or when ha_rocksdb::start_stmt is called in case of LOCK TABLES. They
      are recorded when the table lock is released, or when commit/rollback
      is called on the transaction, whichever comes first. Table lock release
      and commit/rollback can happen in different orders. In the case where
      the lock is released before commit/rollback is called, an extra step to
      gather stats during commit/rollback is needed.
    */
    if (m_tbl_io_perf == nullptr &&
        io_perf->start(rocksdb_perf_context_level(m_thd))) {
      m_tbl_io_perf = io_perf;
    }
  }

  void io_perf_end_and_record(void) {
    if (m_tbl_io_perf != nullptr) {
      m_tbl_io_perf->end_and_record(rocksdb_perf_context_level(m_thd));
      m_tbl_io_perf = nullptr;
    }
  }

  void io_perf_end_and_record(Rdb_io_perf *const io_perf) {
    if (m_tbl_io_perf == io_perf) {
      io_perf_end_and_record();
    }
  }

  void set_params(THD *thd) {
    if (thd_tx_is_dd_trx(thd)) {
      assert(is_autocommit(*thd));
      assert(get_row_lock_count() == 0);
      assert(thd_tx_is_read_only(thd));
      assert(thd_get_trx_isolation(thd) == ISO_READ_COMMITTED);
      m_max_row_locks = 0;
    } else {
      const auto timeout = THDVAR(thd, lock_wait_timeout);
      m_timeout_sec.store(timeout, std::memory_order_relaxed);
      m_max_row_locks = THDVAR(thd, max_row_locks);
      set_lock_timeout(timeout);
    }
  }

  void set_ddl_transaction() {
    assert(!is_ac_nl_ro_rc_transaction());
    m_ddl_transaction = true;
  }

  [[nodiscard]] bool is_ddl_transaction() const { return m_ddl_transaction; }

  // Safe to call from other threads
  [[nodiscard]] std::int64_t get_earliest_snapshot_ts() const noexcept {
    const auto result = m_earliest_snapshot_ts;

    // A later snapshot can have an older timestamp if the wall clock went
    // back, so only the sign is checked.
    assert(result >= 0);

    return result;
  }

  // Safe to call from other threads
  [[nodiscard]] std::int64_t get_snapshot_ts() const noexcept {
    const auto result = m_snapshot_ts.load(std::memory_order_relaxed);

    assert(result >= 0);
    assert(m_earliest_snapshot_ts >= 0);

    return result;
  }

  virtual void set_lock_timeout(int timeout_sec_arg) = 0;

  // Safe to call from other threads
  [[nodiscard]] ulonglong get_write_count() const noexcept {
    return m_write_count.load(std::memory_order_relaxed);
  }

  // Safe to call from other threads
  [[nodiscard]] ulonglong get_insert_count() const noexcept {
    return m_insert_count.load(std::memory_order_relaxed);
  }

  // Safe to call from other threads
  [[nodiscard]] ulonglong get_update_count() const noexcept {
    return m_update_count.load(std::memory_order_relaxed);
  }

  // Safe to call from other threads
  [[nodiscard]] ulonglong get_delete_count() const noexcept {
    return m_delete_count.load(std::memory_order_relaxed);
  }

  // Safe to call from other threads
  [[nodiscard]] ulonglong get_row_lock_count() const noexcept {
    return m_row_lock_count.load(std::memory_order_relaxed);
  }

  void incr_insert_count() {
    assert(!is_ac_nl_ro_rc_transaction());
    // Unlike with incr_update_count and incr_delete_count below, inserts may
    // happen without a snapshot, i.e. during a bulk load.

    private_ctr_inc(m_insert_count);
  }

  void incr_update_count() {
    assert(!is_ac_nl_ro_rc_transaction());
    // A write batch applies read-free replication updates without a snapshot
    // when skip_locks_if_skip_unique_check skips the uniqueness check.
    assert(get_snapshot_ts() != 0 || is_writebatch_trx());

    private_ctr_inc(m_update_count);
  }

  void incr_delete_count() {
    assert(!is_ac_nl_ro_rc_transaction());
    // A write batch (rocksdb_rpl_skip_tx_api) applies read-free replication
    // deletes without a snapshot.
    assert(get_snapshot_ts() != 0 || is_writebatch_trx());

    private_ctr_inc(m_delete_count);
  }

  void incr_row_lock_count() {
    assert(!is_ac_nl_ro_rc_transaction());
    assert(get_snapshot_ts() != 0);

    private_ctr_inc(m_row_lock_count);
  }

  ulonglong get_max_row_lock_count() const {
    assert(get_row_lock_count() <= m_max_row_locks || get_thd()->rli_slave);
    return m_max_row_locks;
  }

#ifndef NDEBUG
  [[nodiscard]] bool is_ac_nl_ro_rc_transaction() const {
    const auto result = get_max_row_lock_count() == 0;
    if (result) {
      assert(is_autocommit(*get_thd()));
      assert(get_row_lock_count() == 0);
      assert(thd_tx_is_read_only(get_thd()));
      assert(thd_get_trx_isolation(get_thd()) == ISO_READ_COMMITTED);
    }
    return result;
  }
#endif

  // Safe to call from other threads
  [[nodiscard]] int get_timeout_sec() const noexcept {
    return m_timeout_sec.load(std::memory_order_relaxed);
  }

  virtual void set_sync(bool sync) = 0;

  virtual void release_lock(const Rdb_key_def &key_descr,
                            const std::string &rowkey, bool force = false) = 0;

  virtual bool prepare() = 0;

  bool commit() {
    if (get_write_count() == 0) {
      rollback();
      return false;
    } else if (m_rollback_only) {
      assert(!is_ac_nl_ro_rc_transaction());
      /* Transactions marked as rollback_only are expected to be rolled back at
      prepare(). But there are some exceptions like below that prepare() is
      never called and commit() is called instead.
        1. Binlog is disabled
        2. No modification exists in binlog cache for the transaction (#195)
      In both cases, rolling back transaction is safe. Nothing is written to
      binlog. */
      my_error(ER_ROLLBACK_ONLY, MYF(0));
      rollback();
      return true;
    } else {
      assert(!is_ac_nl_ro_rc_transaction());
      return commit_no_binlog();
    }
  }

  virtual void rollback() = 0;

  /**
    Detach a prepared XA transaction from this object without rolling it
    back. The prepared rocksdb::Transaction stays registered in the
    TransactionDB under its XID name and is finished later by
    rocksdb_commit_by_xid() / rocksdb_rollback_by_xid().

    @return true if a prepared transaction was detached
  */
  virtual bool detach_prepared_tx() { return false; }

  /**
    Forget trx if this object still points to it. Called with the
    Rdb_transaction_list mutex held by take_prepared_tx_by_name().
  */
  virtual void forget_prepared_tx(const rocksdb::Transaction *trx
                                  [[maybe_unused]]) {}

  /**
    Mark the prepared XA transaction as prepared in the transaction
    coordinator (handlerton::set_prepared_in_tc).

    @return HA_EXIT_SUCCESS or an error code
  */
  virtual int set_prepared_in_tc(bool sync [[maybe_unused]]) {
    return HA_EXIT_SUCCESS;
  }

  /**
    Write the marker of an XA transaction that is about to be prepared.

    @return true on error
  */
  virtual bool write_xa_marker() { return false; }

  [[nodiscard]] bool can_acquire_snapshot_without_conflicts() const {
    return my_core::thd_tx_isolation(m_thd) <= ISO_READ_COMMITTED;
  }

  void snapshot_created(const rocksdb::Snapshot *const snapshot) {
    assert(snapshot != nullptr);

    m_read_opts.snapshot = snapshot;
    auto snapshot_ts = snapshot->GetUnixTime();
    // Simulate the wall clock going back since the earliest snapshot
    DBUG_EXECUTE_IF("myrocks_snapshot_clock_back", { snapshot_ts -= 3600; });
    m_snapshot_ts.store(snapshot_ts, std::memory_order_relaxed);

    DEBUG_SYNC(m_thd, "rocksdb_snapshot_before_publication");
    const auto earliest_ts = get_earliest_snapshot_ts();
    // Keep the first snapshot's time, even if the wall clock went back.
    if (earliest_ts == 0) {
      const auto new_earliest_ts = snapshot->GetUnixTime();
      Rdb_transaction_list::reinsert_with_snapshot(this, new_earliest_ts);
    }
    m_is_delayed_snapshot = false;
  }

  virtual void acquire_snapshot(bool acquire_now) = 0;
  virtual void release_snapshot() = 0;

  bool has_snapshot() const { return m_read_opts.snapshot != nullptr; }

  /*
    Release a snapshot that was taken only for an internal read, such as
    ha_rocksdb::open() loading the auto-increment or hidden PK value. Such a
    read is not part of a registered transaction, so it must not leave the
    first-snapshot time behind for TTL filtering and compaction.
  */
  void release_internal_snapshot(bool had_snapshot_ts) {
    release_snapshot();
    if (!had_snapshot_ts) Rdb_transaction_list::reinsert_without_snapshot(this);
  }

 private:
  Rdb_bulk_load_context *m_bulk_load_ctx = nullptr;

  Rdb_bulk_load_context *get_bulk_load_ctx() {
    if (!m_bulk_load_ctx) {
      m_bulk_load_ctx = get_bulk_load_ctx_from_thd(m_thd);
      m_num_ongoing_bulk_load.store(m_bulk_load_ctx->num_bulk_load(),
                                    std::memory_order_relaxed);
    }
    return m_bulk_load_ctx;
  }

  /*
    Used to check for duplicate entries during fast unique secondary index
    creation.
  */
  struct unique_sk_buf_info {
    bool sk_buf_switch = false;
    rocksdb::Slice sk_memcmp_key;
    rocksdb::Slice sk_memcmp_key_old;
    uchar *dup_sk_buf = nullptr;
    uchar *dup_sk_buf_old = nullptr;

    /*
      This method is meant to be called back to back during inplace creation
      of unique indexes.  It will switch between two buffers, which
      will each store the memcmp form of secondary keys, which are then
      converted to slices in sk_memcmp_key or sk_memcmp_key_old.

      Switching buffers on each iteration allows us to retain the
      sk_memcmp_key_old value for duplicate comparison.
    */
    inline uchar *swap_and_get_sk_buf() {
      sk_buf_switch = !sk_buf_switch;
      return sk_buf_switch ? dup_sk_buf : dup_sk_buf_old;
    }

    ~unique_sk_buf_info() {
      my_free(dup_sk_buf);
      dup_sk_buf = nullptr;
      my_free(dup_sk_buf_old);
      dup_sk_buf_old = nullptr;
    }
  };

  /*
    Calls IngestExternalFiles() under rdb_bulk_load_ingest_mutex, see the
    comment there for why ingests must not run concurrently.
  */
  rocksdb::Status ingest_external_files_serialised(
      const std::vector<rocksdb::IngestExternalFileArg> &args) {
    if (mysql_mutex_trylock(&rdb_bulk_load_ingest_mutex) != 0) {
      PSI_stage_info old_stage;
      m_thd->enter_stage(&stage_waiting_for_bulk_load_ingest, &old_stage,
                         __func__, __FILE__, __LINE__);
      RDB_MUTEX_LOCK_CHECK(rdb_bulk_load_ingest_mutex);
      m_thd->enter_stage(&old_stage, nullptr, __func__, __FILE__, __LINE__);
    }
    DEBUG_SYNC(m_thd, "rocksdb.bulk_load_ingest_locked");
    const rocksdb::Status s = rdb->IngestExternalFiles(args);
    RDB_MUTEX_UNLOCK_CHECK(rdb_bulk_load_ingest_mutex);
    return s;
  }

  /*
    Ingest one set of bulk-load files. Debug builds can make the ingest refuse
    the files without calling RocksDB, so that the files are not moved.
  */
  rocksdb::Status try_ingest_bulk_load_files(
      const std::vector<rocksdb::IngestExternalFileArg> &args,
      uint attempt MY_ATTRIBUTE((__unused__))) {
#ifndef NDEBUG
    if (DBUG_EVALUATE_IF("rocksdb_bulk_load_ingest_refuse_always", true,
                         false) ||
        (attempt < 3 &&
         DBUG_EVALUATE_IF("rocksdb_bulk_load_ingest_refuse_3", true, false))) {
      return rocksdb::Status::InvalidArgument(
          Rdb_sst_info::k_global_seqno_required);
    }
    if (attempt == 0 &&
        DBUG_EVALUATE_IF("rocksdb_bulk_load_ingest_need_flush", true, false)) {
      return rocksdb::Status::InvalidArgument(
          Rdb_sst_info::k_ingest_requires_flush);
    }
#endif
    return ingest_external_files_serialised(args);
  }

  /* Key range of a file to ingest, see bulk_load_files_overlap_rows(). */
  struct bulk_load_file_range {
    rocksdb::ColumnFamilyHandle *cf;
    std::string smallest;
    std::string largest;
  };

  /*
    Read the smallest and the largest key of every file to ingest. Returns
    false when a file cannot be read.
  */
  bool get_bulk_load_file_ranges(
      const std::vector<rocksdb::IngestExternalFileArg> &args,
      std::vector<bulk_load_file_range> *ranges) {
    for (const auto &arg : args) {
      const rocksdb::Options cf_options = rdb->GetOptions(arg.column_family);
      for (const auto &file : arg.external_files) {
        rocksdb::SstFileReader reader(cf_options);
        if (!reader.Open(file).ok()) return false;
        std::unique_ptr<rocksdb::Iterator> it(
            reader.NewIterator(rocksdb::ReadOptions()));
        it->SeekToFirst();
        if (!it->Valid()) {
          if (!it->status().ok()) return false;
          continue;
        }
        bulk_load_file_range range{arg.column_family, it->key().ToString(),
                                   std::string()};
        it->SeekToLast();
        if (!it->Valid()) return false;
        range.largest = it->key().ToString();
        ranges->push_back(std::move(range));
      }
    }
    return true;
  }

  /*
    Whether a row that is visible in the database lies inside the key range of
    one of the files to ingest. RocksDB refuses such files because they overlap
    existing data, and no retry can help. An entry that is not visible (a
    deleted row) is not found by this check. The seek skips a bounded number
    of deleted entries; when it gives up, *unknown is set.
  */
  bool bulk_load_files_overlap_rows(
      const std::vector<bulk_load_file_range> &ranges, bool *unknown) {
    *unknown = false;
    rocksdb::ReadOptions read_opts;
    read_opts.total_order_seek = true;
    read_opts.max_skippable_internal_keys = 10000;
    for (const auto &range : ranges) {
      std::unique_ptr<rocksdb::Iterator> it(
          rdb->NewIterator(read_opts, range.cf));
      it->Seek(range.smallest);
      if (it->Valid()) {
        if (range.cf->GetComparator()->Compare(it->key(), range.largest) <= 0)
          return true;
      } else if (!it->status().ok()) {
        *unknown = true;
        return false;
      }
    }
    return false;
  }

  /* Flush the memtables of the column families of the files to ingest. */
  rocksdb::Status flush_bulk_load_cfs(
      const std::vector<rocksdb::IngestExternalFileArg> &args) {
    std::vector<rocksdb::ColumnFamilyHandle *> cfs;
    for (const auto &arg : args) cfs.push_back(arg.column_family);
    rocksdb::FlushOptions flush_opts;
    flush_opts.wait = true;
    flush_opts.allow_write_stall = true;
    return rdb->Flush(flush_opts, cfs);
  }

  /*
    Ingest the bulk-load files and retry the refusals that do not come from
    existing rows.

    RocksDB refuses a file that needs a global sequence number, which MyRocks
    disables, or that cannot be placed at the bottommost level
    (Status::TryAgain). Besides existing rows, the cause can be a running
    compaction, a manual CompactRange or another ingest whose key range
    covers the file. Those refusals are transient. When no visible row lies in
    the files' key ranges, the ingest is retried: with the SST partitioner,
    first after a compaction of the loaded index ranges, as for PS-11754, and
    then with a growing sleep, at most about 2.5 s in total. When a row lies
    in the range, the load fails at once.

    MyRocks ingests with allow_blocking_flush=false, so RocksDB refuses a file
    whose range has data in a memtable. The memtables are then flushed here,
    outside of the ingest, and the ingest is retried once. RocksDB would
    otherwise flush while it holds the write queue, which stops every write
    to the database until the flush has finished.
  */
  rocksdb::Status ingest_bulk_load_files(
      const std::vector<rocksdb::IngestExternalFileArg> &args) {
    assert(!is_ac_nl_ro_rc_transaction());

    DBUG_EXECUTE_IF("rocksdb_bulk_load_ingest_fail",
                    return rocksdb::Status::InvalidArgument(
                        Rdb_sst_info::k_global_seqno_required););

    // Backoff: sleep 2 ms, 4 ms, ..., 2 ms * n, at most 2.55 s in total (50
    // sleeps). This bound was measured with the RocksDB revert removed, and it
    // only applies to refusals that do not come from existing rows.
    constexpr uint64_t backoff_step_us = 2000;
    constexpr uint64_t max_backoff_total_us = 2550000;
    // A compaction that starts after the retry compaction can again produce a
    // bottommost file over the loaded indexes, so compact a few times. The
    // compaction is not exclusive: it waits for running compactions over the
    // same key range and then cuts the bottommost files at the index
    // boundaries (PS-11754).
    constexpr uint max_compaction_retries = 3;

    auto ctx = get_bulk_load_ctx();
    auto &bulk_load_index_registry = ctx->bulk_load_index_registry();
    uint attempt = 0;
    uint compaction_retries = 0;
    uint backoff_retries = 0;
    uint64_t backoff_total_us = 0;
    bool flushed = false;
    std::vector<bulk_load_file_range> file_ranges;
    bool file_ranges_read = false;
    bool file_ranges_known = false;
    RDB_CRASH_POINT("bulk_load_ingest");
    rocksdb::Status s = try_ingest_bulk_load_files(args, attempt++);

    while (!s.ok()) {
      const bool need_flush =
          s.IsInvalidArgument() && s.getState() != nullptr &&
          strcmp(s.getState(), Rdb_sst_info::k_ingest_requires_flush) == 0;
      const bool refused =
          s.IsTryAgain() ||
          (s.IsInvalidArgument() && s.getState() != nullptr &&
           strcmp(s.getState(), Rdb_sst_info::k_global_seqno_required) == 0);
      const bool partitioner =
          bulk_load_index_registry.index_registered_in_sst_partitioner();

      if (!refused && !need_flush &&
          !(partitioner && compaction_retries < max_compaction_retries)) {
        break;
      }

      if ((refused || need_flush) && !file_ranges_read) {
        file_ranges_read = true;
        file_ranges_known = get_bulk_load_file_ranges(args, &file_ranges);
      }
      // Without the key ranges the cause cannot be told: keep the status.
      if ((refused || need_flush) && !file_ranges_known) break;
      bool overlap_unknown = false;
      const bool overlap =
          (refused || need_flush) &&
          bulk_load_files_overlap_rows(file_ranges, &overlap_unknown);
      // Too many deleted entries in the range: they are what RocksDB sees,
      // and no retry helps. Keep the status.
      if (overlap_unknown) break;
      if (overlap) {
        // NO_LINT_DEBUG
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: bulk load ingest refused, existing rows "
                        "overlap the loaded rows. status = %s",
                        s.ToString().c_str());
        s = rocksdb::Status::InvalidArgument(
            Rdb_sst_info::k_global_seqno_required);
        break;
      }

      if (need_flush) {
        if (flushed) break;
        flushed = true;
        // NO_LINT_DEBUG
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: bulk load ingest needs a memtable flush, "
                        "flushing and retrying");
        s = flush_bulk_load_cfs(args);
        if (!s.ok()) {
          // NO_LINT_DEBUG
          LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                          "MyRocks: flush failed in bulk load. "
                          "status code = %d, status = %s",
                          s.code(), s.ToString().c_str());
          return s;
        }
        DEBUG_SYNC(m_thd, "rocksdb.bulk_load_after_flush");
        s = try_ingest_bulk_load_files(args, attempt++);
        continue;
      }

      if (partitioner && compaction_retries < max_compaction_retries) {
        compaction_retries++;
        // NO_LINT_DEBUG
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: failed to bulk load, retry %u with "
                        "compaction. status code = %d, status = %s",
                        compaction_retries, s.code(), s.ToString().c_str());
        s = bulk_load_index_registry.compact_index_ranges(
            rdb, getCompactRangeOptions());
        if (!s.ok()) {
          // NO_LINT_DEBUG
          LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                          "MyRocks: compaction failed in bulk load. "
                          "status code = %d, status = %s",
                          s.code(), s.ToString().c_str());
          return s;
        }
        DEBUG_SYNC(m_thd, "rocksdb.bulk_load_after_retry_compaction");
        // try again after compaction
        RDB_CRASH_POINT("bulk_load_ingest_retry");
        s = try_ingest_bulk_load_files(args, attempt++);
        continue;
      }

      const uint64_t sleep_us = backoff_step_us * (backoff_retries + 1);
      if (backoff_total_us + sleep_us > max_backoff_total_us) {
        rocksdb_bulk_load_ingest_retry_exhausted++;
        // NO_LINT_DEBUG
        LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                        "MyRocks: bulk load ingest still refused after %u "
                        "retries, no existing row overlaps the loaded rows. "
                        "status = %s",
                        backoff_retries, s.ToString().c_str());
        s = rocksdb::Status::Busy(Rdb_sst_info::k_ingest_blocked);
        break;
      }
      if (backoff_retries == 0) {
        DEBUG_SYNC(m_thd, "rocksdb.bulk_load_before_ingest_backoff");
      }
      // Sleep in slices so that KILL QUERY ends the wait quickly.
      for (uint64_t slept = 0; slept < sleep_us;) {
        if (m_thd != nullptr && thd_killed(m_thd)) {
          return rocksdb::Status::Aborted(Rdb_sst_info::k_ingest_interrupted);
        }
        const uint64_t slice = std::min<uint64_t>(sleep_us - slept, 10000);
        my_sleep(slice);
        slept += slice;
      }
      if (m_thd != nullptr && thd_killed(m_thd)) {
        return rocksdb::Status::Aborted(Rdb_sst_info::k_ingest_interrupted);
      }
      backoff_total_us += sleep_us;
      backoff_retries++;
      s = try_ingest_bulk_load_files(args, attempt++);
    }

    if (s.ok() && attempt > 1) rocksdb_bulk_load_ingest_retried++;
    return s;
  }

 public:
  [[nodiscard]] int get_key_merge(Rdb_table_handler *table_handler,
                                  const Rdb_key_def &kd,
                                  Rdb_index_merge **key_merge) {
    assert(!is_ac_nl_ro_rc_transaction());
    auto kd_gl_id = kd.get_gl_index_id();
    auto ctx = get_bulk_load_ctx();
    Rdb_index_merge *existing_key_merge = ctx->find_key_merge(kd_gl_id);
    if (existing_key_merge) {
      *key_merge = existing_key_merge;
      return HA_EXIT_SUCCESS;
    }

    auto *const thd = get_thd();
    return ctx->add_key_merge(
        table_handler->m_table_name, kd, get_rocksdb_tmpdir(),
        THDVAR(thd, merge_buf_size), THDVAR(thd, merge_combine_read_size),
        THDVAR(thd, merge_tmp_file_removal_delay_ms), key_merge);
  }

  int finish_bulk_load(bool *is_critical_error = nullptr,
                       bool print_client_error = true,
                       TABLE *table_arg = nullptr) {
    int rtn =
        commit_bulk_load(is_critical_error, print_client_error, table_arg);
    auto ctx = get_bulk_load_ctx();
    ctx->complete_bulk_load_session(rtn);
    m_num_ongoing_bulk_load.store(0, std::memory_order_relaxed);
    return rtn;
  }

  [[nodiscard]] bool bulk_load_session_active() {
    return get_bulk_load_ctx()->active();
  }

  void complete_bulk_load_session(int rtn) {
    get_bulk_load_ctx()->complete_bulk_load_session(rtn);
  }

  /* Drop the uncommitted bulk-load data of the given indexes */
  void discard_bulk_load(
      const std::unordered_set<std::shared_ptr<Rdb_key_def>> &indexes) {
    auto ctx = get_bulk_load_ctx();
    for (const auto &kd : indexes) {
      ctx->discard_index(kd->get_gl_index_id());
    }
    m_num_ongoing_bulk_load.store(ctx->num_bulk_load(),
                                  std::memory_order_relaxed);
  }

  /* Finish bulk loading for all table handlers belongs to one connection */
  int commit_bulk_load(bool *is_critical_error = nullptr,
                       bool print_client_error = true,
                       TABLE *table_arg = nullptr, uint *dup_keyno = nullptr) {
    auto ctx = get_bulk_load_ctx();
    if (ctx->num_bulk_load() == 0) {
      if (is_critical_error) {
        *is_critical_error = false;
      }
      return HA_EXIT_SUCCESS;
    }

    assert(!is_ac_nl_ro_rc_transaction());

    const auto trace_sst_api = THDVAR(m_thd, trace_sst_api);
    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "SST Tracing : Finishing bulk loading operation for table '%s'",
          ctx->table_name());
    }

    Ensure_cleanup cleanup([&]() {
      // Always clear everything regardless of success/failure
      ctx->clear_current_bulk_load();
      m_num_ongoing_bulk_load.store(0, std::memory_order_relaxed);
    });

    int rc = 0;
    if (is_critical_error) {
      *is_critical_error = true;
    }

    // PREPARE phase: finish all on-going bulk loading Rdb_sst_info and
    // collect all Rdb_sst_commit_info containing (SST files, cf)
    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "SST Tracing : Finishing '%zu' active SST files",
                      ctx->num_bulk_load());
    }

    int rc2 = 0;
    std::vector<Rdb_sst_info::Rdb_sst_commit_info> sst_commit_list;
    sst_commit_list.reserve(ctx->num_bulk_load());

    for (const auto &sst_info : ctx->curr_bulk_load()) {
      Rdb_sst_info::Rdb_sst_commit_info commit_info;

      // Commit the list of SST files and move it to the end of
      // sst_commit_list, effectively transfer the ownership over
      rc2 = sst_info.second->finish(&commit_info, print_client_error);
      if (rc2 && rc == 0) {
        // Don't return yet - make sure we finish all the SST infos
        rc = rc2;
      }

      // Make sure we have work to do - we might be losing the race
      if (rc2 == 0 && commit_info.has_work()) {
        sst_commit_list.emplace_back(std::move(commit_info));
        assert(!commit_info.has_work());
      }
    }

    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "SST Tracing : All active SST files finished");
    }

    if (rc) {
      return rc;
    }

    // MERGING Phase: Flush the index_merge sort buffers into SST files in
    // Rdb_sst_info and collect all Rdb_sst_commit_info containing
    // (SST files, cf)
    if (ctx->num_key_merge() > 0) {
      if (trace_sst_api) {
        // NO_LINT_DEBUG
        LogPluginErrMsg(
            INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
            "SST Tracing : Started flushing index_merge sort buffer");
      }

      Ensure_cleanup malloc_cleanup([]() {
        /*
          Explicitly tell jemalloc to clean up any unused dirty pages at this
          point.
          See https://reviews.facebook.net/D63723 for more details.
        */
        purge_all_jemalloc_arenas();
      });

      rocksdb::Slice merge_key;
      rocksdb::Slice merge_val;
      auto &key_merges = ctx->key_merge();
      for (auto it = key_merges.begin(); it != key_merges.end(); it++) {
        GL_INDEX_ID index_id = it->first;
        Rdb_index_merge &rdb_merge = it->second;
        std::string table_name = rdb_merge.get_table_name();
        // there was a race here between dropping the table
        // and detecting a drop here, when the table is dropped while bulk
        // loading is finishing.
        // this is fixed by aquiring a table level bulk load lock before
        // dropping table. A failed in-place ALTER can still remove a key
        // definition before its pending merge is finalized (PS-8158), so keydef
        // may be missing here.
        std::shared_ptr<const Rdb_key_def> keydef =
            ddl_manager.safe_find(index_id);
        if (keydef == nullptr) {
          if (is_critical_error) {
            // We used to set the error but simply ignores it. This follows
            // current behavior and we should revisit this later
            *is_critical_error = false;
          }
          return HA_ERR_KEY_NOT_FOUND;
        }

        const std::string index_name = rdb_merge.get_index_name();

        if (trace_sst_api) {
          std::string full_name;
          int err = rdb_normalize_tablename(table_name, &full_name);
          if (err != HA_EXIT_SUCCESS) {
            full_name = table_name;
          }

          LogPluginErrMsg(
              INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
              "SST Tracing : Flushing index_merge sort buffer for table '%s' "
              "and index '%s'",
              full_name.c_str(), index_name.c_str());
        }

        auto sst_info = std::make_unique<Rdb_sst_info>(
            rdb, rdb_merge.get_table_name(), index_name, rdb_merge.get_cf(),
            *rocksdb_db_options, trace_sst_api,
            THDVAR(get_thd(), bulk_load_compression_parallel_threads));

        const auto enable_unique_key_check =
            THDVAR(m_thd, bulk_load_enable_unique_key_check);

        if (keydef->is_partial_index()) {
          if (!THDVAR(m_thd, bulk_load_partial_index)) continue;
          // For partial indexes, we only want to materialize groups that reach
          // the materialization threshold. The idea is to buffer the rows up to
          // the threshold, and only actually insert the keys once we break the
          // threshold.
          assert(!keydef->is_unique_sk());
          bool materialized = false;
          rocksdb::Slice cur_prefix;
          std::vector<std::pair<rocksdb::Slice, rocksdb::Slice>> keys;
          MEM_ROOT mem_root;
          init_sql_alloc(PSI_NOT_INSTRUMENTED, &mem_root, 4024);

          auto sentinel_val = keydef->has_ttl()
                                  ? rocksdb::Slice(max_timestamp_uint64,
                                                   ROCKSDB_SIZEOF_TTL_RECORD)
                                  : rocksdb::Slice();
          while ((rc2 = rdb_merge.next(&merge_key, &merge_val)) == 0) {
            if (cur_prefix.size() == 0 ||
                !keydef->value_matches_prefix(merge_key, cur_prefix)) {
              if (keydef->m_is_reverse_cf && materialized) {
                // Write sentinel before moving to next prefix.
                rc2 = sst_info->put(cur_prefix, sentinel_val);
                if (rc2 != 0) {
                  break;
                }
              }

              // This is a new group, so clear any rows buffered from a prior
              // group.
              mem_root.ClearForReuse();
              keys.clear();
              materialized = false;

              // Determine the length of the new group prefix
              Rdb_string_reader reader(&merge_key);
              if ((!reader.read(Rdb_key_def::INDEX_NUMBER_SIZE))) {
                rc2 = handle_rocksdb_corrupt_data_error(m_thd);
                break;
              }
              for (uint i = 0; i < keydef->partial_index_keyparts(); i++) {
                if (keydef->read_memcmp_key_part(&reader, i) > 0) {
                  rc2 = handle_rocksdb_corrupt_data_error(m_thd);
                  break;
                }
              }
              if (rc2) break;

              size_t cur_prefix_len =
                  reader.get_current_ptr() - merge_key.data();

              const char *key = (const char *)memdup_root(
                  &mem_root, merge_key.data(), cur_prefix_len);

              // Set the current prefix.
              cur_prefix = rocksdb::Slice(key, cur_prefix_len);
            }

            if (!materialized) {
              // Bulk load the keys if threshold is exceeded.
              if (keys.size() >= keydef->partial_index_threshold()) {
                if (!keydef->m_is_reverse_cf) {
                  // Write sentinel
                  rc2 = sst_info->put(cur_prefix, sentinel_val);
                  if (rc2 != 0) {
                    break;
                  }
                }

                for (const auto &k : keys) {
                  if ((rc2 = sst_info->put(k.first, k.second)) != 0) {
                    break;
                  }
                }

                if (rc2 != 0) {
                  break;
                }

                materialized = true;
                keys.clear();
              } else {
                // Threshold not exceeded, just buffer the row in the keys
                // vector.
                const char *key = (const char *)memdup_root(
                    &mem_root, merge_key.data(), merge_key.size());
                const char *val = (const char *)memdup_root(
                    &mem_root, merge_val.data(), merge_val.size());
                keys.emplace_back(rocksdb::Slice(key, merge_key.size()),
                                  rocksdb::Slice(val, merge_val.size()));
              }
            }

            if (materialized) {
              rc2 = sst_info->put(merge_key, merge_val);
              if (rc2 != 0) {
                break;
              }
            }
          }

          // Either we finished iterating through all keys (rc2 == -1) or we hit
          // an error (rc2 > 0)
          assert(rc2 != 0);
          if (rc2 <= 0 && keydef->m_is_reverse_cf && materialized) {
            // Write sentinel before moving to next prefix.
            rc2 = sst_info->put(cur_prefix, sentinel_val);
          }
        } else {
          bool check_unique_index = keydef->is_unique_sk();

          if (table_arg) {
#ifndef NDEBUG
            assert((table_arg->key_info[keydef->get_keyno()].flags &
                    HA_NOSAME) == keydef->is_unique_sk());
#endif
          } else {
            // skip unique index check if the unique key check flag is disabled
            if (!enable_unique_key_check) {
              check_unique_index = false;
            }
          }
          LogPluginErrMsg(
              INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
              "finish_bulk_load: key name: %s, check_unique_index: %d",
              keydef->get_name().c_str(), check_unique_index);

          struct unique_sk_buf_info sk_info;
          if (check_unique_index) {
            uint max_packed_sk_len = keydef->max_storage_fmt_length();
            sk_info.dup_sk_buf = reinterpret_cast<uchar *>(
                my_malloc(PSI_NOT_INSTRUMENTED, max_packed_sk_len, MYF(0)));
            sk_info.dup_sk_buf_old = reinterpret_cast<uchar *>(
                my_malloc(PSI_NOT_INSTRUMENTED, max_packed_sk_len, MYF(0)));
          }

          while ((rc2 = rdb_merge.next(&merge_key, &merge_val)) == 0) {
            /* Perform uniqueness check if needed */
            if (check_unique_index &&
                check_duplicate_sk(*keydef, &merge_key, &sk_info)) {
              /*
                Duplicate entry found when trying to create unique secondary
                key. We need to unpack the record into new_table_arg->record[0]
                as it is used inside print_keydup_error so that the error
                message shows the duplicate record.
                */
              if (table_arg &&
                  keydef->unpack_record(table_arg, table_arg->record[0],
                                        &merge_key, &merge_val, false)) {
                /* Should never reach here */
                assert(0);
              }

              rc = ER_DUP_ENTRY;
              if (is_critical_error) {
                *is_critical_error = false;
              }
              if (dup_keyno) {
                *dup_keyno = keydef->get_keyno();
              }

              if (enable_unique_key_check) {
                my_printf_error(
                    ER_DUP_ENTRY,
                    "Duplicate entry found for key name: %s, key:%s", MYF(0),
                    keydef->get_name().c_str(),
                    sk_info.sk_memcmp_key.ToString(true).c_str());
                if (is_critical_error) {
                  *is_critical_error = true;
                }
              }
              break;
            }

            /*
              Insert key and slice to SST via SSTFileWriter API.
            */
            if ((rc2 = sst_info->put(merge_key, merge_val)) != 0) {
              rc = rc2;

              // Don't return yet - make sure we finish the sst_info
              break;
            }
          }
        }

        // -1 => no more items
        if (rc2 > 0 && rc == 0) {
          rc = rc2;
        }

        Rdb_sst_info::Rdb_sst_commit_info commit_info;
        rc2 = sst_info->finish(&commit_info, print_client_error);
        if (rc2 != 0 && rc == 0) {
          // Only set the error from sst_info->finish if finish failed and we
          // didn't fail before. In other words, we don't have finish's
          // success mask earlier failures
          rc = rc2;
        }

        if (rc) {
          return rc;
        }

        if (commit_info.has_work()) {
          sst_commit_list.emplace_back(std::move(commit_info));
          assert(!commit_info.has_work());
        }
      }

      if (trace_sst_api) {
        // NO_LINT_DEBUG
        LogPluginErrMsg(
            INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
            "SST Tracing : Flushing index_merge sort buffer completed");
      }
    }

    // Early return in case we lost the race completely and end up with no
    // work at all
    if (sst_commit_list.size() == 0) {
      return rc;
    }

    // INGEST phase: Group all Rdb_sst_commit_info by cf (as they might
    // have the same cf across different indexes) and call out to RocksDB
    // to ingest all SST files in one atomic operation
    const rocksdb::IngestExternalFileOptions options =
        rocksdb_bulk_load_ingest_external_file_options(m_thd);

    std::map<rocksdb::ColumnFamilyHandle *, rocksdb::IngestExternalFileArg>
        arg_map;

    // Group by column_family
    for (auto &commit_info : sst_commit_list) {
      if (arg_map.find(commit_info.get_cf()) == arg_map.end()) {
        rocksdb::IngestExternalFileArg arg;
        arg.column_family = commit_info.get_cf(),
        arg.external_files = commit_info.get_committed_files(),
        arg.options = options;

        arg_map.emplace(commit_info.get_cf(), arg);
      } else {
        auto &files = arg_map[commit_info.get_cf()].external_files;
        files.insert(files.end(), commit_info.get_committed_files().begin(),
                     commit_info.get_committed_files().end());
      }
    }

    std::vector<rocksdb::IngestExternalFileArg> args;
    size_t file_count = 0;
    for (auto &cf_files_pair : arg_map) {
      args.push_back(cf_files_pair.second);
      file_count += cf_files_pair.second.external_files.size();
    }

    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "SST Tracing: Calling IngestExternalFile with '%zu' files",
          file_count);
    }

    const rocksdb::Status s = ingest_bulk_load_files(args);
    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "SST Tracing: IngestExternalFile '%zu' files returned %s",
                      file_count, s.ok() ? "ok" : "not ok");
    }

    if (!s.ok()) {
      if (print_client_error) {
        Rdb_sst_info::report_error_msg(s, nullptr);
      }
      LogPluginErrMsg(
          WARNING_LEVEL, ER_LOG_PRINTF_MSG,
          "Failed to bulk load. "
          "status code = %d, status = %s, IngestExternalFileOptions=%s",
          s.code(), s.ToString().c_str(),
          dump_ingest_external_file_options((*args.cbegin()).options).c_str());

      return HA_ERR_ROCKSDB_BULK_LOAD;
    } else {
      ctx->increment_num_commited_sst_files(file_count);
    }

    // COMMIT phase: mark everything as completed. This avoids SST file
    // deletion kicking in. Otherwise SST files would get deleted if this
    // entire operation is aborted
    for (auto &commit_info : sst_commit_list) {
      commit_info.commit();
    }

    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "SST Tracing : Bulk loading operation completed for table '%s'",
          ctx->table_name());
    }

    return rc;
  }

  /**
    Check whether secondary key value is duplicate or not

    @param[in] key_def           the key_def is being checked
    @param[in] key               secondary key storage data
    @param[out] sk_info          hold secondary key memcmp datas(new/old)
    @return
      HA_EXIT_SUCCESS  OK
      other            HA_ERR error code (can be SE-specific)
  */

  int check_duplicate_sk(const Rdb_key_def &key_def, const rocksdb::Slice *key,
                         struct unique_sk_buf_info *sk_info) {
    assert(!is_ac_nl_ro_rc_transaction());

    uint n_null_fields = 0;
    const rocksdb::Comparator *index_comp = key_def.get_cf()->GetComparator();

    /* Get proper SK buffer. */
    uchar *sk_buf = sk_info->swap_and_get_sk_buf();

    /* Get memcmp form of sk without extended pk tail */
    uint sk_memcmp_size =
        key_def.get_memcmp_sk_parts(*key, sk_buf, &n_null_fields);

    sk_info->sk_memcmp_key =
        rocksdb::Slice(reinterpret_cast<char *>(sk_buf), sk_memcmp_size);

    if (sk_info->sk_memcmp_key_old.size() > 0 && n_null_fields == 0 &&
        index_comp->Compare(sk_info->sk_memcmp_key,
                            sk_info->sk_memcmp_key_old) == 0) {
      return 1;
    }

    sk_info->sk_memcmp_key_old = sk_info->sk_memcmp_key;
    return 0;
  }

  bool add_index_to_sst_partitioner(rocksdb::ColumnFamilyHandle *cf,
                                    const Rdb_key_def &kd) {
    assert(!is_ac_nl_ro_rc_transaction());
    return get_bulk_load_ctx()->bulk_load_index_registry().add_index(
        rdb, cf, kd.get_index_number());
  }

  [[nodiscard]] int start_bulk_load(ha_rocksdb *const bulk_load,
                                    Rdb_table_handler *table_handler,
                                    const Rdb_key_def &kd,
                                    Rdb_sst_info **sst_info) {
    assert(!is_ac_nl_ro_rc_transaction());
    assert(bulk_load != nullptr);
    auto kd_gl_id = kd.get_gl_index_id();
    auto ctx = get_bulk_load_ctx();
    Rdb_sst_info *existing_sst_info = ctx->find_sst_info(kd_gl_id);
    if (existing_sst_info) {
      *sst_info = existing_sst_info;
      return HA_EXIT_SUCCESS;
    }

    // Use the SQL names, as the DDL notifications do, not the filename-encoded
    // ones, so that tables like `t-1` are matched.
    const TABLE_SHARE *const share = bulk_load->get_table_share();
    const auto db_name = to_string_view(share->db);
    const auto table_name = to_string_view(share->table_name);
    if (ctx->table_changed(db_name, table_name)) {
      /*
      If we already have an open bulk load of a table and the name doesn't
      match the current one, close out the currently running one.  This allows
      multiple bulk loads to occur on a partitioned table, but then closes
      them all out when we switch to another table.
      */
      const auto res = commit_bulk_load();
      if (res != HA_EXIT_SUCCESS) {
        // The load failed and its data is gone: end the session as failed,
        // or it would stay active and later be recorded as completed.
        ctx->complete_bulk_load_session(res);
        return res;
      }
    }

    if (ctx->set_curr_table(db_name, table_name)) {
      my_error(ER_LOCK_REFUSED_BY_ENGINE, MYF(0));
      return HA_ERR_ROCKSDB_BULK_LOAD;
    }

    const auto trace_sst_api = THDVAR(m_thd, trace_sst_api);
    if (trace_sst_api) {
      // NO_LINT_DEBUG
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "SST Tracing : Starting bulk loading operation for table '%s'",
          ctx->table_name());
    }

    *sst_info = ctx->add_sst_info(
        rdb, table_handler->m_table_name, kd, *rocksdb_db_options,
        trace_sst_api,
        THDVAR(get_thd(), bulk_load_compression_parallel_threads));
    m_num_ongoing_bulk_load.store(m_bulk_load_ctx->num_bulk_load(),
                                  std::memory_order_relaxed);

    return HA_EXIT_SUCCESS;
  }

  [[nodiscard]] uint notify_ddl(std::string_view db_name,
                                std::string_view table_base_name) {
    auto bulk_load_ctx = get_bulk_load_ctx();
    return bulk_load_ctx->notify_ddl(db_name, table_base_name);
  }

  // Safe to call from other threads
  [[nodiscard]] int num_ongoing_bulk_load() const noexcept {
    return m_num_ongoing_bulk_load.load(std::memory_order_relaxed);
  }

  const char *get_rocksdb_tmpdir() const {
    // While an AC-NL-RO-RC transaction could ask in theory for a tmpdir too,
    // currently it has no reason for that.
    assert(!is_ac_nl_ro_rc_transaction());

    const char *tmp_dir = THDVAR(get_thd(), tmpdir);

    /*
      We want to treat an empty string as nullptr, in these cases DDL operations
      will use the default --tmpdir passed to mysql instead.
    */
    if (tmp_dir != nullptr && *tmp_dir == '\0') {
      tmp_dir = nullptr;
    }
    return (tmp_dir);
  }

  /*
    Flush the data accumulated so far. This assumes we're doing a bulk insert.

    @detail
      This should work like transaction commit, except that we don't
      synchronize with the binlog (there is no API that would allow to have
      binlog flush the changes accumulated so far and return its current
      position)

    @todo
      Add test coverage for what happens when somebody attempts to do bulk
      inserts while inside a multi-statement transaction.
  */
  bool flush_batch() {
    if (get_write_count() == 0) return false;

    /* Commit the current transaction */
    if (commit_no_binlog()) return true;

    DEBUG_SYNC(m_thd, "rocksdb.flush_batch");

    /* Start another one */
    start_tx();
    return false;
  }

  void set_auto_incr(const GL_INDEX_ID &gl_index_id, ulonglong curr_id) {
    assert(!is_ac_nl_ro_rc_transaction());

    auto &existing = m_auto_incr_map[gl_index_id];
    existing = std::max(existing, curr_id);
  }

#ifndef NDEBUG
  ulonglong get_auto_incr(const GL_INDEX_ID &gl_index_id) {
    auto iter = m_auto_incr_map.find(gl_index_id);
    if (m_auto_incr_map.end() != iter) {
      return iter->second;
    }
    return 0;
  }
#endif

  virtual rocksdb::Status put(rocksdb::ColumnFamilyHandle *const column_family,
                              const rocksdb::Slice &key,
                              const rocksdb::Slice &value,
                              const bool assume_tracked) = 0;
  virtual rocksdb::Status delete_key(
      rocksdb::ColumnFamilyHandle *const column_family,
      const rocksdb::Slice &key, const bool assume_tracked) = 0;
  virtual rocksdb::Status single_delete(
      rocksdb::ColumnFamilyHandle *const column_family,
      const rocksdb::Slice &key, const bool assume_tracked) = 0;

  virtual bool has_modifications() const = 0;

  [[nodiscard]] virtual rocksdb::WriteBatchBase &get_indexed_write_batch() = 0;

  virtual rocksdb::Status get(rocksdb::ColumnFamilyHandle *const column_family,
                              const rocksdb::Slice &key,
                              rocksdb::PinnableSlice *const value) const = 0;
  virtual rocksdb::Status get_for_update(const Rdb_key_def &key_descr,
                                         const rocksdb::Slice &key,
                                         rocksdb::PinnableSlice *const value,
                                         bool exclusive, const bool do_validate,
                                         bool no_wait) = 0;

  rocksdb::Iterator *get_iterator(
      rocksdb::ColumnFamilyHandle *const column_family, bool skip_bloom_filter,
      const rocksdb::Slice &eq_cond_lower_bound,
      const rocksdb::Slice &eq_cond_upper_bound, bool read_current = false,
      bool create_snapshot = true) {
    // Make sure we are not doing both read_current (which implies we don't
    // want a snapshot) and create_snapshot which makes sure we create
    // a snapshot
    assert(column_family != nullptr);
    assert(!read_current || !create_snapshot);

    if (create_snapshot) acquire_snapshot(true);

    rocksdb::ReadOptions options = m_read_opts;
    auto *const thd = get_thd();
    const auto fill_cache = !THDVAR(thd, skip_fill_cache);

    if (skip_bloom_filter) {
      options.total_order_seek = true;
    } else {
      // With this option, Iterator::Valid() returns false if key
      // is outside of the prefix bloom filter range set at Seek().
      // Must not be set to true if not using bloom filter.
      options.prefix_same_as_start = true;
    }

    // setup_scan_iterator already decided whether this range uses bounds.
    // Do not re-read a mutable global and disagree with the stored slices.
    if (!eq_cond_lower_bound.empty()) {
      options.iterate_lower_bound = &eq_cond_lower_bound;
      options.iterate_upper_bound = &eq_cond_upper_bound;
    }

    options.fill_cache = fill_cache;
    if (read_current) {
      options.snapshot = nullptr;
    }
    return get_iterator(options, column_family);
  }

  virtual bool is_tx_started() const = 0;
  virtual void start_tx() = 0;
  virtual void start_stmt() = 0;
  virtual bool set_name() = 0;

 private:
  void on_finish() noexcept {
    modified_tables.clear();

    Rdb_transaction_list::reinsert_without_snapshot(this);
  }

 protected:
  // Non-virtual functions with actions to be done on transaction rollback and
  // commit.
  void on_commit() {
    time_t tm;
    tm = time(nullptr);
    for (auto &it : modified_tables) {
      it->m_update_time = tm;
    }
    on_finish();
  }
  void on_rollback() { on_finish(); }

 public:
  void log_table_write_op(Rdb_tbl_def *tbl) {
    assert(!is_ac_nl_ro_rc_transaction());
    modified_tables.insert(tbl);
  }

  void set_initial_savepoint() {
    /*
      Set the initial savepoint. If the first statement in the transaction
      fails, we need something to roll back to, without rolling back the
      entire transaction.
    */
    do_set_savepoint();
    m_writes_at_last_savepoint = get_write_count();
  }

  /*
    Called when a "top-level" statement inside a transaction completes
    successfully and its changes become part of the transaction's changes.
  */
  int make_stmt_savepoint_permanent() {
    // Take another RocksDB savepoint only if we had changes since the last
    // one. This is very important for long transactions doing lots of
    // SELECTs.
    if (m_writes_at_last_savepoint != m_write_count) {
      assert(!is_ac_nl_ro_rc_transaction());

      rocksdb::Status status = rocksdb::Status::NotFound();
      while ((status = do_pop_savepoint()) == rocksdb::Status::OK()) {
      }

      if (status != rocksdb::Status::NotFound()) {
        return HA_EXIT_FAILURE;
      }

      do_set_savepoint();
      m_writes_at_last_savepoint = m_write_count;
    }

    return HA_EXIT_SUCCESS;
  }

  /*
    Rollback to the savepoint we've set before the last statement
  */
  void rollback_to_stmt_savepoint() {
    if (m_writes_at_last_savepoint != m_write_count) {
      assert(!is_ac_nl_ro_rc_transaction());

      do_rollback_to_savepoint();
      /*
        RollbackToSavePoint "removes the most recent SetSavePoint()", so
        we need to set it again so that next statement can roll back to this
        stage.
        It's ok to do it here at statement end (instead of doing it at next
        statement start) because setting a savepoint is cheap.
      */
      do_set_savepoint();
      m_write_count.store(m_writes_at_last_savepoint,
                          std::memory_order_relaxed);
    }
  }

  virtual void rollback_stmt() = 0;

  bool can_prepare() const {
    if (m_rollback_only) {
      my_error(ER_ROLLBACK_ONLY, MYF(0));
      return false;
    }
    return true;
  }

  int rollback_to_savepoint(void *const savepoint) {
    if (has_modifications()) {
      my_error(ER_ROLLBACK_TO_SAVEPOINT, MYF(0));
      m_rollback_only = true;
      return HA_EXIT_FAILURE;
    }
    return HA_EXIT_SUCCESS;
  }

  /*
    This is used by transactions started with "START TRANSACTION WITH "
    "CONSISTENT [ROCKSDB] SNAPSHOT". When tx_read_only is turned on,
    snapshot has to be created via DB::GetSnapshot(), not via Transaction
    API.
  */
  bool is_tx_read_only() const {
    return m_tx_read_only.load(std::memory_order_relaxed);
  }

  void set_tx_read_only(bool val) {
    m_tx_read_only.store(val, std::memory_order_relaxed);
  }

  void remove_from_global_trx_list(void) {
    DBUG_EXECUTE_IF("rocksdb_trx_list_crash", {
      THD *thd = new THD();
      thd->thread_stack = reinterpret_cast<char *>(&(thd));
      thd->store_globals();

      const char act[] =
          "now signal destructor_started wait_for trx_list_query";
      assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

      thd->restore_globals();
      delete thd;
    });
    Rdb_transaction_list::erase(this);
  }

  explicit Rdb_transaction(THD *thd) : m_thd(thd), m_tbl_io_perf(nullptr) {
    m_read_opts.ignore_range_deletions =
        !rocksdb_enable_delete_range_for_drop_index;
  }

  virtual ~Rdb_transaction() { assert(!Rdb_transaction_list::contains(this)); }
};

#ifndef NDEBUG
// simulate that RocksDB has reported corrupted data
static void dbug_change_status_to_corrupted(rocksdb::Status *status) {
  *status = rocksdb::Status::Corruption();
}
static void dbug_change_status_to_io_error(rocksdb::Status *status) {
  *status = rocksdb::Status::IOError();
}
static void dbug_change_status_to_incomplete(rocksdb::Status *status) {
  *status = rocksdb::Status::Incomplete();
}
#endif

static void fix_write_disable_wal_value(THD *thd, bool sync) {
  // check if we should switch back to write_disable_wal_save
  if (!sync && THDVAR(thd, write_disable_wal_save)) {
    THDVAR(thd, write_disable_wal) = THDVAR(thd, write_disable_wal_save);
    THDVAR(thd, write_disable_wal_save) = false;
    LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                    "Sync writes disabled. Switching back to "
                    "rocksdb_write_disable_wal = true");
  }

  if (sync && THDVAR(thd, write_disable_wal)) {
    // write_disable_wal and write_opts.sync are not compatible
    // let's remember real session value of write_disable_wal
    // and fall back to the compatible one
    // We will switch back to the real session value once the global
    // rocksdb_flush_log_at_trx_commit is compatible again
    THDVAR(thd, write_disable_wal_save) = THDVAR(thd, write_disable_wal);

    THDVAR(thd, write_disable_wal) = false;
    LogPluginErrMsg(
        WARNING_LEVEL, ER_LOG_PRINTF_MSG,
        "Sync writes has to enable WAL. Switching to rocksdb_write_disable_wal "
        "= false for the time when sync writes are enabled.");
  }
}

/*
  This is a rocksdb transaction. Its members represent the current transaction,
  which consists of:
  - the snapshot
  - the changes we've made but are not seeing yet.

  The changes are made to individual tables, which store them here and then
  this object commits them on commit.
*/
class Rdb_transaction_impl : public Rdb_transaction {
  // Mutex to protect m_rocksdb_tx reads by other threads. Must be also taken
  // by the transaction query thread modifying it. No need to take for the query
  // thread to read it.
  // forget_prepared_tx() also writes m_rocksdb_tx from another thread, which
  // then finishes the transaction by XID. That can happen only after the
  // server has published the prepared XA transaction, and from then on the
  // query thread reads m_rocksdb_tx only with the mutex held, in
  // detach_prepared_tx(). A new read of m_rocksdb_tx after XA PREPARE must
  // take the mutex too.
  mutable mysql_mutex_t m_rdb_tx_mutex;
  // Name of the XA transaction for which this object wrote the XA_PREPARED
  // marker; the marker is deleted after commit/rollback.
  std::string m_xa_marker;
  // Keys an XA transaction wrote under write_unprepared, left out of its
  // marker (see rdb_xa_locks_to_keep()). A rollback to a savepoint can undo
  // some writes and keep their locks, so it stops the tracking until the
  // transaction ends.
  Rdb_xa_key_set m_xa_written_keys;
  bool m_xa_written_keys_valid = true;

  void track_xa_write(rocksdb::ColumnFamilyHandle *const column_family,
                      const rocksdb::Slice &key) {
    if (rocksdb_write_policy == rocksdb::TxnDBWritePolicy::WRITE_UNPREPARED &&
        m_xa_written_keys_valid && thd_holds_xa_transaction(m_thd)) {
      m_xa_written_keys.emplace(column_family->GetID(), key.ToString());
    }
  }

  void reset_xa_written_keys() {
    m_xa_written_keys.clear();
    m_xa_written_keys_valid = true;
  }

  [[nodiscard]] const Rdb_xa_key_set *xa_written_keys() const {
    return m_xa_written_keys_valid ? &m_xa_written_keys : nullptr;
  }

 public:
  void set_lock_timeout(int timeout_sec_arg) override {
    assert(!is_ac_nl_ro_rc_transaction());

    if (m_rocksdb_tx) {
      m_rocksdb_tx->SetLockTimeout(rdb_convert_sec_to_ms(timeout_sec_arg));
    }
  }

  void set_sync(bool sync) override {
    m_rocksdb_tx->GetWriteOptions()->sync = sync;
  }

  void release_lock(const Rdb_key_def &key_descr, const std::string &rowkey,
                    bool force) override {
    assert(!is_ac_nl_ro_rc_transaction());

    if (!THDVAR(m_thd, lock_scanned_rows) || force) {
      m_rocksdb_tx->UndoGetForUpdate(key_descr.get_cf(),
                                     rocksdb::Slice(rowkey));
      // row_lock_count track row(pk)
      assert(!key_descr.is_primary_key() ||
             (key_descr.is_primary_key() && get_row_lock_count() > 0));
      // m_row_lock_count tracks per row data instead of per key data
      if (key_descr.is_primary_key() && get_row_lock_count() > 0) {
        private_ctr_dec(m_row_lock_count);
      }
    }
  }

  bool is_writebatch_trx() const override { return false; }

 private:
  std::unique_ptr<rocksdb::Transaction> m_rocksdb_tx;
  std::unique_ptr<rocksdb::Transaction> m_rocksdb_reuse_tx;

  void begin_rdb_tx(const rocksdb::WriteOptions &write_opts,
                    const rocksdb::TransactionOptions &tx_opts) {
    assert(m_rocksdb_tx == nullptr);
    // If m_rocksdb_reuse_tx is null this will create a new transaction object.
    // Otherwise it will reuse the existing one.
    mysql_mutex_lock(&m_rdb_tx_mutex);
    m_rocksdb_tx.reset(rdb->BeginTransaction(write_opts, tx_opts,
                                             m_rocksdb_reuse_tx.release()));
    mysql_mutex_unlock(&m_rdb_tx_mutex);
  }

  void release_tx(size_t wb_size) {
    // We are done with the current active transaction object.  Preserve it
    // for later reuse.
    assert(m_rocksdb_reuse_tx == nullptr);

    // Ideally this debug sync point would be after rdb_trx initialization, but
    // that would be in the same critical section as the other thread needs.
    DEBUG_SYNC(m_thd, "myrocks_release_tx");

    mysql_mutex_lock(&m_rdb_tx_mutex);
    auto tx = std::move(m_rocksdb_tx);
    mysql_mutex_unlock(&m_rdb_tx_mutex);

    if (rdb_should_free_write_batch(wb_size)) {
      tx.reset();
    }
    m_rocksdb_reuse_tx = std::move(tx);
  }

  bool prepare() override {
    rocksdb::Status s;

    s = merge_auto_incr_map(*m_rocksdb_tx->GetWriteBatch()->GetWriteBatch());
#ifndef NDEBUG
    DBUG_EXECUTE_IF("myrocks_prepare_io_error",
                    dbug_change_status_to_io_error(&s););
    DBUG_EXECUTE_IF("myrocks_prepare_incomplete",
                    dbug_change_status_to_incomplete(&s););
#endif
    if (!s.ok()) {
      std::string msg =
          "RocksDB error on COMMIT (Prepare/merge): " + s.ToString();
      my_error(ER_INTERNAL_ERROR, MYF(0), msg.c_str());
      return false;
    }

    RDB_CRASH_POINT("tx_prepare");
    s = m_rocksdb_tx->Prepare();
    if (!s.ok()) {
      std::string msg = "RocksDB error on COMMIT (Prepare): " + s.ToString();
      my_error(ER_INTERNAL_ERROR, MYF(0), msg.c_str());
      return false;
    }
    return true;
  }

  bool commit_no_binlog() override {
    assert(!is_ac_nl_ro_rc_transaction());

    bool res = false;
    rocksdb::Status s;
    // Record the writebatch size before it is committed. The size changes
    // after commit
    size_t wb_size =
        rdb_write_batch_memory(*m_rocksdb_tx->GetWriteBatch()->GetWriteBatch());

    s = merge_auto_incr_map(*m_rocksdb_tx->GetWriteBatch()->GetWriteBatch());
#ifndef NDEBUG
    DBUG_EXECUTE_IF("myrocks_commit_merge_io_error",
                    dbug_change_status_to_io_error(&s););
    DBUG_EXECUTE_IF("myrocks_commit_merge_incomplete",
                    dbug_change_status_to_incomplete(&s););
#endif
    if (!s.ok()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_TX_COMMIT);
      res = true;
      goto error;
    }

    release_snapshot();
    RDB_CRASH_POINT("tx_commit");
    s = m_rocksdb_tx->Commit();
#ifndef NDEBUG
    DBUG_EXECUTE_IF("myrocks_commit_io_error",
                    dbug_change_status_to_io_error(&s););
    DBUG_EXECUTE_IF("myrocks_commit_incomplete",
                    dbug_change_status_to_incomplete(&s););
#endif
    if (!s.ok()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_TX_COMMIT);
      res = true;
      goto error;
    }

    on_commit();
    if (!m_xa_marker.empty()) {
      rdb_xa_marker_delete(m_xa_marker);
      res = rdb_xa_flush_completion(m_thd);
    }
  error:
    m_xa_marker.clear();
    reset_xa_written_keys();
    on_rollback();
    /* Save the transaction object to be reused */
    release_tx(wb_size);

    m_write_count = 0;
    m_insert_count.store(0, std::memory_order_relaxed);
    m_update_count.store(0, std::memory_order_relaxed);
    m_delete_count.store(0, std::memory_order_relaxed);
    m_row_lock_count = 0;
    set_tx_read_only(false);
    m_rollback_only = false;
    return res;
  }

 public:
  void rollback() override {
    on_rollback();
    m_write_count = 0;
    m_insert_count.store(0, std::memory_order_relaxed);
    m_update_count.store(0, std::memory_order_relaxed);
    m_delete_count.store(0, std::memory_order_relaxed);
    m_row_lock_count = 0;
    m_auto_incr_map.clear();
    reset_ddl_transaction();
    if (m_rocksdb_tx) {
      release_snapshot();
      // Record the writebatch size before it is rolled back. The size changes
      // after rollback
      size_t wb_size = rdb_write_batch_memory(
          *m_rocksdb_tx->GetWriteBatch()->GetWriteBatch());
      /* This will also release all of the locks: */
      auto status = m_rocksdb_tx->Rollback();
      DBUG_EXECUTE_IF("rocksdb_rollback_invalid_state", {
        status = rocksdb::Status::InvalidArgument(
            "Two phase transaction is not in state for rollback.");
      });
      if (status.ok()) {
        if (!m_xa_marker.empty()) {
          rdb_xa_marker_delete(m_xa_marker);
          // The rollback is done; a failure to write the log is logged.
          std::ignore = rdb_xa_flush_completion(m_thd);
        }
      } else if (status.IsIOError() || status.IsCorruption()) {
        rdb_handle_io_error(status, RDB_IO_ERROR_TX_COMMIT);
      } else {
        // For example InvalidArgument when a failed prepare write left the
        // transaction in AWAITING_PREPARE. The original error was reported.
        rdb_log_status_error(status, "Failed to roll back transaction");
      }
      m_xa_marker.clear();
      reset_xa_written_keys();

      /* Save the transaction object to be reused */
      release_tx(wb_size);

      set_tx_read_only(false);
      m_rollback_only = false;
    }
  }

  bool write_xa_marker() override {
    assert(m_rocksdb_tx != nullptr);
    const std::string name = m_rocksdb_tx->GetName();
    assert(!name.empty());
    // Simulates a transaction prepared by a server without XA markers.
    DBUG_EXECUTE_IF("myrocks_skip_xa_marker", return false;);
    // Not synced: the WAL keeps it before the prepare record, which is made
    // durable later.
    if (rdb_xa_marker_write(
            name, 0 /*flags*/,
            rdb_xa_locks_to_keep(m_rocksdb_tx.get(), xa_written_keys()),
            false /*sync*/)) {
      return true;
    }
    m_xa_marker = name;
    return false;
  }

  int set_prepared_in_tc(bool sync) override {
    if (m_rocksdb_tx == nullptr ||
        m_rocksdb_tx->GetState() != rocksdb::Transaction::PREPARED ||
        m_xa_marker.empty()) {
      return HA_EXIT_SUCCESS;
    }
    assert(m_xa_marker == m_rocksdb_tx->GetName());
    DBUG_EXECUTE_IF("myrocks_crash_before_xa_prepared_in_tc", DBUG_SUICIDE(););
    if (rdb_xa_marker_write(
            m_xa_marker, Rdb_dict_manager::XA_PREPARED_IN_TC,
            rdb_xa_locks_to_keep(m_rocksdb_tx.get(), xa_written_keys()),
            sync)) {
      return HA_ERR_ROCKSDB_COMMIT_FAILED;
    }
    return HA_EXIT_SUCCESS;
  }

  bool detach_prepared_tx() override {
    // The XA marker, if any, is now deleted by XID.
    m_xa_marker.clear();
    reset_xa_written_keys();
    // Once the server has published the prepared transaction, another
    // session may finish and delete it by XID.
    // Rdb_transaction_list::take_prepared_tx_by_name() clears m_rocksdb_tx
    // under the list mutex before that, so the pointer is only dereferenced
    // here with the mutex held.
    Rdb_transaction_list::lock();
    mysql_mutex_lock(&m_rdb_tx_mutex);
    const bool is_prepared =
        m_rocksdb_tx != nullptr &&
        m_rocksdb_tx->GetState() == rocksdb::Transaction::PREPARED;
    if (is_prepared) {
      // The prepared transaction is now owned by the TransactionDB and is
      // deleted by rocksdb_commit_by_xid() / rocksdb_rollback_by_xid().
      std::ignore = m_rocksdb_tx.release();
    }
    mysql_mutex_unlock(&m_rdb_tx_mutex);
    Rdb_transaction_list::unlock();
    if (!is_prepared) return false;

    // rocksdb_prepare() released the snapshot of the XA transaction.
    assert(!has_snapshot());
    on_rollback();
    m_write_count = 0;
    m_insert_count.store(0, std::memory_order_relaxed);
    m_update_count.store(0, std::memory_order_relaxed);
    m_delete_count.store(0, std::memory_order_relaxed);
    m_row_lock_count = 0;
    m_auto_incr_map.clear();
    reset_ddl_transaction();
    set_tx_read_only(false);
    m_rollback_only = false;
    return true;
  }
  void forget_prepared_tx(const rocksdb::Transaction *trx) override {
    mysql_mutex_lock(&m_rdb_tx_mutex);
    if (m_rocksdb_tx.get() == trx) std::ignore = m_rocksdb_tx.release();
    mysql_mutex_unlock(&m_rdb_tx_mutex);
  }

  void acquire_snapshot(bool acquire_now) override {
    if (!has_snapshot()) {
      if (is_tx_read_only()) {
        snapshot_created(rdb->GetSnapshot());
      } else if (acquire_now) {
        m_rocksdb_tx->SetSnapshot();
        snapshot_created(m_rocksdb_tx->GetSnapshot());
      } else if (!m_is_delayed_snapshot) {
        m_rocksdb_tx->SetSnapshotOnNextOperation(m_notifier);
        m_is_delayed_snapshot = true;
      }
    }
  }

  void release_snapshot() override {
    bool need_clear = m_is_delayed_snapshot;

    if (has_snapshot()) {
      if (is_tx_read_only()) {
        rdb->ReleaseSnapshot(m_read_opts.snapshot);
        need_clear = false;
      } else {
        need_clear = true;
      }
      m_read_opts.snapshot = nullptr;
    }

    m_snapshot_ts.store(0, std::memory_order_relaxed);

    if (need_clear && m_rocksdb_tx != nullptr) m_rocksdb_tx->ClearSnapshot();
    m_is_delayed_snapshot = false;
  }

  rocksdb::Status put(rocksdb::ColumnFamilyHandle *const column_family,
                      const rocksdb::Slice &key, const rocksdb::Slice &value,
                      const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    const rocksdb::Status s =
        m_rocksdb_tx->Put(column_family, key, value, assume_tracked);
    if (s.ok()) track_xa_write(column_family, key);
    return s;
  }

  rocksdb::Status delete_key(rocksdb::ColumnFamilyHandle *const column_family,
                             const rocksdb::Slice &key,
                             const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    const rocksdb::Status s =
        m_rocksdb_tx->Delete(column_family, key, assume_tracked);
    if (s.ok()) track_xa_write(column_family, key);
    return s;
  }

  rocksdb::Status single_delete(
      rocksdb::ColumnFamilyHandle *const column_family,
      const rocksdb::Slice &key, const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    const rocksdb::Status s =
        m_rocksdb_tx->SingleDelete(column_family, key, assume_tracked);
    if (s.ok()) track_xa_write(column_family, key);
    return s;
  }

  bool has_modifications() const override {
    return m_rocksdb_tx->GetWriteBatch() &&
           m_rocksdb_tx->GetWriteBatch()->GetWriteBatch() &&
           m_rocksdb_tx->GetWriteBatch()->GetWriteBatch()->Count() > 0;
  }

  [[nodiscard]] rocksdb::WriteBatchBase &get_write_batch() override {
    return *m_rocksdb_tx->GetCommitTimeWriteBatch();
  }

  /*
    Return a WriteBatch that one can write to. The writes will skip any
    transaction locking. The writes WILL be visible to the transaction.
  */
  [[nodiscard]] rocksdb::WriteBatchBase &get_indexed_write_batch() override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    return *m_rocksdb_tx->GetWriteBatch();
  }

  rocksdb::Status get(rocksdb::ColumnFamilyHandle *const column_family,
                      const rocksdb::Slice &key,
                      rocksdb::PinnableSlice *const value) const override {
    // clean PinnableSlice right before Get() for multiple gets per statement
    // the resources after the last Get in a statement are cleared in
    // handler::reset call
    value->Reset();
    global_stats.queries[QUERIES_POINT].inc();
    return m_rocksdb_tx->Get(m_read_opts, column_family, key, value);
  }

  rocksdb::Status get_for_update(const Rdb_key_def &key_descr,
                                 const rocksdb::Slice &key,
                                 rocksdb::PinnableSlice *const value,
                                 bool exclusive, const bool do_validate,
                                 bool no_wait) override {
    assert(!is_ac_nl_ro_rc_transaction());

    rocksdb::ColumnFamilyHandle *const column_family = key_descr.get_cf();
    /* check row lock limit in a trx. ignore replication threads */
    if (!m_thd->rli_slave && get_row_lock_count() >= get_max_row_lock_count()) {
      return rocksdb::Status::Aborted(rocksdb::Status::kLockLimit);
    }

    if (value != nullptr) {
      value->Reset();
      DBUG_EXECUTE_IF("rocksdb_check_uniqueness",
                      DEBUG_SYNC(m_thd, "rocksdb_after_unpin"););
    }

    if (no_wait) {
      set_lock_timeout(0);
    }
    auto restore_wait = create_scope_guard([&]() {
      if (no_wait) {
        set_lock_timeout(get_timeout_sec());
      }
    });

    rocksdb::Status s;
    // If snapshot is null, pass it to GetForUpdate and snapshot is
    // initialized there. Snapshot validation is skipped in that case.
    if (m_read_opts.snapshot == nullptr || do_validate) {
      s = m_rocksdb_tx->GetForUpdate(
          m_read_opts, column_family, key, value, exclusive,
          m_read_opts.snapshot ? do_validate : false);
    } else {
      // If snapshot is set, and if skipping validation,
      // call GetForUpdate without validation and set back old snapshot.
      // OK to keep publishing the original snapshot timestamp.
      auto saved_snapshot = m_read_opts.snapshot;
      m_read_opts.snapshot = nullptr;
      s = m_rocksdb_tx->GetForUpdate(m_read_opts, column_family, key, value,
                                     exclusive, false);
      m_read_opts.snapshot = saved_snapshot;
    }

    // row_lock_count is to track per row instead of per key
    if (key_descr.is_primary_key()) incr_row_lock_count();
    return s;
  }

  rocksdb::Iterator *get_iterator(
      const rocksdb::ReadOptions &options,
      rocksdb::ColumnFamilyHandle *const column_family) override {
    global_stats.queries[QUERIES_RANGE].inc();
    return m_rocksdb_tx->GetIterator(options, column_family);
  }

  // To be called from other threads. Must be paired with unlock_rdb_trx.
  const rocksdb::Transaction *get_and_lock_rdb_trx() const {
    mysql_mutex_lock(&m_rdb_tx_mutex);
    return m_rocksdb_tx.get();
  }

  // To be called from other threads once done with the get_and_lock_rdb_trx
  // returned pointer.
  void unlock_rdb_trx() const {
    mysql_mutex_assert_owner(&m_rdb_tx_mutex);
    mysql_mutex_unlock(&m_rdb_tx_mutex);
  }

  bool is_tx_started() const override { return (m_rocksdb_tx != nullptr); }

  void start_tx() override {
    rocksdb::TransactionOptions tx_opts;
    rocksdb::WriteOptions write_opts;
    tx_opts.set_snapshot = false;
    tx_opts.lock_timeout = rdb_convert_sec_to_ms(get_timeout_sec());
    tx_opts.deadlock_detect = THDVAR(m_thd, deadlock_detect);
    tx_opts.deadlock_detect_depth = THDVAR(m_thd, deadlock_detect_depth);
    // If this variable is set, this will write commit time write batch
    // information on recovery or memtable flush.
    tx_opts.use_only_the_last_commit_time_batch_for_recovery =
        THDVAR(m_thd, commit_time_batch_for_recovery);
    tx_opts.max_write_batch_size = THDVAR(m_thd, write_batch_max_bytes);
    tx_opts.write_batch_flush_threshold =
        THDVAR(m_thd, write_batch_flush_threshold);

    write_opts.protection_bytes_per_key =
        THDVAR(m_thd, protection_bytes_per_key);
    write_opts.sync = (rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC) &&
                      rdb_sync_wal_supported();
    fix_write_disable_wal_value(m_thd, write_opts.sync);
    write_opts.disableWAL = THDVAR(m_thd, write_disable_wal);
    write_opts.ignore_missing_column_families =
        THDVAR(m_thd, write_ignore_missing_column_families);

    begin_rdb_tx(write_opts, tx_opts);

    m_read_opts = rocksdb::ReadOptions();
    m_read_opts.ignore_range_deletions =
        !rocksdb_enable_delete_range_for_drop_index;
    // A failed commit can skip release_snapshot()
    m_snapshot_ts.store(0, std::memory_order_relaxed);

    set_initial_savepoint();

    reset_ddl_transaction();
    m_is_delayed_snapshot = false;
  }

  /* False - ok, True - fail to set (abort)
   */
  bool set_name() override {
    XID xid;
    thd_get_xid(m_thd, reinterpret_cast<MYSQL_XID *>(&xid));
    mysql_mutex_lock(&m_rdb_tx_mutex);
    auto unlock =
        create_scope_guard([this]() { mysql_mutex_unlock(&m_rdb_tx_mutex); });
    DEBUG_SYNC(m_thd, "rocksdb_set_name_locked");
    auto name = m_rocksdb_tx->GetName();
    if (!name.empty()) {
      return name != rdb_xid_to_string(xid);
    }
    rocksdb::Status s = m_rocksdb_tx->SetName(rdb_xid_to_string(xid));
    assert(s.ok());
    if (!s.ok()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_TX_COMMIT);
      return true;
    }
    return false;
  }

  /* Implementations of do_*savepoint based on rocksdB::Transaction savepoints
   */
  void do_set_savepoint() override { m_rocksdb_tx->SetSavePoint(); }
  rocksdb::Status do_pop_savepoint() override {
    return m_rocksdb_tx->PopSavePoint();
  }

  void do_rollback_to_savepoint() override {
    m_xa_written_keys.clear();
    m_xa_written_keys_valid = false;
    m_rocksdb_tx->RollbackToSavePoint();
  }

  /*
    Start a statement inside a multi-statement transaction.

    @todo: are we sure this is called once (and not several times) per
    statement start?

    For hooking to start of statement that is its own transaction, see
    ha_rocksdb::external_lock().
  */
  void start_stmt() override {
    // Set the snapshot to delayed acquisition (SetSnapshotOnNextOperation)
    acquire_snapshot(can_acquire_snapshot_without_conflicts());
  }

  /*
    This must be called when last statement is rolled back, but the transaction
    continues
  */
  void rollback_stmt() override {
    /* TODO: here we must release the locks taken since the start_stmt() call */
    if (m_rocksdb_tx) {
      const rocksdb::Snapshot *const org_snapshot = m_rocksdb_tx->GetSnapshot();
      rollback_to_stmt_savepoint();

      const rocksdb::Snapshot *const cur_snapshot = m_rocksdb_tx->GetSnapshot();
      if (org_snapshot != cur_snapshot) {
        m_read_opts.snapshot = cur_snapshot;
        if (cur_snapshot == nullptr) {
          m_snapshot_ts.store(0, std::memory_order_relaxed);
          m_rocksdb_tx->SetSnapshotOnNextOperation(m_notifier);
          m_is_delayed_snapshot = true;
        } else {
          m_snapshot_ts.store(cur_snapshot->GetUnixTime(),
                              std::memory_order_relaxed);
        }
      }
    }
  }

  explicit Rdb_transaction_impl(THD *const thd) : Rdb_transaction(thd) {
#ifdef HAVE_PSI_INTERFACE
    mysql_mutex_init(i_s_transaction_access_mutex_key, &m_rdb_tx_mutex,
                     MY_MUTEX_INIT_FAST);
#else
    mysql_mutex_init(0, &m_rdb_tx_mutex, MY_MUTEX_INIT_FAST);
#endif
    // Create a notifier that can be called when a snapshot gets generated.
    m_notifier = std::make_shared<Rdb_snapshot_notifier>(this);
  }

  virtual ~Rdb_transaction_impl() override {
    rollback();

    // Remove from the global list before all other processing is started.
    // Otherwise, information_schema.rocksdb_trx can crash on this object.
    Rdb_transaction::remove_from_global_trx_list();

    // Theoretically the notifier could outlive the Rdb_transaction_impl
    // (because of the shared_ptr), so let it know it can't reference
    // the transaction anymore.
    m_notifier->detach();

    assert(m_rocksdb_tx == nullptr);

    mysql_mutex_destroy(&m_rdb_tx_mutex);
  }
};

/* This is a rocksdb write batch. This class doesn't hold or wait on any
   transaction locks (skips rocksdb transaction API) thus giving better
   performance.

   Currently this is only used for replication threads which are guaranteed
   to be non-conflicting. Any further usage of this class should completely
   be thought thoroughly.
*/
class Rdb_writebatch_impl : public Rdb_transaction {
  mutable rocksdb::WriteBatchWithIndex m_batch;
  rocksdb::WriteOptions write_opts;
  // Called after commit/rollback.
  void reset() {
    if (rdb_should_free_write_batch(
            rdb_write_batch_memory(*m_batch.GetWriteBatch()))) {
      m_batch =
          rocksdb::WriteBatchWithIndex(rocksdb::BytewiseComparator(), 0, true);
    } else {
      m_batch.Clear();
    }
    // A failed commit can skip release_snapshot()
    release_snapshot();
    m_read_opts = rocksdb::ReadOptions();
    m_read_opts.ignore_range_deletions =
        !rocksdb_enable_delete_range_for_drop_index;
    reset_ddl_transaction();
  }

 private:
  bool prepare() override { return true; }

  bool commit_no_binlog() override {
    assert(!is_ac_nl_ro_rc_transaction());

    bool res = false;
    rocksdb::Status s;
    rocksdb::TransactionDBWriteOptimizations optimize;
    optimize.skip_concurrency_control = true;

    s = merge_auto_incr_map(*m_batch.GetWriteBatch());
    if (!s.ok()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_TX_COMMIT);
      res = true;
      goto error;
    }

    release_snapshot();

    RDB_CRASH_POINT("wb_commit");
    s = rdb->Write(write_opts, optimize, m_batch.GetWriteBatch());
    if (!s.ok()) {
      rdb_handle_io_error(s, RDB_IO_ERROR_TX_COMMIT);
      res = true;
      goto error;
    }
    on_commit();
  error:
    on_rollback();
    reset();

    m_write_count = 0;
    m_insert_count.store(0, std::memory_order_relaxed);
    m_update_count.store(0, std::memory_order_relaxed);
    m_delete_count.store(0, std::memory_order_relaxed);
    set_tx_read_only(false);
    m_rollback_only = false;
    return res;
  }

  /* Implementations of do_*savepoint based on rocksdB::WriteBatch savepoints */
  void do_set_savepoint() override { m_batch.SetSavePoint(); }

  rocksdb::Status do_pop_savepoint() override { return m_batch.PopSavePoint(); }

  void do_rollback_to_savepoint() override { m_batch.RollbackToSavePoint(); }

 public:
  bool is_writebatch_trx() const override { return true; }

  void set_lock_timeout(int timeout_sec_arg) override {
    assert(!is_ac_nl_ro_rc_transaction());

    // Nothing to do here.
  }

  void set_sync(bool sync) override { write_opts.sync = sync; }

  void release_lock(const Rdb_key_def &key_descr, const std::string &rowkey,
                    bool force) override {
    assert(!is_ac_nl_ro_rc_transaction());

    // Nothing to do here since we don't hold any row locks.
  }

  void rollback() override {
    on_rollback();
    m_write_count = 0;
    m_insert_count.store(0, std::memory_order_relaxed);
    m_update_count.store(0, std::memory_order_relaxed);
    m_delete_count.store(0, std::memory_order_relaxed);
    m_row_lock_count = 0;
    release_snapshot();

    reset();
    set_tx_read_only(false);
    m_rollback_only = false;
  }

  void acquire_snapshot(bool acquire_now) override {
    if (!has_snapshot()) snapshot_created(rdb->GetSnapshot());
  }

  void release_snapshot() override {
    if (has_snapshot()) {
      rdb->ReleaseSnapshot(m_read_opts.snapshot);
      m_read_opts.snapshot = nullptr;
      m_snapshot_ts.store(0, std::memory_order_relaxed);
    }
  }

  rocksdb::Status put(rocksdb::ColumnFamilyHandle *const column_family,
                      const rocksdb::Slice &key, const rocksdb::Slice &value,
                      const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    m_batch.Put(column_family, key, value);
    // Note Put/Delete in write batch doesn't return any error code. We simply
    // return OK here.
    return rocksdb::Status::OK();
  }

  rocksdb::Status delete_key(rocksdb::ColumnFamilyHandle *const column_family,
                             const rocksdb::Slice &key,
                             const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    m_batch.Delete(column_family, key);
    return rocksdb::Status::OK();
  }

  rocksdb::Status single_delete(
      rocksdb::ColumnFamilyHandle *const column_family,
      const rocksdb::Slice &key, const bool assume_tracked) override {
    assert(!is_ac_nl_ro_rc_transaction());

    private_ctr_inc(m_write_count);
    return m_batch.SingleDelete(column_family, key);
  }

  bool has_modifications() const override {
    return m_batch.GetWriteBatch()->Count() > 0;
  }

  [[nodiscard]] rocksdb::WriteBatchBase &get_write_batch() override {
    return m_batch;
  }

  [[nodiscard]] rocksdb::WriteBatchBase &get_indexed_write_batch() override {
    assert(!is_ac_nl_ro_rc_transaction());
    private_ctr_inc(m_write_count);
    return m_batch;
  }

  rocksdb::Status get(rocksdb::ColumnFamilyHandle *const column_family,
                      const rocksdb::Slice &key,
                      rocksdb::PinnableSlice *const value) const override {
    value->Reset();
    return m_batch.GetFromBatchAndDB(rdb, m_read_opts, column_family, key,
                                     value);
  }

  rocksdb::Status get_for_update(const Rdb_key_def &key_descr,
                                 const rocksdb::Slice &key,
                                 rocksdb::PinnableSlice *const value,
                                 bool /* exclusive */,
                                 const bool /* do_validate */,
                                 bool /* no_wait */) override {
    assert(!is_ac_nl_ro_rc_transaction());

    rocksdb::ColumnFamilyHandle *const column_family = key_descr.get_cf();
    if (value == nullptr) {
      // minic tranaction API get_for_update() behavior:
      // if value isn't nullptr, get_for_update() will lock and fetch value
      // if value is nullptr, get_for_update will only lock
      return rocksdb::Status::OK();
    }

    return get(column_family, key, value);
  }

  rocksdb::Iterator *get_iterator(
      const rocksdb::ReadOptions &options,
      rocksdb::ColumnFamilyHandle *const column_family) override {
    const auto it = rdb->NewIterator(options);
    return m_batch.NewIteratorWithBase(it);
  }

  bool is_tx_started() const override { return true; }

  void start_tx() override {
    reset();
    write_opts.sync = (rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC) &&
                      rdb_sync_wal_supported();

    fix_write_disable_wal_value(m_thd, write_opts.sync);
    write_opts.disableWAL = THDVAR(m_thd, write_disable_wal);
    write_opts.ignore_missing_column_families =
        THDVAR(m_thd, write_ignore_missing_column_families);
    write_opts.protection_bytes_per_key =
        THDVAR(m_thd, protection_bytes_per_key);

    set_initial_savepoint();
  }

  bool set_name() override { return false; }

  void start_stmt() override {}

  void rollback_stmt() override { rollback_to_stmt_savepoint(); }

  explicit Rdb_writebatch_impl(THD *thd)
      : Rdb_transaction(thd), m_batch(rocksdb::BytewiseComparator(), 0, true) {}

  virtual ~Rdb_writebatch_impl() override {
    rollback();

    // Remove from the global list before all other processing is started.
    // Otherwise, information_schema.rocksdb_trx can crash on this object.
    Rdb_transaction::remove_from_global_trx_list();
  }
};

void Rdb_transaction_list::do_insert_without_snapshot(Rdb_transaction *tx) {
  assert(tx->get_earliest_snapshot_ts() == 0);
  assert(tx->next == nullptr);
  assert((head == nullptr) == (tail == nullptr));

  if (likely(tail != nullptr)) {
    assert(tail->next == nullptr);
    tail->next = tx;
  }
  tx->prev = tail;
  tail = tx;
  if (unlikely(head == nullptr)) {
    assert(tx->prev == nullptr);
    head = tx;
  }
#ifndef NDEBUG
  check_node(head, head->get_earliest_snapshot_ts());
  check_node(tx, 0);
  check_node(tail, 0);
  if (newest_tx_with_snapshot != nullptr) {
    check_node(newest_tx_with_snapshot,
               newest_tx_with_snapshot->get_earliest_snapshot_ts());
  }
#endif
}

void Rdb_transaction_list::insert_without_snapshot(Rdb_transaction *tx) {
  assert(tx->get_earliest_snapshot_ts() == 0);
  tx->next = nullptr;

  RDB_MUTEX_LOCK_CHECK(mutex);
  do_insert_without_snapshot(tx);
  RDB_MUTEX_UNLOCK_CHECK(mutex);
}

void Rdb_transaction_list::do_erase(Rdb_transaction *tx) {
#ifndef NDEBUG
  const auto ts = tx->get_earliest_snapshot_ts();
  check_node(tx, ts);
  assert(ts == 0 || oldest_timestamp_locked() <= ts);
#endif

  if (likely(tx->prev != nullptr)) {
    tx->prev->next = tx->next;
  } else {
    head = tx->next;
  }
  if (likely(tx->next != nullptr)) {
    tx->next->prev = tx->prev;
  } else {
    tail = tx->prev;
  }
}

void Rdb_transaction_list::fixup_newest_snapshot_after_erase(
    const Rdb_transaction *erased_tx) {
  if (unlikely(erased_tx == newest_tx_with_snapshot)) {
    assert(erased_tx->get_earliest_snapshot_ts() != 0);
    newest_tx_with_snapshot = erased_tx->prev;
    assert(newest_tx_with_snapshot == nullptr ||
           newest_tx_with_snapshot->get_earliest_snapshot_ts() != 0);
  }
#ifndef NDEBUG
  if (newest_tx_with_snapshot != nullptr) {
    check_node(newest_tx_with_snapshot,
               newest_tx_with_snapshot->get_earliest_snapshot_ts());
  }
#endif
}

void Rdb_transaction_list::erase(Rdb_transaction *tx) {
  RDB_MUTEX_LOCK_CHECK(mutex);
  do_erase(tx);
  fixup_newest_snapshot_after_erase(tx);
  RDB_MUTEX_UNLOCK_CHECK(mutex);
}

void Rdb_transaction_list::reinsert_with_snapshot(Rdb_transaction *tx,
                                                  std::int64_t ts) {
  assert(ts != 0);
  assert(tx->get_earliest_snapshot_ts() == 0);

  RDB_MUTEX_LOCK_CHECK(mutex);

  assert(newest_tx_with_snapshot != tx);
  assert(newest_tx_with_snapshot == nullptr ||
         newest_tx_with_snapshot->get_earliest_snapshot_ts() != 0);

  do_erase(tx);

  tx->m_earliest_snapshot_ts = ts;

  auto *preceding_tx = newest_tx_with_snapshot;
  // In regular thread scheduling, the threads are expected to acquire snapshots
  // and get reinserted in the same order, in which case the list will not be
  // traversed.
  while (unlikely(preceding_tx != nullptr &&
                  preceding_tx->get_earliest_snapshot_ts() >
                      tx->get_earliest_snapshot_ts())) {
#ifndef NDEBUG
    check_node(preceding_tx, preceding_tx->get_earliest_snapshot_ts());
#endif
    preceding_tx = preceding_tx->prev;
  }

  if (unlikely(preceding_tx == nullptr)) {
    tx->prev = nullptr;
    if (likely(head != nullptr)) head->prev = tx;
    tx->next = head;
    head = tx;
    if (unlikely(tail == nullptr)) tail = tx;
  } else {
    tx->next = preceding_tx->next;
    tx->prev = preceding_tx;
    if (likely(preceding_tx->next != nullptr)) {
      preceding_tx->next->prev = tx;
    } else {
      tail = tx;
    }
    preceding_tx->next = tx;
  }

  if (preceding_tx == newest_tx_with_snapshot) {
    newest_tx_with_snapshot = tx;
  }

#ifndef NDEBUG
  check_node(tx, ts);
  check_node(head, head->get_earliest_snapshot_ts());
  check_node(newest_tx_with_snapshot,
             newest_tx_with_snapshot->get_earliest_snapshot_ts());
  check_node(tail, tail->get_earliest_snapshot_ts());
  assert(oldest_timestamp_locked() <= ts);
#endif

  RDB_MUTEX_UNLOCK_CHECK(mutex);
}

void Rdb_transaction_list::reinsert_without_snapshot(Rdb_transaction *tx) {
  if (tx->get_earliest_snapshot_ts() == 0) return;

  RDB_MUTEX_LOCK_CHECK(mutex);
  do_erase(tx);
  fixup_newest_snapshot_after_erase(tx);
  tx->m_earliest_snapshot_ts = 0;
  tx->next = nullptr;
  do_insert_without_snapshot(tx);
  RDB_MUTEX_UNLOCK_CHECK(mutex);
}

void Rdb_transaction_list::for_each(Rdb_tx_list_walker &walker) {
  RDB_MUTEX_LOCK_CHECK(mutex);

  auto *tx = head;

#ifndef NDEBUG
  auto ts = oldest_timestamp_locked();
#endif

  while (tx != nullptr) {
#ifndef NDEBUG
    ts = check_node(tx, ts);
#endif

    walker.process_tran(tx);
    tx = tx->next;
  }

  RDB_MUTEX_UNLOCK_CHECK(mutex);
}

rocksdb::Transaction *Rdb_transaction_list::take_prepared_tx_by_name(
    const std::string &name) {
  RDB_MUTEX_LOCK_CHECK(mutex);
  rocksdb::Transaction *const trx = rdb->GetTransactionByName(name);
  if (trx != nullptr) {
    for (auto *tx = head; tx != nullptr; tx = tx->next) {
      tx->forget_prepared_tx(trx);
    }
  }
  RDB_MUTEX_UNLOCK_CHECK(mutex);
  return trx;
}

std::int64_t Rdb_transaction_list::oldest_timestamp_locked() {
  if (unlikely(head == nullptr)) {
    assert(tail == nullptr);
    assert(newest_tx_with_snapshot == nullptr);
    return 0;
  }

  const auto result = head->get_earliest_snapshot_ts();

  assert(head->prev == nullptr);
  assert(tail != nullptr);
  assert((result == 0) == (newest_tx_with_snapshot == nullptr));
  assert(newest_tx_with_snapshot == nullptr ||
         newest_tx_with_snapshot->get_earliest_snapshot_ts() != 0);

  return result;
}

std::int64_t Rdb_transaction_list::oldest_timestamp() {
  std::int64_t result;
  RDB_MUTEX_LOCK_CHECK(mutex);
  result = oldest_timestamp_locked();
  RDB_MUTEX_UNLOCK_CHECK(mutex);
  return result;
}

std::uint64_t oldest_transaction_timestamp() {
  return Rdb_transaction_list::oldest_timestamp();
}

#ifndef NDEBUG
std::int64_t Rdb_transaction_list::check_node(const Rdb_transaction *tx,
                                              std::int64_t ts) {
  assert(ts == tx->get_earliest_snapshot_ts());
  assert(ts >= 0);
  assert(head != nullptr);
  assert(tail != nullptr);

  if (tx == head) {
    assert(tx->prev == nullptr);
    if (ts == 0) {
      assert(newest_tx_with_snapshot == nullptr);
    } else {
      assert(newest_tx_with_snapshot != nullptr);
    }
  } else {
    assert(tx->prev->next == tx);
  }

  if (tx == tail) {
    assert(tx->next == nullptr);
    if (ts != 0) {
      assert(tx == newest_tx_with_snapshot);
    }
    return -1;
  }

  assert(tx->next->prev == tx);
  const auto next_ts = tx->next->get_earliest_snapshot_ts();
  if (tx == newest_tx_with_snapshot) {
    assert(ts > 0);
    assert(next_ts == 0);
  } else {
    assert(ts <= next_ts);
  }
  ts = next_ts;
  return next_ts;
}

[[nodiscard]] bool Rdb_transaction_list::contains(const Rdb_transaction *tx) {
  RDB_MUTEX_LOCK_CHECK(mutex);

  auto *list_tx = head;
  auto ts = oldest_timestamp_locked();

  while (list_tx != nullptr) {
    ts = check_node(list_tx, ts);
    if (list_tx == tx) {
      RDB_MUTEX_UNLOCK_CHECK(mutex);
      return true;
    }
    list_tx = list_tx->next;
  }

  RDB_MUTEX_UNLOCK_CHECK(mutex);
  return false;
}
#endif

void Rdb_snapshot_notifier::SnapshotCreated(
    const rocksdb::Snapshot *const snapshot) {
  if (m_owning_tx != nullptr) {
    m_owning_tx->snapshot_created(snapshot);
  }
}

class [[nodiscard]] Rdb_ha_data {
 public:
  Rdb_ha_data(const Rdb_ha_data &) = delete;
  Rdb_ha_data(Rdb_ha_data &&) = delete;
  Rdb_ha_data &operator=(const Rdb_ha_data &) = delete;
  Rdb_ha_data &operator=(Rdb_ha_data &&) = delete;

  Rdb_ha_data() = default;
  ~Rdb_ha_data() = default;

  [[nodiscard]] std::string_view get_checkpoint_dir() const noexcept {
    return checkpoint_dir;
  }

  void set_checkpoint_dir(std::string_view checkpoint_dir_) {
    checkpoint_dir = checkpoint_dir_;
  }

  [[nodiscard]] Rdb_transaction *get_trx() const noexcept { return trx; }

  void set_trx(Rdb_transaction *t) { trx = t; }

  [[nodiscard]] bool get_disable_file_deletions() const noexcept {
    return disable_file_deletions;
  }

  void set_disable_file_deletions(bool d) { disable_file_deletions = d; }

  bool should_warn_gap_lock(query_id_t query_id) {
    if (gap_lock_warning_query_id == query_id) return false;
    gap_lock_warning_query_id = query_id;
    return true;
  }

  Rdb_bulk_load_context *get_or_create_bulk_load_ctx(THD *thd) {
    if (!m_bulk_load_ctx) {
      m_bulk_load_ctx = std::make_unique<Rdb_bulk_load_context>(thd);
    }
    return m_bulk_load_ctx.get();
  }

 private:
  std::string checkpoint_dir;
  Rdb_transaction *trx{nullptr};
  bool disable_file_deletions{false};
  // Shared by all handlers on this connection, including nested-loop probes.
  // Query IDs change on each execution, including prepared statements.
  query_id_t gap_lock_warning_query_id{0};
  std::unique_ptr<Rdb_bulk_load_context> m_bulk_load_ctx;
};

static Rdb_ha_data *&get_ha_data_or_null(THD *const thd) {
  Rdb_ha_data **ha_data =
      reinterpret_cast<Rdb_ha_data **>(my_core::thd_ha_data(thd, rocksdb_hton));
  return *ha_data;
}

static Rdb_ha_data *&get_ha_data(THD *const thd) {
  auto *&ha_data = get_ha_data_or_null(thd);
  if (ha_data == nullptr) {
    ha_data = new Rdb_ha_data();
  }
  return ha_data;
}

bool ha_rocksdb::report_unsupported_gap_lock(THD *thd) const noexcept {
  const auto mode =
      static_cast<Rdb_gap_lock_raise_mode>(THDVAR(thd, gap_lock_raise_error));
  if (mode == Rdb_gap_lock_raise_mode::OFF) return false;
  if (mode == Rdb_gap_lock_raise_mode::WARNING) {
    if (get_ha_data(thd)->should_warn_gap_lock(thd->query_id)) {
      push_warning(thd, Sql_condition::SL_WARNING, ER_GAP_LOCK_USED,
                   ER_THD(thd, ER_GAP_LOCK_USED));
    }
    // Returning true makes callers fail with HA_ERR_LOCK_DEADLOCK, even
    // when no SQL error was raised. Warning mode must allow the operation.
    return false;
  }
  return handler::report_unsupported_gap_lock(thd);
}

static void destroy_ha_data(THD *const thd) {
  Rdb_ha_data *&ha_data = get_ha_data(thd);
  delete ha_data;
  ha_data = nullptr;
}

Rdb_transaction *get_tx_from_thd(THD *const thd) {
  return get_ha_data(thd)->get_trx();
}

Rdb_bulk_load_context *get_bulk_load_ctx_from_thd(THD *const thd) {
  return get_ha_data(thd)->get_or_create_bulk_load_ctx(thd);
}

static void set_tx_on_thd(THD *const thd, Rdb_transaction *trx) {
  return get_ha_data(thd)->set_trx(trx);
}

class Rdb_perf_context_guard {
  Rdb_io_perf m_io_perf;
  Rdb_io_perf *m_io_perf_ptr;
  Rdb_transaction *m_tx;
  uint m_level;

 public:
  Rdb_perf_context_guard(const Rdb_perf_context_guard &) = delete;
  Rdb_perf_context_guard &operator=(const Rdb_perf_context_guard &) = delete;

  explicit Rdb_perf_context_guard(Rdb_io_perf *io_perf, uint level)
      : m_io_perf_ptr(io_perf), m_tx(nullptr), m_level(level) {
    m_io_perf_ptr->start(m_level);
  }

  explicit Rdb_perf_context_guard(Rdb_transaction *tx, uint level)
      : m_io_perf_ptr(nullptr), m_tx(tx), m_level(level) {
    /*
      if perf_context information is already being recorded, this becomes a
      no-op
    */
    if (tx != nullptr) {
      tx->io_perf_start(&m_io_perf);
    }
  }

  ~Rdb_perf_context_guard() {
    if (m_tx != nullptr) {
      m_tx->io_perf_end_and_record();
    } else if (m_io_perf_ptr != nullptr) {
      m_io_perf_ptr->end_and_record(m_level);
    }
  }
};

/*
  TODO: maybe, call this in external_lock() and store in ha_rocksdb..
*/

static Rdb_transaction *get_or_create_tx(THD *const thd) {
  Rdb_transaction *tx = get_tx_from_thd(thd);
  // A write batch cannot be prepared, so an XA transaction always gets a
  // real RocksDB transaction. A replication applier detaches its engine
  // transaction at XA START, so it gets here for every XA transaction.
  const bool use_write_batch =
      ((rpl_skip_tx_api_var && thd->rli_slave) ||
       (THDVAR(thd, master_skip_tx_api) && !thd->rli_slave)) &&
      !thd_holds_xa_transaction(thd);
  // Follow a change of rocksdb_master_skip_tx_api or rocksdb_rpl_skip_tx_api
  // between transactions: the session keeps its transaction object, which
  // would otherwise keep the kind it was created with. A write batch counts
  // as started all the time, so check that it has no writes and no snapshot.
  // A read-only transaction (START TRANSACTION WITH CONSISTENT SNAPSHOT) may
  // have no snapshot between its statements, so check that it is not one.
  if (tx != nullptr && tx->is_writebatch_trx() != use_write_batch &&
      tx->m_n_mysql_tables_in_use == 0 && !tx->is_tx_read_only() &&
      (tx->is_writebatch_trx() ? !tx->has_modifications() && !tx->has_snapshot()
                               : !tx->is_tx_started())) {
    delete tx;
    set_tx_on_thd(thd, nullptr);
    tx = nullptr;
  }
  // TODO: this is called too many times.. O(#rows)
  if (tx == nullptr) {
    if (use_write_batch) {
      tx = new Rdb_writebatch_impl(thd);
    } else {
      tx = new Rdb_transaction_impl(thd);
    }
    tx->set_params(thd);
    tx->start_tx();
    set_tx_on_thd(thd, tx);
    // Add the transaction to the global list of transactions
    // once it is fully constructed.
    Rdb_transaction_list::insert_without_snapshot(tx);
  } else {
    tx->set_params(thd);
    if (!tx->is_tx_started()) {
      tx->start_tx();
    }
  }

  return tx;
}

static int rocksdb_close_connection(handlerton *const hton, THD *const thd) {
  for (auto *local_dict_manager :
       dict_manager.get_all_dict_manager_selector()) {
    local_dict_manager->release_reserved_index_ids(thd);
  }
  Rdb_transaction *tx = get_tx_from_thd(thd);
  if (tx != nullptr) {
    // Finish a pending bulk load as SET rocksdb_bulk_load=0 would. Dumps
    // restored by the mysql client rely on it, and with
    // rocksdb_bulk_load_allow_sk=OFF the secondary keys of the loaded rows are
    // already committed, so discarding the primary key data would leave the
    // table inconsistent.
    bool is_critical_error;
    const int rc = tx->finish_bulk_load(&is_critical_error, false);
    if (rc != 0 && is_critical_error) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Error %d finalizing last SST file while disconnecting",
                      rc);
    }

    // A prepared XA transaction survives the disconnect and can be finished
    // later with XA COMMIT/ROLLBACK from another connection.
    tx->detach_prepared_tx();
    delete tx;
    set_tx_on_thd(thd, nullptr);
  }
  const auto checkpoint_dir = get_ha_data(thd)->get_checkpoint_dir();
  if (!checkpoint_dir.empty()) {
    rocksdb_remove_checkpoint(std::string{checkpoint_dir}.c_str());
  }
  if (get_ha_data(thd)->get_disable_file_deletions()) {
    rdb->EnableFileDeletions();
  }
  destroy_ha_data(thd);
  return HA_EXIT_SUCCESS;
}

static int rocksdb_create_temporary_checkpoint_validate(
    my_core::THD *const thd, my_core::SYS_VAR *const /* unused */,
    void *const save, my_core::st_mysql_value *const value) {
  assert(rdb != nullptr);
  assert(thd != nullptr);

  // Do not rely on the session variable to learn whether this session owns a
  // temporary checkpoint: SET ... = DEFAULT resets the variable without going
  // through this callback, which would leave the checkpoint on disk. The
  // engine-side tracking in Rdb_ha_data is the source of truth.
  const auto current_checkpoint_dir = get_ha_data(thd)->get_checkpoint_dir();
  // A null buffer makes val_str allocate statement-lifetime storage. The saved
  // value must survive this check callback until the update callback runs.
  int len = 0;
  const char *new_checkpoint_dir = value->val_str(value, nullptr, &len);

  if (!current_checkpoint_dir.empty() && new_checkpoint_dir != nullptr) {
    *reinterpret_cast<const char **>(save) =
        THDVAR(thd, create_temporary_checkpoint);
    my_error(
        ER_GET_ERRMSG, MYF(0), HA_ERR_ROCKSDB_STATUS_INVALID_ARGUMENT,
        "Invalid argument: Temporary checkpoint already exists for session",
        rocksdb_hton_name);
    return HA_EXIT_FAILURE;
  } else if (new_checkpoint_dir != nullptr) {
    const auto res = rocksdb_create_checkpoint(new_checkpoint_dir);
    if (res == HA_EXIT_SUCCESS) {
      *reinterpret_cast<const char **>(save) = new_checkpoint_dir;
      get_ha_data(thd)->set_checkpoint_dir(new_checkpoint_dir);
    } else {
      return res;
    }
  } else if (!current_checkpoint_dir.empty()) {
    const auto res =
        rocksdb_remove_checkpoint(std::string{current_checkpoint_dir}.c_str());
    *reinterpret_cast<const char **>(save) = nullptr;
    get_ha_data(thd)->set_checkpoint_dir("");
    if (res != HA_EXIT_SUCCESS) {
      return res;
    }
  } else {
    *reinterpret_cast<const char **>(save) = nullptr;
    get_ha_data(thd)->set_checkpoint_dir("");
  }
  return HA_EXIT_SUCCESS;
}

static void rocksdb_disable_file_deletions_update(
    my_core::THD *const thd, my_core::SYS_VAR *const /* unused */,
    void *const var_ptr, const void *const save) {
  assert(rdb != nullptr);
  assert(thd != nullptr);

  bool val = *static_cast<bool *>(var_ptr) = *static_cast<const bool *>(save);
  if (val && !get_ha_data(thd)->get_disable_file_deletions()) {
    rdb->DisableFileDeletions();
    get_ha_data(thd)->set_disable_file_deletions(true);
  } else if (!val && get_ha_data(thd)->get_disable_file_deletions()) {
    rdb->EnableFileDeletions();
    get_ha_data(thd)->set_disable_file_deletions(false);
  }
}

/**
  Called by hton->flush_logs after MySQL group commit prepares a set of
  transactions.
*/
static bool rocksdb_flush_wal(handlerton *const hton MY_ATTRIBUTE((__unused__)),
                              bool binlog_group_flush) {
  DBUG_ENTER("rocksdb_flush_wal");
  assert(rdb != nullptr);

  /**
    If !binlog_group_flush, we got invoked by FLUSH LOGS or similar.
    Else, we got invoked by binlog group commit during flush stage.
  */

  if (binlog_group_flush &&
      rocksdb_flush_log_at_trx_commit == FLUSH_LOG_NEVER) {
    /**
      rocksdb_flush_log_at_trx_commit=0
      (write and sync based on timer in Rdb_background_thread).
      Do not flush the redo log during binlog group commit.
    */
    DBUG_RETURN(false);
  }

  if ((!binlog_group_flush && !rocksdb_db_options->allow_mmap_writes) ||
      rocksdb_flush_log_at_trx_commit != FLUSH_LOG_NEVER) {
    /**
      Sync the WAL if we are in FLUSH LOGS, or if
      rocksdb_flush_log_at_trx_commit=1
      (write and sync at each commit).
    */
    rocksdb_wal_group_syncs++;
    bool sync = rdb_sync_wal_supported() &&
                (!binlog_group_flush ||
                 rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC);
    RDB_CRASH_POINT("flush_wal");
    const rocksdb::Status s = rdb->FlushWAL(sync);

    if (!s.ok()) {
      rdb_log_status_error(s);
      DBUG_RETURN(true);
    }
  }

  DBUG_RETURN(false);
}

/**
  For a slave, prepare() updates the slave_gtid_info table which tracks the
  replication progress.
*/
static int rocksdb_prepare(handlerton *const hton, THD *const thd,
                           bool prepare_tx) {
  Rdb_transaction *tx = get_tx_from_thd(thd);
  if (!tx->is_tx_started()) {
    // nothing to prepare
    return HA_EXIT_SUCCESS;
  }
  if (!tx->can_prepare()) {
    return HA_EXIT_FAILURE;
  }
  if (prepare_tx && tx->is_writebatch_trx() && tx->has_modifications() &&
      is_xa_prepare(thd)) {
    // A write batch has nothing to prepare: its writes would be lost when
    // the prepared XA transaction is detached from the session.
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "XA PREPARE with rocksdb_master_skip_tx_api or "
             "rocksdb_rpl_skip_tx_api");
    return HA_EXIT_FAILURE;
  }
  if (prepare_tx || is_autocommit(*thd)) {
    if (thd->durability_property == HA_IGNORE_DURABILITY) {
      tx->set_sync(false);
    }
    // For write unprepared, set_name is called at the start of a transaction.
    if (rocksdb_write_policy != rocksdb::TxnDBWritePolicy::WRITE_UNPREPARED) {
      if (tx->set_name()) {
        return HA_EXIT_FAILURE;
      }
    }
    if (is_xa_prepare(thd) && tx->write_xa_marker()) {
      return HA_EXIT_FAILURE;
    }
    if (!tx->prepare()) {
      return HA_EXIT_FAILURE;
    }
    if (is_xa_prepare(thd)) {
      // A prepared XA transaction reads nothing more. Release its snapshot
      // now, while it is still private to this session: once it is detached
      // another session may finish it (see take_prepared_tx_by_name()).
      tx->release_snapshot();
    }

    DEBUG_SYNC(thd, "rocksdb.prepared");
  } else
    tx->make_stmt_savepoint_permanent();

  return HA_EXIT_SUCCESS;
}

/*
  Row locks of XA transactions kept prepared across a restart.

  RocksDB rebuilds a prepared transaction at startup without locking its keys
  (skip_concurrency_control in PessimisticTransactionDB::Initialize()): it
  expects the application to finish recovered transactions before new ones
  start. An XA transaction that recovery keeps prepared must keep its row
  locks until XA COMMIT/ROLLBACK, so MyRocks locks its keys with a separate
  lock-holder transaction, released when the XA transaction is finished.

  A transaction prepared without a marker (by an older server) has no record
  of the unique secondary key values and partial index groups it locked.
  They are locked again from its secondary and primary key writes when each
  table is first opened (rdb_xa_relock_table()): which indexes are unique or
  partial, and their key formats, are known only then (Rdb_key_def::setup()),
  and every uniqueness check and partial index group materialization runs on
  an opened table. Locks of its locking reads cannot be rebuilt.

  If recovery cannot lock every key of a transaction, the keys are locked
  again when their table is opened, and the table cannot be opened until
  they are, so that no other transaction can change the rows first.
*/
static std::mutex rdb_xa_lock_holders_mutex;
static std::unordered_map<std::string, rocksdb::Transaction *>
    rdb_xa_lock_holders;

/*
  A key of a recovered XA transaction to lock when its table is opened.
*/
struct Rdb_xa_relock_key {
  enum Kind {
    // A secondary key it writes: if the index is unique, the unique
    // secondary key value (prefix) is locked exclusively, as
    // ha_rocksdb::check_and_lock_sk() does.
    UNIQUE_SK,
    // A primary key it writes: the group of the row in each partial index
    // is locked shared, as ha_rocksdb::acquire_prefix_lock() does.
    PARTIAL_GROUP,
    // A key recovery could not lock, locked as is.
    EXACT
  };
  std::string name;  // XA transaction (RocksDB transaction name)
  GL_INDEX_ID index;
  std::string key;
  Kind kind;
  bool exclusive;
};
// Protected by rdb_xa_lock_holders_mutex.
static std::vector<Rdb_xa_relock_key> rdb_xa_relock_keys;
// Whether rdb_xa_relock_keys is not empty; read without the mutex.
static std::atomic<bool> rdb_xa_relock_pending{false};

using Rdb_xa_key_fn = std::function<rocksdb::Status(
    uint32_t cf_id, const rocksdb::Slice &key, bool exclusive)>;

/**
  Call fn for each key that the recovered prepared transaction trx locks:
  the keys it writes, from its write batch (write_committed, write_prepared)
  or its tracked keys (write_unprepared), and the locks kept in its marker.
*/
[[nodiscard]] static rocksdb::Status rdb_xa_for_each_key(
    rocksdb::Transaction *const trx, const std::string &locks,
    const Rdb_xa_key_fn &fn) {
  Rdb_xa_write_keys writes([&fn](uint32_t cf_id, const rocksdb::Slice &key) {
    return fn(cf_id, key, true);
  });
  rocksdb::Status s = trx->GetWriteBatch()->GetWriteBatch()->Iterate(&writes);

  rocksdb::LockTracker &tracker =
      static_cast<rocksdb::TransactionBaseImpl *>(trx)->GetTrackedLocks();
  const std::unique_ptr<rocksdb::LockTracker::ColumnFamilyIterator> cf_it(
      tracker.GetColumnFamilyIterator());
  while (s.ok() && cf_it->HasNext()) {
    const rocksdb::ColumnFamilyId cf_id = cf_it->Next();
    const std::unique_ptr<rocksdb::LockTracker::KeyIterator> key_it(
        tracker.GetKeyIterator(cf_id));
    while (s.ok() && key_it->HasNext()) s = fn(cf_id, key_it->Next(), true);
  }

  Rdb_string_reader reader(locks);
  while (s.ok() && reader.remaining_bytes() > 0) {
    const char *cf_id_buf = reader.read(sizeof(uint32));
    uint exclusive = 0;
    const char *len_buf = nullptr;
    if (cf_id_buf == nullptr || reader.read_uint8(&exclusive) ||
        (len_buf = reader.read(sizeof(uint32))) == nullptr) {
      return rocksdb::Status::Corruption("XA marker");
    }
    const uint len =
        rdb_netbuf_to_uint32(reinterpret_cast<const uchar *>(len_buf));
    const char *key = reader.read(len);
    if (key == nullptr) return rocksdb::Status::Corruption("XA marker");
    s = fn(rdb_netbuf_to_uint32(reinterpret_cast<const uchar *>(cf_id_buf)),
           rocksdb::Slice(key, len), exclusive != 0);
  }
  return s;
}

/* @return the index of a key, if it is long enough to have one */
static bool rdb_xa_key_index(uint32_t cf_id, const rocksdb::Slice &key,
                             GL_INDEX_ID *const index) {
  if (key.size() < Rdb_key_def::INDEX_NUMBER_SIZE) return false;
  *index = {cf_id,
            rdb_netbuf_to_uint32(reinterpret_cast<const uchar *>(key.data()))};
  return true;
}

/**
  The secondary and primary keys that the recovered prepared transaction trx
  writes, to rebuild its unique secondary key and partial index group locks
  from.
*/
static std::vector<Rdb_xa_relock_key> rdb_xa_relock_collect(
    const std::string &name, rocksdb::Transaction *const trx) {
  std::vector<Rdb_xa_relock_key> keys;
  const rocksdb::Status s = rdb_xa_for_each_key(
      trx, std::string(), [&](uint32_t cf_id, const rocksdb::Slice &key, bool) {
        GL_INDEX_ID index;
        if (!rdb_xa_key_index(cf_id, key, &index)) return rocksdb::Status::OK();
        // At recovery no key definition is set up yet (safe_find() finds
        // none), but the index type is known.
        const Rdb_tbl_def *const tbl =
            ddl_manager.find(ddl_manager.safe_get_table_name(index));
        if (tbl == nullptr) return rocksdb::Status::OK();
        for (uint i = 0; i < tbl->m_key_count; i++) {
          const auto &kd = tbl->m_key_descr_arr[i];
          if (kd->get_gl_index_id() != index) continue;
          if (kd->m_index_type == Rdb_key_def::INDEX_TYPE_SECONDARY) {
            keys.push_back({name, index, key.ToString(),
                            Rdb_xa_relock_key::UNIQUE_SK, true});
          } else if (kd->m_index_type == Rdb_key_def::INDEX_TYPE_PRIMARY) {
            keys.push_back({name, index, key.ToString(),
                            Rdb_xa_relock_key::PARTIAL_GROUP, false});
          }
        }
        return rocksdb::Status::OK();
      });
  assert(s.ok());
  (void)s;
  return keys;
}

/**
  Lock the rows of the recovered prepared transaction trx (see
  rdb_xa_for_each_key()) and queue the keys in relock for
  rdb_xa_relock_table().
*/
[[nodiscard]] static bool rdb_xa_lock_recovered(
    const std::string &name, rocksdb::Transaction *const trx,
    const std::string &locks, std::vector<Rdb_xa_relock_key> &&relock) {
  {
    const std::lock_guard<std::mutex> guard(rdb_xa_lock_holders_mutex);
    if (rdb_xa_lock_holders.count(name) != 0) return false;
  }
  rocksdb::WriteOptions write_opts;
  rocksdb::TransactionOptions tx_opts;
  rocksdb::Transaction *const holder =
      rdb->BeginTransaction(write_opts, tx_opts);
#ifndef NDEBUG
  uint n_locks = 0;
#endif
  const rocksdb::Status s = rdb_xa_for_each_key(
      trx, locks,
      [&](uint32_t cf_id, const rocksdb::Slice &key, bool exclusive) {
        const auto cfh = cf_manager.get_cf(cf_id);
        if (cfh == nullptr) return rocksdb::Status::OK();
        DBUG_EXECUTE_IF("myrocks_xa_lock_recovered_fail_2", {
          if (++n_locks == 2) return rocksdb::Status::Busy("injected");
        });
        return holder->GetForUpdate(rocksdb::ReadOptions(), cfh.get(), key,
                                    static_cast<std::string *>(nullptr),
                                    exclusive);
      });

  if (!s.ok()) {
    // The transaction stays prepared anyway (the server only logs the
    // failure): keep the locks that were taken, and lock every key again
    // when its table is opened; the table cannot be opened before.
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Could not lock all rows of a prepared XA transaction "
                    "after recovery: %s. They are locked when their tables "
                    "are opened.",
                    s.ToString().c_str());
    const rocksdb::Status s2 = rdb_xa_for_each_key(
        trx, locks,
        [&](uint32_t cf_id, const rocksdb::Slice &key, bool exclusive) {
          GL_INDEX_ID index;
          if (rdb_xa_key_index(cf_id, key, &index)) {
            relock.push_back({name, index, key.ToString(),
                              Rdb_xa_relock_key::EXACT, exclusive});
          }
          return rocksdb::Status::OK();
        });
    assert(s2.ok());
    (void)s2;
  }
  const std::lock_guard<std::mutex> guard(rdb_xa_lock_holders_mutex);
  rdb_xa_lock_holders.emplace(name, holder);
  if (!relock.empty()) {
    std::move(relock.begin(), relock.end(),
              std::back_inserter(rdb_xa_relock_keys));
    rdb_xa_relock_pending = true;
  }
  return !s.ok();
}

/**
  Lock the queued keys of recovered XA transactions (see Rdb_xa_relock_key)
  in the indexes of tbl, whose key definitions are set up, and keep the
  unique secondary key locks in their markers.

  @return true on error
*/
[[nodiscard]] static bool rdb_xa_relock_table(const Rdb_tbl_def &tbl) {
  if (!rdb_xa_relock_pending) return false;
  const std::lock_guard<std::mutex> guard(rdb_xa_lock_holders_mutex);

  std::vector<Rdb_xa_relock_key> remaining;
  std::map<std::string, std::string> new_locks;
  rocksdb::Status s;
  for (const auto &rk : rdb_xa_relock_keys) {
    const Rdb_key_def *kd = nullptr;
    for (uint i = 0; i < tbl.m_key_count; i++) {
      if (tbl.m_key_descr_arr[i]->get_gl_index_id() == rk.index) {
        kd = tbl.m_key_descr_arr[i].get();
        break;
      }
    }
    if (kd == nullptr) {
      remaining.push_back(rk);
      continue;
    }
    const auto holder = rdb_xa_lock_holders.find(rk.name);
    if (holder == rdb_xa_lock_holders.end()) continue;
    const auto cfh = cf_manager.get_cf(rk.index.cf_id);
    if (cfh == nullptr) continue;
    const auto lock = [&](rocksdb::ColumnFamilyHandle *const cf,
                          const rocksdb::Slice &key, bool exclusive) {
      return holder->second->GetForUpdate(rocksdb::ReadOptions(), cf, key,
                                          static_cast<std::string *>(nullptr),
                                          exclusive);
    };
    if (rk.kind == Rdb_xa_relock_key::EXACT) {
      s = lock(cfh.get(), rk.key, rk.exclusive);
      DBUG_EXECUTE_IF("myrocks_xa_relock_fail",
                      s = rocksdb::Status::Busy("injected"););
      if (!s.ok()) break;
    } else if (rk.kind == Rdb_xa_relock_key::UNIQUE_SK) {
      if (!kd->is_unique_sk()) continue;
      rocksdb::Slice prefix;
      const int rc = kd->unique_sk_prefix(rk.key, &prefix);
      if (rc == 1) continue;  // a NULL value is not locked
      if (rc != 0) {
        s = rocksdb::Status::Corruption("XA unique secondary key");
        break;
      }
      s = lock(cfh.get(), prefix, true);
      if (!s.ok()) break;
      rdb_xa_append_lock(&new_locks[rk.name], rk.index.cf_id, true, prefix);
    } else {
      // The group key parts of a partial index are a prefix of the primary
      // key, packed the same way.
      for (uint i = 0; s.ok() && i < tbl.m_key_count; i++) {
        const Rdb_key_def &skd = *tbl.m_key_descr_arr[i];
        if (!skd.is_partial_index()) continue;
        Rdb_string_reader reader(rk.key);
        if (!reader.read(Rdb_key_def::INDEX_NUMBER_SIZE)) {
          s = rocksdb::Status::Corruption("XA primary key");
          break;
        }
        for (uint part = 0; part < skd.partial_index_keyparts(); part++) {
          if (kd->read_memcmp_key_part(&reader, part) != 0) {
            s = rocksdb::Status::Corruption("XA primary key");
            break;
          }
        }
        if (!s.ok()) break;
        uchar index_buf[Rdb_key_def::INDEX_NUMBER_SIZE];
        rdb_netbuf_store_index(index_buf, skd.get_index_number());
        std::string group(reinterpret_cast<const char *>(index_buf),
                          sizeof(index_buf));
        group.append(rk.key.data() + Rdb_key_def::INDEX_NUMBER_SIZE,
                     rk.key.size() - reader.remaining_bytes() -
                         Rdb_key_def::INDEX_NUMBER_SIZE);
        s = lock(skd.get_cf(), group, false);
        if (s.ok()) {
          rdb_xa_append_lock(&new_locks[rk.name], skd.get_cf()->GetID(), false,
                             group);
        }
      }
      if (!s.ok()) break;
    }
  }

  // Keep the new locks in the markers, so that a restart takes them again.
  Rdb_dict_manager *const dm = rdb_xa_dict_manager();
  for (auto it = new_locks.begin(); s.ok() && it != new_locks.end(); ++it) {
    uint flags = 0;
    std::string locks;
    s = dm->get_xa_prepared(it->first, &flags, &locks);
    if (!s.ok()) break;
    if (std::none_of(remaining.begin(), remaining.end(),
                     [&it](const Rdb_xa_relock_key &rk) {
                       return rk.kind != Rdb_xa_relock_key::EXACT &&
                              rk.name == it->first;
                     })) {
      flags &= ~Rdb_dict_manager::XA_LOCKS_INCOMPLETE;
    }
    if (rdb_xa_marker_write(it->first, flags, locks + it->second,
                            true /*sync*/)) {
      s = rocksdb::Status::IOError("XA marker write");
    }
  }

  if (!s.ok()) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Could not lock the rows of a prepared XA transaction "
                    "in table %s, which cannot be opened until they are "
                    "locked or the transaction is finished: %s",
                    tbl.full_tablename().c_str(), s.ToString().c_str());
    return true;
  }
  rdb_xa_relock_keys.swap(remaining);
  rdb_xa_relock_pending = !rdb_xa_relock_keys.empty();
  return false;
}

/** Release the row locks taken by rdb_xa_lock_recovered(), if any. */
static void rdb_xa_unlock_recovered(const std::string &name) {
  rocksdb::Transaction *holder = nullptr;
  {
    const std::lock_guard<std::mutex> guard(rdb_xa_lock_holders_mutex);
    const auto it = rdb_xa_lock_holders.find(name);
    if (it == rdb_xa_lock_holders.end()) return;
    holder = it->second;
    rdb_xa_lock_holders.erase(it);
    rdb_xa_relock_keys.erase(
        std::remove_if(
            rdb_xa_relock_keys.begin(), rdb_xa_relock_keys.end(),
            [&name](const Rdb_xa_relock_key &rk) { return rk.name == name; }),
        rdb_xa_relock_keys.end());
    rdb_xa_relock_pending = !rdb_xa_relock_keys.empty();
  }
  holder->Rollback();
  delete holder;
}

static xa_status_code rocksdb_commit_by_xid(handlerton *const hton,
                                            XID *const xid) {
  DBUG_ENTER_FUNC();

  assert(hton != nullptr);
  assert(xid != nullptr);
  assert(commit_latency_stats != nullptr);

  auto clock = rocksdb::Env::Default()->GetSystemClock().get();
  rocksdb::StopWatchNano timer(clock, true);

  const auto name = rdb_xid_to_string(*xid);
  assert(!name.empty());

  rocksdb::Transaction *const trx =
      Rdb_transaction_list::take_prepared_tx_by_name(name);

  if (trx == nullptr) {
    DBUG_RETURN(XAER_NOTA);
  }

  const rocksdb::Status s = trx->Commit();

  if (!s.ok()) {
    rdb_log_status_error(s);
    DBUG_RETURN(XAER_RMERR);
  }

  delete trx;

  if (xid->get_my_xid() == 0) {
    // Release the locks first: rdb_xa_relock_table() writes the
    // marker only while the lock holder exists.
    rdb_xa_unlock_recovered(name);
    rdb_xa_marker_delete(name);
    if (rdb_xa_flush_completion(my_core::thd_get_current_thd())) {
      DBUG_RETURN(XAER_RMERR);
    }
  }

  // `Add()` is implemented in a thread-safe manner.
  commit_latency_stats->Add(timer.ElapsedNanos() / 1000);

  DBUG_RETURN(XA_OK);
}

static xa_status_code rocksdb_rollback_by_xid(
    handlerton *const hton MY_ATTRIBUTE((__unused__)), XID *const xid) {
  DBUG_ENTER_FUNC();

  assert(hton != nullptr);
  assert(xid != nullptr);
  assert(rdb != nullptr);

  const auto name = rdb_xid_to_string(*xid);

  rocksdb::Transaction *const trx =
      Rdb_transaction_list::take_prepared_tx_by_name(name);

  if (trx == nullptr) {
    DBUG_RETURN(XAER_NOTA);
  }

  const rocksdb::Status s = trx->Rollback();

  if (!s.ok()) {
    rdb_log_status_error(s);
    DBUG_RETURN(XAER_RMERR);
  }

  delete trx;

  if (xid->get_my_xid() == 0) {
    // Release the locks first: rdb_xa_relock_table() writes the
    // marker only while the lock holder exists.
    rdb_xa_unlock_recovered(name);
    rdb_xa_marker_delete(name);
    if (rdb_xa_flush_completion(my_core::thd_get_current_thd())) {
      DBUG_RETURN(XAER_RMERR);
    }
  }

  DBUG_RETURN(XA_OK);
}

/**
  Replace the MyRocks transaction associated with THD with new_trx_arg.

  If ptr_trx_arg is not nullptr, the current transaction is saved there
  (XA START on a replication applier). Otherwise the current transaction is
  disconnected from THD: a prepared XA transaction is detached and kept in
  the TransactionDB for a later XA COMMIT/ROLLBACK by XID (XA PREPARE with
  xa_detach_on_prepare=ON, or disconnect with a prepared XA transaction),
  anything else is rolled back.
*/
static void rocksdb_replace_native_transaction_in_thd(THD *thd,
                                                      void *new_trx_arg,
                                                      void **ptr_trx_arg) {
  DBUG_ENTER_FUNC();

  Rdb_transaction *const tx = get_tx_from_thd(thd);
  if (ptr_trx_arg != nullptr) {
    *ptr_trx_arg = tx;
  } else if (tx != nullptr) {
    DEBUG_SYNC(thd, "rocksdb.before_detach_prepared_tx");
    tx->detach_prepared_tx();
    delete tx;
  }
  set_tx_on_thd(thd, static_cast<Rdb_transaction *>(new_trx_arg));

  DBUG_VOID_RETURN;
}

/**
  Rebuilds an XID from a serialized version stored in a string.
*/
static void rdb_xid_from_string(const std::string &src, XID *const dst) {
  assert(dst != nullptr);
  uint offset = 0;
  uint64 raw_fid8 =
      rdb_netbuf_to_uint64(reinterpret_cast<const uchar *>(src.data()));
  const int64 signed_fid8 = *reinterpret_cast<int64 *>(&raw_fid8);
  dst->set_format_id(signed_fid8);
  offset += RDB_FORMATID_SZ;
  dst->set_gtrid_length(src.at(offset));
  offset += RDB_GTRID_SZ;
  dst->set_bqual_length(src.at(offset));
  offset += RDB_BQUAL_SZ;

  assert(dst->get_gtrid_length() >= 0);
  assert(dst->get_gtrid_length() <= MAXGTRIDSIZE);
  assert(dst->get_bqual_length() >= 0);
  assert(dst->get_bqual_length() <= MAXBQUALSIZE);

  const std::string &tmp_data = src.substr(
      RDB_XIDHDR_LEN, (dst->get_gtrid_length()) + (dst->get_bqual_length()));
  dst->set_data(tmp_data.data(), tmp_data.length());
}

/**
  handlerton::set_prepared_in_tc: XA PREPARE completed in the transaction
  coordinator (after the binary log write, if any). Write the marker.
*/
static int rocksdb_set_prepared_in_tc(handlerton *const hton [[maybe_unused]],
                                      THD *const thd) {
  Rdb_transaction *const tx = get_tx_from_thd(thd);
  if (tx == nullptr) return HA_EXIT_SUCCESS;

  // With the binary log (HA_IGNORE_DURABILITY in its group commit) the XA
  // PREPARE event is durable in the last binary log until the binary log
  // rotates, and rotation flushes the engine logs first; the marker is
  // only written to the OS here, so that a process crash keeps it with its
  // locks. Without the binary log the marker is made as durable as a commit.
  const bool sync = rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC &&
                    thd_get_durability_property(thd) != HA_IGNORE_DURABILITY;
  const int rc = tx->set_prepared_in_tc(sync);
  if (rc == HA_EXIT_SUCCESS && !sync &&
      rocksdb_flush_log_at_trx_commit != FLUSH_LOG_NEVER) {
    // manual_wal_flush keeps the write in a RocksDB buffer until FlushWAL.
    const rocksdb::Status s = rdb->FlushWAL(false);
    if (!s.ok()) {
      rdb_log_status_error(s);
      return HA_ERR_ROCKSDB_COMMIT_FAILED;
    }
  }
  return rc;
}

/**
  handlerton::set_prepared_in_tc_by_xid: recovery keeps the XA transaction
  prepared (it is prepared in TC, by its marker or the binary log): make sure
  it stays so and lock its rows again.
*/
static xa_status_code rocksdb_set_prepared_in_tc_by_xid(handlerton *const hton
                                                        [[maybe_unused]],
                                                        XID *const xid) {
  assert(xid != nullptr);
  const auto name = rdb_xid_to_string(*xid);
  rocksdb::Transaction *const trx = rdb->GetTransactionByName(name);
  if (trx == nullptr) return XAER_NOTA;
  uint flags = 0;
  std::string locks;
  const rocksdb::Status s =
      rdb_xa_dict_manager()->get_xa_prepared(name, &flags, &locks);
  const bool no_marker = s.IsNotFound();
  if (no_marker) {
    // Prepared by a server without XA markers (an upgrade), found in the
    // binary log.
    char xid_buf[XID::ser_buf_size];
    LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                    "Prepared XA transaction %s has no XA marker (prepared "
                    "by an older server): its unique secondary key values "
                    "are locked again when each table is first opened, but "
                    "rows it read with a locking read are not locked. "
                    "Commit or roll it back before running new writes.",
                    xid->serialize(xid_buf));
    flags = Rdb_dict_manager::XA_LOCKS_INCOMPLETE;
    locks.clear();
  } else if (!s.ok()) {
    rdb_log_status_error(s);
    return XAER_RMERR;
  }
  std::vector<Rdb_xa_relock_key> relock;
  uint new_flags = flags | Rdb_dict_manager::XA_PREPARED_IN_TC;
  if (flags & Rdb_dict_manager::XA_LOCKS_INCOMPLETE) {
    relock = rdb_xa_relock_collect(name, trx);
    if (relock.empty()) new_flags &= ~Rdb_dict_manager::XA_LOCKS_INCOMPLETE;
  }
  if ((no_marker || new_flags != flags) &&
      rdb_xa_marker_write(name, new_flags, locks, true /*sync*/)) {
    return XAER_RMERR;
  }
  return rdb_xa_lock_recovered(name, trx, locks, std::move(relock)) ? XAER_RMERR
                                                                    : XA_OK;
}

/*
  The prepared transactions that rocksdb_recover() returns in batches in one
  recovery pass (ha_recover()), and the next one to return.
*/
static std::vector<std::string> rdb_xa_recover_names;
static size_t rdb_xa_recover_next = 0;
static bool rdb_xa_recover_active = false;

/**
  handlerton::recover_prepared_in_tc: report every prepared XA transaction
  as PREPARED_IN_TC if it has a marker and as PREPARED_IN_SE otherwise, and
  delete markers of transactions that are no longer prepared.
*/
static int rocksdb_recover_prepared_in_tc(handlerton *const hton
                                          [[maybe_unused]],
                                          Xa_state_list &xa_list) {
  // A new recovery pass starts: rocksdb_recover() starts from the first
  // prepared transaction.
  rdb_xa_recover_active = false;

  std::vector<rocksdb::Transaction *> trans_list;
  rdb->GetAllPreparedTransactions(&trans_list);
  std::unordered_set<std::string> prepared;
  for (const auto trx : trans_list) prepared.insert(trx->GetName());

  Rdb_dict_manager *const dm = rdb_xa_dict_manager();
  std::vector<std::pair<std::string, uint>> markers;
  const rocksdb::Status s = dm->get_all_xa_prepared(&markers);
  if (!s.ok()) {
    // Without the markers, prepared XA transactions would be rolled back.
    rdb_log_status_error(s);
    return HA_EXIT_FAILURE;
  }
  std::unordered_set<std::string> prepared_in_tc;
  auto wb = Rdb_dict_manager::begin();
  for (const auto &[name, flags] : markers) {
    if (prepared.count(name) == 0) {
      dm->delete_xa_prepared(wb, name);
    } else if (flags & Rdb_dict_manager::XA_PREPARED_IN_TC) {
      prepared_in_tc.insert(name);
    }
  }
  const uint stale = wb.Count();
  if (stale > 0) {
    if (dm->commit(wb, true /*sync*/)) return HA_EXIT_FAILURE;
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Removed %u marker(s) of finished XA transactions", stale);
  }

  for (const auto &name : prepared) {
    XID xid;
    rdb_xid_from_string(name, &xid);
    if (xid.get_my_xid() != 0) continue;  // internally coordinated
    xa_list.add(xid, prepared_in_tc.count(name) != 0
                         ? enum_ha_recover_xa_state::PREPARED_IN_TC
                         : enum_ha_recover_xa_state::PREPARED_IN_SE);
  }
  return HA_EXIT_SUCCESS;
}

/**
  The tables of the recovered prepared XA transaction trx, for the metadata
  locks that the server takes for it: the tables of the keys it locks (see
  rdb_xa_for_each_key()).

  @return true on error
*/
[[nodiscard]] static bool rdb_xa_recovered_tables(
    const std::string &name, rocksdb::Transaction *const trx,
    List<st_handler_tablename> *const tables, MEM_ROOT *const mem_root) {
  uint flags = 0;
  std::string locks;
  rocksdb::Status s =
      rdb_xa_dict_manager()->get_xa_prepared(name, &flags, &locks);
  if (s.IsNotFound()) {
    locks.clear();
  } else if (!s.ok()) {
    rdb_log_status_error(s);
    return true;
  }
  std::set<GL_INDEX_ID> indexes;
  s = rdb_xa_for_each_key(
      trx, locks, [&indexes](uint32_t cf_id, const rocksdb::Slice &key, bool) {
        GL_INDEX_ID index;
        if (rdb_xa_key_index(cf_id, key, &index)) indexes.insert(index);
        return rocksdb::Status::OK();
      });
  if (!s.ok()) {
    rdb_log_status_error(s);
    return true;
  }
  // Partitions of a table are one table for metadata locks.
  std::set<std::pair<std::string, std::string>> names;
  for (const auto &index : indexes) {
    const std::string full_name = ddl_manager.safe_get_table_name(index);
    std::string db, table, partition;
    if (full_name.empty() ||
        rdb_split_normalized_tablename(full_name, &db, &table, &partition)) {
      continue;
    }
    names.emplace(db, table);
  }
  for (const auto &[db, table] : names) {
    auto *const tbl = new (mem_root) st_handler_tablename();
    if (tbl == nullptr) return true;
    tbl->db = strmake_root(mem_root, db.c_str(), db.size());
    tbl->tablename = strmake_root(mem_root, table.c_str(), table.size());
    if (tbl->db == nullptr || tbl->tablename == nullptr ||
        tables->push_back(tbl, mem_root)) {
      return true;
    }
  }
  return false;
}

/**
  handlerton::recover: return the prepared transactions, at most len per
  call. Recovery calls it until it returns fewer than len, so each call
  continues where the previous one stopped.
*/
static int rocksdb_recover(handlerton *hton, XA_recover_txn *txn_list, uint len,
                           MEM_ROOT *mem_root) {
  if (len == 0 || txn_list == nullptr) {
    return HA_EXIT_SUCCESS;
  }

  if (!rdb_xa_recover_active) {
    std::vector<rocksdb::Transaction *> trans_list;
    rdb->GetAllPreparedTransactions(&trans_list);
    rdb_xa_recover_names.clear();
    for (const auto trx : trans_list) {
      rdb_xa_recover_names.push_back(trx->GetName());
    }
    rdb_xa_recover_next = 0;
    rdb_xa_recover_active = true;
  }

  uint count = 0;
  while (count < len && rdb_xa_recover_next < rdb_xa_recover_names.size()) {
    const std::string &name = rdb_xa_recover_names[rdb_xa_recover_next++];
    // Recovery commits or rolls back transactions between calls.
    rocksdb::Transaction *const trx = rdb->GetTransactionByName(name);
    if (trx == nullptr) continue;
    rdb_xid_from_string(name, &(txn_list[count].id));

    txn_list[count].mod_tables = new (mem_root) List<st_handler_tablename>();
    if (!txn_list[count].mod_tables) break;
    if (txn_list[count].id.get_my_xid() == 0 &&
        rdb_xa_recovered_tables(name, trx, txn_list[count].mod_tables,
                                mem_root)) {
      // Still return the transaction, so that recovery keeps it prepared
      // and locks its rows, but without all its metadata locks.
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Could not get the tables of a prepared XA "
                      "transaction: they are not locked against DDL");
    }

    count++;
  }
  if (count < len) {
    // The pass is over; the next call starts a new one.
    rdb_xa_recover_active = false;
    rdb_xa_recover_names.clear();
  }
  return count;
}

static int rocksdb_commit(handlerton *const hton, THD *const thd,
                          bool commit_tx) {
  DBUG_ENTER_FUNC();

  assert(hton != nullptr);
  assert(thd != nullptr);
  assert(commit_latency_stats != nullptr);

  auto clock = rocksdb::Env::Default()->GetSystemClock().get();
  rocksdb::StopWatchNano timer(clock, true);

  /* note: h->external_lock(F_UNLCK) is called after this function is called) */
  Rdb_transaction *tx = get_tx_from_thd(thd);

  /* this will trigger saving of perf_context information */
  Rdb_perf_context_guard guard(tx, rocksdb_perf_context_level(thd));

  if (tx != nullptr) {
    if (commit_tx || is_autocommit(*thd)) {
      /*
        We get here
         - For a COMMIT statement that finishes a multi-statement transaction
         - For a statement that has its own transaction
      */
      if (tx->commit()) {
        DBUG_RETURN(HA_ERR_ROCKSDB_COMMIT_FAILED);
      }
    } else {
      /*
        We get here when committing a statement within a transaction.
      */
      tx->make_stmt_savepoint_permanent();
    }

    if (my_core::thd_tx_isolation(thd) <= ISO_READ_COMMITTED) {
      // For READ_COMMITTED, we release any existing snapshot so that we will
      // see any changes that occurred since the last statement.
      tx->release_snapshot();
    }
  }

  // `Add()` is implemented in a thread-safe manner.
  commit_latency_stats->Add(timer.ElapsedNanos() / 1000);

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static int rocksdb_rollback(handlerton *const hton, THD *const thd,
                            bool rollback_tx) {
  Rdb_transaction *tx = get_tx_from_thd(thd);
  Rdb_perf_context_guard guard(tx, rocksdb_perf_context_level(thd));

  if (tx != nullptr) {
    if (rollback_tx) {
      /*
        We get here, when
        - ROLLBACK statement is issued.

        Discard the changes made by the transaction
      */
      tx->rollback();
    } else {
      /*
        We get here when
        - a statement with AUTOCOMMIT=1 is being rolled back (because of some
          error)
        - a statement inside a transaction is rolled back
      */

      tx->rollback_stmt();
      if (is_autocommit(*thd)) tx->rollback();
    }

    if (my_core::thd_tx_isolation(thd) <= ISO_READ_COMMITTED) {
      // For READ_COMMITTED, we release any existing snapshot so that we will
      // see any changes that occurred since the last statement.
      tx->release_snapshot();
    }
  }
  return HA_EXIT_SUCCESS;
}

static bool print_stats(THD *const thd, std::string const &type,
                        std::string const &name, std::string const &status,
                        stat_print_fn *stat_print) {
  return stat_print(thd, type.c_str(), type.size(), name.c_str(), name.size(),
                    status.c_str(), status.size());
}

static std::string MY_ATTRIBUTE((format(printf, 1, 2)))
    format_string(const char *const format, ...) {
  std::string res;
  va_list args;
  va_list args_copy;
  char static_buff[256];

  assert(format != nullptr);

  va_start(args, format);
  va_copy(args_copy, args);

  // Calculate how much space we will need
  int len = vsnprintf(nullptr, 0, format, args);
  va_end(args);

  if (len < 0) {
    res = std::string("<format error>");
  } else if (len == 0) {
    // Shortcut for an empty string
    res = std::string("");
  } else {
    // For short enough output use a static buffer
    char *buff = static_buff;
    std::unique_ptr<char[]> dynamic_buff = nullptr;

    len++;  // Add one for null terminator

    // for longer output use an allocated buffer
    if (static_cast<uint>(len) > sizeof(static_buff)) {
      dynamic_buff.reset(new char[len]);
      buff = dynamic_buff.get();
    }

    // Now re-do the vsnprintf with the buffer which is now large enough
    (void)vsnprintf(buff, len, format, args_copy);

    // Convert to a std::string.  Note we could have created a std::string
    // large enough and then converted the buffer to a 'char*' and created
    // the output in place.  This would probably work but feels like a hack.
    // Since this isn't code that needs to be super-performant we are going
    // with this 'safer' method.
    res = std::string(buff);
  }

  va_end(args_copy);

  return res;
}

class Rdb_snapshot_status : public Rdb_tx_list_walker {
 private:
  std::string m_data;

  static std::string current_timestamp(void) {
    static const char *const format = "%d-%02d-%02d %02d:%02d:%02d";
    time_t currtime;
    struct tm currtm;

    time(&currtime);

    localtime_r(&currtime, &currtm);

    return format_string(format, currtm.tm_year + 1900, currtm.tm_mon + 1,
                         currtm.tm_mday, currtm.tm_hour, currtm.tm_min,
                         currtm.tm_sec);
  }

  static std::string get_header(void) {
    return "\n============================================================\n" +
           current_timestamp() +
           " ROCKSDB TRANSACTION MONITOR OUTPUT\n"
           "============================================================\n"
           "---------\n"
           "SNAPSHOTS\n"
           "---------\n"
           "LIST OF SNAPSHOTS FOR EACH SESSION:\n";
  }

  static std::string get_footer(void) {
    return "-----------------------------------------\n"
           "END OF ROCKSDB TRANSACTION MONITOR OUTPUT\n"
           "=========================================\n";
  }

  static Rdb_deadlock_info::Rdb_dl_trx_info get_dl_txn_info(
      const rocksdb::DeadlockInfo &txn, const GL_INDEX_ID &gl_index_id) {
    Rdb_deadlock_info::Rdb_dl_trx_info txn_data;

    txn_data.trx_id = txn.m_txn_id;

    txn_data.table_name = ddl_manager.safe_get_table_name(gl_index_id);
    if (txn_data.table_name.empty()) {
      txn_data.table_name =
          "NOT FOUND; INDEX_ID: " + std::to_string(gl_index_id.index_id);
    }

    const auto &kd = ddl_manager.safe_find(gl_index_id);
    txn_data.index_name =
        (kd) ? kd->get_name()
             : "NOT FOUND; INDEX_ID: " + std::to_string(gl_index_id.index_id);

    std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
        cf_manager.get_cf(txn.m_cf_id);

    // Retrieve CF name from CF handle object, and it is safe if the CF is
    // removed from cf_manager at this point.
    txn_data.cf_name = (cfh)
                           ? cfh->GetName()
                           : "NOT FOUND; CF_ID: " + std::to_string(txn.m_cf_id);

    txn_data.waiting_key =
        rdb_hexdump(txn.m_waiting_key.data(), txn.m_waiting_key.length(), 0);

    txn_data.exclusive_lock = txn.m_exclusive;

    return txn_data;
  }

  static Rdb_deadlock_info get_dl_path_trx_info(
      const rocksdb::DeadlockPath &path_entry) {
    Rdb_deadlock_info deadlock_info;
    deadlock_info.path.reserve(path_entry.path.size());

    for (const auto &txn : path_entry.path) {
      const GL_INDEX_ID gl_index_id = {
          txn.m_cf_id, rdb_netbuf_to_uint32(reinterpret_cast<const uchar *>(
                           txn.m_waiting_key.c_str()))};
      deadlock_info.path.push_back(get_dl_txn_info(txn, gl_index_id));
    }
    assert_IFF(path_entry.limit_exceeded, path_entry.path.empty());
    /* print the first txn in the path to display the full deadlock cycle */
    if (!path_entry.path.empty() && !path_entry.limit_exceeded) {
      const auto &deadlocking_txn = *(path_entry.path.end() - 1);
      deadlock_info.victim_trx_id = deadlocking_txn.m_txn_id;
      deadlock_info.deadlock_time = path_entry.deadlock_time;
    }
    return deadlock_info;
  }

 public:
  Rdb_snapshot_status() : m_data(get_header()) {}

  std::string getResult() { return m_data + get_footer(); }

  /* Implement Rdb_transaction interface */
  /* Create one row in the snapshot status table */
  void process_tran(const Rdb_transaction *const tx) override {
    assert(tx != nullptr);

    const auto earliest_snapshot_timestamp = tx->get_earliest_snapshot_ts();
    if (earliest_snapshot_timestamp != 0) {
      int64_t curr_time;
      rdb->GetEnv()->GetCurrentTime(&curr_time);
      const auto earliest_snapshot_age =
          curr_time - earliest_snapshot_timestamp;

      const auto snapshot_ts = tx->get_snapshot_ts();
      if (snapshot_ts == 0) {
        // The transaction had a snapshot, but does not have one at the moment
        m_data += format_string("---NO ACTIVE SNAPSHOT\n");
      } else {
        m_data += format_string("---SNAPSHOT, ACTIVE %" PRId64 " sec\n",
                                curr_time - snapshot_ts);
      }

      THD *thd = tx->get_thd();
      char buffer[1024];
      thd_security_context(thd, buffer, sizeof buffer, 0);
      m_data += format_string(
          "%s\n"
          "earliest snapshot created %" PRId64
          " sec ago\n"
          "lock count %llu, write count %llu\n"
          "insert count %llu, update count %llu, delete count %llu\n",
          buffer, earliest_snapshot_age, tx->get_row_lock_count(),
          tx->get_write_count(), tx->get_insert_count(), tx->get_update_count(),
          tx->get_delete_count());
    } else {
      m_data += format_string("---NO ACTIVE SNAPSHOT\n");

      THD *thd = tx->get_thd();
      char buffer[1024];
      thd_security_context(thd, buffer, sizeof buffer, 0);
      m_data += format_string(
          "%s\n"
          "earliest snapshot never created\n"
          "lock count %llu, write count %llu\n"
          "insert count %llu, update count %llu, delete count %llu\n",
          buffer, tx->get_row_lock_count(), tx->get_write_count(),
          tx->get_insert_count(), tx->get_update_count(),
          tx->get_delete_count());
    }
  }

  void populate_deadlock_buffer() {
    const auto &dlock_buffer = rdb->GetDeadlockInfoBuffer();
    m_data += "----------LATEST DETECTED DEADLOCKS----------\n";

    for (const auto &path_entry : dlock_buffer) {
      std::string path_data;
      if (path_entry.limit_exceeded) {
        path_data += "\n-------DEADLOCK EXCEEDED MAX DEPTH-------\n";
      } else {
        path_data +=
            "\n*** DEADLOCK PATH\n"
            "=========================================\n";
        const auto dl_info = get_dl_path_trx_info(path_entry);
        const auto deadlock_time = dl_info.deadlock_time;
        for (auto it = dl_info.path.begin(); it != dl_info.path.end(); it++) {
          const auto &trx_info = *it;
          path_data += format_string(
              "TIMESTAMP: %" PRId64
              "\n"
              "TRANSACTION ID: %llu\n"
              "COLUMN FAMILY NAME: %s\n"
              "WAITING KEY: %s\n"
              "LOCK TYPE: %s\n"
              "INDEX NAME: %s\n"
              "TABLE NAME: %s\n",
              deadlock_time, trx_info.trx_id, trx_info.cf_name.c_str(),
              trx_info.waiting_key.c_str(),
              trx_info.exclusive_lock ? "EXCLUSIVE" : "SHARED",
              trx_info.index_name.c_str(), trx_info.table_name.c_str());
          if (it != dl_info.path.end() - 1) {
            path_data += "---------------WAITING FOR---------------\n";
          }
        }
        path_data += format_string(
            "\n--------TRANSACTION ID: %llu GOT DEADLOCK---------\n",
            dl_info.victim_trx_id);
      }
      m_data += path_data;
    }
  }

  // Only reads the RocksDB deadlock buffer, no transaction-list walk needed
  static std::vector<Rdb_deadlock_info> get_deadlock_info() {
    std::vector<Rdb_deadlock_info> deadlock_info;
    const auto &dlock_buffer = rdb->GetDeadlockInfoBuffer();
    for (const auto &path_entry : dlock_buffer) {
      if (!path_entry.limit_exceeded) {
        deadlock_info.push_back(get_dl_path_trx_info(path_entry));
      }
    }
    return deadlock_info;
  }
};

/**
 * @brief
 * walks through all non-replication transactions and copies
 * out relevant information for information_schema.rocksdb_trx
 */
class Rdb_trx_info_aggregator : public Rdb_tx_list_walker {
 private:
  std::vector<Rdb_trx_info> *m_trx_info;

 public:
  explicit Rdb_trx_info_aggregator(std::vector<Rdb_trx_info> *const trx_info)
      : m_trx_info(trx_info) {}

  void process_tran(const Rdb_transaction *const tx) override {
    static const std::map<int, std::string> state_map = {
        {rocksdb::Transaction::STARTED, "STARTED"},
        {rocksdb::Transaction::AWAITING_PREPARE, "AWAITING_PREPARE"},
        {rocksdb::Transaction::PREPARED, "PREPARED"},
        {rocksdb::Transaction::AWAITING_COMMIT, "AWAITING_COMMIT"},
        {rocksdb::Transaction::COMMITED, "COMMITED"},
        {rocksdb::Transaction::AWAITING_ROLLBACK, "AWAITING_ROLLBACK"},
        {rocksdb::Transaction::ROLLEDBACK, "ROLLEDBACK"},
    };
    static const size_t trx_query_max_len = 1024;  // length stolen from InnoDB

    assert(tx != nullptr);

    THD *const thd = tx->get_thd();
    const my_thread_id thread_id = thd->thread_id();

    if (tx->is_writebatch_trx()) {
      const auto wb_impl = static_cast<const Rdb_writebatch_impl *>(tx);
      assert(wb_impl);
      m_trx_info->push_back(
          {"",                            /* name */
           0,                             /* trx_id */
           wb_impl->get_write_count(), 0, /* lock_count */
           0,                             /* timeout_sec */
           "",                            /* state */
           "",                            /* waiting_key */
           0,                             /* waiting_cf_id */
           1,                             /*is_replication */
           1,                             /* skip_trx_api */
           wb_impl->is_tx_read_only(), 0, /* deadlock detection */
           wb_impl->num_ongoing_bulk_load(), thread_id, "" /* query string */});
    } else {
      std::string query_str;
      query_str.resize(trx_query_max_len + 1);
      size_t query_len =
          thd_query_safe(thd, query_str.data(), trx_query_max_len);
      query_str.resize(query_len);
      const auto is_replication = (thd->rli_slave != nullptr);

      const auto tx_impl = static_cast<const Rdb_transaction_impl *>(tx);

      DEBUG_SYNC(current_thd, "myrocks_in_rocksdb_trx_before_trx");

      const rocksdb::Transaction *rdb_trx = tx_impl->get_and_lock_rdb_trx();

      if (rdb_trx == nullptr) {
        tx_impl->unlock_rdb_trx();
        return;
      }

      const auto state_it = state_map.find(rdb_trx->GetState());
      assert(state_it != state_map.end());
      uint32_t waiting_cf_id;
      std::string waiting_key;
      rdb_trx->GetWaitingTxns(&waiting_cf_id, &waiting_key);

      m_trx_info->push_back(
          {rdb_trx->GetName(), rdb_trx->GetID(), tx_impl->get_write_count(),
           tx_impl->get_row_lock_count(), tx_impl->get_timeout_sec(),
           state_it->second, waiting_key, waiting_cf_id, is_replication,
           0, /* skip_trx_api */
           tx_impl->is_tx_read_only(), rdb_trx->IsDeadlockDetect(),
           tx_impl->num_ongoing_bulk_load(), thread_id, query_str});
      tx_impl->unlock_rdb_trx();
    }
  }
};

/*
  returns a vector of info for all non-replication threads
  for use by information_schema.rocksdb_trx
*/
std::vector<Rdb_trx_info> rdb_get_all_trx_info() {
  std::vector<Rdb_trx_info> trx_info;
  Rdb_trx_info_aggregator trx_info_agg(&trx_info);
  Rdb_transaction_list::for_each(trx_info_agg);
  return trx_info;
}

/*
  returns a vector of info of recent deadlocks
  for use by information_schema.rocksdb_deadlock
*/
std::vector<Rdb_deadlock_info> rdb_get_deadlock_info() {
  return Rdb_snapshot_status::get_deadlock_info();
}

/* Generate the output of SHOW ENGINE ROCKSDB TRANSACTION STATUS */
static bool rocksdb_show_snapshot_status(THD *const thd,
                                         stat_print_fn *const stat_print) {
  Rdb_snapshot_status showStatus;

  Rdb_transaction_list::for_each(showStatus);
  showStatus.populate_deadlock_buffer();

  /* Send the result data back to MySQL */
  return print_stats(thd, "rocksdb", "", showStatus.getResult(), stat_print);
}

/*
  This is called for SHOW ENGINE ROCKSDB STATUS | LOGS | etc.

  For now, produce info about live files (which gives an imprecise idea about
  what column families are there).
*/
static bool rocksdb_show_status(handlerton *const hton, THD *const thd,
                                stat_print_fn *const stat_print,
                                enum ha_stat_type stat_type) {
  assert(hton != nullptr);
  assert(thd != nullptr);
  assert(stat_print != nullptr);

  bool res = false;
  char buf[100] = {'\0'};

  if (stat_type == HA_ENGINE_STATUS) {
    assert(rdb != nullptr);

    std::string str;

    /* Global DB Statistics */
    if (rocksdb_stats) {
      str = rocksdb_stats->ToString();

      // Use the same format as internal RocksDB statistics entries to make
      // sure that output will look unified.
      assert(commit_latency_stats != nullptr);

      snprintf(buf, sizeof(buf),
               "rocksdb.commit_latency statistics "
               "Percentiles :=> 50 : %.2f 95 : %.2f "
               "99 : %.2f 100 : %.2f\n",
               commit_latency_stats->Percentile(50),
               commit_latency_stats->Percentile(95),
               commit_latency_stats->Percentile(99),
               commit_latency_stats->Percentile(100));
      str.append(buf);

      uint64_t v = 0;

      // Retrieve additional stalling related numbers from RocksDB and append
      // them to the buffer meant for displaying detailed statistics. The intent
      // here is to avoid adding another row to the query output because of
      // just two numbers.
      //
      // NB! We're replacing hyphens with underscores in output to better match
      // the existing naming convention.
      if (rdb->GetIntProperty("rocksdb.is-write-stopped", &v)) {
        snprintf(buf, sizeof(buf),
                 "rocksdb.is_write_stopped COUNT : %" PRIu64 "\n", v);
        str.append(buf);
      }

      if (rdb->GetIntProperty("rocksdb.actual-delayed-write-rate", &v)) {
        snprintf(buf, sizeof(buf),
                 "rocksdb.actual_delayed_write_rate "
                 "COUNT : %" PRIu64 "\n",
                 v);
        str.append(buf);
      }

      res |= print_stats(thd, "STATISTICS", "rocksdb", str, stat_print);
    }

    /* Per DB stats */
    if (rdb->GetProperty("rocksdb.dbstats", &str)) {
      res |= print_stats(thd, "DBSTATS", "rocksdb", str, stat_print);
    }

    /* Per column family stats */
    for (const auto &cf_name : cf_manager.get_cf_names()) {
      std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
          cf_manager.get_cf(cf_name);
      if (!cfh) {
        continue;
      }

      // Retrieve information from CF handle object.
      // Even if the CF is removed from CF_manager, the handle object
      // is valid.
      if (!rdb->GetProperty(cfh.get(), "rocksdb.cfstats", &str)) {
        continue;
      }

      res |= print_stats(thd, "CF_COMPACTION", cf_name, str, stat_print);
    }

    /* Memory Statistics */
    std::vector<rocksdb::DB *> dbs;
    std::unordered_set<const rocksdb::Cache *> cache_set;
    size_t internal_cache_count = 0;
    size_t kDefaultInternalCacheSize = 8 * 1024 * 1024;

    dbs.push_back(rdb);
    cache_set.insert(rocksdb_tbl_options->block_cache.get());

    for (const auto &cf_handle : cf_manager.get_all_cf()) {
      // It is safe if the CF handle is removed from cf_manager
      // at this point.
      rocksdb::ColumnFamilyDescriptor cf_desc;
      cf_handle->GetDescriptor(&cf_desc);
      auto *const table_factory = cf_desc.options.table_factory.get();

      if (table_factory != nullptr) {
        std::string tf_name = table_factory->Name();

        if (tf_name.find("BlockBasedTable") != std::string::npos) {
          const auto bbt_opt =
              table_factory->GetOptions<rocksdb::BlockBasedTableOptions>();

          if (bbt_opt != nullptr) {
            if (bbt_opt->block_cache.get() != nullptr) {
              cache_set.insert(bbt_opt->block_cache.get());
            } else {
              internal_cache_count++;
            }
          }
        }
      }
    }

    std::map<rocksdb::MemoryUtil::UsageType, uint64_t> temp_usage_by_type;
    str.clear();
    rocksdb::MemoryUtil::GetApproximateMemoryUsageByType(dbs, cache_set,
                                                         &temp_usage_by_type);

    snprintf(buf, sizeof(buf), "\nMemTable Total: %" PRIu64,
             temp_usage_by_type[rocksdb::MemoryUtil::kMemTableTotal]);
    str.append(buf);
    snprintf(buf, sizeof(buf), "\nMemTable Unflushed: %" PRIu64,
             temp_usage_by_type[rocksdb::MemoryUtil::kMemTableUnFlushed]);
    str.append(buf);
    snprintf(buf, sizeof(buf), "\nTable Readers Total: %" PRIu64,
             temp_usage_by_type[rocksdb::MemoryUtil::kTableReadersTotal]);
    str.append(buf);
    snprintf(buf, sizeof(buf), "\nCache Total: %" PRIu64,
             temp_usage_by_type[rocksdb::MemoryUtil::kCacheTotal]);
    str.append(buf);
    snprintf(buf, sizeof(buf), "\nDefault Cache Capacity: %" PRIu64,
             internal_cache_count *
                 static_cast<uint64_t>(kDefaultInternalCacheSize));
    str.append(buf);
    res |= print_stats(thd, "MEMORY_STATS", "rocksdb", str, stat_print);

    /* Show the background thread status */
    std::vector<rocksdb::ThreadStatus> thread_list;
    rocksdb::Status s = rdb->GetEnv()->GetThreadList(&thread_list);

    // GetThreadList() may return Status::NotSupported when
    // ROCKSDB_USING_THREAD_STATUS is not defined
    if (!s.ok() && !s.IsNotSupported()) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Returned error (%s) from GetThreadList.\n",
                      s.ToString().c_str());
      res |= true;
    } else {
      /* For each background thread retrieved, print out its information */
      for (auto &it : thread_list) {
        /* Only look at background threads. Ignore user threads, if any. */
        if (it.thread_type > rocksdb::ThreadStatus::LOW_PRIORITY) {
          continue;
        }

        str = "\nthread_type: " + it.GetThreadTypeName(it.thread_type) +
              "\ncf_name: " + it.cf_name +
              "\noperation_type: " + it.GetOperationName(it.operation_type) +
              "\noperation_stage: " +
              it.GetOperationStageName(it.operation_stage) +
              "\nelapsed_time_ms: " + it.MicrosToString(it.op_elapsed_micros);

        for (auto &it_props : it.InterpretOperationProperties(
                 it.operation_type, it.op_properties)) {
          str += "\n" + it_props.first + ": " + std::to_string(it_props.second);
        }

        str += "\nstate_type: " + it.GetStateName(it.state_type);

        res |= print_stats(thd, "BG_THREADS", std::to_string(it.thread_id), str,
                           stat_print);
      }
    }
  } else if (stat_type == HA_ENGINE_TRX) {
    /* Handle the SHOW ENGINE ROCKSDB TRANSACTION STATUS command */
    res |= rocksdb_show_snapshot_status(thd, stat_print);
  }

  if (res) {
    my_error(ER_UNKNOWN_ERROR, MYF(0), "SHOW ENGINE");
  }
  return res;
}

/*
  Implements Log_resource lock.

  returns false on success
*/
static bool rocksdb_lock_hton_log(handlerton *const /* unused */) {
  assert(rdb != nullptr);
  return !rdb->LockWAL().ok();
}

/*
  Implements Log_resource unlock.

  returns false on success
*/
static bool rocksdb_unlock_hton_log(handlerton *const /* unused */) {
  assert(rdb != nullptr);
  return !rdb->UnlockWAL().ok();
}

/*
  Implements Log_resource collect_info.

  Produces JSON object with following structure:

  "RocksDB": {
    "wal_files": [
      { "log_number": N, "path_name": "...", "file_size_bytes": K },
      ...
    ]
  }

  returns JSON dom to receive the log info
*/
static bool rocksdb_collect_hton_log_info(handlerton *const /* unused */,
                                          Json_dom *json) {
  bool ret_val = false;
  rocksdb::VectorLogPtr live_wal_files;
  const auto s = rdb->GetSortedWalFiles(live_wal_files);

  if (!s.ok()) {
    return true;
  }

  Json_object *json_engines = static_cast<Json_object *>(json);
  Json_object json_rocksdb;
  Json_array json_wal_files;

  size_t index = 0;
  for (const auto &wal : live_wal_files) {
    if (wal->Type() != rocksdb::WalFileType::kAliveLogFile) continue;
    Json_uint json_log_number(wal->LogNumber());
    Json_string json_path_name(wal->PathName());
    Json_uint json_size_file_bytes(wal->SizeFileBytes());

    Json_object json_wal;
    ret_val = json_wal.add_clone("log_number", &json_log_number);
    if (!ret_val) json_wal.add_clone("path_name", &json_path_name);
    if (!ret_val) json_wal.add_clone("size_file_bytes", &json_size_file_bytes);
    if (!ret_val) json_wal_files.insert_clone(index, &json_wal);
    if (ret_val) break;
    ++index;
  }

  if (!ret_val) ret_val = json_rocksdb.add_clone("wal_files", &json_wal_files);

  if (!ret_val) ret_val = json_engines->add_clone("RocksDB", &json_rocksdb);

  return ret_val;
}

static inline void rocksdb_register_tx(handlerton *const hton, THD *const thd,
                                       Rdb_transaction *const tx) {
  assert(tx != nullptr);

  trans_register_ha(thd, false, rocksdb_hton, nullptr);
  if (rocksdb_write_policy == rocksdb::TxnDBWritePolicy::WRITE_UNPREPARED) {
    // Some internal operations will call trans_register_ha, but they do not
    // go through 2pc. In this case, the xid is set with query_id == 0, which
    // means that rocksdb will receive transactions with duplicate names.
    //
    // Skip setting name in these cases.
    if (thd->query_id != 0) {
      tx->set_name();
    }
  }
  if (!is_autocommit(*thd)) {
    tx->start_stmt();
    trans_register_ha(thd, true, rocksdb_hton, nullptr);
  }
}

/*
    Supporting START TRANSACTION WITH CONSISTENT SNAPSHOT

    - START TRANSACTION WITH CONSISTENT SNAPSHOT
    takes both InnoDB and RocksDB snapshots, and both InnoDB and RocksDB
    participate in transaction. When executing COMMIT, both InnoDB and
    RocksDB modifications are committed. Remember that XA is not supported yet,
    so mixing engines is not recommended anyway.
*/
static int rocksdb_start_tx_and_assign_read_view(
    handlerton *const hton, /*!< in: RocksDB handlerton */
    THD *const thd)         /*!< in: MySQL thread handle of the
                            user for whom the transaction should
                            be committed */
{
  ulong const tx_isolation = my_core::thd_tx_isolation(thd);

  Rdb_transaction *tx = get_or_create_tx(thd);
  Rdb_perf_context_guard guard(tx, rocksdb_perf_context_level(thd));

  assert(!tx->has_snapshot());
  tx->set_tx_read_only(true);
  rocksdb_register_tx(hton, thd, tx);

  if (tx_isolation == ISO_REPEATABLE_READ) {
    tx->acquire_snapshot(true);
  } else {
    push_warning_printf(thd, Sql_condition::SL_WARNING, HA_ERR_UNSUPPORTED,
                        "RocksDB: Only REPEATABLE READ isolation level is "
                        "supported for START TRANSACTION WITH CONSISTENT "
                        "SNAPSHOT in RocksDB Storage Engine. Snapshot has not "
                        "been taken.");
  }
  return HA_EXIT_SUCCESS;
}

/* Dummy SAVEPOINT support. This is needed for long running transactions
 * like mysqldump (https://bugs.mysql.com/bug.php?id=71017).
 * Current SAVEPOINT does not correctly handle ROLLBACK and does not return
 * errors. This needs to be addressed in future versions (Issue#96).
 */
static int rocksdb_savepoint(handlerton *const hton, THD *const thd,
                             void *const savepoint) {
  return HA_EXIT_SUCCESS;
}

static int rocksdb_rollback_to_savepoint(handlerton *const hton, THD *const thd,
                                         void *const savepoint) {
  Rdb_transaction *tx = get_tx_from_thd(thd);
  return tx->rollback_to_savepoint(savepoint);
}

static bool rocksdb_rollback_to_savepoint_can_release_mdl(
    handlerton *const hton, THD *const thd) {
  return true;
}

static void rocksdb_get_stats(ha_statistics *stats, Rdb_tbl_def *tbl_def) {
  stats->records = 0;
  stats->index_file_length = 0ul;
  stats->data_file_length = 0ul;
  stats->mean_rec_length = 0;

  for (uint i = 0; i < tbl_def->m_key_count; i++) {
    const auto &key_def = tbl_def->m_key_descr_arr[i];
    if (key_def->is_primary_key()) {
      stats->data_file_length = key_def->m_stats.m_actual_disk_size;
      stats->records = key_def->m_stats.m_rows;
    } else {
      stats->index_file_length += key_def->m_stats.m_actual_disk_size;
    }
  }
}

/*
  This is called for INFORMATION_SCHEMA.TABLES
*/
static bool rocksdb_get_table_statistics(
    const char *db_name, const char *table_name,
    dd::Object_id /*se_private_id*/,
    const dd::Properties & /*ts_se_private_data*/,
    const dd::Properties & /*tbl_se_private_data*/, uint /*stat_flags*/,
    ha_statistics *stats) {
  /* 2 * NAME_CHAR_LEN is for dbname and tablename, 5 assumes max bytes
  for charset, + 2 is for path separator and +1 is for NULL. */
  char buf[2 * NAME_CHAR_LEN * 5 + 2 + 1];
  bool truncated;
  build_table_filename(buf, sizeof(buf), db_name, table_name, nullptr, 0,
                       &truncated);
  std::string norm_name;
  if (truncated || rdb_normalize_tablename(buf, &norm_name)) {
    assert(false);
    return true;  // (HA_ERR_TOO_LONG_PATH);
  }

  // We are called from within metadata lock MDL_EXPLICIT, so it should be
  // safe to access Rdb_tbl_def here
  auto tbl_def = ddl_manager.find(norm_name);
  if (!tbl_def) {
    // Table is missing due to a possible race condition
    my_error(HA_ERR_NO_SUCH_TABLE, MYF(0), "Table is missing");
    return true;
  }

  int ret = ha_rocksdb::update_stats(stats, tbl_def);
  if (ret != HA_EXIT_SUCCESS) {
    my_error(ER_INTERNAL_ERROR, MYF(0), "Failed to update table stats");
    return true;
  }

  return false;
}

static rocksdb::Status check_rocksdb_options_compatibility(
    const char *const dbpath, const rocksdb::Options &main_opts,
    const std::vector<rocksdb::ColumnFamilyDescriptor> &cf_descr) {
  assert(rocksdb_datadir != nullptr);

  rocksdb::DBOptions loaded_db_opt;
  std::vector<rocksdb::ColumnFamilyDescriptor> loaded_cf_descs;
  rocksdb::ConfigOptions config_options;
  config_options.ignore_unknown_options = rocksdb_ignore_unknown_options;
  config_options.input_strings_escaped = true;
  config_options.env = main_opts.env;
  rocksdb::Status status = LoadLatestOptions(config_options, dbpath,
                                             &loaded_db_opt, &loaded_cf_descs);

  // If we're starting from scratch and there are no options saved yet then this
  // is a valid case. Therefore we can't compare the current set of options to
  // anything.
  if (status.IsNotFound()) {
    return rocksdb::Status::OK();
  }

  if (!status.ok()) {
    return status;
  }

  if (loaded_cf_descs.size() != cf_descr.size()) {
    return rocksdb::Status::NotSupported(
        "Mismatched size of column family "
        "descriptors.");
  }

  // Please see RocksDB documentation for more context about why we need to set
  // user-defined functions and pointer-typed options manually.
  for (size_t i = 0; i < loaded_cf_descs.size(); i++) {
    loaded_cf_descs[i].options.compaction_filter =
        cf_descr[i].options.compaction_filter;
    loaded_cf_descs[i].options.compaction_filter_factory =
        cf_descr[i].options.compaction_filter_factory;
    loaded_cf_descs[i].options.comparator = cf_descr[i].options.comparator;
    loaded_cf_descs[i].options.memtable_factory =
        cf_descr[i].options.memtable_factory;
    loaded_cf_descs[i].options.merge_operator =
        cf_descr[i].options.merge_operator;
    loaded_cf_descs[i].options.prefix_extractor =
        cf_descr[i].options.prefix_extractor;
    loaded_cf_descs[i].options.table_factory =
        cf_descr[i].options.table_factory;
  }

  // This is the essence of the function - determine if it's safe to open the
  // database or not.
  rocksdb::ConfigOptions config_options_for_check(main_opts);
  config_options_for_check.sanity_level =
      rocksdb::ConfigOptions::kSanityLevelLooselyCompatible;
  config_options_for_check.ignore_unknown_options =
      rocksdb_ignore_unknown_options;
  config_options_for_check.input_strings_escaped = true;
  config_options_for_check.env = main_opts.env;
  status = CheckOptionsCompatibility(config_options_for_check, dbpath,
                                     main_opts, loaded_cf_descs);

  return status;
}

static uint rocksdb_partition_flags() { return (HA_CANNOT_PARTITION_FK); }

bool rdb_has_wsenv() {
#if FB_HAVE_WSENV
  return rocksdb_wsenv_path != nullptr && *rocksdb_wsenv_path;
#else
  return false;
#endif
}

bool rdb_sync_wal_supported() {
#if FB_HAVE_WSENV
  // wsenv doesn't support SyncWAL=true yet
  return !rdb_has_wsenv();
#else
  return true;
#endif
}

/* Clean up tables leftover from truncation */
static void rocksdb_truncation_table_cleanup(void) {
  /* Scan for tables that have the truncation prefix */
  struct Rdb_truncate_tbls : public Rdb_tables_scanner {
   public:
    std::vector<Rdb_tbl_def *> m_tbl_list;
    int add_table(Rdb_tbl_def *tdef) override {
      assert(tdef != nullptr);
      if (tdef->base_tablename().find(TRUNCATE_TABLE_PREFIX) !=
          std::string::npos) {
        m_tbl_list.push_back(tdef);
      }
      return HA_EXIT_SUCCESS;
    }
  } collector;
  ddl_manager.scan_for_tables(&collector);

  /*
    For now, delete any table found. It's possible to rename them back,
    but there's a risk the rename can potentially lead to other inconsistencies.
    Removing the old table (which is being truncated anyway) seems to be the
    safest solution.
  */
  ha_rocksdb table(rocksdb_hton, nullptr);
  for (Rdb_tbl_def *tbl_def : collector.m_tbl_list) {
    LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                    "Removing truncated leftover table %s",
                    tbl_def->full_tablename().c_str());
    table.delete_table(tbl_def);
  }
}

/*
  Whether the table is a MyRocks table, or an ALTER moves it to MyRocks. The
  ALTER notification comes before the table is opened, so look the name up in
  the MyRocks dictionary instead of the data dictionary.
*/
static bool rdb_ddl_affects_rocksdb_table(THD *thd, const ha_ddl_type ddl_type,
                                          const MDL_key *mdl_key) {
  const HA_CREATE_INFO *const create_info = thd->lex->create_info;
  if (ddl_type == ha_ddl_type::HA_ALTER_DDL && create_info != nullptr &&
      (create_info->used_fields & HA_CREATE_USED_ENGINE) &&
      create_info->db_type == rocksdb_hton) {
    return true;
  }

  char db_buf[FN_REFLEN];
  char table_buf[FN_REFLEN];
  tablename_to_filename(mdl_key->db_name(), db_buf, sizeof(db_buf));
  tablename_to_filename(mdl_key->name(), table_buf, sizeof(table_buf));
  return ddl_manager.has_table_or_partition(std::string(db_buf) + "." +
                                            table_buf);
}

static bool rocksdb_notify_ddl(THD *thd, const MDL_key *mdl_key,
                               ulonglong alter_info_flags,
                               const ha_ddl_type ddl_type,
                               ha_notification_type notification_type) {
  assert(ddl_type == ha_ddl_type::HA_ALTER_DDL || ddl_type == HA_DROP_DDL);
  // Always complete on POST: the variable may have been switched on after PRE
  // started this statement's DDL session.
  if (rocksdb_skip_bulk_load_notify_ddl &&
      notification_type == HA_NOTIFY_PRE_EVENT) {
    return false;
  }

  // enable/disable keys is not supported on rocksdb SE (no op),
  // some clients issue these alter statements in a bulk load session.
  // ignore them.
  constexpr auto safe_alters = Alter_info::Alter_info_flag::ALTER_KEYS_ONOFF;
  if (ddl_type == ha_ddl_type::HA_ALTER_DDL &&
      alter_info_flags == safe_alters && thd->lex->alter_info != nullptr &&
      thd->lex->alter_info->requested_algorithm !=
          Alter_info::ALTER_TABLE_ALGORITHM_COPY) {
    return false;
  }

  std::string_view db_name(mdl_key->db_name(), mdl_key->db_name_length());
  std::string_view table_name(mdl_key->name(), mdl_key->name_length());

  auto ha_data = get_ha_data(thd);
  auto bulk_load_ctx = ha_data->get_or_create_bulk_load_ctx(thd);
  if (notification_type == HA_NOTIFY_PRE_EVENT) {
    // DDL of tables of other engines cannot conflict with a bulk load. Don't
    // record it either, or it would push bulk loads out of the history.
    if (!rdb_ddl_affects_rocksdb_table(thd, ddl_type, mdl_key)) {
      return false;
    }
    if (bulk_load_ctx->notify_ddl(db_name, table_name)) {
      push_warning_printf(
          thd, Sql_condition::SL_WARNING, ER_LOCK_REFUSED_BY_ENGINE,
          "Table `%.*s`.`%.*s` has an unfinished MyRocks bulk load. Finish it "
          "with SET rocksdb_bulk_load=0 in the session that loads it.",
          static_cast<int>(db_name.size()), db_name.data(),
          static_cast<int>(table_name.size()), table_name.data());
      return true;
    }
    return false;
  }

  if (notification_type == HA_NOTIFY_POST_EVENT) {
    // for alter, the bulk load session is explicitly
    // completed before reaching here, this call will be a noop.
    // for drop, this call simply completes
    // the dummy bulk load session created in notify_ddl.
    // A failed COPY ALTER reaches here with its session still active.
    bulk_load_ctx->complete_ddl_session(thd->is_error() ? HA_EXIT_FAILURE
                                                        : HA_EXIT_SUCCESS);
    return false;
  }

  // impossible case
  assert(false);
  return false;
}

static bool rocksdb_notify_alter_table(THD *thd, const MDL_key *mdl_key,
                                       ulonglong alter_info_flags,
                                       ha_notification_type notification_type) {
  return rocksdb_notify_ddl(thd, mdl_key, alter_info_flags,
                            ha_ddl_type::HA_ALTER_DDL, notification_type);
}

static bool rocksdb_notify_drop_table(THD *thd, const MDL_key *mdl_key,
                                      ha_notification_type notification_type) {
  return rocksdb_notify_ddl(thd, mdl_key, /*alter_info_flags*/ 0,
                            ha_ddl_type::HA_DROP_DDL, notification_type);
}

// These notifications run with exclusive MDL on the affected names. New
// writers cannot enter, but existing bulk loaders may have released their MDL
// while retaining SST files. Reject DDL until those files are finalized.
// Do not start another DDL session here: RENAME also runs inside COPY ALTER,
// whose existing DDL session must stay active until its outer notification.
static bool rocksdb_notify_truncate_table(
    THD *, const MDL_key *mdl_key, ha_notification_type notification_type) {
  return !rocksdb_skip_bulk_load_notify_ddl &&
         notification_type == HA_NOTIFY_PRE_EVENT &&
         rdb_is_table_bulk_loading(
             {mdl_key->db_name(), mdl_key->db_name_length()},
             {mdl_key->name(), mdl_key->name_length()});
}

static bool rocksdb_notify_rename_table(THD *, const MDL_key *,
                                        ha_notification_type notification_type,
                                        const char *old_db,
                                        const char *old_table,
                                        const char *new_db,
                                        const char *new_table) {
  // The MDL key passed by SQL may belong to the first table in a multi-table
  // RENAME. Use the actual source and destination for each rename step.
  return !rocksdb_skip_bulk_load_notify_ddl &&
         notification_type == HA_NOTIFY_PRE_EVENT &&
         (rdb_is_table_bulk_loading(old_db, old_table) ||
          rdb_is_table_bulk_loading(new_db, new_table));
}

/*
  Storage Engine initialization function, invoked when plugin is loaded.
*/

static int rocksdb_init_internal(void *const p) {
  DBUG_ENTER_FUNC();

  // Validate the assumption about the size of ROCKSDB_SIZEOF_HIDDEN_PK_COLUMN.
  static_assert(sizeof(longlong) == 8, "Assuming that longlong is 8 bytes.");

  // Lock the handlertons initialized status flag for writing
  Rdb_hton_init_state::Scoped_lock state_lock(*rdb_get_hton_init_state(), true);
  SHIP_ASSERT(!rdb_get_hton_init_state()->initialized());

#ifdef MYSQL_DYNAMIC_PLUGIN
  // Initialize error logging service.
  if (init_logging_service_for_plugin(&reg_srv, &log_bi, &log_bs)) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }
#endif

  if (THDVAR(nullptr, write_disable_wal) &&
      rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Invalid argument: Sync writes "
                    "(rocksdb_flush_log_at_trx_commit == 1) has to enable WAL");
    DBUG_RETURN(1);
  }

#ifdef FB_HAVE_WSENV
  // Initialize WSEnv with rocksdb_ws_env_path
  if (rdb_has_wsenv()) {
    LogPluginErrMsg(
        INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
        "RocksDB: Initializing WSEnvironment: rocksdb_wsenv_path = %s",
        rocksdb_wsenv_path);

    RegisterCustomObjectsSimple();
    rocksdb::Env *ws_env = nullptr;
    auto s = rocksdb::Env::LoadEnv(rocksdb_wsenv_path, &ws_env);
    if (s.ok()) {
      rocksdb_db_options->env = ws_env;
    } else {
      rdb_log_status_error(s, "Can't initialize WSEnvironment");
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  }
#else
  if (rocksdb_wsenv_path != nullptr && *rocksdb_wsenv_path) {
    // We've turned on WSEnv in the wrong build
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "WSEnvironment not supported. ");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }
#endif

  if (rdb_has_rocksdb_corruption()) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "There was corruption detected in the RocksDB data files. "
                    "Check error log emitted earlier for more details.");
    if (rocksdb_allow_to_start_after_corruption) {
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "Set rocksdb_allow_to_start_after_corruption=0 to "
                      "prevent server from starting when RocksDB data "
                      "corruption is detected.");
    } else {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "The server will exit normally and stop restart "
                      "attempts. Remove %s file from data directory and start "
                      "mysqld manually.",
                      rdb_corruption_marker_file_name().c_str());

#ifndef MYSQL_DYNAMIC_PLUGIN
      // Flush error log to ensure everything is written before exit
      flush_error_log_messages();
#endif
      exit(0);
    }
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_files_corruption",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

#ifndef NDEBUG
  if (rocksdb_debug_unsynced_data_loss) {
    // Power loss simulation for tests: unsynced appends stay in memory.
    rdb_unsynced_loss_fs = std::make_shared<rocksdb::FaultInjectionTestFS>(
        rocksdb_db_options->env->GetFileSystem());
    rdb_unsynced_loss_fs->SetInjectUnsyncedDataLoss(true);
    static auto unsynced_loss_env =
        std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb_db_options->env,
                                                       rdb_unsynced_loss_fs);
    rocksdb_db_options->env = unsynced_loss_env.get();
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "MyRocks: test: unsynced writes are lost on a crash");
  }
#endif

  // Validate the assumption about the size of ROCKSDB_SIZEOF_HIDDEN_PK_COLUMN.
  static_assert(sizeof(longlong) == 8, "Assuming that longlong is 8 bytes.");

  init_rocksdb_psi_keys();

  rocksdb_hton = (handlerton *)p;

  rdb_open_tables.init();
  Ensure_cleanup rdb_open_tables_cleanup([]() { rdb_open_tables.free(); });

#ifdef HAVE_PSI_INTERFACE
  rdb_bg_thread.init(rdb_signal_bg_psi_mutex_key, rdb_signal_bg_psi_cond_key);
  rdb_drop_idx_thread.init(rdb_signal_drop_idx_psi_mutex_key,
                           rdb_signal_drop_idx_psi_cond_key);
  rdb_is_thread.init(rdb_signal_is_psi_mutex_key, rdb_signal_is_psi_cond_key);
  rdb_mc_thread.init(rdb_signal_mc_psi_mutex_key, rdb_signal_mc_psi_cond_key);
#else
  rdb_bg_thread.init();
  rdb_drop_idx_thread.init();
  rdb_is_thread.init();
  rdb_mc_thread.init();
#endif
  rdb_collation_data_mutex.init(rdb_collation_data_mutex_key,
                                MY_MUTEX_INIT_FAST);
  rdb_mem_cmp_space_mutex.init(rdb_mem_cmp_space_mutex_key, MY_MUTEX_INIT_FAST);

  rdb_block_cache_resize_mutex.init(rdb_block_cache_resize_mutex_key,
                                    MY_MUTEX_INIT_FAST);
  rdb_bottom_pri_background_compactions_resize_mutex.init(
      rdb_bottom_pri_background_compactions_resize_mutex_key,
      MY_MUTEX_INIT_FAST);
  rdb_bulk_load_ingest_mutex.init(rdb_bulk_load_ingest_mutex_key,
                                  MY_MUTEX_INIT_FAST);
  Rdb_transaction_list::init();

  DBUG_EXECUTE_IF("rocksdb_init_failure_mutexes_initialized",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  rocksdb_hton->state = SHOW_OPTION_YES;
  rocksdb_hton->create = rocksdb_create_handler;
  rocksdb_hton->close_connection = rocksdb_close_connection;
  rocksdb_hton->prepare = rocksdb_prepare;
  rocksdb_hton->commit_by_xid = rocksdb_commit_by_xid;
  rocksdb_hton->rollback_by_xid = rocksdb_rollback_by_xid;
  rocksdb_hton->replace_native_transaction_in_thd =
      rocksdb_replace_native_transaction_in_thd;
  rocksdb_hton->recover = rocksdb_recover;
  rocksdb_hton->recover_prepared_in_tc = rocksdb_recover_prepared_in_tc;
  rocksdb_hton->set_prepared_in_tc = rocksdb_set_prepared_in_tc;
  rocksdb_hton->set_prepared_in_tc_by_xid = rocksdb_set_prepared_in_tc_by_xid;
  // Lets a test recover XA transactions as an engine without the callback.
  DBUG_EXECUTE_IF("myrocks_no_set_prepared_in_tc_by_xid",
                  rocksdb_hton->set_prepared_in_tc_by_xid = nullptr;);
  rocksdb_hton->commit = rocksdb_commit;
  rocksdb_hton->rollback = rocksdb_rollback;
  rocksdb_hton->db_type = DB_TYPE_ROCKSDB;
  rocksdb_hton->show_status = rocksdb_show_status;
  rocksdb_hton->lock_hton_log = rocksdb_lock_hton_log;
  rocksdb_hton->unlock_hton_log = rocksdb_unlock_hton_log;
  rocksdb_hton->collect_hton_log_info = rocksdb_collect_hton_log_info;
  rocksdb_hton->start_consistent_snapshot =
      rocksdb_start_tx_and_assign_read_view;
  rocksdb_hton->savepoint_set = rocksdb_savepoint;
  rocksdb_hton->savepoint_rollback = rocksdb_rollback_to_savepoint;
  rocksdb_hton->savepoint_rollback_can_release_mdl =
      rocksdb_rollback_to_savepoint_can_release_mdl;
  rocksdb_hton->get_table_statistics = rocksdb_get_table_statistics;
  rocksdb_hton->flush_logs = rocksdb_flush_wal;
  rocksdb_hton->notify_alter_table = rocksdb_notify_alter_table;
  rocksdb_hton->notify_drop_table_ddl = rocksdb_notify_drop_table;
  rocksdb_hton->notify_truncate_table = rocksdb_notify_truncate_table;
  rocksdb_hton->notify_rename_table = rocksdb_notify_rename_table;

  rocksdb_hton->flags = HTON_SUPPORTS_EXTENDED_KEYS | HTON_CAN_RECREATE |
                        HTON_SUPPORTS_ONLINE_BACKUPS;

  rocksdb_hton->partition_flags = rocksdb_partition_flags;

  if (rocksdb_db_options->max_open_files > (long)open_files_limit) {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "rocksdb_max_open_files should not be greater than the "
                    "open_files_limit, effective value of "
                    "rocksdb_max_open_files is being set to open_files_limit / "
                    "2.");
    rocksdb_db_options->max_open_files = open_files_limit / 2;
  } else if (rocksdb_db_options->max_open_files == -2) {
    rocksdb_db_options->max_open_files = open_files_limit / 2;
  }

  // The update callback does not run for a value given at startup.
  if (!rdb_read_free_regex_handler.set_patterns(
          rocksdb_read_free_rpl_tables != nullptr
              ? rocksdb_read_free_rpl_tables
              : DEFAULT_READ_FREE_RPL_TABLES,
          get_regex_flags())) {
    warn_about_bad_patterns(&rdb_read_free_regex_handler,
                            "rocksdb_read_free_rpl_tables");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  rocksdb_stats = rocksdb::CreateDBStatistics();
  rocksdb_stats->set_stats_level(
      static_cast<rocksdb::StatsLevel>(rocksdb_stats_level));
  rocksdb_stats_level = rocksdb_stats->get_stats_level();
  rocksdb_db_options->statistics = rocksdb_stats;

  if (rocksdb_rate_limiter_bytes_per_sec != 0) {
    rocksdb_rate_limiter.reset(
        rocksdb::NewGenericRateLimiter(rocksdb_rate_limiter_bytes_per_sec));
    rocksdb_db_options->rate_limiter = rocksdb_rate_limiter;
  }

  std::shared_ptr<Rdb_logger> myrocks_logger = std::make_shared<Rdb_logger>();
  rocksdb::Status s = rocksdb::CreateLoggerFromOptions(
      rocksdb_datadir, *rocksdb_db_options, &rocksdb_db_options->info_log);
  if (s.ok()) {
    myrocks_logger->SetRocksDBLogger(rocksdb_db_options->info_log);
  }

  rocksdb_db_options->info_log = myrocks_logger;
  myrocks_logger->SetInfoLogLevel(
      static_cast<rocksdb::InfoLogLevel>(rocksdb_info_log_level));
  rocksdb_db_options->wal_dir = rocksdb_wal_dir;

  rocksdb_db_options->wal_recovery_mode =
      static_cast<rocksdb::WALRecoveryMode>(rocksdb_wal_recovery_mode);

  rocksdb_db_options->track_and_verify_wals_in_manifest =
      rocksdb_track_and_verify_wals_in_manifest;

  if (rocksdb_db_options->allow_mmap_reads &&
      rocksdb_db_options->use_direct_reads) {
    // allow_mmap_reads implies !use_direct_reads and RocksDB will not open if
    // mmap_reads and direct_reads are both on.   (NO_LINT_DEBUG)
    LogPluginErrMsg(
        ERROR_LEVEL, ER_LOG_PRINTF_MSG,
        "Can't enable both use_direct_reads and allow_mmap_reads\n");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  // Check whether the filesystem backing rocksdb_datadir allows O_DIRECT
  if (rocksdb_db_options->use_direct_reads ||
      rocksdb_db_options->use_direct_io_for_flush_and_compaction) {
    rocksdb::EnvOptions soptions;
    rocksdb::Status check_status;
    rocksdb::Env *const env = rocksdb_db_options->env;

    std::string fname = format_string("%s/DIRECT_CHECK", rocksdb_datadir);
    if (env->FileExists(fname).ok()) {
      std::unique_ptr<rocksdb::SequentialFile> file;
      soptions.use_direct_reads = true;
      check_status = env->NewSequentialFile(fname, &file, soptions);
    } else {
      std::unique_ptr<rocksdb::WritableFile> file;
      soptions.use_direct_writes = true;
      check_status = env->NewWritableFile(fname, &file, soptions);
      if (file != nullptr) {
        file->Close();
      }
      env->DeleteFile(fname);
    }

    if (!check_status.ok()) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Unable to use direct io in rocksdb-datadir: (%s)",
                      check_status.ToString().c_str());
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_reads",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  if (rocksdb_db_options->allow_mmap_writes &&
      rocksdb_db_options->use_direct_io_for_flush_and_compaction) {
    // See above comment for allow_mmap_reads. (NO_LINT_DEBUG)
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Can't enable both use_direct_io_for_flush_and_compaction "
                    "and allow_mmap_writes\n");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  if (rocksdb_db_options->allow_mmap_writes &&
      rocksdb_flush_log_at_trx_commit != FLUSH_LOG_NEVER) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "rocksdb_flush_log_at_trx_commit needs to be 0 to use "
                    "allow_mmap_writes");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  // sst_file_manager will move deleted rocksdb sst files to trash_dir
  // to be deleted in a background thread.
  rocksdb::Status status;
  std::string trash_dir = std::string(rocksdb_datadir) + "/trash";
  rocksdb_db_options->sst_file_manager.reset(NewSstFileManager(
      rocksdb_db_options->env, myrocks_logger, trash_dir,
      rocksdb_sst_mgr_rate_bytes_per_sec, true /* delete_existing_trash */,
      &status, (double)rocksdb_max_trash_db_ratio_pct / 100));

  if (rocksdb_file_checksums >= file_checksums_type::CHECKSUMS_WRITE_ONLY) {
    rocksdb_db_options->file_checksum_gen_factory =
        rocksdb::GetFileChecksumGenCrc32cFactory();
  }

  std::vector<std::string> cf_names;
  status = rocksdb::DB::ListColumnFamilies(*rocksdb_db_options, rocksdb_datadir,
                                           &cf_names);
  DBUG_EXECUTE_IF("rocksdb_init_failure_list_cf", {
    // Simulate ListColumnFamilies failure
    status = rocksdb::Status::Corruption();
  });
  if (!status.ok()) {
    /*
      When we start on an empty datadir, ListColumnFamilies returns IOError
      with subcode = kPathNotFound.
    */
    if (status.IsPathNotFound()) {
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "Got kPathNotFound when listing column families assuming that "
          "we're creating a new database");
    } else {
      rdb_log_status_error(status, "Error listing column families");
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  } else {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "%ld column families found", cf_names.size());
  }

  std::vector<rocksdb::ColumnFamilyDescriptor> cf_descr;
  std::vector<rocksdb::ColumnFamilyHandle *> cf_handles;

  rocksdb_tbl_options->index_type =
      (rocksdb::BlockBasedTableOptions::IndexType)rocksdb_index_type;

  if (!rocksdb_tbl_options->no_block_cache) {
    std::shared_ptr<rocksdb::MemoryAllocator> memory_allocator;
    if (!rocksdb_cache_dump) {
#ifdef HAVE_JEMALLOC
      size_t block_size = rocksdb_tbl_options->block_size;
      rocksdb::JemallocAllocatorOptions alloc_opt;
      // Limit jemalloc tcache memory usage. The range
      // [block_size/4, block_size] should be enough to cover most of
      // block cache allocation sizes.
      alloc_opt.limit_tcache_size = true;
      alloc_opt.tcache_size_lower_bound = block_size / 4;
      alloc_opt.tcache_size_upper_bound = block_size;
      // MyRocks commonly runs with reduced `tcache_max`, which prevents block
      // allocations from using `tcache`, despite the generous bounds set just
      // above. In this case jemalloc arena contention can be a bottleneck.
      // Using multiple arenas alleviates the bottleneck with the downside of
      // increasing fragmentation.
      alloc_opt.num_arenas = 8;
      rocksdb::Status new_alloc_status =
          rocksdb::NewJemallocNodumpAllocator(alloc_opt, &memory_allocator);
      if (!new_alloc_status.ok()) {
        // Fallback to use default malloc/free.
        rdb_log_status_error(new_alloc_status,
                             "Error excluding block cache from core dump");
        memory_allocator = nullptr;
        DBUG_RETURN(HA_EXIT_FAILURE);
      }
#else
      LogPluginErrMsg(
          WARNING_LEVEL, ER_LOG_PRINTF_MSG,
          "Ignoring rocksdb_cache_dump because jemalloc is missing.");
#endif  // HAVE_JEMALLOC
    }
    std::shared_ptr<rocksdb::Cache> block_cache =
        rocksdb_use_hyper_clock_cache
            ? rocksdb::HyperClockCacheOptions(
                  rocksdb_block_cache_size, rocksdb_tbl_options->block_size,
                  rocksdb_block_cache_numshardbits,
                  false /* strict_capacity_limit */, memory_allocator)
                  .MakeSharedCache()

            : rocksdb::NewLRUCache(
                  rocksdb_block_cache_size, rocksdb_block_cache_numshardbits,
                  false /*strict_capcity_limit*/,
                  rocksdb_cache_high_pri_pool_ratio, memory_allocator);
    if (rocksdb_sim_cache_size > 0) {
      // Simulated cache enabled
      // Wrap block cache inside a simulated cache and pass it to RocksDB
      rocksdb_tbl_options->block_cache =
          rocksdb::NewSimCache(block_cache, rocksdb_sim_cache_size, 6);
    } else {
      // Pass block cache to RocksDB
      rocksdb_tbl_options->block_cache = block_cache;
    }
    if (rocksdb_charge_memory) {
      rocksdb_tbl_options->cache_usage_options.options_overrides.insert(
          {rocksdb::CacheEntryRole::kFilterConstruction,
           {/*.charged = */ rocksdb::CacheEntryRoleOptions::Decision::
                kEnabled}});
      rocksdb_tbl_options->cache_usage_options.options_overrides.insert(
          {rocksdb::CacheEntryRole::kBlockBasedTableReader,
           {/*.charged = */ rocksdb::CacheEntryRoleOptions::Decision::
                kEnabled}});
      rocksdb_tbl_options->cache_usage_options.options_overrides.insert(
          {rocksdb::CacheEntryRole::kFileMetadata,
           {/*.charged = */ rocksdb::CacheEntryRoleOptions::Decision::
                kEnabled}});
    }
    if (rocksdb_use_write_buffer_manager) {
      rocksdb_db_options->write_buffer_manager.reset(
          new rocksdb::WriteBufferManager(
              rocksdb_db_options->db_write_buffer_size, block_cache));
    }
  }

  if (rocksdb_collect_sst_properties) {
    properties_collector_factory =
        std::make_shared<Rdb_tbl_prop_coll_factory>(ddl_manager, cf_manager);

    rocksdb_set_compaction_options(nullptr, nullptr, nullptr, nullptr);

    assert(rocksdb_table_stats_sampling_pct <= RDB_TBL_STATS_SAMPLE_PCT_MAX);
    properties_collector_factory->SetTableStatsSamplingPct(
        rocksdb_table_stats_sampling_pct);
    properties_collector_factory->SetSkipSystemCF(
        rocksdb_table_stats_skip_system_cf);
  }

  if (rocksdb_persistent_cache_size_mb > 0) {
    // TODO: This is the limitations in RocksDB.
    // 1. Persistent cache size RocksDB has to be at least cache_file_size.
    //
    // utilities/persistent_cache/persistent_cache_tier.h:112
    // Status ValidateSettings() const {
    // ...
    // if (cache_size < cache_file_size ...) {
    // ...
    // cache_file_size is set here.
    //
    // utilities/persistent_cache/persistent_cache_tier.h:165
    // uint32_t cache_file_size = 100ULL * 1024 * 1024;
    //
    // 2. rocksdb_persistent_cache_path required persistent cache parameter
    //
    // utilities/persistent_cache/persistent_cache_tier.h:104
    // Status ValidateSettings() const {
    // ...
    // if (!env || path.empty()) {
    // ...
    static constexpr int persistent_cache_size_mb_min = 100;
    if (rocksdb_persistent_cache_size_mb < persistent_cache_size_mb_min) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Invalid value for rocksdb_persistent_cache_size_mb. It "
                      "has to be at least %i",
                      persistent_cache_size_mb_min);
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
    if (!strlen(rocksdb_persistent_cache_path)) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Specify rocksdb_persistent_cache_path");
      DBUG_RETURN(HA_EXIT_FAILURE);
    }

    std::shared_ptr<rocksdb::PersistentCache> pcache;
    uint64_t cache_size_bytes = rocksdb_persistent_cache_size_mb * 1024 * 1024;
    status = rocksdb::NewPersistentCache(
        rocksdb_db_options->env, std::string(rocksdb_persistent_cache_path),
        cache_size_bytes, myrocks_logger, true, &pcache);
    if (!status.ok()) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Persistent cache returned error: (%s)",
                      status.getState());
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
    rocksdb_tbl_options->persistent_cache = pcache;
  } else if (strlen(rocksdb_persistent_cache_path)) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Must specify rocksdb_persistent_cache_size_mb");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_cache",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  std::unique_ptr<Rdb_cf_options> cf_options_map(new Rdb_cf_options());
  if (!cf_options_map->init(*rocksdb_tbl_options, properties_collector_factory,
                            rocksdb_default_cf_options,
                            rocksdb_override_cf_options)) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to initialize CF options map.");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_cf_options",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  /*
    If there are no column families, we're creating the new database.
    Create one column family named "default".
  */
  if (cf_names.size() == 0) cf_names.push_back(DEFAULT_CF_NAME);

  std::set<std::string> prev_compaction_enabled_cf_names;
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Column Families at start:");
  for (size_t i = 0; i < cf_names.size(); ++i) {
    rocksdb::ColumnFamilyOptions opts;
    bool cf_exists;
    if (!cf_options_map->get_cf_options(cf_names[i], &opts, cf_exists)) {
      DBUG_RETURN(HA_EXIT_FAILURE);
    }

    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "  cf=%s",
                    cf_names[i].c_str());
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "    write_buffer_size=%ld", opts.write_buffer_size);
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "    target_file_size_base=%" PRIu64,
                    opts.target_file_size_base);

    /*
      Temporarily disable compactions to prevent a race condition where
      compaction starts before compaction filter is ready.
    */
    if (!opts.disable_auto_compactions) {
      prev_compaction_enabled_cf_names.insert(cf_names[i]);
      opts.disable_auto_compactions = true;
    }
    cf_descr.push_back(rocksdb::ColumnFamilyDescriptor(cf_names[i], opts));
  }

  rocksdb::Options main_opts(*rocksdb_db_options,
                             cf_options_map->get_defaults());

  rocksdb::TransactionDBOptions tx_db_options;
  tx_db_options.transaction_lock_timeout = 2000;  // 2 seconds
  tx_db_options.custom_mutex_factory = std::make_shared<Rdb_mutex_factory>();
  tx_db_options.write_policy =
      static_cast<rocksdb::TxnDBWritePolicy>(rocksdb_write_policy);

  status =
      check_rocksdb_options_compatibility(rocksdb_datadir, main_opts, cf_descr);

  DBUG_EXECUTE_IF("rocksdb_init_failure_incompatible_options", {
    // Simulate ListColumnFamilies failure
    status = rocksdb::Status::Corruption();
  });

  // We won't start if we'll determine that there's a chance of data corruption
  // because of incompatible options.
  if (!status.ok()) {
    rdb_log_status_error(
        status, "Compatibility check against existing database options failed");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Opening TransactionDB...");

  status = rocksdb::TransactionDB::Open(
      main_opts, tx_db_options, rocksdb_datadir, cf_descr, &cf_handles, &rdb);

  DBUG_EXECUTE_IF("rocksdb_init_failure_open_db", {
    // Simulate opening TransactionDB failure
    status = rocksdb::Status::Corruption();
    // fix a memory leak caused by not calling cf_manager.init()
    for (auto cfh_ptr : cf_handles) delete (cfh_ptr);
  });

  if (!status.ok()) {
    rdb_log_status_error(status, "Error opening instance");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  if (rocksdb_file_checksums >=
      file_checksums_type::CHECKSUMS_WRITE_AND_VERIFY) {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Verifying file checksums...");
    rocksdb::ReadOptions checksum_read_options;
    checksum_read_options.readahead_size = 2 * 1024 * 1024;
    status = rdb->VerifyFileChecksums(checksum_read_options);
    if (!status.ok()) {
      rdb_log_status_error(status, "Instance failed checksum verification");
      for (auto cfh_ptr : cf_handles) delete (cfh_ptr);
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "...done");
  }

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Init column families...");
  if (st_rdb_exec_time.exec("cf_manager::init", [&]() {
        return cf_manager.init(rdb, std::move(cf_options_map), &cf_handles);
      })) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to init column families.");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Initializing data dictionary...");
  if (st_rdb_exec_time.exec("Rdb_dict_manager_selector::init", [&]() {
        return dict_manager.init(rdb, &cf_manager,
                                 rocksdb_enable_remove_orphaned_dropped_cfs);
      })) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to initialize data dictionary.");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "Initializing DDL Manager...");
  if (st_rdb_exec_time.exec("Rdb_ddl_manager::init", [&]() {
#if defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) && ROCKSDB_INCLUDE_VALIDATE_TABLES
        return ddl_manager.init(&dict_manager, &cf_manager,
                                rocksdb_validate_tables);
#else
        return ddl_manager.init(&dict_manager, &cf_manager);
#endif  // defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) &&
        // ROCKSDB_INCLUDE_VALIDATE_TABLES
      })) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Failed to initialize DDL manager.");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  for (const auto &cf_handle : cf_manager.get_all_cf()) {
    uint flags;
    auto local_dict_manager = dict_manager.get_dict_manager_selector_non_const(
        false /*is_tmp_table*/);
    if (!local_dict_manager->get_cf_flags(cf_handle->GetID(), &flags)) {
      auto batch = Rdb_dict_manager::begin();
      local_dict_manager->add_cf_flags(batch, cf_handle->GetID(), 0);
      local_dict_manager->commit(batch);
    }
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_managers",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  Rdb_sst_info::init(rdb);

  /*
    Enable auto compaction, things needed for compaction filter are finished
    initializing
  */
  std::vector<rocksdb::ColumnFamilyHandle *> new_compaction_enabled_cf_handles;
  for (auto cfh_ptr : cf_handles) {
    if (prev_compaction_enabled_cf_names.find(cfh_ptr->GetName()) !=
        prev_compaction_enabled_cf_names.end()) {
      new_compaction_enabled_cf_handles.push_back(cfh_ptr);
    }
  }
  status = rdb->EnableAutoCompaction(new_compaction_enabled_cf_handles);

  if (!status.ok()) {
    rdb_log_status_error(status, "Error enabling compaction");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  auto err = rdb_bg_thread.create_thread(BG_THREAD_NAME
#ifdef HAVE_PSI_INTERFACE
                                         ,
                                         rdb_background_psi_thread_key
#endif
  );
  if (err != 0) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Couldn't start the background thread: (errno=%d)", err);
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  err = rdb_drop_idx_thread.create_thread(INDEX_THREAD_NAME
#ifdef HAVE_PSI_INTERFACE
                                          ,
                                          rdb_drop_idx_psi_thread_key
#endif
  );
  if (err != 0) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Couldn't start the drop index thread: (errno=%d)", err);
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

#ifndef HAVE_PSI_INTERFACE
  err = rdb_is_thread.create_thread(INDEX_STATS_THREAD_NAME);
#else
  err = rdb_is_thread.create_thread(INDEX_STATS_THREAD_NAME,
                                    rdb_is_psi_thread_key);
#endif
  if (err != 0) {
    LogPluginErrMsg(
        ERROR_LEVEL, ER_LOG_PRINTF_MSG,
        "Couldn't start the index stats calculation thread: (errno=%d)", err);
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  err = rdb_mc_thread.create_thread(MANUAL_COMPACTION_THREAD_NAME
#ifdef HAVE_PSI_INTERFACE
                                    ,
                                    rdb_mc_psi_thread_key
#endif
  );
  if (err != 0) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Couldn't start the manual compaction thread: (errno=%d)",
                    err);
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  DBUG_EXECUTE_IF("rocksdb_init_failure_threads",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  if (rocksdb_pause_background_work) {
    rdb->PauseBackgroundWork();
  }

  err = my_error_register(rdb_get_error_messages, HA_ERR_ROCKSDB_FIRST,
                          HA_ERR_ROCKSDB_LAST);
  if (err != 0) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Couldn't initialize error messages");
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  // Creating an instance of HistogramImpl should only happen after RocksDB
  // has been successfully initialized.
  commit_latency_stats = new rocksdb::HistogramImpl();

  // succeeded, set the init status flag
  rdb_get_hton_init_state()->set_initialized(true);

  compaction_stats.resize_history(rocksdb_max_compaction_history);

  // Remove tables that may have been leftover during truncation
  rocksdb_truncation_table_cleanup();

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "MyRocks storage engine plugin has been successfully "
                  "initialized.");

  st_rdb_exec_time.report();

  // Skip cleaning up rdb_open_tables as we've succeeded
  rdb_open_tables_cleanup.skip();

  rocksdb_set_max_bottom_pri_background_compactions_internal(
      rocksdb_max_bottom_pri_background_compactions);

  DBUG_EXECUTE_IF("rocksdb_init_failure_everything_initialized",
                  { DBUG_RETURN(HA_EXIT_FAILURE); });

  rdb_netbuf_store_uint64(reinterpret_cast<uchar *>(max_timestamp_uint64),
                          std::numeric_limits<uint64_t>::max());

  rdb_bulk_load_init(rocksdb_bulk_load_history_size);

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

// This function cleans up after both normal and init-failure scenarios.
// It can be unsafe to perform some cleanup after initalization failure,
// so currently only some code is executed for such scenarios.
// More code will be safeguarded and executed for both scenarios, and
// eventually minimalShutdown parameter will be removed (always = false).
// @parameter minimalShutdown - only perform uninitialization deemed safe
// (experimentation).
static int rocksdb_shutdown(bool minimalShutdown) {
  int error = 0;

  // If we finalize the storage engine plugin, it is no longer initialized.
  // Grab a writer lock for the duration of the call, so we can clear the flag
  // and destroy the handlerton and global state in isolation.
  Rdb_hton_init_state::Scoped_lock state_lock(*rdb_get_hton_init_state(), true);

  if (!minimalShutdown) {
    // signal the drop index thread to stop
    rdb_drop_idx_thread.signal(true);

    // Flush all memtables for not losing data, even if WAL is disabled.
    rocksdb_flush_all_memtables();

    // Stop all rocksdb background work
    if (rdb && rdb->GetBaseDB()) {
      CancelAllBackgroundWork(rdb->GetBaseDB(), true);
    }

    // Signal the background thread to stop and to persist all stats collected
    // from background flushes and compactions. This will add more keys to a new
    // memtable, but since the memtables were just flushed, it should not
    // trigger a flush that can stall due to background threads being stopped.
    // As long as these keys are stored in a WAL file, they can be retrieved on
    // restart.
    rdb_bg_thread.signal(true);

    // signal the index stats calculation thread to stop
    rdb_is_thread.signal(true);

    // signal the manual compaction thread to stop
    rdb_mc_thread.signal(true);

    // Wait for the background thread to finish.
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Waiting for MyRocks background to finish");
    auto err = rdb_bg_thread.join();
    if (err != 0) {
      // We'll log the message and continue because we're shutting down and
      // continuation is the optimal strategy.
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Couldn't stop the background thread: (errno=%d)", err);
    }

    // Wait for the drop index thread to finish.
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Waiting for MyRocks drop index thread to finish");
    err = rdb_drop_idx_thread.join();
    if (err != 0) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Couldn't stop the index thread: (errno=%d)", err);
    }

    // Wait for the index stats calculation thread to finish.
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Waiting for MyRocks index stats thread to finish");
    err = rdb_is_thread.join();
    if (err != 0) {
      LogPluginErrMsg(
          ERROR_LEVEL, ER_LOG_PRINTF_MSG,
          "Couldn't stop the index stats calculation thread: (errno=%d)", err);
    }

    // Wait for the manual compaction thread to finish.
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Waiting for MyRocks compaction thread to finish");
    err = rdb_mc_thread.join();
    if (err != 0) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Couldn't stop the manual compaction thread: (errno=%d)",
                      err);
    }

    if (rdb_open_tables.count()) {
      // Looks like we are getting unloaded and yet we have some open tables
      // left behind.

      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "There're tables still opened during shutdown");
      error = 1;
    }

    rdb_open_tables.free();
  }

  rdb_bulk_load_deinit();

  // The only code executed during both normal and init faiure shutdown are
  // deleting mutexes. The plan is to gradually increase this section so there's
  // one single shutdown function for all scenarios.

  rdb_block_cache_resize_mutex.destroy();
  rdb_bottom_pri_background_compactions_resize_mutex.destroy();
  rdb_bulk_load_ingest_mutex.destroy();
  rdb_collation_data_mutex.destroy();
  rdb_mem_cmp_space_mutex.destroy();

  Rdb_transaction_list::shutdown();

  if (!minimalShutdown) {
    for (auto &it : rdb_collation_data) {
      delete it;
      it = nullptr;
    }

    ddl_manager.cleanup();
    dict_manager.cleanup();
    cf_manager.cleanup();

    for (const auto &it : rdb_xa_lock_holders) delete it.second;
    rdb_xa_lock_holders.clear();
    rdb_xa_relock_keys.clear();
    rdb_xa_relock_pending = false;

    delete rdb;
    rdb = nullptr;

    delete commit_latency_stats;
    commit_latency_stats = nullptr;

    // Disown the cache data since we're shutting down.
    // This results in memory leaks but it improved the shutdown time.
    // Don't disown when running under valgrind
#ifndef HAVE_VALGRIND
    if (rocksdb_tbl_options->block_cache) {
      rocksdb_tbl_options->block_cache->DisownData();
    }
#endif /* HAVE_VALGRIND */
  }

  properties_collector_factory.reset();
  rocksdb_db_options = nullptr;
  rocksdb_tbl_options = nullptr;
  rocksdb_stats = nullptr;

  if (!minimalShutdown) {
    my_error_unregister(HA_ERR_ROCKSDB_FIRST, HA_ERR_ROCKSDB_LAST);
  }

#ifdef MYSQL_DYNAMIC_PLUGIN
  deinit_logging_service_for_plugin(&reg_srv, &log_bi, &log_bs);
#endif

  // clear the initialized flag and unlock
  rdb_get_hton_init_state()->set_initialized(false);

  return error;
}

/*
  Storage Engine deinitialization function, invoked when plugin is unloaded.
*/

static int rocksdb_done_func(void *const p MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  int error = rocksdb_shutdown(/* minimalShutdown = */ false);

  DBUG_RETURN(error);
}

static int rocksdb_init_func(void *const p) {
  int ret = rocksdb_init_internal(p);
  if (ret) {
    rocksdb_done_func(p);
  }
  return ret;
}

// If the iterator is not valid it might be because of EOF but might be due
// to IOError or corruption. The good practice is always check it.
// https://github.com/facebook/rocksdb/wiki/Iterator#error-handling
bool is_valid_iterator(rocksdb::Iterator *scan_it) {
  if (scan_it->Valid()) {
    return true;
  } else {
    rocksdb::Status s = scan_it->status();
    DBUG_EXECUTE_IF("rocksdb_return_status_corrupted",
                    dbug_change_status_to_corrupted(&s););
    if (s.IsIOError() || s.IsCorruption()) {
      if (s.IsCorruption()) {
        rdb_persist_corruption_marker();
      }
      rdb_handle_io_error(s, RDB_IO_ERROR_GENERAL);
    }
    return false;
  }
}

/**
  @brief
  Example of simple lock controls. The "table_handler" it creates is a
  structure we will pass to each ha_rocksdb handler. Do you have to have
  one of these? Well, you have pieces that are used for locking, and
  they are needed to function.
*/

Rdb_table_handler *Rdb_open_tables_map::get_table_handler(
    const char *const table_name) {
  assert(table_name != nullptr);

  Rdb_table_handler *table_handler;

  const std::string table_name_str(table_name);

  // First, look up the table in the hash map.
  RDB_MUTEX_LOCK_CHECK(m_mutex);
  const auto &it = m_table_map.find(table_name_str);
  if (it != m_table_map.end()) {
    // Found it
    table_handler = it->second;
  } else {
    char *tmp_name;

    // Since we did not find it in the hash map, attempt to create and add it
    // to the hash map.
#ifdef HAVE_PSI_INTERFACE
    if (!(table_handler = reinterpret_cast<Rdb_table_handler *>(
              my_multi_malloc(rdb_handler_memory_key, MYF(MY_WME | MY_ZEROFILL),
                              &table_handler, sizeof(*table_handler), &tmp_name,
                              table_name_str.length() + 1, NullS)))) {
#else
    if (!(table_handler = reinterpret_cast<Rdb_table_handler *>(
              my_multi_malloc(PSI_NOT_INSTRUMENTED, MYF(MY_WME | MY_ZEROFILL),
                              &table_handler, sizeof(*table_handler), &tmp_name,
                              table_name_str.length() + 1, NullS)))) {
#endif
      // Allocating a new Rdb_table_handler and a new table name failed.
      RDB_MUTEX_UNLOCK_CHECK(m_mutex);
      return nullptr;
    }

    table_handler->m_ref_count = 0;
    table_handler->m_table_name = tmp_name;
    my_stpmov(table_handler->m_table_name, table_name_str.c_str());

    m_table_map.emplace(table_name_str, table_handler);
  }
  assert(table_handler->m_ref_count >= 0);
  table_handler->m_ref_count++;

  RDB_MUTEX_UNLOCK_CHECK(m_mutex);

  return table_handler;
}

std::vector<std::string> rdb_get_open_table_names(void) {
  return rdb_open_tables.get_table_names();
}

std::vector<std::string> Rdb_open_tables_map::get_table_names(void) const {
  const Rdb_table_handler *table_handler;
  std::vector<std::string> names;

  RDB_MUTEX_LOCK_CHECK(m_mutex);
  for (const auto &kv : m_table_map) {
    table_handler = kv.second;
    assert(table_handler != nullptr);
    names.push_back(table_handler->m_table_name);
  }
  RDB_MUTEX_UNLOCK_CHECK(m_mutex);

  return names;
}

/*
  Inspired by innobase_get_int_col_max_value from InnoDB. This returns the
  maximum value a type can take on.
*/
static ulonglong rdb_get_int_col_max_value(const Field *field) {
  ulonglong max_value = 0;
  switch (field->key_type()) {
    case HA_KEYTYPE_BINARY:
      max_value = 0xFFULL;
      break;
    case HA_KEYTYPE_INT8:
      max_value = 0x7FULL;
      break;
    case HA_KEYTYPE_USHORT_INT:
      max_value = 0xFFFFULL;
      break;
    case HA_KEYTYPE_SHORT_INT:
      max_value = 0x7FFFULL;
      break;
    case HA_KEYTYPE_UINT24:
      max_value = 0xFFFFFFULL;
      break;
    case HA_KEYTYPE_INT24:
      max_value = 0x7FFFFFULL;
      break;
    case HA_KEYTYPE_ULONG_INT:
      max_value = 0xFFFFFFFFULL;
      break;
    case HA_KEYTYPE_LONG_INT:
      max_value = 0x7FFFFFFFULL;
      break;
    case HA_KEYTYPE_ULONGLONG:
      max_value = 0xFFFFFFFFFFFFFFFFULL;
      break;
    case HA_KEYTYPE_LONGLONG:
      max_value = 0x7FFFFFFFFFFFFFFFULL;
      break;
    case HA_KEYTYPE_FLOAT:
      max_value = 0x1000000ULL;
      break;
    case HA_KEYTYPE_DOUBLE:
      max_value = 0x20000000000000ULL;
      break;
    default:
      abort();
  }

  return max_value;
}

int ha_rocksdb::load_auto_incr_value() {
  ulonglong auto_incr = 0;

  // fetch auto incr value from dd
  if (dict_manager
          .get_dict_manager_selector_const(
              m_tbl_def->get_autoincr_gl_index_id().cf_id)
          ->get_auto_incr_val(m_tbl_def->get_autoincr_gl_index_id(),
                              &auto_incr)) {
#ifndef NDEBUG
    // For debug mode, verify the value against the last value in the index.
    ulonglong index_value;
    const int err = load_auto_incr_value_from_index(&index_value);
    if (err) return err;
#endif
  } else {
    // if not found, fetch auto incr value from index_last
    const int err = load_auto_incr_value_from_index(&auto_incr);
    if (err) return err;
  }

  // If we failed to find anything from the data dictionary and index, then
  // initialize auto_increment to 1.
  if (auto_incr == 0) {
    auto_incr = 1;
  }
  update_auto_incr_val(auto_incr);
  return HA_EXIT_SUCCESS;
}

int ha_rocksdb::load_auto_incr_value_from_index(ulonglong *value) {
  const int save_active_index = active_index;
  active_index = table->s->next_number_index;

  assert(!m_key_descr_arr[active_index_pos()]->is_partial_index());
  std::unique_ptr<Rdb_iterator> save_iterator(new Rdb_iterator_base(
      ha_thd(), *m_key_descr_arr[active_index_pos()], *m_pk_descr, m_tbl_def));
  std::swap(m_iterator, save_iterator);

  ulonglong last_val = 0;

  Rdb_transaction *const tx = get_or_create_tx(table->in_use);
  const bool is_new_snapshot = !tx->has_snapshot();
  const bool had_snapshot_ts = tx->get_earliest_snapshot_ts() != 0;
  if (is_new_snapshot) {
    tx->acquire_snapshot(true);
  }

  // Do a lookup. We only need index column, so it should be index-only.
  // (another reason to make it index-only is that table->read_set is not set
  // appropriately and non-index-only lookup will not read the value)
  const bool save_keyread_only = m_keyread_only;
  m_keyread_only = true;
  m_converter->set_is_key_requested(true);

  int rc = index_last(table->record[0]);
  if (rc == HA_EXIT_SUCCESS) {
    Field *field =
        table->key_info[table->s->next_number_index].key_part[0].field;
    ulonglong max_val = rdb_get_int_col_max_value(field);
    my_bitmap_map *const old_map =
        dbug_tmp_use_all_columns(table, table->read_set);
    last_val = field->val_int();
    if (last_val != max_val) {
      last_val++;
    }
#ifndef NDEBUG
    ulonglong dd_val;
    if (last_val <= max_val) {
      const auto &gl_index_id = m_tbl_def->get_autoincr_gl_index_id();
      if (dict_manager.get_dict_manager_selector_const(gl_index_id.cf_id)
              ->get_auto_incr_val(gl_index_id, &dd_val) &&
          tx->get_auto_incr(gl_index_id) == 0) {
        assert(dd_val >= last_val);
      }
    }
#endif
    dbug_tmp_restore_column_map(table->read_set, old_map);
  }

  m_keyread_only = save_keyread_only;
  if (is_new_snapshot) {
    tx->release_internal_snapshot(had_snapshot_ts);
  }

  active_index = save_active_index;

  /*
    Do what ha_rocksdb::index_end() does.
    (Why don't we use index_init/index_end? class handler defines index_init
    as private, for some reason).
    */
  std::swap(m_iterator, save_iterator);

  if (rc == HA_ERR_END_OF_FILE) rc = HA_EXIT_SUCCESS;
  if (rc == HA_EXIT_SUCCESS) *value = last_val;
  return rc;
}

void ha_rocksdb::update_auto_incr_val(ulonglong val) {
  ulonglong auto_incr_val = m_tbl_def->m_auto_incr_val;
  while (
      auto_incr_val < val &&
      !m_tbl_def->m_auto_incr_val.compare_exchange_weak(auto_incr_val, val)) {
    // Do nothing - just loop until auto_incr_val is >= val or we successfully
    // set it
  }
}

void ha_rocksdb::update_auto_incr_val_from_field() {
  Field *field;
  ulonglong new_val, max_val;
  field = table->key_info[table->s->next_number_index].key_part[0].field;
  max_val = rdb_get_int_col_max_value(field);

  my_bitmap_map *const old_map =
      dbug_tmp_use_all_columns(table, table->read_set);
  new_val = field->val_int();
  // don't increment if we would wrap around
  if (new_val != max_val) {
    new_val++;
  }

  dbug_tmp_restore_column_map(table->read_set, old_map);

  // Only update if positive value was set for auto_incr column.
  if (new_val <= max_val) {
    Rdb_transaction *const tx = get_or_create_tx(table->in_use);
    tx->set_auto_incr(m_tbl_def->get_autoincr_gl_index_id(), new_val);

    // Update the in memory auto_incr value in m_tbl_def.
    update_auto_incr_val(new_val);
  }
}

int ha_rocksdb::load_hidden_pk_value() {
  const int save_active_index = active_index;
  active_index = MAX_KEY;

  std::unique_ptr<Rdb_iterator> save_iterator(new Rdb_iterator_base(
      ha_thd(), *m_key_descr_arr[active_index_pos()], *m_pk_descr, m_tbl_def));
  std::swap(m_iterator, save_iterator);

  Rdb_transaction *const tx = get_or_create_tx(table->in_use);
  const bool is_new_snapshot = !tx->has_snapshot();
  const bool had_snapshot_ts = tx->get_earliest_snapshot_ts() != 0;

  longlong hidden_pk_id = 1;
  longlong old = 0;
  int rc = index_last(table->record[0]);
  if (rc == HA_EXIT_SUCCESS) {
    /*
      Decode PK field from the key
    */
    rc = read_hidden_pk_id_from_rowkey(&hidden_pk_id);
    if (rc) {
      goto exit;
    }

    hidden_pk_id++;
  } else if (rc == HA_ERR_END_OF_FILE) {
    rc = HA_EXIT_SUCCESS;
  } else {
    goto exit;
  }

  old = m_tbl_def->m_hidden_pk_val;
  while (old < hidden_pk_id &&
         !m_tbl_def->m_hidden_pk_val.compare_exchange_weak(old, hidden_pk_id)) {
  }

exit:
  if (is_new_snapshot) {
    tx->release_internal_snapshot(had_snapshot_ts);
  }

  active_index = save_active_index;
  std::swap(m_iterator, save_iterator);

  return rc;
}

/* Get PK value from m_tbl_def->m_hidden_pk_info. */
longlong ha_rocksdb::update_hidden_pk_val() {
  assert(has_hidden_pk(*table));
  const longlong new_val = m_tbl_def->m_hidden_pk_val++;
  return new_val;
}

/* Get the id of the hidden pk id from m_last_rowkey */
int ha_rocksdb::read_hidden_pk_id_from_rowkey(longlong *const hidden_pk_id) {
  assert(hidden_pk_id != nullptr);
  assert(table != nullptr);
  assert(has_hidden_pk(*table));

  rocksdb::Slice rowkey_slice(m_last_rowkey.ptr(), m_last_rowkey.length());

  // Get hidden primary key from old key slice
  Rdb_string_reader reader(&rowkey_slice);
  if ((!reader.read(Rdb_key_def::INDEX_NUMBER_SIZE))) {
    return handle_rocksdb_corrupt_data_error(ha_thd());
  }

  const int length = Field_longlong::PACK_LENGTH;
  const uchar *from = reinterpret_cast<const uchar *>(reader.read(length));
  if (from == nullptr) {
    /* Mem-comparable image doesn't have enough bytes */
    return handle_rocksdb_corrupt_data_error(ha_thd());
  }

  *hidden_pk_id = rdb_netbuf_read_uint64(&from);
  return HA_EXIT_SUCCESS;
}

/**
  @brief
  Free lock controls. We call this whenever we close a table. If the table had
  the last reference to the table_handler, then we free the memory associated
  with it.
*/

void Rdb_open_tables_map::release_table_handler(
    Rdb_table_handler *const table_handler) {
  RDB_MUTEX_LOCK_CHECK(m_mutex);

  assert(table_handler != nullptr);
  assert(table_handler->m_ref_count > 0);
  if (!--table_handler->m_ref_count) {
    const auto ret MY_ATTRIBUTE((__unused__)) =
        m_table_map.erase(std::string(table_handler->m_table_name));
    assert(ret == 1);  // the hash entry must actually be found and deleted
    my_free(table_handler);
  }

  RDB_MUTEX_UNLOCK_CHECK(m_mutex);
}

static handler *rocksdb_create_handler(my_core::handlerton *const hton,
                                       my_core::TABLE_SHARE *const table_arg,
                                       bool partitioned,
                                       my_core::MEM_ROOT *const mem_root) {
  if (partitioned) {
    ha_rockspart *file = new (mem_root) ha_rockspart(hton, table_arg);
    if (file && file->init_partitioning(mem_root)) {
      destroy_at(file);
      return (nullptr);
    }
    return (file);
  }

  return new (mem_root) ha_rocksdb(hton, table_arg);
}

ha_rocksdb::ha_rocksdb(my_core::handlerton *const hton,
                       my_core::TABLE_SHARE *const table_arg)
    : handler(hton, table_arg),
      m_table_handler(nullptr),
      m_tbl_def(nullptr),
      m_pk_descr(nullptr),
      m_key_descr_arr(nullptr),
      m_pk_can_be_decoded(true),
      m_pk_packed_tuple(nullptr),
      m_sk_packed_tuple(nullptr),
      m_end_key_packed_tuple(nullptr),
      m_sk_packed_tuple_old(nullptr),
      m_sk_packed_tuple_updated(nullptr),
      m_pack_buffer(nullptr),
      m_lock_rows(RDB_LOCK_NONE),
      m_keyread_only(false),
      m_iteration_only(false),
      m_insert_with_update(false),
      m_dup_key_found(false),
#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
      m_in_rpl_delete_rows(false),
      m_in_rpl_update_rows(false),
      m_rpl_read_free(false),
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
      m_need_build_decoder(false) {
}

ha_rocksdb::~ha_rocksdb() {}

/**
  @return
    false  OK
    other  Error inpacking the data
*/
bool ha_rocksdb::init_with_fields() {
  DBUG_ENTER_FUNC();

  const uint pk = table_share->primary_key;
  if (pk != MAX_KEY) {
    const uint key_parts = table_share->key_info[pk].user_defined_key_parts;
    check_keyread_allowed(m_pk_can_be_decoded, table_share, pk /*PK*/,
                          key_parts - 1, true);
  } else {
    m_pk_can_be_decoded = false;
  }
  cached_table_flags = table_flags();

  DBUG_RETURN(false); /* Ok */
}

bool ha_rocksdb::allow_unsafe_alter() noexcept {
  return rocksdb_allow_unsafe_alter;
}

bool ha_rocksdb::rpl_can_handle_stm_event() const noexcept {
  return !(rpl_skip_tx_api_var && !super_read_only);
}

static bool rdb_is_ttl_read_filtering_enabled();

#ifndef NDEBUG
static int rdb_dbug_set_ttl_read_filter_ts();
#endif

/*
  If the key is a TTL key, we may need to filter it out.

  The purpose of read filtering for tables with TTL is to ensure that
  during a transaction a key which has expired already but not removed by
  compaction yet is not returned to the user.

  Without this the user might be hit with problems such as disappearing
  rows within a transaction, etc, because the compaction filter ignores
  snapshots when filtering keys.
*/
bool rdb_should_hide_ttl_rec(const Rdb_key_def &kd,
                             const rocksdb::Slice *const ttl_rec_val,
                             Rdb_transaction *tx) {
  assert(kd.has_ttl());
  assert(kd.m_ttl_rec_offset != UINT_MAX);
  THD *thd = tx->get_thd();
  const int64_t curr_ts = tx->get_earliest_snapshot_ts();

  /*
    Curr_ts can only be 0 if there are no snapshots open.
    should_hide_ttl_rec can only be called when there is >=1 snapshots, unless
    we are filtering on the write path (single INSERT/UPDATE) in which case
    we are passed in the current time as curr_ts.

    In the event curr_ts is 0, we always decide not to filter the record. We
    also log a warning and increment a diagnostic counter.
  */
  if (curr_ts == 0) {
    assert(false);
    push_warning_printf(thd, Sql_condition::SL_WARNING, ER_WRONG_ARGUMENTS,
                        "TTL read filtering called with no snapshot.");
    rdb_update_global_stats(ROWS_UNFILTERED_NO_SNAPSHOT, 1);
    return false;
  }

  if (!rdb_is_ttl_read_filtering_enabled() || !rdb_is_ttl_enabled()) {
    return false;
  }

  // Case: No value supplied, this happens when the key is not found, so we'll
  // just return that it should be filtered
  if (!ttl_rec_val) {
    return true;
  }

  Rdb_string_reader reader(ttl_rec_val);

  /*
    Find where the 8-byte ttl is for each record in this index.
  */
  uint64 ts;
  if (!reader.read(kd.m_ttl_rec_offset) || reader.read_uint64(&ts)) {
    // A partial-index sentinel written by an older MyRocks, which did not
    // allow partial indexes on TTL tables, has no TTL. It never expires.
    if (kd.is_partial_index()) return false;
    /*
      This condition should never be reached since all TTL records have an
      8 byte ttl field in front. Don't filter the record out, and log an error.
    */
    std::string buf;
    buf = rdb_hexdump(ttl_rec_val->data(), ttl_rec_val->size(),
                      RDB_MAX_HEXDUMP_LEN);
    const GL_INDEX_ID gl_index_id = kd.get_gl_index_id();
    LogPluginErrMsg(
        ERROR_LEVEL, ER_LOG_PRINTF_MSG,
        "Decoding ttl from PK value failed, for index (%u,%u), val: %s",
        gl_index_id.cf_id, gl_index_id.index_id, buf.c_str());
    assert(0);
    return false;
  }

  /*
    If the timestamp is max value, it means that this record will never expire
    and should not be deleted. We will early return here to avoid overflow.
   */
  if (ts == std::numeric_limits<uint64_t>::max()) {
    return false;
  }

  /* Hide record if it has expired before the current snapshot time. */
  uint64 read_filter_ts = 0;
#if !defined(NDEBUG)
  read_filter_ts += rdb_dbug_set_ttl_read_filter_ts();
#endif  // !defined(NDEBUG)
  bool is_hide_ttl =
      ts + kd.m_ttl_duration + read_filter_ts <= static_cast<uint64>(curr_ts);
  if (is_hide_ttl) {
    rdb_update_global_stats(ROWS_FILTERED, 1);

    /* increment examined row count when rows are skipped */
    thd->inc_examined_row_count(1);
    DEBUG_SYNC(thd, "rocksdb.ttl_rows_examined");
  }
  return is_hide_ttl;
}

#ifndef NDEBUG
static void dbug_append_garbage_at_end(rocksdb::PinnableSlice *on_disk_rec) {
  std::string str(on_disk_rec->data(), on_disk_rec->size());
  on_disk_rec->Reset();
  str.append("abc");
  on_disk_rec->PinSelf(rocksdb::Slice(str));
}

static void dbug_truncate_record(rocksdb::PinnableSlice *on_disk_rec) {
  on_disk_rec->remove_suffix(on_disk_rec->size());
}

static void dbug_modify_rec_varchar12(rocksdb::PinnableSlice *on_disk_rec) {
  std::string res;
  // The record is NULL-byte followed by VARCHAR(10).
  // Put the NULL-byte
  res.append("\0", 1);
  // Then, add a valid VARCHAR(12) value.
  res.append("\xC", 1);
  res.append("123456789ab", 12);

  on_disk_rec->Reset();
  on_disk_rec->PinSelf(rocksdb::Slice(res));
}

static void dbug_create_err_inplace_alter() {
  my_printf_error(ER_UNKNOWN_ERROR,
                  "Intentional failure in inplace alter occurred.", MYF(0));
}
#endif  // !defined(NDEBUG)

int ha_rocksdb::convert_record_from_storage_format(
    const rocksdb::Slice *const key, uchar *const buf) {
  DBUG_EXECUTE_IF("myrocks_simulate_bad_row_read1",
                  dbug_append_garbage_at_end(&m_retrieved_record););
  DBUG_EXECUTE_IF("myrocks_simulate_bad_row_read2",
                  dbug_truncate_record(&m_retrieved_record););
  DBUG_EXECUTE_IF("myrocks_simulate_bad_row_read3",
                  dbug_modify_rec_varchar12(&m_retrieved_record););

  return convert_record_from_storage_format(key, &m_retrieved_record, buf);
}

/*
  @brief
  Unpack the record in this->m_retrieved_record and this->m_last_rowkey from
  storage format into buf (which can be table->record[0] or table->record[1]).

  @param  key   Table record's key in mem-comparable form.
  @param  buf   Store record in table->record[0] format here

  @detail
    If the table has blobs, the unpacked data in buf may keep pointers to the
    data in this->m_retrieved_record.

    The key is only needed to check its checksum value (the checksum is in
    m_retrieved_record).

  @seealso
    rdb_converter::setup_read_decoders()  Sets up data structures which tell
  which columns to decode.

  @return
    0      OK
    other  Error inpacking the data
*/

int ha_rocksdb::convert_record_from_storage_format(
    const rocksdb::Slice *const key, const rocksdb::Slice *const value,
    uchar *const buf) {
  assert(key != nullptr);
  assert(buf != nullptr);

  auto rc = m_converter->decode(*m_pk_descr, buf, key, value);

  DBUG_EXECUTE_IF("simulate_corrupt_data_read",
                  { rc = HA_ERR_ROCKSDB_CORRUPT_DATA; });

  return rc == HA_ERR_ROCKSDB_CORRUPT_DATA
             ? handle_rocksdb_corrupt_data_error(ha_thd())
             : rc;
}

static constexpr std::size_t get_next_aligned(std::size_t &offset) {
  constexpr auto bits_below_alignment = alignof(std::max_align_t) - 1;
  constexpr auto bits_above_alignment = ~bits_below_alignment;

  const auto padding =
      ((offset + bits_below_alignment) & bits_above_alignment) - offset;
  offset += padding;

  return padding;
}

int ha_rocksdb::alloc_key_buffers(const TABLE &table_arg,
                                  const Rdb_tbl_def &tbl_def_arg) {
  DBUG_ENTER_FUNC();

  std::shared_ptr<Rdb_key_def> *const kd_arr = tbl_def_arg.m_key_descr_arr;
  m_pk_descr = kd_arr[pk_index(table_arg, tbl_def_arg)];

  // move this into get_table_handler() ??
  m_pk_descr->setup(table_arg, tbl_def_arg);

  const auto pack_key_len = m_pk_descr->max_storage_fmt_length();
  auto buf_size = static_cast<std::size_t>(pack_key_len);

  /* Sometimes, we may use m_sk_packed_tuple for storing packed PK */
  auto max_packed_sk_len = pack_key_len;
  for (uint i = 0; i < table_arg.s->keys; i++) {
    /* Primary key was processed above */
    if (i == table_arg.s->primary_key) continue;

    // TODO: move this into get_table_handler() ??
    kd_arr[i]->setup(table_arg, tbl_def_arg);

    const uint packed_len = kd_arr[i]->max_storage_fmt_length();
    if (packed_len > max_packed_sk_len) {
      max_packed_sk_len = packed_len;
    }
  }

  const auto pad1 [[maybe_unused]] = get_next_aligned(buf_size);
  const auto m_sk_packed_tuple_offset = buf_size;
  buf_size += max_packed_sk_len;

  const auto pad2 [[maybe_unused]] = get_next_aligned(buf_size);
  const auto m_sk_packed_tuple_old_offset = buf_size;
  buf_size += max_packed_sk_len;

  const auto pad3 [[maybe_unused]] = get_next_aligned(buf_size);
  const auto m_sk_packed_tuple_updated_offset = buf_size;
  buf_size += max_packed_sk_len;

  const auto pad4 [[maybe_unused]] = get_next_aligned(buf_size);
  const auto m_end_key_packed_tuple_offset = buf_size;
  buf_size += max_packed_sk_len;

  const auto pad5 [[maybe_unused]] = get_next_aligned(buf_size);
  const auto m_pack_buffer_offset = buf_size;
  buf_size += max_packed_sk_len;

  buffers.reset(
      static_cast<uchar *>(my_malloc(PSI_NOT_INSTRUMENTED, buf_size, MYF(0))));
  if (buffers == nullptr) {
    free_key_buffers();

    DBUG_RETURN(HA_ERR_OUT_OF_MEM);
  }

  m_pk_packed_tuple = buffers.get();
  MEM_NOACCESS(m_pk_packed_tuple + pack_key_len, pad1);
  m_sk_packed_tuple = buffers.get() + m_sk_packed_tuple_offset;
  MEM_NOACCESS(m_sk_packed_tuple + max_packed_sk_len, pad2);
  m_sk_packed_tuple_old = buffers.get() + m_sk_packed_tuple_old_offset;
  MEM_NOACCESS(m_sk_packed_tuple_old + max_packed_sk_len, pad3);
  m_sk_packed_tuple_updated = buffers.get() + m_sk_packed_tuple_updated_offset;
  MEM_NOACCESS(m_sk_packed_tuple_updated + max_packed_sk_len, pad4);
  m_end_key_packed_tuple = buffers.get() + m_end_key_packed_tuple_offset;
  MEM_NOACCESS(m_end_key_packed_tuple + max_packed_sk_len, pad5);
  m_pack_buffer = buffers.get() + m_pack_buffer_offset;

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

void ha_rocksdb::free_key_buffers() {
  m_pk_packed_tuple = nullptr;
  m_sk_packed_tuple = nullptr;
  m_sk_packed_tuple_old = nullptr;
  m_sk_packed_tuple_updated = nullptr;
  m_end_key_packed_tuple = nullptr;
  m_pack_buffer = nullptr;
  buffers.reset();

  release_blob_buffer();
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::open(const char *const name, int mode, uint test_if_locked,
                     const dd::Table *table_def MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  int err = close();
  if (err) {
    DBUG_RETURN(err);
  }

  m_table_handler = rdb_open_tables.get_table_handler(name);

  if (m_table_handler == nullptr) {
    DBUG_RETURN(HA_ERR_OUT_OF_MEM);
  }

  bool opened = false;
  // Declared before the perf guard so failure cleanup runs after it records
  // its counters into the table handler.
  auto cleanup = create_scope_guard([&]() {
    if (!opened) std::ignore = close();
  });

  m_io_perf.init(&m_table_handler->m_table_perf_context, &stats);

  Rdb_perf_context_guard guard(&m_io_perf,
                               rocksdb_perf_context_level(ha_thd()));

  DBUG_EXECUTE_IF("rocksdb_open_perf_failure",
                  { DBUG_RETURN(HA_ERR_INTERNAL_ERROR); });

  std::string fullname;
  err = rdb_normalize_tablename(name, &fullname);
  if (err != HA_EXIT_SUCCESS) {
    DBUG_RETURN(err);
  }

  m_tbl_def = ddl_manager.find(fullname);
  if (m_tbl_def == nullptr) {
    my_error(ER_INTERNAL_ERROR, MYF(0),
             "Attempt to open a table that is not present in RocksDB-SE data "
             "dictionary");
    DBUG_RETURN(HA_ERR_ROCKSDB_INVALID_TABLE);
  }

  m_lock_rows = RDB_LOCK_NONE;
  m_locked_row_action = THR_WAIT;
  m_key_descr_arr = m_tbl_def->m_key_descr_arr;

  /*
    Full table scan actually uses primary key
    (UPDATE needs to know this, otherwise it will go into infinite loop on
    queries like "UPDATE tbl SET pk=pk+100")
  */
  key_used_on_scan = table->s->primary_key;

  uint n_keys = table->s->keys + (has_hidden_pk(*table) ? 1 : 0);

  if (m_tbl_def->m_key_count != n_keys) {
    const char *alter_op;
    if (m_tbl_def->m_key_count > n_keys)
      alter_op = "ALTER TABLE ... ADD INDEX";
    else
      alter_op = "ALTER TABLE ... DROP INDEX";

    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Table '%s' definition differs between MyRocks "
                    "(m_key_count=%d) and the data dictionary (n_keys=%d). "
                    "This was likely caused by a crash during '%s'.",
                    m_tbl_def->full_tablename().c_str(), m_tbl_def->m_key_count,
                    n_keys, alter_op);

    for (uint i = 0; i < table->s->keys; i++) {
      const char *key_name;
      assert((*table).key_info != nullptr);
      assert((*table).key_info[i].name != nullptr);
      key_name = (*table).key_info[i].name;

      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "TABLE table_name=%s i=%d/%d key_name=%s",
                      table->s->table_name.str, i, table->s->keys, key_name);
    }

    uint pk = table->s->primary_key;
    LogPluginErrMsg(
        INFORMATION_LEVEL, ER_LOG_PRINTF_MSG, "TABLE PK key_name=%s",
        pk == MAX_INDEXES ? HIDDEN_PK_NAME : (*table).key_info[pk].name);

    for (uint i = 0; i < m_tbl_def->m_key_count; i++) {
      const char *rdb_name = m_tbl_def->m_key_descr_arr[i]->m_name.c_str();
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "KEY_descr_arr table_name=%s i=%d/%d key_name=%s",
                      m_tbl_def->full_tablename().c_str(), i,
                      m_tbl_def->m_key_count, rdb_name);
    }

#if defined(ROCKSDB_INCLUDE_VALIDATE_TABLES) && ROCKSDB_INCLUDE_VALIDATE_TABLES
    if (m_tbl_def->m_key_count > n_keys && rocksdb_validate_tables > 0) {
      if (rocksdb_validate_tables == 1) {
        LogPluginErrMsg(
            ERROR_LEVEL, ER_LOG_PRINTF_MSG,
            "Start the server with \"rocksdb_validate_tables=2\" to attempt to "
            "fix the problem.");
      } else {
        const std::string tbl_name = m_tbl_def->full_tablename();
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "Starting reconstruction of the corrupted table %s.",
                        m_tbl_def->full_tablename().c_str());

        if (rebuild_table_def_from_table(table) != HA_EXIT_SUCCESS) {
          LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                          "Failed to rebuild table definition for table '%s'",
                          tbl_name.c_str());
          my_error(ER_KEY_CREATE_DURING_ALTER, MYF(0));
          m_tbl_def = nullptr;
          DBUG_RETURN(HA_EXIT_FAILURE);
        }

        LogPluginErrMsg(
            INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
            "Reconstruction of the corrupted table %s has finished.",
            m_tbl_def->full_tablename().c_str());
      }
    }
#endif
  }

  // close() above has already called free_key_buffers(). No need to do it here.
  err = alloc_key_buffers(*table, *m_tbl_def);

  if (err) {
    DBUG_RETURN(err);
  }

  // Lock the keys of recovered XA transactions that recovery could not lock
  // (see Rdb_xa_relock_key), before anything is read or written.
  // The cleanup guard closes the handler.
  if (rdb_xa_relock_table(*m_tbl_def)) {
    DBUG_RETURN(HA_ERR_LOCK_WAIT_TIMEOUT);
  }

  /*
    init_with_fields() is used to initialize table flags based on the field
    definitions in table->field[]. The server does not call it, so call it
    ourselves, we want all member variables to be properly initialized.
  */
  init_with_fields();

  /* Initialize decoder */
  m_converter.reset(new Rdb_converter(ha_thd(), m_tbl_def, table, table_def));

  /*
     Update m_ttl_bytes address to same as Rdb_converter's m_ttl_bytes.
     Remove this code after moving convert_record_to_storage_format() into
     Rdb_converter class.
  */
  m_ttl_bytes = m_converter->get_ttl_bytes_buffer();

  info(HA_STATUS_NO_LOCK | HA_STATUS_VARIABLE | HA_STATUS_CONST);

  /*
    The following load_XXX code calls row decode functions, and they do
    that without having done ::external_lock() or index_init()/rnd_init().
    (Note: this also means we're doing a read when there was no
    rdb_converter::setup_field_encoders() call)

    Initialize the necessary variables for them:
  */

  /* Load auto_increment value only once on first use. */
  if (table->found_next_number_field && m_tbl_def->m_auto_incr_val == 0) {
    err = load_auto_incr_value();
    if (err) DBUG_RETURN(err);
  }

  /* Load hidden pk only once on first use. */
  if (has_hidden_pk(*table) && m_tbl_def->m_hidden_pk_val == 0 &&
      (err = load_hidden_pk_value()) != HA_EXIT_SUCCESS) {
    DBUG_RETURN(err);
  }

  /* Index block size in MyRocks: used by MySQL in query optimization */
  stats.block_size = rocksdb_tbl_options->block_size;

  opened = true;
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

int ha_rocksdb::close(void) {
  DBUG_ENTER_FUNC();

  m_pk_descr = nullptr;
  m_key_descr_arr = nullptr;
  m_converter = nullptr;
  m_iterator = nullptr;
  free_key_buffers();

  if (m_table_handler != nullptr) {
    rdb_open_tables.release_table_handler(m_table_handler);
    m_table_handler = nullptr;
  }

  // These are needed to suppress valgrind errors in rocksdb.partition
  m_last_rowkey.mem_free();
  m_sk_tails.free();
  m_sk_tails_old.free();
  m_pk_unpack_info.free();

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static const char *const rdb_error_messages[] = {
    "Table must have a PRIMARY KEY.",
    "Specifying DATA DIRECTORY for an individual table is not supported.",
    "Specifying INDEX DIRECTORY for an individual table is not supported.",
    "RocksDB commit failed.",
    "Failure during bulk load operation.",
    "Found data corruption.",
    "CRC checksum mismatch.",
    "Invalid table.",
    "Could not access RocksDB properties.",
    "File I/O error during merge/sort operation.",
    "RocksDB status: not found.",
    "RocksDB status: corruption.",
    "RocksDB status: not supported.",
    "RocksDB status: invalid argument.",
    "RocksDB status: io error.",
    "RocksDB status: no space.",
    "RocksDB status: merge in progress.",
    "RocksDB status: incomplete.",
    "RocksDB status: shutdown in progress.",
    "RocksDB status: timed out.",
    "RocksDB status: aborted.",
    "RocksDB status: lock limit reached.",
    "RocksDB status: busy.",
    "RocksDB status: deadlock.",
    "RocksDB status: expired.",
    "RocksDB status: try again.",
};

static_assert((sizeof(rdb_error_messages) / sizeof(rdb_error_messages[0])) ==
                  ((HA_ERR_ROCKSDB_LAST - HA_ERR_ROCKSDB_FIRST) + 1),
              "Number of error messages doesn't match number of error codes");

static const char *rdb_get_error_messages(int error) {
  if (error >= HA_ERR_ROCKSDB_FIRST && error <= HA_ERR_ROCKSDB_LAST) {
    return rdb_error_messages[error - HA_ERR_ROCKSDB_FIRST];
  }
  return "";
}

bool ha_rocksdb::get_error_message(const int error, String *const buf) {
  DBUG_ENTER_FUNC();

  static_assert(HA_ERR_ROCKSDB_LAST > HA_ERR_FIRST,
                "HA_ERR_ROCKSDB_LAST > HA_ERR_FIRST");
  static_assert(HA_ERR_ROCKSDB_LAST > HA_ERR_LAST,
                "HA_ERR_ROCKSDB_LAST > HA_ERR_LAST");

  assert(buf != nullptr);

  buf->append(rdb_get_error_messages(error));

  if (is_temporary_error(error)) {
    DBUG_RETURN(true);
  }

  // We can be called with the values which are < HA_ERR_FIRST because most
  // MySQL internal functions will just return HA_EXIT_FAILURE in case of
  // an error.

  DBUG_RETURN(false);
}

// Lock waits, deadlocks and snapshot conflicts are temporary errors. Tell
// the server so that read failures do not generate error-log noise.
bool ha_rocksdb::is_temporary_error(const int error) const {
  return error == HA_ERR_LOCK_WAIT_TIMEOUT || error == HA_ERR_LOCK_DEADLOCK ||
         error == HA_ERR_ROCKSDB_STATUS_BUSY;
}

/*
  Generalized way to convert RocksDB status errors into MySQL error code, and
  print error message.

  Each error code below maps to a RocksDB status code found in:
  rocksdb/include/rocksdb/status.h
*/
int ha_rocksdb::rdb_error_to_mysql(const rocksdb::Status &s,
                                   const char *opt_msg) {
  assert(!s.ok());

  int err;
  switch (s.code()) {
    case rocksdb::Status::Code::kOk:
      err = HA_EXIT_SUCCESS;
      break;
    case rocksdb::Status::Code::kNotFound:
      err = HA_ERR_ROCKSDB_STATUS_NOT_FOUND;
      break;
    case rocksdb::Status::Code::kCorruption:
      err = HA_ERR_ROCKSDB_STATUS_CORRUPTION;
      break;
    case rocksdb::Status::Code::kNotSupported:
      err = HA_ERR_ROCKSDB_STATUS_NOT_SUPPORTED;
      break;
    case rocksdb::Status::Code::kInvalidArgument:
      err = HA_ERR_ROCKSDB_STATUS_INVALID_ARGUMENT;
      break;
    case rocksdb::Status::Code::kIOError:
      err = (s.IsNoSpace()) ? HA_ERR_ROCKSDB_STATUS_NO_SPACE
                            : HA_ERR_ROCKSDB_STATUS_IO_ERROR;
      break;
    case rocksdb::Status::Code::kMergeInProgress:
      err = HA_ERR_ROCKSDB_STATUS_MERGE_IN_PROGRESS;
      break;
    case rocksdb::Status::Code::kIncomplete:
      err = HA_ERR_ROCKSDB_STATUS_INCOMPLETE;
      break;
    case rocksdb::Status::Code::kShutdownInProgress:
      err = HA_ERR_ROCKSDB_STATUS_SHUTDOWN_IN_PROGRESS;
      break;
    case rocksdb::Status::Code::kTimedOut:
      err = HA_ERR_ROCKSDB_STATUS_TIMED_OUT;
      break;
    case rocksdb::Status::Code::kAborted:
      err = (s.IsLockLimit()) ? HA_ERR_ROCKSDB_STATUS_LOCK_LIMIT
                              : HA_ERR_ROCKSDB_STATUS_ABORTED;
      break;
    case rocksdb::Status::Code::kBusy:
      err = (s.IsDeadlock()) ? HA_ERR_ROCKSDB_STATUS_DEADLOCK
                             : HA_ERR_ROCKSDB_STATUS_BUSY;
      break;
    case rocksdb::Status::Code::kExpired:
      err = HA_ERR_ROCKSDB_STATUS_EXPIRED;
      break;
    case rocksdb::Status::Code::kTryAgain:
      err = HA_ERR_ROCKSDB_STATUS_TRY_AGAIN;
      break;
    default:
      assert(0);
      return -1;
  }

  std::string errMsg;
  if (s.IsLockLimit()) {
    errMsg =
        "Operation aborted: Failed to acquire lock due to "
        "rocksdb_max_row_locks limit";
  } else {
    errMsg = s.ToString();
  }

  if (opt_msg) {
    std::string concatenated_error = errMsg + " (" + std::string(opt_msg) + ")";
    my_error(ER_GET_ERRMSG, MYF(0), s.code(), concatenated_error.c_str(),
             rocksdb_hton_name);
  } else {
    my_error(ER_GET_ERRMSG, MYF(0), s.code(), errMsg.c_str(),
             rocksdb_hton_name);
  }

  return err;
}

/*
  Create structures needed for storing data in rocksdb. This is called when the
  table is created. The structures will be shared by all TABLE* objects.

  @param
    table_arg        Table with definition
    db_table         "dbname.tablename"
    len              strlen of the above
    actual_user_table_name actual table name in case of alter
                     table copy algorithm
    tbl_def_arg      tbl_def whose key_descr is being created/populated
    old_tbl_def_arg  tbl_def from which keys are being copied over from
                     (for use during inplace alter)

  @return
    0      - Ok
    other  - error, either given table ddl is not supported by rocksdb or OOM.
*/
int ha_rocksdb::create_key_defs(
    const TABLE &table_arg, Rdb_tbl_def &tbl_def_arg,
    const std::string &actual_user_table_name, bool is_dd_tbl,
    const TABLE *const old_table_arg /* = nullptr */,
    const Rdb_tbl_def *const old_tbl_def_arg /* = nullptr */,
    bool reserve_index_ids /* = false */) const {
  DBUG_ENTER_FUNC();

  assert(table_arg.s != nullptr);

  DBUG_EXECUTE_IF("rocksdb_truncate_failure", {
    my_error(ER_INTERNAL_ERROR, MYF(0), "Simulated truncation failure.");
    DBUG_RETURN(HA_EXIT_FAILURE);
  });

  DBUG_EXECUTE_IF("rocksdb_truncate_failure_crash", DBUG_SUICIDE(););

  /*
    These need to be one greater than MAX_INDEXES since the user can create
    MAX_INDEXES secondary keys and no primary key which would cause us
    to generate a hidden one.
  */
  std::array<key_def_cf_info, MAX_INDEXES + 1> cfs;

  /*
    NOTE: All new column families must be created before new index numbers are
    allocated to each key definition. See below for more details.
    http://github.com/MySQLOnRocksDB/mysql-5.6/issues/86#issuecomment-138515501
  */
  if (create_cfs(table_arg, tbl_def_arg, actual_user_table_name, cfs,
                 is_dd_tbl)) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  uint64 ttl_duration = 0;
  std::string ttl_column;
  uint ttl_field_offset;

  uint err;
  if ((err = Rdb_key_def::extract_ttl_duration(table_arg, tbl_def_arg,
                                               ttl_duration))) {
    DBUG_RETURN(err);
  }

  if ((err = Rdb_key_def::extract_ttl_col(table_arg, tbl_def_arg, ttl_column,
                                          ttl_field_offset))) {
    DBUG_RETURN(err);
  }

  /* We don't currently support TTL on tables with hidden primary keys. */
  if (ttl_duration > 0 && has_hidden_pk(table_arg)) {
    my_error(ER_RDB_TTL_UNSUPPORTED, MYF(0));
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  /*
    If TTL duration is not specified but TTL column was specified, throw an
    error because TTL column requires duration.
  */
  if (ttl_duration == 0 && !ttl_column.empty()) {
    my_error(ER_RDB_TTL_COL_FORMAT, MYF(0), ttl_column.c_str());
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  if (!old_tbl_def_arg) {
    /*
      old_tbl_def doesn't exist. this means we are in the process of creating
      a new table.

      Get the index numbers (this will update the next_index_number)
      and create Rdb_key_def structures.
    */
    for (uint i = 0; i < tbl_def_arg.m_key_count; i++) {
      if (create_key_def(table_arg, i, tbl_def_arg, m_key_descr_arr[i], cfs[i],
                         ttl_duration, ttl_column, is_dd_tbl)) {
        DBUG_RETURN(HA_EXIT_FAILURE);
      }
    }
  } else {
    /*
      old_tbl_def exists.  This means we are creating a new tbl_def as part of
      in-place alter table.  Copy over existing keys from the old_tbl_def and
      generate the necessary new key definitions if any.
    */
    if (create_inplace_key_defs(table_arg, tbl_def_arg, *old_table_arg,
                                *old_tbl_def_arg, cfs, ttl_duration, ttl_column,
                                reserve_index_ids)) {
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
  Checks index parameters and creates column families needed for storing data
  in rocksdb if necessary.

  @param in
    table_arg     Table with definition
    db_table      Table name
    tbl_def_arg   Table def structure being populated
    actual_user_table_name actual table name in case
                   of alter table copy algorithm
  @param out
    cfs           CF info for each key definition in 'key_info' order

  @return
    0      - Ok
    other  - error
*/
bool ha_rocksdb::create_cfs(
    const TABLE &table_arg, const Rdb_tbl_def &tbl_def_arg,
    const std::string &actual_user_table_name,
    std::array<struct key_def_cf_info, MAX_INDEXES + 1> &cfs,
    bool is_dd_tbl) const {
  DBUG_TRACE;

  assert(table_arg.s != nullptr);

  char tablename_sys[NAME_LEN + 1];
  my_core::filename_to_tablename(tbl_def_arg.base_tablename().c_str(),
                                 tablename_sys, sizeof(tablename_sys));

  uint primary_key_index = pk_index(table_arg, tbl_def_arg);
  std::string table_with_enforced_collation =
      actual_user_table_name.empty() ? tablename_sys : actual_user_table_name;
  /*
    The first loop checks the index parameters and creates
    column families if necessary.
  */
  for (uint i = 0; i < tbl_def_arg.m_key_count; i++) {
    std::shared_ptr<rocksdb::ColumnFamilyHandle> cf_handle;

    // Internal consistency check to make sure that data in TABLE and
    // Rdb_tbl_def structures matches. Either both are missing or both are
    // specified. Yes, this is critical enough to make it into SHIP_ASSERT.
    SHIP_ASSERT(!table_arg.part_info == tbl_def_arg.base_partition().empty());

    // Generate the name for the column family to use.
    bool per_part_match_found = false;
    std::string cf_name =
        generate_cf_name(i, table_arg, tbl_def_arg, per_part_match_found);

    // Prevent create from using the system column family.
    if (cf_name == DEFAULT_SYSTEM_CF_NAME ||
        cf_name == DEFAULT_TMP_SYSTEM_CF_NAME) {
      my_error(ER_WRONG_ARGUMENTS, MYF(0),
               "column family not valid for storing index data.");
      return true;
    }

    if (cf_name == DEFAULT_TMP_CF_NAME) {
      my_error(ER_WRONG_ARGUMENTS, MYF(0),
               "reserved column family for storing temporary table data.");
      return true;
    }

    // Populate cf_name for data dictionary table
    if (is_dd_tbl) {
      if (!cf_name.empty()) {
        my_error(
            ER_WRONG_ARGUMENTS, MYF(0),
            "custom column family for data dictionary table is not allowed.");
        return true;
      }
      cf_name = DEFAULT_SYSTEM_CF_NAME;
    }
    // Populate cf_name for tmp tables.
    else if (is_tmp_table(tbl_def_arg.full_tablename())) {
      if (!cf_name.empty()) {
        my_error(ER_WRONG_ARGUMENTS, MYF(0),
                 "custom column family for temporary table is not allowed.");
        return true;
      }
      cf_name = DEFAULT_TMP_CF_NAME;
    }

    DBUG_EXECUTE_IF("rocksdb_create_primary_cf", {
      if (cf_name == "cf_primary_key") {
        THD *const thd = my_core::thd_get_current_thd();
        static constexpr char act[] =
            "now signal ready_to_mark_cf_dropped_in_create_cfs "
            "wait_for mark_cf_dropped_done_in_create_cfs";
        assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
      }
    });

    DBUG_EXECUTE_IF("rocksdb_create_secondary_cf", {
      if (cf_name == "cf_secondary_key") {
        THD *const thd = my_core::thd_get_current_thd();
        static constexpr char act[] =
            "now signal ready_to_mark_cf_dropped_in_create_cfs "
            "wait_for mark_cf_dropped_done_in_create_cfs";
        assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
      }
    });

    // if not specified, use default CF name
    if (cf_name.empty()) {
      if (i != primary_key_index && rocksdb_use_default_sk_cf)
        cf_name = DEFAULT_SK_CF_NAME;
      else
        cf_name = DEFAULT_CF_NAME;
    }

    // Here's how `get_or_create_cf` will use the input parameters:
    //
    // `cf_name` - will be used as a CF name.
    {
      auto local_dict_manager =
          dict_manager.get_dict_manager_selector_non_const(cf_name);
      std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
      cf_handle = cf_manager.get_or_create_cf(cf_name,
                                              !rocksdb_no_create_column_family);
      if (!cf_handle) {
        return true;
      }

      uint32 cf_id = cf_handle->GetID();

      // If the cf is marked as dropped, we fail it here.
      // The cf can be dropped after this point, we will
      // check again when committing metadata changes.
      if (local_dict_manager->get_dropped_cf(cf_id)) {
        my_error(ER_CF_DROPPED, MYF(0), cf_name.c_str());
        return true;
      }

      if (cf_manager.create_cf_flags_if_needed(*local_dict_manager,
                                               cf_handle->GetID(), cf_name,
                                               per_part_match_found)) {
        return true;
      }
    }

    // The CF can be dropped from cf_manager at this point. This is part of
    // create table or alter table. If the drop happens before metadata are
    // written, create table or alter table will fail.
    auto &cf = cfs[i];

    cf.cf_handle = cf_handle;
    cf.is_reverse_cf = Rdb_cf_manager::is_cf_name_reverse(cf_name);
    cf.is_per_partition_cf = per_part_match_found;
  }

  return false;
}

/*
  Create key definition needed for storing data in rocksdb during ADD index
  inplace operations.

  @param in
    table_arg         Table with definition
    tbl_def_arg       New table def structure being populated
    old_tbl_def_arg   Old(current) table def structure
    cfs               Struct array which contains column family information

  @return
    false - Ok
    true  - error, either given table ddl is not supported by rocksdb or OOM.
*/
bool ha_rocksdb::create_inplace_key_defs(
    const TABLE &table_arg, Rdb_tbl_def &tbl_def_arg,
    const TABLE &old_table_arg, const Rdb_tbl_def &old_tbl_def_arg,
    const std::array<key_def_cf_info, MAX_INDEXES + 1> &cfs,
    uint64 ttl_duration, const std::string &ttl_column,
    bool reserve_index_ids) const {
  DBUG_TRACE;

  std::shared_ptr<Rdb_key_def> *const old_key_descr =
      old_tbl_def_arg.m_key_descr_arr;
  std::shared_ptr<Rdb_key_def> *const new_key_descr =
      tbl_def_arg.m_key_descr_arr;
  const std::unordered_map<std::string, uint> old_key_pos =
      get_old_key_positions(table_arg, tbl_def_arg, old_table_arg,
                            old_tbl_def_arg);

  uint i;
  for (i = 0; i < tbl_def_arg.m_key_count; i++) {
    const auto &it = old_key_pos.find(get_key_name(i, table_arg, tbl_def_arg));

    if (it != old_key_pos.end()) {
      /*
        Found matching index in old table definition, so copy it over to the
        new one created.
      */
      const Rdb_key_def &okd = *old_key_descr[it->second];

      const GL_INDEX_ID gl_index_id = okd.get_gl_index_id();
      struct Rdb_index_info index_info;
      if (!dict_manager.get_dict_manager_selector_const(gl_index_id.cf_id)
               ->get_index_info(gl_index_id, &index_info)) {
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "Could not get index information for Index Number "
                        "(%u,%u), table %s",
                        gl_index_id.cf_id, gl_index_id.index_id,
                        old_tbl_def_arg.full_tablename().c_str());
        return true;
      }

      uint32 ttl_rec_offset =
          Rdb_key_def::has_index_flag(index_info.m_index_flags,
                                      Rdb_key_def::TTL_FLAG)
              ? Rdb_key_def::calculate_index_flag_offset(
                    index_info.m_index_flags, Rdb_key_def::TTL_FLAG)
              : UINT_MAX;

      /*
        We can't use the copy constructor because we need to update the
        keynr within the pack_info for each field and the keyno of the keydef
        itself.
      */
      new_key_descr[i] = std::make_shared<Rdb_key_def>(
          okd.get_index_number(), i, okd.get_shared_cf(),
          index_info.m_index_dict_version, index_info.m_index_type,
          index_info.m_kv_version, okd.m_is_reverse_cf,
          okd.m_is_per_partition_cf, okd.m_name.c_str(),
          dict_manager.get_dict_manager_selector_const(gl_index_id.cf_id)
              ->get_stats(gl_index_id),
          index_info.m_index_flags, ttl_rec_offset, ttl_duration);
    } else if (create_key_def(table_arg, i, tbl_def_arg, new_key_descr[i],
                              cfs[i], ttl_duration, ttl_column,
                              false /* is_dd_tbl */, reserve_index_ids)) {
      return true;
    }

    assert(new_key_descr[i] != nullptr);
    new_key_descr[i]->setup(table_arg, tbl_def_arg);
  }

  tbl_def_arg.m_tbl_stats.set(new_key_descr[0]->m_stats.m_rows, 0, 0);

  return false;
}

std::unordered_map<std::string, uint> ha_rocksdb::get_old_key_positions(
    const TABLE &table_arg, const Rdb_tbl_def &tbl_def_arg,
    const TABLE &old_table_arg, const Rdb_tbl_def &old_tbl_def_arg) const {
  DBUG_ENTER_FUNC();

  std::unordered_map<std::string, uint> old_key_pos;
  std::unordered_map<std::string, uint> new_key_pos;
  uint i;

  for (i = 0; i < tbl_def_arg.m_key_count; i++) {
    new_key_pos[get_key_name(i, table_arg, tbl_def_arg)] = i;
  }

  for (i = 0; i < old_tbl_def_arg.m_key_count; i++) {
    if (is_hidden_pk(i, old_table_arg, old_tbl_def_arg)) {
      old_key_pos[HIDDEN_PK_NAME] = i;
      continue;
    }

    /*
      In case of matching key name, need to check key parts of keys as well,
      in case a simultaneous drop + add is performed, where the key name is the
      same but the key parts are different.

      Example:
      CREATE TABLE t1 (a INT, b INT, KEY ka(a)) ENGINE=RocksDB;
      ALTER TABLE t1 DROP INDEX ka, ADD INDEX ka(b), ALGORITHM=INPLACE;
    */
    if (i >= old_table_arg.s->keys) {
      continue;
    }
    const KEY *const old_key = &old_table_arg.key_info[i];
    const auto &it = new_key_pos.find(old_key->name);
    if (it == new_key_pos.end()) {
      continue;
    }

    KEY *const new_key = &table_arg.key_info[it->second];

    /*
      Check that the key is identical between old and new tables.
      If not, we still need to create a new index.

      The exception is if there is an index changed from unique to non-unique,
      in these cases we don't need to rebuild as they are stored the same way in
      RocksDB.
    */
    bool unique_to_non_unique =
        ((old_key->flags ^ new_key->flags) == HA_NOSAME) &&
        (old_key->flags & HA_NOSAME);

    if (compare_keys(old_key, new_key) && !unique_to_non_unique) {
      continue;
    }

    /* Check to make sure key parts match. */
    if (compare_key_parts(old_key, new_key)) {
      continue;
    }

    old_key_pos[old_key->name] = i;
  }

  DBUG_RETURN(old_key_pos);
}

/* Check to see if two keys are identical. */
int ha_rocksdb::compare_keys(const KEY *const old_key,
                             const KEY *const new_key) const {
  DBUG_ENTER_FUNC();

  assert(old_key != nullptr);
  assert(new_key != nullptr);

  /* Check index name. */
  if (strcmp(old_key->name, new_key->name) != 0) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  /* If index algorithms are different then keys are different. */
  if (old_key->algorithm != new_key->algorithm) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  /* Check that the key is identical between old and new tables.  */
  if ((old_key->flags ^ new_key->flags) & HA_KEYFLAG_MASK) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  /* Check index comment. (for column family changes) */
  std::string old_comment(old_key->comment.str, old_key->comment.length);
  std::string new_comment(new_key->comment.str, new_key->comment.length);
  if (old_comment.compare(new_comment) != 0) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/* Check two keys to ensure that key parts within keys match */
int ha_rocksdb::compare_key_parts(const KEY *const old_key,
                                  const KEY *const new_key) const {
  DBUG_ENTER_FUNC();

  assert(old_key != nullptr);
  assert(new_key != nullptr);

  /* Skip if key parts do not match, as it is a different key */
  if (new_key->user_defined_key_parts != old_key->user_defined_key_parts) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  /* Check to see that key parts themselves match */
  for (uint i = 0; i < old_key->user_defined_key_parts; i++) {
    if (strcmp(old_key->key_part[i].field->field_name,
               new_key->key_part[i].field->field_name) != 0) {
      DBUG_RETURN(HA_EXIT_FAILURE);
    }

    /* Check if prefix index key part length has changed */
    if (old_key->key_part[i].length != new_key->key_part[i].length) {
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
  Create key definition needed for storing data in rocksdb.
  This can be called either during CREATE table or doing ADD index operations.

  @param in
    table_arg     Table with definition
    i             Position of index being created inside table_arg->key_info
    tbl_def_arg   Table def structure being populated
    cf_info       Struct which contains column family information

  @param out
    new_key_def  Newly created index definition.

  @return
    0      - Ok
    other  - error, either given table ddl is not supported by rocksdb or OOM.
*/
int ha_rocksdb::create_key_def(const TABLE &table_arg, uint i,
                               const Rdb_tbl_def &tbl_def_arg,
                               std::shared_ptr<Rdb_key_def> &new_key_def,
                               const struct key_def_cf_info &cf_info,
                               uint64 ttl_duration,
                               const std::string &ttl_column,
                               bool is_dd_tbl /* = false */,
                               bool reserve_index_id /* = false */) const {
  DBUG_ENTER_FUNC();

  assert(new_key_def == nullptr);

  const uint cf_id = cf_info.cf_handle->GetID();
  const auto allocate = [&]() {
    return ddl_manager.get_and_update_next_number(cf_id, is_dd_tbl);
  };
  // The id of an index that INPLACE ADD INDEX builds is reserved until its
  // SST files are ingested (see Rdb_dict_manager::allocate_reserved_index_id).
  const uint index_id =
      reserve_index_id
          ? dict_manager.get_dict_manager_selector_non_const(cf_id)
                ->allocate_reserved_index_id(cf_id, ha_thd(), allocate)
          : allocate();
  DEBUG_SYNC(ha_thd(), "rocksdb_create_key_def_after_index_id_allocated");
  const uint16_t index_dict_version = Rdb_key_def::INDEX_INFO_VERSION_LATEST;
  uchar index_type;
  uint16_t kv_version;

  if (is_hidden_pk(i, table_arg, tbl_def_arg)) {
    index_type = Rdb_key_def::INDEX_TYPE_HIDDEN_PRIMARY;
    kv_version = Rdb_key_def::PRIMARY_FORMAT_VERSION_LATEST;
  } else if (i == table_arg.s->primary_key) {
    index_type = Rdb_key_def::INDEX_TYPE_PRIMARY;
    uint16 pk_latest_version = Rdb_key_def::PRIMARY_FORMAT_VERSION_LATEST;
    kv_version = pk_latest_version;
  } else {
    index_type = Rdb_key_def::INDEX_TYPE_SECONDARY;
    uint16 sk_latest_version = Rdb_key_def::SECONDARY_FORMAT_VERSION_LATEST;
    kv_version = sk_latest_version;
  }

  // Use PRIMARY_FORMAT_VERSION_UPDATE1 here since it is the same value as
  // SECONDARY_FORMAT_VERSION_UPDATE1 so it doesn't matter if this is a
  // primary key or secondary key.
  DBUG_EXECUTE_IF("MYROCKS_LEGACY_VARBINARY_FORMAT", {
    kv_version = Rdb_key_def::PRIMARY_FORMAT_VERSION_UPDATE1;
  });

  DBUG_EXECUTE_IF("MYROCKS_NO_COVERED_BITMAP_FORMAT", {
    if (index_type == Rdb_key_def::INDEX_TYPE_SECONDARY) {
      kv_version = Rdb_key_def::SECONDARY_FORMAT_VERSION_UPDATE2;
    }
  });

  DBUG_EXECUTE_IF("MYROCKS_NO_LEAD_BYTE_VARCHAR_SPACE_PADDED", {
    if (index_type == Rdb_key_def::INDEX_TYPE_SECONDARY) {
      kv_version = Rdb_key_def::SECONDARY_FORMAT_VERSION_TTL;
    } else {
      kv_version = Rdb_key_def::PRIMARY_FORMAT_VERSION_TTL;
    }
  });

  uint32 index_flags = (ttl_duration > 0 ? Rdb_key_def::TTL_FLAG : 0);

  uint32 ttl_rec_offset =
      Rdb_key_def::has_index_flag(index_flags, Rdb_key_def::TTL_FLAG)
          ? Rdb_key_def::calculate_index_flag_offset(index_flags,
                                                     Rdb_key_def::TTL_FLAG)
          : UINT_MAX;

  const char *const key_name = get_key_name(i, table_arg, *m_tbl_def);
  new_key_def = std::make_shared<Rdb_key_def>(
      index_id, i, cf_info.cf_handle, index_dict_version, index_type,
      kv_version, cf_info.is_reverse_cf, cf_info.is_per_partition_cf, key_name,
      Rdb_index_stats(), index_flags, ttl_rec_offset, ttl_duration);

  if (!ttl_column.empty()) {
    new_key_def->m_ttl_column = ttl_column;
  }

  if (new_key_def->extract_partial_index_info(table_arg, tbl_def_arg)) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  // initialize key_def
  new_key_def->setup(table_arg, tbl_def_arg);
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static bool rdb_is_tablename_normalized(const std::string &tablename) {
  return tablename.size() < 2 || (tablename[0] != '.' && tablename[1] != '/');
}

int rdb_normalize_tablename(const std::string &tablename,
                            std::string *const strbuf) {
  assert(strbuf != nullptr);

  if (tablename.size() < 2) {
    assert(0);  // We were not passed table name?
    return HA_ERR_ROCKSDB_INVALID_TABLE;
  }

  size_t pos = tablename.find_last_of('/');
  if (pos == std::string::npos) {
    assert(0);  // We were not passed table name?
    return HA_ERR_ROCKSDB_INVALID_TABLE;
  }

  std::string table_name = tablename.substr(pos + 1);
  std::string schema_name;
  /*
    Special parsing for tmp tables.
    We will return TMP_SCHEMA_NAME for external/internal tmp tables by
    parsing the values passed to tablename from sql layer.

    Below are different tablename for various cases:
    1) Create user table   : tablename = "./<SCHEMA>/<TABLE>"
    2) Alter user table    : tablename = "./<SCHEMA>/#sql_*"
    3) External tmp tables : tablename = "/<TMP_DIRECTORY_PATH>/#sql_*"
    4) Intrinsic tmp tables: tablename = "/<TMP_DIRECTORY_PATH>/#sql_*"
  */
  if (strlen(opt_mysql_tmpdir) < tablename.length() &&
      strncmp(opt_mysql_tmpdir, tablename.c_str(), strlen(opt_mysql_tmpdir)) ==
          0) {
    schema_name = TMP_SCHEMA_NAME;
  } else {
    if (tablename[0] != '.' || tablename[1] != '/') {
      assert(0);
      return HA_ERR_ROCKSDB_INVALID_TABLE;
    }
    schema_name = tablename.substr(2, pos - 2);
  }
  *strbuf = schema_name + "." + table_name;

  return HA_EXIT_SUCCESS;
}

/*
  Check to see if the user's original statement includes foreign key
  references
*/
bool ha_rocksdb::contains_foreign_key(THD *const thd) {
  bool success;
  const char *str = thd->query().str;

  assert(str != nullptr);

  while (*str != '\0') {
    // Scan from our current pos looking for 'FOREIGN'
    str = rdb_find_in_string(str, "FOREIGN", &success);
    if (!success) {
      return false;
    }

    // Skip past the found "FOREIGN'
    str = rdb_check_next_token(&my_charset_bin, str, "FOREIGN", &success);
    assert(success);

    if (!my_isspace(&my_charset_bin, *str)) {
      return false;
    }

    // See if the next token is 'KEY'
    str = rdb_check_next_token(&my_charset_bin, str, "KEY", &success);
    if (!success) {
      continue;
    }

    // See if the next token is '('
    str = rdb_check_next_token(&my_charset_bin, str, "(", &success);
    if (!success) {
      // There is an optional index id after 'FOREIGN KEY', skip it
      str = rdb_skip_id(&my_charset_bin, str);

      // Now check for '(' again
      str = rdb_check_next_token(&my_charset_bin, str, "(", &success);
    }

    // If we have found 'FOREIGN KEY [<word>] (' we can be confident we have
    // a foreign key clause.
    return success;
  }

  // We never found a valid foreign key clause
  return false;
}

/**
  @brief
  splits the normalized table name of <dbname>.<tablename>#P#<part_no> into
  the <dbname>, <tablename> and <part_no> components.

  @param fullname  normalized table name
  @param db        returns database name/table_schema
  @param table     returns table name
  @param partition returns partition suffix if there is one
  @return HA_EXIT_SUCCESS on success, non-zero on failure to split
*/
int rdb_split_normalized_tablename(const std::string &fullname,
                                   std::string *const db,
                                   std::string *const table,
                                   std::string *const partition) {
  assert(!fullname.empty());

#define RDB_PARTITION_STR "#P#"

  /* Normalize returns dbname.tablename. */
  size_t dotpos = fullname.find('.');

  /* Invalid table name? */
  if (dotpos == std::string::npos) {
    return HA_ERR_ROCKSDB_INVALID_TABLE;
  }

  // Table must have a database name associated with it.
  assert(dotpos > 0);

  if (db != nullptr) {
    *db = fullname.substr(0, dotpos);
  }

  dotpos++;

  const size_t partpos =
      fullname.find(RDB_PARTITION_STR, dotpos, strlen(RDB_PARTITION_STR));

  if (partpos != std::string::npos) {
    assert(partpos >= dotpos);

    if (table != nullptr) {
      *table = fullname.substr(dotpos, partpos - dotpos);
    }

    if (partition != nullptr) {
      *partition = fullname.substr(partpos + strlen(RDB_PARTITION_STR));
    }
  } else if (table != nullptr) {
    *table = fullname.substr(dotpos);
  }

  return HA_EXIT_SUCCESS;
}

/*
  Generates the normalized tablename using as many of the given arguments as
  possible. Any of the three arguments to <db>.<table>#P#<partition> can be
  null/empty, but return string will only ever be of the form
  <db>
  <db>.<table>
  <db>.<table>#P#<partition>
  <table>
  <table>#P#<partition>
*/
static void rdb_gen_normalized_tablename(const std::string *db,
                                         const std::string *table,
                                         const std::string *partition,
                                         std::string *fullname) {
  if (!fullname) return;
  fullname->clear();
  if (db && db->length() > 0) *fullname += *db;

  /* If table was not passed in, the partition will be ignored too */
  if (!table || table->length() == 0) return;

  if (fullname->length() > 0) *fullname += ".";
  *fullname += *table;

  if (partition && partition->length() > 0) {
    *fullname += std::string(RDB_PARTITION_STR) + *partition;
  }
}

/*
 Create a table's Rdb_tbl_def and its Rdb_key_defs and store table information
 into MyRocks Data Dictionary
 The method is called during create table/partition, truncate table/partition

 @param table_name             IN      table's name formated as
 'dbname.tablename'
 @param actual_user_table_name IN      actual table name in case
 of alter table copy algorithm
 @param table_arg              IN      sql table
 @param auto_increment_value   IN      specified table's auto increment value

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::create_table(const std::string &table_name,
                             const std::string &actual_user_table_name,
                             const TABLE &table_arg,
                             ulonglong auto_increment_value,
                             const dd::Table *table_def [[maybe_unused]]) {
  DBUG_ENTER_FUNC();

  int err;
  bool is_dd_tbl = dd::get_dictionary()->is_dd_table_name(
      table_arg.s->db.str, table_arg.s->table_name.str);
  DBUG_EXECUTE_IF("simulate_dd_table", { is_dd_tbl = true; });
  auto local_dict_manager = dict_manager.get_dict_manager_selector_non_const(
      is_tmp_table(table_name));
  auto batch = Rdb_dict_manager::begin();

  /* Create table/key descriptions and put them into the data dictionary */
  m_tbl_def = new Rdb_tbl_def(table_name);

  uint n_keys = table_arg.s->keys;

  /*
    If no primary key found, create a hidden PK and place it inside table
    definition
  */
  if (has_hidden_pk(table_arg)) {
    n_keys += 1;
    // reset hidden pk id
    // the starting valid value for hidden pk is 1
    m_tbl_def->m_hidden_pk_val = 1;
  }

  m_key_descr_arr = new std::shared_ptr<Rdb_key_def>[n_keys];
  m_tbl_def->m_key_count = n_keys;
  m_tbl_def->m_pk_index = table_arg.s->primary_key;
  m_tbl_def->m_key_descr_arr = m_key_descr_arr;

  err =
      create_key_defs(table_arg, *m_tbl_def, actual_user_table_name, is_dd_tbl);
  if (err != HA_EXIT_SUCCESS) {
    goto error;
  }

  m_pk_descr = m_key_descr_arr[pk_index(table_arg, *m_tbl_def)];

  // Rows of the new table must not land between the key ranges of older
  // indexes and of an INPLACE ADD INDEX that has not ingested its files yet
  // (PS-11842): wait until such index builds with lower index ids finish.
  if (!is_dd_tbl) {
    for (uint i = 0; i < n_keys; i++) {
      const GL_INDEX_ID gl_index_id = m_key_descr_arr[i]->get_gl_index_id();
      if (dict_manager.get_dict_manager_selector_non_const(gl_index_id.cf_id)
              ->wait_for_lower_reserved_index_ids(gl_index_id, ha_thd(),
                                                  ha_thd())) {
        err = HA_ERR_QUERY_INTERRUPTED;
        goto error;
      }
    }
  }

  if (auto_increment_value) {
    m_tbl_def->m_auto_incr_val = auto_increment_value;
    const auto s = local_dict_manager->put_auto_incr_val(
        batch, m_tbl_def->get_autoincr_gl_index_id(),
        m_tbl_def->m_auto_incr_val);
    if (!s.ok()) {
      goto error;
    }
  }

  DBUG_EXECUTE_IF("rocksdb_create_table", {
    THD *const thd = my_core::thd_get_current_thd();
    static constexpr char act[] =
        "now signal ready_to_mark_cf_dropped_in_create_table "
        "wait_for mark_cf_dropped_done_in_create_table";
    assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
  });

  {
    std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
    err = ddl_manager.put_and_write(m_tbl_def, batch);
    if (err != HA_EXIT_SUCCESS) {
      goto error;
    }

    err = local_dict_manager->commit(batch);
    if (err != HA_EXIT_SUCCESS) {
      goto error;
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);

error:
  /* Delete what we have allocated so far */
  delete m_tbl_def;
  m_tbl_def = nullptr;
  m_key_descr_arr = nullptr;

  DBUG_RETURN(err);
}

/**
  @brief
  create() is called to create a table. The variable name will have the name
  of the table.

  @details
  When create() is called you do not need to worry about
  opening the table. Also, the DD table have already been
  created so adjusting create_info is not necessary.

  Called from handle.cc by ha_create_table().

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)

  @see
  ha_create_table() in handle.cc
*/

int ha_rocksdb::create(const char *const name, TABLE *const table_arg,
                       HA_CREATE_INFO *const create_info,
                       dd::Table *table_def) {
  DBUG_ENTER_FUNC();

  assert(table_arg != nullptr);
  assert(create_info != nullptr);

  if (unlikely(create_info->data_file_name)) {
    // DATA DIRECTORY is used to create tables under a specific location
    // outside the MySQL data directory. We don't support this for MyRocks.
    // The `rocksdb_datadir` setting should be used to configure RocksDB data
    // directory.
    DBUG_RETURN(HA_ERR_ROCKSDB_TABLE_DATA_DIRECTORY_NOT_SUPPORTED);
  }

  if (unlikely(create_info->index_file_name)) {
    // Similar check for INDEX DIRECTORY as well.
    DBUG_RETURN(HA_ERR_ROCKSDB_TABLE_INDEX_DIRECTORY_NOT_SUPPORTED);
  }

  if (unlikely(create_info->tablespace)) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "TABLESPACEs for the RocksDB storage engine");
    DBUG_RETURN(HA_WRONG_CREATE_OPTION);
  }

  if (unlikely(create_info->compress.length)) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "InnoDB page COMPRESSION for the RocksDB storage engine");
    DBUG_RETURN(HA_WRONG_CREATE_OPTION);
  }

  if (unlikely(create_info->options & HA_LEX_CREATE_TMP_TABLE) &&
      !rocksdb_enable_tmp_table) {
    my_error(ER_ILLEGAL_HA_CREATE_OPTION, MYF(0),
             ha_resolve_storage_engine_name(create_info->db_type), "TEMPORARY");
    DBUG_RETURN(HA_ERR_ROCKSDB_INVALID_TABLE);
  }

  int err;
  /*
    Construct dbname.tablename ourselves, because parititioning
    passes strings like "./test/t14#P#p0" for individual partitions,
    while table_arg->s->table_name has none of that.
  */
  std::string str;
  err = rdb_normalize_tablename(name, &str);
  if (err != HA_EXIT_SUCCESS) {
    DBUG_RETURN(err);
  }

  // FOREIGN KEY isn't supported yet
  THD *const thd = my_core::thd_get_current_thd();
  if (contains_foreign_key(thd)) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "FOREIGN KEY for the RocksDB storage engine");
    DBUG_RETURN(HA_ERR_UNSUPPORTED);
  }

  // Check whether Data Dictionary contain information

  // myrocks only admits DYNAMIC format, handle error based on
  // rocksdb_invalid_create_option_action
  if (create_info->row_type != ROW_TYPE_DEFAULT &&
      create_info->row_type != ROW_TYPE_NOT_USED &&
      create_info->row_type != ROW_TYPE_DYNAMIC) {
    switch (rocksdb_invalid_create_option_action) {
      case invalid_create_option_action::LOG:
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "RocksDB only uses DYNAMIC row format, will ignore "
                        "custom setting for row format");
        break;
      case invalid_create_option_action::PUSH_WARNING:
        push_warning_printf(thd, Sql_condition::SL_WARNING,
                            ER_CANT_CREATE_TABLE,
                            "RocksDB only uses DYNAMIC row format, will ignore "
                            "custom setting for row format");
        break;
      case invalid_create_option_action::PUSH_ERROR:
        my_error(ER_CANT_CREATE_TABLE, MYF(0), str.c_str(),
                 HA_WRONG_CREATE_OPTION,
                 "RocksDB only uses DYNAMIC row format");
        DBUG_RETURN(HA_WRONG_CREATE_OPTION);
    }
  }

  Rdb_tbl_def *old_tbl = ddl_manager.find(str);
  if (old_tbl != nullptr) {
    if (thd->lex->sql_command == SQLCOM_TRUNCATE) {
      DBUG_RETURN(truncate_table(old_tbl, create_info->actual_user_table_name,
                                 table_arg, create_info->auto_increment_value,
                                 table_def));
    } else {
      my_error(ER_METADATA_INCONSISTENCY, MYF(0), str.c_str());
      DBUG_RETURN(handle_rocksdb_corrupt_data_error(ha_thd()));
    }
  }
  DBUG_RETURN(create_table(str, create_info->actual_user_table_name, *table_arg,
                           create_info->auto_increment_value, table_def));
}

/*
  Fast truncates a table by renaming the old table, creating a new one and
  restoring or deleting the old table based on the results from creation.

  @param tbl_def               IN      MyRocks's table structure
  @param actual_user_table_name IN     actual table name in case
  @param table_arg             IN      sql table
  @param auto_increment_value  IN      specified table's auto increment value

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::truncate_table(Rdb_tbl_def *tbl_def_arg,
                               const std::string &actual_user_table_name,
                               TABLE *table_arg, ulonglong auto_increment_value,
                               dd::Table *table_def) {
  DBUG_ENTER_FUNC();

  /*
    Fast table truncation involves deleting the table and then recreating
    it. However, it is possible recreating the table fails. In this case, a
    table inconsistency might result between SQL and MyRocks where MyRocks is
    missing a table. Since table creation involves modifying keys with the
    original table name, renaming the original table first, and then renaming
    it back in case of creation failure can help restore the pre-truncation
    state.

    If the server were to crash during truncation, the system will end up with
    an inconsistency. Future changes for atomic ddl will resolve this. For now,
    if there are any truncation renamed tables found during startup, MyRocks
    will automatically remove them.
  */
  std::string orig_tablename = tbl_def_arg->full_tablename();
  std::string dbname, tblname, partition;

  /*
    Rename the table in the data dictionary. Since this thread should be
    holding the MDL for this tablename, it is safe to perform these renames
    should be locked via MDL, no other process thread be able to access this
    table.
  */
  int err = rdb_split_normalized_tablename(orig_tablename, &dbname, &tblname,
                                           &partition);
  assert(err == 0);
  if (err != HA_EXIT_SUCCESS) DBUG_RETURN(err);
  tblname = std::string(TRUNCATE_TABLE_PREFIX) + tblname;

  std::string tmp_tablename;
  rdb_gen_normalized_tablename(&dbname, &tblname, &partition, &tmp_tablename);

  err = rename_table(orig_tablename.c_str(), tmp_tablename.c_str(), table_def,
                     table_def);
  if (err != HA_EXIT_SUCCESS) DBUG_RETURN(err);

  /*
    Attempt to create the table. If this succeeds, then drop the old table.
    Otherwise, try to restore it.
  */
  err = create_table(orig_tablename, actual_user_table_name, *table_arg,
                     auto_increment_value, table_def);
  bool should_remove_old_table = true;

  /* Restore the old table being truncated if creating the new table failed */
  if (err != HA_EXIT_SUCCESS) {
    int rename_err = rename_table(tmp_tablename.c_str(), orig_tablename.c_str(),
                                  table_def, table_def);

    /*
      If the rename also fails, we are out of options, but at least try to drop
      the old table contents.
    */
    if (rename_err == HA_EXIT_SUCCESS) {
      should_remove_old_table = false;
    } else {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failure during truncation of table %s "
                      "being renamed from %s",
                      orig_tablename.c_str(), tmp_tablename.c_str());
      err = rename_err;
    }
  }

  /*
    Since the table was successfully truncated or the name restore failed, no
    error should be returned at this point from trying to delete the old
    table. If the delete_table fails, log it instead.
  */
  Rdb_tbl_def *old_tbl_def = ddl_manager.find(tmp_tablename);
  if (should_remove_old_table && old_tbl_def) {
    m_tbl_def = old_tbl_def;
    if (delete_table(old_tbl_def) != HA_EXIT_SUCCESS) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failure when trying to drop table %s during "
                      "truncation of table %s",
                      tmp_tablename.c_str(), orig_tablename.c_str());
    }
  }

  /* Update the local m_tbl_def reference */
  m_tbl_def = ddl_manager.find(orig_tablename);
  m_converter.reset(
      new Rdb_converter(ha_thd(), m_tbl_def, table_arg, table_def));
  DBUG_RETURN(err);
}

/**
  @note
  This function is used only when the table has not yet been opened, and
  keyread_allowed bitmap doesn't have the correct values yet.

  See comment in ha_rocksdb::index_flags() for details.
*/

bool ha_rocksdb::check_keyread_allowed(bool &pk_can_be_decoded,
                                       const TABLE_SHARE *, uint, uint, bool) {
  /*
    (TODO) Remove this function and index version checks, Also remove return
    code from Rdb_field_packing:setup() and remove the changes for '[mysql80]
    Issue #108: Index-only scans do not work for partitioned tables and
    extended keys'.

    For the cases of `create table t1 (a varchar(64), key (a(32)))`
    and text/blob key columns, the sql layer seems to handle them
    correctly regarding using index. InnoDB also seems to return
    HA_KEYREAD_ONLY for these cases.
  */
  pk_can_be_decoded = true;
  return true;
}

/**
  @note
    The problem with this function is that SQL layer calls it, when
     - the table has not been yet opened (no ::open() call done)
     - this->table_share already exists, but it is in the process of being
       filled, so some of fields are still NULL.
     - In particular, table_share->key_info[inx].key_part[] is filled only up
       to part #part. Subsequent key parts are not yet filled.

    To complicate things further, SQL layer will call index_flags() with
    all_parts=true. Essentially, we're asked to provide flags for reading
    keyparts whose datatype is not yet known.

    We walk around this problem by using check_keyread_allowed(), which uses
    table_share object and is careful not to step on unitialized data.

    When we get a call with all_parts=true, we try to analyze all parts but
    ignore those that have key_part->field==nullptr (these are not initialized
    yet).
*/

ulong ha_rocksdb::index_flags(bool &pk_can_be_decoded,
                              const TABLE_SHARE *table_share, uint inx,
                              uint part, bool all_parts) {
  DBUG_ENTER_FUNC();

  ulong base_flags = HA_READ_NEXT |  // doesn't seem to be used
                     HA_READ_ORDER | HA_READ_RANGE | HA_READ_PREV;
  bool res = check_keyread_allowed(pk_can_be_decoded, table_share, inx, part,
                                   all_parts);
  if (res) base_flags |= HA_KEYREAD_ONLY;

  if (inx == table_share->primary_key) {
    /*
      Index-only reads on primary key are the same as table scan for us. Still,
      we need to explicitly "allow" them, otherwise SQL layer will miss some
      plans.
    */
    base_flags |= HA_KEYREAD_ONLY;
  } else if (res) {
    /* We can do ICP only if we are able to decode the key (res == true) */
    /*
      We can Index Condition Pushdown any key except the primary. With primary
      key, we get (pk, record) pair immediately, there is no place to put the
      ICP check.
    */
    base_flags |= HA_DO_INDEX_COND_PUSHDOWN;
  }

  DBUG_RETURN(base_flags);
}

ulong ha_rocksdb::index_flags(uint inx, uint part, bool all_parts) const {
  return index_flags(m_pk_can_be_decoded, table_share, inx, part, all_parts);
}

/**
  @brief
  Read from primary key if secondary key is not covering.

  @details
  m_scan_it points at the index key-value pair that we should read the (pk,row)
  pair for.
*/
int ha_rocksdb::secondary_index_read(const int keyno, uchar *const buf,
                                     const rocksdb::Slice *key,
                                     const rocksdb::Slice *value,
                                     bool *skip_row) {
  DBUG_TRACE;
  assert(buf != nullptr);
  assert(table != nullptr);

  int rc = 0;
  const Rdb_key_def &kd = *m_key_descr_arr[keyno];

#ifndef NDEBUG
  bool save_keyread_only = m_keyread_only;
  DBUG_EXECUTE_IF("dbug.rocksdb.HA_EXTRA_KEYREAD", { m_keyread_only = true; });
#endif
  bool covered_lookup =
      (m_keyread_only && kd.can_cover_lookup()) ||
      kd.covers_lookup(value, m_converter->get_lookup_bitmap());
#ifndef NDEBUG
  m_keyread_only = save_keyread_only;
#endif

  if (covered_lookup && m_lock_rows == RDB_LOCK_NONE) {
    inc_covered_sk_lookup();
  } else {
    DEBUG_SYNC(ha_thd(), "rocksdb_concurrent_upd_or_delete_sk");
    rc = get_row_by_rowid(buf, m_last_rowkey.ptr(), m_last_rowkey.length(),
                          skip_row);

    if (skip_row && *skip_row) goto done;

    if (m_lock_rows != RDB_LOCK_NONE &&
        (my_core::thd_tx_isolation(ha_thd()) == ISO_READ_COMMITTED)) {
      /*
        At this point, buf contains `row`, read via the primary key
        generated from the secondary key (saved onto
        m_last_rowkey in the calling function)

        Next step, we recreate secondary key from the newly read `row`, and
        compare with secondary key send by caller as `key`
      */

      longlong hidden_pk_id = 0;
      if (has_hidden_pk(*table) &&
          (rc = read_hidden_pk_id_from_rowkey(&hidden_pk_id))) {
        goto done;
      }

      const uint new_packed_size =
          kd.pack_record(table, m_pack_buffer, buf, m_sk_packed_tuple_updated,
                         nullptr, 0, hidden_pk_id, 0, nullptr, 0);
      const rocksdb::Slice updated_key(
          reinterpret_cast<char *>(m_sk_packed_tuple_updated), new_packed_size);

      if (updated_key.compare(*key)) {
        /*
           This catches the situation where the secondary key in an ongoing
           locking read differs from the secondary key the row read via the
           primary key.

           This would happen if there's a parallel connection that has updated
           this same row after the secondary key is read, but before the primary
           key is fetched.

           If we return this row in spite of the changed key, then we get
           incorrect behaviour depending on the scenario. For point queries, we
           will return rows that don't match the query. For range scans, the
           other sql iterator code will exit (EOF) prematurely due to the
           secondar key value not falling within the scan range, signifying that
           the range scan is over, even though there are in fact matching keys
           left.

           By returning HA_ERR_KEY_NOT_FOUND here, range queries can skip over
           the problematic row, continue and cover all remaining matching rows.
           This works in conjunction with should_skip_invalidated_record().
           Point queries will just return empty result set.

        */

        rc = HA_ERR_KEY_NOT_FOUND;
      }
    }
  }

done:
  return rc;
}

/*
   See storage/rocksdb/rocksdb-range-access.txt for description of how MySQL
   index navigation commands are converted into RocksDB lookup commands.

   MyRocks needs to decide whether prefix bloom filter can be used or not.
   To decide to use prefix bloom filter or not, calculating equal condition
   length is needed. On equal lookups (find_flag == HA_READ_KEY_EXACT), equal
   condition length is the same as rocksdb::Slice.size() of the start key.
   On range scan, equal condition length is MIN(start_key, end_key) of the
   rocksdb::Slice expression, where end_key is taken from end_range.

   @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_read_intern(uchar *const buf, const uchar *const key,
                                  key_part_map keypart_map,
                                  enum ha_rkey_function find_flag) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  int rc = 0;
  table->set_no_row();

  THD *thd = ha_thd();
  DEBUG_SYNC(thd, "rocksdb.check_flags_iri");
  if (thd && thd->killed) {
    rc = HA_ERR_QUERY_INTERRUPTED;
    DBUG_RETURN(rc);
  }

  switch (find_flag) {
    case HA_READ_KEY_EXACT:
    case HA_READ_AFTER_KEY:
    case HA_READ_KEY_OR_NEXT:
    case HA_READ_BEFORE_KEY:
    case HA_READ_PREFIX_LAST:
    case HA_READ_PREFIX_LAST_OR_PREV:
      break;
    default:
      DBUG_RETURN(HA_ERR_UNSUPPORTED);
  }

  const Rdb_key_def &kd = *m_key_descr_arr[active_index_pos()];
  bool using_full_key = false;
  m_full_key_lookup = false;

  uint packed_size;

  if (!key) {
    // If no key is passed in, then we are doing a full index scan.
    //
    // Just use current index id as the search key.
    kd.get_infimum_key(m_sk_packed_tuple, &packed_size);
  } else {
    const uint actual_key_parts = kd.get_key_parts();
    using_full_key = is_using_full_key(keypart_map, actual_key_parts);
    /*
      Handle some special cases when we do exact key lookups.
    */
    if (find_flag == HA_READ_KEY_EXACT && using_full_key) {
      if (active_index == table->s->primary_key) {
        /*
          Equality lookup over primary key, using full tuple.
          This is a special case, use DB::Get.
          */
        const uint size = kd.pack_index_tuple(
            table, m_pack_buffer, m_pk_packed_tuple, key, keypart_map);
        bool skip_lookup = is_blind_delete_enabled();
        /* TODO(yzha) - row stats are gone in 8.0
        stats.rows_requested++; */

        rc = get_row_by_rowid(buf, m_pk_packed_tuple, size, nullptr,
                              skip_lookup, false);
        if (!rc && !skip_lookup) {
          /* TODO(yzha) - row stats are gone in 8.0
            stats.rows_read++;
            stats.rows_index_first++; */
          update_row_stats(ROWS_READ);
        }
        /*
          If the SQL layer calls index_read_map, it expects the iterator to be
          positioned accordingly, so that next/prev can work as expected. In
          this case, we calling DB::Get directly without positioning an
          iterator, so it is incorrect for the SQL layer to be calling
          next/prev anyway. To avoid correctness issues, just free the
          iterator.
        */
        m_full_key_lookup = true;
        m_iterator->reset();
        DBUG_RETURN(rc);
      } else {
        /*
          The SQL layer sometimes sets HA_WHOLE_KEY for secondary keys lookups,
          even though it may not include extended keys.

          Adjust keypart_map so that we get the correct packing.
        */
        if (keypart_map == HA_WHOLE_KEY) {
          uint avail_key_parts = 0;
          calculate_key_len(table, active_index, keypart_map, &avail_key_parts);
          keypart_map = make_prev_keypart_map(avail_key_parts);
          using_full_key = is_using_full_key(keypart_map, actual_key_parts);
        }

        if (table->key_info[active_index].flags & HA_NOSAME &&
            m_insert_with_update && m_dup_key_found &&
            active_index == m_dupp_errkey) {
          /*
            We are in INSERT ... ON DUPLICATE KEY UPDATE, and this is a read
            that SQL layer does to read the duplicate key.
            Its rowid is saved in m_last_rowkey. Get the full record and
            return it.
          */

#ifndef NDEBUG
          packed_size = kd.pack_index_tuple(
              table, m_pack_buffer, m_sk_packed_tuple, key, keypart_map);
          assert(m_dup_key_tuple.length() >= packed_size);
          assert(memcmp(m_dup_key_tuple.ptr(), m_sk_packed_tuple,
                        packed_size) == 0);
#endif

          rc = get_row_by_rowid(buf, m_last_rowkey.ptr(),
                                m_last_rowkey.length());
          m_iterator->reset();
          DBUG_RETURN(rc);
        }

        if (using_full_key) {
          packed_size = kd.pack_index_tuple(
              table, m_pack_buffer, m_sk_packed_tuple, key, keypart_map);
          rocksdb::Slice key_slice(
              reinterpret_cast<const char *>(m_sk_packed_tuple), packed_size);

          rc = get_row_by_sk(buf, kd, &key_slice);

          if (!rc) {
            /* TODO(yzha) - row stats are gone in 8.0
              stats.rows_read++;
              stats.rows_index_first++; */
            update_row_stats(ROWS_READ);
          }

          m_full_key_lookup = true;
          m_iterator->reset();
          DBUG_RETURN(rc);
        }
      }
    }

    packed_size = kd.pack_index_tuple(table, m_pack_buffer, m_sk_packed_tuple,
                                      key, keypart_map);
  }

  rocksdb::Slice slice(reinterpret_cast<const char *>(m_sk_packed_tuple),
                       packed_size);

  rocksdb::Slice end_slice;
  if (end_range && find_flag != HA_READ_KEY_EXACT &&
      find_flag != HA_READ_PREFIX_LAST) {
    uint end_key_packed_size = 0;
    end_key_packed_size =
        kd.pack_index_tuple(table, m_pack_buffer, m_end_key_packed_tuple,
                            end_range->key, end_range->keypart_map);
    end_slice =
        rocksdb::Slice((char *)m_end_key_packed_tuple, end_key_packed_size);
  }

  Rdb_transaction *const tx = get_or_create_tx(table->in_use);
  const bool is_new_snapshot = !tx->has_snapshot();

  // Loop as long as we get a deadlock error AND we end up creating the
  // snapshot here (i.e. it did not exist prior to this)
  for (;;) {
    DEBUG_SYNC(thd, "rocksdb.check_flags_iri_scan");
    if (thd && thd->killed) {
      rc = HA_ERR_QUERY_INTERRUPTED;
      break;
    }
    /*
      This will open the iterator and position it at a record that's equal or
      greater than the lookup tuple.
    */
    rc = m_iterator->seek(find_flag, slice, using_full_key, end_slice);

    if (rc) {
      break;
    }

    /*
      Now get the data for the row into 'buf'.  If we were using a primary key
      then we have all the rows we need.  For a secondary key we now need to
      lookup the primary key.
    */
    bool direction = (find_flag == HA_READ_KEY_EXACT) ||
                     (find_flag == HA_READ_AFTER_KEY) ||
                     (find_flag == HA_READ_KEY_OR_NEXT);
    rc = index_next_with_direction_intern(buf, direction, true);

    if (!should_recreate_snapshot(rc, is_new_snapshot)) {
      break; /* Exit the loop */
    }

    // release the snapshot and iterator so they will be regenerated
    tx->release_snapshot();
    m_iterator->reset();
  }

  if (!rc) {
    /* TODO(yzha) - row stats are gone in 8.0
    stats.rows_index_first++;
    stats.rows_index_next--; */
  }

  DBUG_RETURN(rc);
}

/*
   See storage/rocksdb/rocksdb-range-access.txt for description of how MySQL
   index navigation commands are converted into RocksDB lookup commands.

   MyRocks needs to decide whether prefix bloom filter can be used or not.
   To decide to use prefix bloom filter or not, calculating equal condition
   length is needed. On equal lookups (find_flag == HA_READ_KEY_EXACT), equal
   condition length is the same as rocksdb::Slice.size() of the start key.
   On range scan, equal condition length is MIN(start_key, end_key) of the
   rocksdb::Slice expression, where end_key is taken from end_range.

   @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_read_map(uchar *const buf, const uchar *const key,
                               key_part_map keypart_map,
                               enum ha_rkey_function find_flag) {
  DBUG_ENTER_FUNC();
  ha_statistic_increment(&System_status_var::ha_read_key_count);

  int rc = index_read_intern(buf, key, keypart_map, find_flag);

  // The SQL layer generally expects HA_ERR_KEY_NOT_FOUND for this call.
  if (rc == HA_ERR_END_OF_FILE) {
    rc = HA_ERR_KEY_NOT_FOUND;
  }

  DBUG_RETURN(rc);
}

/**
   @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_read_last_map(uchar *const buf, const uchar *const key,
                                    key_part_map keypart_map) {
  DBUG_ENTER_FUNC();

  DBUG_RETURN(index_read_map(buf, key, keypart_map, HA_READ_PREFIX_LAST));
}

/**
   @return
    HA_ADMIN_OK      OK
    other            HA_ADMIN error code
*/
int ha_rocksdb::check(THD *const thd, HA_CHECK_OPT *const check_opt) {
  DBUG_ENTER_FUNC();

  assert(thd != nullptr);
  assert(check_opt != nullptr);

  const uint pk = table->s->primary_key;
  String rowkey_copy;
  String sec_key_copy;
  const char *const table_name = table->s->table_name.str;

  // Only when debugging: don't use snapshot when reading
  // Rdb_transaction *tx= get_or_create_tx(table->in_use);
  // tx->snapshot= nullptr;

  bool save_verify_row_debug_checksums =
      m_converter->get_verify_row_debug_checksums();
  m_converter->set_verify_row_debug_checksums(true);
  /* For each secondary index, check that we can get a PK value from it */
  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "CHECKTABLE %s: Checking table %s", table_name, table_name);
  ha_rows row_checksums_at_start = 0;  // set/used iff first_index==true
  ha_rows row_checksums = ha_rows(-1);
  bool first_index = true;

  for (uint keyno = 0; keyno < table->s->keys; keyno++) {
    if (keyno != pk) {
      extra(HA_EXTRA_KEYREAD);
      ha_index_init(keyno, true);
      ha_rows rows = 0;
      m_validated_checksums = 0;
      if (first_index) {
        row_checksums_at_start = m_converter->get_row_checksums_checked();
      }
      int res;
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "CHECKTABLE %s:   Checking index %s", table_name,
                      table->key_info[keyno].name);
      while (1) {
        if (!rows) {
          res = index_first(table->record[0]);
        } else {
          res = index_next(table->record[0]);
        }

        if (res == HA_ERR_END_OF_FILE) break;
        if (res) {
          // error
          LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                          "CHECKTABLE %s:   .. row %lld: index scan error %d",
                          table_name, rows, res);
          goto error;
        }
        rocksdb::Slice key = m_iterator->key();
        sec_key_copy.copy(key.data(), key.size(), &my_charset_bin);
        rowkey_copy.copy(m_last_rowkey.ptr(), m_last_rowkey.length(),
                         &my_charset_bin);

        if ((res = get_row_by_rowid(table->record[0], rowkey_copy.ptr(),
                                    rowkey_copy.length()))) {
          LogPluginErrMsg(
              ERROR_LEVEL, ER_LOG_PRINTF_MSG,
              "CHECKTABLE %s:   .. row %lld: failed to fetch row by rowid",
              table_name, rows);
          goto error;
        }

        longlong hidden_pk_id = 0;
        if (has_hidden_pk(*table) &&
            read_hidden_pk_id_from_rowkey(&hidden_pk_id)) {
          goto error;
        }

        /* Check if we get the same PK value */
        uint packed_size = m_pk_descr->pack_record(
            table, m_pack_buffer, table->record[0], m_pk_packed_tuple, nullptr,
            false, hidden_pk_id);
        if (packed_size != rowkey_copy.length() ||
            memcmp(m_pk_packed_tuple, rowkey_copy.ptr(), packed_size)) {
          LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                          "CHECKTABLE %s:   .. row %lld: PK value mismatch",
                          table_name, rows);
          goto print_and_error;
        }

        /* Check if we get the same secondary key value */
        packed_size = m_key_descr_arr[keyno]->pack_record(
            table, m_pack_buffer, table->record[0], m_sk_packed_tuple,
            &m_sk_tails, false, hidden_pk_id);
        if (packed_size != sec_key_copy.length() ||
            memcmp(m_sk_packed_tuple, sec_key_copy.ptr(), packed_size)) {
          LogPluginErrMsg(
              ERROR_LEVEL, ER_LOG_PRINTF_MSG,
              "CHECKTABLE %s:   .. row %lld: secondary index value mismatch",
              table_name, rows);
          goto print_and_error;
        }
        rows++;
        continue;

      print_and_error : {
        std::string buf;
        buf = rdb_hexdump(rowkey_copy.ptr(), rowkey_copy.length());
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "CHECKTABLE %s:   rowkey: %s", table_name, buf.c_str());

        buf = rdb_hexdump(m_retrieved_record.data(), m_retrieved_record.size());
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "CHECKTABLE %s:   record: %s", table_name, buf.c_str());

        buf = rdb_hexdump(sec_key_copy.ptr(), sec_key_copy.length());
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "CHECKTABLE %s:   index: %s", table_name, buf.c_str());

        goto error;
      }
      }
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "CHECKTABLE %s:   ... %lld index entries checked (%lld "
                      "had checksums)",
                      table_name, rows, m_validated_checksums);

      if (first_index) {
        row_checksums =
            m_converter->get_row_checksums_checked() - row_checksums_at_start;
        first_index = false;
      }
      ha_index_end();
    }
  }
  if (row_checksums != ha_rows(-1)) {
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "CHECKTABLE %s:   %lld table records had checksums",
                    table_name, row_checksums);
  }
  extra(HA_EXTRA_NO_KEYREAD);

  m_converter->set_verify_row_debug_checksums(save_verify_row_debug_checksums);
  /*
    TODO: we should check also for PK records that are missing in the secondary
    indexes.
    For that, need to walk through the PK and check that every PK record has a
    proper counterpart in each secondary index.
  */
  DBUG_RETURN(HA_ADMIN_OK);
error:
  m_converter->set_verify_row_debug_checksums(save_verify_row_debug_checksums);
  ha_index_or_rnd_end();
  extra(HA_EXTRA_NO_KEYREAD);

  DBUG_RETURN(HA_ADMIN_CORRUPT);
}

static void dbug_dump_str(FILE *const out, const char *const str, int len) {
  fprintf(out, "\"");
  for (int i = 0; i < len; i++) {
    if (str[i] > 32) {
      fprintf(out, "%c", str[i]);
    } else {
      fprintf(out, "\\%d", str[i]);
    }
  }
  fprintf(out, "\"");
}

/*
  Debugging help: dump the whole database into a human-readable file.
  Usage:
    dbug_dump_database(rdb);
*/

void dbug_dump_database(rocksdb::DB *const db) {
  FILE *const out = fopen("/tmp/rocksdb.dump", "wt");
  if (!out) return;

  rocksdb::Iterator *it = db->NewIterator(rocksdb::ReadOptions());
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    rocksdb::Slice key = it->key();
    rocksdb::Slice val = it->value();
    dbug_dump_str(out, key.data(), key.size());
    fprintf(out, " -> ");
    dbug_dump_str(out, val.data(), val.size());
    fprintf(out, "\n");
  }

  delete it;
  fclose(out);
}

rocksdb::Status ha_rocksdb::get_for_update(Rdb_transaction *const tx,
                                           const Rdb_key_def &key_descr,
                                           const rocksdb::Slice &key) const {
  assert(m_lock_rows != RDB_LOCK_NONE);

  bool exclusive = m_lock_rows != RDB_LOCK_READ;
  bool skip_wait =
      m_locked_row_action == THR_NOWAIT || m_locked_row_action == THR_SKIP;
  return rdb_tx_get_for_update(tx, key_descr, key, nullptr, exclusive,
                               skip_wait);
}

bool ha_rocksdb::is_blind_delete_enabled() {
  THD *thd = ha_thd();
  return (THDVAR(thd, blind_delete_primary_key) &&
          thd->lex->sql_command == SQLCOM_DELETE &&
          thd->lex->table_count == 1 && table->s->keys == 1 &&
          !has_hidden_pk(*table) && !thd->rli_slave);
}

/*
  Given a rowid (i.e. packed PK) as a parameter, get the record.

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/

int ha_rocksdb::get_row_by_rowid(uchar *const buf, const char *const rowid,
                                 const uint rowid_size, bool *skip_row,
                                 const bool skip_lookup,
                                 const bool skip_ttl_check) {
  DBUG_ENTER_FUNC();

  assert(buf != nullptr);
  assert(rowid != nullptr);
  assert(table != nullptr);

  int rc;

  if (skip_row) {
    *skip_row = false;
  }

  rocksdb::Slice key_slice(rowid, rowid_size);

  Rdb_transaction *const tx = get_or_create_tx(table->in_use);
  assert(tx != nullptr);

  DEBUG_SYNC(ha_thd(), "rocksdb.get_row_by_rowid");
  DBUG_EXECUTE_IF("dbug.rocksdb.get_row_by_rowid", {
    THD *thd = ha_thd();
    static constexpr char act[] =
        "now signal Reached "
        "wait_for signal.rocksdb.get_row_by_rowid_let_running";
    assert(opt_debug_sync_timeout > 0);
    assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
  };);

  /* Pretend row found without looking up */
  if (skip_lookup) {
    update_row_stats(ROWS_DELETED_BLIND);
    m_last_rowkey.copy((const char *)rowid, rowid_size, &my_charset_bin);
    DBUG_RETURN(0);
  }

  if (m_insert_with_update && m_dup_key_found &&
      m_pk_descr->get_keyno() == m_dupp_errkey) {
    assert(m_lock_rows == RDB_LOCK_WRITE);
    assert(m_dup_key_tuple.length() == key_slice.size());
    assert(memcmp(m_dup_key_tuple.ptr(), key_slice.data(), key_slice.size()) ==
           0);

    // We have stored the record with duplicate key in
    // m_dup_key_retrieved_record during write_row already, so just move it
    // over.
    m_retrieved_record = std::move(m_dup_key_retrieved_record);
    rc = HA_EXIT_SUCCESS;
  } else {
    tx->acquire_snapshot(tx->can_acquire_snapshot_without_conflicts());
    bool skip_wait =
        m_locked_row_action == THR_NOWAIT || m_locked_row_action == THR_SKIP;
    rc = get_pk_iterator()->get(&key_slice, &m_retrieved_record, m_lock_rows,
                                skip_ttl_check, skip_wait);
  }

  if (!rc) {
    m_last_rowkey.copy((const char *)rowid, rowid_size, &my_charset_bin);
    rc = convert_record_from_storage_format(&key_slice, buf);

    if (rc) {
      DBUG_RETURN(rc);
    }

    rc = fill_virtual_columns();
  } else if (should_skip_locked_record(rc)) {
    if (skip_row) {
      *skip_row = true;
    }
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  /*
    Note: we don't need to unlock the row. It is intentional that we keep
    locks on rows that don't exist.
  */
  DBUG_RETURN(rc);
}

int ha_rocksdb::records(ha_rows *num_rows) {
  if (m_lock_rows == RDB_LOCK_NONE) {
    // SELECT COUNT(*) without locking, fast path
    m_iteration_only = true;
    auto iteration_guard =
        create_scope_guard([this]() { m_iteration_only = false; });
    return handler::records(num_rows);
  } else {
    // SELECT COUNT(*) with locking, slow path
    return handler::records(num_rows);
  }
}

int ha_rocksdb::records_from_index(ha_rows *num_rows, uint index) {
  if (m_lock_rows == RDB_LOCK_NONE) {
    // SELECT COUNT(*) without locking, fast path
    m_iteration_only = true;
    auto iteration_guard =
        create_scope_guard([this]() { m_iteration_only = false; });
    return handler::records_from_index(num_rows, index);
  } else {
    // SELECT COUNT(*) with locking, slow path
    return handler::records_from_index(num_rows, index);
  }
}

/*
  The analagous function to ha_rocksdb::get_row_by_rowid for performing
  secondary key lookups.

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::get_row_by_sk(uchar *buf, const Rdb_key_def &kd,
                              const rocksdb::Slice *key) {
  DBUG_ENTER_FUNC();

  THD *thd = ha_thd();
  if (thd && thd->killed) {
    DBUG_RETURN(HA_ERR_QUERY_INTERRUPTED);
  }

  Rdb_transaction *const tx = get_tx_from_thd(thd);
  assert(tx != nullptr);

  tx->acquire_snapshot(true /* acquire_now */);

  int rc = m_iterator->get(key, &m_retrieved_record, RDB_LOCK_NONE);
  if (rc) DBUG_RETURN(rc);

  const uint size =
      kd.get_primary_key_tuple(*m_pk_descr, key, m_pk_packed_tuple);

  if (size == RDB_INVALID_KEY_LEN) {
    DBUG_RETURN(handle_rocksdb_corrupt_data_error(ha_thd()));
  }

  m_last_rowkey.copy((const char *)m_pk_packed_tuple, size, &my_charset_bin);

  rc = secondary_index_read(active_index, buf, key, &m_retrieved_record,
                            nullptr);
  if (!rc) {
    table->set_found_row();
  }
  DBUG_RETURN(rc);
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_next(uchar *const buf) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  ha_statistic_increment(&System_status_var::ha_read_next_count);
  DBUG_RETURN(index_next_with_direction_intern(buf, true, false));
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_next_same(uchar *const buf,
                                const uchar *key MY_ATTRIBUTE((unused)),
                                uint keylen MY_ATTRIBUTE((unused))) {
  DBUG_ENTER_FUNC();

  if (m_full_key_lookup) {
#ifndef NDEBUG
    assert(active_index != MAX_KEY);
    uint len = calculate_key_len(table, active_index, HA_WHOLE_KEY);
    assert(len == keylen);
#endif
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }
  DBUG_RETURN(index_next(buf));
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_prev(uchar *const buf) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  ha_statistic_increment(&System_status_var::ha_read_prev_count);
  DBUG_RETURN(index_next_with_direction_intern(buf, false, false));
}

/**
  This function handles all the logic for reading out the next row given a valid
  iterator, and populates buf with the next row on success. This includes
  filtering logic (eg. ICP, TTL, etc.), locking and reading from the PK to
  obtain full row if necessary.

  The skip_next parameter determines whether we need to advance the iterator at
  least once. Generally, callers that are seeking (eg.
  index_first/index_read_map/etc.) will set skip_next to true, since the
  iterator is already at the correct position and may not need advancement.
  Callers that are iterating to the next key (eg. index_next/index_prev/etc.)
  will set skip_next to false since the iterator needs to be advanced at least
  once.

  The move_forward parameter controls the direction of iteration.

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_next_with_direction_intern(uchar *const buf,
                                                 bool move_forward,
                                                 bool skip_next) {
  DBUG_ENTER_FUNC();

  THD *thd = ha_thd();
  int rc = 0;
  const Rdb_key_def &kd = *m_key_descr_arr[active_index_pos()];

  table->set_no_row();
  /* TODO(yzha) - row stats are gone in 8.0
  stats.rows_requested++; */

  for (;;) {
    DEBUG_SYNC(thd, "rocksdb.check_flags_inwdi");
    if (thd && thd->killed) {
      rc = HA_ERR_QUERY_INTERRUPTED;
      break;
    }

    assert(m_iterator != nullptr);
    if (m_iterator == nullptr) {
      rc = HA_ERR_INTERNAL_ERROR;
      break;
    }

    if (skip_next) {
      skip_next = false;
    } else {
      if (move_forward) {
        rc = m_iterator->next();
      } else {
        rc = m_iterator->prev();
      }
    }

    if (rc) {
      break;
    }

    const rocksdb::Slice &key = m_iterator->key();
    const rocksdb::Slice &value = m_iterator->value();

    if (m_iteration_only) {
      table->set_found_row();
      rc = 0;
    } else if (active_index == table->s->primary_key) {
      if (m_lock_rows != RDB_LOCK_NONE) {
        DEBUG_SYNC(ha_thd(), "rocksdb_concurrent_delete");
        /* We need to put a lock and re-read */
        bool skip_row = false;
        rc = get_row_by_rowid(buf, key.data(), key.size(), &skip_row);
        if (rc != HA_EXIT_SUCCESS && skip_row) {
          // We are asked to skip locked rows
          continue;
        }
      } else {
        /* Unpack from the row we've read */
        m_last_rowkey.copy(key.data(), key.size(), &my_charset_bin);
        rc = convert_record_from_storage_format(&key, &value, buf);
      }
    } else {
      rc = kd.unpack_record(table, buf, &key, &value,
                            m_converter->get_verify_row_debug_checksums());
      if (rc != HA_EXIT_SUCCESS) {
        break;
      }

      // Record did not satisfy ICP, move to next record
      if (pushed_idx_cond && pushed_idx_cond_keyno == active_index) {
        const enum icp_result icp_status = check_index_cond();
        if (icp_status == ICP_NO_MATCH) {
          continue;
        } else if (icp_status == ICP_OUT_OF_RANGE) {
          rc = HA_ERR_END_OF_FILE;
          break;
        }
        assert(icp_status == ICP_MATCH);
      }

      const uint size =
          kd.get_primary_key_tuple(*m_pk_descr, &key, m_pk_packed_tuple);
      if (size == RDB_INVALID_KEY_LEN) {
        rc = HA_ERR_ROCKSDB_CORRUPT_DATA;
        break;
      }

      m_last_rowkey.copy((const char *)m_pk_packed_tuple, size,
                         &my_charset_bin);

      bool skip_row = false;
      rc = secondary_index_read(active_index, buf, &key, &value, &skip_row);

      if (!rc && skip_row) {
        // SKIP LOCKED
        continue;
      }
    }

    if (!should_skip_invalidated_record(rc)) {
      break;
    }
  }

  if (!rc) {
    /* TODO(yzha) - row stats are gone in 8.0
    stats.rows_read++;
    stats.rows_index_next++; */
    update_row_stats(ROWS_READ);
    table->set_found_row();
  }

  // skip_next is false when called from functions that are trying to iterate
  // through keys such as index_next/rnd_next/etc. and these functions
  // typically expect HA_ERR_END_OF_FILE if no next key is found.
  if (!skip_next) {
    if (rc == HA_ERR_KEY_NOT_FOUND) {
      rc = HA_ERR_END_OF_FILE;
    }
  }

  if (rc == HA_ERR_ROCKSDB_CORRUPT_DATA) {
    rc = handle_rocksdb_corrupt_data_error(ha_thd());
  }

  DBUG_RETURN(rc);
}

Rdb_iterator_base *ha_rocksdb::get_pk_iterator() {
  if (!m_pk_iterator) {
    m_pk_iterator.reset(
        new Rdb_iterator_base(ha_thd(), *m_pk_descr, *m_pk_descr, m_tbl_def));
  }
  return m_pk_iterator.get();
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_first(uchar *const buf) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  ha_statistic_increment(&System_status_var::ha_read_first_count);
  DBUG_RETURN(index_read_intern(buf, true /* first */));
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_last(uchar *const buf) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  ha_statistic_increment(&System_status_var::ha_read_last_count);
  DBUG_RETURN(index_read_intern(buf, false /* first */));
}

/* clang-format off */
/*
  index_read_intern is called by handler methods doing full table/index scans
  (eg. index_first/index_last).

  'first' refers to the logical seek direction in the table.

  The implementation simply calls index_read_intern with nullptr as the key
  (which will default to using just the index id as the key) with either
  HA_READ_KEY_EXACT or HA_READ_PREFIX_LAST, for ascending and descending
  respectively. This will automatically give us the correct semantics as
  HA_READ_KEY_EXACT will return the first key with the given prefix, whereas
  HA_READ_PREFIX_LAST will return the last key with the given prefix.

  At a lower level, there are four cases being handled in this function.

  1. Seeking to first row of table with forwards cf:

     An picture of a forward-ordered keyspace (remember, the keys have form
     'indexnr-keyval'. Suppose the index we are at has number n)

     (n-1) - ...
     ( n )          <--- 1. (n) doesn't exist in the db but it would be here.
     ( n ) - aaa       <--- 2. Seek("n") will put us here on the first index
     ( n ) - bbb               record.
     ( n ) - cc

     So, need to do: Seek(n);

  2. Seeking to last row of table with reverse cf:

     (n+1) - bbb
     (n+1) - aaa
     (n+1)        <--- (n+1) doesn't exist in the db but would be here.
     ( n ) - ccc       <--- 1. We need to be here.
     ( n ) - bbb
     ( n ) - aaa
     ( n )

     So, need to: Seek(n+1);

  3. Seeking to last row of table with forwards cf:

     An picture of a forward-ordered keyspace (remember, the keys have form
    'indexnr-keyval'. Suppose the we are at a key that has number n)

     (n-1)-something
     ( n )-aaa
     ( n )-bbb
     ( n )-ccc            <----------- Need to seek to here.
     (n+1)      <---- Doesn't exist, but would be here.
     (n+1)-smth, or no value at all

     RocksDB's Iterator::SeekForPrev($val) seeks to "at $val or last value
     that's smaller". We can't seek to "(n)-ccc" directly, because we don't know
     what is the value of 'ccc' (the biggest record with prefix (n)). Instead, we
     seek to "(n+1)", which is the least possible value that's greater than any
     value in index #n.

     So, need to:  it->SeekForPrev(n+1)

  4. Seeking to first row of table with reverse cf:

     (n+1)-something
     ( n ) - ccc
     ( n ) - bbb
     ( n ) - aaa       <---------------- (*) Need to seek here.
     ( n ) <--- Doesn't exist, but would be here.
     (n-1)-smth, or no value at all

     So, need to:  it->SeekForPrev(n)
*/
/* clang-format on */
int ha_rocksdb::index_read_intern(uchar *const buf, bool first) {
  DBUG_ENTER_FUNC();
  int rc = index_read_intern(buf, nullptr, 0,
                             first ? HA_READ_KEY_EXACT : HA_READ_PREFIX_LAST);

  if (rc == HA_ERR_KEY_NOT_FOUND) rc = HA_ERR_END_OF_FILE;

  DBUG_RETURN(rc);
}

void ha_rocksdb::unlock_row() {
  DBUG_ENTER_FUNC();

  if (m_lock_rows != RDB_LOCK_NONE) {
    Rdb_transaction *const tx = get_or_create_tx(table->in_use);
    tx->release_lock(*m_pk_descr,
                     std::string(m_last_rowkey.ptr(), m_last_rowkey.length()));
  }

  DBUG_VOID_RETURN;
}

/*
  Returning true if SingleDelete can be used.
  - Secondary Indexes can always use SingleDelete.
  - If the index is PRIMARY KEY, and if all of the columns of the table
    are covered by the PRIMARY KEY, SingleDelete can be used.
*/
bool ha_rocksdb::can_use_single_delete(const uint index) const {
  return (index != pk_index(*table, *m_tbl_def) ||
          (!has_hidden_pk(*table) &&
           table->key_info[index].actual_key_parts == table->s->fields));
}

bool ha_rocksdb::skip_unique_check() const {
  /*
    We want to skip unique checks if:
      1) bulk_load is on
      2) the user set unique_checks option to 0, and the table does not have
         any indexes. If the table has secondary keys, then those might becomes
         inconsisted/corrupted
      3) We're using read-free replication
  */
  return THDVAR(table->in_use, bulk_load) ||
         (my_core::thd_test_options(table->in_use,
                                    OPTION_RELAXED_UNIQUE_CHECKS) &&
          m_tbl_def->m_key_count == 1) ||
         use_read_free_rpl();
}

static bool commit_in_the_middle(THD *thd) {
  // It does not make sense to use write unprepared with commit in the middle,
  // since both handle large transactions by flushing the write batches onto
  // disk.
  //
  // For the two to work together, we would need to assign a new xid after
  // committing.
  return (THDVAR(thd, bulk_load) || THDVAR(thd, commit_in_the_middle)) &&
         rocksdb_write_policy != rocksdb::TxnDBWritePolicy::WRITE_UNPREPARED;
}

/*
  Executing bulk commit if it should.
  @retval true if bulk commit failed
  @retval false if bulk commit was skipped or succeeded
*/
bool ha_rocksdb::do_bulk_commit(Rdb_transaction *const tx) {
  assert(tx != nullptr);
  return commit_in_the_middle(table->in_use) &&
         tx->get_write_count() >= THDVAR(table->in_use, bulk_load_size) &&
         tx->flush_batch();
}

/*
  If table was created without primary key, SQL layer represents the primary
  key number as MAX_INDEXES.  Hence, this function returns true if the table
  does not contain a primary key. (In which case we generate a hidden
  'auto-incremented' pk.)
*/
bool ha_rocksdb::has_hidden_pk(const TABLE &t) {
  return Rdb_key_def::table_has_hidden_pk(t);
}

/*
  Returns true if given index number is a hidden_pk.
  - This is used when a table is created with no primary key.
*/
bool ha_rocksdb::is_hidden_pk(uint index, const TABLE &table_arg,
                              const Rdb_tbl_def &tbl_def_arg) {
  assert(table_arg.s != nullptr);

  return (table_arg.s->primary_key == MAX_INDEXES &&
          index == tbl_def_arg.m_key_count - 1);
}

/* Returns index of primary key */
uint ha_rocksdb::pk_index(const TABLE &table_arg,
                          const Rdb_tbl_def &tbl_def_arg) {
  assert(table_arg.s != nullptr);

  return table_arg.s->primary_key == MAX_INDEXES ? tbl_def_arg.m_key_count - 1
                                                 : table_arg.s->primary_key;
}

/* Returns the index into m_key_descr_arr array based on active_index */
uint ha_rocksdb::active_index_pos() {
  return active_index == MAX_KEY ? m_tbl_def->m_key_count - 1 : active_index;
}

/* Returns true if given index number is a primary key */
bool ha_rocksdb::is_pk(uint index, const TABLE &table_arg,
                       const Rdb_tbl_def &tbl_def_arg) {
  assert(table_arg.s != nullptr);

  return index == table_arg.s->primary_key ||
         is_hidden_pk(index, table_arg, tbl_def_arg);
}

const char *ha_rocksdb::get_key_name(uint index, const TABLE &table_arg,
                                     const Rdb_tbl_def &tbl_def_arg) {
  if (is_hidden_pk(index, table_arg, tbl_def_arg)) {
    return HIDDEN_PK_NAME;
  }

  assert(table_arg.key_info != nullptr);
  assert(table_arg.key_info[index].name != nullptr);

  return table_arg.key_info[index].name;
}

const char *ha_rocksdb::get_key_comment(uint index, const TABLE &table_arg,
                                        const Rdb_tbl_def &tbl_def_arg) {
  if (is_hidden_pk(index, table_arg, tbl_def_arg)) {
    return nullptr;
  }

  assert(table_arg.key_info != nullptr);

  return table_arg.key_info[index].comment.str;
}

const std::string ha_rocksdb::generate_cf_name(uint index,
                                               const TABLE &table_arg,
                                               const Rdb_tbl_def &tbl_def_arg,
                                               bool &per_part_match_found) {
  // When creating CF-s the caller needs to know if there was a custom CF name
  // specified for a given paritition.
  per_part_match_found = false;

  // Index comment is used to define the column family name specification(s).
  // If there was no comment, we get an emptry string, and it means "use the
  // default column family".
  const char *const comment = get_key_comment(index, table_arg, tbl_def_arg);

  // `get_key_comment` can return `nullptr`, that's why this.
  std::string key_comment = comment ? comment : "";

  std::string cf_name = Rdb_key_def::parse_comment_for_qualifier(
      key_comment, table_arg, tbl_def_arg, per_part_match_found,
      RDB_CF_NAME_QUALIFIER);

  if (table_arg.part_info != nullptr && !per_part_match_found) {
    // At this point we tried to search for a custom CF name for a partition,
    // but none was specified. Therefore default one will be used.
    return "";
  }

  // If we didn't find any partitioned/non-partitioned qualifiers, DO NOT return
  // the comment itself. FB 5.6 Behavior is exactly the opposite which then
  // causes any index comment to create a new column family.

  // Strip leading and trailing whitespace as that is not part of a valid name
  if (!cf_name.empty()) rdb_trim_whitespace_from_edges(cf_name);

  return cf_name;
}

const std::string ha_rocksdb::get_table_comment(const TABLE *const table_arg) {
  assert(table_arg != nullptr);
  assert(table_arg->s != nullptr);

  return table_arg->s->comment.str;
}

/**
  Write a new row

  @param[in] buf                new row data to write
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::write_row(uchar *const buf) {
  DBUG_ENTER_FUNC();

  assert(buf != nullptr);
  assert(buf == table->record[0]);
  assert(m_lock_rows == RDB_LOCK_WRITE);

  ha_statistic_increment(&System_status_var::ha_write_count);
  /*
    Note: "buf == table->record[0]" is copied from innodb. I am not aware of
    any use cases where this condition is not true.
  */
  if (table->next_number_field && buf == table->record[0]) {
    int err;
    if ((err = update_auto_increment())) {
      DBUG_RETURN(err);
    }
  }

  // clear cache at beginning of write for INSERT ON DUPLICATE
  // we may get multiple write->fail->read->update if there are multiple
  // values from INSERT
  m_dup_key_found = false;

  const int rv = update_write_row(nullptr, buf);

  if (rv == 0) {
    // Not protected by ddl_manger lock for performance
    // reasons. This is an estimate value anyway.
    inc_table_n_rows();
    update_table_stats_if_needed();

    update_row_stats(ROWS_INSERTED);
  }

  DBUG_RETURN(rv);
}

// Increment the number of rows in the table by one.
// This operation is not protected by ddl manager lock.
// The number is estimated.
void ha_rocksdb::inc_table_n_rows() {
  if (!rocksdb_table_stats_use_table_scan) {
    return;
  }

  uint64 n_rows = m_tbl_def->m_tbl_stats.m_stat_n_rows;
  if (n_rows < std::numeric_limits<ulonglong>::max()) {
    m_tbl_def->m_tbl_stats.m_stat_n_rows = n_rows + 1;
  }
}

// Decrement the number of rows in the table by one.
// This operation is not protected by ddl manager lock.
// The number is estimated.
void ha_rocksdb::dec_table_n_rows() {
  if (!rocksdb_table_stats_use_table_scan) {
    return;
  }

  uint64 n_rows = m_tbl_def->m_tbl_stats.m_stat_n_rows;
  if (n_rows > 0) {
    m_tbl_def->m_tbl_stats.m_stat_n_rows = n_rows - 1;
  }
}

/**
  Constructing m_last_rowkey (MyRocks key expression) from
  before_update|delete image (MySQL row expression).
  m_last_rowkey is normally set during lookup phase, such as
  rnd_next() and rnd_pos(). With Read Free Replication,
  these read functions are skipped and update_rows(), delete_rows() are
  called without setting m_last_rowkey. This function sets m_last_rowkey
  for Read Free Replication.
*/
void ha_rocksdb::set_last_rowkey(const uchar *const old_data) {
#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
  if (old_data && use_read_free_rpl()) {
    const int old_pk_size = m_pk_descr->pack_record(
        table, m_pack_buffer, old_data, m_pk_packed_tuple, nullptr, false);
    m_last_rowkey.copy((const char *)m_pk_packed_tuple, old_pk_size,
                       &my_charset_bin);
  }
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
}

void ha_rocksdb::set_last_rowkey(const char *str, size_t len) {
  m_last_rowkey.copy(str, len, &my_charset_bin);
}

/**
  Collect update data for primary key

  @param[in, out] row_info            hold all data for update row, such as
                                      new row data/old row data
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::get_pk_for_update(struct update_row_info *const row_info) {
  int size;

  /*
    Get new row key for any insert, and any update where the pk is not hidden.
    Row key for updates with hidden pk is handled below.
  */
  if (!has_hidden_pk(*table)) {
    row_info->hidden_pk_id = 0;

    row_info->new_pk_unpack_info = &m_pk_unpack_info;

    size = m_pk_descr->pack_record(
        table, m_pack_buffer, row_info->new_data, m_pk_packed_tuple,
        row_info->new_pk_unpack_info, false, 0, 0, nullptr);
  } else if (row_info->old_data == nullptr) {
    row_info->hidden_pk_id = update_hidden_pk_val();
    size =
        m_pk_descr->pack_hidden_pk(row_info->hidden_pk_id, m_pk_packed_tuple);
  } else {
    /*
      If hidden primary key, rowkey for new record will always be the same as
      before
    */
    size = row_info->old_pk_slice.size();
    memcpy(m_pk_packed_tuple, row_info->old_pk_slice.data(), size);
    int err = read_hidden_pk_id_from_rowkey(&row_info->hidden_pk_id);
    if (err) {
      return err;
    }
  }

  row_info->new_pk_slice =
      rocksdb::Slice((const char *)m_pk_packed_tuple, size);

  return HA_EXIT_SUCCESS;
}

/**
   Check the specified primary key value is unique and also lock the row

  @param[in] row_info           hold all data for update row, such as old row
                                data and new row data
  @param[out] found             whether the primary key exists before.
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::check_and_lock_unique_pk(const struct update_row_info &row_info,
                                         bool *const found) {
  assert(found != nullptr);

  assert(row_info.old_pk_slice.size() == 0 ||
         row_info.new_pk_slice.compare(row_info.old_pk_slice) != 0);

  const bool ignore_pk_unique_check = row_info.skip_unique_check;
  rocksdb::PinnableSlice value;
  rocksdb::PinnableSlice *pslice =
      m_insert_with_update ? &m_dup_key_retrieved_record : &value;

  /*
    Perform a read to determine if a duplicate entry exists. For primary
    keys, a point lookup will be sufficient.

    note: we intentionally don't set options.snapshot here. We want to read
    the latest committed data.
  */

  /*
    To prevent race conditions like below, it is necessary to
    take a lock for a target row. get_for_update() holds a gap lock if
    target key does not exist, so below conditions should never
    happen.

    1) T1 Get(empty) -> T2 Get(empty) -> T1 Put(insert) -> T1 commit
       -> T2 Put(overwrite) -> T2 commit
    2) T1 Get(empty) -> T1 Put(insert, not committed yet) -> T2 Get(empty)
       -> T2 Put(insert, blocked) -> T1 commit -> T2 commit(overwrite)
  */
  int rc = get_pk_iterator()->get(&row_info.new_pk_slice,
                                  ignore_pk_unique_check ? nullptr : pslice,
                                  m_lock_rows);

  if (rc && rc != HA_ERR_KEY_NOT_FOUND) {
    return rc;
  }

  bool key_found = ignore_pk_unique_check ? false : (rc == HA_EXIT_SUCCESS);

  if (key_found && row_info.old_data == nullptr && m_insert_with_update) {
    // In INSERT ON DUPLICATE KEY UPDATE ... case, if the insert failed
    // due to a duplicate key, remember the last key and skip the check
    // next time
    m_dup_key_found = true;
#ifndef NDEBUG
    // save it for sanity checking later
    m_dup_key_tuple.copy(row_info.new_pk_slice.data(),
                         row_info.new_pk_slice.size(), &my_charset_bin);
#endif
  }

  *found = key_found;

  return HA_EXIT_SUCCESS;
}

int ha_rocksdb::acquire_prefix_lock(const Rdb_key_def &kd, Rdb_transaction *tx,
                                    const uchar *data) {
  assert(kd.is_partial_index());
  // Obtain shared lock on prefix.
  uint size = kd.pack_record(table, m_pack_buffer, data, m_sk_packed_tuple,
                             nullptr, false, 0, kd.partial_index_keyparts());
  const rocksdb::Slice prefix_slice =
      rocksdb::Slice((const char *)m_sk_packed_tuple, size);

  const rocksdb::Status s =
      tx->get_for_update(kd, prefix_slice, nullptr, false /* exclusive */,
                         false /* do validate */, false /* no_wait */);
  if (!s.ok()) {
    return tx->set_status_error(table->in_use, s, kd, m_tbl_def);
  }

  return HA_EXIT_SUCCESS;
}

/**
   Check the specified secondary key value is unique and also lock the row

  @param[in] key_id           key index
  @param[in] row_info         hold all data for update row, such as old row
                              data and new row data
  @param[out] found           whether specified key value exists before.
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::check_and_lock_sk(const uint key_id,
                                  const struct update_row_info &row_info,
                                  bool *const found) {
  assert(
      (row_info.old_data == table->record[1] &&
       row_info.new_data == table->record[0]) ||
      (row_info.old_data == nullptr && row_info.new_data == table->record[0]));
  assert(found != nullptr);
  *found = false;

  /*
    Can skip checking this key if none of the key fields have changed.
  */
  if (row_info.old_data != nullptr && !m_update_scope.is_set(key_id)) {
    return HA_EXIT_SUCCESS;
  }

  KEY *key_info = nullptr;
  uint n_null_fields = 0;
  uint user_defined_key_parts = 1;
  int rc = HA_EXIT_SUCCESS;

  key_info = &table->key_info[key_id];
  user_defined_key_parts = key_info->user_defined_key_parts;
  const Rdb_key_def &kd = *m_key_descr_arr[key_id];

  if (kd.is_partial_index()) {
    // Obtain shared lock on new/old prefix.
    if (row_info.old_data != nullptr) {
      rc = acquire_prefix_lock(kd, row_info.tx, row_info.old_data);
      if (rc) return rc;
    }

    assert(row_info.new_data != nullptr);
    rc = acquire_prefix_lock(kd, row_info.tx, row_info.new_data);
    if (rc) return rc;
  }

  /*
    If there are no uniqueness requirements, there's no need to obtain a
    lock for this key.
  */
  if (!(key_info->flags & HA_NOSAME)) {
    return HA_EXIT_SUCCESS;
  }

  /*
    Calculate the new key for obtaining the lock

    For unique secondary indexes, the key used for locking does not
    include the extended fields.
  */
  int size =
      kd.pack_record(table, m_pack_buffer, row_info.new_data, m_sk_packed_tuple,
                     nullptr, false, 0, user_defined_key_parts, &n_null_fields);
  if (n_null_fields > 0) {
    /*
      If any fields are marked as NULL this will never match another row as
      to NULL never matches anything else including another NULL.
     */
    return HA_EXIT_SUCCESS;
  }

  const rocksdb::Slice new_slice =
      rocksdb::Slice((const char *)m_sk_packed_tuple, size);

  /*
     Acquire lock on the old key in case of UPDATE
  */
  if (row_info.old_data != nullptr) {
    size = kd.pack_record(table, m_pack_buffer, row_info.old_data,
                          m_sk_packed_tuple_old, nullptr, false, 0,
                          user_defined_key_parts);
    const rocksdb::Slice old_slice =
        rocksdb::Slice((const char *)m_sk_packed_tuple_old, size);

    const rocksdb::Status s = get_for_update(row_info.tx, kd, old_slice);
    if (!s.ok()) {
      return row_info.tx->set_status_error(table->in_use, s, kd, m_tbl_def);
    }

    /*
      If the old and new keys are the same we're done since we've already taken
      the lock on the old key
    */
    if (!new_slice.compare(old_slice)) {
      return HA_EXIT_SUCCESS;
    }
  }

  /*
    Perform a read to determine if a duplicate entry exists - since this is
    a secondary indexes a range scan is needed.

    note: we intentionally don't set options.snapshot here. We want to read
    the latest committed data.
  */

  const bool all_parts_used = (user_defined_key_parts == kd.get_key_parts());

  /*
    This iterator seems expensive since we need to allocate and free
    memory for each unique index.

    If this needs to be optimized, for keys without NULL fields, the
    extended primary key fields can be migrated to the value portion of the
    key. This enables using Get() instead of Seek() as in the primary key
    case.

    The bloom filter may need to be disabled for this lookup.
  */
  assert(!m_key_descr_arr[key_id]->is_partial_index());
  Rdb_iterator_base iter(ha_thd(), *m_key_descr_arr[key_id], *m_pk_descr,
                         m_tbl_def);

  /*
    If all_parts_used is true, then PK uniqueness check/lock would already
    guarantee SK uniqueness. We could optimize this by calling non-locking
    get instead.
  */
  bool skip_ttl_check = !all_parts_used;
  rc = iter.get(&new_slice, all_parts_used ? &m_retrieved_record : nullptr,
                m_lock_rows, skip_ttl_check);
  if (rc && rc != HA_ERR_KEY_NOT_FOUND) {
    return rc;
  }

  if (!all_parts_used) {
    rc = iter.seek(HA_READ_KEY_EXACT, new_slice, false /* full_key_match */,
                   new_slice, true /* read current */);

    if (rc && rc != HA_ERR_END_OF_FILE) {
      return rc;
    }
  }

  *found = (rc == HA_EXIT_SUCCESS);

  rc = HA_EXIT_SUCCESS;
  if (*found && m_insert_with_update) {
    const rocksdb::Slice &rkey = all_parts_used ? new_slice : iter.key();
    uint pk_size =
        kd.get_primary_key_tuple(*m_pk_descr, &rkey, m_pk_packed_tuple);
    DBUG_EXECUTE_IF("simulate_corrupt_data_update",
                    { pk_size = RDB_INVALID_KEY_LEN; });
    if (pk_size == RDB_INVALID_KEY_LEN) {
      rc = handle_rocksdb_corrupt_data_error(ha_thd());
    } else {
      m_dup_key_found = true;
      m_last_rowkey.copy((const char *)m_pk_packed_tuple, pk_size,
                         &my_charset_bin);
#ifndef NDEBUG
      // save it for sanity checking later
      m_dup_key_tuple.copy(rkey.data(), rkey.size(), &my_charset_bin);
#endif
    }
  }

  return rc;
}

/**
   Enumerate all keys to check their uniquess and also lock it

  @param[in] row_info         hold all data for update row, such as old row
                              data and new row data
  @param[out] pk_changed      whether primary key is changed
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::check_uniqueness_and_lock(
    const struct update_row_info &row_info, bool pk_changed) {
  assert(
      (row_info.old_data == table->record[1] &&
       row_info.new_data == table->record[0]) ||
      (row_info.old_data == nullptr && row_info.new_data == table->record[0]));

  Rdb_transaction *const tx = get_or_create_tx(ha_thd());
  tx->acquire_snapshot(false);

  /*
    Go through each index and determine if the index has uniqueness
    requirements. If it does, then try to obtain a row lock on the new values.
    Once all locks have been obtained, then perform the changes needed to
    update/insert the row.
  */
  for (uint key_id = 0; key_id < m_tbl_def->m_key_count; key_id++) {
    bool found;
    int rc;

    DBUG_EXECUTE_IF("rocksdb_blob_crash",
                    DBUG_SET("+d,rocksdb_check_uniqueness"););
    if (is_pk(key_id, *table, *m_tbl_def)) {
      if (row_info.old_pk_slice.size() > 0 && !pk_changed) {
        found = false;
        rc = HA_EXIT_SUCCESS;
      } else {
        rc = check_and_lock_unique_pk(row_info, &found);
        DEBUG_SYNC(ha_thd(), "rocksdb.after_unique_pk_check");
      }
    } else {
      rc = check_and_lock_sk(key_id, row_info, &found);
      DEBUG_SYNC(ha_thd(), "rocksdb.after_unique_sk_check");
    }
    DBUG_EXECUTE_IF("rocksdb_blob_crash",
                    DBUG_SET("-d,rocksdb_check_uniqueness"););

    if (rc != HA_EXIT_SUCCESS) {
      return rc;
    }

    if (found) {
      /* There is a row with this key already, so error out. */
      errkey = key_id;
      m_dupp_errkey = errkey;

      return HA_ERR_FOUND_DUPP_KEY;
    }
  }

  return HA_EXIT_SUCCESS;
}

int ha_rocksdb::bulk_load_key(Rdb_transaction *const tx, const Rdb_key_def &kd,
                              const rocksdb::Slice &key,
                              const rocksdb::Slice &value, bool sort) {
  DBUG_ENTER_FUNC();
  int res;
  THD *thd = ha_thd();
  if (thd && thd->killed) {
    DBUG_RETURN(HA_ERR_QUERY_INTERRUPTED);
  }

  rocksdb::ColumnFamilyHandle *cf = kd.get_cf();

  if (THDVAR(thd, bulk_load_use_sst_partitioner) &&
      !tx->add_index_to_sst_partitioner(cf, kd)) {
    // NO_LINT_DEBUG
    LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                    "MyRocks: failed to bulk load. Index number %d "
                    "is being used by another bulk load transaction.",
                    kd.get_index_number());
    DBUG_RETURN(HA_ERR_ROCKSDB_BULK_LOAD);
  }

  // In the case of unsorted inserts, sst_info allocated here is not
  // used to store the keys. It is still used to indicate when tables
  // are switched.
  Rdb_sst_info *sst_info = nullptr;
  res = tx->start_bulk_load(this, m_table_handler, kd, &sst_info);
  if (res) {
    DBUG_RETURN(res);
  }
  assert(sst_info);

  if (sort) {
    Rdb_index_merge *key_merge = nullptr;
    res = tx->get_key_merge(m_table_handler, kd, &key_merge);
    if (res == HA_EXIT_SUCCESS) {
      assert(key_merge);
      res = key_merge->add(key, value);
    }
  } else {
    res = sst_info->put(key, value);
  }

  DBUG_RETURN(res);
}

/**
  Update an existing primary key record or write a new primary key record

  @param[in] kd                the primary key is being update/write
  @param[in] row_info          hold all row data, such as old row data and
                               new row data
  @param[in] pk_changed        whether primary key is changed
  @return
    HA_EXIT_SUCCESS OK
    Other           HA_ERR error code (can be SE-specific)
 */
int ha_rocksdb::update_write_pk(const Rdb_key_def &kd,
                                const struct update_row_info &row_info,
                                const bool pk_changed) {
  const uint key_id = kd.get_keyno();
  const bool hidden_pk = is_hidden_pk(key_id, *table, *m_tbl_def);

  /*
    If the PK has changed, or if this PK uses single deletes and this is an
    update, the old key needs to be deleted. In the single delete case, it
    might be possible to have this sequence of keys: PUT(X), PUT(X), SD(X),
    resulting in the first PUT(X) showing up.
  */
  if (!hidden_pk && (pk_changed || ((row_info.old_pk_slice.size() > 0) &&
                                    can_use_single_delete(key_id)))) {
    const rocksdb::Status s = delete_or_singledelete(
        key_id, row_info.tx, kd.get_cf(), row_info.old_pk_slice);
    if (!s.ok()) {
      return row_info.tx->set_status_error(table->in_use, s, kd, m_tbl_def);
    }
  }

  if (table->found_next_number_field) {
    update_auto_incr_val_from_field();
  }

  int rc = HA_EXIT_SUCCESS;
  rocksdb::Slice value_slice;
  /* Prepare the new record to be written into RocksDB */
  if ((rc = m_converter->encode_value_slice(
           *m_pk_descr, row_info.new_pk_slice, row_info.new_pk_unpack_info,
           !row_info.old_pk_slice.empty(), should_store_row_debug_checksums(),
           m_ttl_bytes, &m_ttl_bytes_updated, &value_slice))) {
    return rc;
  }

  const auto cf = m_pk_descr->get_cf();
  if (rocksdb_enable_bulk_load_api && THDVAR(table->in_use, bulk_load) &&
      !hidden_pk) {
    /*
      Write the primary key directly to an SST file using an SstFileWriter
     */
    rc = bulk_load_key(row_info.tx, kd, row_info.new_pk_slice, value_slice,
                       THDVAR(table->in_use, bulk_load_allow_unsorted));
  } else if (row_info.skip_unique_check || row_info.tx->is_ddl_transaction()) {
    /*
      It is responsibility of the user to make sure that the data being
      inserted doesn't violate any unique keys.
    */
    row_info.tx->get_indexed_write_batch().Put(cf, row_info.new_pk_slice,
                                               value_slice);
  } else {
    const bool assume_tracked = can_assume_tracked(ha_thd());
    const auto s = row_info.tx->put(cf, row_info.new_pk_slice, value_slice,
                                    assume_tracked);
    if (!s.ok()) {
      if (s.IsBusy()) {
        errkey = table->s->primary_key;
        m_dupp_errkey = errkey;
        rc = HA_ERR_FOUND_DUPP_KEY;
      } else {
        rc = row_info.tx->set_status_error(table->in_use, s, *m_pk_descr,
                                           m_tbl_def);
      }
    }
  }

  return rc;
}

int ha_rocksdb::check_partial_index_prefix(const TABLE *table_arg,
                                           const Rdb_key_def &kd,
                                           Rdb_transaction *tx,
                                           const uchar *data) {
  assert(kd.is_partial_index());
  // TODO(mung) - We've already calculated prefix len when locking. If we
  // cache that value, we can avoid recalculating here.
  int size = kd.pack_record(table_arg, m_pack_buffer, data, m_sk_packed_tuple,
                            nullptr, false, 0, kd.partial_index_keyparts());
  const rocksdb::Slice prefix_slice =
      rocksdb::Slice((const char *)m_sk_packed_tuple, size);

  rocksdb::PinnableSlice value;
  const rocksdb::Status s =
      tx->get_for_update(kd, prefix_slice, &value, false /* exclusive */,
                         false /* do validate */, false /* no_wait */);
  if (!s.ok() && !s.IsNotFound()) {
    return tx->set_status_error(table_arg->in_use, s, kd, m_tbl_def);
  }

  // We can skip updating the index, if the prefix is not materialized.
  if (s.IsNotFound()) {
    return HA_ERR_KEY_NOT_FOUND;
  }

  return 0;
}

/**
  update an existing secondary key record or write a new secondary key record

  @param[in] table_arg    Table we're working on
  @param[in] kd           The secondary key being update/write
  @param[in] row_info     data structure contains old row data and new row data
  @param[in] bulk_load_sk whether support bulk load. Currently it is only
                          support for write
  @return
    HA_EXIT_SUCCESS OK
    Other           HA_ERR error code (can be SE-specific)
 */
int ha_rocksdb::update_write_sk(const TABLE *const table_arg,
                                const Rdb_key_def &kd,
                                const struct update_row_info &row_info,
                                const bool bulk_load_sk) {
  int new_packed_size;
  int old_packed_size;
  int rc = HA_EXIT_SUCCESS;

  rocksdb::Slice new_key_slice;
  rocksdb::Slice new_value_slice;
  rocksdb::Slice old_key_slice;

  const uint key_id = kd.get_keyno();
  /*
    Can skip updating this key if none of the key fields have changed and, if
    this table has TTL, the TTL timestamp has not changed.
  */
  if (row_info.old_data != nullptr && !m_update_scope.is_set(key_id) &&
      (!kd.has_ttl() || !m_ttl_bytes_updated)) {
    return HA_EXIT_SUCCESS;
  }

  bool store_row_debug_checksums = should_store_row_debug_checksums();
  new_packed_size =
      kd.pack_record(table_arg, m_pack_buffer, row_info.new_data,
                     m_sk_packed_tuple, &m_sk_tails, store_row_debug_checksums,
                     row_info.hidden_pk_id, 0, nullptr, m_ttl_bytes);

  if (row_info.old_data != nullptr) {
    // The old value
    old_packed_size = kd.pack_record(
        table_arg, m_pack_buffer, row_info.old_data, m_sk_packed_tuple_old,
        &m_sk_tails_old, store_row_debug_checksums, row_info.hidden_pk_id, 0,
        nullptr, m_ttl_bytes);

    /*
      Check if we are going to write the same value. This can happen when
      one does
        UPDATE tbl SET col='foo'
      and we are looking at the row that already has col='foo'.

      We also need to compare the unpack info. Suppose, the collation is
      case-insensitive, and unpack info contains information about whether
      the letters were uppercase and lowercase.  Then, both 'foo' and 'FOO'
      will have the same key value, but different data in unpack_info.

      (note: anyone changing bytewise_compare should take this code into
      account)
    */
    if (old_packed_size == new_packed_size &&
        m_sk_tails_old.get_current_pos() == m_sk_tails.get_current_pos() &&
        !(kd.has_ttl() && m_ttl_bytes_updated) &&
        memcmp(m_sk_packed_tuple_old, m_sk_packed_tuple, old_packed_size) ==
            0 &&
        memcmp(m_sk_tails_old.ptr(), m_sk_tails.ptr(),
               m_sk_tails.get_current_pos()) == 0) {
      return HA_EXIT_SUCCESS;
    }

    /*
      Deleting entries from secondary index should skip locking, but
      be visible to the transaction.
      (also note that DDL statements do not delete rows, so this is not a DDL
       statement)
    */
    old_key_slice = rocksdb::Slice(
        reinterpret_cast<const char *>(m_sk_packed_tuple_old), old_packed_size);

    // TODO(mung) - If the new_data and old_data below to the same partial index
    // group (ie. have the same prefix), we can make use of the read below to
    // determine whether to issue SingleDelete or not.
    //
    // Currently we unconditionally issue SingleDelete if
    // rocksdb_partial_index_blind_delete is on, meaning that it is possible for
    // SD to be compacted out without meeting any Puts. This bumps the
    // num_single_delete_fallthrough counter in rocksdb, but is otherwise fine
    // as the SD markers just get compacted out. We will have to revisit this if
    // we want stronger consistency checks though.
    //
    // If rocksdb_partial_index_blind_delete is off, then we check if a prefix
    // is materialized before issuing the SingleDelete.
    if (kd.is_partial_index() && !rocksdb_partial_index_blind_delete) {
      rc = check_partial_index_prefix(table_arg, kd, row_info.tx,
                                      row_info.old_data);
      if (!rc) {
        const auto s = row_info.tx->get_indexed_write_batch().SingleDelete(
            kd.get_cf(), old_key_slice);
        if (!s.ok()) {
          return row_info.tx->set_status_error(table->in_use, s, kd, m_tbl_def);
        }
      } else if (rc != HA_ERR_KEY_NOT_FOUND) {
        return rc;
      }
    } else {
      // Unconditionally issue SD if rocksdb_partial_index_blind_delete.
      const auto s = row_info.tx->get_indexed_write_batch().SingleDelete(
          kd.get_cf(), old_key_slice);
      if (!s.ok()) {
        return row_info.tx->set_status_error(table->in_use, s, kd, m_tbl_def);
      }
    }
  }

  if (kd.is_partial_index() && !bulk_load_sk) {
    rc = check_partial_index_prefix(table_arg, kd, row_info.tx,
                                    row_info.new_data);
    if (rc == HA_ERR_KEY_NOT_FOUND) {
      rc = 0;
      return rc;
    } else if (rc != 0) {
      return rc;
    }
  }

  new_key_slice = rocksdb::Slice(
      reinterpret_cast<const char *>(m_sk_packed_tuple), new_packed_size);
  new_value_slice =
      rocksdb::Slice(reinterpret_cast<const char *>(m_sk_tails.ptr()),
                     m_sk_tails.get_current_pos());

  if (bulk_load_sk && row_info.old_data == nullptr) {
    rc = bulk_load_key(row_info.tx, kd, new_key_slice, new_value_slice, true);
  } else {
    row_info.tx->get_indexed_write_batch().Put(kd.get_cf(), new_key_slice,
                                               new_value_slice);
  }

  return rc;
}

/**
   Update existing indexes(PK/SKs) or write new indexes(PK/SKs)

   @param[in] row_info    hold all row data, such as old key/new key
   @param[in] pk_changed  whether primary key is changed
   @return
     HA_EXIT_SUCCESS OK
     Other           HA_ERR error code (can be SE-specific)
 */
int ha_rocksdb::update_write_indexes(const struct update_row_info &row_info,
                                     const bool pk_changed) {
  int rc;
  bool bulk_load_sk;

  // The PK must be updated first to pull out the TTL value.
  rc = update_write_pk(*m_pk_descr, row_info, pk_changed);
  if (rc != HA_EXIT_SUCCESS) {
    return rc;
  }

  // Update the remaining indexes. Allow bulk loading only if
  // allow_sk is enabled
  bulk_load_sk = rocksdb_enable_bulk_load_api &&
                 THDVAR(table->in_use, bulk_load) &&
                 THDVAR(table->in_use, bulk_load_allow_sk);
  for (uint key_id = 0; key_id < m_tbl_def->m_key_count; key_id++) {
    if (is_pk(key_id, *table, *m_tbl_def)) {
      continue;
    }

    rc = update_write_sk(table, *m_key_descr_arr[key_id], row_info,
                         bulk_load_sk);
    if (rc != HA_EXIT_SUCCESS) {
      return rc;
    }
  }

  return HA_EXIT_SUCCESS;
}

/**
  Update an existing row or write a new row

  @param[in] old_data           nullptr for write, non-null for update
  @param[in] new_data           non-null for write/update
  @return
    HA_EXIT_SUCCESS OK
    Other           HA_ERR error code (can be SE-specific)
 */
int ha_rocksdb::update_write_row(const uchar *const old_data,
                                 const uchar *const new_data) {
  DBUG_ENTER_FUNC();

  assert((old_data == table->record[1] && new_data == table->record[0]) ||
         (old_data == nullptr && new_data == table->record[0]));

  THD *thd = ha_thd();
  if (thd && thd->killed) {
    DBUG_RETURN(HA_ERR_QUERY_INTERRUPTED);
  }

  bool pk_changed = false;
  struct update_row_info row_info;

  row_info.old_data = old_data;
  row_info.new_data = new_data;
  row_info.skip_unique_check = skip_unique_check();
  row_info.new_pk_unpack_info = nullptr;
  set_last_rowkey(old_data);

  row_info.tx = get_or_create_tx(table->in_use);

  if (old_data != nullptr) {
    row_info.old_pk_slice =
        rocksdb::Slice(m_last_rowkey.ptr(), m_last_rowkey.length());

    /* Determine which indexes need updating. */
    calc_updated_indexes();

#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
    // Read-free replication does not read the old row, so m_ttl_bytes does
    // not hold its TTL timestamp, which tells whether the secondary keys must
    // be rewritten. Take it from the TTL column in the old row image. Tables
    // with an implicit TTL read the row (PS-11903).
    if (m_in_rpl_update_rows && m_rpl_read_free && m_pk_descr->has_ttl() &&
        !m_pk_descr->m_ttl_column.empty()) {
      m_converter->get_ttl_column_bytes(*m_pk_descr, old_data, m_ttl_bytes);
    }
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
  }

  /*
    Get the new row key into row_info.new_pk_slice
   */
  int rc = get_pk_for_update(&row_info);
  if (rc != HA_EXIT_SUCCESS) {
    DBUG_RETURN(rc);
  }

  /*
    For UPDATEs, if the key has changed, we need to obtain a lock. INSERTs
    always require locking.
  */
  if (row_info.old_pk_slice.size() > 0) {
    pk_changed = row_info.new_pk_slice.compare(row_info.old_pk_slice) != 0;
  }

  // Case: We skip both unique checks and rows locks only when bulk load is
  // enabled or if rocksdb_skip_locks_if_skip_unique_check is ON
  if (!THDVAR(table->in_use, bulk_load) &&
      (!rocksdb_skip_locks_if_skip_unique_check ||
       !row_info.skip_unique_check)) {
    /*
      Check to see if we are going to have failures because of unique
      keys.  Also lock the appropriate key values.
    */
    rc = check_uniqueness_and_lock(row_info, pk_changed);
    if (rc != HA_EXIT_SUCCESS) {
      DBUG_RETURN(rc);
    }
  }

  DEBUG_SYNC(ha_thd(), "rocksdb.update_write_row_after_unique_check");

  /*
    At this point, all locks have been obtained, and all checks for duplicate
    keys have been performed. No further errors can be allowed to occur from
    here because updates to the transaction will be made and those updates
    cannot be easily removed without rolling back the entire transaction.
  */
  rc = update_write_indexes(row_info, pk_changed);
  if (rc != HA_EXIT_SUCCESS) {
    DBUG_RETURN(rc);
  }

  if (old_data != nullptr) {
    row_info.tx->incr_update_count();
  } else {
    row_info.tx->incr_insert_count();
  }

  row_info.tx->log_table_write_op(m_tbl_def);

  if (do_bulk_commit(row_info.tx)) {
    DBUG_RETURN(HA_ERR_ROCKSDB_BULK_LOAD);
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
 Setting iterator upper/lower bounds for Seek/SeekForPrev.
 This makes RocksDB to avoid scanning tombstones outside of
 the given key ranges, when prefix_same_as_start=true was not passed
 (when prefix bloom filter can not be used).
 Inversing upper/lower bound is necessary on reverse order CF.
 This covers HA_READ_PREFIX_LAST* case as well. For example,
 if given query eq condition was 12 bytes and condition was
 0x0000b3eb003f65c5e78858b8, and if doing HA_READ_PREFIX_LAST,
 eq_cond_len was 11 (see calc_eq_cond_len() for details).
 If the index was reverse order, upper bound would be
 0x0000b3eb003f65c5e78857, and lower bound would be
 0x0000b3eb003f65c5e78859. These cover given eq condition range.
*/
static void setup_iterator_bounds(
    const Rdb_key_def &kd, const rocksdb::Slice &eq_cond,
    const rocksdb::Slice *const slice, const rocksdb::Slice *const end_slice,
    uchar *const lower_bound, uchar *const upper_bound,
    rocksdb::Slice *lower_bound_slice, rocksdb::Slice *upper_bound_slice,
    enum ha_rkey_function find_flag) {
  uint lower_bound_size, upper_bound_size;

  /* In order to create tighter iterator bounds, we need to know the
     direction that the SQL layer iterator has been set up with
     (forward or backward) depending on the query requirements.

     For a backward query, SQL layer will seek to the last key in
     the range, and then seek backwards. The end of the range in this
     case will be the smallest key.

     We set up rocksDB iterators with the smallest key in the range
     as the lower bound, and the largest key as the upper bound. So,
     based on the direction, we may need to flip lower/upper bound,
     in translating SQL layer iterator range to rocksDB iterator bounds.

     For non range queries, when SQL layer sends down HA_READ_KEY_EXACT
     or HA_READ_PREFIX_LAST, the rocksDB iterator bound can be set up
     using the seek key and its successor (or predecessor).

     There are other case, like open ranges, where the end_range is not
     provided by SQL layer. In such cases, we rely on the eq_cond slice
     calculated earlier, and this will serve as the open range bound,
     typically the same as the index infimum (or supremum) keys.
   */

  bool direction = (find_flag == HA_READ_KEY_EXACT) ||
                   (find_flag == HA_READ_AFTER_KEY) ||
                   (find_flag == HA_READ_KEY_OR_NEXT);

  if (end_slice->size() > 0) {
    if (direction) {
      memcpy(lower_bound, slice->data(), slice->size());
      lower_bound_size = slice->size();
      memcpy(upper_bound, end_slice->data(), end_slice->size());
      upper_bound_size = end_slice->size();
    } else {
      memcpy(upper_bound, slice->data(), slice->size());
      upper_bound_size = slice->size();
      memcpy(lower_bound, end_slice->data(), end_slice->size());
      lower_bound_size = end_slice->size();
    }
    kd.predecessor(lower_bound, lower_bound_size);
    kd.successor(upper_bound, upper_bound_size);
  } else if (find_flag == HA_READ_KEY_EXACT) {
    memcpy(lower_bound, slice->data(), slice->size());
    lower_bound_size = slice->size();
    memcpy(upper_bound, slice->data(), slice->size());
    upper_bound_size = slice->size();
    kd.successor(upper_bound, upper_bound_size);
  } else if (find_flag == HA_READ_PREFIX_LAST) {
    memcpy(lower_bound, slice->data(), slice->size());
    lower_bound_size = slice->size();
    kd.predecessor(lower_bound, lower_bound_size);
    memcpy(upper_bound, slice->data(), slice->size());
    upper_bound_size = slice->size();
  } else {
    if (direction) {
      memcpy(lower_bound, slice->data(), slice->size());
      lower_bound_size = slice->size();
      memcpy(upper_bound, eq_cond.data(), eq_cond.size());
      upper_bound_size = eq_cond.size();
    } else {
      memcpy(lower_bound, eq_cond.data(), eq_cond.size());
      lower_bound_size = eq_cond.size();
      memcpy(upper_bound, slice->data(), slice->size());
      upper_bound_size = slice->size();
    }
    kd.predecessor(lower_bound, lower_bound_size);
    kd.successor(upper_bound, upper_bound_size);
  }

  if (kd.m_is_reverse_cf) {
    *upper_bound_slice =
        rocksdb::Slice((const char *)lower_bound, lower_bound_size);
    *lower_bound_slice =
        rocksdb::Slice((const char *)upper_bound, upper_bound_size);
    /* For rocksdb iterator bounds, the upper and lower bounds are absolute
       and the scan direction has no bearing on them. Their values will depend
       only on whether the CF is fwd or rev. So we can assert here that the
       lower bound is not less than the upper bound, for reverse CF
    */
    assert(lower_bound_slice->compare(*upper_bound_slice) >= 0);

  } else {
    *upper_bound_slice =
        rocksdb::Slice((const char *)upper_bound, upper_bound_size);
    *lower_bound_slice =
        rocksdb::Slice((const char *)lower_bound, lower_bound_size);
    /* Just like for the reverse CF case above, we can assert here that the
       lower bound is not greater than the upper bound, for fwd CF
    */
    assert(lower_bound_slice->compare(*upper_bound_slice) <= 0);
  }

  assert(lower_bound_size >= Rdb_key_def::INDEX_NUMBER_SIZE);

  assert(upper_bound_size >= Rdb_key_def::INDEX_NUMBER_SIZE);
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::rnd_init(bool scan MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  m_need_build_decoder = true;
  m_rnd_scan_started = false;
  DBUG_RETURN(
      index_init(has_hidden_pk(*table) ? MAX_KEY : pk_index(*table, *m_tbl_def),
                 false /* sorted */));
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::rnd_next(uchar *const buf) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  int rc;
  ha_statistic_increment(&System_status_var::ha_read_rnd_next_count);

  /*
    Since order does not matter, the scan will occur go with natural index
    order.
  */
  bool is_reverse_cf = m_key_descr_arr[active_index_pos()]->m_is_reverse_cf;
  if (!m_rnd_scan_started) {
    rc = index_read_intern(buf, !is_reverse_cf /* first */);
    m_rnd_scan_started = true;
  } else {
    if (is_reverse_cf) {
      rc = index_next_with_direction_intern(buf, false, false);
    } else {
      rc = index_next_with_direction_intern(buf, true, false);
    }
  }

  DBUG_RETURN(rc);
}

int ha_rocksdb::rnd_end() {
  DBUG_ENTER_FUNC();
  DBUG_RETURN(index_end());
}

void ha_rocksdb::build_decoder() {
  m_converter->setup_field_decoders(table->read_set, active_index,
                                    m_keyread_only,
                                    m_lock_rows != RDB_LOCK_NONE);
}

void ha_rocksdb::check_build_decoder() {
  if (m_need_build_decoder) {
    build_decoder();
    m_need_build_decoder = false;
  }
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::index_init(uint idx, bool sorted) {
  DBUG_ENTER_FUNC();

  THD *thd = ha_thd();
  if (thd && thd->killed) {
    DBUG_RETURN(HA_ERR_QUERY_INTERRUPTED);
  }

  Rdb_transaction *const tx = get_or_create_tx(thd);
  assert(tx != nullptr);

  m_need_build_decoder = true;

  active_index = idx;
  if (idx != table->s->primary_key &&
      m_key_descr_arr[idx]->is_partial_index()) {
    const dd::Table *dd_table = nullptr;
    dd::cache::Dictionary_client *dd_client = thd->dd_client();
    dd::cache::Dictionary_client::Auto_releaser releaser(dd_client);
    if (dd_client->acquire(table->s->db.str, table->s->table_name.str,
                           &dd_table)) {
      DBUG_RETURN(HA_ERR_ROCKSDB_INVALID_TABLE);
    }
    m_iterator.reset(
        new Rdb_iterator_partial(thd, *m_key_descr_arr[active_index_pos()],
                                 *m_pk_descr, m_tbl_def, table, dd_table));
  } else {
    m_iterator.reset(new Rdb_iterator_base(
        thd, *m_key_descr_arr[active_index_pos()], *m_pk_descr, m_tbl_def));
  }

  // If m_lock_rows is not RDB_LOCK_NONE then we will be doing a get_for_update
  // when accessing the index, so don't acquire the snapshot right away.
  // Otherwise acquire the snapshot immediately.
  tx->acquire_snapshot(m_lock_rows == RDB_LOCK_NONE ||
                       tx->can_acquire_snapshot_without_conflicts());

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/**
  @return
    HA_EXIT_SUCCESS      OK
*/
int ha_rocksdb::index_end() {
  DBUG_ENTER_FUNC();

  m_need_build_decoder = false;

  m_iterator = nullptr;

  active_index = MAX_KEY;
  in_range_check_pushed_down = false;

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/**
  Called by the partition manager for truncating tables.

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::truncate(dd::Table *table_def) {
  DBUG_ENTER_FUNC();

  assert(m_tbl_def != nullptr);

  // Partition TRUNCATE bypasses the SQL-layer table notification. Check the
  // logical table name before replacing any partition's index definitions.
  if (!rocksdb_skip_bulk_load_notify_ddl &&
      rdb_is_table_bulk_loading(to_string_view(table_share->db),
                                to_string_view(table_share->table_name))) {
    my_error(ER_LOCK_REFUSED_BY_ENGINE, MYF(0));
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  // Reset auto_increment_value to 1 if auto-increment feature is enabled
  // By default, the starting valid value for auto_increment_value is 1
  DBUG_RETURN(truncate_table(
      m_tbl_def, "" /* actual_user_table_name */, table,
      table->found_next_number_field ? 1 : 0 /* auto_increment_value */,
      table_def));
}

int ha_rocksdb::reset() {
  DBUG_ENTER_FUNC();

  /* Free blob data */
  m_retrieved_record.Reset();
  m_dup_key_retrieved_record.Reset();
  // The cached memory on std::string in PinnableSlice isn't trimmed in Reset()
  // above, so do it manually here.
  //
  // According to the standard, std::string::reserve is only a hint to shrink
  // memory. There doesn't seem to be any standard approved way of shrinking
  // memory, so to be safe, we just destruct/construct the object in place.
  if (rocksdb_converter_record_cached_length) {
    if (m_retrieved_record.GetSelf()->capacity() >
        rocksdb_converter_record_cached_length) {
      std::destroy_at(m_retrieved_record.GetSelf());
      ::new (m_retrieved_record.GetSelf()) std::string();
    }
    if (m_dup_key_retrieved_record.GetSelf()->capacity() >
        rocksdb_converter_record_cached_length) {
      std::destroy_at(m_dup_key_retrieved_record.GetSelf());
      ::new (m_dup_key_retrieved_record.GetSelf()) std::string();
    }
  }
  release_blob_buffer();
  m_iterator.reset(nullptr);
  m_pk_iterator.reset(nullptr);
  m_converter->reset_buffer();
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
  Delete the row we've last read. The row is also passed as parameter.

  @detail
    The caller guarantees table buf points to the row that was just read.
    The row is either table->record[0] or table->record[1].
    (Check out InnoDB: row_update_for_mysql() has "UT_NOT_USED(mysql_rec)"

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::delete_row(const uchar *const buf) {
  DBUG_ENTER_FUNC();

  assert(buf == table->record[0] || buf == table->record[1]);

  ha_statistic_increment(&System_status_var::ha_delete_count);
  set_last_rowkey(buf);

  rocksdb::Slice key_slice(m_last_rowkey.ptr(), m_last_rowkey.length());
  Rdb_transaction *const tx = get_or_create_tx(table->in_use);

  const uint index = pk_index(*table, *m_tbl_def);
  rocksdb::Status s =
      delete_or_singledelete(index, tx, m_pk_descr->get_cf(), key_slice);
  if (!s.ok()) {
    DBUG_RETURN(tx->set_status_error(table->in_use, s, *m_pk_descr, m_tbl_def));
  }

  longlong hidden_pk_id = 0;
  if (m_tbl_def->m_key_count > 1 && has_hidden_pk(*table)) {
    int err = read_hidden_pk_id_from_rowkey(&hidden_pk_id);
    if (err) {
      DBUG_RETURN(err);
    }
  }

  // Delete the record for every secondary index
  for (uint i = 0; i < m_tbl_def->m_key_count; i++) {
    if (!is_pk(i, *table, *m_tbl_def)) {
      int packed_size;
      const Rdb_key_def &kd = *m_key_descr_arr[i];

      // The unique key should be locked so that behavior is
      // similar to InnoDB and reduce conflicts. The key
      // used for locking does not include the extended fields.
      const KEY *key_info = &table->key_info[i];
      if (key_info->flags & HA_NOSAME) {
        uint user_defined_key_parts = key_info->user_defined_key_parts;
        uint n_null_fields = 0;

        packed_size = kd.pack_record(table, m_pack_buffer, buf,
                                     m_sk_packed_tuple, nullptr, false, 0,
                                     user_defined_key_parts, &n_null_fields);

        // NULL fields are considered unique, so no lock is needed
        if (n_null_fields == 0) {
          rocksdb::Slice sk_slice(
              reinterpret_cast<const char *>(m_sk_packed_tuple), packed_size);
          const rocksdb::Status s = get_for_update(tx, kd, sk_slice);
          if (!s.ok()) {
            DBUG_RETURN(tx->set_status_error(table->in_use, s, kd, m_tbl_def));
          }
        }
      }

      if (kd.is_partial_index()) {
        // Obtain shared lock on prefix.
        int rc = acquire_prefix_lock(kd, tx, buf);
        if (rc) DBUG_RETURN(rc);
      }

      packed_size = kd.pack_record(table, m_pack_buffer, buf, m_sk_packed_tuple,
                                   nullptr, false, hidden_pk_id);
      rocksdb::Slice secondary_key_slice(
          reinterpret_cast<const char *>(m_sk_packed_tuple), packed_size);
      s = tx->get_indexed_write_batch().SingleDelete(kd.get_cf(),
                                                     secondary_key_slice);
      if (!s.ok()) {
        DBUG_RETURN(rdb_error_to_mysql(s));
      }
    }
  }

  tx->incr_delete_count();
  tx->log_table_write_op(m_tbl_def);

  if (do_bulk_commit(tx)) {
    DBUG_RETURN(HA_ERR_ROCKSDB_BULK_LOAD);
  }

  // Not protected by ddl_manger lock for performance
  // reasons. This is an estimate value anyway.
  dec_table_n_rows();
  update_table_stats_if_needed();
  update_row_stats(ROWS_DELETED);

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

rocksdb::Status ha_rocksdb::delete_or_singledelete(
    uint index, Rdb_transaction *const tx,
    rocksdb::ColumnFamilyHandle *const column_family,
    const rocksdb::Slice &key) {
  const bool assume_tracked = can_assume_tracked(ha_thd());
  if (can_use_single_delete(index)) {
    return tx->single_delete(column_family, key, assume_tracked);
  }
  return tx->delete_key(column_family, key, assume_tracked);
}

int ha_rocksdb::adjust_handler_stats_table_scan(ha_statistics *ha_stats,
                                                Rdb_tbl_def *tbl_def) {
  DBUG_ENTER_FUNC();

  bool should_recalc_stats = false;
  if (static_cast<longlong>(ha_stats->data_file_length) < 0) {
    ha_stats->data_file_length = 0;
    should_recalc_stats = true;
  }

  if (static_cast<longlong>(ha_stats->index_file_length) < 0) {
    ha_stats->index_file_length = 0;
    should_recalc_stats = true;
  }

  if (static_cast<longlong>(ha_stats->records) < 0) {
    ha_stats->records = 1;
    should_recalc_stats = true;
  }

  if (should_recalc_stats) {
    // If any of the stats is corrupt, add the table to the index stats
    // recalc queue.
    rdb_is_thread.add_index_stats_request(tbl_def->full_tablename());
  }
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

int ha_rocksdb::update_stats(ha_statistics *ha_stats, Rdb_tbl_def *tbl_def,
                             bool from_handler) {
  /*
    Test only to simulate corrupted stats
  */
  DBUG_EXECUTE_IF("myrocks_simulate_negative_stats", {
    auto pk_def = tbl_def->get_pk_def();
    pk_def->m_stats.m_actual_disk_size = -pk_def->m_stats.m_actual_disk_size;
  });

  rocksdb_get_stats(ha_stats, tbl_def);
  if (rocksdb_table_stats_use_table_scan) {
    int ret = adjust_handler_stats_table_scan(ha_stats, tbl_def);
    if (ret != HA_EXIT_SUCCESS) {
      return ret;
    }
  } else {
    int ret = adjust_handler_stats_sst_and_memtable(ha_stats, tbl_def);
    if (ret != HA_EXIT_SUCCESS) {
      return ret;
    }
  }

  if (rocksdb_debug_optimizer_n_rows > 0) {
    ha_stats->records = rocksdb_debug_optimizer_n_rows;
  }

  if (ha_stats->records != 0) {
    ha_stats->mean_rec_length = ha_stats->data_file_length / ha_stats->records;
  }

  // Skip the rest if we are called from ha_rocksdb::info which will perform
  // following updates based on flag. Alawys update auto_inc_val is expensive
  // from ha_rocksdb::info as it involves a DBImpl::Get so we don't want to
  // do that in steady state. When called from rocksdb_get_table_statistics
  // it is fine as it is much less frequent
  if (!from_handler) {
    // HA_STATUS_TIME
    ha_stats->update_time = tbl_def->m_update_time;

    // HA_STATUS_AUTO
    // Because we haven't opened the table yet, we need to load auto incr
    // value here. Note we won't know if the table actually has auto incr
    // without opening the table, so there is a corner case it'll end up
    // being NULL if the table has just been created and haven't been
    // opened yet - InnoDB has the same issue
    if (tbl_def->m_auto_incr_val == 0) {
      // Unfortunately in this case we don't know if we actually have auto
      // increment without opening the table, so we'd have to load the value
      // always even if the table doesn't have auto increment
      const GL_INDEX_ID &gl_index_id = tbl_def->get_autoincr_gl_index_id();
      if (!dict_manager.get_dict_manager_selector_const(gl_index_id.cf_id)
               ->get_auto_incr_val(gl_index_id,
                                   &ha_stats->auto_increment_value)) {
        ha_stats->auto_increment_value = 0;
      }
    } else {
      ha_stats->auto_increment_value = tbl_def->m_auto_incr_val;
    }
  }

  return HA_EXIT_SUCCESS;
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    HA_EXIT_FAILURE  Error
*/
int ha_rocksdb::info(uint flag) {
  DBUG_ENTER_FUNC();

  if (!table) DBUG_RETURN(HA_EXIT_FAILURE);

  if (flag & HA_STATUS_VARIABLE) {
    int ret = update_stats(&stats, m_tbl_def, /* from_handler */ true);
    if (ret != HA_EXIT_SUCCESS) {
      return ret;
    }
  }

  if (flag & (HA_STATUS_VARIABLE | HA_STATUS_CONST)) {
    ref_length = m_pk_descr->max_storage_fmt_length();

    for (uint i = 0; i < m_tbl_def->m_key_count; i++) {
      if (is_hidden_pk(i, *table, *m_tbl_def)) {
        continue;
      }
      KEY *const k = &table->key_info[i];
      auto records = stats.records;
      for (uint j = 0; j < k->actual_key_parts; j++) {
        const Rdb_index_stats &k_stats = m_key_descr_arr[i]->m_stats;
        rec_per_key_t x = REC_PER_KEY_UNKNOWN;

        // Doesn't make sense to calculate cardinality if there are no records
        if (records > 0) {
          if (k_stats.m_distinct_keys_per_prefix.size() > j &&
              k_stats.m_distinct_keys_per_prefix[j] > 0) {
            x = (rec_per_key_t)k_stats.m_rows /
                k_stats.m_distinct_keys_per_prefix[j];

            /*
              If the number of rows is less than the number of prefixes (due to
              sampling), the average number of rows with the same prefix is 1.
             */
            if (x < 1) {
              x = 1;
            }
          }

          if ((x == REC_PER_KEY_UNKNOWN &&
               rocksdb_debug_optimizer_no_zero_cardinality) ||
              rocksdb_debug_optimizer_n_rows > 0) {
            // Fake cardinality implementation. For example, (idx1, idx2, idx3)
            // index
            // will have rec_per_key for (idx1)=4, (idx1,2)=2, and (idx1,2,3)=1.
            // rec_per_key for the whole index is 1, and multiplied by 2^n if
            // n suffix columns of the index are not used.
            if (rocksdb_debug_cardinality_multiplier == 2) {
              x = 1 << (k->actual_key_parts - j - 1);
            } else {
              x = 1;
              for (uint kp = 1; kp <= k->actual_key_parts - j - 1; kp++) {
                x *= rocksdb_debug_cardinality_multiplier;
              }
            }
          }

          if (x > records) x = records;
        }

        // 1 <= x <= records, or x = REC_PER_KEY_UNKNOWN
        k->set_records_per_key(j, x);
      }
    }

    stats.create_time = m_tbl_def->get_create_time();
  }

  if (flag & HA_STATUS_TIME) {
    stats.update_time = m_tbl_def->m_update_time;
  } else {
    if (flag & HA_STATUS_VARIABLE) {
      if (stats.records == 0) {
        // We should return records >= 1 since MyRocks does not set
        // HA_STATS_RECORDS_IS_EXACT. However, for SHOW TABLE STATUS, we still
        // want to show the best estimate, so we only adjust if !(flag &
        // HA_STATUS_TIME).
        //
        // There is a similar comment about this adjustment in
        // ha_innobase::info_low.
        stats.records++;
      }
    }
  }

  if (flag & HA_STATUS_ERRKEY) {
    /*
      Currently we support only primary keys so we know which key had a
      uniqueness violation.
    */
    errkey = m_dupp_errkey;
  }

  if (flag & HA_STATUS_AUTO) {
    stats.auto_increment_value = m_tbl_def->m_auto_incr_val;
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

void ha_rocksdb::position(const uchar *const record) {
  DBUG_ENTER_FUNC();

  longlong hidden_pk_id = 0;
  if (has_hidden_pk(*table) && read_hidden_pk_id_from_rowkey(&hidden_pk_id)) {
    assert(false);  // should never reach here
  }

  /*
    Get packed primary key value from the record.

    (Note: m_last_rowkey has the packed PK of last-read-row, which allows to
    handle most cases, but there is an exception to this: when slave applies
    RBR events, it fills the record and then calls position(); rnd_pos())

    Also note that we *can* rely on PK column values being available. This is
    because table_flags() includes HA_PRIMARY_KEY_REQUIRED_FOR_POSITION bit.
    When that is true, table->prepare_for_position() adds PK columns into the
    read set (this may potentially disable index-only access when PK column
    cannot be restored from its mem-comparable form in the secondary indexes).
  */
  const uint packed_size = m_pk_descr->pack_record(
      table, m_pack_buffer, record, ref, nullptr, false, hidden_pk_id);

  /*
    It could be that mem-comparable form of PK occupies less than ref_length
    bytes. Fill the remainder with zeros.
  */
  if (ref_length > packed_size) {
    memset(ref + packed_size, 0, ref_length - packed_size);
  }

  DBUG_VOID_RETURN;
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::rnd_pos(uchar *const buf, uchar *const pos) {
  DBUG_ENTER_FUNC();

  check_build_decoder();

  int rc;
  size_t len;

  ha_statistic_increment(&System_status_var::ha_read_rnd_count);
  len = m_pk_descr->key_length(table,
                               rocksdb::Slice((const char *)pos, ref_length));
  if (len == size_t(-1)) {
    DBUG_RETURN(
        handle_rocksdb_corrupt_data_error(ha_thd())); /* Data corruption? */
  }

  rc = get_row_by_rowid(buf, pos, len);

  if (!rc) {
    update_row_stats(ROWS_READ);
  }

  DBUG_RETURN(rc);
}

/*
  @brief
    Calculate (if needed) the bitmap of indexes that are modified by the
    current query

  @detail
    The calculation done by checking index definitions against the
  table->write_set
    column bitmap.
*/

void ha_rocksdb::calc_updated_indexes() {
  m_update_scope.clear_all();

  for (uint keynr = 0; keynr < table->s->keys; keynr++) {
    const Rdb_key_def &kd = *m_key_descr_arr[keynr];
    /* Walk over all key parts, including the "extended key" suffix */
    const uint key_parts = kd.get_key_parts();
    for (uint kp = 0; kp < key_parts; kp++) {
      if (has_hidden_pk(*table) && kp + 1 == key_parts) break;

      Field *const field = kd.get_table_field_for_part_no(table, kp);
      if (bitmap_is_set(table->write_set, field->field_index())) {
        m_update_scope.set_bit(keynr);
        break;
      }
    }
  }
}

/**
  Update an existing row
  @param[in] old_data           nullptr for write, non-null for update
  @param[in] new_data           non-null for write/update
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::update_row(const uchar *const old_data, uchar *const new_data) {
  DBUG_ENTER_FUNC();

  assert(old_data == table->record[1]);
  assert(new_data == table->record[0]);
  assert(m_lock_rows == RDB_LOCK_WRITE);
  /*
    old_data points to record we're updating. It is the same as the record
    we've just read (for multi-table UPDATE, too, because SQL layer will make
    an rnd_pos() call to re-read the record before calling update_row())
  */
  assert(new_data == table->record[0]);

  ha_statistic_increment(&System_status_var::ha_update_count);
  const int rv = update_write_row(old_data, new_data);

  if (rv == 0) {
    update_table_stats_if_needed();
    update_row_stats(ROWS_UPDATED);
  }

  DBUG_RETURN(rv);
}

void ha_rocksdb::update_table_stats_if_needed() {
  DBUG_ENTER_FUNC();

  if (!rocksdb_table_stats_use_table_scan) {
    DBUG_VOID_RETURN;
  }

  /*
    InnoDB performs a similar operation to update counters during query
    processing. Because the changes in MyRocks are made to a write batch,
    it is possible for the table scan cardinality calculation to trigger
    before the transaction performing the update commits. Hence the
    cardinality scan might miss the keys for these pending transactions.
  */
  uint64 counter = m_tbl_def->m_tbl_stats.m_stat_modified_counter++;
  uint64 n_rows = m_tbl_def->m_tbl_stats.m_stat_n_rows;

  if (counter > std::max(rocksdb_table_stats_recalc_threshold_count,
                         static_cast<long long unsigned int>(
                             n_rows * rocksdb_table_stats_recalc_threshold_pct /
                             100.0))) {
    // Add the table to the recalc queue
    rdb_is_thread.add_index_stats_request(m_tbl_def->full_tablename());
    m_tbl_def->m_tbl_stats.m_stat_modified_counter = 0;
  }

  DBUG_VOID_RETURN;
}

/** Inform the storage engine about the THR_LOCK that server would have acquired
for this statement for this table, so that the storage engine could decide on
its internal locking.
@param[in]      thd     user thread handle
@param[in]      to      pointer to the current element in an array of pointers
                        to THR_LOCK structs. Returned without modifications.
@param[in]      lock_type       requested lock type
@return 'to' parameter. */
THR_LOCK_DATA **ha_rocksdb::store_lock(THD *const thd, THR_LOCK_DATA **to,
                                       enum thr_lock_type lock_type) {
  DBUG_ENTER_FUNC();

  assert(thd != nullptr);

  /* Make a decision about MyRocks's internal locking */
  if (lock_type >= TL_WRITE_ALLOW_WRITE) {
    m_lock_rows = RDB_LOCK_WRITE;
  } else if (lock_type == TL_READ_WITH_SHARED_LOCKS) {
    m_lock_rows = RDB_LOCK_READ;
  } else if (lock_type != TL_IGNORE) {
    m_lock_rows = RDB_LOCK_NONE;
    if (THDVAR(thd, lock_scanned_rows)) {
      /*
        The following logic was copied directly from
        ha_innobase::store_lock_with_x_type() in
        storage/innobase/handler/ha_innodb.cc and causes MyRocks to leave
        locks in place on rows that are in a table that is not being updated.
      */
      const uint sql_command = my_core::thd_sql_command(thd);
      bool in_lock_tables = my_core::thd_in_lock_tables(thd);
      if ((lock_type == TL_READ && in_lock_tables) ||
          (lock_type == TL_READ_HIGH_PRIORITY && in_lock_tables) ||
          lock_type == TL_READ_WITH_SHARED_LOCKS ||
          lock_type == TL_READ_NO_INSERT ||
          (lock_type != TL_IGNORE && sql_command != SQLCOM_SELECT)) {
        ulong tx_isolation = my_core::thd_tx_isolation(thd);
        if (sql_command != SQLCOM_CHECKSUM &&
            ((my_core::thd_test_options(thd, OPTION_BIN_LOG) &&
              tx_isolation > ISO_READ_COMMITTED) ||
             tx_isolation == ISO_SERIALIZABLE ||
             (lock_type != TL_READ && lock_type != TL_READ_NO_INSERT) ||
             (sql_command != SQLCOM_INSERT_SELECT &&
              sql_command != SQLCOM_REPLACE_SELECT &&
              sql_command != SQLCOM_UPDATE && sql_command != SQLCOM_DELETE &&
              sql_command != SQLCOM_CREATE_TABLE))) {
          m_lock_rows = RDB_LOCK_READ;
        }
      }
    }
  }

  m_locked_row_action = THR_WAIT;
  if (lock_type != TL_IGNORE) {
    auto action = table->pos_in_table_list->lock_descriptor().action;
    switch (action) {
      case THR_SKIP:
        m_locked_row_action = THR_SKIP;
        break;
      case THR_NOWAIT:
        m_locked_row_action = THR_NOWAIT;
        break;
      default:
        break;
    }
  }

#ifndef NDEBUG
  const auto *ha_data = get_ha_data_or_null(thd);
  if (ha_data != nullptr) {
    const auto *transaction = ha_data->get_trx();
    if (transaction != nullptr) {
      assert(thd == transaction->get_thd());
      assert(!transaction->is_ac_nl_ro_rc_transaction() ||
             m_lock_rows == RDB_LOCK_NONE);
    }
  }
#endif

  DBUG_RETURN(to);
}

void ha_rocksdb::read_thd_vars(THD *const thd) {
  m_store_row_debug_checksums = THDVAR(thd, store_row_debug_checksums);
  m_converter->set_verify_row_debug_checksums(
      THDVAR(thd, verify_row_debug_checksums));
  m_checksums_pct = THDVAR(thd, checksums_pct);
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (cannot be SE-specific)
*/
int ha_rocksdb::external_lock(THD *const thd, int lock_type) {
  DBUG_ENTER_FUNC();

  assert(thd != nullptr);

  int res = HA_EXIT_SUCCESS;

  if (lock_type == F_UNLCK) {
    Rdb_transaction *const tx = get_tx_from_thd(thd);

    if (tx) {
      tx->io_perf_end_and_record(&m_io_perf);
      assert(tx->m_n_mysql_tables_in_use > 0);
      tx->m_n_mysql_tables_in_use--;
      if (tx->m_n_mysql_tables_in_use == 0 && is_autocommit(*thd)) {
        /*
          Do like InnoDB: when we get here, it's time to commit a
          single-statement transaction. In the case of rollback, it will already
          be done in rocksdb_rollback, and the commit call will be a no-op.
        */
        if (tx->commit()) {
          res = HA_ERR_INTERNAL_ERROR;
        }
      }
    }
  } else {
    if (my_core::thd_tx_isolation(thd) < ISO_READ_COMMITTED ||
        my_core::thd_tx_isolation(thd) > ISO_REPEATABLE_READ) {
      my_error(ER_ISOLATION_MODE_NOT_SUPPORTED, MYF(0),
               tx_isolation_names[my_core::thd_tx_isolation(thd)]);
      DBUG_RETURN(HA_ERR_UNSUPPORTED);
    }

    if (lock_type == F_WRLCK) {
      int binlog_format = my_core::thd_binlog_format(thd);
      bool unsafe_for_binlog = THDVAR(thd, unsafe_for_binlog);
      if (!thd->rli_slave && !unsafe_for_binlog &&
          binlog_format != BINLOG_FORMAT_ROW &&
          binlog_format != BINLOG_FORMAT_UNSPEC &&
          thd_sqlcom_can_generate_row_events(thd) &&
          my_core::thd_binlog_filter_ok(thd)) {
        my_error(ER_REQUIRE_ROW_BINLOG_FORMAT, MYF(0));
        DBUG_RETURN(HA_ERR_UNSUPPORTED);
      }
    }

    if (skip_unique_check()) {
      if ((thd->lex->sql_command == SQLCOM_INSERT ||
           thd->lex->sql_command == SQLCOM_LOAD ||
           thd->lex->sql_command == SQLCOM_REPLACE) &&
          (thd->lex->duplicates == DUP_REPLACE ||
           thd->lex->duplicates == DUP_UPDATE)) {
        my_error(ER_ON_DUPLICATE_DISABLED, MYF(0), thd->query().str);
        DBUG_RETURN(HA_ERR_UNSUPPORTED);
      }
    }

    /*
      It's nice to do the following on start of every statement. The problem
      is, handler->start_stmt() is not called for INSERTs.
      So, we put this code here.
    */
    Rdb_transaction *const tx = get_or_create_tx(thd);
    read_thd_vars(thd);

    if (lock_type == F_WRLCK) {
      if (tx->is_tx_read_only()) {
        my_error(ER_UPDATES_WITH_CONSISTENT_SNAPSHOT, MYF(0));
        DBUG_RETURN(HA_ERR_UNSUPPORTED);
      }

      /*
        SQL layer signals us to take a write lock. It does so when starting DML
        statement. We should put locks on the rows we're reading.

        Note: sometimes, external_lock() can be called without a prior
        ::store_lock call.  That's why we need to set lock_* members here, too.
      */
      m_lock_rows = RDB_LOCK_WRITE;

      if (thd->lex->sql_command == SQLCOM_CREATE_INDEX ||
          thd->lex->sql_command == SQLCOM_DROP_INDEX ||
          thd->lex->sql_command == SQLCOM_ALTER_TABLE) {
        tx->set_ddl_transaction();
      }
    }
    tx->m_n_mysql_tables_in_use++;
    rocksdb_register_tx(rocksdb_hton, thd, tx);
    tx->io_perf_start(&m_io_perf);
  }

  DBUG_RETURN(res);
}

/**
  @note
  A quote from ha_innobase::start_stmt():
  <quote>
  MySQL calls this function at the start of each SQL statement inside LOCK
  TABLES. Inside LOCK TABLES the ::external_lock method does not work to
  mark SQL statement borders.
  </quote>

  @return
    HA_EXIT_SUCCESS  OK
*/

int ha_rocksdb::start_stmt(THD *const thd, thr_lock_type lock_type) {
  DBUG_ENTER_FUNC();

  assert(thd != nullptr);

  Rdb_transaction *const tx = get_or_create_tx(thd);
  read_thd_vars(thd);
  rocksdb_register_tx(ht, thd, tx);
  tx->io_perf_start(&m_io_perf);

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

[[nodiscard]] static rocksdb::Range get_range(uint32_t i, uchar *buf,
                                              int offset1, int offset2) {
  uchar *buf_begin = buf;
  uchar *buf_end = buf + Rdb_key_def::INDEX_NUMBER_SIZE;
  rdb_netbuf_store_index(buf_begin, i + offset1);
  rdb_netbuf_store_index(buf_end, i + offset2);

  return rocksdb::Range(
      rocksdb::Slice((const char *)buf_begin, Rdb_key_def::INDEX_NUMBER_SIZE),
      rocksdb::Slice((const char *)buf_end, Rdb_key_def::INDEX_NUMBER_SIZE));
}

[[nodiscard]] static rocksdb::Range get_range(const Rdb_key_def &kd, uchar *buf,
                                              int offset1, int offset2) {
  return get_range(kd.get_index_number(), buf, offset1, offset2);
}

rocksdb::Range ha_rocksdb::get_range(const Rdb_key_def &kd, uchar *buf) {
  if (kd.m_is_reverse_cf) {
    return myrocks::get_range(kd, buf, 1, 0);
  } else {
    return myrocks::get_range(kd, buf, 0, 1);
  }
}

rocksdb::Range ha_rocksdb::get_range(int i, uchar *buf) const {
  return get_range(*m_key_descr_arr[i], buf);
}

// Only called for indexes whose persistent pending-drop record is committed.
// Failures leave that record in place so cleanup can be retried after restart.
static rocksdb::Status delete_range(rocksdb::ColumnFamilyHandle *cfh,
                                    const rocksdb::Range &range) {
  rocksdb::WriteBatch batch;
  auto status = batch.DeleteRange(cfh, range.start, range.limit);
  if (!status.ok()) return status;

  // Followed the same policy as we do in Rdb_dict_manager::commit.
  rocksdb::TransactionDBWriteOptimizations optimize;
  optimize.skip_concurrency_control = true;
  optimize.skip_duplicate_key_check = true;
  status = DBUG_EVALUATE_IF(
      "rocksdb_delete_range_write_failure",
      rocksdb::Status::IOError("injected DeleteRange write error"),
      rdb->Write(rocksdb::WriteOptions(), optimize, &batch));

  if (status.ok() &&
      (!rdb_sync_wal_supported() ||
       DBUG_EVALUATE_IF("rocksdb_delete_range_flush_failure", true, false))) {
    // If we don't support SyncWAL, do a flush at least.
    status = DBUG_EVALUATE_IF(
        "rocksdb_delete_range_flush_failure",
        rocksdb::Status::IOError("injected DeleteRange flush error"),
        rdb->FlushWAL(false));
  }
  return status;
}

/*
 This function is called with total_order_seek=true, but
 upper/lower bound setting is not necessary.
 Boundary set is useful when there is no matching key,
 but in drop_index_thread's case, it means index is marked as removed,
 so no further seek will happen for the index id.
*/
static bool is_myrocks_index_empty(rocksdb::ColumnFamilyHandle *cfh,
                                   const bool is_reverse_cf,
                                   const rocksdb::ReadOptions &read_opts,
                                   const uint index_id) {
  bool index_removed = false;
  uchar key_buf[Rdb_key_def::INDEX_NUMBER_SIZE] = {0};
  rdb_netbuf_store_uint32(key_buf, index_id);
  const rocksdb::Slice key =
      rocksdb::Slice(reinterpret_cast<char *>(key_buf), sizeof(key_buf));
  std::unique_ptr<rocksdb::Iterator> it(rdb->NewIterator(read_opts, cfh));
  rocksdb_smart_seek(is_reverse_cf, it.get(), key);
  if (!it->Valid()) {
    index_removed = true;
  } else {
    if (memcmp(it->key().data(), key_buf, Rdb_key_def::INDEX_NUMBER_SIZE)) {
      // Key does not have same prefix
      index_removed = true;
    }
  }
  return index_removed;
}

/*
  Drop index thread's main logic
*/

void Rdb_drop_index_thread::run() {
  RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
  auto dict_manager_list = dict_manager.get_all_dict_manager_selector();
  for (;;) {
    // The stop flag might be set by shutdown command
    // after drop_index_thread releases signal_mutex
    // (i.e. while executing expensive Seek()). To prevent drop_index_thread
    // from entering long cond_timedwait, checking if stop flag
    // is true or not is needed, with drop_index_interrupt_mutex held.
    if (m_killed) {
      break;
    }
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    bool is_drop_index_empty = true;
    for (Rdb_dict_manager *local_dict_manager : dict_manager_list) {
      if (!local_dict_manager->is_drop_index_empty()) {
        is_drop_index_empty = false;
        break;
      }
    }
    ts.tv_sec += is_drop_index_empty ? 24 * 60 * 60  // no filtering
                                     : 60;           // filtering

    const auto ret MY_ATTRIBUTE((__unused__)) =
        mysql_cond_timedwait(&m_signal_cond, &m_signal_mutex, &ts);
    if (m_killed) {
      break;
    }
    // make sure, no program error is returned
    assert(ret == 0 || ret == ETIMEDOUT);
    RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
#ifndef NDEBUG
    rdb_dbug_pause_while_set("rocksdb_pause_drop_index_thread", "",
                             [this]() { return m_killed != THD::NOT_KILLED; });
    if (m_killed) {
      // Shutdown ended the pause: stop without another drop pass, as the
      // check after the wait above does. The mutex is held on loop exit.
      RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
      break;
    }
#endif
    for (Rdb_dict_manager *local_dict_manager : dict_manager_list) {
      std::unordered_set<GL_INDEX_ID> indices;
      local_dict_manager->get_ongoing_drop_indexes(&indices);
      if (!indices.empty()) {
        std::unordered_set<GL_INDEX_ID> finished;
        rocksdb::ReadOptions read_opts;
        read_opts.total_order_seek = true;  // disable bloom filter

        for (const auto d : indices) {
          uint32 cf_flags = 0;
          if (!local_dict_manager->get_cf_flags(d.cf_id, &cf_flags)) {
            LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                            "Failed to get column family flags "
                            "from cf id %u. MyRocks data dictionary may "
                            "get corrupted.",
                            d.cf_id);
            abort();
          }

          std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
              cf_manager.get_cf(d.cf_id);
          assert(cfh);

          if (local_dict_manager->get_dropped_cf(d.cf_id)) {
            finished.insert(d);
            continue;
          }

          const bool is_reverse_cf = cf_flags & Rdb_key_def::REVERSE_CF_FLAG;

          uchar buf[Rdb_key_def::INDEX_NUMBER_SIZE * 2];
          rocksdb::Range range = get_range(
              d.index_id, buf, is_reverse_cf ? 1 : 0, is_reverse_cf ? 0 : 1);

          rocksdb::Status status = DeleteFilesInRange(
              rdb->GetBaseDB(), cfh.get(), &range.start, &range.limit);
          if (!status.ok()) {
            if (status.IsIncomplete()) {
              continue;
            } else if (status.IsShutdownInProgress()) {
              break;
            }
            rdb_handle_io_error(status, RDB_IO_ERROR_BG_THREAD);
          }

          status = rocksdb_enable_delete_range_for_drop_index
                       ? delete_range(cfh.get(), range)
                       : rdb->CompactRange(getCompactRangeOptions(), cfh.get(),
                                           &range.start, &range.limit);
          if (!status.ok()) {
            if (status.IsIncomplete()) {
              continue;
            } else if (status.IsShutdownInProgress()) {
              break;
            }
            rdb_handle_io_error(status, RDB_IO_ERROR_BG_THREAD);
            continue;
          }
          if (is_myrocks_index_empty(cfh.get(), is_reverse_cf, read_opts,
                                     d.index_id)) {
            finished.insert(d);
          }
        }

        if (!finished.empty()) {
          local_dict_manager->finish_drop_indexes(finished);
        }
      }

      DBUG_EXECUTE_IF("rocksdb_drop_cf", {
        THD *thd = new THD();
        thd->thread_stack = reinterpret_cast<char *>(&(thd));
        thd->store_globals();

        static const char act[] = "now wait_for ready_to_drop_cf";
        assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

        thd->restore_globals();
        delete thd;
      });

      // Remove dropped column family
      // 1. Get all cf ids from ongoing_index_drop.
      // 2. Get all cf ids for cfs marked as dropped.
      // 3. If a cf id is in the list of ongoing_index_drop
      // , skip removing this cf. It will be removed later.
      // 4. If it is not, proceed to remove the cf.
      //
      // This should be under dict_manager lock

      {
        std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
        std::unordered_set<uint32> dropped_cf_ids;
        local_dict_manager->get_all_dropped_cfs(&dropped_cf_ids);

        if (!dropped_cf_ids.empty()) {
          std::unordered_set<GL_INDEX_ID> ongoing_drop_indices;
          local_dict_manager->get_ongoing_drop_indexes(&ongoing_drop_indices);

          std::unordered_set<uint32> ongoing_drop_cf_ids;
          for (const auto index : ongoing_drop_indices) {
            ongoing_drop_cf_ids.insert(index.cf_id);
          }

          for (const auto cf_id : dropped_cf_ids) {
            if (ongoing_drop_cf_ids.find(cf_id) == ongoing_drop_cf_ids.end()) {
              cf_manager.remove_dropped_cf(local_dict_manager, cf_id);
            }
          }
        }
      }

      DBUG_EXECUTE_IF("rocksdb_drop_cf", {
        std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
        std::unordered_set<uint32> dropped_cf_ids;
        local_dict_manager->get_all_dropped_cfs(&dropped_cf_ids);
        if (dropped_cf_ids.empty()) {
          THD *thd = new THD();
          thd->thread_stack = reinterpret_cast<char *>(&(thd));
          thd->store_globals();

          static const char act[] = "now signal drop_cf_done";
          assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

          thd->restore_globals();
          delete thd;
        }
      });
    }
    RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
  }

  RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
}

Rdb_tbl_def *ha_rocksdb::get_table_if_exists(const char *const tablename) {
  assert(tablename != nullptr);

  std::string str;
  if (rdb_normalize_tablename(tablename, &str) != HA_EXIT_SUCCESS) {
    // We were not passed table name?
    assert(0);
    return nullptr;
  }

  return ddl_manager.find(str);
}

/*
  Overload func for delete table ---it deletes table meta data in data
  dictionary immediately and delete real data in background thread(async)

  @param tbl       IN      MyRocks table definition

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/
int ha_rocksdb::delete_table(Rdb_tbl_def *const tbl) {
  DBUG_ENTER_FUNC();

  assert(tbl != nullptr);
  assert(m_tbl_def == nullptr || m_tbl_def == tbl);
  uint table_default_cf_id = tbl->m_key_descr_arr[0]->get_gl_index_id().cf_id;
  auto local_dict_manager =
      dict_manager.get_dict_manager_selector_non_const(table_default_cf_id);
  auto batch = Rdb_dict_manager::begin();

  DBUG_EXECUTE_IF("rocksdb_before_delete_table", {
    static constexpr char act[] =
        "now signal ready_to_mark_cf_dropped_before_delete_table wait_for "
        "mark_cf_dropped_done_before_delete_table";
    assert(!debug_sync_set_action(ha_thd(), STRING_WITH_LEN(act)));
  });

  {
    std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
    // Commit the pending-drop records with the dictionary change before any
    // destructive cleanup. The worker owns retries, including after restart.
    local_dict_manager->add_drop_table(tbl->m_key_descr_arr, tbl->m_key_count,
                                       batch);
    /*
      Remove the table entry in data dictionary (this will also remove it from
      the persistent data dictionary).
    */
    ddl_manager.remove(tbl, batch, table_default_cf_id, true);

    int err = local_dict_manager->commit(batch);
    if (err) {
      DBUG_RETURN(err);
    }
  }

  DBUG_EXECUTE_IF("rocksdb_after_delete_table", {
    static constexpr char act[] =
        "now signal ready_to_mark_cf_dropped_after_delete_table "
        "wait_for mark_cf_dropped_done_after_delete_table";
    assert(!debug_sync_set_action(ha_thd(), STRING_WITH_LEN(act)));
  });

  rdb_drop_idx_thread.signal();
  // avoid dangling pointer
  m_tbl_def = nullptr;
  m_iterator = nullptr;
  m_pk_iterator = nullptr;
  inited = NONE;
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
  Note: the following function is called when the table is not open. That is,
  this->table==nullptr, pk_key_descr==nullptr, etc.

  tablename points to line in form "./dbname/tablename".

  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (can be SE-specific)
*/

int ha_rocksdb::delete_table(const char *const tablename,
                             const dd::Table *table_def
                                 MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  assert(tablename != nullptr);

  /* Find the table in the hash */
  Rdb_tbl_def *const tbl = get_table_if_exists(tablename);
  if (!tbl) {
    DBUG_RETURN(HA_ERR_NO_SUCH_TABLE);
  }

  DBUG_RETURN(delete_table(tbl));
}

/**
  @return
    HA_EXIT_SUCCESS  OK
    other            HA_ERR error code (cannot be SE-specific)
*/
int ha_rocksdb::rename_table(
    const char *const from, const char *const to,
    const dd::Table *from_table_def MY_ATTRIBUTE((__unused__)),
    dd::Table *to_table_def MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  std::string from_str;
  std::string to_str;
  std::string from_db;
  std::string to_db;
  int rc;

  if (rdb_is_tablename_normalized(from)) {
    from_str = from;
  } else {
    rc = rdb_normalize_tablename(from, &from_str);
    if (rc != HA_EXIT_SUCCESS) {
      DBUG_RETURN(rc);
    }
  }

  rc = rdb_split_normalized_tablename(from_str, &from_db);
  if (rc != HA_EXIT_SUCCESS) {
    DBUG_RETURN(rc);
  }

  if (rdb_is_tablename_normalized(to)) {
    to_str = to;
  } else {
    rc = rdb_normalize_tablename(to, &to_str);
    if (rc != HA_EXIT_SUCCESS) {
      DBUG_RETURN(rc);
    }
  }

  rc = rdb_split_normalized_tablename(to_str, &to_db);
  if (rc != HA_EXIT_SUCCESS) {
    DBUG_RETURN(rc);
  }

  // If the user changed the database part of the name then validate that the
  // 'to' database exists.
  if (from_db != to_db && !rdb_database_exists(to_db)) {
    // If we return a RocksDB specific error code here we get
    // "error: 206 - Unknown error 206".  InnoDB gets
    // "error -1 - Unknown error -1" so let's match them.
    DBUG_RETURN(-1);
  }

  DBUG_EXECUTE_IF("gen_sql_table_name", to_str = to_str + "_rdb_only";);

  auto local_dict_manager =
      dict_manager.get_dict_manager_selector_non_const(is_tmp_table(from_str));

  auto batch = Rdb_dict_manager::begin();

  // rename table is under dict_manager lock, and the cfs used
  // by indices of this table cannot be dropped during the process.
  std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
  if (ddl_manager.rename(from_str, to_str, batch)) {
    rc = HA_ERR_ROCKSDB_INVALID_TABLE;
  } else {
    rc = local_dict_manager->commit(batch);
  }
  DBUG_RETURN(rc);
}

/**
  check_if_incompatible_data() called if ALTER TABLE can't detect otherwise
  if new and old definition are compatible

  @details If there are no other explicit signs like changed number of
  fields this function will be called by compare_tables()
  (sql/sql_tables.cc) to decide should we rewrite whole table or only .frm
  file.

*/

bool ha_rocksdb::check_if_incompatible_data(HA_CREATE_INFO *const info,
                                            uint table_changes) {
  DBUG_ENTER_FUNC();

  assert(info != nullptr);

  // this function is needed only for online alter-table
  DBUG_RETURN(COMPATIBLE_DATA_NO);
}

/**
  @return 0 on success
*/
int ha_rocksdb::extra(enum ha_extra_function operation) {
  DBUG_TRACE;
  myrocks::Rdb_transaction *tx = nullptr;
  int rtn = HA_EXIT_SUCCESS;
  switch (operation) {
    case HA_EXTRA_KEYREAD:
      m_keyread_only = true;
      break;
    case HA_EXTRA_NO_KEYREAD:
      m_keyread_only = false;
      break;
    case HA_EXTRA_FLUSH:
      /*
        If the table has blobs, then they are part of m_retrieved_record.
        This call invalidates them.
      */
      m_retrieved_record.Reset();
      m_dup_key_retrieved_record.Reset();
      break;
    case HA_EXTRA_INSERT_WITH_UPDATE:
      // INSERT ON DUPLICATE KEY UPDATE
      if (rocksdb_enable_insert_with_update_caching) {
        m_insert_with_update = true;
      }
      break;
    case HA_EXTRA_NO_IGNORE_DUP_KEY:
      // PAIRED with HA_EXTRA_INSERT_WITH_UPDATE or HA_EXTRA_WRITE_CAN_REPLACE
      // that indicates the end of REPLACE / INSERT ON DUPLICATE KEY
      m_insert_with_update = false;
      break;
    case HA_EXTRA_END_ALTER_COPY: {
      tx = get_tx_from_thd(ha_thd());
      // Pass the table, so that a new unique key is checked for duplicates as
      // in an in-place ALTER, also with
      // rocksdb_bulk_load_enable_unique_key_check off.
      uint dup_keyno = MAX_KEY;
      rtn = tx->commit_bulk_load(nullptr, true, table, &dup_keyno);
      if (rtn == ER_DUP_ENTRY && !ha_thd()->is_error()) {
        // The table is the intermediate one: name the key after the ALTERed
        // table.
        const Table_ref *const altered =
            ha_thd()->lex->query_block->get_table_list();
        print_keydup_error(
            table,
            dup_keyno < table->s->keys ? &table->key_info[dup_keyno] : nullptr,
            MYF(0), altered != nullptr ? altered->table_name : nullptr);
      }
      DBUG_EXECUTE_IF("myrocks_end_alter_copy_failure",
                      { rtn = HA_EXIT_FAILURE; });
      break;
    }
    default:
      break;
  }

  return rtn;
}

/*
  Given a starting key and an ending key, estimate the number of rows that
  will exist between the two keys.
*/
ha_rows ha_rocksdb::records_in_range(uint inx, key_range *const min_key,
                                     key_range *const max_key) {
  DBUG_ENTER_FUNC();
  auto *const thd = ha_thd();
  ha_rows ret = THDVAR(thd, records_in_range);
  if (ret) {
    DBUG_RETURN(ret);
  }
  if (table->force_index) {
    const ha_rows force_rows = THDVAR(thd, force_index_records_in_range);
    if (force_rows) {
      DBUG_RETURN(force_rows);
    }
  }

  const Rdb_key_def &kd = *m_key_descr_arr[inx];

  auto disk_size = kd.m_stats.m_actual_disk_size;
  if (disk_size == 0) disk_size = kd.m_stats.m_data_size;
  auto rows = kd.m_stats.m_rows;
  if (rows == 0 || disk_size == 0) {
    rows = 1;
    disk_size = ROCKSDB_ASSUMED_KEY_VALUE_DISK_SIZE;
  }
  ulonglong total_size = 0;
  ulonglong total_row = 0;
  records_in_range_internal(inx, min_key, max_key, disk_size, rows, &total_size,
                            &total_row);
  ret = total_row;
  /*
    GetApproximateSizes() gives estimates so ret might exceed stats.records.
    MySQL then decides to use full index scan rather than range scan, which
    is not efficient for most cases.
    To prevent this, changing estimated records slightly smaller than
    stats.records.
  */
  if (ret >= stats.records) {
    ret = stats.records * 0.99;
  }

  if (rocksdb_debug_optimizer_n_rows > 0) {
    ret = rocksdb_debug_optimizer_n_rows;
  } else if (ret == 0) {
    ret = 1;
  }

  DBUG_RETURN(ret);
}

// Budget shared by the whole dive, so one version-heavy key may consume more
// than the average per-row allowance. Each iterator call is independently
// bounded too; checking cumulative work between calls permits at most one
// bounded call of overshoot.
static constexpr uint64_t RDB_RECORDS_IN_RANGE_DIVE_SKIPPED_KEYS_PER_ROW = 8;

/*
  PS-10110: Count keys in [start, end), reading at most max_rows keys
  (0 < max_rows <= RDB_RECORDS_IN_RANGE_DIVE_MAX_ROWS). Sets *capped if
  max_rows was reached. Key-only scan (no value unpack).

  Reads the base DB directly, not the current transaction's snapshot or
  write batch (same as the GetApproximate*() estimates this refines): a
  transaction that just wrote into the range may still see it as empty
  here. The count is exact over the base DB state, not over what the
  statement itself would read.

  Sets *dive_ok = false (count and *capped must be ignored) if killed, or on
  a non-ok iterator status - in practice only Status::Incomplete() from
  max_skippable_internal_keys, since a real I/O error/corruption instead
  aborts the server (rdb_handle_io_error(), same as any other RocksDB
  read here) unless rocksdb_io_error_action = IGNORE_ERROR.
*/
static uint64_t rdb_index_dive_in_range(THD *const thd, const Rdb_key_def &kd,
                                        const rocksdb::Slice &start,
                                        const rocksdb::Slice &end,
                                        uint64_t max_rows, bool *capped,
                                        bool *dive_ok) {
  assert(max_rows > 0);
  assert(max_rows <= RDB_RECORDS_IN_RANGE_DIVE_MAX_ROWS);

  rocksdb::ReadOptions read_opts;
  // The range may cross prefix-extractor prefixes, so a total-order seek
  // is required for correctness.
  read_opts.total_order_seek = true;
  read_opts.fill_cache = !THDVAR(thd, skip_fill_cache);
  const uint64_t total_skip_budget = std::min<uint64_t>(
      max_rows * RDB_RECORDS_IN_RANGE_DIVE_SKIPPED_KEYS_PER_ROW,
      RDB_RECORDS_IN_RANGE_DIVE_MAX_ROWS);
  read_opts.max_skippable_internal_keys = total_skip_budget;
  const auto saved_perf_level = rocksdb::GetPerfLevel();
  if (saved_perf_level < rocksdb::PerfLevel::kEnableCount) {
    rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
  }
  auto restore_perf_level =
      create_scope_guard([&]() { rocksdb::SetPerfLevel(saved_perf_level); });
  const auto skipped_keys = []() {
    const auto *perf = rocksdb::get_perf_context();
    return perf->internal_key_skipped_count +
           perf->internal_delete_skipped_count +
           perf->internal_recent_skipped_count;
  };
  const auto skipped_before = skipped_keys();
  // Hard stop at range end, honoring the same enable_iterate_bounds escape
  // hatch setup_iterator_bounds() uses elsewhere: the explicit key
  // comparison in the loop below is what actually enforces the bound, so
  // this is an optimization, not a correctness dependency. Reverse CF
  // swaps upper/lower bound.
  if (THDVAR(thd, enable_iterate_bounds)) {
    if (kd.m_is_reverse_cf) {
      read_opts.iterate_lower_bound = &end;
    } else {
      read_opts.iterate_upper_bound = &end;
    }
  }

  *capped = false;
  *dive_ok = true;
  DBUG_EXECUTE_IF("myrocks_records_in_range_dive_fail", {
    *dive_ok = false;
    return 0;
  });
  if (thd->killed) {
    *dive_ok = false;
    return 0;
  }

  const std::unique_ptr<rocksdb::Iterator> it(
      rdb->NewIterator(read_opts, kd.get_cf()));

  uint64_t count = 0;
  rocksdb_smart_seek(kd.m_is_reverse_cf, it.get(), start);
  while (is_valid_iterator(it.get())) {
    // RocksDB counts each forward step, and each entry a reverse step
    // inspects, as skipped too. Don't charge the rows counted to the budget.
    if (thd->killed ||
        skipped_keys() - skipped_before > total_skip_budget + count) {
      *dive_ok = false;
      break;
    }
    // Exclusive upper bound; bytewise compare works for both CF directions.
    if (it->key().compare(end) >= 0) break;
    if (++count >= max_rows) {
      *capped = true;
      break;
    }
    rocksdb_smart_next(kd.m_is_reverse_cf, it.get());
  }
  if (*dive_ok && !it->status().ok()) {
    // Status::Incomplete() isn't escalated by is_valid_iterator(), so
    // check it here too.
    *dive_ok = false;
  }
  // *capped is only set right after count reaches max_rows above, so the
  // two must agree here: callers rely on this to treat *capped as
  // exactly equivalent to "count == max_rows", not just "count is high".
  assert(!*capped || count == max_rows);
  return count;
}

void ha_rocksdb::records_in_range_internal(uint inx, key_range *const min_key,
                                           key_range *const max_key,
                                           int64 disk_size, int64 rows,
                                           ulonglong *total_size,
                                           ulonglong *row_count) {
  DBUG_ENTER_FUNC();

  const Rdb_key_def &kd = *m_key_descr_arr[inx];

  uint size1 = 0;
  if (min_key) {
    size1 = kd.pack_index_tuple(table, m_pack_buffer, m_sk_packed_tuple,
                                min_key->key, min_key->keypart_map);
    if (min_key->flag == HA_READ_PREFIX_LAST_OR_PREV ||
        min_key->flag == HA_READ_PREFIX_LAST ||
        min_key->flag == HA_READ_AFTER_KEY) {
      kd.successor(m_sk_packed_tuple, size1);
    }
  } else {
    kd.get_infimum_key(m_sk_packed_tuple, &size1);
  }

  uint size2 = 0;
  if (max_key) {
    size2 = kd.pack_index_tuple(table, m_pack_buffer, m_sk_packed_tuple_old,
                                max_key->key, max_key->keypart_map);
    if (max_key->flag == HA_READ_PREFIX_LAST_OR_PREV ||
        max_key->flag == HA_READ_PREFIX_LAST ||
        max_key->flag == HA_READ_AFTER_KEY) {
      kd.successor(m_sk_packed_tuple_old, size2);
    }
  } else {
    kd.get_supremum_key(m_sk_packed_tuple_old, &size2);
  }

  const rocksdb::Slice slice1((const char *)m_sk_packed_tuple, size1);
  const rocksdb::Slice slice2((const char *)m_sk_packed_tuple_old, size2);

  // It's possible to get slice1 == slice2 for a non-inclusive range with the
  // right bound being successor() of the left one, e.g. "t.key>10 AND t.key<11"
  if (slice1.compare(slice2) >= 0) {
    // It's not possible to get slice2 > slice1
    assert(!min_key || !max_key || slice1.compare(slice2) == 0);
    DBUG_VOID_RETURN;
  }

  rocksdb::Range r(kd.m_is_reverse_cf ? slice2 : slice1,
                   kd.m_is_reverse_cf ? slice1 : slice2);

  uint64_t sz = 0;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  // Getting statistics, including from Memtables
  rocksdb::DB::SizeApproximationFlags include_flags =
      rocksdb::DB::SizeApproximationFlags::INCLUDE_FILES;
  rdb->GetApproximateSizes(kd.get_cf(), &r, 1, &sz, include_flags);
  *row_count = rows * ((double)sz / (double)disk_size);
  *total_size = sz;
  uint64_t memTableCount;
  rdb->GetApproximateMemTableStats(kd.get_cf(), r, &memTableCount, &sz);
  *row_count += memTableCount;
  *total_size += sz;
  // Memtable sampling is randomized and not reproducible run to run; let
  // tests pin the pre-dive estimate so the dive below engages
  // deterministically.
  DBUG_EXECUTE_IF("myrocks_zero_records_in_range_estimate",
                  { *row_count = 0; });

  /*
    PS-10110: the coarse estimates above can return 0 for a narrow range
    that actually contains many rows, floored to 1 and fed to the
    optimizer, causing poor join orders. Refine small estimates with a
    bounded index dive: exact count below the threshold, a lower bound of
    the threshold above it. Skip partial indexes (raw iterator would miss
    unmaterialized rows) and TTL indexes (raw iterator would count expired
    rows as live). The dive refines *row_count only; *total_size is left
    at the coarse pre-dive value (the only current caller ignores it).
  */
  const uint64_t dive_threshold =
      THDVAR(ha_thd(), records_in_range_dive_threshold);
  if (dive_threshold > 0 && *row_count < dive_threshold &&
      rocksdb_debug_optimizer_n_rows == 0 && !kd.is_partial_index() &&
      !kd.has_ttl()) {
    bool capped = false;
    bool dive_ok = false;
    const uint64_t dive_count = rdb_index_dive_in_range(
        ha_thd(), kd, slice1, slice2, dive_threshold, &capped, &dive_ok);
    if (dive_ok) {
      // capped implies dive_count == dive_threshold already (asserted
      // inside rdb_index_dive_in_range()), so using dive_count directly
      // also covers the capped, lower-bound case.
      assert(!capped || dive_count == dive_threshold);
      *row_count = dive_count;
    }
    // If dive_ok is false, keep the pre-dive estimate rather than trust a
    // partial scan.
  }
  DBUG_VOID_RETURN;
}

void ha_rocksdb::update_create_info(HA_CREATE_INFO *const create_info) {
  DBUG_ENTER_FUNC();

  assert(create_info != nullptr);

  if (!(create_info->used_fields & HA_CREATE_USED_AUTO)) {
    create_info->auto_increment_value = m_tbl_def->m_auto_incr_val;
  }

  DBUG_VOID_RETURN;
}

/**
  @brief
  Doing manual compaction on OPTIMIZE TABLE in RocksDB.
  Compaction itself is executed by background thread in RocksDB, but
  CompactRange() waits until compaction completes so this function
  may take a long time.
  Since RocksDB dataset is allocated per index id, OPTIMIZE TABLE
  triggers manual compaction for all indexes of the table.
  @details
  Compaction range is from the beginning of the index id to
  the first row of the next index id. When using reverse order
  column family, the first row of the next index id should be
  the last row of the previous index id.

  @return
    HA_ADMIN_OK      OK
    other            HA_ADMIN error code
*/
int ha_rocksdb::optimize(THD *const thd, HA_CHECK_OPT *const check_opt) {
  DBUG_ENTER_FUNC();

  assert(thd != nullptr);
  assert(check_opt != nullptr);

  for (uint i = 0; i < table->s->keys; i++) {
    uchar buf[Rdb_key_def::INDEX_NUMBER_SIZE * 2];
    auto range = get_range(i, buf);
    const rocksdb::Status s = rdb->CompactRange(getCompactRangeOptions(),
                                                m_key_descr_arr[i]->get_cf(),
                                                &range.start, &range.limit);
    if (!s.ok()) {
      DBUG_RETURN(rdb_error_to_mysql(s));
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static void init_stats(
    const std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>>
        &to_recalc,
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats) {
  for (const auto &it : to_recalc) {
    const GL_INDEX_ID index_id = it.first;
    auto &kd = it.second;

    (*stats).emplace(index_id, Rdb_index_stats(index_id));
    assert(kd->get_key_parts() > 0);
    (*stats)[index_id].m_distinct_keys_per_prefix.resize(kd->get_key_parts());
  }
}

/**
  Calculate the following index stats for all indexes of a table:
  number of rows, file size, and cardinality. It adopts an index
  scan approach using rocksdb::Iterator. Sampling is used to
  accelerate the scan.
**/
static int calculate_cardinality_table_scan(
    const std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>>
        &to_recalc,
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats,
    table_cardinality_scan_type scan_type, uint64_t max_num_rows_scanned,
    std::atomic<THD::killed_state> *killed) {
  DBUG_ENTER_FUNC();

  assert(scan_type != SCAN_TYPE_NONE);
  init_stats(to_recalc, stats);

  auto read_opts = rocksdb::ReadOptions();
  read_opts.fill_cache = false;
  if (scan_type == SCAN_TYPE_MEMTABLE_ONLY) {
    read_opts.read_tier = rocksdb::ReadTier::kMemtableTier;
  } else {
    read_opts.total_order_seek = true;
  }

  Rdb_tbl_card_coll cardinality_collector(rocksdb_table_stats_sampling_pct);

  for (const auto &it_kd : to_recalc) {
    const GL_INDEX_ID index_id = it_kd.first;

    if (!ddl_manager.safe_find(index_id)) {
      // If index id is not in ddl manager, then it has been dropped.
      // Skip scanning index
      continue;
    }

    const std::shared_ptr<const Rdb_key_def> &kd = it_kd.second;
    assert(index_id == kd->get_gl_index_id());
    Rdb_index_stats &stat = (*stats)[kd->get_gl_index_id()];

    uchar r_buf[Rdb_key_def::INDEX_NUMBER_SIZE * 2];
    auto r = ha_rocksdb::get_range(*kd, r_buf);
    uint64_t memtableCount;
    uint64_t memtableSize;
    rdb->GetApproximateMemTableStats(kd->get_cf(), r, &memtableCount,
                                     &memtableSize);

    if (scan_type == SCAN_TYPE_MEMTABLE_ONLY &&
        memtableCount < (uint64_t)stat.m_rows / 10) {
      // skip tables that already have enough stats from SST files to reduce
      // overhead and avoid degradation of big tables stats by sampling from
      // relatively tiny (less than 10% of full data set) memtable dataset
      continue;
    }

    // Set memtable count to row count
    stat.m_rows = memtableCount;

    if (scan_type == SCAN_TYPE_FULL_TABLE) {
      // Set memtable size to file size
      stat.m_actual_disk_size = memtableSize;
    }

    std::unique_ptr<rocksdb::Iterator> it = std::unique_ptr<rocksdb::Iterator>(
        rdb->NewIterator(read_opts, kd->get_cf()));
    rocksdb::Slice first_index_key((const char *)r_buf,
                                   Rdb_key_def::INDEX_NUMBER_SIZE);

    // Reset m_last_key for new index
    cardinality_collector.Reset();
    uint64_t rows_scanned = 0ul;
    for (it->Seek(first_index_key); is_valid_iterator(it.get()); it->Next()) {
      if (killed && *killed) {
        LogPluginErrMsg(
            INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
            "Index stats calculation for index %s with id (%u,%u) is "
            "terminated",
            kd->get_name().c_str(), stat.m_gl_index_id.cf_id,
            stat.m_gl_index_id.index_id);
        DBUG_RETURN(HA_EXIT_FAILURE);
      }

      const rocksdb::Slice key = it->key();

      if ((scan_type == SCAN_TYPE_FULL_TABLE && max_num_rows_scanned > 0 &&
           rows_scanned >= max_num_rows_scanned) ||
          !kd->covers_key(key)) {
        break;  // end of this index
      }

      cardinality_collector.ProcessKey(key, kd.get(), &stat);
      rows_scanned++;
    }

    cardinality_collector
        .Reset(); /* reset m_last_key for each key definition */
    cardinality_collector.SetCardinality(&stat);
    cardinality_collector.AdjustStats(&stat);

    DBUG_EXECUTE_IF("rocksdb_calculate_stats", {
      if (kd->get_name() == "secondary_key") {
        THD *thd = new THD();
        thd->thread_stack = reinterpret_cast<char *>(&thd);
        thd->store_globals();

        static constexpr char act[] =
            "now signal ready_to_drop_index wait_for ready_to_save_index_stats";
        assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

        thd->restore_globals();
        delete thd;
      }
    });
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static void reset_cardinality(
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats) {
  for (auto &src : *stats) {
    Rdb_index_stats &stat = src.second;
    stat.reset_cardinality();
  }
}

static void merge_stats(
    const std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>>
        &to_recalc,
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats,
    const std::unordered_map<GL_INDEX_ID, Rdb_index_stats> &card_stats) {
  assert(stats->size() == card_stats.size());

  for (auto &src : *stats) {
    auto index_id = src.first;
    Rdb_index_stats &stat = src.second;
    auto it = card_stats.find(index_id);
    assert(it != card_stats.end());

    auto it_index = to_recalc.find(index_id);
    assert(it_index != to_recalc.end());
    stat.merge(it->second, true, it_index->second->max_storage_fmt_length());
  }
}

static void adjust_cardinality(
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats,
    table_cardinality_scan_type scan_type, uint64_t max_num_rows_scanned) {
  assert(scan_type == SCAN_TYPE_FULL_TABLE);
  assert(max_num_rows_scanned > 0);

  for (auto &src : *stats) {
    Rdb_index_stats &stat = src.second;
    if ((uint64_t)stat.m_rows > max_num_rows_scanned) {
      stat.adjust_cardinality(stat.m_rows / max_num_rows_scanned);
    }
#ifndef NDEBUG
    for (size_t i = 0; i < stat.m_distinct_keys_per_prefix.size(); i++) {
      assert(stat.m_distinct_keys_per_prefix[i] <= stat.m_rows);
    }
#endif
  }
}

static int read_stats_from_ssts(
    const std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>>
        &to_recalc,
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> *stats) {
  DBUG_ENTER_FUNC();

  init_stats(to_recalc, stats);

  // find per column family key ranges which need to be queried
  std::unordered_map<rocksdb::ColumnFamilyHandle *, std::vector<rocksdb::Range>>
      ranges;
  std::vector<uchar> buf(to_recalc.size() * 2 * Rdb_key_def::INDEX_NUMBER_SIZE);

  uchar *bufp = buf.data();
  for (const auto &it : to_recalc) {
    auto &kd = it.second;
    ranges[kd->get_cf()].push_back(ha_rocksdb::get_range(*kd, bufp));
    bufp += 2 * Rdb_key_def::INDEX_NUMBER_SIZE;
  }

  // get RocksDB table properties for these ranges
  rocksdb::TablePropertiesCollection props;
  for (const auto &it : ranges) {
    const auto old_size MY_ATTRIBUTE((__unused__)) = props.size();
    const auto status = rdb->GetPropertiesOfTablesInRange(
        it.first, &it.second[0], it.second.size(), &props);
    assert(props.size() >= old_size);
    if (!status.ok()) {
      DBUG_RETURN(ha_rocksdb::rdb_error_to_mysql(
          status, "Could not access RocksDB properties"));
    }
  }

  for (const auto &it : props) {
    const auto sst_stats =
        Rdb_tbl_prop_coll::read_stats_from_tbl_props(*it.second);
    /*
      sst_stats is a list of index statistics for indexes that have entries
      in the current SST file.
    */
    for (const auto &it1 : sst_stats) {
      /*
        Only update statistics for indexes that belong to this SQL table.

        The reason is: We are walking through all SST files that have
        entries from this table (and so can compute good statistics). For
        other SQL tables, it can be that we're only seeing a small fraction
        of table's entries (and so we can't update statistics based on that).
      */
      if (stats->find(it1.m_gl_index_id) == stats->end()) {
        continue;
      }

      auto it_index = to_recalc.find(it1.m_gl_index_id);
      assert(it_index != to_recalc.end());
      if (it_index == to_recalc.end()) {
        continue;
      }

      (*stats)[it1.m_gl_index_id].merge(
          it1, true, it_index->second->max_storage_fmt_length());
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static int calculate_stats(
    const std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>>
        &to_recalc,
    table_cardinality_scan_type scan_type,
    std::atomic<THD::killed_state> *killed) {
  DBUG_ENTER_FUNC();

  std::unordered_map<GL_INDEX_ID, Rdb_index_stats> stats;
  int ret = read_stats_from_ssts(to_recalc, &stats);
  if (ret != HA_EXIT_SUCCESS) {
    DBUG_RETURN(ret);
  }

  if (scan_type != SCAN_TYPE_NONE) {
    std::unordered_map<GL_INDEX_ID, Rdb_index_stats> card_stats;
    uint64_t max_num_rows_scanned = rocksdb_table_stats_max_num_rows_scanned;
    ret = calculate_cardinality_table_scan(to_recalc, &card_stats, scan_type,
                                           max_num_rows_scanned, killed);
    if (ret != HA_EXIT_SUCCESS) {
      DBUG_RETURN(ret);
    }

    if (scan_type == SCAN_TYPE_FULL_TABLE) {
      reset_cardinality(&stats);
    }

    merge_stats(to_recalc, &stats, card_stats);
    if (scan_type == SCAN_TYPE_FULL_TABLE && max_num_rows_scanned > 0) {
      adjust_cardinality(&stats, scan_type, max_num_rows_scanned);
    }
  }

  // set and persist new stats
  ddl_manager.set_stats(stats);
  ddl_manager.persist_stats(true);

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

static int calculate_stats_for_table(
    const std::string &tbl_name, table_cardinality_scan_type scan_type,
    std::atomic<THD::killed_state> *killed = nullptr) {
  DBUG_ENTER_FUNC();

  std::vector<GL_INDEX_ID> indexes;
  auto err = ddl_manager.find_indexes(tbl_name, &indexes);
  if (err != HA_EXIT_SUCCESS) {
    DBUG_RETURN(err);
  }

  std::unordered_map<GL_INDEX_ID, std::shared_ptr<const Rdb_key_def>> to_recalc;
  for (const auto &index : indexes) {
    std::shared_ptr<const Rdb_key_def> keydef = ddl_manager.safe_find(index);

    if (keydef) {
      to_recalc.insert(std::make_pair(keydef->get_gl_index_id(), keydef));
    }
  }

  if (to_recalc.empty()) {
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  DBUG_EXECUTE_IF("rocksdb_is_bg_thread_drop_table", {
    if (tbl_name == "test.t") {
      THD *thd = new THD();
      thd->thread_stack = reinterpret_cast<char *>(&thd);
      thd->store_globals();

      static constexpr char act[] = "now signal ready_to_drop_table";
      assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

      thd->restore_globals();
      delete thd;
    }
  });

  err = calculate_stats(to_recalc, scan_type, killed);
  if (err != HA_EXIT_SUCCESS) {
    DBUG_RETURN(err);
  }

  DBUG_EXECUTE_IF("rocksdb_is_bg_thread_drop_table", {
    if (tbl_name == "test.t") {
      THD *thd = new THD();
      thd->thread_stack = reinterpret_cast<char *>(&thd);
      thd->store_globals();

      static constexpr char act[] = "now wait_for ready_to_save_table_stats";
      assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

      thd->restore_globals();
      delete thd;
    }
  });

  if (scan_type == SCAN_TYPE_FULL_TABLE) {
    // Save table stats including number of rows
    // and modified counter
    ddl_manager.set_table_stats(tbl_name);
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/*
  @return
    HA_ADMIN_OK      OK
    other            HA_ADMIN error code
*/
int ha_rocksdb::analyze(THD *const thd, HA_CHECK_OPT *const check_opt) {
  DBUG_ENTER_FUNC();

  if (table) {
    table_cardinality_scan_type scan_type = rocksdb_table_stats_use_table_scan
                                                ? SCAN_TYPE_FULL_TABLE
                                                : SCAN_TYPE_MEMTABLE_ONLY;

    if (calculate_stats_for_table(m_tbl_def->full_tablename(), scan_type,
                                  &(thd->killed)) != HA_EXIT_SUCCESS) {
      DBUG_RETURN(HA_ADMIN_FAILED);
    }
  }

  DBUG_RETURN(HA_ADMIN_OK);
}

int ha_rocksdb::adjust_handler_stats_sst_and_memtable(ha_statistics *ha_stats,
                                                      Rdb_tbl_def *tbl_def) {
  DBUG_ENTER_FUNC();

  /*
    If any stats are negative due to bad cached stats, re-run analyze table
    and re-retrieve the stats.
  */
  if (static_cast<longlong>(ha_stats->data_file_length) < 0 ||
      static_cast<longlong>(ha_stats->index_file_length) < 0 ||
      static_cast<longlong>(ha_stats->records) < 0) {
    if (calculate_stats_for_table(tbl_def->full_tablename(), SCAN_TYPE_NONE)) {
      DBUG_RETURN(HA_EXIT_FAILURE);
    }

    rocksdb_get_stats(ha_stats, tbl_def);
  }

  // if number of records is hardcoded, we do not want to force computation
  // of memtable cardinalities
  if (ha_stats->records == 0 || (rocksdb_force_compute_memtable_stats &&
                                 rocksdb_debug_optimizer_n_rows == 0)) {
    // First, compute SST files stats
    uchar buf[Rdb_key_def::INDEX_NUMBER_SIZE * 2];
    std::shared_ptr<Rdb_key_def> pk_def = tbl_def->get_pk_def();
    auto r = ha_rocksdb::get_range(*pk_def, buf);

    // recompute SST files stats only if records count is 0
    if (ha_stats->records == 0) {
      uint64_t sz = 0;
      rocksdb::DB::SizeApproximationFlags include_flags =
          rocksdb::DB::SizeApproximationFlags::INCLUDE_FILES;
      rdb->GetApproximateSizes(pk_def->get_cf(), &r, 1, &sz, include_flags);
      ha_stats->records += sz / ROCKSDB_ASSUMED_KEY_VALUE_DISK_SIZE;
      ha_stats->data_file_length += sz;
    }

    // Second, compute memtable stats. This call is expensive, so cache
    // values computed for some time.
    uint64_t cachetime = rocksdb_force_compute_memtable_stats_cachetime;
    uint64_t time = (cachetime == 0) ? 0 : my_micro_time();
    if (cachetime == 0 || time > tbl_def->m_mtcache_last_update + cachetime) {
      uint64_t memtableCount;
      uint64_t memtableSize;

      // the stats below are calculated from skiplist wich is a probablistic
      // data structure, so the results vary between test runs
      // it also can return 0 for quite a large tables which means that
      // cardinality for memtable only indxes will be reported as 0

      rdb->GetApproximateMemTableStats(pk_def->get_cf(), r, &memtableCount,
                                       &memtableSize);

      // Atomically update all of these fields at the same time
      if (cachetime > 0) {
        if (tbl_def->m_mtcache_lock.fetch_add(1, std::memory_order_acquire) ==
            0) {
          tbl_def->m_mtcache_count = memtableCount;
          tbl_def->m_mtcache_size = memtableSize;
          tbl_def->m_mtcache_last_update = time;
        }
        tbl_def->m_mtcache_lock.fetch_sub(1, std::memory_order_release);
      }

      ha_stats->records += memtableCount;
      ha_stats->data_file_length += memtableSize;
    } else {
      // Cached data is still valid, so use it instead
      ha_stats->records += tbl_def->m_mtcache_count;
      ha_stats->data_file_length += tbl_def->m_mtcache_size;
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

void ha_rocksdb::get_auto_increment(ulonglong off, ulonglong inc,
                                    ulonglong nb_desired_values,
                                    ulonglong *const first_value,
                                    ulonglong *const nb_reserved_values) {
  /*
    MySQL has a somewhat complicated way of handling the auto-increment value.
    The first time get_auto_increment is called for a statement,
    nb_desired_values is the estimate for how many values will be needed.  The
    engine can then reserve some values, and those will be automatically used
    by MySQL, until a hard-coded value shows up in the insert statement, after
    which MySQL again calls this function to reset its starting value.
   *
    we are using an atomic value for m_auto_incr_val this should be safe -
    if we had to grab a mutex, doing an actual reserve of some values might
    be a better solution.
   */
  DEBUG_SYNC(ha_thd(), "rocksdb.autoinc_vars");

  if (off > inc) {
    off = 1;
  }

  Field *field;
  ulonglong new_val, max_val;
  field = table->key_info[table->s->next_number_index].key_part[0].field;
  max_val = rdb_get_int_col_max_value(field);

  // Local variable reference to simplify code below
  auto &auto_incr = m_tbl_def->m_auto_incr_val;
  // when enable compat, always try to reserve ids as specified
  auto compat_mode = THDVAR(ha_thd(), enable_autoinc_compat_mode);
  if (compat_mode) {
    *nb_reserved_values = (nb_desired_values == 0) ? 1 : nb_desired_values;
  } else {
    *nb_reserved_values = 1;
  }

  if (inc == 1) {
    assert(off == 1);
    // Optimization for the standard case where we are always simply
    // incrementing from the last position

    // Use CAS operation in a loop to make sure automically get the next auto
    // increment value while ensuring that we don't wrap around to a negative
    // number.
    //
    // We set auto_incr to the min of max_val and new_val + *nb_reserved_values.
    // This means that if we're at the maximum, we should be returning the same
    // value for multiple rows, resulting in duplicate key errors (as expected).
    //
    // If we return values greater than the max, the SQL layer will "truncate"
    // the value anyway, but it means that we store invalid values into
    // auto_incr that will be visible in SHOW CREATE TABLE.
    new_val = auto_incr;
    while (new_val != std::numeric_limits<ulonglong>::max()) {
      // Clamp before adding: a multi-row reservation can wrap even when
      // its first value fits in an UNSIGNED BIGINT.
      const auto next_val =
          new_val >= max_val || *nb_reserved_values > max_val - new_val
              ? max_val
              : new_val + *nb_reserved_values;
      if (auto_incr.compare_exchange_weak(new_val, next_val)) {
        break;
      }
    }
  } else {
    // The next value can be more complicated if either 'inc' or 'off' is not 1
    ulonglong last_val = auto_incr;

    if (last_val > max_val) {
      new_val = std::numeric_limits<ulonglong>::max();
    } else {
      ulonglong last_reserved_val;
      // Loop until we can correctly update the atomic value
      do {
        assert(last_val > 0);
        // Calculate the next value in the auto increment series: offset
        // + N * increment where N is 0, 1, 2, ...
        //
        // For further information please visit:
        // http://dev.mysql.com/doc/refman/5.7/en/replication-options-master.html
        //
        // The following is confusing so here is an explanation:
        // To get the next number in the sequence above you subtract out the
        // offset, calculate the next sequence (N * increment) and then add the
        // offset back in.
        //
        // The additions are rearranged to avoid overflow.  The following is
        // equivalent to (last_val - 1 + inc - off) / inc. This uses the fact
        // that (a+b)/c = a/c + b/c + (a%c + b%c)/c. To show why:
        //
        // (a+b)/c
        // = (a - a%c + a%c + b - b%c + b%c) / c
        // = (a - a%c) / c + (b - b%c) / c + (a%c + b%c) / c
        // = a/c + b/c + (a%c + b%c) / c
        //
        // Now, substitute a = last_val - 1, b = inc - off, c = inc to get the
        // following statement.
        ulonglong n =
            (last_val - 1) / inc + ((last_val - 1) % inc + inc - off) / inc;

        ulonglong max_n = (std::numeric_limits<ulonglong>::max() - off) / inc;
        // Check if n * inc + off  or n + *nb_reserved_values - 1 will overflow.
        // This can only happen if we have an UNSIGNED BIGINT field.
        if (n > max_n || *nb_reserved_values - 1 > max_n - n) {
          assert(max_val == std::numeric_limits<ulonglong>::max());
          // The 'last_val' value is already equal to or larger than the largest
          // value in the sequence.  Continuing would wrap around (technically
          // the behavior would be undefined).  What should we do?
          // We could:
          //   1) set the new value to the last possible number in our sequence
          //      as described above.  The problem with this is that this
          //      number could be smaller than a value in an existing row.
          //   2) set the new value to the largest possible number.  This number
          //      may not be in our sequence, but it is guaranteed to be equal
          //      to or larger than any other value already inserted.
          //
          //  For now I'm going to take option 2.
          //
          //  Returning ULLONG_MAX from get_auto_increment will cause the SQL
          //  layer to fail with ER_AUTOINC_READ_FAILED. This means that due to
          //  the SE API for get_auto_increment, inserts will fail with
          //  ER_AUTOINC_READ_FAILED if the column is UNSIGNED BIGINT, but
          //  inserts will fail with ER_DUP_ENTRY for other types (or no failure
          //  if the column is in a non-unique SK).
          new_val = std::numeric_limits<ulonglong>::max();
          auto_incr = new_val;  // Store the largest value into auto_incr
          break;
        }

        const ulonglong n_with_reserved = n + *nb_reserved_values - 1;
        assert_IMP(!compat_mode, n == n_with_reserved);

        // new value for current trx
        new_val = n * inc + off;
        // last reserved value for current call
        last_reserved_val = n_with_reserved * inc + off;
        // if only allocate one, first reserved value should be same as last
        // reserved
        assert_IMP(!compat_mode, new_val == last_reserved_val);

        // Attempt to store the new value (plus 1 since m_auto_incr_val contains
        // the next available value) into the atomic value.  If the current
        // value no longer matches what we have in 'last_val' this will fail and
        // we will repeat the loop (`last_val` will automatically get updated
        // with the current value).
        //
        // Clamp before adding, including when the last reserved value is
        // exactly ULLONG_MAX.
      } while (!auto_incr.compare_exchange_weak(
          last_val,
          last_reserved_val >= max_val ? max_val : last_reserved_val + 1));
    }
  }
  *first_value = new_val;
}

#ifndef NDEBUG

/* Debugger help function */
static char dbug_item_print_buf[512];

const char *dbug_print_item(const THD *thd, Item *const item) {
  char *const buf = dbug_item_print_buf;
  String str(buf, sizeof(dbug_item_print_buf), &my_charset_bin);
  str.length(0);
  if (!item) return "(Item*)nullptr";
  item->print(thd, &str, QT_ORDINARY);
  if (str.c_ptr() == buf) {
    return buf;
  } else {
    return "Couldn't fit into buffer";
  }
}

#endif /*NDEBUG*/

/**
  SQL layer calls this function to push an index condition.

  @details
    The condition is for index keyno (only one condition can be pushed at a
    time).
    The caller guarantees that condition refers only to index fields; besides
    that, fields must have

      $field->part_of_key.set_bit(keyno)

    which means that

       (handler->index_flags(keyno, $keypart, 0) & HA_KEYREAD_ONLY) == 1

    which means that field value can be restored from the index tuple.

  @return
    Part of condition we couldn't check (always nullptr).
*/

class Item *ha_rocksdb::idx_cond_push(uint keyno, class Item *const idx_cond) {
  DBUG_ENTER_FUNC();

  assert(keyno != MAX_KEY);
  assert(idx_cond != nullptr);

  pushed_idx_cond = idx_cond;
  pushed_idx_cond_keyno = keyno;
  in_range_check_pushed_down = true;

  /* We will check the whole condition */
  DBUG_RETURN(nullptr);
}

/*
  @brief
  Check the index condition.

  @detail
  Check the index condition. (The caller has unpacked all needed index
  columns into table->record[0])

  @return
    ICP_NO_MATCH - Condition not satisfied (caller should continue
                   scanning)
    OUT_OF_RANGE - We've left the range we're scanning (caller should
                   stop scanning and return HA_ERR_END_OF_FILE)

    ICP_MATCH    - Condition is satisfied (caller should fetch the record
                   and return it)
*/

enum icp_result ha_rocksdb::check_index_cond() const {
  assert(pushed_idx_cond);
  assert(pushed_idx_cond_keyno != MAX_KEY);

  if (end_range && compare_key_icp(end_range) > 0) {
    /* caller should return HA_ERR_END_OF_FILE already */
    return ICP_OUT_OF_RANGE;
  }

  return pushed_idx_cond->val_int() ? ICP_MATCH : ICP_NO_MATCH;
}

/** Operations for altering a table that RocksDB that can be performed instantly
 */
static constexpr Alter_inplace_info::HA_ALTER_FLAGS ROCKSDB_INPLACE_INSTANT =
    Alter_inplace_info::ALTER_COLUMN_DEFAULT;

/** Operations for altering a table that RocksDB does not care about */
static constexpr Alter_inplace_info::HA_ALTER_FLAGS ROCKSDB_INPLACE_IGNORE =
    Alter_inplace_info::ALTER_COLUMN_DEFAULT |
    Alter_inplace_info::ALTER_COLUMN_COLUMN_FORMAT |
    Alter_inplace_info::ALTER_COLUMN_STORAGE_TYPE |
    Alter_inplace_info::ALTER_RENAME | Alter_inplace_info::CHANGE_INDEX_OPTION |
    Alter_inplace_info::ADD_CHECK_CONSTRAINT |
    Alter_inplace_info::DROP_CHECK_CONSTRAINT |
    Alter_inplace_info::SUSPEND_CHECK_CONSTRAINT;

/*
    Checks if instant alter is supported for a given operation.
*/
ha_rocksdb::Instant_Type ha_rocksdb::rocksdb_support_instant(
    my_core::Alter_inplace_info *const ha_alter_info MY_ATTRIBUTE((unused)),
    const TABLE *old_table MY_ATTRIBUTE((unused)),
    const TABLE *altered_table MY_ATTRIBUTE((unused))) const {
  if (!rocksdb_enable_instant_ddl) {
    return Instant_Type::INSTANT_IMPOSSIBLE;
  }

  if (rocksdb_enable_instant_ddl_for_column_default_changes &&
      !(ha_alter_info->handler_flags & ~ROCKSDB_INPLACE_INSTANT)) {
    return (Instant_Type::INSTANT_NO_CHANGE);
  }

  if (rocksdb_enable_instant_ddl_for_drop_index_changes &&
      (!(ha_alter_info->handler_flags &
         ~my_core::Alter_inplace_info::DROP_INDEX) ||
       !(ha_alter_info->handler_flags &
         ~my_core::Alter_inplace_info::DROP_UNIQUE_INDEX) ||
       !(ha_alter_info->handler_flags &
         ~(my_core::Alter_inplace_info::DROP_INDEX |
           my_core::Alter_inplace_info::DROP_UNIQUE_INDEX)))) {
    return (Instant_Type::INSTANT_DROP_INDEX);
  }

  if (!(ha_alter_info->handler_flags & ~ROCKSDB_INPLACE_IGNORE)) {
    /* after adding support, return (Instant_Type::INSTANT_NO_CHANGE) */
    return (Instant_Type::INSTANT_IMPOSSIBLE);
  }

  Alter_inplace_info::HA_ALTER_FLAGS alter_inplace_flags =
      ha_alter_info->handler_flags & ~ROCKSDB_INPLACE_IGNORE;

  /* If it's only adding and(or) dropping virtual columns */
  if (!(alter_inplace_flags & ~(Alter_inplace_info::ADD_VIRTUAL_COLUMN |
                                Alter_inplace_info::DROP_VIRTUAL_COLUMN))) {
    /* after enable, return (Instant_Type::INSTANT_VIRTUAL_ONLY); */
    return (Instant_Type::INSTANT_IMPOSSIBLE);
  }

  /* no instant DDL support on system table and temp table */
  if (m_tbl_def->m_is_mysql_system_table ||
      old_table->s->tmp_table_def != nullptr ||
      old_table->s->table_category == TABLE_CATEGORY_TEMPORARY) {
    return (Instant_Type::INSTANT_IMPOSSIBLE);
  }

  /* If it's an ADD COLUMN without changing existing column orders */
  if (rocksdb_enable_instant_ddl_for_append_column &&
      alter_inplace_flags == Alter_inplace_info::ADD_STORED_BASE_COLUMN) {
    /*
      LIMITATION: Don't do instant add If new add columns will cause
                  null bits length change.
      Reason: For MyRocks row(K/V), value slice itself don't specifiy how many
      bytes are used for null bit flags.  For non-instant table, We can use
      table schema to figure out null bit flags length; but For instant table,
      We couldn't use table schema.  since suppose there is an inserted row
      '{one byte null flag}'{col data}, later alter to add one instant column
      with default null, then insert another row
      '{two byte null flags}'{col data} For these two rows, MyRocks need extra
      information to know whether null bit flags is 1 bytes or 2 bytes.

      TABLE->s->null_fields value is number of nullable field. MyRocks store
      1 bit per nullable field into {null flags} and round up to bytes.
    */
    if (old_table->s->null_fields == altered_table->s->null_fields ||
        ceil((double)old_table->s->null_fields / 8) ==
            ceil((double)altered_table->s->null_fields / 8))
      return (Instant_Type::INSTANT_ADD_COLUMN);
  }

  // by default, impossible to do instant ddl
  return (Instant_Type::INSTANT_IMPOSSIBLE);
}

/*
  Checks if inplace alter is supported for a given operation.
*/
my_core::enum_alter_inplace_result ha_rocksdb::check_if_supported_inplace_alter(
    TABLE *altered_table, my_core::Alter_inplace_info *ha_alter_info) {
  DBUG_ENTER_FUNC();

  assert(ha_alter_info != nullptr);

  /* No need for a table rebuild when changing only index metadata */
  if (ha_alter_info->handler_flags == Alter_inplace_info::RENAME_INDEX &&
      ha_alter_info->alter_info->flags == Alter_info::ALTER_INDEX_VISIBILITY &&
      ha_alter_info->create_info->used_fields == 0) {
    DBUG_RETURN(my_core::HA_ALTER_INPLACE_EXCLUSIVE_LOCK);
  }

  /* check instant ddl type */
  Instant_Type instant_type =
      rocksdb_support_instant(ha_alter_info, this->table, altered_table);

  /* by default, impossible to do intant ddl */
  ha_alter_info->handler_trivial_ctx =
      static_cast<uint8>(Instant_Type::INSTANT_IMPOSSIBLE);

  switch (instant_type) {
    case Instant_Type::INSTANT_IMPOSSIBLE:
      break;
    case Instant_Type::INSTANT_ADD_COLUMN:
      if (ha_alter_info->alter_info->requested_algorithm ==
          Alter_info::ALTER_TABLE_ALGORITHM_INPLACE) {
        /* Still fall back to INPLACE since the behaviour is different */
        break;
      } else if (ha_alter_info->error_if_not_empty) {
        /* In this case, it can't be instant because the table
        may not be empty. Have to fall back to INPLACE */
        break;
      }
      [[fallthrough]];
    case Instant_Type::INSTANT_NO_CHANGE:
    case Instant_Type::INSTANT_VIRTUAL_ONLY:
    case Instant_Type::INSTANT_DROP_INDEX:
      ha_alter_info->handler_trivial_ctx = static_cast<uint8>(instant_type);
      DBUG_RETURN(HA_ALTER_INPLACE_INSTANT);
  }

  if (ha_alter_info->handler_flags &
      ~(my_core::Alter_inplace_info::DROP_INDEX |
        my_core::Alter_inplace_info::DROP_UNIQUE_INDEX |
        my_core::Alter_inplace_info::ADD_INDEX |
        my_core::Alter_inplace_info::ADD_UNIQUE_INDEX |
        my_core::Alter_inplace_info::CHANGE_CREATE_OPTION |
        my_core::Alter_inplace_info::DROP_PARTITION |
        (rocksdb_alter_column_default_inplace
             ? my_core::Alter_inplace_info::ALTER_COLUMN_DEFAULT
             : 0))) {
    DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
  }

  /* We don't support unique keys on table w/ no primary keys */
  if ((ha_alter_info->handler_flags &
       my_core::Alter_inplace_info::ADD_UNIQUE_INDEX) &&
      has_hidden_pk(*altered_table)) {
    DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
  }

  /* We only support changing auto_increment or comments for table options. */
  if ((ha_alter_info->handler_flags &
       my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
      (ha_alter_info->create_info->used_fields &
       ~(HA_CREATE_USED_AUTO | HA_CREATE_USED_COMMENT))) {
    DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
  }

  // We don't support changing ttl column, also doesn't support adding/removing
  // ttl duration in comments.
  if ((ha_alter_info->handler_flags &
       my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
      (ha_alter_info->create_info->used_fields & HA_CREATE_USED_COMMENT)) {
    // if variable isn't enabled, don't support inplace
    if (!rocksdb_alter_table_comment_inplace &&
        !rocksdb_enable_instant_ddl_for_table_comment_changes)
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
    // this shouldn't happen, just in case
    if (m_tbl_def == nullptr || m_tbl_def->m_key_count == 0)
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);

    // check ttl column
    uint pk = pk_index(*altered_table, *m_tbl_def);
    std::string ttl_col = m_tbl_def->m_key_descr_arr[pk]->m_ttl_column;
    std::string altered_ttl_col;
    uint altered_ttl_field_offset;
    if ((Rdb_key_def::extract_ttl_col(*altered_table, *m_tbl_def,
                                      altered_ttl_col,
                                      altered_ttl_field_offset))) {
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
    }
    // don't support change for ttl column
    if (ttl_col != altered_ttl_col) {
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
    }

    // check ttl duration
    uint64 ttl_duration = m_tbl_def->m_key_descr_arr[pk]->m_ttl_duration;
    uint64 altered_ttl_duration = 0;
    if (Rdb_key_def::extract_ttl_duration(*altered_table, *m_tbl_def,
                                          altered_ttl_duration)) {
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);
    }
    // don't support add/remove ttl duration
    if ((ttl_duration == 0 && altered_ttl_duration > 0) ||
        (ttl_duration > 0 && altered_ttl_duration == 0))
      DBUG_RETURN(my_core::HA_ALTER_INPLACE_NOT_SUPPORTED);

    // Support instant alter when ttl duration is unchanged
    if (rocksdb_enable_instant_ddl_for_table_comment_changes &&
        (ttl_duration == altered_ttl_duration)) {
      ha_alter_info->handler_trivial_ctx =
          static_cast<uint8>(Instant_Type::INSTANT_NO_CHANGE);
      DBUG_RETURN(HA_ALTER_INPLACE_INSTANT);
    }
  }

  DBUG_RETURN(my_core::HA_ALTER_INPLACE_SHARED_LOCK_AFTER_PREPARE);
}

/**
  Allows the storage engine to update internal structures with concurrent
  writes blocked. If check_if_supported_inplace_alter() returns
  HA_ALTER_INPLACE_NO_LOCK_AFTER_PREPARE or
  HA_ALTER_INPLACE_SHARED_AFTER_PREPARE, this function is called with
  exclusive lock otherwise the same level of locking as for
  inplace_alter_table() will be used.

  @note Storage engines are responsible for reporting any errors by
  calling my_error()/print_error()

  @note If this function reports error, commit_inplace_alter_table()
  will be called with commit= false.

  @note For partitioning, failing to prepare one partition, means that
  commit_inplace_alter_table() will be called to roll back changes for
  all partitions. This means that commit_inplace_alter_table() might be
  called without prepare_inplace_alter_table() having been called first
  for a given partition.

  @param    altered_table     TABLE object for new version of table.
  @param    ha_alter_info     Structure describing changes to be done
                              by ALTER TABLE and holding data used
                              during in-place alter.

  @retval   true              Error
  @retval   false             Success
*/
bool ha_rocksdb::prepare_inplace_alter_table(
    TABLE *altered_table, my_core::Alter_inplace_info *ha_alter_info,
    const dd::Table *old_table_def MY_ATTRIBUTE((__unused__)),
    dd::Table *new_table_def MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  assert(altered_table != nullptr);
  assert(ha_alter_info != nullptr);

  Rdb_tbl_def *new_tdef = nullptr;
  std::shared_ptr<Rdb_key_def> *old_key_descr = nullptr;
  std::shared_ptr<Rdb_key_def> *new_key_descr = nullptr;
  uint old_n_keys = m_tbl_def->m_key_count;
  uint new_n_keys = altered_table->s->keys;
  std::unordered_set<std::shared_ptr<Rdb_key_def>> added_indexes;
  std::unordered_set<GL_INDEX_ID> dropped_index_ids;
  ulonglong max_auto_incr = 0;

  // Read before allocating replacement definitions, so a failed read cannot
  // initialize a counter from an incomplete index or leak an ALTER context.
  if ((ha_alter_info->handler_flags &
       Alter_inplace_info::CHANGE_CREATE_OPTION) &&
      (ha_alter_info->create_info->used_fields & HA_CREATE_USED_AUTO) &&
      table->found_next_number_field) {
    const int err = load_auto_incr_value_from_index(&max_auto_incr);
    if (err) {
      print_error(err, MYF(0));
      DBUG_RETURN(HA_EXIT_FAILURE);
    }
  }

  bool update_comment =
      ((ha_alter_info->handler_flags &
        my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
       (ha_alter_info->create_info->used_fields & HA_CREATE_USED_COMMENT));
  if ((ha_alter_info->handler_flags &
       (my_core::Alter_inplace_info::DROP_INDEX |
        my_core::Alter_inplace_info::DROP_UNIQUE_INDEX |
        my_core::Alter_inplace_info::ADD_INDEX |
        my_core::Alter_inplace_info::ADD_UNIQUE_INDEX)) ||
      is_instant(ha_alter_info) || update_comment) {
    if (has_hidden_pk(*altered_table)) {
      new_n_keys += 1;
    }

    const TABLE *const old_table = table;
    old_key_descr = m_tbl_def->m_key_descr_arr;
    new_key_descr = new std::shared_ptr<Rdb_key_def>[new_n_keys];

    new_tdef = new Rdb_tbl_def(m_tbl_def->full_tablename());
    new_tdef->m_key_descr_arr = new_key_descr;
    new_tdef->m_key_count = new_n_keys;
    new_tdef->m_pk_index = altered_table->s->primary_key;
    new_tdef->m_auto_incr_val =
        m_tbl_def->m_auto_incr_val.load(std::memory_order_relaxed);
    new_tdef->m_hidden_pk_val =
        m_tbl_def->m_hidden_pk_val.load(std::memory_order_relaxed);

    if (create_key_defs(*altered_table, *new_tdef,
                        "" /*actual_user_table_name*/, false /*is_dd_tbl*/,
                        table, m_tbl_def, true /* reserve_index_ids */)) {
      /* Delete the new key descriptors */
      delete[] new_key_descr;

      /*
        Explicitly mark as nullptr so we don't accidentally remove entries
        from data dictionary on cleanup (or cause double delete[]).
        */
      new_tdef->m_key_descr_arr = nullptr;
      delete new_tdef;

      my_error(ER_KEY_CREATE_DURING_ALTER, MYF(0));
      DBUG_RETURN(HA_EXIT_FAILURE);
    }

    uint i;
    uint j;

    /* Determine which(if any) key definition(s) need to be dropped */
    for (i = 0; i < ha_alter_info->index_drop_count; i++) {
      const KEY *const dropped_key = ha_alter_info->index_drop_buffer[i];
      for (j = 0; j < old_n_keys; j++) {
        const KEY *const old_key =
            &old_table->key_info[old_key_descr[j]->get_keyno()];

        if (!compare_keys(old_key, dropped_key)) {
          dropped_index_ids.insert(old_key_descr[j]->get_gl_index_id());
          break;
        }
      }
    }

    /* Determine which(if any) key definitions(s) need to be added */
    int identical_indexes_found = 0;
    for (i = 0; i < ha_alter_info->index_add_count; i++) {
      const KEY *const added_key =
          &ha_alter_info->key_info_buffer[ha_alter_info->index_add_buffer[i]];
      for (j = 0; j < new_n_keys; j++) {
        const KEY *const new_key =
            &altered_table->key_info[new_key_descr[j]->get_keyno()];
        if (!compare_keys(new_key, added_key)) {
          /*
            Check for cases where an 'identical' index is being dropped and
            re-added in a single ALTER statement.  Turn this into a no-op as the
            index has not changed.

            E.G. Unique index -> non-unique index requires no change

            Note that cases where the index name remains the same but the
            key-parts are changed is already handled in create_inplace_key_defs.
            In these cases the index needs to be rebuilt.
            */
          if (dropped_index_ids.count(new_key_descr[j]->get_gl_index_id())) {
            dropped_index_ids.erase(new_key_descr[j]->get_gl_index_id());
            identical_indexes_found++;
          } else {
            added_indexes.insert(new_key_descr[j]);
          }

          break;
        }
      }
    }

    [[maybe_unused]] const uint n_dropped_keys =
        ha_alter_info->index_drop_count - identical_indexes_found;
    [[maybe_unused]] const uint n_added_keys =
        ha_alter_info->index_add_count - identical_indexes_found;
    assert(dropped_index_ids.size() == n_dropped_keys);
    assert(added_indexes.size() == n_added_keys);
    assert(new_n_keys == (old_n_keys - n_dropped_keys + n_added_keys));
  }
  if ((ha_alter_info->handler_flags &
       my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
      (ha_alter_info->create_info->used_fields & HA_CREATE_USED_AUTO)) {
    if (!new_tdef) {
      new_tdef = m_tbl_def;
    }
  }

  ha_alter_info->handler_ctx = new (*THR_MALLOC) Rdb_inplace_alter_ctx(
      new_tdef, new_key_descr, added_indexes, dropped_index_ids, max_auto_incr);
  DBUG_RETURN(HA_EXIT_SUCCESS);
}

// Reconstructs a corrupted m_tbl_def (Rdb_tbl_def) by removing the
// partially added index left after an incomplete "ALTER ... ADD INDEX".
// Derived from ha_rocksdb::prepare_inplace_alter_table.
bool ha_rocksdb::rebuild_table_def_from_table(TABLE *altered_table) {
  DBUG_ENTER_FUNC();
  assert(altered_table != nullptr);

  std::unique_ptr<Rdb_tbl_def> new_tdef;
  std::unique_ptr<std::shared_ptr<Rdb_key_def>[]> new_key_descr;

  uint new_n_keys =
      altered_table->s->keys + (has_hidden_pk(*altered_table) ? 1 : 0);
  const std::string tbl_name = m_tbl_def->full_tablename();

  try {
    // Allocate the array and assign to the unique_ptr.
    new_key_descr.reset(new std::shared_ptr<Rdb_key_def>[new_n_keys]);
    new_tdef = std::make_unique<Rdb_tbl_def>(tbl_name);
  } catch (const std::bad_alloc &) {
    my_error(ER_OUTOFMEMORY, MYF(0));
    DBUG_RETURN(HA_EXIT_FAILURE);
  }

  new_tdef->m_key_descr_arr = new_key_descr.get();
  // Until publication the array belongs only to new_key_descr. In particular,
  // destroying a failed replacement must not erase the old definition's index
  // mappings through Rdb_tbl_def::~Rdb_tbl_def().
  auto detach_unpublished_keys = create_scope_guard([&] {
    if (new_tdef) new_tdef->m_key_descr_arr = nullptr;
  });
  new_tdef->m_key_count = new_n_keys;
  new_tdef->m_pk_index = altered_table->s->primary_key;
  new_tdef->m_auto_incr_val =
      m_tbl_def->m_auto_incr_val.load(std::memory_order_relaxed);
  new_tdef->m_hidden_pk_val =
      m_tbl_def->m_hidden_pk_val.load(std::memory_order_relaxed);

  if (create_key_defs(*altered_table, *new_tdef,
                      "" /* actual_user_table_name */, false /* is_dd_tbl */,
                      table, m_tbl_def)) {
    goto error;
  }

  DBUG_EXECUTE_IF("rocksdb_rebuild_key_defs_failure", { goto error; });

  if (ddl_manager.replace_and_commit(new_tdef.get())) goto error;

  m_tbl_def = new_tdef.release();
  new_key_descr.release();
  m_key_descr_arr = m_tbl_def->m_key_descr_arr;
  m_pk_descr = m_key_descr_arr[pk_index(*altered_table, *m_tbl_def)];

  DBUG_RETURN(HA_EXIT_SUCCESS);

error:
  my_error(ER_KEY_CREATE_DURING_ALTER, MYF(0));
  DBUG_RETURN(HA_EXIT_FAILURE);
}

/**
  Alter the table structure in-place with operations specified using
  HA_ALTER_FLAGS and Alter_inplace_info. The level of concurrency allowed
  during this operation depends on the return value from
  check_if_supported_inplace_alter().

  @note Storage engines are responsible for reporting any errors by
  calling my_error()/print_error()

  @note If this function reports error, commit_inplace_alter_table()
  will be called with commit= false.

  @param    altered_table     TABLE object for new version of table.
  @param    ha_alter_info     Structure describing changes to be done
                              by ALTER TABLE and holding data used
                              during in-place alter.

  @retval   true              Error
  @retval   false             Success
*/
bool ha_rocksdb::inplace_alter_table(
    TABLE *altered_table, my_core::Alter_inplace_info *ha_alter_info,
    const dd::Table *old_table_def MY_ATTRIBUTE((__unused__)),
    dd::Table *new_table_def MY_ATTRIBUTE((__unused__))) {
  DBUG_ENTER_FUNC();

  assert(altered_table != nullptr);
  assert(ha_alter_info != nullptr);
  assert(ha_alter_info->handler_ctx != nullptr);

  bool res = HA_EXIT_SUCCESS;
  Rdb_inplace_alter_ctx *const ctx =
      static_cast<Rdb_inplace_alter_ctx *>(ha_alter_info->handler_ctx);

  // dothing for instant DDL during inplace_alter_table
  if (is_instant(ha_alter_info)) {
    // ok_exit:
    DEBUG_SYNC(ha_thd(), "rocksdb_after_inplace_alter_table");
    DBUG_RETURN(res);
  }

  if (!(ha_alter_info->handler_flags &
        (my_core::Alter_inplace_info::ADD_INDEX |
         my_core::Alter_inplace_info::ADD_UNIQUE_INDEX))) {
    DBUG_RETURN(res);
  }

  /* If it's only converting a unique key to non-unique key with no key parts
   * changed, return. */
  if (ctx->m_added_indexes.empty()) {
    DBUG_RETURN(res);
  }

  /*
    Buffers need to be set up again to account for new, possibly longer
    secondary keys.
  */
  free_key_buffers();

  assert(ctx != nullptr);

  /*
    If adding unique index, allocate special buffers for duplicate checking.
  */
  int err;
  if ((err = alloc_key_buffers(*altered_table, *ctx->m_new_tdef))) {
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    res = HA_EXIT_FAILURE;
    goto end;
  }

  /* Populate all new secondary keys by scanning the primary key. */
  if ((err = inplace_populate_sk(altered_table, ctx->m_added_indexes))) {
    my_error(ER_SK_POPULATE_DURING_ALTER, MYF(0));
    res = HA_EXIT_FAILURE;
    goto end;
  }

  DBUG_EXECUTE_IF("myrocks_simulate_index_create_rollback", {
    dbug_create_err_inplace_alter();
    res = HA_EXIT_FAILURE;
  };);

end:
  // During inplace_populate_sk, we may perform duplicate key checking which
  // involves calling unpack_record. However, blobs end up being unpacked
  // using the buffer in altered_table->file, instead of the current handler
  // object. This handler does not get cleaned up as it was never
  // opened, so we end up leaking that buffer. To fix, we call free_key_buffers
  // here.
  //
  // In the partitioned case, the altered_table->file is not only unopened, but
  // also unintialized, but we only unpack on duplicate key errors, and the
  // error is not possible on partitioned tables because indexes must include
  // the partitioning key which must include the primary key.
  //
  // A better solution would be to pass in the blob buffer from the correct
  // handler explicitly into the unpack functions, so that
  // Rdb_key_def::unpack_record does not need to derive it from the TABLE
  // object, since the Rdb_key_def class are generally unaware of handler
  // classes anyway.
  if (err == ER_DUP_ENTRY) {
    assert(ha_alter_info->group_commit_ctx == nullptr);
    reinterpret_cast<ha_rocksdb *>(altered_table->file)->free_key_buffers();
  }

  // Try to reallocate key buffers from the old schema.
  //
  // A better fix may to save the original buffers to avoid needing to
  // reallocate here.
  if (res == HA_EXIT_FAILURE) {
    free_key_buffers();
    err = alloc_key_buffers(*table, *m_tbl_def);
  }

  DBUG_RETURN(res);
}

int ha_rocksdb::fill_virtual_columns() {
  /* Specify the columns the server should evaluate */
  MY_BITMAP column_map;
  bool bitmap_inited = false;
  my_bitmap_map col_map_storage[bitmap_buffer_size(1023)];
  for (uint i = 0; i < table->s->fields; i++) {
    auto &field = table->field[i];
    if (field->is_virtual_gcol()) {
      if (!bitmap_inited) {
        bitmap_init(&column_map, col_map_storage, 1023);
        bitmap_inited = true;
      }
      bitmap_set_bit(&column_map, i);
    }
  }
  if (bitmap_inited) {
    THD *const thd = my_core::thd_get_current_thd();
    int ret = handler::my_eval_gcolumn_expr(
        thd, const_cast<TABLE *>(table), &column_map,
        const_cast<uchar *>(table->record[0]), nullptr, nullptr);

    return ret;
  }
  return 0;
}

/**
 Scan the Primary Key index entries and populate the new secondary keys.
*/
int ha_rocksdb::inplace_populate_sk(
    TABLE *const new_table_arg,
    const std::unordered_set<std::shared_ptr<Rdb_key_def>> &indexes) {
  DBUG_ENTER_FUNC();
  int res = HA_EXIT_SUCCESS;
  assert(indexes.size() > 0);
  uint table_default_cf_id = (*indexes.begin())->get_cf()->GetID();
  auto local_dict_manager =
      dict_manager.get_dict_manager_selector_non_const(table_default_cf_id);
  auto batch = Rdb_dict_manager::begin();
  auto *const thd = ha_thd();

  DBUG_EXECUTE_IF("rocksdb_inplace_populate_sk", {
    static constexpr char act[] =
        "now signal ready_to_mark_cf_dropped_in_populate_sk "
        "wait_for mark_cf_dropped_done_in_populate_sk";
    assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
  });

  {
    std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
    for (const auto &kd : indexes) {
      const std::string cf_name = kd->get_cf()->GetName();
      std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
          cf_manager.get_cf(cf_name);

      if (!cfh || cfh != kd->get_shared_cf()) {
        // The CF has been dropped, i.e., cf_manager.remove_dropped_cf() has
        // been called.
        DBUG_RETURN(HA_EXIT_FAILURE);
      }

      uint32 cf_id = cfh->GetID();
      if (local_dict_manager->get_dropped_cf(cf_id)) {
        DBUG_RETURN(HA_EXIT_FAILURE);
      }
    }

    /* Update the data dictionary */
    std::unordered_set<GL_INDEX_ID> create_index_ids;
    for (const auto &index : indexes) {
      create_index_ids.insert(index->get_gl_index_id());
    }
    local_dict_manager->add_create_index(create_index_ids, batch);
    res = local_dict_manager->commit(batch);
    if (res != HA_EXIT_SUCCESS) {
      return res;
    }

    /*
      Add uncommitted key definitons to ddl_manager.  We need to do this
      so that the property collector can find this keydef when it needs to
      update stats.  The property collector looks for the keydef in the
      data dictionary, but it won't be there yet since this key definition
      is still in the creation process.
    */
    ddl_manager.add_uncommitted_keydefs(indexes);
  }

  const bool hidden_pk_exists = has_hidden_pk(*table);

  Rdb_transaction *tx = get_or_create_tx(table->in_use);

  // The DDL session started by the ALTER notification, if any, is completed
  // by the ALTER itself. Complete a session that bulk_load_key() started here,
  // and never keep the data of indexes whose creation fails.
  const bool had_bulk_load_session = tx->bulk_load_session_active();
  const auto bulk_load_guard = create_scope_guard([&]() {
    if (res != HA_EXIT_SUCCESS) tx->discard_bulk_load(indexes);
    if (!had_bulk_load_session) tx->complete_bulk_load_session(res);
  });

  for (const auto &index : indexes) {
    const GL_INDEX_ID gl_index_id = index->get_gl_index_id();
    auto *const index_dict_manager =
        dict_manager.get_dict_manager_selector_non_const(gl_index_id.cf_id);
    // The index id reservation ends when the index is written or fails.
    const auto release_reservation = create_scope_guard(
        [&]() { index_dict_manager->release_reserved_index_id(gl_index_id); });

    // Skip populating partial indexes.
    if (index->is_partial_index() && !THDVAR(thd, bulk_load_partial_index))
      continue;

    /*
      Note: We use the currently existing table + tbl_def object here,
      as the pk index position may have changed in the case of hidden primary
      keys.
    */
    res = ha_rnd_init(true /* scan */);
    if (res) DBUG_RETURN(res);

    /* Scan each record in the primary key in order */
    for (res = ha_rnd_next(table->record[0]); res == 0;
         res = ha_rnd_next(table->record[0])) {
      longlong hidden_pk_id = 0;
      if (hidden_pk_exists &&
          (res = read_hidden_pk_id_from_rowkey(&hidden_pk_id))) {
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "Error retrieving hidden pk id.");
        ha_rnd_end();
        DBUG_RETURN(res);
      }

      if ((res = fill_virtual_columns())) {
        ha_rnd_end();
        DBUG_RETURN(res);
      }

      /* Create new secondary index entry */
      const int new_packed_size = index->pack_record(
          new_table_arg, m_pack_buffer, table->record[0], m_sk_packed_tuple,
          &m_sk_tails, should_store_row_debug_checksums(), hidden_pk_id, 0,
          nullptr, m_ttl_bytes);

      const rocksdb::Slice key = rocksdb::Slice(
          reinterpret_cast<const char *>(m_sk_packed_tuple), new_packed_size);
      const rocksdb::Slice val =
          rocksdb::Slice(reinterpret_cast<const char *>(m_sk_tails.ptr()),
                         m_sk_tails.get_current_pos());

      /*
        Add record to offset tree in preparation for writing out to
        disk in sorted chunks.
      */
      if ((res = bulk_load_key(tx, *index, key, val, true))) {
        ha_rnd_end();
        DBUG_RETURN(res);
      }
    }

    if (res != HA_ERR_END_OF_FILE) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Error retrieving index entry from primary key.");
      ha_rnd_end();
      DBUG_RETURN(res);
    }

    ha_rnd_end();

    // Index builds with lower index ids ingest first, so that no index
    // created later has rows next to the key range of theirs (PS-11842).
    DEBUG_SYNC(thd, "rocksdb_before_wait_for_reserved_index_ids");
    if (index_dict_manager->wait_for_lower_reserved_index_ids(gl_index_id, thd,
                                                              thd)) {
      res = HA_ERR_QUERY_INTERRUPTED;
      DBUG_RETURN(res);
    }

    // Write this index without completing the bulk-load session, which spans
    // all the indexes and partitions of the ALTER.
    bool is_critical_error;
    res = tx->commit_bulk_load(&is_critical_error, true, new_table_arg);

    if (res == ER_DUP_ENTRY) {
      assert(new_table_arg->key_info[index->get_keyno()].flags & HA_NOSAME);
      print_keydup_error(new_table_arg,
                         &new_table_arg->key_info[index->get_keyno()], MYF(0));
    }

    // An index that was not written fails the ALTER, also when the error is
    // not critical: a later index must not turn it into a success.
    if (res) {
      if (is_critical_error) {
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "Error finishing bulk load.");
      }
      DBUG_RETURN(res);
    }
  }

  /*
    Explicitly tell jemalloc to clean up any unused dirty pages at this point.
    See https://reviews.facebook.net/D63723 for more details.
  */
  purge_all_jemalloc_arenas();

  DBUG_EXECUTE_IF("crash_during_online_index_creation", DBUG_SUICIDE(););
  DBUG_RETURN(res);
}

/**
  Commit or rollback the changes made during prepare_inplace_alter_table()
  and inplace_alter_table() inside the storage engine.
  Note that in case of rollback the allowed level of concurrency during
  this operation will be the same as for inplace_alter_table() and thus
  might be higher than during prepare_inplace_alter_table(). (For example,
  concurrent writes were blocked during prepare, but might not be during
  rollback).

  @note Storage engines are responsible for reporting any errors by
  calling my_error()/print_error()

  @note If this function with commit= true reports error, it will be called
  again with commit= false.

  @note In case of partitioning, this function might be called for rollback
  without prepare_inplace_alter_table() having been called first.
  Also partitioned tables sets ha_alter_info->group_commit_ctx to a NULL
  terminated array of the partitions handlers and if all of them are
  committed as one, then group_commit_ctx should be set to NULL to indicate
  to the partitioning handler that all partitions handlers are committed.
  @see prepare_inplace_alter_table().

  @param    altered_table     TABLE object for new version of table.
  @param    ha_alter_info     Structure describing changes to be done
                              by ALTER TABLE and holding data used
                              during in-place alter.
  @param    commit            True => Commit, False => Rollback.

  @retval   true              Error
  @retval   false             Success
*/
bool ha_rocksdb::commit_inplace_alter_table(
    my_core::TABLE *altered_table, my_core::Alter_inplace_info *ha_alter_info,
    bool commit, const dd::Table *old_dd_tab, dd::Table *new_dd_tab) {
  DBUG_ENTER_FUNC();

  assert(altered_table != nullptr);
  assert(ha_alter_info != nullptr);

  Rdb_inplace_alter_ctx *const ctx0 =
      static_cast<Rdb_inplace_alter_ctx *>(ha_alter_info->handler_ctx);

  DEBUG_SYNC(ha_thd(), "rocksdb.commit_in_place_alter_table");

  // Index ids reserved in prepare_inplace_alter_table() that were not
  // released by inplace_populate_sk(), e.g. when the ALTER failed before it.
  for (auto *local_dict_manager :
       dict_manager.get_all_dict_manager_selector()) {
    local_dict_manager->release_reserved_index_ids(ha_thd());
  }

  /*
    A failed commit must report a SQL error before requesting rollback. Any
    unpublished definitions remain owned by the ALTER context and are freed
    below without removing the original dictionary's index mappings.

    For partitioned tables, a rollback call to this function (commit == false)
    is done for each partition.  A successful commit call only executes once
    for all partitions.
  */
  if (!commit) {
    /* If ctx has not been created yet, nothing to do here */
    if (!ctx0) {
      DBUG_RETURN(HA_EXIT_SUCCESS);
    }

    /*
      Cannot call destructor for Rdb_tbl_def directly because we don't want to
      erase the mappings inside the ddl_manager, as the old_key_descr is still
      using them.
    */
    if (ctx0->m_new_key_descr) {
      /* Delete the new key descriptors */
      for (uint i = 0; i < ctx0->m_new_tdef->m_key_count; i++) {
        ctx0->m_new_key_descr[i] = nullptr;
      }

      delete[] ctx0->m_new_key_descr;
      ctx0->m_new_key_descr = nullptr;
      ctx0->m_new_tdef->m_key_descr_arr = nullptr;

      delete ctx0->m_new_tdef;
    }

    if (!ctx0->m_added_indexes.empty()) {
      auto first_index = ctx0->m_added_indexes.begin();
      auto local_dict_manager =
          dict_manager.get_dict_manager_selector_non_const(
              (*first_index)->get_gl_index_id().cf_id);
      std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
      /* Remove uncommitted key definitons from ddl_manager */
      ddl_manager.remove_uncommitted_keydefs(ctx0->m_added_indexes);

      std::unordered_set<GL_INDEX_ID> all_gl_index_ids;
      local_dict_manager->get_ongoing_create_indexes(&all_gl_index_ids);

      std::unordered_set<GL_INDEX_ID> gl_index_ids;
      for (auto index : ctx0->m_added_indexes) {
        auto gl_index_id = index->get_gl_index_id();
        if (all_gl_index_ids.find(gl_index_id) != all_gl_index_ids.end()) {
          gl_index_ids.insert(gl_index_id);
        }
      }

      if (!gl_index_ids.empty()) {
        /* Rollback any partially created indexes of this table */
        local_dict_manager->rollback_ongoing_index_creation(gl_index_ids);
      }
    }

    DBUG_RETURN(HA_EXIT_SUCCESS);
  }

  assert(ctx0);

  /*
    For partitioned tables, we need to commit all changes to all tables at
    once, unlike in the other inplace alter API methods.
  */
  inplace_alter_handler_ctx **ctx_array;
  inplace_alter_handler_ctx *ctx_single[2];

  if (ha_alter_info->group_commit_ctx) {
    DBUG_EXECUTE_IF("crash_during_index_creation_partition", DBUG_SUICIDE(););
    ctx_array = ha_alter_info->group_commit_ctx;
  } else {
    ctx_single[0] = ctx0;
    ctx_single[1] = nullptr;
    ctx_array = ctx_single;
  }

  assert(ctx0 == ctx_array[0]);
  ha_alter_info->group_commit_ctx = nullptr;

  // MySQL DD changes
  if (is_instant(ha_alter_info)) {
    Instant_Type type =
        static_cast<Instant_Type>(ha_alter_info->handler_trivial_ctx);
    if (type == Instant_Type::INSTANT_DROP_INDEX ||
        type == Instant_Type::INSTANT_NO_CHANGE) {
      dd_commit_inplace_no_change(old_dd_tab, new_dd_tab);
    } else if (type == Instant_Type::INSTANT_ADD_COLUMN)
      dd_commit_instant_table(table, altered_table, old_dd_tab, new_dd_tab);
    else
      assert(0);  // not supported yet
  } else {
    dd_copy_private(*new_dd_tab, *old_dd_tab);
    dd_copy_table_columns(*new_dd_tab, *old_dd_tab);
  }

  // MyRocks internal DD change
  uint table_default_cf_id =
      m_tbl_def->m_key_descr_arr[0]->get_gl_index_id().cf_id;
  if (ha_alter_info->handler_flags &
      (my_core::Alter_inplace_info::DROP_INDEX |
       my_core::Alter_inplace_info::DROP_UNIQUE_INDEX |
       my_core::Alter_inplace_info::ADD_INDEX |
       my_core::Alter_inplace_info::ADD_UNIQUE_INDEX)) {
    auto local_dict_manager =
        dict_manager.get_dict_manager_selector_non_const(table_default_cf_id);
    auto batch = Rdb_dict_manager::begin();
    std::unordered_set<GL_INDEX_ID> create_index_ids;

    DBUG_EXECUTE_IF("rocksdb_commit_alter_table", {
      static constexpr char act[] =
          "now signal ready_to_mark_cf_dropped_before_commit_alter_table "
          "wait_for mark_cf_dropped_done_before_commit_alter_table";
      assert(!debug_sync_set_action(ha_thd(), STRING_WITH_LEN(act)));
    });

    {
      std::lock_guard<Rdb_dict_manager> dm_lock(*local_dict_manager);
      for (inplace_alter_handler_ctx **pctx = ctx_array; *pctx; pctx++) {
        Rdb_inplace_alter_ctx *const ctx =
            static_cast<Rdb_inplace_alter_ctx *>(*pctx);

        /* Mark indexes to be dropped */
        local_dict_manager->add_drop_index(ctx->m_dropped_index_ids, batch);

        for (const auto &index : ctx->m_added_indexes) {
          create_index_ids.insert(index->get_gl_index_id());
        }

        if (ddl_manager.put_and_write(ctx->m_new_tdef, batch)) {
          /*
            Failed to write new entry into data dictionary, this should never
            happen.
          */
          assert(0);
        }

        /*
          Remove uncommitted key definitons from ddl_manager, as they are now
          committed into the data dictionary.
        */
        ddl_manager.remove_uncommitted_keydefs(ctx->m_added_indexes);
      }

      if (local_dict_manager->commit(batch)) {
        /*
          Should never reach here. We assume MyRocks will abort if commit
          fails.
        */
        assert(0);
      }

      /* Mark ongoing create indexes as finished/remove from data dictionary */
      local_dict_manager->finish_indexes_operation(
          create_index_ids, Rdb_key_def::DDL_CREATE_INDEX_ONGOING);
    }

    m_tbl_def = ctx0->m_new_tdef;
    m_key_descr_arr = m_tbl_def->m_key_descr_arr;
    m_pk_descr = m_key_descr_arr[pk_index(*altered_table, *m_tbl_def)];

    DBUG_EXECUTE_IF("rocksdb_delete_index", {
      static constexpr char act[] =
          "now signal ready_to_mark_cf_dropped_after_commit_alter_table "
          "wait_for mark_cf_dropped_done_after_commit_alter_table";
      assert(!debug_sync_set_action(ha_thd(), STRING_WITH_LEN(act)));
    });
    rdb_drop_idx_thread.signal();

    if (rocksdb_table_stats_use_table_scan && !ctx0->m_added_indexes.empty()) {
      // If new indexes are created, add the table to the recalc queue
      // to calculate stats for new indexes
      rdb_is_thread.add_index_stats_request(m_tbl_def->full_tablename());
    }
  }

  if (ha_alter_info->handler_flags &
          (my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
      (ha_alter_info->create_info->used_fields & HA_CREATE_USED_AUTO)) {
    auto local_dict_manager =
        dict_manager.get_dict_manager_selector_non_const(table_default_cf_id);
    auto batch = Rdb_dict_manager::begin();
    std::unordered_set<GL_INDEX_ID> create_index_ids;

    ulonglong auto_incr_val = ha_alter_info->create_info->auto_increment_value;

    for (inplace_alter_handler_ctx **pctx = ctx_array; *pctx; pctx++) {
      Rdb_inplace_alter_ctx *const ctx =
          static_cast<Rdb_inplace_alter_ctx *>(*pctx);
      auto_incr_val = std::max(auto_incr_val, ctx->m_max_auto_incr);
      local_dict_manager->put_auto_incr_val(
          batch, ctx->m_new_tdef->get_autoincr_gl_index_id(), auto_incr_val,
          true /* overwrite */);
      ctx->m_new_tdef->m_auto_incr_val = auto_incr_val;
    }

    if (local_dict_manager->commit(batch)) {
      assert(0);
    }
  }

  // Update tbl_def for comment change and instantly
  // For drop index DDL, it is handled early
  if (((ha_alter_info->handler_flags &
        my_core::Alter_inplace_info::CHANGE_CREATE_OPTION) &&
       (ha_alter_info->create_info->used_fields & HA_CREATE_USED_COMMENT)) ||
      (is_instant(ha_alter_info) &&
       ha_alter_info->handler_trivial_ctx !=
           (uint)Instant_Type::INSTANT_DROP_INDEX)) {
    auto batch = Rdb_dict_manager::begin();

    // for instant DDL, during alter table, write is still running
    ctx0->m_new_tdef->m_hidden_pk_val =
        m_tbl_def->m_hidden_pk_val.load(std::memory_order_relaxed);
    m_tbl_def = ctx0->m_new_tdef;
    m_key_descr_arr = m_tbl_def->m_key_descr_arr;
    m_pk_descr = m_key_descr_arr[pk_index(*altered_table, *m_tbl_def)];

    {
      auto local_dict_manager =
          dict_manager.get_dict_manager_selector_non_const(table_default_cf_id);
      for (inplace_alter_handler_ctx **pctx = ctx_array; *pctx; pctx++) {
        Rdb_inplace_alter_ctx *const ctx =
            static_cast<Rdb_inplace_alter_ctx *>(*pctx);

        if (ddl_manager.put_and_write(ctx->m_new_tdef, batch)) {
          /*
            Failed to write new entry into data dictionary, this should never
            happen.
          */
          assert(0);
        }
      }

      if (local_dict_manager->commit(batch)) {
        /*
          Should never reach here. We assume MyRocks will abort if commit
          fails.
        */
        assert(0);
      }
    }
  }

  DBUG_RETURN(HA_EXIT_SUCCESS);
}

/** Determine if this is an instant ALTER TABLE.
This can be checked in inplace_alter_table() functions, which are called
after check_if_supported_inplace_alter()
@param[in]   ha_alter_info   The DDL operation
@return whether it's an instant ALTER TABLE */
inline bool ha_rocksdb::is_instant(const Alter_inplace_info *ha_alter_info) {
  return (ha_alter_info->handler_trivial_ctx !=
          static_cast<uint8_t>(Instant_Type::INSTANT_IMPOSSIBLE));
}

#define SHOW_FNAME(name) rocksdb_show_##name

#define DEF_SHOW_FUNC(name, key)                                           \
  static int SHOW_FNAME(name)(MYSQL_THD thd, SHOW_VAR * var, char *buff) { \
    rocksdb_status_counters.name =                                         \
        rocksdb_stats->getTickerCount(rocksdb::key);                       \
    var->type = SHOW_LONGLONG;                                             \
    var->value = (char *)&rocksdb_status_counters.name;                    \
    return HA_EXIT_SUCCESS;                                                \
  }

#define DEF_STATUS_VAR(name) \
  { "rocksdb_" #name, (char *)&SHOW_FNAME(name), SHOW_FUNC, SHOW_SCOPE_GLOBAL }

#define DEF_STATUS_VAR_PTR(name, ptr, option) \
  { "rocksdb_" name, (char *)ptr, option, SHOW_SCOPE_GLOBAL }

#define DEF_STATUS_VAR_FUNC(name, ptr, option) \
  { name, reinterpret_cast<char *>(ptr), option, SHOW_SCOPE_GLOBAL }

struct rocksdb_status_counters_t {
  uint64_t block_cache_miss;
  uint64_t block_cache_hit;
  uint64_t block_cache_add;
  uint64_t block_cache_add_failures;
  uint64_t block_cache_index_miss;
  uint64_t block_cache_index_hit;
  uint64_t block_cache_index_add;
  uint64_t block_cache_index_bytes_insert;
  uint64_t block_cache_filter_miss;
  uint64_t block_cache_filter_hit;
  uint64_t block_cache_filter_add;
  uint64_t block_cache_filter_bytes_insert;
  uint64_t block_cache_bytes_read;
  uint64_t block_cache_bytes_write;
  uint64_t block_cache_data_bytes_insert;
  uint64_t block_cache_data_miss;
  uint64_t block_cache_data_hit;
  uint64_t block_cache_data_add;
  uint64_t bloom_filter_useful;
  uint64_t bloom_filter_full_positive;
  uint64_t bloom_filter_full_true_positive;
  uint64_t memtable_hit;
  uint64_t memtable_miss;
  uint64_t get_hit_l0;
  uint64_t get_hit_l1;
  uint64_t get_hit_l2_and_up;
  uint64_t compaction_key_drop_new;
  uint64_t compaction_key_drop_obsolete;
  uint64_t compaction_key_drop_user;
  uint64_t number_keys_written;
  uint64_t number_keys_read;
  uint64_t number_keys_updated;
  uint64_t bytes_written;
  uint64_t bytes_read;
  uint64_t number_db_seek;
  uint64_t number_db_seek_found;
  uint64_t number_db_next;
  uint64_t number_db_next_found;
  uint64_t number_db_prev;
  uint64_t number_db_prev_found;
  uint64_t iter_bytes_read;
  uint64_t no_file_opens;
  uint64_t no_file_errors;
  uint64_t stall_micros;
  uint64_t number_multiget_get;
  uint64_t number_multiget_keys_read;
  uint64_t number_multiget_bytes_read;
  uint64_t number_merge_failures;
  uint64_t bloom_filter_prefix_checked;
  uint64_t bloom_filter_prefix_useful;
  uint64_t last_level_seek_filtered;
  uint64_t last_level_seek_filter_match;
  uint64_t last_level_seek_data;
  uint64_t last_level_seek_data_useful_no_filter;
  uint64_t last_level_seek_data_useful_filter_match;
  uint64_t non_last_level_seek_filtered;
  uint64_t non_last_level_seek_filter_match;
  uint64_t non_last_level_seek_data;
  uint64_t non_last_level_seek_data_useful_no_filter;
  uint64_t non_last_level_seek_data_useful_filter_match;
  uint64_t number_reseeks_iteration;
  uint64_t get_updates_since_calls;
  uint64_t wal_synced;
  uint64_t wal_bytes;
  uint64_t write_self;
  uint64_t write_other;
  uint64_t write_wal;
  uint64_t flush_write_bytes;
  uint64_t compact_read_bytes;
  uint64_t compact_write_bytes;
  uint64_t number_superversion_acquires;
  uint64_t number_superversion_releases;
  uint64_t number_superversion_cleanups;
};

static rocksdb_status_counters_t rocksdb_status_counters;

DEF_SHOW_FUNC(block_cache_miss, BLOCK_CACHE_MISS)
DEF_SHOW_FUNC(block_cache_hit, BLOCK_CACHE_HIT)
DEF_SHOW_FUNC(block_cache_add, BLOCK_CACHE_ADD)
DEF_SHOW_FUNC(block_cache_add_failures, BLOCK_CACHE_ADD_FAILURES)
DEF_SHOW_FUNC(block_cache_index_miss, BLOCK_CACHE_INDEX_MISS)
DEF_SHOW_FUNC(block_cache_index_hit, BLOCK_CACHE_INDEX_HIT)
DEF_SHOW_FUNC(block_cache_index_add, BLOCK_CACHE_INDEX_ADD)
DEF_SHOW_FUNC(block_cache_index_bytes_insert, BLOCK_CACHE_INDEX_BYTES_INSERT)
DEF_SHOW_FUNC(block_cache_filter_miss, BLOCK_CACHE_FILTER_MISS)
DEF_SHOW_FUNC(block_cache_filter_hit, BLOCK_CACHE_FILTER_HIT)
DEF_SHOW_FUNC(block_cache_filter_add, BLOCK_CACHE_FILTER_ADD)
DEF_SHOW_FUNC(block_cache_filter_bytes_insert, BLOCK_CACHE_FILTER_BYTES_INSERT)
DEF_SHOW_FUNC(block_cache_bytes_read, BLOCK_CACHE_BYTES_READ)
DEF_SHOW_FUNC(block_cache_bytes_write, BLOCK_CACHE_BYTES_WRITE)
DEF_SHOW_FUNC(block_cache_data_bytes_insert, BLOCK_CACHE_DATA_BYTES_INSERT)
DEF_SHOW_FUNC(block_cache_data_miss, BLOCK_CACHE_DATA_MISS)
DEF_SHOW_FUNC(block_cache_data_hit, BLOCK_CACHE_DATA_HIT)
DEF_SHOW_FUNC(block_cache_data_add, BLOCK_CACHE_DATA_ADD)
DEF_SHOW_FUNC(bloom_filter_useful, BLOOM_FILTER_USEFUL)
DEF_SHOW_FUNC(bloom_filter_full_positive, BLOOM_FILTER_FULL_POSITIVE)
DEF_SHOW_FUNC(bloom_filter_full_true_positive, BLOOM_FILTER_FULL_TRUE_POSITIVE)
DEF_SHOW_FUNC(memtable_hit, MEMTABLE_HIT)
DEF_SHOW_FUNC(memtable_miss, MEMTABLE_MISS)
DEF_SHOW_FUNC(get_hit_l0, GET_HIT_L0)
DEF_SHOW_FUNC(get_hit_l1, GET_HIT_L1)
DEF_SHOW_FUNC(get_hit_l2_and_up, GET_HIT_L2_AND_UP)
DEF_SHOW_FUNC(compaction_key_drop_new, COMPACTION_KEY_DROP_NEWER_ENTRY)
DEF_SHOW_FUNC(compaction_key_drop_obsolete, COMPACTION_KEY_DROP_OBSOLETE)
DEF_SHOW_FUNC(compaction_key_drop_user, COMPACTION_KEY_DROP_USER)
DEF_SHOW_FUNC(number_keys_written, NUMBER_KEYS_WRITTEN)
DEF_SHOW_FUNC(number_keys_read, NUMBER_KEYS_READ)
DEF_SHOW_FUNC(number_keys_updated, NUMBER_KEYS_UPDATED)
DEF_SHOW_FUNC(bytes_written, BYTES_WRITTEN)
DEF_SHOW_FUNC(bytes_read, BYTES_READ)
DEF_SHOW_FUNC(number_db_seek, NUMBER_DB_SEEK)
DEF_SHOW_FUNC(number_db_seek_found, NUMBER_DB_SEEK_FOUND)
DEF_SHOW_FUNC(number_db_next, NUMBER_DB_NEXT)
DEF_SHOW_FUNC(number_db_next_found, NUMBER_DB_NEXT_FOUND)
DEF_SHOW_FUNC(number_db_prev, NUMBER_DB_PREV)
DEF_SHOW_FUNC(number_db_prev_found, NUMBER_DB_PREV_FOUND)
DEF_SHOW_FUNC(iter_bytes_read, ITER_BYTES_READ)
DEF_SHOW_FUNC(no_file_opens, NO_FILE_OPENS)
DEF_SHOW_FUNC(no_file_errors, NO_FILE_ERRORS)
DEF_SHOW_FUNC(stall_micros, STALL_MICROS)
DEF_SHOW_FUNC(number_multiget_get, NUMBER_MULTIGET_CALLS)
DEF_SHOW_FUNC(number_multiget_keys_read, NUMBER_MULTIGET_KEYS_READ)
DEF_SHOW_FUNC(number_multiget_bytes_read, NUMBER_MULTIGET_BYTES_READ)
DEF_SHOW_FUNC(number_merge_failures, NUMBER_MERGE_FAILURES)
DEF_SHOW_FUNC(bloom_filter_prefix_checked, BLOOM_FILTER_PREFIX_CHECKED)
DEF_SHOW_FUNC(bloom_filter_prefix_useful, BLOOM_FILTER_PREFIX_USEFUL)
DEF_SHOW_FUNC(last_level_seek_filtered, LAST_LEVEL_SEEK_FILTERED)
DEF_SHOW_FUNC(last_level_seek_filter_match, LAST_LEVEL_SEEK_FILTER_MATCH)
DEF_SHOW_FUNC(last_level_seek_data, LAST_LEVEL_SEEK_DATA)
DEF_SHOW_FUNC(last_level_seek_data_useful_no_filter,
              LAST_LEVEL_SEEK_DATA_USEFUL_NO_FILTER)
DEF_SHOW_FUNC(last_level_seek_data_useful_filter_match,
              LAST_LEVEL_SEEK_DATA_USEFUL_FILTER_MATCH)
DEF_SHOW_FUNC(non_last_level_seek_filtered, NON_LAST_LEVEL_SEEK_FILTERED)
DEF_SHOW_FUNC(non_last_level_seek_filter_match,
              NON_LAST_LEVEL_SEEK_FILTER_MATCH)
DEF_SHOW_FUNC(non_last_level_seek_data, NON_LAST_LEVEL_SEEK_DATA)
DEF_SHOW_FUNC(non_last_level_seek_data_useful_no_filter,
              NON_LAST_LEVEL_SEEK_DATA_USEFUL_NO_FILTER)
DEF_SHOW_FUNC(non_last_level_seek_data_useful_filter_match,
              NON_LAST_LEVEL_SEEK_DATA_USEFUL_FILTER_MATCH)
DEF_SHOW_FUNC(number_reseeks_iteration, NUMBER_OF_RESEEKS_IN_ITERATION)
DEF_SHOW_FUNC(get_updates_since_calls, GET_UPDATES_SINCE_CALLS)
DEF_SHOW_FUNC(wal_synced, WAL_FILE_SYNCED)
DEF_SHOW_FUNC(wal_bytes, WAL_FILE_BYTES)
DEF_SHOW_FUNC(write_self, WRITE_DONE_BY_SELF)
DEF_SHOW_FUNC(write_other, WRITE_DONE_BY_OTHER)
DEF_SHOW_FUNC(write_wal, WRITE_WITH_WAL)
DEF_SHOW_FUNC(flush_write_bytes, FLUSH_WRITE_BYTES)
DEF_SHOW_FUNC(compact_read_bytes, COMPACT_READ_BYTES)
DEF_SHOW_FUNC(compact_write_bytes, COMPACT_WRITE_BYTES)
DEF_SHOW_FUNC(number_superversion_acquires, NUMBER_SUPERVERSION_ACQUIRES)
DEF_SHOW_FUNC(number_superversion_releases, NUMBER_SUPERVERSION_RELEASES)
DEF_SHOW_FUNC(number_superversion_cleanups, NUMBER_SUPERVERSION_CLEANUPS)

static void myrocks_update_status() {
  export_stats.rows_deleted = global_stats.rows[ROWS_DELETED];
  export_stats.rows_deleted_blind = global_stats.rows[ROWS_DELETED_BLIND];
  export_stats.rows_inserted = global_stats.rows[ROWS_INSERTED];
  export_stats.rows_read = global_stats.rows[ROWS_READ];
  export_stats.rows_updated = global_stats.rows[ROWS_UPDATED];
  export_stats.rows_expired = global_stats.rows[ROWS_EXPIRED];
  export_stats.rows_filtered = global_stats.rows[ROWS_FILTERED];
  export_stats.rows_unfiltered_no_snapshot =
      global_stats.rows[ROWS_UNFILTERED_NO_SNAPSHOT];

  export_stats.system_rows_deleted = global_stats.system_rows[ROWS_DELETED];
  export_stats.system_rows_inserted = global_stats.system_rows[ROWS_INSERTED];
  export_stats.system_rows_read = global_stats.system_rows[ROWS_READ];
  export_stats.system_rows_updated = global_stats.system_rows[ROWS_UPDATED];

  export_stats.queries_point = global_stats.queries[QUERIES_POINT];
  export_stats.queries_range = global_stats.queries[QUERIES_RANGE];

  export_stats.table_index_stats_success =
      global_stats.table_index_stats_result[TABLE_INDEX_STATS_SUCCESS];
  export_stats.table_index_stats_failure =
      global_stats.table_index_stats_result[TABLE_INDEX_STATS_FAILURE];
  export_stats.table_index_stats_req_queue_length =
      rdb_is_thread.get_request_queue_size();

  export_stats.covered_secondary_key_lookups =
      global_stats.covered_secondary_key_lookups;
}

static void myrocks_update_memory_status() {
  std::vector<rocksdb::DB *> dbs;
  std::unordered_set<const rocksdb::Cache *> cache_set;
  dbs.push_back(rdb);
  std::map<rocksdb::MemoryUtil::UsageType, uint64_t> temp_usage_by_type;
  rocksdb::MemoryUtil::GetApproximateMemoryUsageByType(dbs, cache_set,
                                                       &temp_usage_by_type);
  memory_stats.memtable_total =
      temp_usage_by_type[rocksdb::MemoryUtil::kMemTableTotal];
  memory_stats.memtable_unflushed =
      temp_usage_by_type[rocksdb::MemoryUtil::kMemTableUnFlushed];
}

static SHOW_VAR myrocks_status_variables[] = {
    DEF_STATUS_VAR_FUNC("rows_deleted", &export_stats.rows_deleted,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_deleted_blind", &export_stats.rows_deleted_blind,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_inserted", &export_stats.rows_inserted,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_read", &export_stats.rows_read, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_updated", &export_stats.rows_updated,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_expired", &export_stats.rows_expired,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_filtered", &export_stats.rows_filtered,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("rows_unfiltered_no_snapshot",
                        &export_stats.rows_unfiltered_no_snapshot,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("system_rows_deleted",
                        &export_stats.system_rows_deleted, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("system_rows_inserted",
                        &export_stats.system_rows_inserted, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("system_rows_read", &export_stats.system_rows_read,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("system_rows_updated",
                        &export_stats.system_rows_updated, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("memtable_total", &memory_stats.memtable_total,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("memtable_unflushed", &memory_stats.memtable_unflushed,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("queries_point", &export_stats.queries_point,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("queries_range", &export_stats.queries_range,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("table_index_stats_success",
                        &export_stats.table_index_stats_success, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("table_index_stats_failure",
                        &export_stats.table_index_stats_failure, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("table_index_stats_req_queue_length",
                        &export_stats.table_index_stats_req_queue_length,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("covered_secondary_key_lookups",
                        &export_stats.covered_secondary_key_lookups,
                        SHOW_LONGLONG),

    {NullS, NullS, SHOW_LONG, SHOW_SCOPE_GLOBAL}};

static void show_myrocks_vars(THD *thd, SHOW_VAR *var, char *buff) {
  myrocks_update_status();
  myrocks_update_memory_status();
  var->type = SHOW_ARRAY;
  var->value = reinterpret_cast<char *>(&myrocks_status_variables);
}

static ulonglong get_prop_value_as_ulong(
    const std::map<std::string, std::string> &props, const std::string &key) {
  std::map<std::string, std::string>::const_iterator iter = props.find(key);
  if (iter != props.end()) {
    return std::stoull(iter->second);
  } else {
    DBUG_PRINT("warning",
               ("RocksDB GetMapProperty hasn't returned key=%s", key.c_str()));
    assert(0);
    return 0;
  }
}

static void update_rocksdb_stall_status() {
  st_io_stall_stats local_io_stall_stats;
  for (const auto &cf_name : cf_manager.get_cf_names()) {
    std::shared_ptr<rocksdb::ColumnFamilyHandle> cfh =
        cf_manager.get_cf(cf_name);
    if (!cfh) {
      continue;
    }

    // Retrieve information from valid CF handle object. It is safe
    // even if the CF is removed from cf_manager at this point.
    std::map<std::string, std::string> props;
    if (!rdb->GetMapProperty(
            cfh.get(), rocksdb::DB::Properties::kCFWriteStallStats, &props)) {
      continue;
    }

    using rocksdb::WriteStallCause;
    using rocksdb::WriteStallCondition;
    using rocksdb::WriteStallStatsMapKeys;
    local_io_stall_stats.level0_slowdown += get_prop_value_as_ulong(
        props,
        WriteStallStatsMapKeys::CauseConditionCount(
            WriteStallCause::kL0FileCountLimit, WriteStallCondition::kDelayed));
    local_io_stall_stats.level0_slowdown_with_compaction +=
        get_prop_value_as_ulong(
            props, WriteStallStatsMapKeys::
                       CFL0FileCountLimitDelaysWithOngoingCompaction());
    local_io_stall_stats.level0_numfiles += get_prop_value_as_ulong(
        props,
        WriteStallStatsMapKeys::CauseConditionCount(
            WriteStallCause::kL0FileCountLimit, WriteStallCondition::kStopped));
    local_io_stall_stats
        .level0_numfiles_with_compaction += get_prop_value_as_ulong(
        props,
        WriteStallStatsMapKeys::CFL0FileCountLimitStopsWithOngoingCompaction());
    local_io_stall_stats.stop_for_pending_compaction_bytes +=
        get_prop_value_as_ulong(props,
                                WriteStallStatsMapKeys::CauseConditionCount(
                                    WriteStallCause::kPendingCompactionBytes,
                                    WriteStallCondition::kStopped));
    local_io_stall_stats.slowdown_for_pending_compaction_bytes +=
        get_prop_value_as_ulong(props,
                                WriteStallStatsMapKeys::CauseConditionCount(
                                    WriteStallCause::kPendingCompactionBytes,
                                    WriteStallCondition::kDelayed));
    local_io_stall_stats.memtable_compaction += get_prop_value_as_ulong(
        props,
        WriteStallStatsMapKeys::CauseConditionCount(
            WriteStallCause::kMemtableLimit, WriteStallCondition::kStopped));
    local_io_stall_stats.memtable_slowdown += get_prop_value_as_ulong(
        props,
        WriteStallStatsMapKeys::CauseConditionCount(
            WriteStallCause::kMemtableLimit, WriteStallCondition::kDelayed));
    local_io_stall_stats.total_stop +=
        get_prop_value_as_ulong(props, WriteStallStatsMapKeys::TotalStops());
    local_io_stall_stats.total_slowdown +=
        get_prop_value_as_ulong(props, WriteStallStatsMapKeys::TotalDelays());
  }
  io_stall_stats = local_io_stall_stats;
}

static SHOW_VAR rocksdb_stall_status_variables[] = {
    DEF_STATUS_VAR_FUNC("l0_file_count_limit_slowdowns",
                        &io_stall_stats.level0_slowdown, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("locked_l0_file_count_limit_slowdowns",
                        &io_stall_stats.level0_slowdown_with_compaction,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("l0_file_count_limit_stops",
                        &io_stall_stats.level0_numfiles, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("locked_l0_file_count_limit_stops",
                        &io_stall_stats.level0_numfiles_with_compaction,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("pending_compaction_limit_stops",
                        &io_stall_stats.stop_for_pending_compaction_bytes,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("pending_compaction_limit_slowdowns",
                        &io_stall_stats.slowdown_for_pending_compaction_bytes,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("memtable_limit_stops",
                        &io_stall_stats.memtable_compaction, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("memtable_limit_slowdowns",
                        &io_stall_stats.memtable_slowdown, SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("total_stops", &io_stall_stats.total_stop,
                        SHOW_LONGLONG),
    DEF_STATUS_VAR_FUNC("total_slowdowns", &io_stall_stats.total_slowdown,
                        SHOW_LONGLONG),
    // end of the array marker
    {NullS, NullS, SHOW_LONG, SHOW_SCOPE_GLOBAL}};

static void show_rocksdb_stall_vars(THD *thd, SHOW_VAR *var, char *buff) {
  update_rocksdb_stall_status();
  var->type = SHOW_ARRAY;
  var->value = reinterpret_cast<char *>(&rocksdb_stall_status_variables);
}

static SHOW_VAR rocksdb_status_vars[] = {
    DEF_STATUS_VAR(block_cache_miss),
    DEF_STATUS_VAR(block_cache_hit),
    DEF_STATUS_VAR(block_cache_add),
    DEF_STATUS_VAR(block_cache_add_failures),
    DEF_STATUS_VAR(block_cache_index_miss),
    DEF_STATUS_VAR(block_cache_index_hit),
    DEF_STATUS_VAR(block_cache_index_add),
    DEF_STATUS_VAR(block_cache_index_bytes_insert),
    DEF_STATUS_VAR(block_cache_filter_miss),
    DEF_STATUS_VAR(block_cache_filter_hit),
    DEF_STATUS_VAR(block_cache_filter_add),
    DEF_STATUS_VAR(block_cache_filter_bytes_insert),
    DEF_STATUS_VAR(block_cache_bytes_read),
    DEF_STATUS_VAR(block_cache_bytes_write),
    DEF_STATUS_VAR(block_cache_data_bytes_insert),
    DEF_STATUS_VAR(block_cache_data_miss),
    DEF_STATUS_VAR(block_cache_data_hit),
    DEF_STATUS_VAR(block_cache_data_add),
    DEF_STATUS_VAR(bloom_filter_useful),
    DEF_STATUS_VAR(bloom_filter_full_positive),
    DEF_STATUS_VAR(bloom_filter_full_true_positive),
    DEF_STATUS_VAR(memtable_hit),
    DEF_STATUS_VAR(memtable_miss),
    DEF_STATUS_VAR(get_hit_l0),
    DEF_STATUS_VAR(get_hit_l1),
    DEF_STATUS_VAR(get_hit_l2_and_up),
    DEF_STATUS_VAR(compaction_key_drop_new),
    DEF_STATUS_VAR(compaction_key_drop_obsolete),
    DEF_STATUS_VAR(compaction_key_drop_user),
    DEF_STATUS_VAR(number_keys_written),
    DEF_STATUS_VAR(number_keys_read),
    DEF_STATUS_VAR(number_keys_updated),
    DEF_STATUS_VAR(bytes_written),
    DEF_STATUS_VAR(bytes_read),
    DEF_STATUS_VAR(number_db_seek),
    DEF_STATUS_VAR(number_db_seek_found),
    DEF_STATUS_VAR(number_db_next),
    DEF_STATUS_VAR(number_db_next_found),
    DEF_STATUS_VAR(number_db_prev),
    DEF_STATUS_VAR(number_db_prev_found),
    DEF_STATUS_VAR(iter_bytes_read),
    DEF_STATUS_VAR(no_file_opens),
    DEF_STATUS_VAR(no_file_errors),
    DEF_STATUS_VAR(stall_micros),
    DEF_STATUS_VAR(number_multiget_get),
    DEF_STATUS_VAR(number_multiget_keys_read),
    DEF_STATUS_VAR(number_multiget_bytes_read),
    DEF_STATUS_VAR(number_merge_failures),
    DEF_STATUS_VAR(bloom_filter_prefix_checked),
    DEF_STATUS_VAR(bloom_filter_prefix_useful),
    DEF_STATUS_VAR(last_level_seek_filtered),
    DEF_STATUS_VAR(last_level_seek_filter_match),
    DEF_STATUS_VAR(last_level_seek_data),
    DEF_STATUS_VAR(last_level_seek_data_useful_no_filter),
    DEF_STATUS_VAR(last_level_seek_data_useful_filter_match),
    DEF_STATUS_VAR(non_last_level_seek_filtered),
    DEF_STATUS_VAR(non_last_level_seek_filter_match),
    DEF_STATUS_VAR(non_last_level_seek_data),
    DEF_STATUS_VAR(non_last_level_seek_data_useful_no_filter),
    DEF_STATUS_VAR(non_last_level_seek_data_useful_filter_match),
    DEF_STATUS_VAR(number_reseeks_iteration),
    DEF_STATUS_VAR(get_updates_since_calls),
    DEF_STATUS_VAR(wal_synced),
    DEF_STATUS_VAR(wal_bytes),
    DEF_STATUS_VAR(write_self),
    DEF_STATUS_VAR(write_other),
    DEF_STATUS_VAR(write_wal),
    DEF_STATUS_VAR(flush_write_bytes),
    DEF_STATUS_VAR(compact_read_bytes),
    DEF_STATUS_VAR(compact_write_bytes),
    DEF_STATUS_VAR(number_superversion_acquires),
    DEF_STATUS_VAR(number_superversion_releases),
    DEF_STATUS_VAR(number_superversion_cleanups),
    DEF_STATUS_VAR_PTR("row_lock_deadlocks", &rocksdb_row_lock_deadlocks,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("row_lock_wait_timeouts",
                       &rocksdb_row_lock_wait_timeouts, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("snapshot_conflict_errors",
                       &rocksdb_snapshot_conflict_errors, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("bulk_load_ingest_retried",
                       &rocksdb_bulk_load_ingest_retried, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("bulk_load_ingest_retry_exhausted",
                       &rocksdb_bulk_load_ingest_retry_exhausted,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("wal_group_syncs", &rocksdb_wal_group_syncs,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("manual_compactions_processed",
                       &rocksdb_manual_compactions_processed, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("manual_compactions_cancelled",
                       &rocksdb_manual_compactions_cancelled, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("manual_compactions_running",
                       &rocksdb_manual_compactions_running, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("manual_compactions_pending",
                       &rocksdb_manual_compactions_pending, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("number_sst_entry_put", &rocksdb_num_sst_entry_put,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("number_sst_entry_delete", &rocksdb_num_sst_entry_delete,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("number_sst_entry_singledelete",
                       &rocksdb_num_sst_entry_singledelete, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("number_sst_entry_merge", &rocksdb_num_sst_entry_merge,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("number_sst_entry_other", &rocksdb_num_sst_entry_other,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("additional_compaction_triggers",
                       &rocksdb_additional_compaction_triggers, SHOW_LONGLONG),
#ifndef NDEBUG
    DEF_STATUS_VAR_PTR("num_get_for_update_calls",
                       &rocksdb_num_get_for_update_calls, SHOW_LONGLONG),
#endif
    DEF_STATUS_VAR_PTR("partial_index_groups_sorted",
                       &rocksdb_partial_index_groups_sorted, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("partial_index_groups_materialized",
                       &rocksdb_partial_index_groups_materialized,
                       SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("partial_index_rows_sorted",
                       &rocksdb_partial_index_rows_sorted, SHOW_LONGLONG),
    DEF_STATUS_VAR_PTR("partial_index_rows_materialized",
                       &rocksdb_partial_index_rows_materialized, SHOW_LONGLONG),

    // the variables generated by SHOW_FUNC are sorted only by prefix (first
    // arg in the tuple below), so make sure it is unique to make sorting
    // deterministic as quick sort is not stable
    {"rocksdb", reinterpret_cast<char *>(&show_myrocks_vars), SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"rocksdb_stall", reinterpret_cast<char *>(&show_rocksdb_stall_vars),
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {NullS, NullS, SHOW_LONG, SHOW_SCOPE_GLOBAL}};

/*
  Background thread's main logic
*/

void Rdb_background_thread::run() {
  // How many seconds to wait till flushing the WAL next time.
  const int WAKE_UP_INTERVAL = 1;

  timespec ts_next_sync;
  clock_gettime(CLOCK_REALTIME, &ts_next_sync);
  ts_next_sync.tv_sec += WAKE_UP_INTERVAL;

  for (;;) {
    // Wait until the next timeout or until we receive a signal to stop the
    // thread. Request to stop the thread should only be triggered when the
    // storage engine is being unloaded.
    RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
    const auto ret MY_ATTRIBUTE((__unused__)) =
        mysql_cond_timedwait(&m_signal_cond, &m_signal_mutex, &ts_next_sync);

    // Check that we receive only the expected error codes.
    assert(ret == 0 || ret == ETIMEDOUT);
    const std::atomic<THD::killed_state> local_killed(m_killed.load());
    const bool local_save_stats = m_save_stats;
    reset();
    RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);

    if (local_killed) {
      // If we're here then that's because condition variable was signaled by
      // another thread and we're shutting down. Break out the loop to make
      // sure that shutdown thread can proceed.
      break;
    }

    // This path should be taken only when the timer expired.
    assert(ret == ETIMEDOUT);

    if (local_save_stats) {
      ddl_manager.persist_stats();
    }

    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    // Flush the WAL. Sync it for both background and never modes to copy
    // InnoDB's behavior. For mode never, the wal file isn't even written,
    // whereas background writes to the wal file, but issues the syncs in a
    // background thread.
    if (rdb && (rocksdb_flush_log_at_trx_commit != FLUSH_LOG_SYNC) &&
        !rocksdb_db_options->allow_mmap_writes &&
        !DBUG_EVALUATE_IF("rocksdb_skip_background_wal_sync", true, false)) {
      bool sync = rdb_sync_wal_supported();
      const rocksdb::Status s = rdb->FlushWAL(sync);
      if (!s.ok()) {
        rdb_handle_io_error(s, RDB_IO_ERROR_BG_THREAD);
      }
    }

    // Recalculate statistics for indexes only if
    // rocksdb_table_stats_use_table_scan is disabled.
    //  Otherwise, Rdb_index_stats_thread will do the work
    if (!rocksdb_table_stats_use_table_scan && rocksdb_stats_recalc_rate) {
      std::vector<std::string> to_recalc;
      if (rdb_tables_to_recalc.empty()) {
        struct Rdb_index_collector : public Rdb_tables_scanner {
          int add_table(Rdb_tbl_def *tdef) override {
            rdb_tables_to_recalc.push_back(tdef->full_tablename());
            return HA_EXIT_SUCCESS;
          }
        } collector;
        ddl_manager.scan_for_tables(&collector);
      }

      while (to_recalc.size() < rocksdb_stats_recalc_rate &&
             !rdb_tables_to_recalc.empty()) {
        to_recalc.push_back(rdb_tables_to_recalc.back());
        rdb_tables_to_recalc.pop_back();
      }

      for (const auto &tbl_name : to_recalc) {
        calculate_stats_for_table(tbl_name, SCAN_TYPE_NONE);
      }
    }

    // Set the next timestamp for mysql_cond_timedwait() (which ends up calling
    // pthread_cond_timedwait()) to wait on.
    ts_next_sync.tv_sec = ts.tv_sec + WAKE_UP_INTERVAL;
  }

  // save remaining stats which might've left unsaved
  ddl_manager.persist_stats();
}

void Rdb_index_stats_thread::run() {
  const int WAKE_UP_INTERVAL = 1;
#ifdef TARGET_OS_LINUX
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  m_tid_set = true;
  m_tid = syscall(SYS_gettid);
  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
#endif

  renice(rocksdb_table_stats_background_thread_nice_value);
  for (;;) {
    RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
    if (m_killed) {
      RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
      break;
    }

    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    // Wait for 24 hours if the table scan based index calculation
    // is off. When the switch is turned on and any request is added
    // to the recalc queue, this thread will be signaled.
    ts.tv_sec +=
        (rocksdb_table_stats_use_table_scan) ? WAKE_UP_INTERVAL : 24 * 60 * 60;

    const auto ret MY_ATTRIBUTE((__unused__)) =
        mysql_cond_timedwait(&m_signal_cond, &m_signal_mutex, &ts);

    if (m_killed) {
      RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
      break;
    }

    // Make sure, no program error is returned
    assert(ret == 0 || ret == ETIMEDOUT);
    RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);

    for (;;) {
      if (!rocksdb_table_stats_use_table_scan) {
        // Clear the recalc queue
        clear_all_index_stats_requests();
        break;
      }

      std::string tbl_name;
      if (!get_index_stats_request(&tbl_name)) {
        // No request in the recalc queue
        break;
      }

      Rdb_table_stats tbl_stats;
      if (ddl_manager.find_table_stats(tbl_name, &tbl_stats) !=
          HA_EXIT_SUCCESS) {
        // The table has been dropped. Skip this table.
        continue;
      }

      clock_gettime(CLOCK_REALTIME, &ts);
      if (difftime(ts.tv_sec, tbl_stats.m_last_recalc) <
          RDB_MIN_RECALC_INTERVAL) {
        /* Stats were (re)calculated not long ago. To avoid
        too frequent stats updates we put back the table on
        the recalc queue and do nothing. */

        add_index_stats_request(tbl_name);
        break;
      }

      DBUG_EXECUTE_IF("rocksdb_is_bg_thread", {
        if (tbl_name == "test.t") {
          THD *thd = new THD();
          thd->thread_stack = reinterpret_cast<char *>(&thd);
          thd->store_globals();

          static constexpr char act[] =
              "now wait_for ready_to_calculate_index_stats";
          assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

          thd->restore_globals();
          delete thd;
        }
      });

      int err =
          calculate_stats_for_table(tbl_name, SCAN_TYPE_FULL_TABLE, &m_killed);

      if (err != HA_EXIT_SUCCESS) {
        global_stats.table_index_stats_result[TABLE_INDEX_STATS_FAILURE].inc();
        break;
      }

      global_stats.table_index_stats_result[TABLE_INDEX_STATS_SUCCESS].inc();

      DBUG_EXECUTE_IF("rocksdb_is_bg_thread", {
        if (tbl_name == "test.t") {
          THD *thd = new THD();
          thd->thread_stack = reinterpret_cast<char *>(&thd);
          thd->store_globals();

          static constexpr char act[] =
              "now signal index_stats_calculation_done";
          assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));

          thd->restore_globals();
          delete thd;
        }
      });
    }
  }

  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  m_tid_set = false;
  m_tid = 0;
  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
}

bool Rdb_index_stats_thread::get_index_stats_request(std::string *tbl_name) {
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  if (m_requests.empty()) {
    RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
    return false;
  }

  *tbl_name = m_requests[0];
  m_requests.pop_front();

  auto count = m_tbl_names.erase(*tbl_name);
  if (count != 1) {
    assert(0);
  }

  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
  return true;
}

void Rdb_index_stats_thread::add_index_stats_request(
    const std::string &tbl_name) {
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);

  /* Quit if already in the queue */
  auto ret = m_tbl_names.insert(tbl_name);
  if (!ret.second) {
    RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
    return;
  }

  m_requests.push_back(*ret.first);
  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
  signal();
}

void Rdb_index_stats_thread::clear_all_index_stats_requests() {
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  m_requests.clear();
  m_tbl_names.clear();
  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
}

int Rdb_index_stats_thread::renice(int nice_val) {
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  if (!m_tid_set) {
    RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
    return HA_EXIT_FAILURE;
  }

#ifndef _WIN32
#ifdef __linux__
  int ret = setpriority(PRIO_PROCESS, m_tid, nice_val);
#elif defined(__APPLE__)
  int ret = setpriority(PRIO_DARWIN_THREAD, 0, nice_val);
#endif
  if (ret != 0) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Set index stats thread priority failed due to %s",
                    strerror(errno));
    RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
    return HA_EXIT_FAILURE;
  }
#endif  // ! _WIN32

  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);
  return HA_EXIT_SUCCESS;
}

size_t Rdb_index_stats_thread::get_request_queue_size() {
  size_t len = 0;
  RDB_MUTEX_LOCK_CHECK(m_is_mutex);
  len = m_requests.size();
  RDB_MUTEX_UNLOCK_CHECK(m_is_mutex);

  return len;
}

/*
  A background thread to handle manual compactions,
  except for dropping indexes/tables. Every second, it checks
  pending manual compactions, and it calls CompactRange if there is.
*/
void Rdb_manual_compaction_thread::run() {
  RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
  for (;;) {
    if (m_killed) {
      break;
    }
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 1;

    const auto ret MY_ATTRIBUTE((__unused__)) =
        mysql_cond_timedwait(&m_signal_cond, &m_signal_mutex, &ts);
    if (m_killed) {
      break;
    }
    // make sure, no program error is returned
    assert(ret == 0 || ret == ETIMEDOUT);
    RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);

    RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
    // Grab the first PENDING state item and proceed, if not empty.
    if (m_requests.empty()) {
      RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
      RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
      continue;
    }
    auto it = m_requests.begin();
    auto pending_it = m_requests.end();
    // Remove all items with client_done. client_done means
    // caller no longer uses the mcr object so it is safe to erase.
    // Pick first PENDING state item
    it = m_requests.begin();
    while (it != m_requests.end()) {
      if (it->second.client_done) {
        // If state is PENDING, decrement counter
        if (it->second.state == Manual_compaction_request::PENDING) {
          rocksdb_manual_compactions_pending--;
        }
        m_requests.erase(it++);
      } else if (it->second.state == Manual_compaction_request::PENDING &&
                 pending_it == m_requests.end()) {
        // found
        pending_it = it;
        it++;
      } else {
        it++;
      }
    }
    if (pending_it == m_requests.end()) {
      RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
      RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
      continue;
    }

    Manual_compaction_request &mcr = pending_it->second;
    assert(mcr.cf);
    assert(mcr.state == Manual_compaction_request::PENDING);
    mcr.state = Manual_compaction_request::RUNNING;
    rocksdb_manual_compactions_running++;
    rocksdb_manual_compactions_pending--;
    RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);

    assert(mcr.state == Manual_compaction_request::RUNNING);
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "Manual Compaction id %d cf %s started.", mcr.mc_id,
                    mcr.cf->GetName().c_str());
    if (rocksdb_debug_manual_compaction_delay > 0) {
      // In Facebook MySQL 5.6.35, my_sleep breaks the sleep when the server
      // gets a shutdown signal and this code depended on that behavior.
      // In 5.7, for whatever reason, this is not the case.  my_sleep will
      // continue to sleep until the sleep time has elapsed.  For the purpose
      // of this variable and the accompanying test case, we need to break this
      // down into a loop that sleeps and checks to see if the thread was
      // signalled with the stop flag.  It is ugly, but without having DBUG_SYNC
      // available in background threads, it is good enough for the test.
      for (uint32_t sleeps = 0; sleeps < rocksdb_debug_manual_compaction_delay;
           sleeps++) {
        RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
        const bool local_stop = m_killed;
        RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
        if (local_stop) break;
        my_sleep(1000000);
      }
    }

    DBUG_EXECUTE_IF("rocksdb_manual_compaction", {
      THD *thd = new THD();
      thd->thread_stack = reinterpret_cast<char *>(&(thd));
      thd->store_globals();
      static constexpr char act[] =
          "now signal ready_to_mark_cf_dropped_in_manual_compaction wait_for "
          "mark_cf_dropped_done_in_manual_compaction";
      assert(!debug_sync_set_action(thd, STRING_WITH_LEN(act)));
      thd->restore_globals();
      delete thd;
    });

    // CompactRange may take a very long time. On clean shutdown,
    // it is cancelled by CancelAllBackgroundWork, then status is
    // set to shutdownInProgress.
    const rocksdb::Status s =
        rdb->CompactRange(mcr.option, mcr.cf.get(), mcr.start, mcr.limit);

    rocksdb_manual_compactions_running--;
    if (s.ok()) {
      rocksdb_manual_compactions_processed++;
      LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                      "Manual Compaction id %d cf %s ended.", mcr.mc_id,
                      mcr.cf->GetName().c_str());
      set_state(&mcr, Manual_compaction_request::SUCCESS);
    } else {
      if (!cf_manager.get_cf(mcr.cf->GetID())) {
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "cf %s has been dropped", mcr.cf->GetName().c_str());
        set_state(&mcr, Manual_compaction_request::SUCCESS);
      } else if (s.IsIncomplete()) {
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "Manual Compaction id %d cf %s cancelled. (%d:%d, %s)",
                        mcr.mc_id, mcr.cf->GetName().c_str(), s.code(),
                        s.subcode(), s.getState());
        // Cancelled
        set_state(&mcr, Manual_compaction_request::CANCEL);
        rocksdb_manual_compactions_cancelled++;
      } else {
        LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                        "Manual Compaction id %d cf %s aborted. (%d:%d, %s)",
                        mcr.mc_id, mcr.cf->GetName().c_str(), s.code(),
                        s.subcode(), s.getState());
        set_state(&mcr, Manual_compaction_request::FAILURE);
        if (!s.IsShutdownInProgress()) {
          rdb_handle_io_error(s, RDB_IO_ERROR_BG_THREAD);
        } else {
          assert(m_requests.size() == 1);
        }
      }
    }
    RDB_MUTEX_LOCK_CHECK(m_signal_mutex);
  }
  clear_all_manual_compaction_requests();
  assert(m_requests.empty());
  RDB_MUTEX_UNLOCK_CHECK(m_signal_mutex);
}

void Rdb_manual_compaction_thread::clear_all_manual_compaction_requests() {
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  assert(rocksdb_manual_compactions_pending == 0);
  m_requests.clear();
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
}

void Rdb_manual_compaction_thread::
    cancel_all_pending_manual_compaction_requests() {
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  auto it = m_requests.begin();
  while (it != m_requests.end()) {
    Manual_compaction_request &mcr = it->second;
    if (mcr.state == Manual_compaction_request::PENDING) {
      mcr.state = Manual_compaction_request::CANCEL;
      rocksdb_manual_compactions_cancelled++;
      rocksdb_manual_compactions_pending--;
    }
    it++;
  }
  assert(rocksdb_manual_compactions_pending == 0);
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
}

/**
 *  Requesting to cancel a Manual Compaction job with mc_id.
 *  Only PENDING or RUNNING states need cancellation.
 *  This function may take a while if state is RUNNING.
 *  Returning true if hitting timeout and state is RUNNING.
 */
bool Rdb_manual_compaction_thread::cancel_manual_compaction_request(
    const int mc_id, const int timeout_100ms) {
  Manual_compaction_request::mc_state state =
      Manual_compaction_request::PENDING;

  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  auto it = m_requests.find(mc_id);
  if (it != m_requests.end()) {
    Manual_compaction_request &mcr = it->second;
    if (mcr.state == Manual_compaction_request::PENDING) {
      mcr.state = Manual_compaction_request::CANCEL;
      rocksdb_manual_compactions_cancelled++;
      rocksdb_manual_compactions_pending--;
      RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
      return false;
    } else if (mcr.state == Manual_compaction_request::RUNNING) {
      // explicitly requesting to cancel compaction (cancellation happens in
      // background may take time)
      mcr.option.canceled->store(true, std::memory_order_release);
      state = mcr.state;
    }
  }
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);

  // Waiting to get manual compaction to get cancelled.
  // Even if returning timeouts to clients, manual compaction
  // is still running so further compactions can remain
  // in pending state until the compaction completes cancellation.
  uint64_t retry = timeout_100ms;
  while (retry > 0 && state == Manual_compaction_request::RUNNING) {
    my_sleep(100000);
    retry--;
    state = manual_compaction_state(mc_id);
  }

  return retry <= 0 && state == Manual_compaction_request::RUNNING;
}

/**
 * This function is for clients to request for Manual Compaction.
 * This function adds mcr (Manual Compaction Request) in a queue
 * as PENDING state then returns. Worker Thread then later picks it up
 * and processes compaction.
 * Clients should call set_client_done() when the clients are done with
 * the status of the requests.
 */
int Rdb_manual_compaction_thread::request_manual_compaction(
    std::shared_ptr<rocksdb::ColumnFamilyHandle> cf, rocksdb::Slice *start,
    rocksdb::Slice *limit, const uint manual_compaction_threads,
    const rocksdb::BottommostLevelCompaction bottommost_level_compaction) {
  int mc_id = -1;
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  if (m_requests.size() >= rocksdb_max_manual_compactions) {
    RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
    return mc_id;
  }
  Manual_compaction_request mcr;
  mc_id = mcr.mc_id = ++m_latest_mc_id;
  mcr.state = Manual_compaction_request::PENDING;
  mcr.cf = cf;
  mcr.start = start;
  mcr.limit = limit;
  mcr.option = getCompactRangeOptions(manual_compaction_threads,
                                      bottommost_level_compaction);
  mcr.canceled =
      std::shared_ptr<std::atomic<bool>>(new std::atomic<bool>(false));
  mcr.option.canceled = mcr.canceled.get();
  mcr.client_done = false;
  rocksdb_manual_compactions_pending++;
  m_requests.insert(std::make_pair(mcr.mc_id, mcr));
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
  return mc_id;
}

Rdb_manual_compaction_thread::Manual_compaction_request::mc_state
Rdb_manual_compaction_thread::manual_compaction_state(const int mc_id) {
  Manual_compaction_request::mc_state state =
      Manual_compaction_request::SUCCESS;
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  auto it = m_requests.find(mc_id);
  if (it != m_requests.end()) {
    state = it->second.state;
  }
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
  return state;
}

void Rdb_manual_compaction_thread::set_state(
    Manual_compaction_request *mcr,
    const Manual_compaction_request::mc_state new_state) {
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  mcr->state = new_state;
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
}

bool Rdb_manual_compaction_thread::set_client_done(const int mc_id) {
  bool rc = false;
  RDB_MUTEX_LOCK_CHECK(m_mc_mutex);
  auto it = m_requests.find(mc_id);
  if (it != m_requests.end()) {
    Manual_compaction_request &mcr = it->second;
    mcr.client_done = true;
    rc = true;
  }
  RDB_MUTEX_UNLOCK_CHECK(m_mc_mutex);
  return rc;
}

/**
 * Locking read + Not Found + Read Committed occurs if we accessed
 * a row by Seek, tried to lock it, failed, released and reacquired the
 * snapshot (because of READ COMMITTED mode) and the row was deleted by
 * someone else in the meantime.
 * If so, we either just skipping the row, or re-creating a snapshot
 * and seek again. In both cases, Read Committed constraint is not broken.
 */
bool ha_rocksdb::should_skip_invalidated_record(const int rc) const {
  if ((m_lock_rows != RDB_LOCK_NONE && rc == HA_ERR_KEY_NOT_FOUND &&
       my_core::thd_tx_isolation(ha_thd()) == ISO_READ_COMMITTED)) {
    return true;
  }
  return false;
}

bool ha_rocksdb::should_skip_locked_record(const int rc) const {
  if (m_locked_row_action == THR_SKIP) {
    /*
      In the spirit of SKIP LOCKED, Deadlock and Busy are also skipped as the
      goal is to skip conflicting rows and only lock the rows that can be
      updated later
     */
    if (rc == HA_ERR_LOCK_WAIT_TIMEOUT || rc == HA_ERR_LOCK_DEADLOCK ||
        HA_ERR_ROCKSDB_STATUS_BUSY) {
      return true;
    }
  }
  return false;
}

/**
 * Indicating snapshot needs to be re-created and retrying seek again,
 * instead of returning errors or empty set. This is normally applicable
 * when hitting kBusy when locking the first row of the transaction,
 * with Repeatable Read isolation level.
 */
bool ha_rocksdb::should_recreate_snapshot(const int rc,
                                          const bool is_new_snapshot) const {
  if (should_skip_invalidated_record(rc) ||
      (rc == HA_ERR_ROCKSDB_STATUS_BUSY && is_new_snapshot)) {
    return true;
  }
  return false;
}

/**
 * If calling put/delete/singledelete without locking the row,
 * it is necessary to pass assume_tracked=false to RocksDB TX API.
 * Read Free Replication and Blind Deletes are the cases when
 * using TX API and skipping row locking.
 */
bool ha_rocksdb::can_assume_tracked(THD *thd) {
  if (use_read_free_rpl() || (THDVAR(thd, blind_delete_primary_key))) {
    return false;
  }
  return true;
}

bool ha_rocksdb::check_bloom_and_set_bounds(
    THD *thd, const Rdb_key_def &kd, const rocksdb::Slice &eq_cond,
    const rocksdb::Slice *const slice, const rocksdb::Slice *const end_slice,
    uchar *const lower_bound, uchar *const upper_bound,
    rocksdb::Slice *lower_bound_slice, rocksdb::Slice *upper_bound_slice,
    bool *check_iterate_bounds, enum ha_rkey_function find_flag) {
  bool can_use_bloom = can_use_bloom_filter(thd, kd, eq_cond);

  if ((rocksdb_debug_skip_bloom_filter_check_on_iterator_bounds ||
       !can_use_bloom) &&
      (THDVAR(thd, enable_iterate_bounds))) {
    setup_iterator_bounds(kd, eq_cond, slice, end_slice, lower_bound,
                          upper_bound, lower_bound_slice, upper_bound_slice,
                          find_flag);
    *check_iterate_bounds = THDVAR(thd, check_iterate_bounds);
  } else {
    // A previous range may have used bounds even though this one uses a
    // prefix bloom filter. Neither the iterator nor our checks may reuse them.
    *check_iterate_bounds = false;
    lower_bound_slice->clear();
    upper_bound_slice->clear();
  }
  return can_use_bloom;
}

/**
  Deciding if it is possible to use bloom filter or not.

  @detail
   Even if bloom filter exists, it is not always possible
   to use bloom filter. If using bloom filter when you shouldn't,
   false negative may happen -- fewer rows than expected may be returned.
   It is users' responsibility to use bloom filter correctly.

   If bloom filter does not exist, return value does not matter because
   RocksDB does not use bloom filter internally.

  @param kd           Index information.
  @param eq_cond      Equal condition part of the key. This always includes
                      system index id (4 bytes).
*/
bool ha_rocksdb::can_use_bloom_filter(THD *thd, const Rdb_key_def &kd,
                                      const rocksdb::Slice &eq_cond) {
  bool can_use = false;

  if (THDVAR(thd, skip_bloom_filter_on_read)) {
    return can_use;
  }

  const rocksdb::SliceTransform *prefix_extractor = kd.get_extractor();
  if (prefix_extractor) {
    /*
      This is an optimized use case for CappedPrefixTransform.
      If eq_cond length >= prefix extractor length and if
      all keys are used for equal lookup, it is
      always possible to use bloom filter.

      Prefix bloom filter can't be used on descending scan with
      prefix lookup (i.e. WHERE id1=1 ORDER BY id2 DESC), because of
      RocksDB's limitation. On ascending (or not sorting) scan,
      keys longer than the capped prefix length will be truncated down
      to the capped length and the resulting key is added to the bloom filter.

      Keys shorter than the capped prefix length will be added to
      the bloom filter. When keys are looked up, key conditionals
      longer than the capped length can be used; key conditionals
      shorter require all parts of the key to be available
      for the short key match.
    */
    if (prefix_extractor->SameResultWhenAppended(eq_cond)) {
      can_use = true;
    } else {
      can_use = false;
    }
  }

  return can_use;
}

/* For modules that need access to the global data structures */
rocksdb::TransactionDB *rdb_get_rocksdb_db() { return rdb; }

Rdb_cf_manager &rdb_get_cf_manager() { return cf_manager; }

const rocksdb::BlockBasedTableOptions &rdb_get_table_options() {
  return *rocksdb_tbl_options;
}

bool rdb_is_table_scan_index_stats_calculation_enabled() {
  return rocksdb_table_stats_use_table_scan;
}
bool rdb_is_ttl_enabled() { return rocksdb_enable_ttl; }
static bool rdb_is_ttl_read_filtering_enabled() {
  return rocksdb_enable_ttl_read_filtering;
}
#if !defined(NDEBUG)
int rdb_dbug_set_ttl_rec_ts() { return rocksdb_debug_ttl_rec_ts; }
int rdb_dbug_set_ttl_snapshot_ts() { return rocksdb_debug_ttl_snapshot_ts; }
static int rdb_dbug_set_ttl_read_filter_ts() {
  return rocksdb_debug_ttl_read_filter_ts;
}
bool rdb_dbug_set_ttl_ignore_pk() { return rocksdb_debug_ttl_ignore_pk; }
#endif  // !defined(NDEBUG)

void rdb_update_global_stats(const operation_type &type, uint count,
                             Rdb_tbl_def *td) {
  assert(type < ROWS_MAX);

  if (count == 0) {
    return;
  }

  if (td && td->m_is_mysql_system_table) {
    global_stats.system_rows[type].add(count);
  } else {
    global_stats.rows[type].add(count);
  }
}

int rdb_get_table_perf_counters(const char *const tablename,
                                Rdb_perf_counters *const counters) {
  assert(counters != nullptr);
  assert(tablename != nullptr);

  Rdb_table_handler *table_handler;
  table_handler = rdb_open_tables.get_table_handler(tablename);
  if (table_handler == nullptr) {
    return HA_ERR_ROCKSDB_INVALID_TABLE;
  }

  counters->load(table_handler->m_table_perf_context);

  rdb_open_tables.release_table_handler(table_handler);
  return HA_EXIT_SUCCESS;
}

// In case of core dump generation we want this function NOT to be optimized
// so that we can capture as much data as possible to debug the root cause
// more efficiently.
#if defined(NDEBUG)
#ifdef __clang__
MY_ATTRIBUTE((optnone))
#else
MY_ATTRIBUTE((optimize("O0")))
#endif
#endif
void rdb_handle_io_error(const rocksdb::Status status,
                         const RDB_IO_ERROR_TYPE err_type) {
  if (rocksdb_io_error_action ==
      static_cast<ulong>(io_error_action::IGNORE_ERROR)) {
    rdb_log_status_error(status, "Ignoring I/O errors.");
    return;
  }

  if (status.IsIOError()) {
    switch (err_type) {
      case RDB_IO_ERROR_TX_COMMIT:
      case RDB_IO_ERROR_DICT_COMMIT: {
        rdb_log_status_error(status, "failed to write to WAL");
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "aborting on WAL write error.");
        abort();
        break;
      }
      case RDB_IO_ERROR_BG_THREAD: {
        rdb_log_status_error(status, "BG thread failed to write to RocksDB");
        /* NO_LINT_DEBUG */
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "aborting on BG write error.");
        abort();
        break;
      }
      case RDB_IO_ERROR_GENERAL: {
        rdb_log_status_error(status, "failed on I/O");
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "aborting on I/O error.");
        abort();
        break;
      }
      default:
        assert(0);
        break;
    }
  } else if (status.IsCorruption()) {
    rdb_log_status_error(status, "data corruption detected!");
    rdb_persist_corruption_marker();
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "aborting because of data corruption.");
    abort();
  } else if (!status.ok()) {
    switch (err_type) {
      case RDB_IO_ERROR_TX_COMMIT:
      case RDB_IO_ERROR_DICT_COMMIT: {
        rdb_log_status_error(status, "Failed to write to WAL (non kIOError)");
        LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                        "aborting on WAL write error.");
        abort();
        break;
      }
      default:
        rdb_log_status_error(status, "Failed to read/write in RocksDB");
        break;
    }
  }
}

#ifndef NDEBUG
/*
  Test infrastructure for crash-point enumeration: decide whether the
  durable write at site is the one that the session asked to be the last
  one. Only calls made by a thread with a THD are counted, so background
  threads are never affected and a test drives the counter
  deterministically from its own session. The call that brings the
  counter to zero logs a deterministic line; RDB_CRASH_POINT then aborts
  the server before the write is executed.
*/
static thread_local std::string rdb_crash_detail_text;

Rdb_crash_detail::Rdb_crash_detail(const std::string &detail) {
  rdb_crash_detail_text = detail;
}

Rdb_crash_detail::~Rdb_crash_detail() { rdb_crash_detail_text.clear(); }

bool rdb_crash_point(const char *site) {
  THD *const thd = current_thd;
  if (thd == nullptr) return false;
  auto &nth = THDVAR(thd, debug_crash_on_nth_durable_write);
  if (nth == 0) return false;
  if (--nth != 0) return false;

  LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                  "MyRocks: crash-point hook fired at %s%s%s%s (nth durable "
                  "write counter reached 0)",
                  site, rdb_crash_detail_text.empty() ? "" : " [",
                  rdb_crash_detail_text.c_str(),
                  rdb_crash_detail_text.empty() ? "" : "]");
  if (rdb_unsynced_loss_fs) {
    // Power loss: also forget files whose directory entries were not
    // synced, then die at once. Unsynced appends are lost with the process
    // memory. SIGKILL rather than abort(): the fatal signal handler runs
    // long enough for background threads to sync more data meanwhile.
    const rocksdb::IOStatus s =
        rdb_unsynced_loss_fs->DeleteFilesCreatedAfterLastDirSync(
            rocksdb::IOOptions(), nullptr);
    LogPluginErrMsg(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
                    "MyRocks: test: unsynced data dropped (%s)",
                    s.ToString().c_str());
    kill(getpid(), SIGKILL);
  }
  return true;
}
#endif  // !NDEBUG

Rdb_dict_manager_selector *rdb_get_dict_manager(void) { return &dict_manager; }

Rdb_ddl_manager *rdb_get_ddl_manager(void) { return &ddl_manager; }

Rdb_hton_init_state *rdb_get_hton_init_state(void) { return &hton_init_state; }

static void rocksdb_set_compaction_options(
    my_core::THD *const thd MY_ATTRIBUTE((__unused__)),
    my_core::SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *const var_ptr,
    const void *const save) {
  if (var_ptr && save) {
    *(uint64_t *)var_ptr = *(const uint64_t *)save;
  }
  const Rdb_compact_params params = {
      rocksdb_compaction_sequential_deletes,
      rocksdb_compaction_sequential_deletes_window,
      static_cast<uint64_t>(rocksdb_compaction_sequential_deletes_file_size)};
  if (properties_collector_factory) {
    properties_collector_factory->SetCompactionParams(params);
  }
}

static void rocksdb_set_table_stats_sampling_pct(
    my_core::THD *const thd MY_ATTRIBUTE((__unused__)),
    my_core::SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  const uint32_t new_val = *static_cast<const uint32_t *>(save);

  if (new_val != rocksdb_table_stats_sampling_pct) {
    rocksdb_table_stats_sampling_pct = new_val;

    if (properties_collector_factory) {
      properties_collector_factory->SetTableStatsSamplingPct(
          rocksdb_table_stats_sampling_pct);
    }
  }
}

static void rocksdb_update_table_stats_use_table_scan(
    THD *const /* thd */, struct SYS_VAR *const /* var */, void *const var_ptr,
    const void *const save) {
  bool old_val = *static_cast<const bool *>(var_ptr);
  bool new_val = *static_cast<const bool *>(save);

  if (old_val == new_val) {
    return;
  }

  if (new_val) {
    struct Rdb_table_collector : public Rdb_tables_scanner {
      int add_table(Rdb_tbl_def *tdef) override {
        assert(tdef->m_key_count > 0);
        tdef->m_tbl_stats.set(tdef->m_key_count > 0
                                  ? tdef->m_key_descr_arr[0]->m_stats.m_rows
                                  : 0,
                              0, 0);
        return HA_EXIT_SUCCESS;
      }
    } collector;
    ddl_manager.scan_for_tables(&collector);

    // We do not add all tables to the index stats recalculation queue
    // to avoid index stats calculation workload spike.
  } else {
    rdb_is_thread.clear_all_index_stats_requests();
  }

  *static_cast<bool *>(var_ptr) = *static_cast<const bool *>(save);
}

static int rocksdb_index_stats_thread_renice(
    THD *const /* thd */, struct SYS_VAR *const /* var */, void *const save,
    struct st_mysql_value *const value) {
#ifndef __APPLE__
  long long nice_val;
  /* value is NULL */
  if (value->val_int(value, &nice_val)) {
    return HA_EXIT_FAILURE;
  }

  if (rdb_is_thread.renice(nice_val) != HA_EXIT_SUCCESS) {
    return HA_EXIT_FAILURE;
  }

  *static_cast<int32_t *>(save) = static_cast<int32_t>(nice_val);
  return HA_EXIT_SUCCESS;
#else   // ! __APPLE__
  (void)save;
  (void)value;
  assert(0);
  return HA_EXIT_SUCCESS;
#endif  // ! __APPLE__
}

/*
  This function allows setting the rate limiter's bytes per second value
  but only if the rate limiter is turned on which has to be done at startup.
  If the rate is already 0 (turned off) or we are changing it to 0 (trying
  to turn it off) this function will push a warning to the client and do
  nothing.
  This is similar to the code in innodb_doublewrite_update (found in
  storage/innobase/handler/ha_innodb.cc).
*/
static void rocksdb_set_rate_limiter_bytes_per_sec(
    my_core::THD *const thd,
    my_core::SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  const uint64_t new_val = *static_cast<const uint64_t *>(save);
  if (new_val == 0 || rocksdb_rate_limiter_bytes_per_sec == 0) {
    /*
      If a rate_limiter was not enabled at startup we can't change it nor
      can we disable it if one was created at startup
    */
    push_warning_printf(thd, Sql_condition::SL_WARNING, ER_WRONG_ARGUMENTS,
                        "RocksDB: rocksdb_rate_limiter_bytes_per_sec cannot "
                        "be dynamically changed to or from 0.  Do a clean "
                        "shutdown if you want to change it from or to 0.");
  } else if (new_val != rocksdb_rate_limiter_bytes_per_sec) {
    /* Apply the new value to the rate limiter and store it locally */
    assert(rocksdb_rate_limiter != nullptr);
    rocksdb_rate_limiter_bytes_per_sec = new_val;
    rocksdb_rate_limiter->SetBytesPerSecond(new_val);
  }
}

static void rocksdb_set_sst_mgr_rate_bytes_per_sec(
    my_core::THD *const thd,
    my_core::SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  const uint64_t new_val = *static_cast<const uint64_t *>(save);

  if (new_val != rocksdb_sst_mgr_rate_bytes_per_sec) {
    rocksdb_sst_mgr_rate_bytes_per_sec = new_val;

    rocksdb_db_options->sst_file_manager->SetDeleteRateBytesPerSecond(
        rocksdb_sst_mgr_rate_bytes_per_sec);
  }
}

static void rocksdb_set_max_trash_db_ratio_pct(
    my_core::THD *const thd MY_ATTRIBUTE((unused)),
    my_core::SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  const uint64_t new_val = *static_cast<const uint64_t *>(save);

  if (new_val != rocksdb_max_trash_db_ratio_pct) {
    rocksdb_max_trash_db_ratio_pct = new_val;

    rocksdb_db_options->sst_file_manager->SetMaxTrashDBRatio(
        (double)rocksdb_max_trash_db_ratio_pct / 100);
  }
}

static void rocksdb_set_delayed_write_rate(THD *thd, struct SYS_VAR *var,
                                           void *var_ptr, const void *save) {
  const uint64_t new_val = *static_cast<const uint64_t *>(save);
  if (rocksdb_db_options->delayed_write_rate != new_val) {
    rocksdb_db_options->delayed_write_rate = new_val;
    rocksdb::Status s =
        rdb->SetDBOptions({{"delayed_write_rate", std::to_string(new_val)}});

    if (!s.ok()) {
      LogPluginErrMsg(
          WARNING_LEVEL, ER_LOG_PRINTF_MSG,
          "failed to update delayed_write_rate. status code = %d, status = %s",
          s.code(), s.ToString().c_str());
    }
  }
}

static void rocksdb_set_max_latest_deadlocks(THD *thd, struct SYS_VAR *var,
                                             void *var_ptr, const void *save) {
  const uint32_t new_val = *static_cast<const uint32_t *>(save);
  if (rocksdb_max_latest_deadlocks != new_val) {
    rocksdb_max_latest_deadlocks = new_val;
    rdb->SetDeadlockInfoBufferSize(rocksdb_max_latest_deadlocks);
  }
}

static int mysql_value_to_bool(struct st_mysql_value *value,
                               bool *return_value) {
  int new_value_type = value->value_type(value);
  if (new_value_type == MYSQL_VALUE_TYPE_STRING) {
    char buf[16];
    int len = sizeof(buf);
    const char *str = value->val_str(value, buf, &len);
    if (str && (my_strcasecmp(system_charset_info, "true", str) == 0 ||
                my_strcasecmp(system_charset_info, "on", str) == 0)) {
      *return_value = true;
    } else if (str && (my_strcasecmp(system_charset_info, "false", str) == 0 ||
                       my_strcasecmp(system_charset_info, "off", str) == 0)) {
      *return_value = false;
    } else {
      return 1;
    }
  } else if (new_value_type == MYSQL_VALUE_TYPE_INT) {
    long long intbuf;
    value->val_int(value, &intbuf);
    if (intbuf > 1) return 1;
    *return_value = intbuf > 0;
  } else {
    return 1;
  }

  return 0;
}

static int rocksdb_validate_flush_log_at_trx_commit(
    THD *const thd,
    struct SYS_VAR *const var, /* in: pointer to system variable */
    void *var_ptr,             /* out: immediate result for update function */
    struct st_mysql_value *const value /* in: incoming value */) {
  long long new_value;

  /* value is NULL */
  if (value->val_int(value, &new_value)) {
    return 1;
  }

  if (rocksdb_db_options->allow_mmap_writes && new_value != FLUSH_LOG_NEVER) {
    return 1;
  }

  bool write_disable_wal = THDVAR(thd, write_disable_wal);
  if (new_value == FLUSH_LOG_SYNC && write_disable_wal) {
    my_error(
        ER_GET_ERRMSG, MYF(0), HA_ERR_ROCKSDB_STATUS_INVALID_ARGUMENT,
        "rocksdb_flush_log_at_trx_commit = 1 and rocksdb_write_disable_wal = ON"
        " are not compatible",
        rocksdb_hton_name);
    return 1;
  }

  *static_cast<uint32_t *>(var_ptr) = static_cast<uint32_t>(new_value);
  return HA_EXIT_SUCCESS;
}

static int rocksdb_check_write_disable_wal(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  bool new_value;
  if (mysql_value_to_bool(value, &new_value) != 0) {
    return 1;
  }

  if (rocksdb_flush_log_at_trx_commit == FLUSH_LOG_SYNC && new_value) {
    my_error(
        ER_GET_ERRMSG, MYF(0), HA_ERR_ROCKSDB_STATUS_INVALID_ARGUMENT,
        "rocksdb_flush_log_at_trx_commit = 1 and rocksdb_write_disable_wal = ON"
        " are not compatible",
        rocksdb_hton_name);
    return 1;
  }

  *static_cast<bool *>(save) = new_value;

  THDVAR(thd, write_disable_wal_save) = false;
  return 0;
}

static int rocksdb_check_bulk_load(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  bool new_value;
  if (mysql_value_to_bool(value, &new_value) != 0) {
    return 1;
  }

  Rdb_transaction *tx = get_tx_from_thd(thd);
  if (tx != nullptr) {
    bool is_critical_error;
    const int rc = tx->finish_bulk_load(&is_critical_error);
    if (rc != 0 && is_critical_error) {
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Error %d finalizing last SST file while setting bulk "
                      "loading variable",
                      rc);
      THDVAR(thd, bulk_load) = 0;
      return 1;
    }
  }

  *static_cast<bool *>(save) = new_value;
  return 0;
}

/** only allow setting the variable when bulk_load is off */
static int rocksdb_check_bulk_load_allow_unsorted(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  bool new_value;
  if (mysql_value_to_bool(value, &new_value) != 0) {
    return 1;
  }

  if (THDVAR(thd, bulk_load)) {
    LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                    "Cannot change this setting while bulk load is enabled");

    return 1;
  }

  *static_cast<bool *>(save) = new_value;
  return 0;
}

static int rocksdb_check_bulk_load_fail_if_not_bottommost_level(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  // reuse the same logic
  return rocksdb_check_bulk_load_allow_unsorted(thd, var, save, value);
}

static int rocksdb_check_bulk_load_use_sst_partitioner(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  // reuse the same logic
  return rocksdb_check_bulk_load_allow_unsorted(thd, var, save, value);
}

static int rocksdb_check_bulk_load_unique_key_check(
    THD *const thd, struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  // reuse the same logic
  return rocksdb_check_bulk_load_allow_unsorted(thd, var, save, value);
}

static void rocksdb_set_max_background_jobs(THD *thd, struct SYS_VAR *const var,
                                            void *const var_ptr,
                                            const void *const save) {
  assert(save != nullptr);
  assert(rocksdb_db_options != nullptr);
  assert(rocksdb_db_options->env != nullptr);

  const int new_val = *static_cast<const int *>(save);

  if (rocksdb_db_options->max_background_jobs != new_val) {
    rocksdb_db_options->max_background_jobs = new_val;
    rocksdb::Status s =
        rdb->SetDBOptions({{"max_background_jobs", std::to_string(new_val)}});

    if (!s.ok()) {
      LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failed to update max_background_jobs. Status code = %d, "
                      "status = %s.",
                      s.code(), s.ToString().c_str());
    }
  }
}

static void rocksdb_set_max_background_compactions(THD *thd,
                                                   struct SYS_VAR *const var,
                                                   void *const var_ptr,
                                                   const void *const save) {
  assert(save != nullptr);
  assert(rocksdb_db_options != nullptr);
  assert(rocksdb_db_options->env != nullptr);

  const int new_val = *static_cast<const int *>(save);

  if (rocksdb_db_options->max_background_compactions != new_val) {
    rocksdb_db_options->max_background_compactions = new_val;
    rocksdb::Status s = rdb->SetDBOptions(
        {{"max_background_compactions", std::to_string(new_val)}});

    if (!s.ok()) {
      /* NO_LINT_DEBUG */
      LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failed to update max_background_compactions. "
                      "Status code = %d, status = %s.",
                      s.code(), s.ToString().c_str());
    }
  }
}

/**
   rocksdb_set_max_bottom_pri_background_compactions_internal() changes
   the number of rocksdb background threads.
   Creating new threads may take up to a few seconds, so instead of
   calling the function at sys_var::update path where global mutex is held,
   doing at sys_var::check path so that other queries are not blocked.
   Same optimization is done for rocksdb_block_cache_size too.
*/
static int rocksdb_validate_max_bottom_pri_background_compactions(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *var_ptr,
    struct st_mysql_value *value) {
  assert(value != nullptr);

  long long new_value_ll;

  /* value is NULL */
  if (value->val_int(value, &new_value_ll)) {
    return HA_EXIT_FAILURE;
  }
  if (new_value_ll < 0 ||
      new_value_ll > ROCKSDB_MAX_BOTTOM_PRI_BACKGROUND_COMPACTIONS) {
    return HA_EXIT_FAILURE;
  }
  const auto new_value = static_cast<int>(new_value_ll);
  RDB_MUTEX_LOCK_CHECK(rdb_bottom_pri_background_compactions_resize_mutex);
  if (rocksdb_max_bottom_pri_background_compactions != new_value) {
    if (new_value == 0) {
      my_error(ER_ERROR_WHEN_EXECUTING_COMMAND, MYF(0), "SET",
               "max_bottom_pri_background_compactions can't be changed to 0 "
               "online.");
      RDB_MUTEX_UNLOCK_CHECK(
          rdb_bottom_pri_background_compactions_resize_mutex);
      return HA_EXIT_FAILURE;
    }
    rocksdb_set_max_bottom_pri_background_compactions_internal(new_value);
  }
  *static_cast<int *>(var_ptr) = new_value;
  RDB_MUTEX_UNLOCK_CHECK(rdb_bottom_pri_background_compactions_resize_mutex);
  return HA_EXIT_SUCCESS;
}

static void rocksdb_set_bytes_per_sync(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  assert(save != nullptr);
  assert(rocksdb_db_options != nullptr);
  assert(rocksdb_db_options->env != nullptr);

  const ulonglong new_val = *static_cast<const ulonglong *>(save);

  if (rocksdb_db_options->bytes_per_sync != new_val) {
    rocksdb_db_options->bytes_per_sync = new_val;
    rocksdb::Status s =
        rdb->SetDBOptions({{"bytes_per_sync", std::to_string(new_val)}});

    if (!s.ok()) {
      LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failed to update max_background_jobs. Status code = %d, "
                      "status = %s.",
                      s.code(), s.ToString().c_str());
    }
  }
}

static void rocksdb_set_wal_bytes_per_sync(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)),
    void *const var_ptr MY_ATTRIBUTE((__unused__)), const void *const save) {
  assert(save != nullptr);
  assert(rocksdb_db_options != nullptr);
  assert(rocksdb_db_options->env != nullptr);

  const ulonglong new_val = *static_cast<const ulonglong *>(save);

  if (rocksdb_db_options->wal_bytes_per_sync != new_val) {
    rocksdb_db_options->wal_bytes_per_sync = new_val;
    rocksdb::Status s =
        rdb->SetDBOptions({{"wal_bytes_per_sync", std::to_string(new_val)}});

    if (!s.ok()) {
      LogPluginErrMsg(WARNING_LEVEL, ER_LOG_PRINTF_MSG,
                      "Failed to update max_background_jobs. Status code = %d, "
                      "status = %s.",
                      s.code(), s.ToString().c_str());
    }
  }
}

/*
  Validating and updating block cache size via sys_var::check path.
  SetCapacity may take seconds when reducing block cache, and
  sys_var::update holds LOCK_global_system_variables mutex, so
  updating block cache size is done at check path instead.
*/
static int rocksdb_validate_set_block_cache_size(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *var_ptr,
    struct st_mysql_value *value) {
  assert(value != nullptr);

  long long new_value;

  /* value is NULL */
  if (value->val_int(value, &new_value)) {
    return HA_EXIT_FAILURE;
  }

  if (new_value < RDB_MIN_BLOCK_CACHE_SIZE ||
      (uint64_t)new_value > (uint64_t)LLONG_MAX) {
    return HA_EXIT_FAILURE;
  }

  RDB_MUTEX_LOCK_CHECK(rdb_block_cache_resize_mutex);
  const rocksdb::BlockBasedTableOptions &table_options =
      rdb_get_table_options();

  if (rocksdb_block_cache_size != new_value && table_options.block_cache) {
    table_options.block_cache->SetCapacity(new_value);
  }
  *static_cast<int64_t *>(var_ptr) = static_cast<int64_t>(new_value);
  RDB_MUTEX_UNLOCK_CHECK(rdb_block_cache_resize_mutex);
  return HA_EXIT_SUCCESS;
}

static int rocksdb_validate_update_cf_options(
    THD *thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *var MY_ATTRIBUTE((__unused__)), void *save,
    struct st_mysql_value *value) {
  // A null buffer makes val_str allocate statement-lifetime storage. The saved
  // value must survive this check callback until the update callback runs.
  int length = 0;
  const char *str = value->val_str(value, nullptr, &length);
  *static_cast<const char **>(save) = str;

  if (str == nullptr) {
    return HA_EXIT_SUCCESS;
  }

  std::stringstream output;
  Rdb_cf_options::Name_to_config_t option_map;

  // Basic sanity checking and parsing the options into a map. If this fails
  // then there's no point to proceed.
  if (!Rdb_cf_options::parse_cf_options(str, option_map, &output)) {
    my_printf_error(ER_WRONG_VALUE_FOR_VAR, "%s", MYF(0), output.str().c_str());
    return HA_EXIT_FAILURE;
  }
  // Loop through option_map and check if all specified CFs exist.
  std::vector<const std::string *> unknown_cfs;
  for (const auto &option : option_map) {
    if (!cf_manager.get_cf(option.first)) {
      unknown_cfs.push_back(&(option.first));
    }
  }

  if (!unknown_cfs.empty()) {
    std::string err(str);
    err.append(" Unknown CF: ");
    bool first = true;
    for (const auto cf : unknown_cfs) {
      if (first)
        first = false;
      else
        err.append(", ");
      err.append(*cf);
    }
    my_error(ER_WRONG_VALUE_FOR_VAR, MYF(0), "rocksdb_update_cf_options",
             err.c_str());
    return HA_EXIT_FAILURE;
  }
  return HA_EXIT_SUCCESS;
}

static void rocksdb_set_update_cf_options(
    THD *const thd MY_ATTRIBUTE((__unused__)),
    struct SYS_VAR *const var MY_ATTRIBUTE((__unused__)), void *const var_ptr,
    const void *const save) {
  const char *const val = *static_cast<const char *const *>(save);

  if (!val) {
    *reinterpret_cast<char **>(var_ptr) = nullptr;
    return;
  }

  assert(val != nullptr);

  // Reset the pointers regardless of how much success we had with updating
  // the CF options. This will results in consistent behavior and avoids
  // dealing with cases when only a subset of CF-s was successfully updated.
  *static_cast<const char **>(var_ptr) =
      *static_cast<const char *const *>(save);

  // Do the real work of applying the changes.
  Rdb_cf_options::Name_to_config_t option_map;

  // This should never fail, because of rocksdb_validate_update_cf_options
  if (!Rdb_cf_options::parse_cf_options(val, option_map)) {
    assert(false);
    return;
  }

  // For each CF we have, see if we need to update any settings.
  for (const auto &cf_name : cf_manager.get_cf_names()) {
    assert(!cf_name.empty());

    auto cfh = cf_manager.get_cf(cf_name);

    if (!cfh) {
      LogPluginErrMsg(
          INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
          "Skip updating options for cf %s because the cf has been dropped.",
          cf_name.c_str());
      continue;
    }

    const auto it = option_map.find(cf_name);
    const auto per_cf_options = (it != option_map.end()) ? it->second : "";

    if (!per_cf_options.empty()) {
      Rdb_cf_options::Name_to_config_t opt_map;
      auto s = rocksdb::StringToMap(per_cf_options, &opt_map);

      if (s != rocksdb::Status::OK()) {
        LogPluginErrMsg(
            WARNING_LEVEL, ER_LOG_PRINTF_MSG,
            "Failed to convert the options for column family '%s' to a map. %s",
            cf_name.c_str(), s.ToString().c_str());
      } else {
        assert(rdb != nullptr);

        // Finally we can apply the options.
        // If cf_manager.drop_cf() has been called at this point, SetOptions()
        // will still succeed. The options data will only be cleared when
        // the CF handle object is destroyed.
        s = rdb->SetOptions(cfh.get(), opt_map);

        if (s != rocksdb::Status::OK()) {
          LogPluginErrMsg(
              WARNING_LEVEL, ER_LOG_PRINTF_MSG,
              "Failed to apply the options for column family '%s'. %s",
              cf_name.c_str(), s.ToString().c_str());
        } else {
          LogPluginErrMsg(
              INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
              "Options for column family '%s' have been successfully updated.",
              cf_name.c_str());

          // Make sure that data is internally consistent as well and update
          // the CF options. This is necessary also to make sure that the CF
          // options will be correctly reflected in the relevant table:
          // ROCKSDB_CF_OPTIONS in INFORMATION_SCHEMA.
          const auto cf_options = rdb->GetOptions(cfh.get());
          std::string updated_options;

          s = rocksdb::GetStringFromColumnFamilyOptions(&updated_options,
                                                        cf_options);

          assert(s == rocksdb::Status::OK());
          assert(!updated_options.empty());

          cf_manager.update_options_map(cf_name, updated_options);
        }
      }
    }
  }

  // Our caller (`plugin_var_memalloc_global_update`) will call `my_free` to
  // free up resources used before.
}

void rdb_queue_save_stats_request() { rdb_bg_thread.request_save_stats(); }

#if defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR
void ha_rocksdb::rpl_before_delete_rows() {
  DBUG_ENTER_FUNC();

  m_rpl_read_free = use_read_free_rpl();
  m_in_rpl_delete_rows = true;

  DBUG_VOID_RETURN;
}

void ha_rocksdb::rpl_after_delete_rows() {
  DBUG_ENTER_FUNC();

  m_in_rpl_delete_rows = false;

  DBUG_VOID_RETURN;
}

void ha_rocksdb::rpl_before_update_rows() {
  DBUG_ENTER_FUNC();

  // An UPDATE keeps the implicit TTL timestamp of the stored row, which the
  // row image does not carry, so the row must be read (PS-11903). Deletes and
  // inserts do not need it.
  m_rpl_read_free = use_read_free_rpl() && !(m_pk_descr->has_ttl() &&
                                             m_pk_descr->m_ttl_column.empty());
  m_in_rpl_update_rows = true;

  DBUG_VOID_RETURN;
}

void ha_rocksdb::rpl_after_update_rows() {
  DBUG_ENTER_FUNC();

  m_in_rpl_update_rows = false;

  DBUG_VOID_RETURN;
}

bool ha_rocksdb::rpl_lookup_rows() { return !use_read_free_rpl(); }

bool ha_rocksdb::is_read_free_rpl_table() const {
  return table->s && m_tbl_def->m_is_read_free_rpl_table;
}

/**
  @brief
  Read Free Replication can be used or not. Returning true means
  Read Free Replication can be used.
*/
bool ha_rocksdb::use_read_free_rpl() const {
  DBUG_ENTER_FUNC();

  // Decide once per rows event: if a SET of the variables changed the answer
  // between the row lookup and the writes, an update could use the key of
  // the previous row.
  if (m_in_rpl_delete_rows || m_in_rpl_update_rows) {
    DBUG_RETURN(m_rpl_read_free);
  }

  if (!ha_thd()->rli_slave || table->triggers ||
      ha_thd()->m_rbr_exec_mode != RBR_EXEC_MODE_STRICT ||
      !is_read_free_rpl_table()) {
    DBUG_RETURN(false);
  }

  switch (rocksdb_read_free_rpl) {
    case read_free_rpl_type::OFF:
      DBUG_RETURN(false);
    case read_free_rpl_type::PK_ONLY:
      DBUG_RETURN(!has_hidden_pk(*table) && table->s->keys == 1);
    case read_free_rpl_type::PK_SK:
      DBUG_RETURN(!has_hidden_pk(*table));
  }

  assert(false);
  DBUG_RETURN(false);
}
#endif  // defined(ROCKSDB_INCLUDE_RFR) && ROCKSDB_INCLUDE_RFR

uchar *blob_buffer::get_blob_buffer(uint current_size) {
  auto output = m_blob_buffer_current;
  m_blob_buffer_current = m_blob_buffer_current + current_size;
  assert((m_blob_buffer_current - m_blob_buffer_start) <=
         m_total_blob_buffer_allocated);
  return output;
}

bool blob_buffer::reset_blob_buffer(uint total_size) {
  if (m_blob_buffer_start == nullptr) {
    m_blob_buffer_start = reinterpret_cast<uchar *>(
        my_malloc(PSI_NOT_INSTRUMENTED, total_size, MYF(0)));
    m_total_blob_buffer_allocated = total_size;
  } else if (m_total_blob_buffer_allocated < total_size) {
    my_free(m_blob_buffer_start);
    m_blob_buffer_start = reinterpret_cast<uchar *>(
        my_malloc(PSI_NOT_INSTRUMENTED, total_size, MYF(0)));
    m_total_blob_buffer_allocated = total_size;
  }
  if (!m_blob_buffer_start) return true;
  m_blob_buffer_current = m_blob_buffer_start;
  return false;
}

void blob_buffer::release_blob_buffer() {
  if (m_blob_buffer_start != nullptr) {
    my_free(m_blob_buffer_start);
    m_blob_buffer_start = nullptr;
  }
}

double ha_rocksdb::read_time(uint index, uint ranges, ha_rows rows) {
  DBUG_ENTER_FUNC();

  if (index != table->s->primary_key) {
    /* Non covering index range scan */
    DBUG_RETURN(handler::read_time(index, ranges, rows));
  }

  DBUG_RETURN((rows / 20.0) + 1);
}

void ha_rocksdb::print_error(int error, myf errflag) {
  switch (error) {
    case HA_ERR_ROCKSDB_STATUS_BUSY:
      handler::print_error(HA_ERR_LOCK_DEADLOCK, errflag);
      break;
    case HA_ERR_LOCK_WAIT_TIMEOUT:
      if (error == HA_ERR_LOCK_WAIT_TIMEOUT && my_core::thd_killed(ha_thd())) {
        my_error(ER_QUERY_TIMEOUT, errflag,
                 table_share->table_name.str /*, error*/);
      } else {
        handler::print_error(error, errflag);
      }
      break;
    default:
      handler::print_error(error, errflag);
      break;
  }
}

std::string rdb_corruption_marker_file_name() {
  std::string ret(rocksdb_datadir);
  ret.append("/ROCKSDB_CORRUPTED");
  return ret;
}

rocksdb::DBOptions *get_rocksdb_db_options() {
  return rocksdb_db_options.get();
}

static void rocksdb_max_compaction_history_update(
    my_core::THD *const /* unused */, my_core::SYS_VAR *const /* unused */,
    void *const var_ptr, const void *const save) {
  assert(rdb != nullptr);

  uint64_t val = *static_cast<uint64_t *>(var_ptr) =
      *static_cast<const uint64_t *>(save);
  compaction_stats.resize_history(val);
}

void Rdb_compaction_stats::resize_history(size_t max_history_len) {
  std::lock_guard<std::mutex> guard(m_mutex);
  m_max_history_len = max_history_len;
  if (m_history.size() > m_max_history_len) {
    m_history.erase(m_history.begin(),
                    m_history.begin() + (m_history.size() - m_max_history_len));
  }
  assert(m_history.size() <= m_max_history_len);
}

std::vector<Rdb_compaction_stats_record>
Rdb_compaction_stats::get_current_stats() {
  std::lock_guard<std::mutex> guard(m_mutex);
  std::vector<Rdb_compaction_stats_record> res;
  res.reserve(m_tid_to_pending_compaction.size());
  for (const auto &tid_and_pending_compaction : m_tid_to_pending_compaction) {
    res.push_back(tid_and_pending_compaction.second);
  }
  return res;
}

std::vector<Rdb_compaction_stats_record>
Rdb_compaction_stats::get_recent_history() {
  std::lock_guard<std::mutex> guard(m_mutex);
  std::vector<Rdb_compaction_stats_record> res;
  res.reserve(m_history.size());
  for (const auto &record : m_history) {
    res.push_back(record);
  }
  return res;
}

void Rdb_compaction_stats::record_start(rocksdb::CompactionJobInfo info) {
  std::lock_guard<std::mutex> guard(m_mutex);
  time_t start_timestamp = time(nullptr /* tloc */);
  assert(start_timestamp != static_cast<time_t>(-1));

  m_tid_to_pending_compaction[info.thread_id] = Rdb_compaction_stats_record{
      start_timestamp, static_cast<time_t>(-1) /* end_timestamp */,
      std::move(info)};
}

void Rdb_compaction_stats::record_end(rocksdb::CompactionJobInfo info) {
  std::lock_guard<std::mutex> guard(m_mutex);
  auto tid_to_pending_compaction_iter =
      m_tid_to_pending_compaction.find(info.thread_id);
  assert(tid_to_pending_compaction_iter != m_tid_to_pending_compaction.end());
  Rdb_compaction_stats_record record;
  if (tid_to_pending_compaction_iter != m_tid_to_pending_compaction.end()) {
    record.start_timestamp =
        tid_to_pending_compaction_iter->second.start_timestamp;
    m_tid_to_pending_compaction.erase(tid_to_pending_compaction_iter);
  } else {
    record.start_timestamp = static_cast<time_t>(-1);
  }
  if (m_max_history_len == 0) {
    return;
  }
  if (m_history.size() == m_max_history_len) {
    m_history.pop_front();
  }
  assert(m_history.size() < m_max_history_len);
  record.end_timestamp = time(nullptr /* tloc */);
  assert(record.end_timestamp != static_cast<time_t>(-1));
  record.info = std::move(info);
  m_history.emplace_back(std::move(record));
}

unsigned long long get_partial_index_sort_max_mem(THD *thd) {
  return THDVAR(thd, partial_index_sort_max_mem);
}

rocksdb::Iterator *rdb_tx_get_iterator(
    THD *thd, rocksdb::ColumnFamilyHandle *const cf, bool skip_bloom_filter,
    const rocksdb::Slice &eq_cond_lower_bound,
    const rocksdb::Slice &eq_cond_upper_bound,
    const rocksdb::Snapshot **snapshot, bool read_current,
    bool create_snapshot) {
  if (commit_in_the_middle(thd)) {
    assert(snapshot && *snapshot == nullptr);
    if (snapshot) {
      *snapshot = rdb->GetSnapshot();
      auto read_opts = rocksdb::ReadOptions();
      // TODO(mung): set based on WHERE conditions
      read_opts.total_order_seek = true;
      read_opts.snapshot = *snapshot;
      return rdb->NewIterator(read_opts, cf);
    } else {
      return nullptr;
    }
  } else {
    Rdb_transaction *tx = get_tx_from_thd(thd);
    return tx->get_iterator(cf, skip_bloom_filter, eq_cond_lower_bound,
                            eq_cond_upper_bound, read_current, create_snapshot);
  }
}

rocksdb::Status rdb_tx_get(Rdb_transaction *tx,
                           rocksdb::ColumnFamilyHandle *const column_family,
                           const rocksdb::Slice &key,
                           rocksdb::PinnableSlice *const value) {
  return tx->get(column_family, key, value);
}

rocksdb::Status rdb_tx_get_for_update(Rdb_transaction *tx,
                                      const Rdb_key_def &kd,
                                      const rocksdb::Slice &key,
                                      rocksdb::PinnableSlice *const value,
                                      bool exclusive, bool skip_wait) {
  bool do_validate =
      my_core::thd_tx_isolation(tx->get_thd()) > ISO_READ_COMMITTED;
  rocksdb::Status s =
      tx->get_for_update(kd, key, value, exclusive, do_validate, skip_wait);

#ifndef NDEBUG
  ++rocksdb_num_get_for_update_calls;
#endif
  return s;
}

void rdb_tx_release_lock(Rdb_transaction *tx, const Rdb_key_def &kd,
                         const rocksdb::Slice &key, bool force) {
  tx->release_lock(kd, std::string(key.data(), key.size()), force);
}

int rdb_tx_set_status_error(Rdb_transaction &tx, const rocksdb::Status &s,
                            const Rdb_key_def &kd,
                            const Rdb_tbl_def *const tbl_def) {
  return tx.set_status_error(tx.get_thd(), s, kd, tbl_def);
}

}  // namespace myrocks

/*
  Register the storage engine plugin outside of myrocks namespace
  so that mysql_declare_plugin does not get confused when it does
  its name generation.
*/

static struct st_mysql_storage_engine rocksdb_storage_engine = {
    MYSQL_HANDLERTON_INTERFACE_VERSION};

mysql_declare_plugin(rocksdb_se){
    MYSQL_STORAGE_ENGINE_PLUGIN,       /* Plugin Type */
    &rocksdb_storage_engine,           /* Plugin Descriptor */
    "ROCKSDB",                         /* Plugin Name */
    "Monty Program Ab",                /* Plugin Author */
    "RocksDB storage engine",          /* Plugin Description */
    PLUGIN_LICENSE_GPL,                /* Plugin Licence */
    myrocks::rocksdb_init_func,        /* Plugin Entry Point */
    nullptr,                           /* Plugin Check Uninstall */
    myrocks::rocksdb_done_func,        /* Plugin Deinitializer */
    0x0001,                            /* version number (0.1) */
    myrocks::rocksdb_status_vars,      /* status variables */
    myrocks::rocksdb_system_variables, /* system variables */
    nullptr,                           /* config options */
    0,                                 /* flags */
},
    myrocks::rdb_i_s_cfstats, myrocks::rdb_i_s_dbstats,
    myrocks::rdb_i_s_perf_context, myrocks::rdb_i_s_perf_context_global,
    myrocks::rdb_i_s_cfoptions, myrocks::rdb_i_s_compact_stats,
    myrocks::rdb_i_s_active_compact_stats, myrocks::rdb_i_s_compact_history,
    myrocks::rdb_i_s_global_info, myrocks::rdb_i_s_ddl,
    myrocks::rdb_i_s_sst_props, myrocks::rdb_i_s_index_file_map,
    myrocks::rdb_i_s_lock_info, myrocks::rdb_i_s_trx_info,
    myrocks::rdb_i_s_deadlock_info, myrocks::rdb_i_s_live_files_metadata,
    myrocks::rdb_i_s_bulk_load_history_config mysql_declare_plugin_end;
