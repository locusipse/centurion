-- Canonical registered-workspace authority and durable tool lineage accepted by ADR-0020.
create table workspaces (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  run_id text references workflow_runs (id) on delete restrict,
  kind text not null check (kind in ('registered_root', 'checkout', 'worktree')),
  workspace_key text not null unique check (length(workspace_key) between 1 and 512),
  display_name text check (display_name is null or length(display_name) between 1 and 256),
  canonical_host_path text not null check (length(cast(canonical_host_path as blob)) between 1 and 16384),
  canonical_daemon_path text not null check (length(cast(canonical_daemon_path as blob)) between 1 and 16384),
  mount_mode text not null check (mount_mode in ('read_only', 'read_write')),
  registration_mode text not null check (registration_mode in ('host_native', 'installed_stack')),
  revision integer not null default 1 check (revision > 0),
  repository_origin text,
  checkout_policy_json text not null default '{}' check (json_valid(checkout_policy_json)),
  credential_refs_json text not null default '[]' check (json_valid(credential_refs_json)),
  artifact_policy_json text not null default '{}' check (json_valid(artifact_policy_json)),
  branch text,
  base_sha text,
  head_sha text,
  dirty integer check (dirty is null or dirty in (0, 1)),
  status text not null check (status in ('registering', 'active', 'unavailable', 'disabling', 'disabled')),
  created_at integer not null,
  updated_at integer not null,
  released_at integer,
  check (kind = 'registered_root' or run_id is not null),
  check ((status = 'disabled') = (released_at is not null)),
  check (updated_at >= created_at and (released_at is null or released_at >= created_at))
);

create index workspaces_run_kind_idx on workspaces (run_id, kind)
where run_id is not null;
create index workspaces_status_updated_idx on workspaces (status, updated_at, id);

create trigger workspaces_keep_identity
before update on workspaces
when
  old.id is not new.id or old.run_id is not new.run_id or old.kind is not new.kind
  or old.workspace_key is not new.workspace_key or old.canonical_host_path is not new.canonical_host_path
  or old.canonical_daemon_path is not new.canonical_daemon_path or old.mount_mode is not new.mount_mode
  or old.registration_mode is not new.registration_mode
  or old.created_at is not new.created_at
begin
  select raise(abort, 'workspace identity and canonical roots are immutable');
end;

create trigger workspaces_require_next_revision
before update on workspaces
when new.revision <> old.revision + 1
begin
  select raise(abort, 'workspace update must advance revision exactly once');
end;

create trigger workspaces_validate_transition
before update on workspaces
when
  not (
    (old.status = 'registering' and new.status in ('active', 'unavailable', 'disabled'))
    or (old.status = 'active' and new.status in ('unavailable', 'disabling'))
    or (old.status = 'unavailable' and new.status in ('active', 'disabling'))
    or (old.status = 'disabling' and new.status in ('active', 'unavailable', 'disabled'))
    or (old.status = 'disabled' and new.status = 'active')
  )
begin
  select raise(abort, 'illegal workspace lifecycle transition');
end;

create trigger disabled_workspaces_are_immutable
before update on workspaces
when old.status = 'disabled' and new.status <> 'active'
begin
  select raise(abort, 'disabled workspaces may only reactivate during stack compensation');
end;

create table workspace_grants (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  workspace_id text not null references workspaces (id) on delete restrict,
  principal text not null check (length(principal) between 1 and 1024),
  scopes_json text not null check (scopes_json = '["filesystem.workspace.read"]'),
  revision integer not null default 1 check (revision > 0),
  status text not null check (status in ('active', 'revoked')),
  created_at integer not null,
  expires_at integer,
  revoked_at integer,
  unique (id, workspace_id),
  check ((status = 'active' and revoked_at is null) or (status = 'revoked' and revoked_at is not null)),
  check (expires_at is null or expires_at > created_at)
);

create unique index workspace_grants_one_active_principal_idx
on workspace_grants (workspace_id, principal)
where status = 'active';

create trigger workspace_grants_keep_identity
before update on workspace_grants
when
  old.id is not new.id or old.workspace_id is not new.workspace_id or old.principal is not new.principal
  or old.scopes_json is not new.scopes_json or old.created_at is not new.created_at
begin
  select raise(abort, 'workspace grant identity and scope are immutable');
end;

create trigger workspace_grants_validate_transition
before update on workspace_grants
when
  new.revision <> old.revision + 1
  or not (
    (old.status = 'active' and new.status = 'revoked')
    or (old.status = 'revoked' and new.status = 'active')
  )
begin
  select raise(abort, 'workspace grant transition is invalid');
end;

create table console_session_workspaces (
  console_session_id text primary key not null references console_sessions (id) on delete restrict,
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_revision integer not null check (workspace_revision > 0),
  workspace_grant_id text not null,
  grant_revision integer not null check (grant_revision > 0),
  selected_at integer not null,
  updated_at integer not null,
  released_at integer,
  foreign key (workspace_grant_id, workspace_id) references workspace_grants (id, workspace_id) on delete restrict,
  check (updated_at >= selected_at and (released_at is null or released_at >= selected_at))
);

create index console_session_workspaces_active_workspace_idx
on console_session_workspaces (workspace_id, console_session_id)
where released_at is null;

create trigger console_session_workspaces_validate_authority
before insert on console_session_workspaces
when
  not exists (
    select 1
    from console_sessions
    inner join workspaces on workspaces.id = new.workspace_id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      console_sessions.id = new.console_session_id and console_sessions.status = 'open'
      and console_sessions.owner_principal = workspace_grants.principal
      and workspaces.status = 'active' and workspaces.revision = new.workspace_revision
      and workspace_grants.workspace_id = workspaces.id and workspace_grants.status = 'active'
      and workspace_grants.revision = new.grant_revision
      and (workspace_grants.expires_at is null or workspace_grants.expires_at > new.selected_at)
  )
begin
  select raise(abort, 'console workspace selection is not authorized');
end;

create trigger console_session_workspaces_fence_active_turn_update
before update on console_session_workspaces
when
  exists (
    select 1 from console_turns
    where
      console_turns.console_session_id = old.console_session_id
      and console_turns.status in ('accepted', 'running', 'waiting')
  )
begin
  select raise(abort, 'console workspace selection is fenced by an active turn');
end;

create trigger console_session_workspaces_fence_active_turn_delete
before delete on console_session_workspaces
when
  exists (
    select 1 from console_turns
    where
      console_turns.console_session_id = old.console_session_id
      and console_turns.status in ('accepted', 'running', 'waiting')
  )
begin
  select raise(abort, 'console workspace selection is fenced by an active turn');
end;

create trigger console_session_workspaces_validate_update
before update on console_session_workspaces
when
  new.console_session_id is not old.console_session_id
  or (
    new.released_at is null
    and not exists (
      select 1
      from console_sessions
      inner join workspaces on workspaces.id = new.workspace_id
      inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
      where
        console_sessions.id = new.console_session_id and console_sessions.status = 'open'
        and console_sessions.owner_principal = workspace_grants.principal
        and workspaces.status = 'active' and workspaces.revision = new.workspace_revision
        and workspace_grants.workspace_id = workspaces.id and workspace_grants.status = 'active'
        and workspace_grants.revision = new.grant_revision
        and (workspace_grants.expires_at is null or workspace_grants.expires_at > new.updated_at)
    )
  )
begin
  select raise(abort, 'updated console workspace selection is not authorized');
end;

create trigger workspaces_fence_deactivation
before update on workspaces
when
  new.status in ('disabling', 'disabled')
  and exists (
    select 1 from console_session_workspaces
    where console_session_workspaces.workspace_id = old.id and console_session_workspaces.released_at is null
  )
begin
  select raise(abort, 'workspace has an active console selection');
end;

create table tool_definitions (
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

create trigger tool_definitions_are_immutable before update on tool_definitions
begin
  select raise(abort, 'tool definitions are immutable');
end;

create trigger tool_definitions_are_not_deleted before delete on tool_definitions
begin
  select raise(abort, 'tool definitions are durable compiled evidence');
end;

create table agent_tool_snapshots (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  session_id text not null unique references agent_sessions (id) on delete restrict,
  workspace_id text references workspaces (id) on delete restrict,
  workspace_revision integer check (workspace_revision is null or workspace_revision > 0),
  workspace_grant_id text references workspace_grants (id) on delete restrict,
  grant_revision integer check (grant_revision is null or grant_revision > 0),
  limits_json text not null check (json_valid(limits_json)),
  snapshot_sha256 text not null check (
    length(snapshot_sha256) = 64 and snapshot_sha256 = lower(snapshot_sha256)
    and snapshot_sha256 not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  check (
    (workspace_id is null and workspace_revision is null and workspace_grant_id is null and grant_revision is null)
    or (
      workspace_id is not null
      and workspace_revision is not null
      and workspace_grant_id is not null
      and grant_revision is not null
    )
  )
);

create trigger agent_tool_snapshots_validate_authority
before insert on agent_tool_snapshots
when
  new.workspace_id is not null
  and not exists (
    select 1 from workspaces
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      workspaces.id = new.workspace_id and workspaces.revision = new.workspace_revision
      and workspaces.status = 'active' and workspace_grants.workspace_id = workspaces.id
      and workspace_grants.revision = new.grant_revision and workspace_grants.status = 'active'
  )
begin
  select raise(abort, 'agent tool snapshot authority is stale');
end;

create trigger agent_tool_snapshots_are_immutable before update on agent_tool_snapshots
begin
  select raise(abort, 'agent tool snapshots are immutable');
end;

create trigger agent_tool_snapshots_are_not_deleted before delete on agent_tool_snapshots
begin
  select raise(abort, 'agent tool snapshots are durable lineage');
end;

create trigger workspaces_fence_active_agent_sessions
before update on workspaces
when
  new.status in ('disabling', 'disabled')
  and exists (
    select 1
    from agent_tool_snapshots
    inner join agent_sessions on agent_tool_snapshots.session_id = agent_sessions.id
    where
      agent_tool_snapshots.workspace_id = old.id
      and agent_sessions.status = 'running'
  )
begin
  select raise(abort, 'workspace has an active agent session');
end;

create table agent_tool_snapshot_entries (
  snapshot_id text not null references agent_tool_snapshots (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  tool_definition_id text not null,
  definition_sha256 text not null,
  primary key (snapshot_id, ordinal),
  unique (snapshot_id, tool_definition_id),
  foreign key (tool_definition_id, definition_sha256)
  references tool_definitions (id, definition_sha256) on delete restrict
);

create trigger agent_tool_snapshot_entries_require_next_ordinal
before insert on agent_tool_snapshot_entries
when
  new.ordinal <> coalesce((
    select max(agent_tool_snapshot_entries.ordinal) + 1 from agent_tool_snapshot_entries
    where agent_tool_snapshot_entries.snapshot_id = new.snapshot_id
  ), 1)
begin
  select raise(abort, 'agent tool snapshot entry ordinal must be next');
end;

create trigger agent_tool_snapshot_entries_are_immutable before update on agent_tool_snapshot_entries
begin
  select raise(abort, 'agent tool snapshot entries are immutable');
end;

create trigger agent_tool_snapshot_entries_are_not_deleted before delete on agent_tool_snapshot_entries
begin
  select raise(abort, 'agent tool snapshot entries are durable lineage');
end;

create table tool_calls (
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

create index tool_calls_recovery_idx on tool_calls (status, started_at, id)
where status not in ('tool_succeeded', 'tool_failed');
create index tool_calls_retention_idx on tool_calls (retention_status, audit_hold, completed_at)
where status in ('tool_succeeded', 'tool_failed');

create trigger workspaces_fence_active_tool_calls
before update on workspaces
when
  new.status in ('disabling', 'disabled')
  and exists (
    select 1
    from tool_calls
    where
      tool_calls.workspace_id = old.id
      and tool_calls.status not in ('tool_succeeded', 'tool_failed')
  )
begin
  select raise(abort, 'workspace has an active tool call');
end;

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

create trigger tool_calls_validate_transition
before update on tool_calls
when
  new.generation < old.generation
  or not (
    (old.status = 'tool_call_accepted' and new.status in ('tool_pending', 'tool_failed'))
    or (old.status = 'tool_pending' and new.status in ('tool_dispatched', 'tool_failed'))
    or (old.status = 'tool_dispatched' and new.status in ('tool_succeeded', 'tool_failed'))
    or (old.status = new.status and new.status not in ('tool_succeeded', 'tool_failed'))
  )
begin
  select raise(abort, 'illegal tool call transition or stale generation');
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

create table tool_call_attempts (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  tool_call_id text not null references tool_calls (id) on delete restrict,
  ordinal integer not null check (ordinal between 1 and 8),
  captured_generation integer not null check (captured_generation > 0),
  dispatch_state text not null check (dispatch_state in ('prepared', 'dispatched', 'ambiguous', 'completed')),
  worker_id text,
  evidence_json text not null check (json_valid(evidence_json) and length(cast(evidence_json as blob)) <= 16384),
  outcome text check (outcome is null or outcome in ('succeeded', 'failed', 'cancelled', 'ambiguous')),
  error_class text,
  started_at integer not null,
  completed_at integer,
  unique (tool_call_id, ordinal),
  check (
    (dispatch_state in ('prepared', 'dispatched') and outcome is null and completed_at is null)
    or (dispatch_state in ('ambiguous', 'completed') and outcome is not null and completed_at is not null)
  )
);

create trigger tool_call_attempts_require_next_ordinal
before insert on tool_call_attempts
when
  new.ordinal <> coalesce((
    select max(tool_call_attempts.ordinal) + 1 from tool_call_attempts
    where tool_call_attempts.tool_call_id = new.tool_call_id
  ), 1)
  or not exists (
    select 1 from tool_calls
    where
      tool_calls.id = new.tool_call_id and tool_calls.generation = new.captured_generation
      and tool_calls.status not in ('tool_succeeded', 'tool_failed')
  )
begin
  select raise(abort, 'tool call attempt ordinal or generation is stale');
end;

create trigger tool_call_attempts_keep_identity
before update on tool_call_attempts
when
  old.id is not new.id or old.tool_call_id is not new.tool_call_id or old.ordinal is not new.ordinal
  or old.captured_generation is not new.captured_generation or old.started_at is not new.started_at
begin
  select raise(abort, 'tool call attempt identity is immutable');
end;

create trigger terminal_tool_call_attempts_are_immutable
before update on tool_call_attempts
when old.completed_at is not null
begin
  select raise(abort, 'terminal tool call attempts are immutable');
end;
