-- Which versions of Centurion have written the engine database.
--
-- A version adds its row once, before it first writes the database. A backup is
-- labelled with the newest version recorded: only that version or a newer one
-- can be sure to read it.
create table version_uses (
    id integer not null primary key,
    version text not null check (length(version) between 1 and 100),
    used_at timestamp not null default current_timestamp
);

-- A random mark of this store, given once. Backups carry it: the times two
-- files were first migrated may be the same second.
create table store_marks (
    id integer not null primary key,
    value text not null check (length(value) = 32)
);

insert into store_marks (value) values (lower(hex(randomblob(16))));
