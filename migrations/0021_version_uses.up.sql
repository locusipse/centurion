-- Which versions of Centurion have used the engine database, in order.
--
-- A row is added before a command opens the database, when the version differs
-- from the last row's. The last row is the version that used it last: a backup
-- is labelled with it, and only that version or a newer one can read it.
create table version_uses (
    id integer not null primary key,
    version text not null check (length(version) between 1 and 100),
    used_at timestamp not null default current_timestamp
);
