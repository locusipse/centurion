-- Downgrade must never silently discard published effect evidence: an attempt
-- whose effect was durably recorded cannot be re-expressed as an attempt that
-- recorded nothing, and a reversible pair that drops recorded meaning is not
-- reversible. A database that never published a record downgrades cleanly.
create temporary table activity_effect_records_downgrade_guard (
  published_rows integer not null check (published_rows = 0)
);
insert into activity_effect_records_downgrade_guard
select count(*) from activity_effect_records;
drop table activity_effect_records_downgrade_guard;

drop trigger activity_effect_records_are_not_deleted;
drop trigger activity_effect_records_are_immutable;
drop trigger activity_effect_records_require_admitted_intent;
drop trigger activity_effect_records_attempt_matches_activity;
drop index activity_effect_records_staged_object_idx;
drop index activity_effect_records_attempt_kind_idx;
drop index activity_effect_records_activity_idx;
drop table activity_effect_records;
