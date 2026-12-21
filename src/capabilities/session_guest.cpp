/// @file
/// @brief Returns an enum-only census of the guest fixture.
module centurion.capabilities.session_guest;

import std;
import centurion.capabilities.session_docker;
import centurion.capabilities.session_profile;

namespace centurion::capabilities::session_guest {
namespace {

using colours_fixture::count;
using colours_fixture::notes;

// The host controls this entire command. It emits only a fixed two-digit code. Every leaf is read
// with O_NOFOLLOW and a bounded buffer, and the guest's actual transcript/credential dirs are never inspected.
constexpr auto fixture_census = R"js(
const fs = require('node:fs');
const path = '/fixture';
const { O_RDONLY, O_NOFOLLOW, O_NONBLOCK } = fs.constants;
function match(name, values) {
  const file = path + '/' + name;
  const entry = fs.lstatSync(file);
  if (!entry.isFile() || entry.nlink !== 1 || entry.size > 9) throw 1;
  const fd = fs.openSync(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  try {
    const opened = fs.fstatSync(fd);
    if (!opened.isFile() || opened.nlink !== 1 || opened.ino !== entry.ino || opened.dev !== entry.dev) throw 1;
    const bytes = Buffer.alloc(10);
    const size = fs.readSync(fd, bytes, 0, bytes.length, 0);
    if (size !== entry.size) throw 1;
    const code = values.findIndex(value => Buffer.from(value).equals(bytes.subarray(0, size)));
    if (code < 0) throw 1;
    return code + 1;
  } finally {
    fs.closeSync(fd);
  }
}
try {
  if (!fs.lstatSync(path).isDirectory()) throw 1;
  const names = fs.readdirSync(path);
  const [notesFile, countFile] = process.argv.slice(1);
  if (!names.every(name => name === notesFile || name === countFile)) throw 1;
  const notes = names.includes(notesFile) ? match(notesFile, ['', 'red\n', 'red\nblue\n', 'green\n']) : 0;
  const count = names.includes(countFile) ? match(countFile, ['2\n']) : 0;
  process.stdout.write(String(notes) + String(count) + '\n');
} catch {
  process.exitCode = 1;
}
)js";

} // namespace

auto decode_checkpoint(std::string_view code) -> std::optional<checkpoint> {
  constexpr auto states = std::array{notes::absent, notes::empty, notes::red, notes::red_blue, notes::green};
  if (code.size() != 3 || code[0] < '0' || code[0] > '4' || (code[1] != '0' && code[1] != '1') || code[2] != '\n') {
    return std::nullopt;
  }
  return checkpoint{.notes_ = states[static_cast<std::size_t>(code[0] - '0')],
                    .count_ = code[1] == '0' ? count::absent : count::written};
}

auto inspect_fixture(std::filesystem::path const& socket, std::string_view guest, std::chrono::steady_clock::time_point deadline,
                     session_profile::fixture_revision revision) -> std::expected<checkpoint, std::string> {
  auto args = std::vector<std::string>{"exec",
                                       std::string(guest),
                                       "/usr/bin/env",
                                       "-i",
                                       "/usr/local/bin/node",
                                       "-e",
                                       fixture_census,
                                       std::string{session_profile::output_name("T-001", revision).value()},
                                       std::string{session_profile::output_name("T-003", revision).value()}};
  auto seen = session_docker::command(socket, args, deadline, 32);
  if (auto valid = seen ? decode_checkpoint(*seen) : std::nullopt) {
    return *valid;
  }
  return std::unexpected("guest fixture did not match a Colours checkpoint");
}

} // namespace centurion::capabilities::session_guest
