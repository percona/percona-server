# ==== Purpose ====
#
# Read all audit logs with audit_log_read() and print, for every step of
# log_rotate_reopen_failure_base.inc, whether the event written after the log
# was opened again can be read, and whether the event lost while the log was
# closed can be.
#
# ==== Usage ====
#
# --let $reopen_failure_steps = number of steps
# [--let $reopen_failure_read_current = 1]
# --source log_rotate_reopen_failure_read.inc
#
# The log is rotated before it is read, so that a buffered log is flushed.
# $reopen_failure_read_current is set to read the current log as it is, the
# log strategy has to be SYNCHRONOUS then.

--disable_query_log
--disable_result_log
if (!$reopen_failure_read_current) {
  # Flush a buffered log and finish the current file
  SELECT audit_log_rotate();
}
# The statements below contain the texts they look for and must not be logged
SET GLOBAL audit_log_filter.disable = ON;

# A batch is limited by audit_log_filter.read_buffer_size, the last batch ends
# with null
SET @all_events = '';
SET @batch = audit_log_read('{"start": {"timestamp": "2000-01-01 00:00:00"}}');
--let $is_last_batch = 0
--let $batches_left = 1000
while (!$is_last_batch) {
  SET @all_events = CONCAT(@all_events, @batch);
  --let $is_last_batch = `SELECT JSON_TYPE(JSON_EXTRACT(@batch, '$[last]')) = 'NULL'`
  if (!$is_last_batch) {
    --dec $batches_left
    if (!$batches_left) {
      --die The last batch of audit_log_read() was not reached
    }
    SET @batch = audit_log_read();
  }
}
SELECT audit_log_read('null');
--enable_result_log

--let $step = 1
while ($step <= $reopen_failure_steps) {
  --let $is_written_read = `SELECT INSTR(@all_events, 'SELECT $step AS written_step') > 0`
  --let $is_lost_read = `SELECT INSTR(@all_events, 'SELECT $step AS lost_step') > 0`
  --echo step $step: written event read: $is_written_read, lost event read: $is_lost_read
  --inc $step
}

SET GLOBAL audit_log_filter.disable = OFF;
--enable_query_log
--let $reopen_failure_read_current = 0
