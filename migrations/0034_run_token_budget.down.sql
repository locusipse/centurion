-- Reverses 0034. The reservation table goes first (it references runs and
-- attempts, nothing references it); the two budget columns name only
-- themselves in their CHECKs, so SQLite (3.35+) drops them cleanly. Token
-- accounting is lost with them, which is the point of reverting: every run
-- returns to bytes-only budgets.
drop trigger activity_attempt_token_reservations_settlement_is_fenced;
drop trigger activity_attempt_token_reservations_same_root;
drop index activity_attempt_token_reservations_run_status_idx;
drop table activity_attempt_token_reservations;

alter table run_resource_budgets
drop column tokens_used;

alter table run_resource_budgets
drop column token_ceiling;
