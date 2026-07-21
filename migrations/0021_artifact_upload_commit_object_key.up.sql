-- Pre-allocated published-artifact identity recorded when an upload enters the
-- `committing` state. The commit path renames the confined staging object to the
-- published root under this key OUTSIDE the writer transaction (ADR-0032), so a
-- crash after the rename but before the publication transaction leaves no other
-- durable link to the renamed object. Persisting the key lets startup
-- reconciliation deterministically find that rename target and finish the
-- interrupted publication instead of guessing. It is null in every non-committing
-- state and equals `artifact_id` once the upload is committed.
alter table artifact_uploads add column commit_object_key text
check (
  commit_object_key is null
  or (
    length(commit_object_key) = 36 and commit_object_key = lower(commit_object_key)
    and substr(commit_object_key, 9, 1) = '-' and substr(commit_object_key, 14, 1) = '-'
    and substr(commit_object_key, 15, 1) = '7' and substr(commit_object_key, 19, 1) = '-'
    and substr(commit_object_key, 20, 1) glob '[89ab]' and substr(commit_object_key, 24, 1) = '-'
    and length(replace(commit_object_key, '-', '')) = 32
    and replace(commit_object_key, '-', '') not glob '*[^0-9a-f]*'
  )
);
