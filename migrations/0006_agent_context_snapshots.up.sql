-- Immutable, authority-preserving prompt-context compilation evidence. The
-- authoritative transcript remains in console_entries; these tables retain
-- only selection metadata and content hashes.
create table agent_context_snapshots (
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
  console_session_id text not null references console_sessions (id) on delete restrict,
  turn_id text not null references console_turns (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  activity_id text not null unique references activities (id) on delete restrict,
  model_profile text not null check (length(model_profile) > 0),
  compiler_name text not null check (length(compiler_name) > 0),
  compiler_version text not null check (length(compiler_version) > 0),
  tokenizer_version text not null check (length(tokenizer_version) > 0),
  maximum_entries integer not null check (maximum_entries between 1 and 1024),
  maximum_bytes integer not null check (maximum_bytes between 2 and 1048576),
  maximum_tokens integer not null check (maximum_tokens between 1 and 262144),
  selected_entry_count integer not null check (
    selected_entry_count between 1 and maximum_entries
  ),
  selected_bytes integer not null check (
    selected_bytes between 2 and maximum_bytes
  ),
  selected_tokens integer not null check (
    selected_tokens between 1 and maximum_tokens
  ),
  truncated integer not null check (truncated in (0, 1)),
  snapshot_sha256 text not null check (
    length(snapshot_sha256) = 64
    and snapshot_sha256 = lower(snapshot_sha256)
    and snapshot_sha256 not glob '*[^0-9a-f]*'
  ),
  created_at integer not null
);

create index agent_context_snapshots_turn_created_at_idx
on agent_context_snapshots (turn_id, created_at);

create table agent_context_snapshot_entries (
  snapshot_id text not null references agent_context_snapshots (id) on delete restrict,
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

create trigger agent_context_snapshots_validate_lineage
before insert on agent_context_snapshots
when
  not exists (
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
begin
  select raise(abort, 'agent context snapshot has invalid turn or activity lineage');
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
      and console_entries.sequence = new.sequence
      and console_entries.kind = new.kind
  )
begin
  select raise(abort, 'agent context snapshot entry has invalid console authority lineage');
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
