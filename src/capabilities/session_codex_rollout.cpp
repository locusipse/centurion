/// @file
/// @brief Reads the owned Codex rollout inside the guest and emits only task identity and digest.
module centurion.capabilities.session_codex_rollout;

import std;
import centurion.engine.json;
import centurion.capabilities.session_docker;

namespace centurion::capabilities::session_codex_rollout {
namespace {

constexpr auto root   = "/home/node/codex/sessions";
constexpr auto reader = R"js(
const fs = require('node:fs');
const crypto = require('node:crypto');
const [root, expectedSource] = process.argv.slice(1);
const uid = process.getuid();
const uuid = /^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/;
const shape = [/^\d{4}$/, /^\d{2}$/, /^\d{2}$/];
const files = [];
let count = 0;
function walk(dir, depth) {
  const status = fs.lstatSync(dir);
  if (!status.isDirectory() || status.uid !== uid || (status.mode & 0o022)) throw 1;
  for (const item of fs.readdirSync(dir, {withFileTypes:true})) {
    if (++count > 64) throw 1;
    const path = dir + '/' + item.name;
    if (depth < shape.length && item.isDirectory() && shape[depth].test(item.name)) walk(path, depth+1);
    else if (depth === shape.length && item.isFile() && /^rollout-[0-9A-Za-z-]+\.jsonl$/.test(item.name)) files.push(path);
    else throw 1;
  }
}
function read(path) {
  const fd = fs.openSync(path, fs.constants.O_RDONLY | fs.constants.O_NOFOLLOW | fs.constants.O_NONBLOCK);
  try {
    const st = fs.fstatSync(fd);
    const max = 1024 * 1024;
    if (!st.isFile() || st.uid !== uid || st.nlink !== 1 || st.size > max || (st.mode & 0o022)) throw 1;
    const buf = Buffer.alloc(st.size);
    let length = 0;
    while (length < buf.length) {
      const n = fs.readSync(fd, buf, length, buf.length-length, null);
      if (!n) break;
      length += n;
    }
    const end = buf.subarray(0, length).lastIndexOf(10);
    return end < 0 ? [] : new TextDecoder('utf-8', {fatal:true}).decode(buf.subarray(0,end)).split('\n');
  } finally { fs.closeSync(fd); }
}
function utcMillis(timestamp) {
  if (typeof timestamp !== 'string' || !/^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/.test(timestamp)) return 0;
  const parsed = Date.parse(timestamp);
  return Number.isSafeInteger(parsed) && parsed > 0 && new Date(parsed).toISOString() === timestamp ? parsed : 0;
}
try {
  let exists = true;
  try { fs.lstatSync(root); } catch (error) { if(error.code !== 'ENOENT') throw error; exists = false; }
  if (exists) walk(root,0);
  if (files.length > 1) throw 1;
  const evidence = {session:'', turn:'', digest:'', completed:false, present:files.length === 1, started_ms:0, finished_ms:0};
  let started = 0;
  for (const [i, line] of (files.length ? read(files[0]) : []).entries()) {
    const {type,payload:p,timestamp} = JSON.parse(line);
    if (i === 0) {
      if(type!=='session_meta' || p.cwd!=='/fixture' || p.source!==expectedSource || p.cli_version!=='0.174.0' || !uuid.test(p.id)) throw 1;
      evidence.session = p.id;
    } else if (type === 'session_meta') throw 1;
    if (type !== 'event_msg') continue;
    if (p.type === 'task_started') {
      if (evidence.turn || !uuid.test(p.turn_id)) throw 1;
      evidence.turn = p.turn_id;
      started = utcMillis(timestamp);
    } else if (p.type === 'item_completed' && p.item?.type === 'UserMessage') {
      if (!evidence.turn || p.turn_id !== evidence.turn || evidence.digest || evidence.completed ||
          p.item.content?.length !== 1 || p.item.content[0]?.type !== 'text' || typeof p.item.content[0].text !== 'string') throw 1;
      evidence.digest = crypto.createHash('sha256').update(p.item.content[0].text,'utf8').digest('hex');
    } else if (p.type === 'task_complete') {
      if (!evidence.turn || p.turn_id !== evidence.turn || !evidence.digest || evidence.completed) throw 1;
      evidence.completed = true;
      const finished = utcMillis(timestamp);
      if (started && finished > started) {
        evidence.started_ms = started;
        evidence.finished_ms = finished;
      }
    } else if (p.type === 'turn_aborted') throw 1;
  }
  process.stdout.write(JSON.stringify(evidence));
} catch { process.exitCode = 1; }
)js";

constexpr auto archiver = R"js(
const fs = require('node:fs');
const [source,id] = process.argv.slice(1);
try {
  if (!/^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/.test(id)) throw 1;
  const st = fs.lstatSync(source);
  if (!st.isDirectory() || st.uid !== process.getuid()) throw 1;
  const dest = source + '.centurion-' + id;
  fs.mkdirSync(dest, {mode:0o700});
  fs.renameSync(source, dest + '/sessions');
} catch { process.exitCode = 1; }
)js";

constexpr auto stopper = R"js(
const fs = require('node:fs');
const id = process.argv[2];
try {
  if (!/^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/.test(id)) throw 1;
  const timers = [];
  for (const pid of fs.readdirSync('/proc')) {
    if (!/^\d+$/.test(pid) || Number(pid) <= 1) continue;
    try {
      const proc = '/proc/' + pid;
      const argv = fs.readFileSync(proc + '/cmdline','utf8').split('\0');
      if (argv[0] !== '/usr/bin/timeout' || !argv.includes('/usr/local/bin/codex')) continue;
      if (fs.readFileSync(proc + '/environ','utf8').split('\0').includes('CENTURION_CODEX_ATTEMPT=' + id)) timers.push(Number(pid));
    } catch (error) {
      if (error.code !== 'ENOENT' && error.code !== 'ESRCH') throw error;
    }
  }
  if(timers.length > 1) throw 1;
  if(timers.length) process.kill(timers[0], 'SIGTERM');
} catch (error) { if(error?.code !== 'ESRCH') process.exitCode = 1; }
)js";

auto node(std::string_view guest, std::string_view program) -> std::vector<std::string> {
  return {"exec", std::string{guest}, "/usr/bin/env", "-i", "/usr/local/bin/node", "-e", std::string{program}, root};
}

auto field(engine::json::value object, std::string_view key) {
  return object.at_key(key).and_then([](auto value) { return value.template get<std::string>(); });
}

} // namespace

auto corroborates_exec(evidence const& observed, std::string_view thread, std::string_view digest) -> bool {
  return observed.present_ && observed.completed_ && !thread.empty() && observed.session_ == thread && !observed.turn_.empty() &&
         !digest.empty() && observed.prompt_sha256_ == digest && observed.timing_ && observed.timing_->started_unix_ms_ > 0 &&
         observed.timing_->finished_unix_ms_ > observed.timing_->started_unix_ms_;
}

auto collect(std::filesystem::path const& socket, std::string_view guest, std::chrono::steady_clock::time_point deadline,
             launch_source source) -> std::expected<evidence, std::string> {
  auto args = node(guest, reader);
  args.emplace_back(source == launch_source::exec ? "exec" : "cli");
  auto const bytes = session_docker::command(socket, args, deadline, 512);
  if (!bytes) {
    return std::unexpected("Codex turn evidence could not be read");
  }
  auto const value = engine::json::document::parse(*bytes);
  if (!value || value->root().get_object().transform([](auto object) { return object.size(); }).value_or(0) != 7) {
    return std::unexpected("Codex turn evidence did not match its projection");
  }
  auto session   = field(value->root(), "session");
  auto turn      = field(value->root(), "turn");
  auto digest    = field(value->root(), "digest");
  auto completed = value->root().at_key("completed").and_then([](auto item) { return item.template get<bool>(); });
  auto present   = value->root().at_key("present").and_then([](auto item) { return item.template get<bool>(); });
  auto started   = value->root().at_key("started_ms").and_then([](auto item) { return item.template get<std::uint64_t>(); });
  auto finished  = value->root().at_key("finished_ms").and_then([](auto item) { return item.template get<std::uint64_t>(); });
  if (!session || !turn || !digest || !completed || !present || !started || !finished ||
      ((*started != 0 || *finished != 0) && (!*completed || !*present || turn->empty() || *started == 0 ||
                                             *finished <= *started || *finished > 8'640'000'000'000'000ULL))) {
    return std::unexpected("Codex turn evidence did not match its projection");
  }
  auto timing = *started == 0 ? std::nullopt : std::optional{turn_interval{*started, *finished}};
  return evidence{std::move(*session), std::move(*turn), std::move(*digest), *completed, *present, timing};
}

auto archive(std::filesystem::path const& socket, std::string_view guest, std::string_view attempt,
             std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string> {
  auto args = node(guest, archiver);
  args.emplace_back(attempt);
  auto const output = session_docker::command(socket, args, deadline, 1);
  if (!output || !output->empty()) {
    return std::unexpected("the completed Codex rollout could not be archived");
  }
  return {};
}

auto stop(std::filesystem::path const& socket, std::string_view guest, std::string_view attempt,
          std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string> {
  auto args = node(guest, stopper);
  args.emplace_back(attempt);
  auto const output = session_docker::command(socket, args, deadline, 1);
  if (!output || !output->empty()) {
    return std::unexpected("the owned Codex timer could not be signaled");
  }
  return {};
}

} // namespace centurion::capabilities::session_codex_rollout
