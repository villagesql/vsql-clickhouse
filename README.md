# VillageSQL ClickHouse Extension

Run ClickHouse SQL against a ClickHouse server from an ordinary VillageSQL
connection, and read the results as JSON that `JSON_TABLE()` turns into rows.

**Docs:** [VillageSQL documentation](https://villagesql.com/docs) ·
[Writing extensions in C++](https://villagesql.com/docs/guides/cpp-extensions) ·
[Install VillageSQL Server](https://villagesql.com/install)

```sql
SELECT jt.kind, jt.n
FROM JSON_TABLE(
       ch_query('SELECT kind, count() AS n FROM events GROUP BY kind ORDER BY kind'),
       '$[*]' COLUMNS (kind VARCHAR(20) PATH '$.kind', n BIGINT PATH '$.n')) AS jt;
```

The extension talks to ClickHouse over its
[HTTP interface](https://clickhouse.com/docs/interfaces/http) (or HTTPS), so
any ClickHouse server or ClickHouse Cloud service reachable from the
VillageSQL host works. The ClickHouse query runs on ClickHouse; only its
result travels back.

## Prerequisites

- CMake 3.18 or higher
- A C++17 compiler
- libcurl 7.85 or newer, with development headers, built with thread support
  (Ubuntu 22.04 ships 7.81 and is too old; 24.04 ships 8.5)
- VillageSQL. You do **not** need to build the server from source. Install it
  with the [install script](https://villagesql.com/docs/mysql-8.4/stable/quickstart)
  and choose **Prebuilt**, not Docker: a prebuilt install puts the server
  *and* the extension SDK under `~/.villagesql`. A VillageSQL build directory
  works too.
- A ClickHouse server to query

## Building the Extension

Install libcurl's development files first:

| OS | Command |
|---|---|
| macOS | Nothing to install: the system libcurl and its headers come with the Xcode Command Line Tools (`xcode-select --install`) |
| Debian / Ubuntu | `sudo apt-get install libcurl4-openssl-dev` |
| Fedora / RHEL | `sudo dnf install libcurl-devel` |

Then build. The steps are the same on Linux and macOS:

```bash
export VillageSQL_BUILD_DIR="$HOME/.villagesql/prebuilt"   # or your build directory
./build.sh
```

`build.sh` configures with CMake, builds `vsql_clickhouse.veb`, and installs
it into `${VillageSQL_BUILD_DIR}/veb_output_directory`. To do the same steps
by hand:

```bash
cmake -S . -B build -DVillageSQL_BUILD_DIR="$VillageSQL_BUILD_DIR"
cmake --build build -- -j "$(getconf _NPROCESSORS_ONLN)"
cmake --install build
```

To build against an unpacked SDK instead, pass
`-DVillageSQL_SDK_DIR=/path/to/villagesql-extension-sdk-<version>` and copy
`build/vsql_clickhouse.veb` to the server's `veb_dir`
(`SHOW VARIABLES LIKE 'veb_dir'`).

### Building for a server built from `main`

By default the extension builds against the SDK's stable ABI, which matches
released servers. A server built from VillageSQL's `main` branch refuses that
build with `no matching ABI version for capability 'vsql::sys_var'`. Build
against the dev ABI instead; `build.sh` passes its arguments on to `cmake`:

```bash
./build.sh -DVSQL_USE_DEV_ABI=ON
```

The option is kept in `build/CMakeCache.txt`; pass `-DVSQL_USE_DEV_ABI=OFF`,
or remove `build/`, to go back to the stable ABI.

## Installing

The extension uses VillageSQL **preview** capabilities for its system
variables, its session variable and the keyring, so preview extensions must be
allowed first:

```sql
SET PERSIST vsql_allow_preview_extensions = ON;
INSTALL EXTENSION vsql_clickhouse;
```

Point it at your ClickHouse server. `SET PERSIST` keeps the setting across
restarts:

```sql
SET PERSIST vsql_clickhouse.host = 'clickhouse.internal';
SET PERSIST vsql_clickhouse.port = 8123;
SET PERSIST vsql_clickhouse.user = 'analyst';
SELECT ch_server_version();   -- e.g. 25.8.33
```

See [Configuration](#configuration) for TLS, passwords and timeouts.

## Function Reference

Functions can be called bare (`ch_query(...)`) or qualified with the
extension name (`vsql_clickhouse.ch_query(...)`). Every function sends one
HTTP request to ClickHouse per call. None is deterministic, since each reads
remote data.

The `sql` argument is ClickHouse SQL, not MySQL SQL. Do not end it with a
`FORMAT` clause: each function picks the output format it needs. A query
whose result comes back in another format is an error. In `ch_exec`, an
`INSERT ... FORMAT CSV` followed by its data is fine: there the clause names
the input format.

### `ch_query(sql) → STRING`

Runs a query and returns every row as a JSON array with one object per row.
The object keys are the column names, in select-list order.

```sql
SELECT ch_query('SELECT kind, count() AS n FROM events GROUP BY kind ORDER BY kind');
-- [{"kind":"buy","n":1},{"kind":"view","n":2}]
```

- `sql` NULL → NULL.
- A query that returns no rows → `[]`, not NULL.
- A ClickHouse NULL value → JSON `null`.
- 64-bit integers are JSON numbers, not strings. Dates and times are strings
  in ClickHouse's text form, arrays are JSON arrays, and maps and tuples are
  JSON objects.
- The result is compact JSON with no newlines. `CAST(... AS JSON)` and the
  MySQL `JSON_*` functions accept it as is.
- A result larger than `vsql_clickhouse.max_result_bytes` is an error, never
  a truncated document.

Turn the rows into a MySQL row set with `JSON_TABLE()`, which can then be
joined with local tables:

```sql
SELECT u.name, e.events
FROM JSON_TABLE(
       ch_query('SELECT user_id, count() AS events FROM events GROUP BY user_id'),
       '$[*]' COLUMNS (user_id INT PATH '$.user_id', events BIGINT PATH '$.events')) AS e
JOIN users AS u ON u.id = e.user_id
ORDER BY u.name;
```

### `ch_scalar(sql) → STRING`

Runs a query and returns the first column of the first row as text, exactly
as ClickHouse prints it (no rounding of wide integers or decimals).

```sql
SELECT ch_scalar('SELECT max(ts) FROM events');   -- 2026-12-01 11:00:00
```

- `sql` NULL → NULL.
- A query that returns no rows → NULL.
- A ClickHouse NULL value → NULL.
- Only the first row is read, so a query that returns many rows is not held
  in memory and is not limited by `max_result_bytes`.

### `ch_exec(sql) → INT`

Runs DDL or DML and returns the number of rows ClickHouse reports as written
(`0` for DDL).

```sql
SELECT ch_exec('CREATE TABLE events (ts DateTime, user_id UInt32, kind String)
                ENGINE = MergeTree ORDER BY ts');                         -- 0
SELECT ch_exec('INSERT INTO events VALUES
                (''2026-12-01 10:00:00'', 1, ''view''),
                (''2026-12-01 10:05:00'', 1, ''buy''),
                (''2026-12-01 11:00:00'', 2, ''view'')');                 -- 3
```

- `sql` NULL → NULL, and nothing is sent.
- A `SELECT` runs and its result is discarded: `0`.
- To copy MySQL rows into ClickHouse, build the `INSERT` text, for example
  with `GROUP_CONCAT` and `QUOTE()`.

### `ch_server_version() → STRING`

The ClickHouse server version as `major.minor.patch`, for example `25.8.33`.
An unreachable server is an error.

### `ch_status() → STRING`

A JSON object describing the effective configuration and the server it
reaches. It never contains the password, only whether one is configured.

```sql
SELECT JSON_PRETTY(ch_status());
```

| Key | Meaning |
|---|---|
| `host`, `port`, `database`, `user`, `secure`, `tls_verify`, `tls_ca_file`, `min_tls_version`, `connect_timeout_ms`, `timeout_ms`, `max_result_bytes`, `settings` | Current values of the system variables of the same name |
| `password` | `"not configured"` or `"from keyring"` |
| `password_keyring_id`, `password_keyring_auth_id` | Where the password is read from |
| `session_settings` | This session's `vsql_clickhouse.session_settings` |
| `curl_version` | The libcurl the extension is linked against |
| `server_version` | ClickHouse version, or `""` if the server could not be reached |
| `server_error` | Why the server could not be reached, or `""` |

An unreachable server is reported in `server_error` instead of raising an
error, so `ch_status()` can be used to diagnose connection problems.

### Errors

A failure becomes an SQL error (`ER_UDF_ERROR`, 3200) with a message that says
what went wrong:

```text
ERROR 3200 (HY000): VDF error in function 'ch_scalar': ClickHouse error 60 (UNKNOWN_TABLE): Unknown table expression identifier 'no_such_table' ...
ERROR 3200 (HY000): VDF error in function 'ch_scalar': request to ClickHouse at http://localhost:1 failed: Failed to connect to localhost port 1 after 0 ms: Could not connect to server
ERROR 3200 (HY000): VDF error in function 'ch_query': result is larger than vsql_clickhouse.max_result_bytes (1024 bytes)
```

## Configuration

All configuration lives in system variables prefixed `vsql_clickhouse.`. They
are global (`SET GLOBAL` or `SET PERSIST`) except `session_settings`, and take
effect on the next function call.

| Variable | Default | Meaning |
|---|---|---|
| `host` | `localhost` | ClickHouse host name or IP address (IPv6 without brackets) |
| `port` | `8123` | HTTP port; ClickHouse uses `8443` for HTTPS |
| `database` | `default` | Default database for unqualified table names |
| `user` | `default` | ClickHouse user |
| `password_keyring_id` | empty | Keyring data id holding the password; empty sends no password |
| `password_keyring_auth_id` | empty | Keyring owner of that entry, such as `root@localhost` |
| `secure` | `OFF` | Use HTTPS |
| `tls_verify` | `ON` | Verify the server certificate and host name over HTTPS |
| `tls_ca_file` | empty | PEM file of CA certificates; empty uses the system store |
| `min_tls_version` | `default` | `default`, `TLSv1.2` or `TLSv1.3` |
| `connect_timeout_ms` | `10000` | Time allowed to connect |
| `timeout_ms` | `30000` | Time allowed for a whole request, from 1 ms to 24 hours |
| `max_result_bytes` | `16777216` | Largest result `ch_query` returns (at most 16 MiB) |
| `settings` | empty | ClickHouse settings sent with every query |
| `session_settings` | empty | Session variable: ClickHouse settings for this connection only |

### ClickHouse settings

`settings` and `session_settings` take a list of
[ClickHouse settings](https://clickhouse.com/docs/operations/settings/settings)
as `'name value, name value'`. Quote a value that holds a comma or space with
single quotes, and escape with a backslash. A setting in `session_settings`
overrides the same setting in `settings`. ClickHouse rejects unknown
settings.

The extension sets some request parameters itself, because it decodes the
result in the format they choose. Naming one of these in `settings` or
`session_settings` is an error: `database` (use `vsql_clickhouse.database`),
`default_format`, `enable_http_compression`, `format_tsv_null_representation`,
`output_format_json_array_of_rows`, `output_format_json_quote_64bit_integers`,
`output_format_json_validate_utf8`, `output_format_tsv_crlf_end_of_line` and
`wait_end_of_query`.

```sql
SET PERSIST vsql_clickhouse.settings = 'max_execution_time 60';
SET SESSION vsql_clickhouse.session_settings = 'max_threads 2, final 1';
```

### Password

The password is never stored in a system variable. It is read from the
VillageSQL keyring on each call, so a keyring component (for example
`component_keyring_file`) must be installed. Store the password with any
keyring API, then name the entry:

```sql
-- With the keyring_udf plugin, run as the account that will own the entry:
SELECT keyring_key_store('clickhouse_password', 'SECRET', '<password>');

SET PERSIST vsql_clickhouse.password_keyring_id = 'clickhouse_password';
SET PERSIST vsql_clickhouse.password_keyring_auth_id = 'root@localhost';
```

`password_keyring_auth_id` is the account that stored the entry
(`keyring_udf` records `CURRENT_USER()`); leave it empty for an internal key.
A missing entry is an error that names the keyring id, and so is a
`password_keyring_id` set with no keyring component loaded. The password is sent with HTTP Basic authentication.

### TLS

```sql
SET PERSIST vsql_clickhouse.secure = ON;
SET PERSIST vsql_clickhouse.port = 8443;
SET PERSIST vsql_clickhouse.min_tls_version = 'TLSv1.2';
-- Only for a private CA:
SET PERSIST vsql_clickhouse.tls_ca_file = '/etc/ssl/certs/clickhouse-ca.pem';
```

Turning off `tls_verify` accepts any certificate; use it only for testing.

## Migrating from PostgreSQL

This extension is the VillageSQL counterpart of
[pg_clickhouse](https://github.com/ClickHouse/pg_clickhouse). pg_clickhouse is
a foreign data wrapper: ClickHouse tables appear as PostgreSQL tables, and the
planner pushes filters and aggregates down to ClickHouse. VillageSQL
extensions cannot define tables or hook the planner, so here you write
ClickHouse SQL yourself and pass it to a function. Filtering and aggregation
still happen on ClickHouse, because you write them into the query text.

### Name mapping

| pg_clickhouse | vsql_clickhouse | Notes |
|---|---|---|
| `clickhouse_query(server, sql) AS t(cols)` | `ch_query(sql)` + `JSON_TABLE()` | Rows come back as JSON; `JSON_TABLE` declares the column types |
| `CALL clickhouse_perform(server, sql)` | `SELECT ch_exec(sql)` | Returns rows written |
| `clickhouse_server_version(server)` | `ch_server_version()` | |
| — | `ch_scalar(sql)` | New: one value, no JSON |
| — | `ch_status()` | New: configuration and connection check |
| `CREATE SERVER ... OPTIONS (host, port, dbname, driver 'http')` | `vsql_clickhouse.host`, `.port`, `.database` | One ClickHouse server per VillageSQL instance |
| `CREATE SERVER ... OPTIONS (secure, min_tls_version)` | `vsql_clickhouse.secure`, `.min_tls_version` | Plus `tls_verify` and `tls_ca_file` |
| `CREATE USER MAPPING ... OPTIONS (user, password)` | `vsql_clickhouse.user`, `.password_keyring_id` | Password comes from the keyring; one user for all VillageSQL accounts |
| `CREATE SERVER ... OPTIONS (settings)` | `vsql_clickhouse.settings` | Same `'name value, ...'` syntax |
| `SET pg_clickhouse.session_settings = ...` | `SET SESSION vsql_clickhouse.session_settings = ...` | Same syntax |

There are no operators to map: pg_clickhouse's operator and function pushdown
has no counterpart, because the ClickHouse operators and functions go
directly in the SQL text.

### Before and after

Connecting:

```sql
-- PostgreSQL
CREATE EXTENSION pg_clickhouse;
CREATE SERVER ch FOREIGN DATA WRAPPER clickhouse_fdw
  OPTIONS (driver 'http', host 'clickhouse.internal', port '8123', dbname 'default');
CREATE USER MAPPING FOR CURRENT_USER SERVER ch OPTIONS (user 'analyst', password '...');

-- VillageSQL
INSTALL EXTENSION vsql_clickhouse;
SET PERSIST vsql_clickhouse.host = 'clickhouse.internal';
SET PERSIST vsql_clickhouse.user = 'analyst';
SET PERSIST vsql_clickhouse.password_keyring_id = 'clickhouse_password';
```

Reading rows:

```sql
-- PostgreSQL
SELECT * FROM clickhouse_query('ch', 'SELECT kind, count() AS n FROM events GROUP BY kind')
  AS t(kind text, n bigint);

-- VillageSQL
SELECT jt.*
FROM JSON_TABLE(ch_query('SELECT kind, count() AS n FROM events GROUP BY kind'),
                '$[*]' COLUMNS (kind VARCHAR(20) PATH '$.kind', n BIGINT PATH '$.n')) AS jt;
```

Querying a foreign table with a filter:

```sql
-- PostgreSQL: the WHERE clause is pushed down to ClickHouse
SELECT count(*) FROM events WHERE user_id = 1;

-- VillageSQL: write the WHERE clause into the ClickHouse query
SELECT ch_scalar('SELECT count() FROM events WHERE user_id = 1');
```

Writing:

```sql
-- PostgreSQL
CALL clickhouse_perform('ch', 'TRUNCATE TABLE events');
INSERT INTO events VALUES (now(), 3, 'view');      -- through the foreign table

-- VillageSQL
SELECT ch_exec('TRUNCATE TABLE events');
SELECT ch_exec('INSERT INTO events VALUES (now(), 3, ''view'')');
```

Session settings:

```sql
-- PostgreSQL
SET pg_clickhouse.session_settings = 'max_threads 2, final 1';

-- VillageSQL
SET SESSION vsql_clickhouse.session_settings = 'max_threads 2, final 1';
```

### Behavioral differences

- **No default settings.** pg_clickhouse always sends `join_use_nulls 1`,
  `group_by_use_nulls 1`, `final 1` and `transform_null_in 0` so ClickHouse
  behaves more like PostgreSQL. This extension sends none of them: you write
  ClickHouse SQL and get ClickHouse behavior. Add them to
  `vsql_clickhouse.settings` if you rely on them (`final 1` can be expensive).
- **One server.** pg_clickhouse can define many foreign servers. Here the
  connection is instance-wide; to reach another server, change the variables.
- **One ClickHouse user.** User mappings give each PostgreSQL role its own
  ClickHouse credentials. Here every VillageSQL account that can run the
  functions uses `vsql_clickhouse.user`.
- **JSON instead of typed rows.** `ch_query` returns JSON; types are chosen in
  `JSON_TABLE` or by casting. Values that do not fit a JSON number keep full
  precision with `ch_scalar`, which returns ClickHouse's text.
- **No `FORMAT` clause.** The functions set the output format themselves, and
  a query that names another output format is an error.
- **Output-format settings in a `SETTINGS` clause are not checked.** A
  `SETTINGS` clause in the query overrides what the extension sends, and
  unlike `settings` and `session_settings` it is not checked against the
  reserved names. `ch_query` raises an error when the reply is not a JSON
  array (for example with `output_format_json_array_of_rows = 0`), and
  `ch_scalar` ignores `output_format_tsv_crlf_end_of_line`. The others are not
  caught: `format_tsv_null_representation = 'NULL'` makes `ch_scalar` return
  the text `NULL` for a NULL value. Leave the reserved settings out of
  `SETTINGS` clauses.
- **Invalid UTF-8 is replaced, not rejected.** Invalid UTF-8 in a ClickHouse
  string is replaced with U+FFFD in `ch_query` output, so the result is always
  valid JSON.
- **Session timezone.** pg_clickhouse sets ClickHouse's `session_timezone` to
  PostgreSQL's `TimeZone`. Here dates and times use the ClickHouse server's
  timezone unless you set `session_timezone` in `session_settings`.

### Not available, and what to do instead

| pg_clickhouse feature | Instead |
|---|---|
| Foreign tables: `SELECT`, `INSERT`, `UPDATE`, `DELETE`, `TRUNCATE`, `COPY` | `ch_query` for reads, `ch_exec` for writes and DDL |
| `IMPORT FOREIGN SCHEMA` | Wrap a query in a MySQL view: `CREATE VIEW v AS SELECT jt.* FROM JSON_TABLE(ch_query('...'), ...) AS jt`. Each use runs the whole ClickHouse query, so put the filters in the ClickHouse SQL |
| Pushdown of filters, joins, aggregates, functions and regular expressions | Write them in ClickHouse SQL inside `ch_query` |
| `dictGet` and other ClickHouse-only function shims | Call them directly in ClickHouse SQL |
| Binary (native protocol) driver, LZ4/ZSTD compression | HTTP only; responses are gzip- or zstd-compressed by ClickHouse |

## Known Limitations

These come from what the VillageSQL Extension Framework (VEF) offers today.
Each names the framework feature that would remove it; where a
villagesql-server issue tracks that feature, a 👍 on it helps.

- **No foreign tables.** VEF has no table or storage-handler API, so ClickHouse
  tables cannot appear as MySQL tables. Use `ch_query` with `JSON_TABLE()` and
  `ch_exec`. *Would need:* foreign tables in VEF
  ([#277](https://github.com/villagesql/villagesql-server/issues/277), [#278](https://github.com/villagesql/villagesql-server/issues/278), [#280](https://github.com/villagesql/villagesql-server/issues/280)).
- **No query pushdown.** VEF has no optimizer hook, so MySQL cannot push a
  `WHERE` clause or aggregate into a `ch_query` call; MySQL filters the rows
  after they arrive. Put filters and aggregates in the ClickHouse SQL.
  *Would need:* predicate pushdown in VEF ([#279](https://github.com/villagesql/villagesql-server/issues/279)).
- **Rows come back as JSON.** VEF functions return one value, not a row set,
  so `ch_query` returns a JSON array for `JSON_TABLE()` to unpack.
  *Would need:* set-returning extension functions ([#549](https://github.com/villagesql/villagesql-server/issues/549)).
- **Preview APIs.** The system variables, `session_settings` and the keyring
  read use VEF preview capabilities. The server needs
  `vsql_allow_preview_extensions = ON`, and a later VillageSQL release may
  require a rebuild. The extension stays below version 1.0.0 until these are
  stable. *Would need:* these capabilities promoted to the stable API
  ([#623](https://github.com/villagesql/villagesql-server/issues/623)).
- **Results are capped at 16 MiB.** That is the largest value a VEF function
  can return. A larger `ch_query` result is an error; aggregate or page the
  data in ClickHouse SQL. `ch_scalar` reads only the first row and is not
  affected. *Would need:* a larger result limit or streaming results.
- **`KILL QUERY` does not stop a request in flight.** VEF gives a function no
  way to see that its statement was killed, so the HTTP request runs until
  ClickHouse answers or `vsql_clickhouse.timeout_ms` expires. Keep
  `timeout_ms` reasonable, and kill the query on ClickHouse
  (`KILL QUERY WHERE ...`) if needed. *Would need:* a cancellation check
  exposed to extension functions.
- **A timeout does not cancel the statement.** When `timeout_ms` expires, the
  function returns an error, but ClickHouse keeps running the statement. A
  `ch_exec` that times out can still insert or change data afterwards. Check
  the result on ClickHouse before retrying a write. Setting ClickHouse's own
  `max_execution_time` in `settings` below `timeout_ms` lets ClickHouse give
  up first, but rows it inserted before stopping stay inserted.
- **One request per call.** Each call is an HTTP request, and reads the
  string system variables, which the preview API returns as copies. Calling
  `ch_*` once per row of a large MySQL table makes one ClickHouse request per
  row. Call it once per statement and let ClickHouse do the row-level work.
  Connections are reused between calls. *Would need:* cheaper per-call access
  to system variables.

## Security Considerations

- **Network access from the database server.** The functions open HTTP
  connections from the VillageSQL host to `vsql_clickhouse.host`. Only an
  account allowed to set global system variables (`SYSTEM_VARIABLES_ADMIN`)
  can change the host, port or TLS settings, so an ordinary user cannot point
  the extension at another address on your network. Treat the host setting
  like any other outbound connection from the database tier, and restrict it
  with a firewall if needed.
- **Who can query ClickHouse.** Any account that can call the functions
  queries ClickHouse as `vsql_clickhouse.user`, with that user's rights. Give
  the ClickHouse user only the grants VillageSQL users should have, for
  example read-only access through a
  [settings profile](https://clickhouse.com/docs/operations/settings/settings-profiles)
  with `readonly = 1` if nobody should write.
- **Passwords.** The password lives only in the keyring. It never appears in a
  system variable, `ch_status()` or an error message, and the extension wipes
  its copy from memory after each request. It is sent with HTTP Basic
  authentication, so use `secure = ON` on any network you do not trust.
- **TLS.** With `secure = ON`, certificates and host names are verified unless
  `tls_verify = OFF`. Leave verification on outside testing, and set
  `min_tls_version` to `TLSv1.2` or higher.
- **SQL injection.** The `sql` argument is sent to ClickHouse as written. When
  you build it from user input, quote values (for example with MySQL's
  `QUOTE()`) or validate them, just as you would for MySQL SQL.
- **Session settings.** Any user can set `vsql_clickhouse.session_settings`
  for their own connection. ClickHouse decides which settings a user may
  change; use ClickHouse
  [constraints on settings](https://clickhouse.com/docs/operations/settings/constraints-on-settings)
  to lock down the ones that matter, such as `readonly` and
  `max_execution_time`.

## Testing

The tests use the MySQL Test Runner and need a ClickHouse server on
`127.0.0.1:8123`; without one they are skipped. See [TESTING.md](TESTING.md).

## Contributing

See the [VillageSQL Contributing Guide](https://github.com/villagesql/villagesql-server/blob/main/CONTRIBUTING.md).

## Reporting Bugs and Requesting Features

Open an issue at
[github.com/villagesql/vsql-clickhouse/issues](https://github.com/villagesql/vsql-clickhouse/issues).

## Contact

- Discord: [discord.gg/KSr6whd3Fr](https://discord.gg/KSr6whd3Fr)
- GitHub Issues: [villagesql/vsql-clickhouse](https://github.com/villagesql/vsql-clickhouse/issues)

## License

GPL-2.0. See [LICENSE](LICENSE).
