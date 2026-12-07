# Print whether the server has the AUDIT_ABORT_EXEMPT dynamic privilege, which
# the component registers.

--let $_privilege_registered = no
--let $_privilege_row = 1
--let $_privilege = query_get_value(SHOW PRIVILEGES, Privilege, $_privilege_row)
while ($_privilege != No such row)
{
  if ($_privilege == AUDIT_ABORT_EXEMPT)
  {
    --let $_privilege_registered = yes
  }
  --inc $_privilege_row
  --let $_privilege = query_get_value(SHOW PRIVILEGES, Privilege, $_privilege_row)
}
--echo AUDIT_ABORT_EXEMPT is registered: $_privilege_registered
