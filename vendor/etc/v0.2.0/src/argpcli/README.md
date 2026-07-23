# etc.argpcli

Compile-time, allocation-free command-line parsing. The whole CLI — commands,
subcommands, options, positionals, aliases, constraints, completion metadata —
is authored as one `constexpr` value, validated during compilation, and parsed
at runtime with zero dynamic allocation. Help pages are rendered at compile
time; dispatch and completion queries run over the same static tree.

## Import

```cpp
import etc.argpcli;
```

CMake target: `etc::argpcli`. No third-party dependencies.

## Declaring a tree

```cpp
import etc.argpcli;
namespace cli = etc::argpcli;

constexpr auto tree = cli::cmd({
    .name_    = "tool",
    .summary_ = "A sample tool",
    .options_ = cli::options(
        cli::opt({.long_name_ = "--verbose", .short_name_ = 'v',
                  .description_ = "Increase verbosity",
                  .value_ = cli::value_kind::boolean,
                  .action_ = cli::option_action::count})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_        = "run",
            .summary_     = "Run a target",
            .aliases_     = cli::command_aliases("execute"),
            .options_     = cli::options(
                cli::opt({.long_name_ = "--format", .short_name_ = 'f',
                          .description_ = "Output format",
                          .value_ = cli::value_kind::choice,
                          .action_ = cli::option_action::set,
                          .completion_ = cli::choice_completion("json", "text")})),
            .positionals_ = cli::positionals(
                cli::pos({.name_ = "target", .description_ = "Target to run",
                          .value_ = cli::value_kind::text, .required_ = true})),
        })),
});
```

The tree is a structural value (usable as a non-type template parameter):
nodes live in a flat pre-order array with parent indices, strings in
fixed-capacity buffers. Invalid declarations — duplicate options, alias
collisions along the invocation path, malformed names, positional ordering,
capacity overflows — **fail to compile** with rule-specific
`"argpcli ..."` markers (pinned by the `tests/argpcli/compile_fail/`
fixtures).

Capacities are two-tier: defaults suit ordinary trees; large ones override
per-tree (`cli::cmd<cli::capacities{.max_options_ = 16, .max_nodes_ = 64}>`,
or bind once via `cli::declaration_profile<caps>`).

## Parsing

```cpp
auto arguments = cli::borrowed_arguments::from_process(argc, argv);
auto state     = cli::parse<tree>(arguments);   // no allocation

if (state.failed()) { /* state.error() is a structured parse_error */ }
state.command_index();                          // pre-order index of the matched command
state.option_count(0, 0);                       // how many times -v appeared
state.positional_value(0);                      // borrowed view of "target"
```

`parse` also accepts spans of pre-tokenized `std::string_view`s
(`borrowed_arguments::from_arguments`), so a REPL can feed it line tokens.
Attached values (`--format=json`), short bundles (`-vvv`), `--` termination,
aliases, and options inherited from ancestor commands are all handled. Typed
conversion (`apply_option_action<tree, Command, Option>`) converts occurrences
to the declared scalar with bounded append/count storage.

Options may be written **anywhere** (GNU-style permutation) — before or after
operands, and before or after the subcommand:

```sh
tool run show RUN-ID --config-dir X        # all three
tool run show --config-dir X RUN-ID        # parse
tool run --config-dir X show RUN-ID        # identically
```

Options are **scoped** the way Cobra/kubectl scope persistent flags: an option
resolves against the command reached so far plus its ancestors. So a *global*
option (declared on an ancestor) works on either side of the subcommand, while a
subcommand's own option must follow it — `tool --json show` is an unknown-option
error, because `--json` belongs to `show`. Positionals fill left-to-right from
the remaining words in the order written.

Four rules keep this unambiguous:

- a token after `--` is positional **verbatim**, never re-recognized, and `--`
  also ends command selection;
- the token after a value-taking option is its **value** whatever it looks like
  (`--tag -j` binds `-j`);
- a `-`-led token matching no declaration is an **unknown-option error** — never
  a silent operand, and it never swallows the next token as a guessed value;
- command selection is a **leading run of words** and closes at the first word
  naming no child, so an operand is never re-read as a command.

Token indices in occurrences and errors always refer to the original argument
positions. `complete` resolves its command path with the same walk, so it never
suggests what `parse` would reject.

The stage-local `select_command` / `parse_options` / `parse_positionals` remain
available for callers driving the grammars themselves; those stop at the first
non-command token and first positional respectively, and do not permute.

## Environment fallback, list splitting, integer ranges

Three declarative fields cover the common "CLI11-style" runtime policies
without any callback:

```cpp
cli::opt({.long_name_ = "--jobs", .value_ = cli::value_kind::signed_integer,
          .action_ = cli::option_action::set,
          .default_value_ = "4",
          .environment_name_ = "TOOL_JOBS",   // flag > env > default
          .minimum_ = 1}),                    // "positive"; .maximum_ = 65535 → uint16-shaped
cli::opt({.long_name_ = "--tag", .value_ = cli::value_kind::text,
          .action_ = cli::option_action::append,
          .environment_name_ = "TOOL_TAGS",
          .value_delimiter_ = ','}),          // "a,,b" appends "a", "b"
```

- **`environment_name_`** — after a clean token walk, an option with zero
  occurrences whose variable is set synthesizes one occurrence from the
  variable's value (before required-enforcement and defaults, so it satisfies
  `required_` and loses to a typed flag). Value-taking actions read the
  variable's text; valueless boolean actions trigger on its presence. The
  lookup is injectable: `parse<tree>(arguments, lookup)` takes any
  `environment_lookup` callable, and the default (`process_environment`)
  reads `std::getenv` at runtime — and reports every variable unset during
  constant evaluation, so `constexpr` parses are unchanged.
- **`value_delimiter_`** — append options only (compile-enforced): every
  occurrence value (typed, environment, or default) splits into non-empty
  segments, one appended value per segment; capacity preflight counts
  segments.
- **`minimum_` / `maximum_`** — inclusive bounds on the integer value kinds
  (signed reads them as `int64`, unsigned as `uint64`; also on positionals).
  Enforced during typed conversion: a violation is a structured
  `option_action_error_category::out_of_range` carrying the declaring
  identity and the permitted range. Incoherent declarations (delimiter on
  non-append, range on a non-integer kind, minimum above maximum) fail to
  compile.

## Dispatch

```cpp
cli::dispatcher<tree> dispatch;
auto on_run = [&](decltype(dispatch)::state_type const& state) -> int {
  do_run(state.positional_value(0));
  return 0;
};
dispatch.on<cli::find_command<tree>("run")>(on_run);   // path typo = compile error

auto outcome = dispatch.dispatch(state);   // expected<int, dispatch_error>
if (!outcome && outcome.error().category_ == cli::dispatch_error_category::no_handler) {
  std::print("{}", cli::help_for<tree>(outcome.error().command_index_));  // bare group → its help
}
```

The table is one fixed `std::array` sized by the tree; bindings are
non-owning references to caller-owned callables (capture your session state
in a lambda — the dispatcher never copies or allocates). Handlers return the
process exit code.

## Help

```cpp
std::string_view page = cli::help_for<tree>(state.command_index());
```

Pages are rendered **at compile time** into exactly-sized static buffers —
usage line, summary, description, aligned command/option/positional sections,
aliases, `[default: …]`, `(required)`, `(deprecated)`; hidden options are
omitted. Runtime cost is one bounds-checked `string_view` lookup. A wrong
page is a build failure (the tests `static_assert` page content).

## Completion

```cpp
auto result = cli::complete<tree>(typed_tokens, partial_word);
for (auto candidate : result.items()) { /* offer it */ }
```

Answers REPL/shell tab-completion from the declaration: subcommand and option
spellings (aliases and inherited options included, hidden excluded) and
declared value candidates, filtered by the partial word. File/directory/
dynamic sources hand off via `completion_provider` (with the provider name
for `dynamic`). Constexpr, fixed capacity, overflow flagged — never silently
truncated.

## Key surface

| Name | Description |
|------|-------------|
| `cmd`, `cmds`, `opt`, `pos`, `options`, `positionals`, `command_aliases`, `option_aliases`, `constraints`, `constraint`, `members`, `*_completion` | Consteval authoring vocabulary. |
| `capacities`, `declaration_profile<caps>` | Two-tier storage sizing. |
| `borrowed_arguments`, `argument_cursor` | Token input (argv or pre-tokenized spans); everything borrows. |
| `parse<tree>(...)` → `parse_state` | Selection + one permuting option/positional walk + environment fallback + first structured `parse_error`. |
| `parse_options`, `parse_positionals` | Stage-local, non-permuting walks for callers driving the grammars themselves. |
| `environment_lookup`, `process_environment` | Injectable environment seam for the fallback; the default reads `std::getenv`. |
| `integer_bound` | Structural optional inclusive bound backing `minimum_`/`maximum_`. |
| `apply_option_action<tree, C, O>` | Typed conversion of one option's occurrences. |
| `command_result<tree, C>`, `bind_result<tree, C>(state)` | Derived per-command typed tuple, populated in one call (defaults applied, first failure structured). |
| `dispatcher<tree>`, `find_command<tree>(...)` | Fixed-size handler table; consteval path→index resolution. |
| `describe<tree>(parse_error)`, `describe<tree>(option_action_error)` | Diagnostic prose for token-walk and typed-conversion failures alike. |
| `run<tree>(dispatcher, argc, argv)` | The one-call parse→help→dispatch driver. |
| `help_page<tree, C>`, `help_pages<tree>`, `help_for<tree>` | Compile-time-rendered help. |
| `complete<tree>(tokens, partial)` | Constexpr completion query. |

## Notes

- **Lifetime:** parse results and completion candidates borrow either the
  caller's argv storage or the tree's static storage; keep argv alive for the
  state's lifetime.
- **Runtime enforcement:** after a clean token walk, `parse` applies the
  environment fallback, then enforces `required_` options (local and
  inherited) and every declared constraint group (`mutual_exclusion`,
  `at_least_one`, `exactly_one`), reporting structured
  `missing_required_option` / `constraint_violation` errors. Declared
  defaults, delimiter splitting, and integer ranges land through
  `apply_option_action`/`bind_result`, whose failures render through the
  `describe(option_action_error)` overload — the typed-conversion counterpart
  to the token-walk one, naming the argument and its declared bounds. An
  undeclared `--help`/`-h` sets
  `help_requested()` instead of failing (a declared spelling wins), and
  suppresses enforcement and the environment fallback so help always renders.
- The module is partitioned (`:names`, `:declaration`, `:validation`,
  `:input`, `:parser`, `:option_grammar`, `:positional_grammar`,
  `:parse_errors`, `:parse_state`, `:conversion`, `:result`, `:actions`,
  `:dispatch`, `:help`, `:complete`, `:driver`); `import etc.argpcli;`
  exports all of it.

## Testing

Four kinds of evidence, because no single one covers this module:

| Kind | What it proves |
|------|----------------|
| Catch2 suites | Runtime grammar, typed conversion, dispatch, driver prose. |
| `static_assert` over `constexpr` parses | The whole walk is constant-evaluable and allocation-free by construction. |
| Compile-fail fixtures (`compile_fail/`) | Every validation rule rejects its own violation with a rule-specific marker — one rule, one fixture, one marker. |
| libFuzzer gate (`argpcli_fuzz_token`) | Arbitrary token streams neither crash nor trip ASan/UBSan across the walk, the typed layer, and completion. |

The fuzz gate is on in the `asan` preset and runs bounded and seeded (~3s) so
failures reproduce; `fuzz/argpcli.dict` teaches the mutator the NUL token
separator and the tree's spellings so those runs assemble real command lines
and explore **orderings**, the axis that has actually produced bugs here.
Raise `ETC_FUZZ_RUNS` to deepen it, or run the binary directly with a larger
`-runs`/`-max_total_time` and no `-seed` for exploratory fuzzing.

Ordering is additionally pinned by property tests
(`test_ordering_permutation.cpp`): the parse must be invariant to where
options sit among the operands, checked across every interleaving of a fixed
option/operand set rather than a handful of examples.

`cmake/coverage.sh` reports llvm-cov for `src/`. Read it with the caveat at
the top of that script — compile-time-evaluated code is invisible to runtime
coverage, so a low number there is a question, not a defect count.

## Files

One `.cppm` per partition plus `argpcli.cppm` (the primary interface).
Tests live in `tests/argpcli/`, including the compile-fail fixtures that pin
every validation marker and the fuzz harness under `fuzz/`.
