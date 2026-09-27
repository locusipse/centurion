-- What run inspection reads about a launch that the ledger did not yet hold
-- (decision 1157, task 6605). Process identity is deliberately NOT here: it
-- lives in `activity_effect_records` (ADR-0045/0046), and inspection reads it
-- from there, so recovery never has two answers.

-- The model a provider launch ran with, when it named one (the request's, or
-- the vendor's configured default). NULL for a command, and for a vendor left
-- to choose its own.
alter table command_executions
add column model text check (model is null or length(model) between 1 and 256);

-- The staged transcript's key. `transcript_artifact_id` references a
-- PUBLISHED artifact and stays NULL until publication; this names the staged
-- file the result already reports (ADR-0071), so inspection can point at it.
alter table command_executions
add column transcript_staged_key text check (
  transcript_staged_key is null or length(transcript_staged_key) between 1 and 512
);
