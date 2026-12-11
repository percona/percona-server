/*
   Portions Copyright (c) 2016-Present, Facebook, Inc.
   Portions Copyright (c) 2012, Monty Program Ab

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
#pragma once

#ifdef USE_PRAGMA_IMPLEMENTATION
#pragma implementation  // gcc: Class implementation
#endif

/* C++ system header files */
#include <algorithm>
#include <climits>
#include <ctime>
#include <string>

/* RocksDB includes */
#include "rocksdb/compaction_filter.h"

/* MySQL header files */
#include "my_inttypes.h"

/* MyRocks includes */
#include "./ha_rocksdb_proto.h"
#include "./rdb_datadic.h"

namespace myrocks {

class Rdb_compact_filter : public rocksdb::CompactionFilter {
 public:
  Rdb_compact_filter(const Rdb_compact_filter &) = delete;
  Rdb_compact_filter &operator=(const Rdb_compact_filter &) = delete;

  explicit Rdb_compact_filter(uint32_t _cf_id) : m_cf_id(_cf_id) {}
  ~Rdb_compact_filter() {
    // Increment stats by num expired at the end of compaction
    rdb_update_global_stats(ROWS_EXPIRED, m_num_expired);
  }

  // keys are passed in sorted order within the same sst.
  // V1 Filter is thread safe on our usage (creating from Factory).
  // Make sure to protect instance variables when switching to thread
  // unsafe in the future.
  virtual bool Filter(int level, const rocksdb::Slice &key,
                      const rocksdb::Slice &existing_value,
                      std::string *new_value,
                      bool *value_changed) const override {
    assert(key.size() >= sizeof(uint32));

    GL_INDEX_ID gl_index_id;
    gl_index_id.cf_id = m_cf_id;
    gl_index_id.index_id = rdb_netbuf_to_uint32((const uchar *)key.data());
    assert(gl_index_id.index_id >= 1);

    if (gl_index_id != m_prev_index) {
      m_should_delete = rdb_get_dict_manager()
                            ->get_dict_manager_selector_const(gl_index_id.cf_id)
                            ->is_drop_index_ongoing(gl_index_id);

      if (!m_should_delete) {
        get_ttl_info(gl_index_id, &m_has_ttl, &m_ttl_duration, &m_ttl_offset,
                     &m_absolute_expiry);
        m_partial_index = false;
        if (m_has_ttl) {
          const auto kd = rdb_get_ddl_manager()->safe_find(gl_index_id);
          m_partial_index = kd != nullptr && kd->is_partial_index();
        }

        if (m_has_ttl && m_snapshot_timestamp == 0) {
          // Capture the cutoff before inspecting snapshots so snapshots
          // acquired after these checks cannot observe rows expired by this
          // compaction.
          m_snapshot_timestamp = static_cast<uint64_t>(std::time(nullptr));
          uint64_t oldest_snapshot = 0;
          if (!rdb_get_rocksdb_db()->GetIntProperty(
                  rocksdb::DB::Properties::kOldestSnapshotTime,
                  &oldest_snapshot)) {
            // Without the snapshot information, retain TTL rows conservatively.
            m_snapshot_timestamp = 1;
          } else if (oldest_snapshot != 0) {
            m_snapshot_timestamp =
                std::min(m_snapshot_timestamp, oldest_snapshot);
          }
          // Read the transaction list AFTER RocksDB's snapshot list: a snapshot
          // is registered there before snapshot_created() publishes it here,
          // and cannot be released before that publication. The transaction
          // timestamp also protects earlier snapshots released by a statement
          // rollback. Do not hold either list's lock while reading the other.
          const auto oldest_transaction = oldest_transaction_timestamp();
          if (oldest_transaction != 0) {
            m_snapshot_timestamp =
                std::min(m_snapshot_timestamp, oldest_transaction);
          }

#if !defined(NDEBUG)
          int snapshot_ts = rdb_dbug_set_ttl_snapshot_ts();
          if (snapshot_ts) {
            m_snapshot_timestamp =
                static_cast<uint64_t>(std::time(nullptr)) + snapshot_ts;
          }
#endif  // !defined(NDEBUG)
        }
      }

      m_prev_index = gl_index_id;
    }

    if (m_should_delete) {
      return true;
    } else if (m_has_ttl && should_filter_ttl_rec(key, existing_value)) {
      m_num_expired++;
      return true;
    }

    return false;
  }

  virtual bool IgnoreSnapshots() const override { return true; }

  virtual const char *Name() const override { return "Rdb_compact_filter"; }

  /*
    Find whether an index has a TTL field, where it is in the records, and
    how to read it: a TTL base time plus ttl_duration (TTL_FLAG), or an
    absolute expiry time (EXPIRY_TS_FLAG).
  */
  void get_ttl_info(const GL_INDEX_ID &gl_index_id, bool *has_ttl,
                    uint64 *ttl_duration, uint32 *ttl_offset,
                    bool *absolute_expiry) const {
    assert(has_ttl != nullptr);
    assert(ttl_duration != nullptr);
    assert(ttl_offset != nullptr);
    assert(absolute_expiry != nullptr);
    *has_ttl = false;
    *ttl_duration = 0;
    *ttl_offset = 0;
    *absolute_expiry = false;

    /*
      If TTL is disabled, report no TTL.  This prevents the compaction
      filter from dropping expired records.
    */
    if (!rdb_is_ttl_enabled()) {
      return;
    }

    /*
      If key is part of system column family, it's definitely not a TTL key.
    */
    rocksdb::ColumnFamilyHandle *s_cf =
        rdb_get_dict_manager()
            ->get_dict_manager_selector_const(gl_index_id.cf_id)
            ->get_system_cf();
    if (s_cf == nullptr || gl_index_id.cf_id == s_cf->GetID()) {
      return;
    }

    struct Rdb_index_info index_info;
    if (!rdb_get_dict_manager()
             ->get_dict_manager_selector_const(gl_index_id.cf_id)
             ->get_index_info(gl_index_id, &index_info)) {
      return;
    }

#if !defined(NDEBUG)
    if (rdb_dbug_set_ttl_ignore_pk() &&
        index_info.m_index_type == Rdb_key_def::INDEX_TYPE_PRIMARY) {
      return;
    }
#endif  // !defined(NDEBUG)

    *absolute_expiry = Rdb_key_def::has_index_flag(index_info.m_index_flags,
                                                   Rdb_key_def::EXPIRY_TS_FLAG);
    *ttl_duration = index_info.m_ttl_duration;
    *has_ttl = *absolute_expiry || *ttl_duration > 0;
    if (*has_ttl) {
      const uint32 offset =
          Rdb_key_def::calculate_ttl_rec_offset(index_info.m_index_flags);
      if (offset != UINT_MAX) *ttl_offset = offset;
    }
  }

  bool should_filter_ttl_rec(const rocksdb::Slice &key,
                             const rocksdb::Slice &existing_value) const {
    uint64 ttl_timestamp;
    Rdb_string_reader reader(&existing_value);
    if (!reader.read(m_ttl_offset) || reader.read_uint64(&ttl_timestamp)) {
      // A partial-index sentinel written by an older MyRocks, which did not
      // allow partial indexes on TTL tables, has no TTL. Keep it.
      if (m_partial_index) return false;
      std::string buf;
      buf = rdb_hexdump(existing_value.data(), existing_value.size());
      LogPluginErrMsg(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
                      "Decoding ttl from PK value failed in compaction filter, "
                      "for index (%u,%u), val: %s",
                      m_prev_index.cf_id, m_prev_index.index_id, buf.c_str());
      abort();
    }

    /*
      Filter out the record only if it is older than the oldest snapshot
      timestamp.  This prevents any rows from expiring in the middle of
      long-running transactions.
    */
    return Rdb_key_def::is_ttl_expired(ttl_timestamp, m_absolute_expiry,
                                       m_ttl_duration, m_snapshot_timestamp);
  }

 private:
  // Column family for this compaction filter
  const uint32_t m_cf_id;
  // Index id of the previous record
  mutable GL_INDEX_ID m_prev_index = {0, 0};
  // Number of rows expired for the TTL index
  mutable uint64 m_num_expired = 0;
  // Current index id should be deleted or not (should be deleted if true)
  mutable bool m_should_delete = false;
  // Current index has a TTL field and TTL is enabled
  mutable bool m_has_ttl = false;
  // TTL duration for the current index if TTL is enabled
  mutable uint64 m_ttl_duration = 0;
  // TTL field of the current index holds an absolute expiry time
  mutable bool m_absolute_expiry = false;
  // TTL offset for all records in the current index
  mutable uint32 m_ttl_offset = 0;
  // Current index is a partial index
  mutable bool m_partial_index = false;
  // Oldest snapshot timestamp at the time a TTL index is discovered
  mutable uint64_t m_snapshot_timestamp = 0;
};

class Rdb_compact_filter_factory : public rocksdb::CompactionFilterFactory {
 public:
  Rdb_compact_filter_factory(const Rdb_compact_filter_factory &) = delete;
  Rdb_compact_filter_factory &operator=(const Rdb_compact_filter_factory &) =
      delete;
  Rdb_compact_filter_factory(Rdb_compact_filter_factory &&) = delete;
  Rdb_compact_filter_factory &operator=(Rdb_compact_filter_factory &&) = delete;
  Rdb_compact_filter_factory() = default;

  ~Rdb_compact_filter_factory() = default;

  const char *Name() const override { return "Rdb_compact_filter_factory"; }

  std::unique_ptr<rocksdb::CompactionFilter> CreateCompactionFilter(
      const rocksdb::CompactionFilter::Context &context) override {
    return std::unique_ptr<rocksdb::CompactionFilter>(
        new Rdb_compact_filter(context.column_family_id));
  }
};

}  // namespace myrocks
