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
| `parse<tree>(...)` → `parse_state` | Selection + raw occurrences + first structured `parse_error`. |
| `apply_option_action<tree, C, O>` | Typed conversion of one option's occurrences. |
| `command_result<tree, C>`, `bind_result<tree, C>(state)` | Derived per-command typed tuple, populated in one call (defaults applied, first failure structured). |
| `dispatcher<tree>`, `find_command<tree>(...)` | Fixed-size handler table; consteval path→index resolution. |
| `describe<tree>(error)`, `run<tree>(dispatcher, argc, argv)` | Diagnostic prose and the one-call parse→help→dispatch driver. |
| `help_page<tree, C>`, `help_pages<tree>`, `help_for<tree>` | Compile-time-rendered help. |
| `complete<tree>(tokens, partial)` | Constexpr completion query. |

## Notes

- **Lifetime:** parse results and completion candidates borrow either the
  caller's argv storage or the tree's static storage; keep argv alive for the
  state's lifetime.
- **Runtime enforcement:** after a clean token walk, `parse` enforces
  `required_` options (local and inherited) and every declared constraint
  group (`mutual_exclusion`, `at_least_one`, `exactly_one`), reporting
  structured `missing_required_option` / `constraint_violation` errors.
  Declared defaults land through `apply_option_action`/`bind_result`. An
  undeclared `--help`/`-h` sets `help_requested()` instead of failing (a
  declared spelling wins), and suppresses enforcement so help always renders.
- The module is partitioned (`:names`, `:declaration`, `:validation`,
  `:input`, `:parser`, `:option_grammar`, `:positional_grammar`,
  `:parse_errors`, `:parse_state`, `:conversion`, `:result`, `:actions`,
  `:dispatch`, `:help`, `:complete`, `:driver`); `import etc.argpcli;`
  exports all of it.

## Files

One `.cppm` per partition plus `argpcli.cppm` (the primary interface).
Tests live in `tests/argpcli/`, including the compile-fail fixtures that pin
every validation marker.
