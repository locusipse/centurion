-- A Codex row of the new billing values goes back to what was written before: tokens only, no cost.
create table model_calls_previous (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    kind text not null check (kind in ('model', 'agent')),
    vendor text not null check (vendor in ('anthropic', 'claude', 'codex')),
    model text not null check (length(model) between 1 and 128),
    outcome text not null check (length(outcome) between 1 and 64),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    cache_read_tokens integer check (cache_read_tokens is null or cache_read_tokens >= 0),
    cache_write_tokens integer check (cache_write_tokens is null or cache_write_tokens >= 0),
    cost_usd real check (cost_usd is null or cost_usd >= 0),
    billing text check (
        billing is null
        or billing in ('cli_reported', 'tokens_only', 'api_list_price', 'api_unpriced')
    ),
    latency_ms integer not null check (latency_ms >= 0),
    implementation text not null check (implementation in ('real', 'replay', 'reuse')),
    ended_at_ms integer not null,
    source_run_id text check (source_run_id is null or length(source_run_id) between 1 and 128),
    source_activity_id text check (
        source_activity_id is null or length(source_activity_id) between 1 and 128
    ),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;

insert into model_calls_previous (
    run_id, caller_run_id, activity_id, attempt_id, kind, vendor, model, outcome,
    input_tokens, output_tokens, cache_read_tokens, cache_write_tokens, cost_usd, billing,
    latency_ms, implementation, ended_at_ms, source_run_id, source_activity_id
)
select
    run_id,
    caller_run_id,
    activity_id,
    attempt_id,
    kind,
    vendor,
    model,
    outcome,
    input_tokens,
    output_tokens,
    cache_read_tokens,
    cache_write_tokens,
    case
        when billing in ('codex_list_price_estimate', 'codex_unpriced', 'subscription') then null
        else cost_usd
    end as cost_usd,
    case
        when
            billing in ('codex_list_price_estimate', 'codex_unpriced', 'subscription')
            then 'tokens_only'
        else billing
    end as billing,
    latency_ms,
    implementation,
    ended_at_ms,
    source_run_id,
    source_activity_id
from model_calls;

drop table model_calls;
alter table model_calls_previous rename to model_calls;
