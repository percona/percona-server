# Check that no session has an index id reserved in the default column family
# (PS-11842): a CREATE TABLE from connection con_create must finish. It would
# wait forever for a reservation that was left behind, so it is killed after 30
# seconds, and the test fails. The current connection must be con_other.

--connection con_create
--let $_create_id = `SELECT CONNECTION_ID()`
--send CREATE TABLE reservation_check (id INT PRIMARY KEY) ENGINE=ROCKSDB

--connection default
--let $wait_timeout = 30
--let $wait_condition = SELECT COUNT(*) = 0 FROM performance_schema.threads WHERE processlist_id = $_create_id AND processlist_command = 'Query'
--source include/wait_condition.inc
if (!$success)
{
  --echo CREATE TABLE still waits for a reserved index id.
  --disable_query_log
  --eval KILL QUERY $_create_id
  --enable_query_log
}

--connection con_create
--reap
DROP TABLE reservation_check;
--connection con_other
