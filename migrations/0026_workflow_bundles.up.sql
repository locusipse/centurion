-- Immutable host-installed workflow bundles and non-console run admission,
-- required by ADR-0047. A bundle is the frozen admission contract a host
-- process installs for one workflow: which definition it starts, which input
-- it accepts, and which authenticated principals may start it. Registration is
-- a host-process capability, so no wire operation writes these rows.
create table workflow_bundles (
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
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  qualified_name text not null check (
    qualified_name = bundle_name || '@' || bundle_version
  ),
  definition_id text not null references workflow_definitions (id) on delete restrict,
  -- The bounded declared input contract, not a general schema language: a
  -- canonical object naming required top-level fields, their JSON types, and
  -- whether further top-level fields are admitted.
  input_contract_json text not null check (
    json_valid(input_contract_json)
    and json_type(input_contract_json) = 'object'
  ),
  input_contract_sha256 text not null check (
    length(input_contract_sha256) = 64
    and input_contract_sha256 = lower(input_contract_sha256)
    and input_contract_sha256 not glob '*[^0-9a-f]*'
  ),
  -- Canonical sorted JSON array of exactly the principals allowed to start this
  -- bundle. An empty array authorizes nobody; there is no wildcard, so a bundle
  -- installed without principals is inert rather than open.
  authorized_principals_json text not null check (
    json_valid(authorized_principals_json)
    and json_type(authorized_principals_json) = 'array'
  ),
  installed_at integer not null,
  -- A caller selects a bundle by name and version, so that pair must resolve to
  -- exactly one row. Reinstalling an identical bundle is idempotent in the
  -- repository; reinstalling a changed one is a refused redefinition, never a
  -- second row that would make selection ambiguous.
  unique (bundle_name, bundle_version),
  unique (qualified_name)
);

create index workflow_bundles_definition_idx
on workflow_bundles (definition_id);

create trigger workflow_bundles_are_immutable
before update on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;

create trigger workflow_bundles_are_not_deleted
before delete on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;

-- One row per run admitted through a bundle without a console session. It is
-- the durable record of who admitted the run and under which frozen bundle, and
-- it is the authorization target for later inspection of that run.
create table bundle_run_admissions (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  principal text not null check (length(principal) > 0),
  rpc_request_id integer not null references rpc_requests (id) on delete restrict,
  admitted_at integer not null
);

create index bundle_run_admissions_principal_idx
on bundle_run_admissions (principal, admitted_at, run_id);

create index bundle_run_admissions_bundle_idx
on bundle_run_admissions (bundle_id);

-- An admission cannot claim an identity the authenticated request was never
-- made under, so the ledger row is the authority for the recorded principal.
create trigger bundle_run_admissions_validate_rpc_principal
before insert on bundle_run_admissions
when
  not exists (
    select 1 from rpc_requests
    where
      rpc_requests.id = new.rpc_request_id
      and rpc_requests.principal = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must match its request ledger principal');
end;

-- The two admission paths are mutually exclusive at the schema, in both
-- directions. A non-console start can never acquire console authority, and a
-- console link can never be attached to a run a bundle already admitted, so
-- "without creating a console session" is a durable property of the run rather
-- than a property of the code path that happened to create it.
create trigger bundle_run_admissions_reject_console_linked_runs
before insert on bundle_run_admissions
when
  exists (
    select 1 from console_run_links
    where console_run_links.run_id = new.run_id
  )
begin
  select raise(abort, 'a bundle-admitted run cannot also be console linked');
end;

create trigger console_run_links_reject_bundle_admitted_runs
before insert on console_run_links
when
  exists (
    select 1 from bundle_run_admissions
    where bundle_run_admissions.run_id = new.run_id
  )
begin
  select raise(abort, 'a console run link cannot claim a bundle-admitted run');
end;

create trigger bundle_run_admissions_are_immutable
before update on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are immutable');
end;

create trigger bundle_run_admissions_are_not_deleted
before delete on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are durable admission evidence and are not deleted');
end;
