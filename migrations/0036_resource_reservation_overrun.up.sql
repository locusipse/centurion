-- Marks a byte reservation settled above what it reserved (decision 1154,
-- task 6942).
--
-- A worker completion must fit its reservation (task 6941 refuses one that
-- does not), but a PROVEN outcome accepted by recovery describes an effect
-- that already happened: refusing it would park the activity forever, and
-- skipping the settlement hid the real size. Recovery therefore settles the
-- actual consumption and says so here, as ADR-0070 does for tokens. The
-- default is 0: every existing settlement stayed within its reservation, the
-- only kind the store has been able to record.
alter table activity_attempt_resource_reservations
add column overran integer not null default 0 check (overran in (0, 1));
