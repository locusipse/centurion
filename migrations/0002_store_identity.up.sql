-- Centurion's own store (ADR-0094 section 0): which engine database the store
-- belongs to.
--
-- One row, written by the first writer: the real path of the engine database
-- it was opened for. Every later open compares it with the engine database it
-- is told to serve. It is text for a person to read; nothing joins it to a
-- table of the engine's database.
create table store_identity (
    id integer not null primary key check (id = 1),
    engine_database text not null check (length(engine_database) between 1 and 4096)
);
