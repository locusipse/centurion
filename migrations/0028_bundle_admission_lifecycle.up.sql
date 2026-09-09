-- Mutable admission lifecycle for the immutable bundles migration 0026 installs,
-- required by ADR-0048. ADR-0047 deliberately rejected a `retired_at` column on
-- `workflow_bundles` as speculative: those rows are immutable like
-- `workflow_definitions`, and retirement is separate mutable state that belongs
-- in its own table alongside them. This is that table.
--
-- One row per installed bundle version carries the only two lifecycle facts a
-- host decides after installation: whether the version still admits new runs,
-- and which single version of a name new starts select when they do not name one.
-- Nothing here rewrites history. `workflow_bundles` stays immutable, and
-- `bundle_run_admissions` stays immutable and undeleted, so a run admitted under
-- a version keeps its frozen source and contract after that version stops
-- admitting new runs.
create table workflow_bundle_lifecycle (
  bundle_id text primary key not null references workflow_bundles (id) on delete restrict,
  -- Denormalized from the immutable row so the single-published-version index can
  -- be a partial unique index on a real column rather than a correlated lookup.
  -- A trigger below keeps both columns equal to the row they name.
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  -- installed: startable by name and version, but not the name's selection.
  -- published: the version a start selects when it names no version.
  -- retired: admits no new run under any selector, and stays readable forever.
  admission_state text not null check (
    admission_state in ('installed', 'published', 'retired')
  ),
  updated_at integer not null
);

-- Selection must be unambiguous: a start that names only a bundle name resolves
-- to exactly one version or to none. A partial unique index makes "at most one
-- published version per name" structural, so publication cannot be a read of the
-- current selection followed by two writes that race into two published rows.
create unique index workflow_bundle_lifecycle_published_idx
on workflow_bundle_lifecycle (bundle_name)
where admission_state = 'published';

create index workflow_bundle_lifecycle_name_idx
on workflow_bundle_lifecycle (bundle_name, bundle_version);

-- The denormalized selector must name the row it claims to describe, in both
-- directions and on every write. Without this a lifecycle row could publish a
-- name and version no installed bundle has, and selection would resolve to a
-- bundle whose frozen contract says something else entirely.
create trigger workflow_bundle_lifecycle_validate_insert_selector
before insert on workflow_bundle_lifecycle
when
  not exists (
    select 1 from workflow_bundles
    where
      workflow_bundles.id = new.bundle_id
      and workflow_bundles.bundle_name = new.bundle_name
      and workflow_bundles.bundle_version = new.bundle_version
  )
begin
  select raise(abort, 'a bundle lifecycle row must name its installed bundle');
end;

create trigger workflow_bundle_lifecycle_validate_update_selector
before update on workflow_bundle_lifecycle
when
  new.bundle_id <> old.bundle_id
  or new.bundle_name <> old.bundle_name
  or new.bundle_version <> old.bundle_version
begin
  select raise(abort, 'a bundle lifecycle row cannot be repointed at another bundle');
end;

-- Retirement is terminal. A version that stopped admitting new runs cannot be
-- brought back, because the reason it was withdrawn is not recorded and a
-- resurrection would silently re-authorize starts an operator refused. Rolling
-- back means publishing an older version that was never retired, which is a
-- decision about the selection rather than a reversal of a withdrawal.
create trigger workflow_bundle_lifecycle_retirement_is_terminal
before update on workflow_bundle_lifecycle
when old.admission_state = 'retired' and new.admission_state <> 'retired'
begin
  select raise(abort, 'a retired workflow bundle cannot admit new runs again');
end;

-- Retirement is a state, never a deletion: deleting the row would erase the
-- record that a version was withdrawn and would silently return it to admitting
-- new runs, which is exactly the retention sweep this design refuses to have.
create trigger workflow_bundle_lifecycle_rows_are_not_deleted
before delete on workflow_bundle_lifecycle
begin
  select raise(abort, 'workflow bundle lifecycle rows are not deleted');
end;

-- The fence, at the schema rather than at one call site. `run_service` refuses a
-- retired bundle earlier with the same non-leaking not-found an unknown bundle
-- gives, but every invariant on these tables is structural precisely so a second
-- call site cannot weaken it. It fails closed on a missing lifecycle row too: a
-- bundle whose lifecycle is unknown admits nothing rather than everything.
create trigger bundle_run_admissions_reject_withdrawn_bundles
before insert on bundle_run_admissions
when
  not exists (
    select 1 from workflow_bundle_lifecycle
    where
      workflow_bundle_lifecycle.bundle_id = new.bundle_id
      and workflow_bundle_lifecycle.admission_state in ('installed', 'published')
  )
begin
  select raise(abort, 'a bundle run admission requires a bundle that still admits new runs');
end;

-- Every bundle installed before this migration keeps admitting exactly what it
-- admitted, and nothing becomes published. Publication is an explicit decision
-- in every other case, so inventing one here — by publishing the greatest
-- installed version, say — would make an upgrade's selection depend on whether
-- the host happened to install before or after this migration.
insert into workflow_bundle_lifecycle (
  bundle_id, bundle_name, bundle_version, admission_state, updated_at
)
select
  id,
  bundle_name,
  bundle_version,
  'installed' as admission_state,
  installed_at
from workflow_bundles;
