# Testing vsql_clickhouse

The tests use the MySQL Test Runner (MTR) that comes with VillageSQL. They
talk to a real ClickHouse server; there is no mock.

## Requirements

- `VillageSQL_BUILD_DIR`: your VillageSQL build directory, or
  `~/.villagesql/prebuilt` for an install-script install. MTR lives in
  `$VillageSQL_BUILD_DIR/mysql-test`.
- A ClickHouse server answering HTTP on `127.0.0.1:8123`, where user
  `default` has no password and may create databases, tables and users. Each
  test checks `http://127.0.0.1:8123/ping` first and is **skipped** when
  nothing answers, so a missing server shows up as skips, not failures.

The quickest ClickHouse is Docker:

```bash
docker run -d --name vsql-ch-test -p 8123:8123 \
  -e CLICKHOUSE_SKIP_USER_SETUP=1 clickhouse/clickhouse-server:25.8
curl http://127.0.0.1:8123/ping   # Ok.
```

`CLICKHOUSE_SKIP_USER_SETUP=1` keeps the passwordless `default` user that the
tests expect, with rights to manage users. Do not use it for anything but
testing.

## Build and install

```bash
export VillageSQL_BUILD_DIR="$HOME/.villagesql/prebuilt"   # or your build directory
./build.sh
```

This installs `vsql_clickhouse.veb` into
`$VillageSQL_BUILD_DIR/veb_output_directory`, where MTR finds it. To test a
build you have not installed, add `--veb-source-dir=/path/to/vsql-clickhouse/build`
to the MTR commands below.

## Run the suite

`--suite` needs the absolute path of this repository's `mysql-test`
directory:

```bash
cd "$VillageSQL_BUILD_DIR/mysql-test"
perl mysql-test-run.pl --suite=/path/to/vsql-clickhouse/mysql-test
```

Run one test by naming it:

```bash
perl mysql-test-run.pl --suite=/path/to/vsql-clickhouse/mysql-test ch_query
```

`mysql-test/t/suite.opt` starts the test server with
`--vsql_allow_preview_extensions=ON`, which the extension needs.

## Regenerate results

After a deliberate change in behavior, re-record the expected output and
review the diff before committing:

```bash
perl mysql-test-run.pl --suite=/path/to/vsql-clickhouse/mysql-test --record
git diff mysql-test/r/
```

Do not edit `.result` files by hand. Record only against a running ClickHouse:
a skipped test records nothing.

## Tests

| Test | Covers |
|---|---|
| `ch_query.test` | `ch_query`: rows as a JSON array of objects, column names as keys in select-list order, `[]` for no rows, 64-bit integers as JSON numbers, JSON escaping of strings, `JSON_TABLE` over the result and joined with a MySQL table, results larger than the output buffer returned whole with the ClickHouse query run only once, storing a result with `CREATE TABLE ... AS SELECT`, NULL input, ClickHouse errors as SQL errors |
| `ch_scalar.test` | `ch_scalar`: first column of the first row, exact text for wide integers, decimals, dates and arrays, tabs, newlines and backslashes restored, NULL for no rows, a NULL value or NULL input, only the first row read under a small `max_result_bytes`, empty SQL rejected, long values returned whole; `ch_server_version` format; ClickHouse errors as SQL errors |
| `ch_exec.test` | `ch_exec`: DDL and DML with the rows-written count, a `SELECT` returning 0, an `INSERT` built from MySQL rows, the `database` variable as default database, NULL input, a failing statement as an SQL error |
| `ch_settings.test` | `session_settings` and `settings`: values sent to ClickHouse, several settings, quoted values and backslash escapes, the session value overriding the global one, malformed and unknown settings rejected; `max_result_bytes` raising an error instead of truncating; connection errors and `timeout_ms`; no variable holding a password; `ch_status` contents, and an unreachable server reported in `server_error` |
| `ch_keyring.test` | Passwords from the keyring (`component_keyring_file` and `keyring_udf`): a ClickHouse user authenticated by a password read from the keyring, the password absent from every variable, a wrong stored password rejected by ClickHouse, an entry owned by another account not found |

`ch_keyring-master.opt` loads the `keyring_udf` plugin for `ch_keyring.test`.

## Clean up

```bash
docker rm -f vsql-ch-test
```
