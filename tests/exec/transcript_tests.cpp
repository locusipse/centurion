// @file transcript_tests.cpp
// @brief Streaming a command's stdout into runtime-owned staging (task 6588).
//
// The staged file is what an operator reads when they need to know what a
// command actually said, so these cases check the FILE — its bytes, its size,
// its digest — rather than the struct describing it. A record that disagreed
// with the file on disk would be worse than no record.

#include <catch2/catch_test_macros.hpp>
#include <unistd.h>

import centurion.crypto;
import centurion.exec;
import std;

namespace {

using centurion::exec::command_request;
using centurion::exec::run;
using centurion::exec::stream_encoding;
using centurion::exec::transcript_staging;

class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-transcript-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
    std::filesystem::create_directories(_root / "staging");
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
  [[nodiscard]] auto staging() const -> std::filesystem::path {
    return _root / "staging";
  }

  [[nodiscard]] auto script(std::string_view name, std::string_view body) const -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file) << "#!/bin/sh\n" << body;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    return file;
  }
};

auto request_in(const scratch_directory& scratch, std::filesystem::path executable, std::string_view key) -> command_request {
  return command_request{
      .executable_        = std::move(executable),
      .arguments_         = {},
      .working_directory_ = scratch.path(),
      .environment_       = {},
      .deadline_          = std::chrono::seconds{20},
      .termination_grace_ = std::chrono::milliseconds{250},
      .output_limit_      = 1U << 16U,
      .limits_            = {},
      .transcript_        = transcript_staging{.directory_ = scratch.staging(), .object_key_ = std::string(key)},
      .scratch_           = std::nullopt,
  };
}

auto file_contents(const std::filesystem::path& path) -> std::string {
  std::ifstream      in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

} // namespace

TEST_CASE("the staged file holds exactly what the command wrote", "[exec][transcript][6588]") {
  const scratch_directory scratch("basic");
  const auto              talker = scratch.script("talk.sh", "echo first\necho second\n");

  auto outcome = run(request_in(scratch, talker, "run-1.log"));
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());

  const auto& staged = *outcome->transcript_;
  REQUIRE(std::filesystem::exists(staged.path_));
  CHECK(staged.object_key_ == "run-1.log");

  // The file, not the struct's opinion of it.
  const auto on_disk = file_contents(staged.path_);
  CHECK(on_disk == "first\nsecond\n");
  CHECK(on_disk == outcome->standard_output_);
  CHECK(staged.bytes_ == on_disk.size());

  SECTION("and the digest covers exactly those bytes") {
    CHECK(staged.digest_ == centurion::crypto::sha256_hex(on_disk));
    CHECK(staged.digest_.size() == 64U);
  }

  SECTION("a clean transcript is neither truncated nor partial") {
    CHECK_FALSE(staged.truncated_);
    CHECK_FALSE(staged.partial_);
    CHECK(staged.encoding_ == stream_encoding::utf8);
  }
}

TEST_CASE("a transcript is staged while the command runs, not written at the end", "[exec][transcript][6588]") {
  // This is the whole reason to stream. If the supervisor died mid-run, a
  // transcript written only at the end would leave nothing behind; a streamed
  // one leaves what the command had said so far.
  const scratch_directory scratch("streaming");
  const auto              staged_path = scratch.staging() / "live.log";
  // Prints, flushes, then stays alive well past the point we look at the file.
  const auto slow = scratch.script("slow.sh", "echo early\nsleep 3\necho late\n");

  auto request      = request_in(scratch, slow, "live.log");
  request.deadline_ = std::chrono::seconds{20};

  // Watch the file from another thread while the command is still running.
  std::atomic<bool> observed_early{false};
  std::atomic<bool> finished{false};
  std::thread       watcher([&] {
    for (int attempt = 0; attempt < 100 && !finished.load(); ++attempt) {
      if (std::filesystem::exists(staged_path) && file_contents(staged_path).contains("early")) {
        observed_early.store(true);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
  });

  auto outcome = run(request);
  finished.store(true);
  watcher.join();

  REQUIRE(outcome.has_value());
  CHECK(observed_early.load());
  CHECK(file_contents(staged_path) == "early\nlate\n");
}

TEST_CASE("a ceiling truncates the transcript at a character boundary", "[exec][transcript][6588]") {
  // The staged file must never contain a split character: the ceiling would
  // otherwise manufacture invalid UTF-8 the command never wrote, and the
  // encoding marker would then report our own damage.
  const scratch_directory scratch("ceiling");
  // Literal bytes, not `\u` escapes — /bin/sh does not expand those, and a
  // fixture written that way emits ASCII and tests nothing.
  const auto wide = scratch.script("wide.sh", "i=0\nwhile [ $i -lt 200 ]; do printf '日本語'; i=$((i+1)); done\n");

  auto request          = request_in(scratch, wide, "wide.log");
  request.output_limit_ = 10U; // lands mid-character for 3-byte characters

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());
  const auto& staged = *outcome->transcript_;

  const auto on_disk = file_contents(staged.path_);
  CHECK(on_disk.size() <= 10U);
  CHECK(on_disk == outcome->standard_output_);
  CHECK(staged.bytes_ == on_disk.size());
  CHECK(staged.truncated_);
  // Cut on a boundary, so the transcript is still faithful rather than
  // repaired: 9 bytes is three whole characters.
  CHECK(on_disk.size() == 9U);
  CHECK(staged.encoding_ == stream_encoding::utf8);
  CHECK(staged.digest_ == centurion::crypto::sha256_hex(on_disk));

  SECTION("truncated is not partial") {
    // The ceiling doing its job is not a staging failure, and conflating them
    // would make `partial_` fire on every long transcript until nobody
    // believed it.
    CHECK_FALSE(staged.partial_);
  }
}

TEST_CASE("an unreadable transcript is marked, and the command still runs", "[exec][transcript][6588]") {
  // Refusing to run a command because its transcript file could not be opened
  // would trade a recorded effect for no effect at all. The caller asked for
  // the command, not for the file.
  const scratch_directory scratch("unopenable");
  const auto              talker = scratch.script("talk.sh", "echo ran\n");

  auto request = request_in(scratch, talker, "missing-dir/run.log");
  // A directory component that does not exist: the open fails.
  request.transcript_->directory_ = scratch.staging() / "absent";

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  // The command ran regardless.
  CHECK(outcome->standard_output_ == "ran\n");
  REQUIRE(outcome->transcript_.has_value());
  // And the failure is stated rather than hidden.
  CHECK(outcome->transcript_->partial_);
}

TEST_CASE("a stale file left at the key does not pass for this run's transcript", "[exec][transcript][6588]") {
  // The size check alone cannot catch this: if staging fails to open but a
  // file of exactly the right length is already sitting at the key — a reused
  // key, a previous run — then size and digest agree while the CONTENT belongs
  // to something else entirely. A reader would be handed the wrong transcript
  // with nothing marking it.
  if (::geteuid() == 0) {
    SUCCEED("running as root: the permission this case depends on is not enforced");
    return;
  }

  const scratch_directory scratch("stale");
  const auto              talker = scratch.script("talk.sh", "echo ran\n");
  const auto              key    = std::string{"stale.log"};
  static_assert(std::string_view{"ran\n"}.size() == 4U, "the stale file below must match this length");
  const auto path = scratch.staging() / key;

  // Same length as this command's output, different content, and unwritable so
  // the open fails.
  {
    std::ofstream seed(path, std::ios::binary | std::ios::trunc);
    // EXACTLY the length of this command's output ("ran\n"), so the size
    // check cannot distinguish it and the open failure is the only signal.
    seed << "XXXX";
  }
  std::filesystem::permissions(path, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace);

  auto outcome = run(request_in(scratch, talker, key));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());

  // The stale content is still there and the sizes happen to agree, so nothing
  // but the open failure distinguishes this from a good transcript.
  CHECK(file_contents(path) == "XXXX");
  CHECK(outcome->transcript_->partial_);

  std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
}

TEST_CASE("invalid output is staged as the command wrote it and marked lossy", "[exec][transcript][6588]") {
  // The staged transcript is a record of what the command emitted, so the
  // BYTES are kept verbatim; the marker describes them. Repairing the file
  // would destroy the evidence it exists to hold.
  const scratch_directory scratch("lossy");
  const auto              binary = scratch.script("binary.sh", "printf 'ok\\377\\376bad'\n");

  auto outcome = run(request_in(scratch, binary, "binary.log"));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());
  const auto& staged = *outcome->transcript_;

  const auto on_disk = file_contents(staged.path_);
  // Verbatim: the invalid bytes are still there.
  CHECK(on_disk == outcome->standard_output_);
  CHECK(on_disk.contains('\xff'));
  // And the marker says a reader must not assume UTF-8.
  CHECK(staged.encoding_ == stream_encoding::lossy_utf8);
  CHECK(staged.digest_ == centurion::crypto::sha256_hex(on_disk));
}

TEST_CASE("no staging is requested, no file appears", "[exec][transcript][6588]") {
  const scratch_directory scratch("none");
  const auto              talker = scratch.script("talk.sh", "echo quiet\n");

  auto request        = request_in(scratch, talker, "unused.log");
  request.transcript_ = std::nullopt;

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK_FALSE(outcome->transcript_.has_value());
  CHECK(std::filesystem::is_empty(scratch.staging()));
  // Capture still works; staging is an addition, not a replacement.
  CHECK(outcome->standard_output_ == "quiet\n");
}

TEST_CASE("a transcript of a command that was killed is retained", "[exec][transcript][6588]") {
  // A partial transcript of a command that really ran is evidence, and it is
  // most wanted precisely when the command had to be stopped.
  const scratch_directory scratch("killed");
  const auto              chatty = scratch.script("chatty.sh", "echo before-the-end\nsleep 30\n");

  auto request      = request_in(scratch, chatty, "killed.log");
  request.deadline_ = std::chrono::milliseconds{800};

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());

  const auto on_disk = file_contents(outcome->transcript_->path_);
  CHECK(on_disk.contains("before-the-end"));
  CHECK(outcome->transcript_->digest_ == centurion::crypto::sha256_hex(on_disk));
}

TEST_CASE("a redaction hook rewrites stdout before it is kept, staged or digested", "[exec][transcript][redaction][6591]") {
  // Decision 1152: the staged transcript must never hold what the caller
  // redacts, and its digest describes the bytes on disk. The secret here is
  // written in two pieces a quarter-second apart, so it arrives in two
  // reads; the hook holds back an unterminated line and releases it on the
  // next call or at end of stream.
  const scratch_directory scratch("redaction");
  const auto              talker =
      scratch.script("talk.sh", "printf 'key=hunt'\nsleep 0.25\nprintf 'er2\\nplain\\n'\nprintf 'tail-hunter2'\n");

  std::string                      raw_seen;
  std::string                      pending;
  std::size_t                      final_calls = 0;
  centurion::exec::launch_observer observer;
  observer.on_output = [&raw_seen](std::string_view chunk) {
    raw_seen += chunk;
    return true;
  };
  observer.redact_output = [&pending, &final_calls](std::string_view chunk, bool final) {
    pending += chunk;
    const auto newline = pending.rfind('\n');
    const auto cut     = final ? pending.size() : newline == std::string::npos ? 0U : newline + 1U;
    auto       out     = pending.substr(0, cut);
    pending.erase(0, cut);
    for (auto at = out.find("hunter2"); at != std::string::npos; at = out.find("hunter2"))
      out.replace(at, 7, "[redacted]");
    final_calls += final ? 1U : 0U;
    return out;
  };
  auto outcome = run(request_in(scratch, talker, "redacted.log"), observer);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->transcript_.has_value());

  const auto expected = std::string("key=[redacted]\nplain\ntail-[redacted]");
  CHECK(outcome->standard_output_ == expected);
  CHECK(file_contents(outcome->transcript_->path_) == expected);
  CHECK(outcome->transcript_->digest_ == centurion::crypto::sha256_hex(expected));
  CHECK(outcome->transcript_->bytes_ == expected.size());
  CHECK_FALSE(outcome->transcript_->partial_);
  // The observer still saw the raw stream: classification is unchanged.
  CHECK(raw_seen.contains("hunter2"));
  // End of stream released the held-back tail exactly once.
  CHECK(final_calls == 1U);
}
