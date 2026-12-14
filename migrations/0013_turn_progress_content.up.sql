-- Centurion's own store (ADR-0123): every model turn, of every vendor, writes
-- its progress row while it runs, and the row carries what the turn is doing.
--
-- vendor is the turn's vendor. text_tail is the last 4096 bytes of the text the
-- model has written, cut at a UTF-8 boundary; thinking text is never kept.
-- tools is a JSON array of at most 64 tool uses, each {tool, target, status}:
-- the tool's name, what it was aimed at (a path, a pattern or a command's
-- program, at most 512 bytes, never a file's content) or null, and asked,
-- ran, failed or denied. tools_truncated says more were asked for.
-- input_tokens, cache_read_tokens and cache_write_tokens are the usage so far,
-- null where the vendor has not reported it. The row is still removed when the
-- turn ends; the turn's result in the engine's history is the record.
alter table turn_progress add column vendor text not null default 'anthropic' check (
    vendor in ('anthropic', 'claude', 'codex')
);
alter table turn_progress add column text_tail text not null default '' check (
    length(cast(text_tail as blob)) <= 4096
);
alter table turn_progress add column tools text not null default '[]' check (
    json_valid(tools) and json_type(tools) = 'array' and json_array_length(tools) <= 64
);
alter table turn_progress add column tools_truncated integer not null default 0 check (
    tools_truncated in (0, 1)
);
alter table turn_progress add column input_tokens integer check (
    input_tokens is null or input_tokens >= 0
);
alter table turn_progress add column cache_read_tokens integer check (
    cache_read_tokens is null or cache_read_tokens >= 0
);
alter table turn_progress add column cache_write_tokens integer check (
    cache_write_tokens is null or cache_write_tokens >= 0
);
