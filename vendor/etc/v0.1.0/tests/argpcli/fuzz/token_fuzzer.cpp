// libFuzzer harness for the Milestone-2 runtime token parser (etc.argpcli).
//
// Adapted from tests/argpcli/fuzz/token_fuzzer.cpp (originally argpcli origin).
// The fuzzer lives under ETC_ENABLE_FUZZERS (OFF by default) and is not run
// in the normal ctest loop; build with -DETC_ENABLE_FUZZERS=ON and link with
// -fsanitize=fuzzer,address,undefined to produce the executable.
//
// Input mapping: libFuzzer hands us an arbitrary byte buffer. We split on NUL
// bytes into argv-style tokens (each maximal run of non-NUL bytes is one token),
// wrap them as borrowed_arguments — the tokens borrow directly into the fuzzer
// buffer, which is valid for the duration of the call — and run
// etc::argpcli::parse<fuzz_tree> against a fixed representative command tree.
// Every result accessor is touched so ASan and UBSan observe any out-of-bounds
// read or undefined operation. The parser allocates nothing and throws nothing,
// so a heap error or trap here is a genuine defect, not harness noise.
//
// The representative tree mirrors tests/argpcli/test_parser_robustness.cpp so
// the fuzzer and the deterministic seed-replay case stress the same surface.

import std;
import etc.argpcli;

namespace {

constexpr auto fuzz_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Parser-robustness fuzz tree",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--config",
                           .short_name_ = 'c',
                           .value_ = etc::argpcli::value_kind::text,
                           .action_ = etc::argpcli::option_action::set})),
    .cmds_ = etc::argpcli::cmds(
        etc::argpcli::cmd({
            .name_ = "copy",
            .summary_ = "Copy files",
            .aliases_ = etc::argpcli::command_aliases("cp"),
            .options_ = etc::argpcli::options(
                etc::argpcli::opt({.long_name_ = "--force",
                                   .short_name_ = 'f',
                                   .value_ = etc::argpcli::value_kind::boolean,
                                   .action_ = etc::argpcli::option_action::set_true}),
                etc::argpcli::opt({.long_name_ = "--output",
                                   .short_name_ = 'o',
                                   .value_ = etc::argpcli::value_kind::text,
                                   .action_ = etc::argpcli::option_action::set}),
                etc::argpcli::opt({.long_name_ = "--include",
                                   .short_name_ = 'I',
                                   .value_ = etc::argpcli::value_kind::text,
                                   .action_ = etc::argpcli::option_action::append})),
            .positionals_ = etc::argpcli::positionals(
                etc::argpcli::pos({.name_ = "source",
                                   .value_ = etc::argpcli::value_kind::text,
                                   .required_ = false}),
                etc::argpcli::pos({.name_ = "dest",
                                   .value_ = etc::argpcli::value_kind::text,
                                   .required_ = false}),
                etc::argpcli::pos({.name_ = "extra",
                                   .value_ = etc::argpcli::value_kind::text,
                                   .required_ = false,
                                   .maximum_count_ = 3})),
        }),
        etc::argpcli::cmd({
            .name_ = "ping",
            .summary_ = "Argument-less leaf command",
        })),
});

// A sink the optimizer cannot elide, so every touched accessor is a real read.
volatile std::size_t fuzz_sink = 0;

} // namespace

extern "C" auto LLVMFuzzerTestOneInput(std::uint8_t const* data,
                                       std::size_t size) -> int {
  std::string_view const blob{reinterpret_cast<char const*>(data), size};

  // Split on NUL into argv-style tokens borrowing into the fuzzer buffer.
  std::vector<std::string_view> tokens;
  std::size_t start = 0;
  for (std::size_t index = 0; index <= blob.size(); ++index) {
    if (index == blob.size() || blob[index] == '\0') {
      if (index > start) {
        tokens.emplace_back(blob.substr(start, index - start));
      }
      start = index + 1;
    }
  }

  auto const arguments =
      etc::argpcli::borrowed_arguments::from_arguments(tokens);
  etc::argpcli::argument_cursor cursor{arguments};
  auto const state = etc::argpcli::parse<fuzz_tree>(cursor);

  // Force materialization of every result surface so the sanitizers inspect
  // the full walk, not just the parse that produced it.
  std::size_t sink = state.command_index();
  sink += state.path().size();
  sink += state.options().size();
  sink += state.positionals().size();
  sink += static_cast<std::size_t>(state.failed());
  sink += static_cast<std::size_t>(state.terminated());
  sink += static_cast<std::size_t>(state.error().category());
  for (std::size_t index = 0; index < state.options().size(); ++index) {
    sink += state.options()[index].value().size();
  }
  for (std::size_t index = 0; index < state.positionals().size(); ++index) {
    sink += state.positionals()[index].value().size();
  }
  fuzz_sink = sink;
  return 0;
}
