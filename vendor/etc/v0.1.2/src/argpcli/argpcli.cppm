export module etc.argpcli;

export import :names;
export import :declaration;
export import :validation;
export import :input;
export import :parser;
export import :option_grammar;
export import :positional_grammar;
export import :parse_errors;
export import :parse_state;
export import :conversion;
export import :result;
export import :actions;
export import :dispatch;
export import :help;
export import :complete;
export import :driver;

import std;

namespace etc::argpcli {

/** @brief The semantic version of the argpcli module. */
export inline constexpr std::string_view version = "0.1.2";

} // namespace etc::argpcli
