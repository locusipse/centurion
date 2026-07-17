pragma defer_foreign_keys = on;

drop trigger agent_tool_snapshot_entries_validate_exact_authority;
drop trigger agent_tool_snapshots_validate_context_principal;
drop trigger agent_sessions_validate_lineage;
drop trigger agent_context_snapshot_entries_are_not_deleted;
drop trigger agent_context_snapshot_entries_are_not_updated;
drop trigger agent_context_snapshot_entries_validate_authority;
drop trigger agent_context_snapshots_are_not_deleted;
drop trigger agent_context_snapshots_are_not_updated;
drop trigger agent_context_snapshots_validate_lineage;

create table agent_context_snapshots_0014 (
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
  context_kind text not null check (context_kind in ('interactive_turn', 'workflow_run')),
  console_session_id text not null references console_sessions (id) on delete restrict,
  turn_id text references console_turns (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  activity_id text not null unique references activities (id) on delete restrict,
  workflow_input_sha256 text check (
    workflow_input_sha256 is null
    or (
      length(workflow_input_sha256) = 64
      and workflow_input_sha256 = lower(workflow_input_sha256)
      and workflow_input_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  model_profile text not null check (length(model_profile) > 0),
  compiler_name text not null check (length(compiler_name) > 0),
  compiler_version text not null check (length(compiler_version) > 0),
  tokenizer_version text not null check (length(tokenizer_version) > 0),
  maximum_entries integer not null check (maximum_entries between 1 and 1024),
  maximum_bytes integer not null check (maximum_bytes between 2 and 1048576),
  maximum_tokens integer not null check (maximum_tokens between 1 and 262144),
  selected_entry_count integer not null check (selected_entry_count between 0 and maximum_entries),
  selected_bytes integer not null check (selected_bytes between 2 and maximum_bytes),
  selected_tokens integer not null check (selected_tokens between 1 and maximum_tokens),
  truncated integer not null check (truncated in (0, 1)),
  snapshot_sha256 text not null check (
    length(snapshot_sha256) = 64
    and snapshot_sha256 = lower(snapshot_sha256)
    and snapshot_sha256 not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  check (
    (context_kind = 'interactive_turn' and turn_id is not null and workflow_input_sha256 is null and selected_entry_count > 0)
    or
    (
      context_kind = 'workflow_run'
      and turn_id is null
      and workflow_input_sha256 is not null
      and selected_entry_count = 0
      and truncated = 0
    )
  )
);

create table agent_context_snapshot_entries_0014 (
  snapshot_id text not null references agent_context_snapshots_0014 (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  entry_id text not null references console_entries (id) on delete restrict,
  sequence integer not null check (sequence > 0),
  kind text not null check (kind in ('user_input', 'assistant_output')),
  content_sha256 text not null check (
    length(content_sha256) = 64
    and content_sha256 = lower(content_sha256)
    and content_sha256 not glob '*[^0-9a-f]*'
  ),
  primary key (snapshot_id, ordinal),
  unique (snapshot_id, entry_id),
  unique (snapshot_id, sequence)
);

insert into agent_context_snapshots_0014 (
  id, context_kind, console_session_id, turn_id, run_id, activity_id,
  workflow_input_sha256, model_profile, compiler_name, compiler_version,
  tokenizer_version, maximum_entries, maximum_bytes, maximum_tokens,
  selected_entry_count, selected_bytes, selected_tokens, truncated,
  snapshot_sha256, created_at
)
select
  id,
  'interactive_turn' as context_kind,
  console_session_id,
  turn_id,
  run_id,
  activity_id,
  null as workflow_input_sha256,
  model_profile,
  compiler_name,
  compiler_version,
  tokenizer_version,
  maximum_entries,
  maximum_bytes,
  maximum_tokens,
  selected_entry_count,
  selected_bytes,
  selected_tokens,
  truncated,
  snapshot_sha256,
  created_at
from agent_context_snapshots;

insert into agent_context_snapshot_entries_0014 (
  snapshot_id, ordinal, entry_id, sequence, kind, content_sha256
)
select
  snapshot_id,
  ordinal,
  entry_id,
  sequence,
  kind,
  content_sha256
from agent_context_snapshot_entries;

drop index agent_context_snapshots_turn_created_at_idx;
drop table agent_context_snapshot_entries;
drop table agent_context_snapshots;
alter table agent_context_snapshots_0014 rename to agent_context_snapshots;
alter table agent_context_snapshot_entries_0014 rename to agent_context_snapshot_entries;

create index agent_context_snapshots_turn_created_at_idx
on agent_context_snapshots (turn_id, created_at)
where turn_id is not null;

create index agent_context_snapshots_run_created_at_idx
on agent_context_snapshots (run_id, created_at);

create trigger agent_context_snapshots_validate_lineage
before insert on agent_context_snapshots
when
  (
    new.context_kind = 'interactive_turn'
    and not exists (
      select 1
      from console_turns
      inner join activities on activities.id = new.activity_id
      where
        console_turns.id = new.turn_id
        and console_turns.console_session_id = new.console_session_id
        and console_turns.run_id = new.run_id
        and activities.run_id = new.run_id
        and activities.activity_type = 'agent.run'
        and activities.command_key = 'interactive.chat.turn.agent'
    )
  )
  or
  (
    new.context_kind = 'workflow_run'
    and not exists (
      select 1
      from console_run_links
      inner join console_entries on console_run_links.source_entry_id = console_entries.id
      inner join activities on activities.id = new.activity_id
      inner join workflow_runs on activities.run_id = workflow_runs.id
      inner join workflow_definitions on workflow_runs.definition_id = workflow_definitions.id
      where
        console_run_links.console_session_id = new.console_session_id
        and console_run_links.run_id = new.run_id
        and console_run_links.relationship = 'workflow_command'
        and console_entries.console_session_id = new.console_session_id
        and console_entries.kind = 'command_request'
        and activities.run_id = new.run_id
        and activities.activity_type = 'agent.run'
        and activities.command_key = 'workflow.agent.run'
        and activities.input_sha256 = new.workflow_input_sha256
        and workflow_definitions.id = '00000000-0000-7000-8000-0000000000c2'
        and workflow_definitions.version = 1
        and workflow_definitions.source_sha256 = '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447'
        and lower(hex(cast(workflow_definitions.source as blob)))
        = '6c6f63616c20726573756c74203d20776f726b666c6f772e6163746976697479280a202022776f72'
        || '6b666c6f772e6167656e742e72756e222c0a2020226167656e742e72756e222c0a2020776f726b66'
        || '6c6f772e696e70757428290a290a776f726b666c6f772e636f6d706c65746528726573756c74290a'
    )
  )
begin
  select raise(abort, 'agent context snapshot has invalid console, run, or activity lineage');
end;

create trigger agent_context_snapshot_entries_validate_authority
before insert on agent_context_snapshot_entries
when
  not exists (
    select 1
    from agent_context_snapshots
    inner join console_entries
      on
        agent_context_snapshots.console_session_id = console_entries.console_session_id
        and console_entries.id = new.entry_id
    where
      agent_context_snapshots.id = new.snapshot_id
      and agent_context_snapshots.context_kind = 'interactive_turn'
      and console_entries.sequence = new.sequence
      and console_entries.kind = new.kind
  )
begin
  select raise(abort, 'agent context snapshot entry has invalid interactive console authority lineage');
end;

create trigger agent_context_snapshots_are_not_updated
before update on agent_context_snapshots
begin
  select raise(abort, 'agent context snapshots are immutable');
end;

create trigger agent_context_snapshots_are_not_deleted
before delete on agent_context_snapshots
begin
  select raise(abort, 'agent context snapshots are immutable');
end;

create trigger agent_context_snapshot_entries_are_not_updated
before update on agent_context_snapshot_entries
begin
  select raise(abort, 'agent context snapshot entries are immutable');
end;

create trigger agent_context_snapshot_entries_are_not_deleted
before delete on agent_context_snapshot_entries
begin
  select raise(abort, 'agent context snapshot entries are immutable');
end;

create trigger agent_sessions_validate_lineage
before insert on agent_sessions
when
  not exists (
    select 1
    from activities
    inner join agent_context_snapshots
      on activities.id = agent_context_snapshots.activity_id
    where
      activities.id = new.activity_id
      and activities.run_id = new.run_id
      and activities.activity_type = 'agent.run'
      and agent_context_snapshots.id = new.context_snapshot_id
      and agent_context_snapshots.run_id = new.run_id
      and agent_context_snapshots.model_profile = new.model_profile
  )
begin
  select raise(abort, 'agent session has invalid activity or context lineage');
end;

create trigger agent_tool_snapshots_validate_context_principal
before insert on agent_tool_snapshots
when
  new.workspace_id is not null
  and not exists (
    select 1
    from agent_sessions
    inner join agent_context_snapshots on agent_sessions.context_snapshot_id = agent_context_snapshots.id
    inner join console_sessions on agent_context_snapshots.console_session_id = console_sessions.id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      agent_sessions.id = new.session_id
      and workspace_grants.workspace_id = new.workspace_id
      and console_sessions.owner_principal = workspace_grants.principal
  )
begin
  select raise(abort, 'agent tool snapshot context principal is not authorized');
end;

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
