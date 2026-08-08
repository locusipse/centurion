-- Widens the last two capability pins migration 0024 deliberately left alone, and couples
-- the write capability to the effect class that carries its recovery contract.
--
-- Two literal pins are widened here:
--   tool_definitions.capability  (0024:51)  -- one literal to the two filesystem capabilities
--   tool_calls.capability        (0024:149) -- the same vocabulary, frozen into the call
--
-- 0024's header explains why it left these two pinned: keeping them was what made widening
-- the effect vocabulary safe, because every mutating tool needs a capability outside the
-- read-only literal. This migration is the change that removes that guard, so the coupling
-- the guard was standing in for has to land in the same statement.
--
-- THE COUPLING. Nothing else in the schema ties a capability to an effect class. Recovery
-- behaviour is derived mechanically from effect_class alone (0024:41-48), and the session
-- consent gate added by 0025 selects on effect_class = 'conditional_mutation' rather than on
-- the capability. A write tool registered as 'opaque_effect' -- or, worse, as the inherited
-- 'idempotent_read' -- would therefore dispatch on grant authority alone and bypass the
-- consent gate entirely while still being, in fact, a mutation. That was unreachable only
-- because the capability literal above made a write definition unregistrable. It stops being
-- unreachable here, so the two axes stop being independent here:
--
--   check (capability <> 'filesystem.workspace.write' or effect_class = 'conditional_mutation')
--
-- It is a CHECK rather than a trigger because it reads two columns of the row being written
-- and needs no json_each -- which is unavailable in CHECK -- and because both columns are
-- NOT NULL, so neither disjunct can evaluate to NULL and pass silently. The implication is
-- one-directional on purpose: 'filesystem.workspace.read' keeps admitting any of the three
-- classes, which is what 0024 established and what its regression cases assert. Widening
-- that to a bidirectional rule would retire a guard this migration has no reason to touch.
--
-- The remaining capabilities in the ADR-0040 vocabulary -- process.build, process.test,
-- process.project_script, git.local.read -- are NOT admitted here. They are execution
-- capabilities whose effect class is 'opaque_effect' and whose containment decision is
-- deferred by ADR-0040 to a later milestone; admitting them now would put a capability into
-- the registry ahead of the rule that governs it, which is the exact failure this migration
-- exists to prevent for write. workspace_grants.scopes_json (0023) already admits the full
-- vocabulary and is unchanged: a grant may NAME a capability no definition can declare, which
-- confers nothing.
--
-- Schema presence still grants nothing. No compiled definition is reconciled with the write
-- capability by this change, the tool-call admission path in src/lib/store/store.cpp pins
-- definitions.capability to the read literal in its own SQL, and 0025's consent gate stands
-- between an advertised write capability and an unconsented mutation.
--
-- Widening a CHECK requires a table rebuild, and both tables are referenced by foreign keys
-- and named by triggers on other tables, so this uses the checked deferred foreign-key
-- rebuild pattern of migrations 0015, 0020, 0023, and 0024. The runner validates
-- pragma_foreign_key_check and clears the transient deferred counter before committing.
pragma defer_foreign_keys = on;

drop trigger tool_definitions_are_immutable;
drop trigger tool_definitions_are_not_deleted;

create table tool_definitions_next (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  name text not null,
  version integer not null check (version > 0),
  effect_class text not null check (effect_class in ('idempotent_read', 'conditional_mutation', 'opaque_effect')),
  -- The two filesystem capabilities of the ADR-0040 vocabulary; see the header for why the
  -- four execution capabilities are not admitted with them.
  capability text not null check (capability in ('filesystem.workspace.read', 'filesystem.workspace.write')),
  arguments_schema_json text not null check (json_valid(arguments_schema_json)),
  result_schema_json text not null check (json_valid(result_schema_json)),
  implementation_version text not null check (length(implementation_version) between 1 and 128),
  definition_sha256 text not null check (
    length(definition_sha256) = 64 and definition_sha256 = lower(definition_sha256)
    and definition_sha256 not glob '*[^0-9a-f]*'
  ),
  limits_json text not null check (json_valid(limits_json)),
  created_at integer not null,
  -- Write authority implies the one effect class whose completion can be proven and whose
  -- dispatch the 0025 consent gate selects. See the header.
  check (capability <> 'filesystem.workspace.write' or effect_class = 'conditional_mutation'),
  unique (name, version),
  unique (id, definition_sha256)
);

insert into tool_definitions_next (
  id, name, version, effect_class, capability, arguments_schema_json, result_schema_json,
  implementation_version, definition_sha256, limits_json, created_at
)
select
  id,
  name,
  version,
  effect_class,
  capability,
  arguments_schema_json,
  result_schema_json,
  implementation_version,
  definition_sha256,
  limits_json,
  created_at
from tool_definitions;

drop table tool_definitions;

-- tool_definitions is named by tool_calls_validate_lineage, a trigger on another table, so a
-- modern ALTER TABLE RENAME would reparse that trigger against a tool_definitions that does not
-- exist between the drop above and the rename below and fail. See the same note in
-- 0024_multi_tool_effect_classes.up.sql and the rule in migrations/README.md: the stored DDL
-- keeps the quoted name, which is textual only.
pragma legacy_alter_table = on;
alter table tool_definitions_next rename to tool_definitions;
pragma legacy_alter_table = off;

create trigger tool_definitions_are_immutable before update on tool_definitions
begin
  select raise(abort, 'tool definitions are immutable');
end;

create trigger tool_definitions_are_not_deleted before delete on tool_definitions
begin
  select raise(abort, 'tool definitions are durable compiled evidence');
end;

drop trigger tool_calls_validate_lineage;
drop trigger tool_calls_validate_generalized_lineage;
drop trigger tool_calls_frozen_fields_are_immutable;
drop trigger tool_calls_generalized_fields_are_immutable;
drop trigger tool_calls_validate_transition;
drop trigger tool_calls_validate_retention_update;
drop trigger terminal_tool_calls_keep_result;
drop trigger tool_calls_require_explicit_retention_delete;
drop index tool_calls_recovery_idx;
drop index tool_calls_retention_idx;
drop index tool_calls_turn_batch_position_idx;

create table tool_calls_next (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  session_id text not null references agent_sessions (id) on delete restrict,
  model_attempt_id text not null references model_attempts (id) on delete restrict,
  call_key text not null check (length(call_key) between 1 and 512),
  tool_definition_id text not null references tool_definitions (id) on delete restrict,
  tool_snapshot_id text not null references agent_tool_snapshots (id) on delete restrict,
  tool_name text not null check (length(tool_name) between 1 and 128),
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_revision integer not null check (workspace_revision > 0),
  workspace_grant_id text not null references workspace_grants (id) on delete restrict,
  grant_revision integer not null check (grant_revision > 0),
  effect_class text not null check (effect_class in ('idempotent_read', 'conditional_mutation', 'opaque_effect')),
  -- The same widened vocabulary as tool_definitions.capability, frozen into the call at
  -- admission. tool_calls_validate_lineage additionally requires it to equal the definition's,
  -- so the coupling below is enforced twice over on a call: once against its own row and once
  -- against the registry row it names.
  capability text not null check (capability in ('filesystem.workspace.read', 'filesystem.workspace.write')),
  status text not null check (status in (
    'tool_call_accepted', 'tool_pending', 'tool_dispatched', 'tool_succeeded', 'tool_failed'
  )),
  arguments_json text not null check (json_valid(arguments_json) and length(cast(arguments_json as blob)) <= 16384),
  arguments_sha256 text not null check (
    length(arguments_sha256) = 64 and arguments_sha256 = lower(arguments_sha256)
    and arguments_sha256 not glob '*[^0-9a-f]*'
  ),
  generation integer not null default 1 check (generation > 0),
  provider_call_id text check (provider_call_id is null or length(provider_call_id) between 1 and 512),
  dispatch_evidence_json text check (dispatch_evidence_json is null or json_valid(dispatch_evidence_json)),
  result_json text check (result_json is null or (json_valid(result_json) and length(cast(result_json as blob)) <= 393216)),
  result_sha256 text check (
    result_sha256 is null
    or (
      length(result_sha256) = 64 and result_sha256 = lower(result_sha256)
      and result_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  error_json text check (error_json is null or (json_valid(error_json) and length(cast(error_json as blob)) <= 16384)),
  authorization_json text not null check (json_valid(authorization_json)),
  reconciliation_policy_json text not null check (json_valid(reconciliation_policy_json)),
  retention_status text not null default 'retained' check (retention_status in ('retained', 'archive_eligible', 'archived')),
  audit_hold integer not null default 0 check (audit_hold in (0, 1)),
  started_at integer not null,
  completed_at integer,
  -- Migration 0016 added these five by ALTER TABLE, and its downgrade drops them by name in
  -- reverse order. They are declared last, in that same order, so the downgrade path is
  -- unchanged by this rebuild.
  record_version integer not null default 1 check (record_version in (1, 2)),
  turn_id text references agent_turns (id) on delete restrict,
  input_checkpoint_id text references agent_turn_checkpoints (id) on delete restrict,
  batch_ordinal integer check (batch_ordinal > 0),
  batch_position integer check (batch_position > 0),
  unique (session_id, call_key),
  -- The same one-directional coupling declared on tool_definitions. Declared here too rather
  -- than left to the lineage trigger, because the trigger is BEFORE INSERT on this table and
  -- a column constraint is what survives a future rebuild that narrows the trigger.
  check (capability <> 'filesystem.workspace.write' or effect_class = 'conditional_mutation'),
  check (
    (
      status in ('tool_call_accepted', 'tool_pending') and dispatch_evidence_json is null
      and result_json is null and result_sha256 is null and error_json is null and completed_at is null
    )
    or (
      status = 'tool_dispatched' and dispatch_evidence_json is not null
      and result_json is null and result_sha256 is null and error_json is null and completed_at is null
    )
    or (
      status = 'tool_succeeded' and dispatch_evidence_json is not null
      and result_json is not null and result_sha256 is not null and error_json is null and completed_at is not null
    )
    or (
      status = 'tool_failed' and result_json is null and result_sha256 is null
      and error_json is not null and completed_at is not null
    )
  )
);

insert into tool_calls_next (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, generation, provider_call_id, dispatch_evidence_json,
  result_json, result_sha256, error_json, authorization_json, reconciliation_policy_json,
  retention_status, audit_hold, started_at, completed_at, record_version, turn_id,
  input_checkpoint_id, batch_ordinal, batch_position
)
select
  id,
  session_id,
  model_attempt_id,
  call_key,
  tool_definition_id,
  tool_snapshot_id,
  tool_name,
  workspace_id,
  workspace_revision,
  workspace_grant_id,
  grant_revision,
  effect_class,
  capability,
  status,
  arguments_json,
  arguments_sha256,
  generation,
  provider_call_id,
  dispatch_evidence_json,
  result_json,
  result_sha256,
  error_json,
  authorization_json,
  reconciliation_policy_json,
  retention_status,
  audit_hold,
  started_at,
  completed_at,
  record_version,
  turn_id,
  input_checkpoint_id,
  batch_ordinal,
  batch_position
from tool_calls;

drop table tool_calls;

-- tool_calls is named by workspaces_fence_active_tool_calls and by
-- tool_call_attempts_require_next_ordinal, both triggers on other tables, so the same legacy
-- rename applies here as above.
pragma legacy_alter_table = on;
alter table tool_calls_next rename to tool_calls;
pragma legacy_alter_table = off;

create index tool_calls_recovery_idx on tool_calls (status, started_at, id)
where status not in ('tool_succeeded', 'tool_failed');
create index tool_calls_retention_idx on tool_calls (retention_status, audit_hold, completed_at)
where status in ('tool_succeeded', 'tool_failed');
create unique index tool_calls_turn_batch_position_idx
on tool_calls (turn_id, batch_ordinal, batch_position)
where record_version = 2;

create trigger tool_calls_validate_lineage
before insert on tool_calls
when
  not exists (
    select 1
    from model_attempts
    inner join agent_tool_snapshots on agent_tool_snapshots.id = new.tool_snapshot_id
    inner join agent_tool_snapshot_entries
      on agent_tool_snapshots.id = agent_tool_snapshot_entries.snapshot_id
    inner join tool_definitions on tool_definitions.id = new.tool_definition_id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      model_attempts.id = new.model_attempt_id and model_attempts.session_id = new.session_id
      and agent_tool_snapshots.session_id = new.session_id
      and agent_tool_snapshots.workspace_id = new.workspace_id
      and agent_tool_snapshots.workspace_revision = new.workspace_revision
      and agent_tool_snapshots.workspace_grant_id = new.workspace_grant_id
      and agent_tool_snapshots.grant_revision = new.grant_revision
      and agent_tool_snapshot_entries.tool_definition_id = new.tool_definition_id
      and tool_definitions.name = new.tool_name and tool_definitions.effect_class = new.effect_class
      and tool_definitions.capability = new.capability and workspace_grants.workspace_id = new.workspace_id
  )
begin
  select raise(abort, 'tool call has invalid agent, definition, or workspace lineage');
end;

create trigger tool_calls_validate_generalized_lineage
before insert on tool_calls
when
  (new.record_version = 1 and (
    new.turn_id is not null or new.input_checkpoint_id is not null
    or new.batch_ordinal is not null or new.batch_position is not null
  ))
  or (new.record_version = 2 and (
    new.turn_id is null or new.input_checkpoint_id is null
    or new.batch_ordinal is null or new.batch_position is null
    or not exists (
      select 1 from agent_turn_checkpoints
      where
        agent_turn_checkpoints.id = new.input_checkpoint_id
        and agent_turn_checkpoints.turn_id = new.turn_id
    )
    or not exists (
      select 1 from model_attempts
      where
        model_attempts.id = new.model_attempt_id and model_attempts.turn_id = new.turn_id
        and model_attempts.record_version = 2
    )
  ))
begin
  select raise(abort, 'tool call version and generalized lineage disagree');
end;

create trigger tool_calls_frozen_fields_are_immutable
before update on tool_calls
when
  old.id is not new.id or old.session_id is not new.session_id or old.model_attempt_id is not new.model_attempt_id
  or old.call_key is not new.call_key or old.tool_definition_id is not new.tool_definition_id
  or old.tool_snapshot_id is not new.tool_snapshot_id or old.tool_name is not new.tool_name
  or old.workspace_id is not new.workspace_id or old.workspace_revision is not new.workspace_revision
  or old.workspace_grant_id is not new.workspace_grant_id or old.grant_revision is not new.grant_revision
  or old.effect_class is not new.effect_class or old.capability is not new.capability
  or old.arguments_json is not new.arguments_json or old.arguments_sha256 is not new.arguments_sha256
  or old.provider_call_id is not new.provider_call_id or old.authorization_json is not new.authorization_json
  or old.reconciliation_policy_json is not new.reconciliation_policy_json or old.started_at is not new.started_at
begin
  select raise(abort, 'tool call identity and authority are immutable');
end;

create trigger tool_calls_generalized_fields_are_immutable
before update on tool_calls
when
  old.record_version is not new.record_version or old.turn_id is not new.turn_id
  or old.input_checkpoint_id is not new.input_checkpoint_id
  or old.batch_ordinal is not new.batch_ordinal or old.batch_position is not new.batch_position
begin
  select raise(abort, 'tool call generalized lineage is immutable');
end;

create trigger tool_calls_validate_transition
before update on tool_calls
when
  new.generation < old.generation
  or not (
    (old.status = 'tool_call_accepted' and new.status in ('tool_pending', 'tool_failed'))
    or (old.status = 'tool_pending' and new.status in ('tool_dispatched', 'tool_failed'))
    or (old.status = 'tool_dispatched' and new.status in ('tool_succeeded', 'tool_failed'))
    or old.status = new.status
  )
begin
  select raise(abort, 'illegal tool call transition or stale generation');
end;

create trigger tool_calls_validate_retention_update
before update on tool_calls
when
  (new.retention_status = 'archived' and new.audit_hold <> 0)
  or (
    old.retention_status is not new.retention_status
    and (
      old.status not in ('tool_succeeded', 'tool_failed')
      or old.audit_hold <> 0
      or exists (
        select 1
        from agent_sessions
        inner join workflow_runs as owning_run on agent_sessions.run_id = owning_run.id
        inner join workflow_runs as root_run on owning_run.root_run_id = root_run.id
        where
          agent_sessions.id = old.session_id
          and (
            agent_sessions.status = 'running'
            or owning_run.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
            or root_run.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
          )
      )
      or not (
        (old.retention_status = 'retained' and new.retention_status = 'archive_eligible')
        or (old.retention_status = 'archive_eligible' and new.retention_status = 'archived')
      )
    )
  )
  or (
    old.audit_hold is not new.audit_hold
    and old.status not in ('tool_succeeded', 'tool_failed')
  )
begin
  select raise(abort, 'tool call retention transition is protected or illegal');
end;

create trigger terminal_tool_calls_keep_result
before update on tool_calls
when
  old.status in ('tool_succeeded', 'tool_failed')
  and (
    new.status is not old.status or new.generation is not old.generation
    or new.dispatch_evidence_json is not old.dispatch_evidence_json
    or new.result_json is not old.result_json or new.result_sha256 is not old.result_sha256
    or new.error_json is not old.error_json or new.completed_at is not old.completed_at
  )
begin
  select raise(abort, 'terminal tool result is immutable');
end;

create trigger tool_calls_require_explicit_retention_delete
before delete on tool_calls
when old.retention_status <> 'archived' or old.audit_hold <> 0
begin
  select raise(abort, 'tool call is protected by retention lineage');
end;
