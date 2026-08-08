-- Restores the migration-0011 tool registry and tool-call CHECK constraints, and the
-- migration-0013/0014 single-definition snapshot-entry guard.
--
-- This downgrade fails closed, on the rule migration 0023 established for
-- workspace_grants.scopes_json: it refuses while any row carries a widened value rather than
-- rewriting that row to fit the narrower CHECK. Four pins are guarded, each with its own
-- diagnostic, and a refusal changes nothing at all -- every guard runs before the first
-- schema statement below.
--
-- Every guard counts ALL rows, not only live or active ones. The restored CHECKs are column
-- constraints and apply to terminal, archived, and revoked rows too, so an active-only guard
-- would pass here and then fail partway through the rebuild with a constraint error no
-- operator could attribute to a column.
--
-- raise() accepts only a string literal, so no diagnostic can carry its own count or a row id.
-- The inspection query for each pin sits in the comment above its guard. The first violated
-- pin aborts the transaction, so an operator holding several widened shapes sees them one at
-- a time.
--
-- The two tool_calls pins are the hard case and their consequence is accepted rather than
-- engineered around. A historical tool call is audit evidence: it cannot be revoked, retired,
-- or cleared, and tool_calls_frozen_fields_are_immutable refuses any update to either column.
-- So once a call has been recorded under a widened effect class or a second tool's name, this
-- downgrade can never succeed again on that database, and their diagnostics say the value is
-- durable rather than implying an operator action that would clear it.
--
-- The two tool_calls pins are therefore checked FIRST, ahead of the two clearable ones. The
-- order is the point: an operator told to clear a widened definition or snapshot entry, who
-- then discovers a historical call blocks the downgrade permanently anyway, was sent to do
-- work that could never have helped. The permanent obstruction is reported before any
-- clearable one.
--
--   select id, session_id, status, effect_class from tool_calls
--   where effect_class <> 'idempotent_read';
create temporary table migration_0024_downgrade_guard (
  pin text not null,
  widened integer not null
);

create temporary trigger migration_0024_refuse_widened_call_effects
before insert on migration_0024_downgrade_guard
when new.pin = 'tool_calls.effect_class' and new.widened > 0
begin
  select raise(abort, 'downgrade refused: tool_calls.effect_class is durable audit evidence and cannot be cleared');
end;

--   select id, session_id, status, tool_name from tool_calls
--   where tool_name <> 'workspace.read_file.v1';
create temporary trigger migration_0024_refuse_widened_call_names
before insert on migration_0024_downgrade_guard
when new.pin = 'tool_calls.tool_name' and new.widened > 0
begin
  select raise(abort, 'downgrade refused: tool_calls.tool_name is durable audit evidence and cannot be cleared');
end;

--   select id, name, version, effect_class from tool_definitions
--   where effect_class <> 'idempotent_read';
create temporary trigger migration_0024_refuse_widened_definition_effects
before insert on migration_0024_downgrade_guard
when new.pin = 'tool_definitions.effect_class' and new.widened > 0
begin
  select raise(abort, 'downgrade refused: tool_definitions.effect_class holds a widened effect class; see migration 0024');
end;

-- The snapshot-entry pin is guarded on the same rule even though it is a trigger rather than a
-- column, because the restored trigger would otherwise be a lie: it is BEFORE INSERT, so it
-- never revalidates the rows already present, and snapshot entries are immutable and
-- undeletable. A database holding a multi-tool snapshot would come back reading as
-- single-tool-only while still containing a snapshot the restored guard would have refused.
--
--   select snapshot_id, ordinal, tool_definition_id, definition_sha256 from agent_tool_snapshot_entries
--   where ordinal <> 1 or tool_definition_id <> '019e0000-0000-7000-8000-000000000001'
--     or definition_sha256 <> '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874';
create temporary trigger migration_0024_refuse_multi_tool_snapshots
before insert on migration_0024_downgrade_guard
when new.pin = 'agent_tool_snapshot_entries' and new.widened > 0
begin
  select raise(abort, 'downgrade refused: agent_tool_snapshot_entries holds a snapshot outside the single pinned tool');
end;

insert into migration_0024_downgrade_guard (pin, widened)
select
  'tool_calls.effect_class' as pin,
  count(*) as widened
from tool_calls
where effect_class <> 'idempotent_read';

insert into migration_0024_downgrade_guard (pin, widened)
select
  'tool_calls.tool_name' as pin,
  count(*) as widened
from tool_calls
where tool_name <> 'workspace.read_file.v1';

insert into migration_0024_downgrade_guard (pin, widened)
select
  'tool_definitions.effect_class' as pin,
  count(*) as widened
from tool_definitions
where effect_class <> 'idempotent_read';

insert into migration_0024_downgrade_guard (pin, widened)
select
  'agent_tool_snapshot_entries' as pin,
  count(*) as widened
from agent_tool_snapshot_entries
where
  ordinal <> 1
  or tool_definition_id <> '019e0000-0000-7000-8000-000000000001'
  or definition_sha256 <> '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874';

drop trigger migration_0024_refuse_multi_tool_snapshots;
drop trigger migration_0024_refuse_widened_call_names;
drop trigger migration_0024_refuse_widened_call_effects;
drop trigger migration_0024_refuse_widened_definition_effects;
drop table migration_0024_downgrade_guard;

pragma defer_foreign_keys = on;

drop trigger tool_definitions_are_immutable;
drop trigger tool_definitions_are_not_deleted;

create table tool_definitions_prior (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  name text not null,
  version integer not null check (version > 0),
  effect_class text not null check (effect_class = 'idempotent_read'),
  capability text not null check (capability = 'filesystem.workspace.read'),
  arguments_schema_json text not null check (json_valid(arguments_schema_json)),
  result_schema_json text not null check (json_valid(result_schema_json)),
  implementation_version text not null check (length(implementation_version) between 1 and 128),
  definition_sha256 text not null check (
    length(definition_sha256) = 64 and definition_sha256 = lower(definition_sha256)
    and definition_sha256 not glob '*[^0-9a-f]*'
  ),
  limits_json text not null check (json_valid(limits_json)),
  created_at integer not null,
  unique (name, version),
  unique (id, definition_sha256)
);

insert into tool_definitions_prior (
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

-- See the matching note in 0024_multi_tool_effect_classes.up.sql: triggers on other tables name
-- tool_definitions, so the rename must not reparse and rewrite schema references.
pragma legacy_alter_table = on;
alter table tool_definitions_prior rename to tool_definitions;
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

create table tool_calls_prior (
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
  tool_name text not null check (tool_name = 'workspace.read_file.v1'),
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_revision integer not null check (workspace_revision > 0),
  workspace_grant_id text not null references workspace_grants (id) on delete restrict,
  grant_revision integer not null check (grant_revision > 0),
  effect_class text not null check (effect_class = 'idempotent_read'),
  capability text not null check (capability = 'filesystem.workspace.read'),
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
  record_version integer not null default 1 check (record_version in (1, 2)),
  turn_id text references agent_turns (id) on delete restrict,
  input_checkpoint_id text references agent_turn_checkpoints (id) on delete restrict,
  batch_ordinal integer check (batch_ordinal > 0),
  batch_position integer check (batch_position > 0),
  unique (session_id, call_key),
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

insert into tool_calls_prior (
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

pragma legacy_alter_table = on;
alter table tool_calls_prior rename to tool_calls;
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

drop trigger agent_tool_snapshot_entries_validate_exact_authority;

create trigger agent_tool_snapshot_entries_validate_exact_authority
before insert on agent_tool_snapshot_entries
when
  new.ordinal <> 1
  or new.tool_definition_id <> '019e0000-0000-7000-8000-000000000001'
  or new.definition_sha256 <> '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874'
  or not exists (
    select 1
    from agent_tool_snapshots
    inner join agent_sessions on agent_tool_snapshots.session_id = agent_sessions.id
    inner join agent_context_snapshots on agent_sessions.context_snapshot_id = agent_context_snapshots.id
    inner join console_sessions on agent_context_snapshots.console_session_id = console_sessions.id
    inner join workspace_grants on agent_tool_snapshots.workspace_grant_id = workspace_grants.id
    inner join workspaces on agent_tool_snapshots.workspace_id = workspaces.id
    where
      agent_tool_snapshots.id = new.snapshot_id
      and agent_tool_snapshots.workspace_id is not null
      and workspaces.revision = agent_tool_snapshots.workspace_revision
      and workspaces.status = 'active'
      and workspace_grants.workspace_id = agent_tool_snapshots.workspace_id
      and workspace_grants.revision = agent_tool_snapshots.grant_revision
      and workspace_grants.status = 'active'
      and console_sessions.owner_principal = workspace_grants.principal
      and (workspace_grants.expires_at is null or workspace_grants.expires_at > agent_tool_snapshots.created_at)
  )
begin
  select raise(abort, 'agent tool snapshot entry lacks exact authorized lineage');
end;
