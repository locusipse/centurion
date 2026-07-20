// libFuzzer harness for the runtime token parser (etc.argpcli).
//
// Built under ETC_ENABLE_FUZZERS, which the `asan` preset turns on, and run as
// a bounded, deterministic ctest gate (`argpcli_fuzz_token`) alongside the
// ordinary suite. Longer exploratory runs are the same binary with a bigger
// `-runs=` or `-max_total_time=` and no fixed seed.
//
// Input mapping: libFuzzer hands us an arbitrary byte buffer. We split on NUL
// bytes into argv-style tokens (each maximal run of non-NUL bytes is one token),
// wrap them as borrowed_arguments — the tokens borrow directly into the fuzzer
// buffer, which is valid for the duration of the call — and run
// etc::argpcli::parse<fuzz_tree> against a fixed representative command tree.
// `fuzz/argpcli.dict` teaches the mutator the NUL separator and the tree's own
// spellings, so a bounded run assembles real command lines instead of needing to
// rediscover them byte by byte.
//
// Every result accessor is touched, and the typed layer (option actions with
// conversion, delimiter splitting, and range checks) runs over the parsed
// occurrences, so ASan and UBSan observe any out-of-bounds read or undefined
// operation across the whole pipeline rather than just the walk. The parser
// allocates nothing and throws nothing, so a heap error or trap here is a
// genuine defect, not harness noise.
//
// The tree deliberately spans the shapes whose interactions are hardest to
// cover exhaustively by hand: inherited and local options, a generated `--no-`
// negation at both levels, an append option with a value delimiter, a
// range-constrained integer, a closed choice set, required and variadic
// positionals, a subcommand that takes arguments, and an argument-less leaf. It
// mirrors tests/argpcli/test_parser_robustness.cpp so the fuzzer and the
// deterministic seed-replay case stress the same surface.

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
                           .action_ = etc::argpcli::option_action::set}),
        etc::argpcli::opt({.long_name_ = "--color",
                           .value_ = etc::argpcli::value_kind::boolean,
                           .action_ = etc::argpcli::option_action::set,
                           .negatable_ = true})),
    .cmds_ = etc::argpcli::cmds(
        etc::argpcli::cmd({
            .name_ = "copy",
            .summary_ = "Copy files",
            .aliases_ = etc::argpcli::command_aliases("cp"),
            .options_ = etc::argpcli::options(
                etc::argpcli::opt({.long_name_ = "--force",
                                   .short_name_ = 'f',
                                   .value_ = etc::argpcli::value_kind::boolean,
                                   .action_ = etc::argpcli::option_action::set_true,
                                   .negatable_ = true}),
                etc::argpcli::opt({.long_name_ = "--output",
                                   .short_name_ = 'o',
                                   .value_ = etc::argpcli::value_kind::text,
                                   .action_ = etc::argpcli::option_action::set}),
                etc::argpcli::opt({.long_name_ = "--include",
                                   .short_name_ = 'I',
                                   .value_ = etc::argpcli::value_kind::text,
                                   .action_ = etc::argpcli::option_action::append,
                                   .value_delimiter_ = ','}),
                etc::argpcli::opt({.long_name_ = "--jobs",
                                   .short_name_ = 'j',
                                   .value_ = etc::argpcli::value_kind::signed_integer,
                                   .action_ = etc::argpcli::option_action::set,
                                   .minimum_ = 1,
                                   .maximum_ = 64}),
                etc::argpcli::opt({.long_name_ = "--mode",
                                   .value_ = etc::argpcli::value_kind::choice,
                                   .action_ = etc::argpcli::option_action::set,
                                   .completion_ = etc::argpcli::choice_completion("json", "text")}),
                etc::argpcli::opt({.long_name_ = "--verbose",
                                   .short_name_ = 'v',
                                   .value_ = etc::argpcli::value_kind::boolean,
                                   .action_ = etc::argpcli::option_action::count})),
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

constexpr std::size_t fuzz_root = 0;
constexpr std::size_t fuzz_copy = 1;

// A sink the optimizer cannot elide, so every touched accessor is a real read.
volatile std::size_t fuzz_sink = 0;

// Drive the typed layer over whatever the walk recorded. Conversion, delimiter
// splitting, and range enforcement all read fuzzer-controlled text, so they are
// fuzzed rather than merely reached.
template <auto Tree, std::size_t Command, std::size_t Option, typename State>
auto touch_option(State const& state, std::size_t& sink) -> void {
  auto const applied =
      etc::argpcli::apply_option_action<Tree, Command, Option>(state.options().occurrences());
  if (applied) {
    sink += applied->count() + static_cast<std::size_t>(applied->present());
  } else {
    sink += static_cast<std::size_t>(applied.error().category_);
  }
}

} // namespace

extern "C" auto LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size) -> int {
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

  auto const arguments = etc::argpcli::borrowed_arguments::from_arguments(tokens);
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
  sink += static_cast<std::size_t>(state.help_requested());
  sink += static_cast<std::size_t>(state.error().category());
  sink += state.error().token().size();
  for (std::size_t index = 0; index < state.options().size(); ++index) {
    auto const& occurrence = state.options()[index];
    sink += occurrence.value().size();
    sink += static_cast<std::size_t>(occurrence.negated());
    sink += state.option_count(occurrence.command_index(), occurrence.option_index());
  }
  for (std::size_t index = 0; index < state.positionals().size(); ++index) {
    auto const& occurrence = state.positionals()[index];
    sink += occurrence.value().size();
    sink += state.positional_count(occurrence.positional_index());
  }

  // Typed layer: scalar conversion, the range gate, and the choice set. The
  // append option is driven separately because it writes caller storage.
  touch_option<fuzz_tree, fuzz_root, 0>(state, sink);  // --config  (text)
  touch_option<fuzz_tree, fuzz_root, 1>(state, sink);  // --color   (negatable boolean)
  touch_option<fuzz_tree, fuzz_copy, 0>(state, sink);  // --force   (negatable set_true)
  touch_option<fuzz_tree, fuzz_copy, 1>(state, sink);  // --output  (text)
  touch_option<fuzz_tree, fuzz_copy, 3>(state, sink);  // --jobs    (ranged integer)
  touch_option<fuzz_tree, fuzz_copy, 4>(state, sink);  // --mode    (choice)
  touch_option<fuzz_tree, fuzz_copy, 5>(state, sink);  // --verbose (count)

  // --include: append with a ',' delimiter, into bounded caller storage.
  std::array<std::string_view, 8> include_storage{};
  auto const included = etc::argpcli::apply_option_action<fuzz_tree, fuzz_copy, 2>(
      state.options().occurrences(), include_storage);
  if (included) {
    for (auto const value : included->values()) {
      sink += value.size();
    }
  } else {
    sink += static_cast<std::size_t>(included.error().category_);
  }

  // Completion resolves the same command path over the same tokens; running it
  // here keeps the two walks fuzzed against identical input.
  auto const completed = etc::argpcli::complete<fuzz_tree>(arguments, {});
  sink += completed.size() + static_cast<std::size_t>(completed.context_);

  fuzz_sink = sink;
  return 0;
}
