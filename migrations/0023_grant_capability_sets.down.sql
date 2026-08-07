-- Restores the migration-0011 workspace_grants shape, whose CHECK admits exactly
-- '["filesystem.workspace.read"]'.
--
-- This downgrade fails closed. It refuses while any grant row carries a widened
-- capability set rather than narrowing that row to the read-only literal.
-- Narrowing would remove authority with no audit record, leaving revision and
-- created_at unchanged while the row's meaning changed -- which is precisely what
-- workspace_grants_keep_identity exists to forbid -- and it would not round-trip,
-- because reapplying migration 0023 could not restore the discarded authority.
--
-- The guard counts every row, not only active ones. The restored CHECK is a
-- column constraint and applies to revoked rows too, so an active-only guard
-- would pass and then fail during the rebuild below with an unattributable
-- constraint error. Note the operator consequence: because scopes_json is
-- immutable in place, revoking a widened grant does NOT clear the obstruction --
-- the revoked row keeps its widened set. Inspect the offending rows with:
--
--   select id, principal, status, scopes_json from workspace_grants
--   where scopes_json <> '["filesystem.workspace.read"]';
create temporary table migration_0023_downgrade_guard (
  widened_grants integer not null
);

create temporary trigger migration_0023_refuse_widened_grants
before insert on migration_0023_downgrade_guard
when new.widened_grants > 0
begin
  select raise(abort, 'downgrade refused: workspace_grants.scopes_json holds a widened capability set; see migration 0023');
end;

insert into migration_0023_downgrade_guard (widened_grants)
select count(*) from workspace_grants
where scopes_json <> '["filesystem.workspace.read"]';

drop trigger migration_0023_refuse_widened_grants;
drop table migration_0023_downgrade_guard;

pragma defer_foreign_keys = on;

drop trigger workspace_grants_validate_transition;
drop trigger workspace_grants_keep_identity;
drop trigger workspace_grants_validate_capability_set;
drop index workspace_grants_one_active_principal_idx;

create table workspace_grants_prior (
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

insert into workspace_grants_prior (
  id, workspace_id, principal, scopes_json, revision, status, created_at, expires_at, revoked_at
)
select
  id,
  workspace_id,
  principal,
  scopes_json,
  revision,
  status,
  created_at,
  expires_at,
  revoked_at
from workspace_grants;

drop table workspace_grants;

-- See the matching note in 0023_grant_capability_sets.up.sql: triggers on other tables name workspace_grants,
-- so the rename must not reparse and rewrite schema references.
pragma legacy_alter_table = on;
alter table workspace_grants_prior rename to workspace_grants;
pragma legacy_alter_table = off;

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
