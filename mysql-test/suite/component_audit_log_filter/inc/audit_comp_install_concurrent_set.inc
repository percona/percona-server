# ==== Purpose ====
#
# Install the component and pause the install after it has registered the
# system variables with their persisted values, let the current session run
# up to two statements, then finish the install and show
# audit_log_filter.max_size and audit_log_filter.prune_seconds.
#
# ==== Usage ====
#
# --let $concurrent_statement_1 = statement
# [--let $concurrent_statement_2 = statement]
# --source suite/component_audit_log_filter/inc/audit_comp_install_concurrent_set.inc
#
# Requires the component not installed. The install runs in its own
# connection, which is closed afterwards: a session that has seen audit events
# holds the component's services and would block UNINSTALL COMPONENT.

--source include/count_sessions.inc
--connect (con1, localhost, root,,)
SET DEBUG_SYNC = 'audit_log_filter_before_prune_settings_replay SIGNAL registered WAIT_FOR replay';
--send INSTALL COMPONENT 'file://component_audit_log_filter'

--connection default
SET DEBUG_SYNC = 'now WAIT_FOR registered';
--eval $concurrent_statement_1
if ($concurrent_statement_2) {
  --eval $concurrent_statement_2
}
SET DEBUG_SYNC = 'now SIGNAL replay';

--connection con1
--reap
--disconnect con1

--connection default
--source include/wait_until_count_sessions.inc
SET DEBUG_SYNC = 'RESET';
SELECT @@global.audit_log_filter.max_size, @@global.audit_log_filter.prune_seconds;

--let $concurrent_statement_1 =
--let $concurrent_statement_2 =
