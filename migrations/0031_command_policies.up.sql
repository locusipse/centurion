-- The validated command policy, projected durably at startup, so an execution
-- records the exact revision it was admitted against (plan 1047 task 5793).
--
-- Migration 0029 stored `policy_entry_name` and `policy_digest` on every
-- execution with no table behind them, noting that the reference arrives here.
-- This is that table.
--
-- A row is one REVISION of one entry: immutable, identified by the digest of
-- its frozen content. Re-projecting an unchanged policy recovers the same row
-- rather than minting a second, and a changed policy under the same name
-- becomes a NEW revision. Executions keep pointing at the revision they ran
-- under, which is what lets an audit prove what the rules WERE rather than
-- what they are now.
create table command_policies (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  entry_name text not null check (length(entry_name) between 1 and 256),
  -- Monotonic within an entry, so an operator can say "revision 3" without
  -- quoting a digest. Identity is still the digest; this is for humans.
  revision integer not null check (revision > 0),
  digest text not null check (
    length(digest) = 64
    and digest = lower(digest)
    and digest not glob '*[^0-9a-f]*'
  ),
  -- The frozen entry itself, so a reader can see what was admitted without
  -- the configuration file that produced it.
  content_json text not null check (json_valid(content_json)),
  recorded_at integer not null,
  -- Content decides identity: the same policy projected twice is one row.
  unique (entry_name, digest),
  unique (entry_name, revision)
);

create index command_policies_entry on command_policies (entry_name, revision);

-- A revision never changes. Editing one in place would rewrite the rules that
-- past executions were admitted under, which is the one thing this table
-- exists to make impossible.
create trigger command_policies_are_immutable
before update on command_policies
begin
  select raise(abort, 'a command policy revision is immutable; project a new revision');
end;

-- SQLite cannot add a foreign key to an existing table, so the reference
-- promised by migration 0029 is enforced by trigger instead. The effect is the
-- same one a REFERENCES clause would have had: an execution may not name a
-- policy revision that was never projected.
create trigger command_executions_require_a_projected_policy
before insert on command_executions
when
  not exists (
    select 1 from command_policies
    where
      command_policies.entry_name = new.policy_entry_name
      and command_policies.digest = new.policy_digest
  )
begin
  select raise(abort, 'command execution names a policy revision that was never projected');
end;

-- A projected revision may not be deleted while an execution points at it,
-- for the same reason: the rules an execution ran under must stay readable.
create trigger command_policies_stay_while_referenced
before delete on command_policies
when
  exists (
    select 1 from command_executions
    where
      command_executions.policy_entry_name = old.entry_name
      and command_executions.policy_digest = old.digest
  )
begin
  select raise(abort, 'a command policy revision with recorded executions cannot be deleted');
end;
