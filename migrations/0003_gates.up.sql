-- Centurion's own store (ADR-0094 sections 3 to 5): the gates a workflow
-- opens, the answers a person gives and the outcome of each gate.
--
-- run_id is the engine's root run identifier and gate_run_id the identifier of
-- the run that opened the gate, both opaque text. gate_key is the workflow's
-- own key for the gate (phase-N.gate-M). Nothing here refers to a table of the
-- engine's database.
create table gates (
    run_id text not null check (length(run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    name text not null check (length(name) between 1 and 64),
    summary text not null check (length(cast(summary as blob)) between 1 and 16384),
    answers_json text not null,
    opened_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key)
) without rowid;

-- An answer is an attempt: several can exist while a gate is pending, each with
-- its own answer_id. The engine's answer names the attempt that counts.
create table gate_answers (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text not null check (length(answer_id) between 1 and 128),
    interaction_id text not null check (length(interaction_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    reason text not null check (length(cast(reason as blob)) <= 8192),
    by_principal text not null check (length(by_principal) between 1 and 128),
    answered_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key, answer_id),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;

-- The recorded outcome of a gate, written by the workflow after it parsed the
-- engine's answer. answer_id is null when the engine's answer named none (an
-- answer given with the engine's own command).
create table gate_settlements (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text check (answer_id is null or length(answer_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    settled_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;
