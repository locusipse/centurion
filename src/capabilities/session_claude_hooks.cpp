/// @file
/// @brief Converts guest hook input into fixed metadata before any bytes leave the guest.
module centurion.capabilities.session_claude_hooks;

import centurion.capabilities.session_docker;
import std;

namespace centurion::capabilities::session_claude_hooks {
namespace {

constexpr std::size_t spool_limit      = 4096;
constexpr auto        directory_prefix = "/tmp/centurion-turn-";
constexpr auto        events           = std::array{"SessionStart", "UserPromptSubmit", "Stop", "PermissionRequest"};

// Both processes validate the private directory and the opened file before reading or appending.
constexpr auto filesystem_checks = R"js(
const fs = require('node:fs');
const flags = fs.constants;
const uid = process.getuid();
function checkDir(path) {
  const dir = fs.lstatSync(path);
  if (!dir.isDirectory() || dir.uid !== uid || (dir.mode & 0o777) !== 0o700) throw 1;
}
function openFile(path, mode) {
  const fd = fs.openSync(path, mode | flags.O_NOFOLLOW | flags.O_NONBLOCK);
  const st = fs.fstatSync(fd);
  if (!st.isFile() || st.uid !== uid || st.nlink !== 1 || (st.mode & 0o777) !== 0o600) {
    fs.closeSync(fd);
    throw 1;
  }
  return fd;
}
function readBounded(fd, cap) {
  const bytes = Buffer.alloc(cap + 1);
  let used = 0;
  while (used <= cap) {
    const size = fs.readSync(fd, bytes, used, bytes.length - used, null);
    if (size === 0) return new TextDecoder('utf-8', {fatal: true}).decode(bytes.subarray(0, used));
    used += size;
  }
  throw 1;
}
)js";

constexpr auto producer = R"js(
const crypto = require('node:crypto');
const dir = require('node:path').dirname(__filename);
const [session, event] = process.argv.slice(2);
let locked = false;
function fail() {
  // Latch errors so the listener cannot accept a snapshot that skipped this row.
  try {
    checkDir(dir);
    fs.closeSync(fs.openSync(dir + '/failed', flags.O_CREAT | flags.O_EXCL | flags.O_WRONLY, 0o600));
  } catch {}
  process.exitCode = 1;
}
try {
  checkDir(dir);
  const input = JSON.parse(readBounded(0, 16384));
  if (input.cwd !== '/fixture' || input.session_id !== session || input.hook_event_name !== event) throw 1;
  const record = {hook_event_name: event, session_id: session};
  switch (event) {
    case 'SessionStart':
      if (input.source !== 'startup') throw 1;
      record.source = 'startup';
      break;
    case 'UserPromptSubmit':
      if (typeof input.prompt !== 'string' || !input.prompt.length) throw 1;
      record.prompt_sha256 = crypto.createHash('sha256').update(input.prompt, 'utf8').digest('hex');
      break;
    case 'Stop':
      if (input.stop_hook_active !== false || !Array.isArray(input.background_tasks) || input.background_tasks.length ||
          !Array.isArray(input.session_crons) || input.session_crons.length) throw 1;
      record.stop_hook_active = false;
      break;
    case 'PermissionRequest':
      break;
    default:
      throw 1;
  }
  const row = Buffer.from(JSON.stringify(record) + '\n');
  fs.mkdirSync(dir + '/append', 0o700);
  locked = true;
  const spool = openFile(dir + '/events', flags.O_WRONLY | flags.O_APPEND);
  try {
    if (fs.fstatSync(spool).size + row.length > 4096 || fs.writeSync(spool, row) !== row.length) throw 1;
  } finally {
    fs.closeSync(spool);
  }
} catch {
  fail();
} finally {
  if (locked) {
    try { fs.rmdirSync(dir + '/append'); } catch { fail(); }
  }
}
)js";

// Executed as inline trusted code. It never executes the prepared hook file or echoes an unvalidated spool.
constexpr auto reader = R"js(
const dir = process.argv[1];
const session = process.argv[2];
function checkFailure() {
  try { fs.lstatSync(dir + '/failed'); } catch (error) { if (error.code === 'ENOENT') return; }
  throw 1;
}
try {
  checkDir(dir);
  checkFailure();
  const spool = openFile(dir + '/events', flags.O_RDONLY);
  let bytes;
  try { bytes = readBounded(spool, 4096); } finally { fs.closeSync(spool); }
  if (bytes && !bytes.endsWith('\n')) throw 1;
  const output = [];
  for (const line of bytes.split('\n').slice(0, -1)) {
    const record = JSON.parse(line);
    if (record.session_id !== session) throw 1;
    const clean = {hook_event_name: record.hook_event_name, session_id: session};
    switch (record.hook_event_name) {
      case 'SessionStart':
        if (record.source !== 'startup') throw 1;
        clean.source = 'startup';
        break;
      case 'UserPromptSubmit':
        if (typeof record.prompt_sha256 !== 'string' || !/^[a-f0-9]{64}$/.test(record.prompt_sha256)) throw 1;
        clean.prompt_sha256 = record.prompt_sha256;
        break;
      case 'Stop':
        if (record.stop_hook_active !== false) throw 1;
        clean.stop_hook_active = false;
        break;
      case 'PermissionRequest':
        break;
      default:
        throw 1;
    }
    if (JSON.stringify(clean) !== line) throw 1;
    output.push(line + '\n');
  }
  checkFailure();
  process.stdout.write(output.join(''));
} catch {
  process.exitCode = 1;
}
)js";

constexpr auto installer = R"js(
const fs = require('node:fs');
try {
  const [dir, program] = process.argv.slice(1);
  fs.mkdirSync(dir, {mode: 0o700});
  fs.writeFileSync(dir + '/hook.cjs', program, {flag: 'wx', mode: 0o600});
  fs.writeFileSync(dir + '/events', '', {flag: 'wx', mode: 0o600});
} catch {
  process.exitCode = 1;
}
)js";

auto lower_hex(char digit) -> bool {
  return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
}

auto valid_session(std::string_view session) -> bool {
  if (session.size() != 36) {
    return false;
  }
  for (std::size_t index = 0; index < session.size(); ++index) {
    auto const separator = index == 8 || index == 13 || index == 18 || index == 23;
    if (separator ? session[index] != '-' : !lower_hex(session[index])) {
      return false;
    }
  }
  return true;
}

auto safe_identity(std::string_view guest, std::string_view session) -> bool {
  return guest.size() == 64 && std::ranges::all_of(guest, lower_hex) && valid_session(session);
}

auto node(std::string_view guest, std::string program) -> std::vector<std::string> {
  return {"exec", std::string(guest), "/usr/bin/env", "-i", "/usr/local/bin/node", "-e", std::move(program)};
}

} // namespace

auto prepare(std::filesystem::path const& socket, std::string_view guest, std::string_view expected_session,
             std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string> {
  if (!safe_identity(guest, expected_session)) {
    return std::unexpected("the Claude guest hook identity was refused");
  }
  auto args = node(guest, installer);
  args.push_back(std::string{directory_prefix} + std::string{expected_session});
  args.push_back(std::string{filesystem_checks} + producer);
  if (auto output = session_docker::command(socket, args, deadline, 1); !output || !output->empty()) {
    return std::unexpected("the private Claude hook directory could not be prepared");
  }
  return {};
}

auto settings(std::string_view expected_session) -> std::expected<std::string, std::string> {
  if (!valid_session(expected_session)) {
    return std::unexpected("the Claude hook session identity was refused");
  }
  auto result = std::string{R"({"hooks":{)"};
  for (std::string_view event : events) {
    if (event != events.front()) {
      result += ',';
    }
    result += std::format(R"("{}":[{{)", event);
    if (event == events.front()) {
      result += R"("matcher":"startup",)";
    }
    result += std::format(
        R"("hooks":[{{"type":"command","command":"/usr/bin/env -i /usr/local/bin/node {}{}/hook.cjs {} {}","timeout":2}}]}}])",
        directory_prefix, expected_session, expected_session, event);
  }
  result += "}}";
  return result;
}

auto decode_spool(std::string_view snapshot, std::string_view expected_session)
    -> std::expected<std::vector<session_claude_observer::event>, std::string> {
  if (!valid_session(expected_session) || snapshot.size() > spool_limit || (!snapshot.empty() && !snapshot.ends_with('\n'))) {
    return std::unexpected("the Claude hook spool was refused");
  }
  auto result = std::vector<session_claude_observer::event>{};
  while (!snapshot.empty()) {
    auto const newline = snapshot.find('\n');
    auto       record  = session_claude_observer::decode(snapshot.substr(0, newline), expected_session);
    if (!record) {
      return std::unexpected("the Claude hook spool contained an invalid lifecycle record");
    }
    result.push_back(std::move(*record));
    snapshot.remove_prefix(newline + 1);
  }
  return result;
}

auto collect(std::filesystem::path const& socket, std::string_view guest, std::string_view expected_session,
             std::chrono::steady_clock::time_point deadline)
    -> std::expected<std::vector<session_claude_observer::event>, std::string> {
  if (!safe_identity(guest, expected_session)) {
    return std::unexpected("the Claude guest hook identity was refused");
  }
  auto args = node(guest, std::string{filesystem_checks} + reader);
  args.push_back(std::string{directory_prefix} + std::string{expected_session});
  args.emplace_back(expected_session);
  auto snapshot = session_docker::command(socket, args, deadline, spool_limit);
  if (!snapshot) {
    return std::unexpected("the private Claude hook spool could not be verified");
  }
  return decode_spool(*snapshot, expected_session);
}

} // namespace centurion::capabilities::session_claude_hooks
