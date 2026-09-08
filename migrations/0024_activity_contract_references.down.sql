-- Downgrade must never silently drop a persisted contract reference: an
-- activity that resolved an extension contract cannot be re-expressed as a
-- legacy builtin row, so refuse instead of rewriting recorded meaning.
create temporary table activity_contract_references_downgrade_guard (
  pinned_rows integer not null check (pinned_rows = 0)
);
insert into activity_contract_references_downgrade_guard
select
  (
    select count(*) from activities
    where contract_id is not null
  )
  + (select count(*) from activity_contracts);
drop table activity_contract_references_downgrade_guard;

drop trigger activities_contract_reference_is_immutable;
drop trigger activities_contract_reference_is_consistent;
drop index activities_contract_idx;
alter table activities drop column contract_id;

drop trigger activity_contracts_are_immutable;
drop index activity_contracts_qualified_name_idx;
drop table activity_contracts;
