/* Copyright (C) 2012 Monty Program Ab

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301,
   USA */
#ifndef THREADPOOL_INCLUDED
#define THREADPOOL_INCLUDED

#include <atomic>
#include "conn_handler/connection_handler_manager.h"
#include "sql-common/live_stats.h"

struct SHOW_VAR;

#define MAX_THREAD_GROUPS 1024

enum tp_high_prio_mode_t {
  TP_HIGH_PRIO_MODE_TRANSACTIONS,
  TP_HIGH_PRIO_MODE_STATEMENTS,
  TP_HIGH_PRIO_MODE_NONE
};

/* Threadpool parameters */
extern uint threadpool_min_threads;  /* Minimum threads in pool */
extern uint threadpool_idle_timeout; /* Shutdown idle worker threads  after this
                                        timeout */
extern uint threadpool_size;         /* Number of parallel executing threads */
extern uint
    threadpool_stall_limit; /* time interval in 10 ms units for stall checks*/
extern uint threadpool_max_threads;   /* Maximum threads in pool */
extern uint threadpool_oversubscribe; /* Maximum active threads in group */

/* Possible values for thread_pool_high_prio_mode */
extern const char *threadpool_high_prio_mode_names[];

/* Common thread pool routines, suitable for different implementations */
extern void threadpool_remove_connection(THD *thd, bool logged_in);
extern int threadpool_process_request(THD *thd);
extern int threadpool_add_connection(THD *thd, bool &logged_in);

/*
  Functions used by scheduler.
  OS-specific implementations are in
  threadpool_unix.cc or threadpool_win.cc
*/
extern bool tp_init();

/*
  The system variables of the built-in thread pool exist only when it is
  enabled (--thread-handling=pool-of-threads); see sys_vars.cc.
*/
class sys_var;
/** Moves the thread pool variables out of the server's option list. */
sys_var *threadpool_detach_sys_vars();
/** The thread pool variables, or nullptr if they were not detached. */
sys_var *threadpool_detached_sys_vars();
/** True if --thread-handling=pool-of-threads. */
bool threadpool_enabled();
/** Removes the thread pool variables from the system variables. */
void threadpool_unregister_sys_vars();
/** Explains a plugin's variable name conflict with the thread pool. */
void threadpool_report_conflicting_plugin(const char *plugin_name,
                                          const sys_var *plugin_vars);

/*
  Settings saved with SET PERSIST for the thread pool that is not in use are
  kept in mysqld-auto-thread-pool.cnf; see threadpool_saved_settings.cc.
*/
/**
  Moves saved settings when the thread pool in use changed.
  @return true if the server must not start
*/
bool threadpool_saved_settings_load(int argc, char **argv);
/**
  Writes the files changed by threadpool_saved_settings_load().
  @return true if the server must not start
*/
bool threadpool_saved_settings_store();
class THD;
/**
  RESET PERSIST without a name: forgets the settings saved for the thread pool
  that is not in use. Called with the persisted variables locked, which keeps
  two RESET PERSIST statements apart, and before mysqld-auto.cnf is cleared,
  so that an error leaves both files as they were.
  @return true on error, reported to the client
*/
bool threadpool_saved_settings_reset(THD *thd);

struct TYPELIB;
/** The values of --thread-handling, for reading it before the variables. */
extern TYPELIB thread_handling_typelib;
/** The default of --thread-handling. */
extern const unsigned long thread_handling_default;
extern void tp_wait_begin(THD *, int);
extern void tp_wait_end(THD *);
extern void tp_post_kill_notification(THD *thd) noexcept;
extern void tp_end(void) noexcept;

extern THD_event_functions tp_event_functions;

/* Used in SHOW for threadpool_idle_thread_count */
extern int tp_get_idle_thread_count() noexcept;
/* Count of requests waiting in normal priority queues */
extern int tp_get_requests_waiting_in_queue_count() noexcept;
/* Count of requests waiting in high priority queues */
extern int tp_get_requests_waiting_in_hp_queue_count() noexcept;
/* Count of requests starved in a queue */
extern int tp_get_threadpool_requests_starved_in_queue() noexcept;
/* Aggregated queue wait stats across all thread groups */
extern LiveStats::Stats tp_get_average_queue_wait_stats() noexcept;
extern LiveStats::Stats tp_get_average_hp_queue_wait_stats() noexcept;

/*
  Threadpool statistics
*/
struct TP_STATISTICS {
  /* Current number of worker thread. */
  std::atomic<int32> num_worker_threads;
};

extern TP_STATISTICS tp_stats;

/* Functions to set threadpool parameters */
extern void tp_set_min_threads(uint val);
extern void tp_set_max_threads(uint val);
extern void tp_set_threadpool_size(uint val) noexcept;
extern void tp_set_threadpool_stall_limit(uint val) noexcept;

/* Function to start the timer thread */
extern void tp_start_timer_thread() noexcept;

#endif /* THREADPOOL_INCLUDED */
