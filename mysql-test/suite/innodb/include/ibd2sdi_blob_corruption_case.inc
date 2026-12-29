# Corrupt a copy of a tablespace with ibd2sdi_blob_corrupt.pl and check that
# ibd2sdi rejects it with the expected error.
#
# Parameters:
#   $corrupt_src     - tablespace file to copy
#   $corrupt_mode    - corruption mode of ibd2sdi_blob_corrupt.pl
#   $corrupt_psz     - physical page size of the tablespace (optional)
#   $corrupt_pattern - error message expected in the ibd2sdi output

--let $_corrupt_helper= $MYSQL_TEST_DIR/suite/innodb/t/ibd2sdi_blob_corrupt.pl
--let $_corrupt_copy= $MYSQLTEST_VARDIR/tmp/ibd2sdi_corrupt.ibd
--let $_corrupt_err= $MYSQLTEST_VARDIR/tmp/ibd2sdi_corrupt.err

--exec perl $_corrupt_helper $corrupt_src $_corrupt_copy $corrupt_mode $corrupt_psz
--error 1
--exec $IBD2SDI --no-check $_corrupt_copy > /dev/null 2> $_corrupt_err

--let SEARCH_FILE= $_corrupt_err
--let SEARCH_PATTERN= $corrupt_pattern
--source include/search_pattern.inc

--remove_file $_corrupt_copy
--remove_file $_corrupt_err
--let $corrupt_psz=
