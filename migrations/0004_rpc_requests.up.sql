-- Durable, transport-independent idempotency decisions. Authentication secrets
-- are never stored; principal contains only the adapter's opaque identity.
create table rpc_requests (
  id integer primary key,
  request_id text not null,
  principal text not null check (length(principal) > 0),
  api_version text not null,
  service text not null,
  method text not null,
  request_sha256 text not null check (
    length(request_sha256) = 64
    and request_sha256 = lower(request_sha256)
    and request_sha256 not glob '*[^0-9a-f]*'
  ),
  status text not null check (status in ('running', 'completed', 'failed')),
  response_type text,
  response_ref text,
  error_code text,
  error_message text,
  created_at integer not null,
  completed_at integer,
  unique (principal, request_id),
  check (
    (
      status = 'running' and completed_at is null and response_type is null
      and response_ref is null and error_code is null and error_message is null
    )
    or (
      status = 'completed' and completed_at is not null and response_type is not null
      and response_ref is not null and error_code is null and error_message is null
    )
    or (
      status = 'failed' and completed_at is not null and response_type is null
      and response_ref is null and error_code is not null and error_message is not null
    )
  )
);
