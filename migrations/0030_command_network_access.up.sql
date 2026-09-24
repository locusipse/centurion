-- Records the network posture each supervised command was admitted under
-- (plan 1047 task 6586; ADR-0062).
--
-- READ THIS BEFORE TRUSTING THE COLUMN. In the host-native topology this
-- records what the command was AUTHORIZED to do, not what the kernel stopped
-- it from doing. A row reading 'none' means no network capability was granted
-- and none was declared; the child still runs as the daemon's uid on the
-- daemon's network namespace and can open a socket regardless. Enforcement is
-- policy-level here, exactly as ADR-0058 says the working directory is not a
-- filesystem boundary.
--
-- The column is therefore evidence of INTENT and AUTHORIZATION, which is what
-- an audit needs to answer "was this command supposed to reach the network",
-- and is deliberately not evidence of containment.
alter table command_executions
add column network_access text not null default 'none' check (network_access in ('none', 'outbound'));

-- `command` is network-off by default (plan 983 task 5801): a workflow's own
-- command has no business reaching the network unless something says so.
-- `provider_agent` declares `outbound`, because talking to a model endpoint is
-- the whole point of the process.
--
-- The default is 'none' rather than nullable: an execution recorded without an
-- explicit posture is one nobody authorized for the network, and that is the
-- safe reading rather than an unknown one.
create index command_executions_network on command_executions (network_access, started_at);
