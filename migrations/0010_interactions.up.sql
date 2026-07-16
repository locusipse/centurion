-- Normalized durable questions, approvals, and bounded choices. Workflow event
-- payloads retain hashes and identifiers only; operator content stays here.
create table interactions (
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
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  activity_id text references activities (id) on delete restrict,
  session_id text references agent_sessions (id) on delete restrict,
  interaction_version integer not null check (interaction_version = 1),
  interaction_type text not null check (interaction_type in ('question', 'approval', 'choice')),
  status text not null check (status in ('pending', 'answered', 'expired', 'cancelled')),
  prompt text not null check (length(cast(prompt as blob)) between 1 and 16384),
  options_json text check (
    options_json is null
    or (
      json_valid(options_json)
      and json_type(options_json) = 'array'
      and length(cast(options_json as blob)) <= 65536
    )
  ),
  spec_json text not null check (
    json_valid(spec_json)
    and json_type(spec_json) = 'object'
    and length(cast(spec_json as blob)) between 1 and 65536
  ),
  spec_sha256 text not null check (
    length(spec_sha256) = 64
    and spec_sha256 = lower(spec_sha256)
    and spec_sha256 not glob '*[^0-9a-f]*'
  ),
  response_json text check (
    response_json is null
    or (
      json_valid(response_json)
      and json_type(response_json) = 'text'
      and length(cast(response_json as blob)) between 1 and 16384
    )
  ),
  response_sha256 text check (
    response_sha256 is null
    or (
      length(response_sha256) = 64
      and response_sha256 = lower(response_sha256)
      and response_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  requested_event_sequence integer not null check (requested_event_sequence > 0),
  terminal_event_sequence integer check (terminal_event_sequence is null or terminal_event_sequence > 0),
  requested_at integer not null,
  resolved_at integer,
  expires_at integer,
  unique (run_id, command_key),
  unique (run_id, requested_event_sequence),
  unique (run_id, terminal_event_sequence),
  check (session_id is null or activity_id is not null),
  check (
    (interaction_type in ('question', 'approval') and options_json is null)
    or (interaction_type = 'choice' and options_json is not null)
  ),
  check (
    (
      status = 'pending'
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is null
      and resolved_at is null
    )
    or (
      status = 'answered'
      and response_json is not null
      and response_sha256 is not null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
    or (
      status in ('expired', 'cancelled')
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
  )
);

create unique index interactions_one_pending_per_run_idx
on interactions (run_id)
where status = 'pending';

create index interactions_run_status_requested_idx
on interactions (run_id, status, requested_at, id);

create index interactions_pending_requested_idx
on interactions (status, requested_at, id, run_id);

create index interactions_pending_expiry_idx
on interactions (expires_at, id)
where status = 'pending' and expires_at is not null;

create trigger interactions_validate_lineage
before insert on interactions
when
  (
    new.activity_id is not null
    and not exists (
      select 1 from activities
      where activities.id = new.activity_id and activities.run_id = new.run_id
    )
  )
  or (
    new.session_id is not null
    and not exists (
      select 1 from agent_sessions
      where
        agent_sessions.id = new.session_id
        and agent_sessions.run_id = new.run_id
        and agent_sessions.activity_id = new.activity_id
    )
  )
begin
  select raise(abort, 'interaction has invalid run, activity, or session lineage');
end;

create trigger interactions_keep_command_identity
before update on interactions
when
  new.id is not old.id
  or new.run_id is not old.run_id
  or new.command_key is not old.command_key
  or new.activity_id is not old.activity_id
  or new.session_id is not old.session_id
  or new.interaction_version is not old.interaction_version
  or new.interaction_type is not old.interaction_type
  or new.prompt is not old.prompt
  or new.options_json is not old.options_json
  or new.spec_json is not old.spec_json
  or new.spec_sha256 is not old.spec_sha256
  or new.requested_event_sequence is not old.requested_event_sequence
  or new.requested_at is not old.requested_at
  or new.expires_at is not old.expires_at
begin
  select raise(abort, 'interaction command identity is immutable');
end;

create trigger terminal_interactions_are_immutable
before update on interactions
when old.status <> 'pending'
begin
  select raise(abort, 'terminal interactions are immutable');
end;

create trigger interactions_are_not_deleted
before delete on interactions
begin
  select raise(abort, 'interactions are durable command history');
end;

alter table workflow_events add column interaction_id text
references interactions (id) on delete restrict;

create trigger workflow_events_validate_interaction
before insert on workflow_events
when
  (
    new.event_type in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and (
      new.interaction_id is null
      or not exists (
        select 1 from interactions
        where
          interactions.id = new.interaction_id
          and interactions.run_id = new.run_id
          and (
            (
              new.event_type = 'interaction.requested'
              and interactions.status = 'pending'
              and interactions.requested_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.answered'
              and interactions.status = 'answered'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.expired'
              and interactions.status = 'expired'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.cancelled'
              and interactions.status = 'cancelled'
              and interactions.terminal_event_sequence = new.sequence
            )
          )
      )
    )
  )
  or (
    new.event_type not in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and new.interaction_id is not null
  )
begin
  select raise(abort, 'workflow event has invalid interaction lineage');
end;
