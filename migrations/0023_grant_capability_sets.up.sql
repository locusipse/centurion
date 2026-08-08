-- Widens workspace_grants.scopes_json from the single literal
-- '["filesystem.workspace.read"]' (migration 0011) to a validated capability
-- set, keeping one active grant row per (workspace_id, principal).
--
-- Widening a CHECK constraint requires a table rebuild, and three tables carry
-- foreign keys into workspace_grants, so this uses the checked deferred
-- foreign-key rebuild pattern established by migrations 0015 and 0020. The
-- runner validates pragma_foreign_key_check and clears the transient deferred
-- counter before committing.
--
-- Schema presence alone grants nothing new: no code path writes any value other
-- than the read-only literal, and the read-side authorization predicates still
-- compare scopes_json for exact equality against it. Widened rows become
-- reachable only with implement-grant-revoke-handlers.
pragma defer_foreign_keys = on;

drop trigger workspace_grants_validate_transition;
drop trigger workspace_grants_keep_identity;
drop index workspace_grants_one_active_principal_idx;

create table workspace_grants_next (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  workspace_id text not null references workspaces (id) on delete restrict,
  principal text not null check (length(principal) between 1 and 1024),
  -- Declarative shape only: a minified JSON array of one to six elements. Six is
  -- the size of the closed capability vocabulary, and elements are unique, so no
  -- legal set is longer. Minified canonical form is load-bearing rather than
  -- cosmetic: the read-only set must stay byte-identical to the literal that
  -- existing authorization predicates and the down migration compare against.
  -- The guard is a CASE rather than a flat AND chain because json_array_length and
  -- json raise a malformed-JSON error rather than returning NULL; CASE evaluates
  -- only the branch it selects, so a non-JSON value fails as a constraint violation
  -- instead of a bare SQL error.
  -- The explicit else 0 matters because a CHECK whose expression evaluates to NULL
  -- passes, so every non-array shape has to land on a literal false.
  -- The AND that remains inside the when arm is not the same bet, and does not
  -- contradict the wrapper note on the trigger below: a CHECK's own expression is
  -- short-circuited, so json_type never sees the non-JSON value that json_valid
  -- already rejected. The trigger's note is about a guard whose right operand is a
  -- subquery over a table-valued function, where the planner may set the co-routine
  -- up before the guard is tested. Under the pinned SQLite neither form actually
  -- raises -- both are short-circuited, which the short-circuit case in
  -- tests/store/workspace_repository_tests.cpp pins -- so the trigger's wrappers are
  -- redundancy against a planner that does, not a workaround for one that does now.
  -- Do not reconcile the two by rewriting either guard into the other's style.
  -- Membership, ordering, uniqueness, and the read-elevation rule need json_each,
  -- which is a table-valued function and therefore unavailable in a CHECK; they
  -- are enforced by workspace_grants_validate_capability_set below.
  scopes_json text not null check (
    case
      when json_valid(scopes_json) and json_type(scopes_json) = 'array'
        then json_array_length(scopes_json) between 1 and 6 and scopes_json = json(scopes_json)
      else 0
    end
  ),
  revision integer not null default 1 check (revision > 0),
  status text not null check (status in ('active', 'revoked')),
  created_at integer not null,
  expires_at integer,
  revoked_at integer,
  unique (id, workspace_id),
  check ((status = 'active' and revoked_at is null) or (status = 'revoked' and revoked_at is not null)),
  check (expires_at is null or expires_at > created_at)
);

insert into workspace_grants_next (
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

-- Unlike the migration 0015 and 0020 rebuilds, workspace_grants is named by triggers on other tables
-- (console_session_workspaces_validate_authority and the agent-tool-snapshot authority guards). A modern
-- ALTER TABLE RENAME reparses every trigger in the schema to rewrite references, and those triggers name a
-- workspace_grants that does not exist between the drop above and the rename below, so the reparse fails.
-- The legacy rename renames the table without rewriting references, which is what is wanted here: every
-- existing reference already names workspace_grants, and nothing references workspace_grants_next.
--
-- One artifact of renaming without rewriting: the stored DDL keeps the quoted name the rename produced, so
-- sqlite_schema.sql for this table reads create table "workspace_grants" where a database that created the
-- table under that name directly stores it unquoted. The same holds after the downgrade. The difference is
-- textual only -- columns, constraints, and triggers are identical, and no code path reads sqlite_schema.sql
-- for this table -- but it does mean the post-downgrade DDL does not diff identical against a reference
-- database built to 0022, contrary to what this migration's delivery report claimed.
pragma legacy_alter_table = on;
alter table workspace_grants_next rename to workspace_grants;
pragma legacy_alter_table = off;

create unique index workspace_grants_one_active_principal_idx
on workspace_grants (workspace_id, principal)
where status = 'active';

-- Validates the capability set itself, which needs json_each and therefore cannot
-- live in a CHECK. A BEFORE INSERT trigger fires ahead of column constraints, so
-- this WHEN clause sees values the CHECK has not screened yet.
--
-- Every JSON call is wrapped in the same validity CASE rather than relying on the
-- leading json_valid branch to short-circuit. OR short-circuiting is a planner
-- optimization, not a guarantee: a subquery over a table-valued function may be
-- flattened into a co-routine that is set up before the branch is tested, and
-- json_each, json_array_length, and json_extract raise a bare malformed-JSON
-- error instead of returning NULL, so an unprotected call would fail a non-JSON
-- value with SQLITE_ERROR rather than a constraint violation. The pinned SQLite
-- does short-circuit this guard, so the wrappers are redundancy rather than a
-- fix for present behavior; see the note on the scopes_json CHECK above, which
-- relies on short-circuiting for the same reason and is not in conflict with
-- this one. Substituting the empty array keeps the failure on the length branch
-- below.
--
-- Membership, uniqueness, ordering, and minified canonical form are all decided by
-- one comparison: rebuild the set as a sorted, de-duplicated, vocabulary-filtered
-- array and require the stored text to equal it. An element outside the vocabulary
-- is filtered out, a duplicate is collapsed, and either way the rebuilt array
-- differs from the original, so the row is refused.
--
-- The elevation rule -- a set carrying any filesystem or process capability must
-- also carry filesystem.workspace.read -- reduces to an index-zero test because
-- filesystem.workspace.read is the lexicographic minimum of the vocabulary and
-- the set is sorted. '["git.local.read"]' is the one legal set without it: Git
-- inspection is neither a filesystem nor a process capability.
--
-- There is no matching BEFORE UPDATE trigger because workspace_grants_keep_identity
-- already refuses any update that changes scopes_json.
create trigger workspace_grants_validate_capability_set
before insert on workspace_grants
when
  json_valid(new.scopes_json) is not 1
  or json_type(case when json_valid(new.scopes_json) then new.scopes_json else '[]' end) is not 'array'
  or json_array_length(case when json_valid(new.scopes_json) then new.scopes_json else '[]' end) not between 1 and 6
  or new.scopes_json is not (
    select json_group_array(value)
    from (
      select distinct value
      from json_each(case when json_valid(new.scopes_json) then new.scopes_json else '[]' end)
      where
        value in (
          'filesystem.workspace.read', 'filesystem.workspace.write', 'git.local.read',
          'process.build', 'process.project_script', 'process.test'
        )
      order by value
    ) as sorted
  )
  or (
    json_extract(case when json_valid(new.scopes_json) then new.scopes_json else '[]' end, '$[0]')
    is not 'filesystem.workspace.read'
    and new.scopes_json is not '["git.local.read"]'
  )
begin
  select raise(abort, 'workspace grant scopes_json must be a sorted unique capability set from the known vocabulary');
end;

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
