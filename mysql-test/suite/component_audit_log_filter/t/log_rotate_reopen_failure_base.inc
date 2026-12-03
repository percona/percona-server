# ==== Purpose ====
#
# Check that a failed reopen of the log file on rotation closes the log, and
# that a rotation or, after a delay, an event opens it again. The log format
# has to be JSON.
#
# ==== Usage ====
#
# --source log_rotate_reopen_failure_base.inc

--echo #
--echo # PS-11934: when the log file cannot be reopened on rotation, the log stays
--echo # closed and nothing is written until it is opened again
--echo #

--source include/have_component_audit_log.inc
--source include/have_component_keyring_file.inc
--source include/have_debug.inc
--source suite/component_keyring_file/inc/setup_component.inc
--source ../inc/audit_tables_init.inc
--source ../inc/audit_comp_install.inc

call mtr.add_suppression("Component audit_log_filter reported: 'Failed to fetch options for id");
call mtr.add_suppression("Component audit_log_filter reported: 'Failed to open audit log file, events are not logged");
call mtr.add_suppression("Component audit_log_filter reported: 'Log rotation failed");
call mtr.add_suppression("Component audit_log_filter reported: 'Failed to rotate audit filter log");
call mtr.add_suppression("Component audit_log_filter reported: 'Cannot append to the compressed or encrypted audit log file");

SELECT audit_log_filter_set_filter('log_all', '{"filter": {"log": true}}');
SELECT audit_log_filter_set_user('%', 'log_all');
--source clean_all_audit_logs.inc

--let $events_lost = SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_events_lost'
--let $events_written = SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_events_written'
--let $current_size = SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_current_size'

--echo #
--echo # 1. The new log file cannot be created
SET GLOBAL DEBUG = '+d,audit_log_filter_file_open_failure';
SELECT audit_log_rotate();
--echo # A rotation while the file still cannot be created does not rotate
SELECT audit_log_rotate();
--let $reopen_failure = audit_log_filter_file_open_failure
--let $reopen_failure_step = 1
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 2. The log writer cannot be opened, the compressing and encrypting
--echo # writers above it release their state
SET GLOBAL DEBUG = '+d,audit_log_filter_file_writer_open_failure';
SELECT audit_log_rotate();
--let $reopen_failure = audit_log_filter_file_writer_open_failure
--let $reopen_failure_step = 2
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 3. The encryption options cannot be fetched (without encryption the
--echo # log writer cannot be opened)
--let $reopen_failure = audit_log_filter_file_writer_open_failure
if (`SELECT @@global.audit_log_filter.encryption = 'AES'`) {
  --let $reopen_failure = audit_log_filter_encryption_options_fetch_failure
}
--disable_query_log
--eval SET GLOBAL DEBUG = '+d,$reopen_failure'
--enable_query_log
SELECT audit_log_rotate();
--let $reopen_failure_step = 3
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 4. The log file cannot be renamed and then the log writer cannot be
--echo # opened: the file keeps its footer and the next rotation renames it
SET GLOBAL DEBUG = '+d,audit_log_filter_rotate_rename_failure,audit_log_filter_file_writer_open_failure';
SELECT audit_log_rotate();
--let $reopen_failure = audit_log_filter_rotate_rename_failure,audit_log_filter_file_writer_open_failure
--let $reopen_failure_file_left = 1
--let $reopen_failure_step = 4
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 5. The log file cannot be renamed and then not opened: the event that
--echo # opens the log renames the file first
SET GLOBAL DEBUG = '+d,audit_log_filter_rotate_rename_failure,audit_log_filter_file_open_failure';
SELECT audit_log_rotate();
--let $reopen_failure = audit_log_filter_rotate_rename_failure,audit_log_filter_file_open_failure
--let $reopen_failure_by_event = 1
--let $reopen_failure_step = 5
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 6. The log is rotated by size and then the log writer cannot be opened
SET GLOBAL DEBUG = '+d,audit_log_filter_file_writer_open_failure';
SET GLOBAL audit_log_filter.rotate_on_size = 4096;
--echo # Write events until the log is rotated
--disable_query_log
--disable_result_log
--let $i = 40
while ($i) {
  # A GZIP log has to grow as well, so the query text is not compressible
  --let $text = `SELECT CONCAT(SHA2($i, 512), SHA2($i + 100, 512), SHA2($i + 200, 512))`
  --eval SELECT '$text'
  --dec $i
}
--enable_result_log
--enable_query_log
# A buffered log is rotated after its buffer is flushed
--let $wait_condition = SELECT VARIABLE_VALUE = 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_current_size'
--source include/wait_condition.inc
SET GLOBAL audit_log_filter.rotate_on_size = 0;
--let $reopen_failure = audit_log_filter_file_writer_open_failure
--let $reopen_failure_by_event = 1
--let $reopen_failure_step = 6
--source log_rotate_reopen_failure_step.inc

--echo #
--echo # 7. The log file is renamed and then cannot be opened: the rotation that
--echo # opens the log has no file to rename, and leaves alone a file that only
--echo # looks like a not rotated log
--let $datadir = `SELECT @@global.datadir`
--write_file $datadir/audit_filter.log.bak
Not an audit log
EOF
SET GLOBAL DEBUG = '+d,audit_log_filter_file_open_failure';
SELECT audit_log_rotate();
SET GLOBAL DEBUG = '-d,audit_log_filter_file_open_failure';
--disable_result_log
SELECT audit_log_rotate();
--enable_result_log
SELECT 7 AS written_step;
--file_exists $datadir/audit_filter.log.bak
--remove_file $datadir/audit_filter.log.bak

--echo #
--echo # 8. The log file cannot be renamed. A plain log goes on in that file. A
--echo # compressed or encrypted file is finished when it is closed, so the log
--echo # stays closed until the file is renamed, here by the event that opens it.
SET GLOBAL DEBUG = '+d,audit_log_filter_rotate_rename_failure';
SELECT audit_log_rotate();
SET GLOBAL DEBUG = '-d,audit_log_filter_rotate_rename_failure';
--let $wait_timeout = 120
--let $wait_condition = SELECT VARIABLE_VALUE > 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Audit_log_filter_current_size'
--source include/wait_condition.inc
SELECT 8 AS written_step;

--echo #
--echo # The events written after the log was opened again can be read from the
--echo # logs, the events lost while it was closed are not there
--let $reopen_failure_steps = 8
--source log_rotate_reopen_failure_read.inc

--echo #
--echo # Cleanup
--source ../inc/audit_comp_uninstall.inc
--let $datadir = `SELECT @@global.datadir`
--remove_files_wildcard $datadir audit_filter.*
--source ../inc/audit_tables_cleanup.inc
--source suite/component_keyring_file/inc/teardown_component.inc
