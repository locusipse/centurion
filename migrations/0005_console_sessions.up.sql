-- ============================================================
-- Durable operator console sessions
-- ============================================================

-- console_sessions: authorization target and durable transcript cursor for
-- one operator-facing console. Closing blocks new submissions but intentionally
-- leaves linked workflow runs and their eventual terminal output intact.
create table console_sessions (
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
  owner_principal text not null check (length(owner_principal) > 0),
  title text check (title is null or length(title) > 0),
  status text not null check (status in ('open', 'closed')),
  last_entry_sequence integer not null default 0 check (last_entry_sequence >= 0),
  created_at integer not null,
  updated_at integer not null,
  closed_at integer,
  check (
    (status = 'open' and closed_at is null)
    or (status = 'closed' and closed_at is not null)
  )
);

create index console_sessions_owner_status_updated_at_idx
on console_sessions (owner_principal, status, updated_at);

create trigger closed_console_sessions_keep_close_state
before update on console_sessions
when
  old.status = 'closed'
  and (
    new.status <> old.status
    or new.owner_principal <> old.owner_principal
    or new.title is not old.title
    or new.created_at <> old.created_at
    or new.closed_at <> old.closed_at
  )
begin
  select raise(abort, 'closed console session state is immutable');
end;

-- ============================================================
-- Append-only committed transcript
-- ============================================================

-- console_entries: the sole durable console replay stream. rpc_request_id
-- preserves principal-scoped request provenance; commit_key gives response and
-- notice activities an independent stable replay identity.
create table console_entries (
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
  sequence integer not null check (sequence > 0),
  kind text not null check (kind in (
    'user_input', 'assistant_output', 'command_request', 'command_result', 'daemon_notice'
  )),
  rpc_request_id integer references rpc_requests (id) on delete restrict,
  commit_key text check (commit_key is null or length(commit_key) > 0),
  content_json text not null check (json_valid(content_json) and length(cast(content_json as blob)) <= 131072),
  created_at integer not null,
  unique (console_session_id, sequence),
  unique (console_session_id, id),
  check (commit_key is null or kind in ('assistant_output', 'daemon_notice'))
);

create unique index console_entries_session_commit_key_idx
on console_entries (console_session_id, commit_key)
where commit_key is not null;

create index console_entries_rpc_request_idx
on console_entries (rpc_request_id)
where rpc_request_id is not null;

create trigger console_entries_reject_closed_submissions
before insert on console_entries
when
  new.kind in ('user_input', 'command_request')
  and exists (
    select 1
    from console_sessions
    where console_sessions.id = new.console_session_id and console_sessions.status = 'closed'
  )
begin
  select raise(abort, 'console session is closed');
end;

create trigger console_entries_validate_rpc_principal
before insert on console_entries
when
  new.rpc_request_id is not null
  and not exists (
    select 1
    from rpc_requests
    inner join console_sessions
      on console_sessions.id = new.console_session_id
    where
      rpc_requests.id = new.rpc_request_id
      and rpc_requests.principal = console_sessions.owner_principal
  )
begin
  select raise(abort, 'console entry request principal is not the session owner');
end;

create trigger console_entries_require_next_sequence
before insert on console_entries
for each row
when
  new.sequence <> (
    select console_sessions.last_entry_sequence + 1
    from console_sessions
    where console_sessions.id = new.console_session_id
  )
begin
  select raise(abort, 'console entry sequence is not next');
end;

create trigger console_entries_advance_session_sequence
after insert on console_entries
for each row
begin
  update console_sessions
  set last_entry_sequence = new.sequence, updated_at = new.created_at
  where id = new.console_session_id;
end;

create trigger console_entries_are_not_updated
before update on console_entries
begin
  select raise(abort, 'console entries are append-only');
end;

create trigger console_entries_are_not_deleted
before delete on console_entries
begin
  select raise(abort, 'console entries are append-only');
end;

-- ============================================================
-- Console-to-workflow lineage
-- ============================================================

-- console_run_links: append-only association between a console and an ordinary
-- workflow run. A run is linked to at most one console, and closing the console
-- never cascades into workflow history.
create table console_run_links (
  console_session_id text not null references console_sessions (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  source_entry_id text not null,
  relationship text not null check (relationship in ('chat_turn', 'workflow_command')),
  created_at integer not null,
  primary key (console_session_id, run_id),
  unique (run_id),
  foreign key (console_session_id, source_entry_id)
  references console_entries (console_session_id, id) on delete restrict
);

create index console_run_links_session_created_at_idx
on console_run_links (console_session_id, created_at);

create trigger console_run_links_require_open_session
before insert on console_run_links
when
  exists (
    select 1
    from console_sessions
    where console_sessions.id = new.console_session_id and console_sessions.status = 'closed'
  )
begin
  select raise(abort, 'console session is closed');
end;

create trigger console_run_links_validate_source_entry
before insert on console_run_links
when
  not exists (
    select 1
    from console_entries
    where
      console_entries.console_session_id = new.console_session_id
      and console_entries.id = new.source_entry_id
      and (
        (new.relationship = 'chat_turn' and console_entries.kind = 'user_input')
        or (new.relationship = 'workflow_command' and console_entries.kind = 'command_request')
      )
  )
begin
  select raise(abort, 'console run link has an invalid source entry');
end;

create trigger console_run_links_are_not_updated
before update on console_run_links
begin
  select raise(abort, 'console run links are append-only');
end;

create trigger console_run_links_are_not_deleted
before delete on console_run_links
begin
  select raise(abort, 'console run links are append-only');
end;

-- ============================================================
-- Durable conversational turn projection
-- ============================================================

-- console_turns: one accepted conversational submission, its authoritative
-- workflow run, and at most one committed response or terminal notice. Stable
-- commitment keys make response and notice replay independent of delivery.
create table console_turns (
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
  input_entry_id text not null,
  run_id text not null,
  response_entry_id text,
  terminal_notice_entry_id text,
  response_commit_key text not null check (length(response_commit_key) > 0),
  terminal_notice_commit_key text not null check (length(terminal_notice_commit_key) > 0),
  status text not null check (status in (
    'accepted', 'running', 'waiting', 'completed', 'failed', 'cancelled'
  )),
  created_at integer not null,
  updated_at integer not null,
  completed_at integer,
  unique (input_entry_id),
  unique (run_id),
  unique (response_entry_id),
  unique (terminal_notice_entry_id),
  unique (console_session_id, response_commit_key),
  unique (console_session_id, terminal_notice_commit_key),
  foreign key (console_session_id, input_entry_id)
  references console_entries (console_session_id, id) on delete restrict,
  foreign key (console_session_id, response_entry_id)
  references console_entries (console_session_id, id) on delete restrict,
  foreign key (console_session_id, terminal_notice_entry_id)
  references console_entries (console_session_id, id) on delete restrict,
  foreign key (console_session_id, run_id)
  references console_run_links (console_session_id, run_id) on delete restrict,
  check (response_commit_key <> terminal_notice_commit_key),
  check (
    (
      status in ('accepted', 'running', 'waiting')
      and response_entry_id is null
      and terminal_notice_entry_id is null
      and completed_at is null
    )
    or (
      status = 'completed'
      and response_entry_id is not null
      and terminal_notice_entry_id is null
      and completed_at is not null
    )
    or (
      status in ('failed', 'cancelled')
      and response_entry_id is null
      and completed_at is not null
    )
  )
);

create unique index console_turns_one_active_per_session_idx
on console_turns (console_session_id)
where status in ('accepted', 'running', 'waiting');

create index console_turns_session_created_at_idx
on console_turns (console_session_id, created_at);

create trigger console_turns_validate_admission
before insert on console_turns
when
  not exists (
    select 1
    from console_entries
    where
      console_entries.console_session_id = new.console_session_id
      and console_entries.id = new.input_entry_id
      and console_entries.kind = 'user_input'
  )
  or not exists (
    select 1
    from console_run_links
    where
      console_run_links.console_session_id = new.console_session_id
      and console_run_links.run_id = new.run_id
      and console_run_links.source_entry_id = new.input_entry_id
      and console_run_links.relationship = 'chat_turn'
  )
  or (
    new.response_entry_id is not null
    and not exists (
      select 1
      from console_entries
      where
        console_entries.console_session_id = new.console_session_id
        and console_entries.id = new.response_entry_id
        and console_entries.kind = 'assistant_output'
        and console_entries.commit_key = new.response_commit_key
    )
  )
  or (
    new.terminal_notice_entry_id is not null
    and not exists (
      select 1
      from console_entries
      where
        console_entries.console_session_id = new.console_session_id
        and console_entries.id = new.terminal_notice_entry_id
        and console_entries.kind = 'daemon_notice'
        and console_entries.commit_key = new.terminal_notice_commit_key
    )
  )
begin
  select raise(abort, 'console turn has invalid admission lineage');
end;

create trigger console_turns_keep_identity
before update on console_turns
when
  new.id <> old.id
  or new.console_session_id <> old.console_session_id
  or new.input_entry_id <> old.input_entry_id
  or new.run_id <> old.run_id
  or new.response_commit_key <> old.response_commit_key
  or new.terminal_notice_commit_key <> old.terminal_notice_commit_key
  or new.created_at <> old.created_at
begin
  select raise(abort, 'console turn identity is immutable');
end;

create trigger terminal_console_turns_are_immutable
before update on console_turns
when old.status in ('completed', 'failed', 'cancelled')
begin
  select raise(abort, 'terminal console turns are immutable');
end;

create trigger console_turns_validate_response_entry
before update of response_entry_id on console_turns
when
  new.response_entry_id is not null
  and not exists (
    select 1
    from console_entries
    where
      console_entries.console_session_id = new.console_session_id
      and console_entries.id = new.response_entry_id
      and console_entries.kind = 'assistant_output'
      and console_entries.commit_key = new.response_commit_key
  )
begin
  select raise(abort, 'console turn has an invalid response entry');
end;

create trigger console_turns_validate_terminal_notice
before update of terminal_notice_entry_id on console_turns
when
  new.terminal_notice_entry_id is not null
  and not exists (
    select 1
    from console_entries
    where
      console_entries.console_session_id = new.console_session_id
      and console_entries.id = new.terminal_notice_entry_id
      and console_entries.kind = 'daemon_notice'
      and console_entries.commit_key = new.terminal_notice_commit_key
  )
begin
  select raise(abort, 'console turn has an invalid terminal notice');
end;
