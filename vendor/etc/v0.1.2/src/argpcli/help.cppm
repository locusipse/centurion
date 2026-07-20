export module etc.argpcli:help;

import :declaration;
import :names;
import :option_grammar;
import std;

// ---------------------------------------------------------------------------
// Compile-time help rendering
//
// Because the declaration tree is a structural NTTP, every command's help page
// is a pure function of a constant expression — so the pages are rendered
// entirely at compile time. Rendering is two-pass through one shared sink
// concept: a measuring sink sizes the page, the buffer is dimensioned to
// exactly that size, and a writing sink fills it. `--help` at runtime is a
// single indexed `std::string_view` lookup into static storage; no formatting,
// padding, or allocation happens after compilation.
//
// Layout follows the classic terminal shape proven by prior CLI consumers:
//
//   usage: tool run [options] <target>
//
//   Run a target
//
//   commands:
//     run, execute    Run a target
//
//   options:
//     -f, --format <value>    Select the output format [default: json]
//
//   positionals:
//     target    Target to run
//
// Hidden declarations are omitted; deprecated ones render with a trailing
// "(deprecated)" note. Labels within a section are padded to the section's
// widest label plus a fixed gap, computed identically in both passes.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

/** @brief Column gap between a section label and its description. */
inline constexpr std::size_t help_label_gap = 4;

// A sink that only accumulates the rendered size.
struct help_measurer {
  std::size_t size_{};

  constexpr void append(std::string_view text) {
    size_ += text.size();
  }
  constexpr void append(char) {
    ++size_;
  }
};

// A sink that writes characters into pre-sized storage.
template <std::size_t Size>
struct help_writer {
  std::array<char, Size>& text_;
  std::size_t position_{};

  constexpr void append(std::string_view text) {
    for (char const character : text) {
      text_[position_++] = character;
    }
  }
  constexpr void append(char character) {
    text_[position_++] = character;
  }
};

template <typename Sink>
constexpr void append_padding(Sink& sink, std::size_t count) {
  for (std::size_t index = 0; index < count; ++index) {
    sink.append(' ');
  }
}

// Label text for a command entry: canonical name, then aliases, comma-joined.
template <typename Node, typename Sink>
constexpr void append_command_label(Node const& node, Sink& sink) {
  sink.append(node.name_.view());
  for (std::size_t alias = 0; alias < node.aliases_.size(); ++alias) {
    sink.append(", ");
    sink.append(node.aliases_[alias].view());
  }
}

template <typename Node>
constexpr auto command_label_size(Node const& node) -> std::size_t {
  help_measurer measurer{};
  append_command_label(node, measurer);
  return measurer.size_;
}

// Label text for an option entry: "-s, --long" when a short name exists,
// "--long" otherwise, then " <value>" when the option consumes a value. The
// marker follows the grammar's single authority (option_takes_value, keyed on
// the action), so a boolean `set` option renders the value it will consume.
template <typename Option, typename Sink>
constexpr void append_option_label(Option const& option, Sink& sink) {
  if (option.short_name_ != no_short_name) {
    sink.append('-');
    sink.append(option.short_name_);
    sink.append(", ");
  }
  sink.append(option.long_name_.view());
  if (option_takes_value(option.action_)) {
    sink.append(" <value>");
  }
}

template <typename Option>
constexpr auto option_label_size(Option const& option) -> std::size_t {
  help_measurer measurer{};
  append_option_label(option, measurer);
  return measurer.size_;
}

// The command's root-first canonical path: "tool run". Walks parent indices,
// then emits root-first.
template <auto Tree, typename Sink>
constexpr void append_command_path(std::size_t command_index, Sink& sink) {
  std::array<std::size_t, Tree.size()> chain{};
  std::size_t depth = 0;
  for (std::size_t node = command_index; node != npos; node = Tree.nodes_[node].parent_) {
    chain[depth++] = node;
  }
  for (std::size_t step = depth; step != 0; --step) {
    sink.append(Tree.nodes_[chain[step - 1]].name_.view());
    if (step != 1) {
      sink.append(' ');
    }
  }
}

template <auto Tree>
constexpr auto child_count(std::size_t command_index) -> std::size_t {
  std::size_t count = 0;
  for (std::size_t node = 0; node < Tree.count_; ++node) {
    if (Tree.nodes_[node].parent_ == command_index) {
      ++count;
    }
  }
  return count;
}

template <typename Node>
constexpr auto visible_option_count(Node const& node) -> std::size_t {
  std::size_t count = 0;
  for (std::size_t option = 0; option < node.option_count_; ++option) {
    if (node.options_[option].visibility_ != visibility::hidden) {
      ++count;
    }
  }
  return count;
}

// Visible options reachable at a command — local plus every ancestor's,
// mirroring inherited-option resolution so help and completion describe the
// same set.
template <auto Tree>
constexpr auto visible_chain_option_count(std::size_t command_index) -> std::size_t {
  std::size_t count = 0;
  for (std::size_t node = command_index; node != npos; node = Tree.nodes_[node].parent_) {
    count += visible_option_count(Tree.nodes_[node]);
  }
  return count;
}

// Render one command's whole help page into the sink. Both passes call exactly
// this function, so the measured and written sizes agree by construction.
template <auto Tree, std::size_t Command, typename Sink>
constexpr void render_help(Sink& sink) {
  auto const& node = Tree.nodes_[Command];

  // usage: <path> [options] <command> <positionals...>
  sink.append("usage: ");
  append_command_path<Tree>(Command, sink);
  if (visible_chain_option_count<Tree>(Command) != 0) {
    sink.append(" [options]");
  }
  if (child_count<Tree>(Command) != 0) {
    sink.append(" <command>");
  }
  for (std::size_t positional = 0; positional < node.positional_count_; ++positional) {
    auto const& declared = node.positionals_[positional];
    sink.append(' ');
    sink.append(declared.required_ ? '<' : '[');
    sink.append(declared.name_.view());
    sink.append(declared.required_ ? '>' : ']');
    if (declared.maximum_count_ > 1) {
      sink.append("...");
    }
  }
  sink.append('\n');

  if (!node.summary_.view().empty()) {
    sink.append('\n');
    sink.append(node.summary_.view());
    sink.append('\n');
  }
  if (!node.description_.view().empty()) {
    sink.append('\n');
    sink.append(node.description_.view());
    sink.append('\n');
  }

  // commands: direct children, labels padded to the widest.
  if (child_count<Tree>(Command) != 0) {
    sink.append("\ncommands:\n");
    std::size_t label_width = 0;
    for (std::size_t child = 0; child < Tree.count_; ++child) {
      if (Tree.nodes_[child].parent_ == Command) {
        label_width = std::max(label_width, command_label_size(Tree.nodes_[child]));
      }
    }
    for (std::size_t child = 0; child < Tree.count_; ++child) {
      auto const& declared = Tree.nodes_[child];
      if (declared.parent_ != Command) {
        continue;
      }
      sink.append("  ");
      append_command_label(declared, sink);
      append_padding(sink, label_width - command_label_size(declared) + help_label_gap);
      sink.append(declared.summary_.view());
      sink.append('\n');
    }
  }

  // options: visible options reachable at this command — local first, then
  // each ancestor's (inherited options parse here, so they render here) —
  // with requiredness, defaults, and deprecation.
  if (visible_chain_option_count<Tree>(Command) != 0) {
    sink.append("\noptions:\n");
    std::size_t label_width = 0;
    for (std::size_t owner = Command; owner != npos; owner = Tree.nodes_[owner].parent_) {
      auto const& owning = Tree.nodes_[owner];
      for (std::size_t option = 0; option < owning.option_count_; ++option) {
        if (owning.options_[option].visibility_ != visibility::hidden) {
          label_width = std::max(label_width, option_label_size(owning.options_[option]));
        }
      }
    }
    for (std::size_t owner = Command; owner != npos; owner = Tree.nodes_[owner].parent_) {
      auto const& owning = Tree.nodes_[owner];
      for (std::size_t option = 0; option < owning.option_count_; ++option) {
        auto const& declared = owning.options_[option];
        if (declared.visibility_ == visibility::hidden) {
          continue;
        }
        sink.append("  ");
        append_option_label(declared, sink);
        append_padding(sink, label_width - option_label_size(declared) + help_label_gap);
        sink.append(declared.description_.view());
        if (declared.required_) {
          sink.append(" (required)");
        }
        if (!declared.default_value_.view().empty()) {
          sink.append(" [default: ");
          sink.append(declared.default_value_.view());
          sink.append(']');
        }
        if (declared.visibility_ == visibility::deprecated) {
          sink.append(" (deprecated)");
        }
        sink.append('\n');
      }
    }
  }

  // positionals: names padded to the widest.
  if (node.positional_count_ != 0) {
    sink.append("\npositionals:\n");
    std::size_t label_width = 0;
    for (std::size_t positional = 0; positional < node.positional_count_; ++positional) {
      label_width = std::max(label_width, node.positionals_[positional].name_.view().size());
    }
    for (std::size_t positional = 0; positional < node.positional_count_; ++positional) {
      auto const& declared = node.positionals_[positional];
      sink.append("  ");
      sink.append(declared.name_.view());
      append_padding(sink, label_width - declared.name_.view().size() + help_label_gap);
      sink.append(declared.description_.view());
      sink.append('\n');
    }
  }
}

template <auto Tree, std::size_t Command>
consteval auto measure_help() -> std::size_t {
  help_measurer measurer{};
  render_help<Tree, Command>(measurer);
  return measurer.size_;
}

} // namespace detail

/**
 * @brief One compile-time-rendered help page in exactly sized static storage.
 * @tparam Size Rendered page size in characters, computed by the measure pass.
 */
export template <std::size_t Size>
struct help_text {
  /** @brief The rendered page characters; the whole array is the page. */
  std::array<char, Size> characters_{};

  /**
   * @brief View the rendered page.
   * @return The page text, newline-separated with no trailing blank line.
   */
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {characters_.data(), characters_.size()};
  }
};

namespace detail {

template <auto Tree, std::size_t Command>
consteval auto render_help_text() -> help_text<measure_help<Tree, Command>()> {
  static_assert(Command < Tree.size(), "argpcli help: command index out of range");
  help_text<measure_help<Tree, Command>()> page{};
  help_writer<measure_help<Tree, Command>()> writer{.text_ = page.characters_};
  render_help<Tree, Command>(writer);
  return page;
}

} // namespace detail

/**
 * @brief The compile-time-rendered help page for one command.
 *
 * A distinct static-storage value per (tree, command) pair, so a runtime
 * consumer holds only `std::string_view`s into the program image.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 * @tparam Command Pre-order index of the command; an index at or beyond
 *         `Tree.size()` fails to compile with a rule-specific marker.
 */
export template <auto Tree, std::size_t Command>
inline constexpr auto help_page = detail::render_help_text<Tree, Command>();

namespace detail {

template <auto Tree, std::size_t... Commands>
consteval auto help_table(std::index_sequence<Commands...>)
    -> std::array<std::string_view, sizeof...(Commands)> {
  return {help_page<Tree, Commands>.view()...};
}

} // namespace detail

/**
 * @brief The per-command help pages of a tree, indexed by pre-order index.
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 */
export template <auto Tree>
inline constexpr auto help_pages = detail::help_table<Tree>(std::make_index_sequence<Tree.size()>{});

/**
 * @brief Look up the help page for a runtime command index.
 *
 * The runtime pairing of @ref parse_state `command_index()` with the
 * compile-time page table: a bounds-checked indexed load, no rendering.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 * @param command_index Pre-order index of the command, typically the matched
 *        index a parse state reports.
 * @return The command's page, or an empty view when the index is out of range.
 */
export template <auto Tree>
[[nodiscard]] constexpr auto help_for(std::size_t command_index) -> std::string_view {
  return command_index < help_pages<Tree>.size() ? help_pages<Tree>[command_index]
                                                 : std::string_view{};
}

} // namespace etc::argpcli
