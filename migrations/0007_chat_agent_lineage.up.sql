-- Redacted agent/model lineage for interactive chat inspection. Transcript and
-- model content remain authoritative outside these audit tables.
create table agent_sessions (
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
  activity_id text not null unique references activities (id) on delete restrict,
  context_snapshot_id text not null unique references agent_context_snapshots (id) on delete restrict,
  model_profile text not null check (length(model_profile) between 1 and 256),
  status text not null check (status in ('running', 'completed', 'failed', 'cancelled')),
  maximum_model_attempts integer not null check (maximum_model_attempts between 1 and 64),
  maximum_model_tokens integer not null check (maximum_model_tokens between 1 and 1048576),
  terminal_code text check (
    terminal_code is null
    or (
      length(terminal_code) between 1 and 128
      and terminal_code = lower(terminal_code)
      and terminal_code not glob '*[^a-z0-9_.-]*'
    )
  ),
  started_at integer not null,
  completed_at integer,
  check (
    (status = 'running' and terminal_code is null and completed_at is null)
    or (status = 'completed' and terminal_code is null and completed_at is not null)
    or (status in ('failed', 'cancelled') and terminal_code is not null and completed_at is not null)
  )
);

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

create trigger agent_sessions_terminal_are_immutable
before update on agent_sessions
when old.status <> 'running'
begin
  select raise(abort, 'terminal agent sessions are immutable');
end;

create trigger agent_sessions_frozen_fields_are_immutable
before update on agent_sessions
when
  old.id is not new.id
  or old.run_id is not new.run_id
  or old.activity_id is not new.activity_id
  or old.context_snapshot_id is not new.context_snapshot_id
  or old.model_profile is not new.model_profile
  or old.maximum_model_attempts is not new.maximum_model_attempts
  or old.maximum_model_tokens is not new.maximum_model_tokens
  or old.started_at is not new.started_at
begin
  select raise(abort, 'agent session lineage, profile, and budgets are immutable');
end;

create trigger agent_sessions_are_not_deleted
before delete on agent_sessions
begin
  select raise(abort, 'agent sessions are durable lineage');
end;

create table model_attempts (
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
  session_id text not null references agent_sessions (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  endpoint_adapter text not null check (length(endpoint_adapter) between 1 and 128),
  routing_reason text not null check (routing_reason in ('initial', 'retry', 'failover', 'repair')),
  status text not null check (status in ('running', 'completed', 'failed', 'cancelled', 'ambiguous')),
  failure_class text check (
    failure_class is null
    or (
      length(failure_class) between 1 and 128
      and failure_class = lower(failure_class)
      and failure_class not glob '*[^a-z0-9_.-]*'
    )
  ),
  provider_request_id text check (provider_request_id is null or length(provider_request_id) between 1 and 512),
  started_at integer not null,
  completed_at integer,
  unique (session_id, ordinal),
  unique (id, session_id),
  check (
    (ordinal = 1 and routing_reason = 'initial')
    or (ordinal > 1 and routing_reason <> 'initial')
  ),
  check (
    (status = 'running' and failure_class is null and completed_at is null)
    or (status = 'completed' and failure_class is null and completed_at is not null)
    or (status in ('failed', 'cancelled', 'ambiguous') and failure_class is not null and completed_at is not null)
  )
);

create trigger model_attempts_require_next_ordinal
before insert on model_attempts
when
  new.ordinal <> coalesce((
    select max(model_attempts.ordinal) + 1 from model_attempts
    where model_attempts.session_id = new.session_id
  ), 1)
begin
  select raise(abort, 'model attempt ordinal must be next');
end;

create trigger model_attempts_terminal_are_immutable
before update on model_attempts
when old.status <> 'running'
begin
  select raise(abort, 'terminal model attempts are immutable');
end;

create trigger model_attempts_frozen_fields_are_immutable
before update on model_attempts
when
  old.id is not new.id
  or old.session_id is not new.session_id
  or old.ordinal is not new.ordinal
  or old.provider is not new.provider
  or old.model is not new.model
  or old.endpoint_adapter is not new.endpoint_adapter
  or old.routing_reason is not new.routing_reason
  or old.started_at is not new.started_at
begin
  select raise(abort, 'model attempt lineage, route, ordinal, and reason are immutable');
end;

create trigger model_attempts_are_not_deleted
before delete on model_attempts
begin
  select raise(abort, 'model attempts are durable lineage');
end;

create table model_effects (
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
  attempt_id text not null references model_attempts (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  kind text not null check (
    kind in ('request_dispatched', 'request_failed', 'response_complete', 'response_ambiguous')
  ),
  provider_request_id text check (provider_request_id is null or length(provider_request_id) between 1 and 512),
  content_sha256 text check (
    content_sha256 is null
    or (
      length(content_sha256) = 64
      and content_sha256 = lower(content_sha256)
      and content_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  finish_reason text check (
    finish_reason is null
    or (
      length(finish_reason) between 1 and 64
      and finish_reason = lower(finish_reason)
      and finish_reason not glob '*[^a-z0-9_.-]*'
    )
  ),
  failure_class text check (
    failure_class is null
    or (
      length(failure_class) between 1 and 128
      and failure_class = lower(failure_class)
      and failure_class not glob '*[^a-z0-9_.-]*'
    )
  ),
  created_at integer not null,
  unique (attempt_id, ordinal),
  unique (id, attempt_id),
  check (
    (kind = 'request_dispatched' and content_sha256 is null and finish_reason is null and failure_class is null)
    or (kind = 'request_failed' and content_sha256 is null and finish_reason is null and failure_class is not null)
    or (kind = 'response_complete' and content_sha256 is not null and finish_reason is not null and failure_class is null)
    or (kind = 'response_ambiguous' and content_sha256 is null and finish_reason is null and failure_class is not null)
  )
);

create trigger model_effects_require_next_ordinal
before insert on model_effects
when
  new.ordinal <> coalesce((
    select max(model_effects.ordinal) + 1 from model_effects
    where model_effects.attempt_id = new.attempt_id
  ), 1)
begin
  select raise(abort, 'model effect ordinal must be next');
end;

create trigger model_effects_are_not_updated
before update on model_effects
begin
  select raise(abort, 'model effects are immutable');
end;

create trigger model_effects_are_not_deleted
before delete on model_effects
begin
  select raise(abort, 'model effects are immutable');
end;

create table model_usage (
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
  attempt_id text not null,
  effect_id text not null unique,
  input_tokens integer not null check (input_tokens >= 0),
  output_tokens integer not null check (output_tokens >= 0),
  cached_tokens integer not null check (cached_tokens >= 0 and cached_tokens <= input_tokens),
  latency_ms integer not null check (latency_ms >= 0),
  created_at integer not null,
  foreign key (attempt_id) references model_attempts (id) on delete restrict,
  foreign key (effect_id, attempt_id) references model_effects (id, attempt_id) on delete restrict
);

create trigger model_usage_validate_effect
before insert on model_usage
when
  not exists (
    select 1 from model_effects
    where
      model_effects.id = new.effect_id
      and model_effects.attempt_id = new.attempt_id
      and model_effects.kind in ('request_failed', 'response_complete', 'response_ambiguous')
  )
begin
  select raise(abort, 'model usage must belong to a terminal request effect');
end;

create trigger model_usage_validate_budget
before insert on model_usage
when (
  select coalesce(sum(mu.input_tokens + mu.output_tokens), 0)
  from model_usage as mu
  inner join model_attempts as ma_usage
    on mu.attempt_id = ma_usage.id
  where ma_usage.session_id = (
    select ma_current.session_id from model_attempts as ma_current
    where ma_current.id = new.attempt_id
  )
) + new.input_tokens + new.output_tokens > (
  select agent_sessions.maximum_model_tokens
  from agent_sessions
  inner join model_attempts as ma_budget
    on agent_sessions.id = ma_budget.session_id
  where ma_budget.id = new.attempt_id
)
begin
  select raise(abort, 'model usage exceeds frozen agent session budget');
end;

create trigger model_usage_are_not_updated
before update on model_usage
begin
  select raise(abort, 'model usage is immutable');
end;

create trigger model_usage_are_not_deleted
before delete on model_usage
begin
  select raise(abort, 'model usage is immutable');
end;

create index model_attempts_session_started_at_idx
on model_attempts (session_id, ordinal);

create index model_effects_attempt_created_at_idx
on model_effects (attempt_id, ordinal);
