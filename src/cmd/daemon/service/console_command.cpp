/**
 * @file
 * @brief Implements the closed console command catalog and parser.
 *
 * User input is matched against versioned command descriptors with bounded arguments and forbidden syntax checks before
 * the console engine dispatches any daemon operation.
 * @see console_command.hpp
 * @see console_engine.hpp
 */
#include "console_command.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <ranges>

namespace centurion::service {
namespace {

constexpr std::size_t maximum_command_tokens = 128U;
constexpr std::size_t maximum_token_bytes    = 4096U;

struct token {
  std::string value_;
  std::size_t offset_{};
};

auto catalog_value() -> command_catalog {
  auto argument = [](std::string name, bool required = true, bool repeated = false, std::vector<std::string> candidates = {}) {
    return command_argument{
        .name_ = std::move(name), .required_ = required, .repeated_ = repeated, .candidates_ = std::move(candidates)};
  };
  command_catalog result{.version_  = 9U,
                         .commands_ = {
                             {.key_                 = "help",
                              .path_                = {"help"},
                              .summary_             = "Show command help and completion metadata.",
                              .usage_               = "/help [command]",
                              .mutating_            = false,
                              .available_           = true,
                              .required_capability_ = std::nullopt,
                              .arguments_           = {argument("command", false)}},
                             {.key_                 = "interaction.answer",
                              .path_                = {"interaction", "answer"},
                              .summary_             = "Answer one pending durable interaction.",
                              .usage_               = "/interaction answer <interaction-id> <answer>",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.interactions",
                              .arguments_           = {argument("interaction-id"), argument("answer", true, true)}},
                             {.key_                 = "interaction.list",
                              .path_                = {"interaction", "list"},
                              .summary_             = "List interactions visible from this console by durable status.",
                              .usage_               = "/interaction list [status] [page-token]",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.interactions",
                              .arguments_ = {argument("status", false, false, {"pending", "answered", "expired", "cancelled"}),
                                             argument("page-token", false)}},
                             {.key_                 = "model.explain",
                              .path_                = {"model", "explain"},
                              .summary_             = "Explain daemon model-routing capability and selection.",
                              .usage_               = "/model explain",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.model.routing",
                              .arguments_           = {}},
                             {.key_                 = "models.explain",
                              .path_                = {"models", "explain"},
                              .summary_             = "Explain one exact trusted model identity and console relevance.",
                              .usage_               = "/models explain <provider>/<model>",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.models_catalog",
                              .arguments_           = {argument("provider/model")}},
                             {.key_                 = "models.list",
                              .path_                = {"models", "list"},
                              .summary_             = "List exact model identities without collapsing variations.",
                              .usage_               = "/models list [provider] [state] [page-token]",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.models_catalog",
                              .arguments_ = {argument("provider", false),
                                             argument("state", false, false,
                                                      {"qualified", "unavailable", "inventory_only", "unsupported", "retired"}),
                                             argument("page-token", false)}},
                             {.key_                 = "models.refresh",
                              .path_                = {"models", "refresh"},
                              .summary_             = "Refresh daemon model discovery and trusted route qualification.",
                              .usage_               = "/models refresh",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.models_refresh",
                              .arguments_           = {}},
                             {.key_                 = "models.select",
                              .path_                = {"models", "select"},
                              .summary_             = "Select Auto or pin one exact trusted chat model for later turns.",
                              .usage_               = "/models select auto|<provider>/<model>",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.models_selection",
                              .arguments_           = {argument("selection")}},
                             {.key_                 = "run.cancel",
                              .path_                = {"run", "cancel"},
                              .summary_             = "Cancel an authorized workflow run.",
                              .usage_               = "/run cancel <run-id>",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_control",
                              .arguments_           = {argument("run-id")}},
                             {.key_                 = "run.follow",
                              .path_                = {"run", "follow"},
                              .summary_             = "Return metadata instructing the client to follow an authorized run.",
                              .usage_               = "/run follow <run-id> <after-sequence>",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_query",
                              .arguments_           = {argument("run-id"), argument("after-sequence")}},
                             {.key_                 = "run.list",
                              .path_                = {"run", "list"},
                              .summary_             = "List runs linked to this console.",
                              .usage_               = "/run list [page-token]",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_query",
                              .arguments_           = {argument("page-token", false)}},
                             {.key_                 = "run.pause",
                              .path_                = {"run", "pause"},
                              .summary_             = "Pause an authorized workflow run.",
                              .usage_               = "/run pause <run-id>",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_control",
                              .arguments_           = {argument("run-id")}},
                             {.key_                 = "run.resume",
                              .path_                = {"run", "resume"},
                              .summary_             = "Resume an authorized paused workflow run.",
                              .usage_               = "/run resume <run-id>",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_control",
                              .arguments_           = {argument("run-id")}},
                             {.key_                 = "run.show",
                              .path_                = {"run", "show"},
                              .summary_             = "Show an authorized workflow run.",
                              .usage_               = "/run show <run-id>",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.run_query",
                              .arguments_           = {argument("run-id")}},
                             {.key_                 = "session.close",
                              .path_                = {"session", "close"},
                              .summary_             = "Close this console session.",
                              .usage_               = "/session close",
                              .mutating_            = true,
                              .available_           = false,
                              .required_capability_ = "centurion.console.session_close_command",
                              .arguments_           = {}},
                             {.key_                 = "session.list",
                              .path_                = {"session", "list"},
                              .summary_             = "List console sessions visible to the authenticated principal.",
                              .usage_               = "/session list",
                              .mutating_            = false,
                              .available_           = true,
                              .required_capability_ = std::nullopt,
                              .arguments_           = {}},
                             {.key_                 = "session.show",
                              .path_                = {"session", "show"},
                              .summary_             = "Show this console session.",
                              .usage_               = "/session show",
                              .mutating_            = false,
                              .available_           = true,
                              .required_capability_ = std::nullopt,
                              .arguments_           = {}},
                             {.key_                 = "workflow.list",
                              .path_                = {"workflow", "list"},
                              .summary_             = "List available frozen workflow definitions.",
                              .usage_               = "/workflow list [page-token]",
                              .mutating_            = false,
                              .available_           = false,
                              .required_capability_ = "centurion.console.workflow_list",
                              .arguments_           = {argument("page-token", false)}},
                             {.key_                 = "workflow.run",
                              .path_                = {"workflow", "run"},
                              .summary_             = "Start and link a frozen workflow.",
                              .usage_               = "/workflow run <definition-id> [input-json]",
                              .mutating_            = true,
                              .available_           = true,
                              .required_capability_ = std::nullopt,
                              .arguments_           = {argument("definition-id"), argument("input-json", false)}},
                             {.key_                 = "workflow.show",
                              .path_                = {"workflow", "show"},
                              .summary_             = "Show a frozen workflow definition.",
                              .usage_               = "/workflow show <definition-id>",
                              .mutating_            = false,
                              .available_           = true,
                              .required_capability_ = std::nullopt,
                              .arguments_           = {argument("definition-id")}},
                         }};
  std::ranges::sort(result.commands_, {}, &command_descriptor::key_);
  return result;
}

auto is_space(char value) noexcept -> bool {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r';
}

auto shell_metacharacter(char value) noexcept -> bool {
  return value == '$' || value == '`' || value == ';' || value == '|' || value == '&' || value == '<' || value == '>' ||
         value == '(' || value == ')';
}

auto lex(std::string_view input, bool allow_incomplete) -> std::expected<std::vector<token>, command_parse_error> {
  std::vector<token> result;
  std::size_t        index{};
  while (index < input.size()) {
    while (index < input.size() && is_space(input[index]))
      ++index;
    if (index == input.size())
      break;
    if (result.size() == maximum_command_tokens) {
      return std::unexpected(command_parse_error{.code_        = command_parse_error_code::resource_exhausted,
                                                 .message_     = "command has too many tokens",
                                                 .byte_offset_ = index,
                                                 .candidates_  = {},
                                                 .help_key_    = std::nullopt});
    }
    token current{.value_ = {}, .offset_ = index};
    char  quote{};
    while (index < input.size() && (quote != '\0' || !is_space(input[index]))) {
      const auto value = input[index];
      if (quote == '\0' && (value == '\'' || value == '"')) {
        quote = value;
        ++index;
        continue;
      }
      if (quote != '\0' && value == quote) {
        quote = '\0';
        ++index;
        continue;
      }
      if (value == '\\') {
        if (++index == input.size()) {
          if (allow_incomplete)
            break;
          return std::unexpected(command_parse_error{.code_        = command_parse_error_code::malformed,
                                                     .message_     = "command ends with an incomplete escape",
                                                     .byte_offset_ = index - 1U,
                                                     .candidates_  = {},
                                                     .help_key_    = std::nullopt});
        }
        current.value_.push_back(input[index++]);
      } else {
        if (quote == '\0' && shell_metacharacter(value)) {
          return std::unexpected(command_parse_error{.code_        = command_parse_error_code::forbidden_syntax,
                                                     .message_     = "shell operators and expansion syntax are not supported",
                                                     .byte_offset_ = index,
                                                     .candidates_  = {},
                                                     .help_key_    = std::nullopt});
        }
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20U && !is_space(value)) {
          return std::unexpected(command_parse_error{.code_        = command_parse_error_code::malformed,
                                                     .message_     = "command contains an unsupported control character",
                                                     .byte_offset_ = index,
                                                     .candidates_  = {},
                                                     .help_key_    = std::nullopt});
        }
        current.value_.push_back(value);
        ++index;
      }
      if (current.value_.size() > maximum_token_bytes) {
        return std::unexpected(command_parse_error{.code_        = command_parse_error_code::resource_exhausted,
                                                   .message_     = "command token exceeds the maximum size",
                                                   .byte_offset_ = current.offset_,
                                                   .candidates_  = {},
                                                   .help_key_    = std::nullopt});
      }
    }
    if (quote != '\0' && !allow_incomplete) {
      return std::unexpected(command_parse_error{.code_        = command_parse_error_code::malformed,
                                                 .message_     = "command contains an unterminated quote",
                                                 .byte_offset_ = current.offset_,
                                                 .candidates_  = {},
                                                 .help_key_    = std::nullopt});
    }
    result.push_back(std::move(current));
  }
  return result;
}

auto canonical_path(const command_descriptor& command) -> std::string {
  std::string result{"/"};
  for (std::size_t index = 0; index < command.path_.size(); ++index) {
    if (index != 0U)
      result.push_back(' ');
    result += command.path_[index];
  }
  return result;
}

auto sorted_unique(std::vector<std::string> values) -> std::vector<std::string> {
  std::ranges::sort(values);
  const auto duplicate = std::ranges::unique(values);
  values.erase(duplicate.begin(), duplicate.end());
  return values;
}

} // namespace

auto daemon_command_catalog() noexcept -> const command_catalog& {
  static const auto catalog = catalog_value();
  return catalog;
}

auto parse_daemon_command(std::string_view input) -> std::expected<command_invocation, command_parse_error> {
  auto tokens = lex(input, false);
  if (!tokens)
    return std::unexpected(std::move(tokens.error()));
  if (tokens->empty() || tokens->front().value_.empty() || tokens->front().value_.front() != '/') {
    return std::unexpected(command_parse_error{.code_        = command_parse_error_code::malformed,
                                               .message_     = "daemon commands must begin with '/'",
                                               .byte_offset_ = 0U,
                                               .candidates_  = {},
                                               .help_key_    = std::nullopt});
  }
  tokens->front().value_.erase(tokens->front().value_.begin());
  if (tokens->front().value_.empty()) {
    return std::unexpected(command_parse_error{.code_        = command_parse_error_code::ambiguous,
                                               .message_     = "command name is required",
                                               .byte_offset_ = 1U,
                                               .candidates_  = complete_daemon_command("/"),
                                               .help_key_    = std::nullopt});
  }

  const auto&                            catalog = daemon_command_catalog();
  std::vector<const command_descriptor*> candidates;
  for (const auto& command : catalog.commands_) {
    const auto compared = std::min(tokens->size(), command.path_.size());
    auto       matches  = true;
    for (std::size_t index = 0; index < compared; ++index) {
      if (!command.path_[index].starts_with((*tokens)[index].value_)) {
        matches = false;
        break;
      }
    }
    if (matches)
      candidates.push_back(std::addressof(command));
  }
  if (candidates.empty()) {
    return std::unexpected(command_parse_error{.code_        = command_parse_error_code::unknown,
                                               .message_     = std::format("unknown command '/{}'", tokens->front().value_),
                                               .byte_offset_ = tokens->front().offset_,
                                               .candidates_  = complete_daemon_command(input),
                                               .help_key_    = std::nullopt});
  }

  std::vector<const command_descriptor*> resolved;
  for (const auto* candidate : candidates) {
    if (tokens->size() >= candidate->path_.size()) {
      auto exact_path = true;
      for (std::size_t index = 0; index < candidate->path_.size(); ++index) {
        if (!candidate->path_[index].starts_with((*tokens)[index].value_)) {
          exact_path = false;
          break;
        }
      }
      if (exact_path)
        resolved.push_back(candidate);
    }
  }
  if (resolved.size() != 1U) {
    std::vector<std::string> choices;
    for (const auto* candidate : candidates)
      choices.push_back(candidate->key_);
    return std::unexpected(command_parse_error{.code_        = command_parse_error_code::ambiguous,
                                               .message_     = "command prefix is incomplete or ambiguous",
                                               .byte_offset_ = tokens->back().offset_,
                                               .candidates_  = sorted_unique(std::move(choices)),
                                               .help_key_    = std::nullopt});
  }

  const auto*              descriptor = resolved.front();
  std::vector<std::string> arguments;
  for (std::size_t index = descriptor->path_.size(); index < tokens->size(); ++index)
    arguments.push_back(std::move((*tokens)[index].value_));
  const auto required = static_cast<std::size_t>(
      std::ranges::count_if(descriptor->arguments_, [](const command_argument& argument) { return argument.required_; }));
  const auto repeated = !descriptor->arguments_.empty() && descriptor->arguments_.back().repeated_;
  if (arguments.size() < required || (!repeated && arguments.size() > descriptor->arguments_.size())) {
    return std::unexpected(command_parse_error{.code_        = command_parse_error_code::malformed,
                                               .message_     = std::format("usage: {}", descriptor->usage_),
                                               .byte_offset_ = input.size(),
                                               .candidates_  = {},
                                               .help_key_    = descriptor->key_});
  }
  return command_invocation{.descriptor_ = descriptor, .arguments_ = std::move(arguments)};
}

auto complete_daemon_command(std::string_view input) -> std::vector<std::string> {
  auto tokens = lex(input, true);
  if (!tokens)
    return {};
  const auto trailing_space = !input.empty() && is_space(input.back());
  if (tokens->empty())
    return {};
  if (tokens->front().value_.empty() || tokens->front().value_.front() != '/')
    return {};
  tokens->front().value_.erase(tokens->front().value_.begin());
  if (trailing_space)
    tokens->push_back(token{.value_ = {}, .offset_ = input.size()});

  std::vector<std::string> result;
  for (const auto& command : daemon_command_catalog().commands_) {
    const auto command_token_count = std::min(tokens->size(), command.path_.size());
    auto       matches             = true;
    for (std::size_t index = 0; index < command_token_count; ++index) {
      if (!command.path_[index].starts_with((*tokens)[index].value_)) {
        matches = false;
        break;
      }
    }
    if (!matches)
      continue;
    if (tokens->size() <= command.path_.size()) {
      result.push_back(canonical_path(command));
      continue;
    }
    const auto argument_index = tokens->size() - command.path_.size() - 1U;
    if (argument_index < command.arguments_.size()) {
      for (const auto& value : command.arguments_[argument_index].candidates_) {
        if (value.starts_with(tokens->back().value_))
          result.push_back(value);
      }
    }
  }
  return sorted_unique(std::move(result));
}

} // namespace centurion::service
