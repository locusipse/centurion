-- Removes the conditional-mutation evidence table.
--
-- This downgrade fails closed while any evidence row exists, on the rule migrations 0023,
-- 0024, and 0026 established. The asymmetry with 0025 is deliberate and is the difference
-- between permission and proof: dropping a consent row removes only permission to proceed, and
-- an operator can consent again. Dropping an evidence row destroys the only thing that can
-- decide whether a write already happened. Nothing reconstructs it -- the digests were computed
-- against a filesystem state that no longer exists to be re-measured.
--
-- TWO GUARDS, and they are not the same obstruction wearing two hats.
--
-- The first counts evidence whose owning call has not reached a terminal result. Taking the
-- downgrade past one of these converts a mutation that recovery could have PROVEN into one
-- that fails closed forever, which is a live safety regression rather than a loss of history.
-- No operator action clears it directly: the row can only leave this state by being resolved,
-- which requires the recovery path this downgrade is removing. It is checked first for that
-- reason.
--
-- The second counts every remaining row. Unlike 0024's and 0026's pins this one IS clearable,
-- and saying so precisely matters: evidence has no retention lifecycle of its own and cascades
-- from tool_calls, so an operator who genuinely wants this downgrade reaches it by letting the
-- ordinary retention pipeline advance those calls to 'archived' and delete them. That is a
-- deliberate, audited disposal of tool-call history and it is the only route. There is no way
-- to discard the evidence while keeping the calls.
--
-- Both guards count ALL rows rather than only recent ones, and both run before the first schema
-- statement, so a refusal changes nothing. raise() accepts only a string literal, so no
-- diagnostic can carry its own count; the inspection query for each sits above its guard.
--
--   select mutations.tool_call_id, mutations.dispatch_generation, tool_calls.status
--   from workspace_mutations as mutations
--   join tool_calls on mutations.tool_call_id = tool_calls.id
--   where tool_calls.status not in ('tool_succeeded', 'tool_failed');
create temporary table migration_0027_downgrade_guard (
  pin text not null,
  present integer not null
);

create temporary trigger migration_0027_refuse_unrecovered_mutations
before insert on migration_0027_downgrade_guard
when new.pin = 'workspace_mutations.in_flight' and new.present > 0
begin
  select raise(abort, 'downgrade refused: an in-flight conditional mutation would lose the proof that recovers it');
end;

--   select tool_call_id, dispatch_generation, recovery_resolution from workspace_mutations;
create temporary trigger migration_0027_refuse_recorded_mutations
before insert on migration_0027_downgrade_guard
when new.pin = 'workspace_mutations.recorded' and new.present > 0
begin
  select raise(abort, 'downgrade refused: recorded mutation evidence is unreconstructable and cascades only from tool_calls');
end;

insert into migration_0027_downgrade_guard (pin, present)
select
  'workspace_mutations.in_flight' as pin,
  count(*) as present
from workspace_mutations
inner join tool_calls on workspace_mutations.tool_call_id = tool_calls.id
where tool_calls.status not in ('tool_succeeded', 'tool_failed');

insert into migration_0027_downgrade_guard (pin, present)
select
  'workspace_mutations.recorded' as pin,
  count(*) as present
from workspace_mutations;

drop trigger migration_0027_refuse_unrecovered_mutations;
drop trigger migration_0027_refuse_recorded_mutations;
drop table migration_0027_downgrade_guard;

drop trigger workspace_mutations_are_deleted_only_with_their_call;
drop trigger workspace_mutations_resolution_is_single_assignment;
drop trigger workspace_mutations_redispatch_keeps_target;
drop trigger workspace_mutations_fence_redispatch;
drop trigger workspace_mutations_validate_call;
drop index workspace_mutations_reconciliation_idx;
drop table workspace_mutations;
