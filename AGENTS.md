# AGENTS.md

This file provides guidance to AI coding assistants when working with code in this repository.

**Note**: Also check `AGENTS.local.md` for additional local development instructions when present.

## Project Overview

`vsql_clickhouse` is a VillageSQL extension that sends ClickHouse SQL to a
ClickHouse server over its HTTP interface and returns the result to MySQL. It
is a port of the PostgreSQL extension
[pg_clickhouse](https://github.com/ClickHouse/pg_clickhouse), narrowed to what
the VillageSQL Extension Framework (VEF) supports: there are no foreign tables
and no planner pushdown, so the caller writes ClickHouse SQL directly and
unpacks rows with `JSON_TABLE()`.

## Functions

| Function | Returns | Purpose |
|---|---|---|
| `ch_query(sql)` | STRING (JSON array of row objects) | Run a query, return every row |
| `ch_scalar(sql)` | STRING | Run a query, return the first column of the first row |
| `ch_exec(sql)` | INT | Run DDL or DML, return rows written |
| `ch_server_version()` | STRING | ClickHouse server version, `major.minor.patch` |
| `ch_status()` | STRING (JSON) | Effective configuration and server version |

All return NULL for a NULL argument. None is deterministic: they read remote data.

## Configuration

Global system variables under `vsql_clickhouse.` hold the connection (host,
port, database, user, TLS, timeouts, result cap, default ClickHouse settings).
The password is never a variable: it is read from the server keyring by id.
The session variable `vsql_clickhouse.session_settings` adds per-connection
ClickHouse settings in `'key value, key value'` form.

These use VEF **preview** capabilities (`preview/sys_var.h`,
`preview/session_var.h`, `preview/keyring.h`), so the server needs
`vsql_allow_preview_extensions=ON`, and the extension stays below version 1.0.0.

## Build System

```bash
export VillageSQL_BUILD_DIR=/path/to/villagesql/build
./build.sh
```

`build.sh` runs `cmake`, `cmake --build` and `cmake --install`. The only
dependency is libcurl, found with `find_package(CURL)`. The build produces
`vsql_clickhouse.veb`.

## Layout

- `src/clickhouse.cc` - all functions, system variables and registration
- `manifest.json` - extension metadata; the only place the version lives
- `CMakeLists.txt`, `cmake/FindVillageSQL.cmake` - build
- `mysql-test/t/`, `mysql-test/r/` - MTR tests and recorded results
- `mysql-test/include/have_clickhouse.inc` - skips a test when no ClickHouse
  answers; tests source it as `../include/have_clickhouse.inc`

## Conventions

- Typed C++ API only: `<villagesql/vsql.h>` plus the preview headers above.
  Never include headers from an `abi/` directory.
- Function names use the `ch_` prefix.
- Errors from ClickHouse become SQL errors via `out.error()`; results are never
  silently truncated.
- Every source file carries the GPL-2.0 copyright header used in `src/`.

## Testing

Tests need a ClickHouse server on `localhost:8123`, for example:

```bash
docker run -d --name ch-test -p 8123:8123 -e CLICKHOUSE_SKIP_USER_SETUP=1 clickhouse/clickhouse-server
cd "$VillageSQL_BUILD_DIR/mysql-test"
perl mysql-test-run.pl --suite=/absolute/path/to/vsql-clickhouse/mysql-test
```

Regenerate results with `--record`; never edit `.result` files by hand.
