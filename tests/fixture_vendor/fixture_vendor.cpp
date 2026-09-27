// A stand-in for a vendor agent CLI, speaking either Claude's `stream-json`
// or Codex's `exec --json` line protocol with a scripted behaviour (plan 1045
// task 6595). Provider-activity tests run it where a real `claude` or `codex`
// would run, so they need no network, no credentials and no model.
//
// The succeed and blocked-auth streams are checked against real captures in
// tests/provider/captures (claude 2.1.282, codex-cli 0.157.0): the fixture
// tests require the same sequence of event kinds. Other behaviours are
// shaped by analogy and marked where they are not captured.
//
// Selection, in order of precedence:
//   shape      `--shape claude|codex`, else `codex` when argv[1] is `exec`
//              (the Codex builder's first token), else `claude`.
//   behaviour  `--behaviour <name>`, else a brief of the form
//              `fixture:<name>[ ...]`, else `succeed`. Reading it from the
//              brief lets a test drive the fixture through an adapter's real
//              argv builder, where the brief is the only free-form input.
//
// `--version` prints the fixture's version and exits, for the readiness
// probe. Unknown flags are accepted and ignored, as the real CLIs' flags are
// the adapters' concern rather than the fixture's.

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

import std;

extern char** environ;

namespace {

constexpr std::string_view fixture_version = "fixture-vendor 1.4.2";
constexpr std::string_view session_id      = "fixture-session-0001";
constexpr std::string_view thread_id       = "fixture-thread-0001";
constexpr std::string_view reply_text      = "fixture reply";

enum class shape : std::uint8_t { claude, codex };

struct invocation {
  shape                      shape_ = shape::claude;
  std::string                behaviour_;
  std::optional<std::string> model_;
  std::size_t                partial_bytes_ = 4U << 20U;
  bool                       version_       = false;
};

/// Flags whose next token is a value, so that value is never read as the brief.
constexpr std::array value_flags{std::string_view{"--model"},         std::string_view{"--agent"},
                                 std::string_view{"--output-format"}, std::string_view{"--permission-mode"},
                                 std::string_view{"--sandbox"},       std::string_view{"--shape"},
                                 std::string_view{"--behaviour"},     std::string_view{"--partial-bytes"}};

auto parse(int argc, char** argv) -> invocation {
  invocation                 parsed;
  std::optional<std::string> explicit_shape;
  std::optional<std::string> brief;
  const std::span            arguments(argv + 1, static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const std::string_view argument = arguments[index];
    if (argument == "--version") {
      parsed.version_ = true;
      continue;
    }
    if (std::ranges::find(value_flags, argument) != value_flags.end()) {
      if (index + 1 >= arguments.size()) {
        break;
      }
      const std::string value = arguments[++index];
      if (argument == "--shape") {
        explicit_shape = value;
      } else if (argument == "--behaviour") {
        parsed.behaviour_ = value;
      } else if (argument == "--model") {
        parsed.model_ = value;
      } else if (argument == "--partial-bytes") {
        parsed.partial_bytes_ = static_cast<std::size_t>(std::strtoull(value.c_str(), nullptr, 10));
      }
      continue;
    }
    if (argument.starts_with("-")) {
      continue;
    }
    brief = std::string(argument);
  }

  if (explicit_shape) {
    parsed.shape_ = *explicit_shape == "codex" ? shape::codex : shape::claude;
  } else if (!arguments.empty() && std::string_view(arguments[0]) == "exec") {
    parsed.shape_ = shape::codex;
  }
  if (parsed.behaviour_.empty() && brief && brief->starts_with("fixture:")) {
    const auto name   = std::string_view(*brief).substr(std::string_view("fixture:").size());
    parsed.behaviour_ = std::string(name.substr(0, name.find(' ')));
  }
  if (parsed.behaviour_.empty()) {
    parsed.behaviour_ = "succeed";
  }
  return parsed;
}

/// JSON string escaping for the characters a fixture line can contain.
auto json_string(std::string_view text) -> std::string {
  std::string out = "\"";
  for (const char character : text) {
    switch (character) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        out += character;
      }
    }
  }
  out += '"';
  return out;
}

/// One stream line, flushed at once: a reader streams the transcript as bytes
/// arrive, and a fixture that buffered would hide ordering from it.
auto emit(std::string_view line) -> void {
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

auto model_or_default(const invocation& call) -> std::string {
  return call.model_.value_or("fixture-model");
}

// ---- Claude `stream-json` ---------------------------------------------------

auto claude_init(const invocation& call) -> void {
  emit(std::format(R"({{"type":"system","subtype":"init","session_id":{},"model":{},"tools":[]}})", json_string(session_id),
                   json_string(model_or_default(call))));
}

auto claude_assistant(std::string_view text) -> void {
  emit(std::format(
      R"({{"type":"assistant","message":{{"role":"assistant","content":[{{"type":"text","text":{}}}]}},"session_id":{}}})",
      json_string(text), json_string(session_id)));
}

auto claude_rate_limit(std::string_view status) -> void {
  emit(std::format(R"({{"type":"rate_limit_event","rate_limit_info":{{"status":{}}},"session_id":{}}})", json_string(status),
                   json_string(session_id)));
}

auto claude_success(std::string_view text) -> void {
  emit(std::format(
      R"({{"type":"result","subtype":"success","is_error":false,"api_error_status":null,"result":{},"session_id":{},"usage":{{"input_tokens":12,"output_tokens":7}},"total_cost_usd":0.0001}})",
      json_string(text), json_string(session_id)));
}

auto claude_error(int status, std::string_view text) -> void {
  emit(std::format(R"({{"type":"result","subtype":"success","is_error":true,"api_error_status":{},"result":{},"session_id":{}}})",
                   status, json_string(text), json_string(session_id)));
}

/// Claude 2.1.282 retries an authentication or rate-limit failure up to ten
/// times with backoff before its terminal result, announcing each retry.
/// The fixture sends two, without the real delays.
auto claude_retries(int status, std::string_view error) -> void {
  for (int attempt = 1; attempt <= 2; ++attempt) {
    emit(std::format(
        R"({{"type":"system","subtype":"api_retry","attempt":{},"max_retries":10,"retry_delay_ms":1,"error_status":{},"error":{},"session_id":{}}})",
        attempt, status, json_string(error), json_string(session_id)));
  }
}

// ---- Codex `exec --json` ----------------------------------------------------

auto codex_start() -> void {
  emit(std::format(R"({{"type":"thread.started","thread_id":{}}})", json_string(thread_id)));
  emit(R"({"type":"turn.started"})");
}

auto codex_message(std::string_view text) -> void {
  emit(
      std::format(R"({{"type":"item.completed","item":{{"id":"item_0","type":"agent_message","text":{}}}}})", json_string(text)));
}

auto codex_completed() -> void {
  emit(R"({"type":"turn.completed","usage":{"input_tokens":12,"cached_input_tokens":0,"output_tokens":7}})");
}

auto codex_failed(std::string_view message) -> void {
  emit(std::format(R"({{"type":"error","message":{}}})", json_string(message)));
  emit(std::format(R"({{"type":"turn.failed","error":{{"message":{}}}}})", json_string(message)));
}

/// Codex 0.157.0 reconnects on the same failure, announcing each attempt as
/// an `error` event, before the final `error` and `turn.failed`.
auto codex_reconnects(std::string_view message) -> void {
  for (int attempt = 1; attempt <= 2; ++attempt) {
    emit(std::format(R"({{"type":"error","message":{}}})",
                     json_string(std::format("Reconnecting... {}/5 ({})", attempt, message))));
  }
}

// ---- Shape-neutral building blocks ------------------------------------------

auto start(const invocation& call) -> void {
  if (call.shape_ == shape::claude) {
    claude_init(call);
  } else {
    codex_start();
  }
}

auto message(const invocation& call, std::string_view text) -> void {
  if (call.shape_ == shape::claude) {
    claude_assistant(text);
  } else {
    codex_message(text);
  }
}

/// The terminal object each shape's parser treats as proof of completion.
auto finish(const invocation& call, std::string_view text) -> void {
  if (call.shape_ == shape::claude) {
    claude_success(text);
  } else {
    codex_completed();
  }
}

[[noreturn]] auto hang_forever() -> void {
  for (;;) {
    ::pause();
  }
}

/// A helper in the fixture's process group, so a test can see the whole group ended.
auto spawn_helper(bool forever) -> pid_t {
  const auto pid = ::fork();
  if (pid == 0) {
    if (forever) {
      hang_forever();
    }
    ::sleep(1);
    ::_exit(0);
  }
  return pid;
}

auto environment_json() -> std::string {
  std::map<std::string, std::string> variables;
  for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    const std::string_view assignment(*entry);
    const auto             separator = assignment.find('=');
    if (separator == std::string_view::npos) {
      continue;
    }
    variables.emplace(std::string(assignment.substr(0, separator)), std::string(assignment.substr(separator + 1)));
  }
  std::string out = "{";
  for (const auto& [name, value] : variables) {
    if (out.size() > 1) {
      out += ',';
    }
    out += json_string(name) + ":" + json_string(value);
  }
  out += '}';
  return out;
}

// ---- Behaviours --------------------------------------------------------------

auto succeed(const invocation& call) -> int {
  start(call);
  message(call, reply_text);
  if (call.shape_ == shape::claude) {
    // The routine telemetry every real Claude run carries. It must not read as
    // blocked, so the fixture always sends it on success (tech spec D8).
    claude_rate_limit("allowed");
  }
  finish(call, reply_text);
  return 0;
}

auto blocked(const invocation& call, int status) -> int {
  start(call);
  // Authentication follows the recorded captures in tests/provider/captures.
  // Rate limiting is shaped by analogy and has NOT been captured.
  if (call.shape_ == shape::claude) {
    if (status == 429) {
      claude_rate_limit("rejected");
      claude_retries(429, "rate_limit");
      claude_error(429, "API Error: 429 rate limit exceeded");
    } else {
      claude_retries(401, "authentication_failed");
      claude_error(401, "Failed to authenticate. API Error: 401 API key is invalid.");
    }
  } else if (status == 429) {
    codex_reconnects("unexpected status 429 Too Many Requests");
    codex_failed("exceeded retry limit, last status: 429 Too Many Requests");
  } else {
    codex_reconnects("unexpected status 401 Unauthorized: Incorrect API key provided");
    codex_failed("unexpected status 401 Unauthorized: Incorrect API key provided");
  }
  return 1;
}

auto partial(const invocation& call) -> int {
  // Two-byte characters, so a byte ceiling can land inside one and a correct
  // truncation must back off to the character boundary.
  start(call);
  const std::string chunk = [] {
    std::string text;
    for (int index = 0; index < 32768; ++index) {
      text += "\xc3\xa9";
    }
    return text;
  }();
  std::size_t written = 0;
  while (written < call.partial_bytes_) {
    message(call, chunk);
    written += chunk.size();
  }
  finish(call, reply_text);
  return 0;
}

auto invalid_utf8(const invocation& call) -> int {
  start(call);
  // A lone continuation byte and a truncated sequence, raw on the wire rather
  // than escaped, which is what a misbehaving CLI would actually write.
  message(call, "before \x80 middle \xe2\x82 after");
  finish(call, reply_text);
  return 0;
}

auto spawn_children(const invocation& call) -> int {
  constexpr int helpers = 8;
  start(call);
  int spawned = 0;
  for (; spawned < helpers; ++spawned) {
    if (spawn_helper(false) < 0) {
      break;
    }
  }
  while (::wait(nullptr) > 0) {
  }
  if (spawned < helpers) {
    const auto text = std::format("fork failed after {} of {} helpers", spawned, helpers);
    if (call.shape_ == shape::claude) {
      emit(std::format(R"({{"type":"result","subtype":"error_during_execution","is_error":true,"result":{},"session_id":{}}})",
                       json_string(text), json_string(session_id)));
    } else {
      codex_failed(text);
    }
    return 1;
  }
  const auto text = std::format("spawned {} helpers", helpers);
  message(call, text);
  finish(call, text);
  return 0;
}

} // namespace

auto main(int argc, char** argv) -> int {
  const auto call = parse(argc, argv);
  if (call.version_) {
    emit(fixture_version);
    return 0;
  }

  const std::string_view behaviour = call.behaviour_;
  if (behaviour == "succeed") {
    return succeed(call);
  }
  if (behaviour == "write-file") {
    // An agent that edits its workspace: writes one file in its working
    // directory (the registered workspace root), then answers. Task 6603's
    // consumer reads the file back through filesystem.workspace.read.
    std::ofstream("fixture-output.txt") << "written by the fixture vendor\n";
    return succeed(call);
  }
  if (behaviour == "succeed-then-chatter") {
    // Answers first, then keeps writing: the answer is inside any ceiling that
    // holds the first few lines, even though the transcript overflows later.
    succeed(call);
    const std::string filler(1024, 'x');
    for (int line = 0; line < 512; ++line) {
      message(call, filler);
    }
    return 0;
  }
  if (behaviour == "succeed-then-hang") {
    succeed(call);
    hang_forever();
  }
  if (behaviour == "hang") {
    start(call);
    // The helper's pid goes in the working directory, not the stream, so the
    // stream stays exactly the vendor's shape and a test can still check that
    // the helper did not outlive the attempt.
    if (const auto helper = spawn_helper(true); helper > 0) {
      std::ofstream("fixture-helper.pid") << helper << '\n';
    }
    hang_forever();
  }
  if (behaviour == "crash") {
    start(call);
    std::abort();
  }
  if (behaviour == "exit-zero-no-result") {
    start(call);
    message(call, reply_text);
    return 0;
  }
  if (behaviour == "partial") {
    return partial(call);
  }
  if (behaviour == "invalid-utf8") {
    return invalid_utf8(call);
  }
  if (behaviour == "blocked-auth") {
    return blocked(call, 401);
  }
  if (behaviour == "blocked-rate") {
    return blocked(call, 429);
  }
  if (behaviour == "vendor-error") {
    // An error that is not a refusal: no HTTP status, no rate-limit wording.
    start(call);
    if (call.shape_ == shape::claude) {
      emit(std::format(
          R"({{"type":"result","subtype":"error_during_execution","is_error":true,"result":"tool crashed","session_id":{}}})",
          json_string(session_id)));
    } else {
      codex_failed("tool crashed");
    }
    return 1;
  }
  if (behaviour == "blocked-auth-slow") {
    // The real pacing: one retry announcement, then a long backoff (recorded
    // Claude spends ~3 minutes before its terminal result). A caller that
    // acts on the first announcement ends this in well under the sleep.
    start(call);
    if (call.shape_ == shape::claude) {
      claude_retries(401, "authentication_failed");
    } else {
      codex_reconnects("unexpected status 401 Unauthorized: Incorrect API key provided");
    }
    ::sleep(60);
    return blocked(call, 401);
  }
  if (behaviour == "echo-env") {
    start(call);
    const auto environment = environment_json();
    // On stderr too, so a test can see what reaches both captured streams.
    std::fprintf(stderr, "%s\n", environment.c_str());
    message(call, environment);
    finish(call, environment);
    return 0;
  }
  if (behaviour == "echo-masked") {
    // What codex 0.157.0 does with a rejected key (tests/provider/captures):
    // it echoes the first 8 and last 4 characters around asterisks.
    start(call);
    const char* token  = std::getenv("FIXTURE_VENDOR_TOKEN");
    const auto  value  = std::string(token == nullptr ? "" : token);
    const auto  masked = value.size() >= 12U ? value.substr(0, 8) + "***" + value.substr(value.size() - 4) : std::string{};
    message(call, std::format("using key {}", masked));
    finish(call, std::format("answered with key {}", masked));
    return 0;
  }
  if (behaviour == "spawn-children") {
    return spawn_children(call);
  }
  std::fprintf(stderr, "fixture-vendor: unknown behaviour '%s'\n", call.behaviour_.c_str());
  return 64;
}
