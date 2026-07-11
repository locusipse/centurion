# SQLite Migrations

Reversible, sequential SQLite schema migrations for Centurion's durable state
live here. The layout follows the SQLx convention used by Pensum.

## Naming

Use zero-padded, monotonic versions with a descriptive name:

```text
migrations/
  0001_initial_schema.up.sql
  0001_initial_schema.down.sql
  0002_activity_reconciliation.up.sql
  0002_activity_reconciliation.down.sql
```

Create a pair with SQLx CLI:

```sh
sqlx migrate add --source migrations --reversible --sequential <name>
```

Apply, inspect, or revert migrations with:

```sh
sqlx migrate run --source migrations
sqlx migrate info --source migrations
sqlx migrate revert --source migrations
```

The database URL must select SQLite when invoking SQLx CLI.

## Rules

- Every version has exactly one `.up.sql` and one `.down.sql` file with the same
  zero-padded version and description.
- Up migrations apply in ascending version order.
- Revert applies the matching down migration for the latest applied version.
- The down migration reverses only its paired up migration and must work when it
  is the latest applied version.
- Each direction runs inside a transaction unless SQLite requires a documented
  exception.
- Applied migration contents are immutable. Correcting an applied schema uses a
  new reversible migration pair.
- Sequence gaps, checksum mismatches, missing pairs, and a missing applied file
  are errors.
- Both directions must be exercised by migration tests.

SQLx-compatible migration metadata lives in the tool-owned `_sqlx_migrations`
table and records applied version, description, SHA-384 checksum, success, and
execution time. The daemon's built-in `centurion.store` runner owns startup
migration and uses the same files, metadata schema, and checksum bytes as SQLx
CLI. Operators may still use `sqlx migrate info`, `run`, and `revert` directly
for inspection and deployment workflows.
