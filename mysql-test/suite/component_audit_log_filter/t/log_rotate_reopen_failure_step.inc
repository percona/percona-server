# ==== Purpose ====
#
# Check the log after a failed reopen in log_rotate_reopen_failure_base.inc:
# events are lost while the log cannot be opened, and a rotation or an event
# opens it when it can be opened again.
#
# ==== Usage ====
#
# --let $reopen_failure = debug points that make the reopen fail
# --let $reopen_failure_step = step number
# [--let $reopen_failure_file_left = 1]
# [--let $reopen_failure_by_event = 1]
# --source log_rotate_reopen_failure_step.inc
#
# The debug points in $reopen_failure are set by the caller and removed here.
#
# The statements "SELECT <step> AS lost_step" and "SELECT <step> AS
# written_step" mark the events that are lost and written, they are looked up
# in the logs by log_rotate_reopen_failure_read.inc.
#
# $reopen_failure_file_left is set when the failed rotation could not rename
# the log file, the next rotation renames it then.
#
# $reopen_failure_by_event is set to let an event open the log instead of a
# rotation. An event tries that when the delay since the last failed attempt
# has passed.

--echo # Events are lost while the log cannot be opened
--let $lost_before = `$events_lost`
--eval SELECT $reopen_failure_step AS lost_step
--let $lost_after = `$events_lost`
--let $lost = `SELECT $lost_after > $lost_before`
--let $size = `$current_size`
--echo events lost: $lost, current log size: $size
--source log_rotate_reopen_failure_files.inc

if (!$reopen_failure_by_event) {
  --echo # A rotation opens the log when it can be opened again
  # No event is processed, so none opens the log before the rotation
  SET GLOBAL audit_log_filter.disable = ON;
  --disable_query_log
  --eval SET GLOBAL DEBUG = '-d,$reopen_failure'
  --enable_query_log
  if ($reopen_failure_file_left) {
    SELECT audit_log_rotate() <> '' AS is_file_rotated;
  }
  if (!$reopen_failure_file_left) {
    SELECT audit_log_rotate() = '' AS is_nothing_rotated;
  }
  SET GLOBAL audit_log_filter.disable = OFF;
}
if ($reopen_failure_by_event) {
  --echo # An event opens the log when it can be opened again
  --disable_query_log
  --eval SET GLOBAL DEBUG = '-d,$reopen_failure'
  --enable_query_log
  # Every check of the condition writes events
  --let $wait_timeout = 120
  --let $wait_condition = SELECT VARIABLE_VALUE > 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_current_size'
  --source include/wait_condition.inc
}
--let $written_before = `$events_written`
--let $lost_before = `$events_lost`
--eval SELECT $reopen_failure_step AS written_step
--let $written_after = `$events_written`
--let $lost_after = `$events_lost`
--let $written = `SELECT $written_after > $written_before`
--let $lost = `SELECT $lost_after - $lost_before`
--let $size = `SELECT ($current_size) > 0`
--echo events written: $written, events lost: $lost, current log size > 0: $size
--source log_rotate_reopen_failure_files.inc

--let $reopen_failure_file_left = 0
--let $reopen_failure_by_event = 0
