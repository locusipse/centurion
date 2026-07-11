-- ============================================================
-- Restart-safe activity retry timers
-- ============================================================

-- durable_timers: persisted retry deadlines that survive daemon restarts. A
-- partial unique index permits at most one pending timer per activity, while
-- terminal rows remain immutable audit records.
create table durable_timers (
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
  activity_id text not null references activities (id) on delete restrict,
  timer_type text not null check (timer_type in ('activity_retry')),
  fire_at integer not null,
  status text not null check (status in ('pending', 'fired', 'cancelled')),
  created_at integer not null,
  fired_at integer,
  check (status <> 'fired' or fired_at is not null)
);

create unique index durable_timers_one_pending_per_activity_idx
on durable_timers (activity_id)
where status = 'pending';

create index durable_timers_due_idx
on durable_timers (status, fire_at)
where status = 'pending';

create trigger terminal_durable_timers_are_immutable
before update on durable_timers
when old.status <> 'pending'
begin
  select raise(abort, 'terminal durable timers are immutable');
end;
