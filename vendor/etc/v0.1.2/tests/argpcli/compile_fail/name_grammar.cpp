import std;
import etc.argpcli;

// A name that begins with a hyphen is not a valid command name; asserting its
// validity must fail compilation with a rule-specific marker.
static_assert(etc::argpcli::is_command_name(std::string_view{"--bad"}),
              "argpcli name-path: malformed command name");
