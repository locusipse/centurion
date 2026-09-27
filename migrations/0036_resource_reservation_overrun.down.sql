-- Reverses 0036. The column's CHECK names only itself, so SQLite (3.35+)
-- drops it cleanly. The settled usage itself is kept; only the marker that it
-- exceeded the reservation is lost.
alter table activity_attempt_resource_reservations
drop column overran;
