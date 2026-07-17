export module centurion.identity;

import std;

namespace centurion::identity {

/** @brief Stable identifier of the builtin `fake.echo` workflow definition. */
export constexpr std::string_view builtin_workflow_definition_id = "00000000-0000-7000-8000-0000000000f1";

/** @brief Stable definition-version identifier of builtin `interactive.chat.turn` version 1. */
export constexpr std::string_view interactive_chat_workflow_v1_definition_id = "00000000-0000-7000-8000-0000000000c1";

/** @brief Stable definition-version identifier of builtin `interactive.chat.turn` version 2. */
export constexpr std::string_view interactive_chat_workflow_v2_definition_id = "00000000-0000-7000-8000-0000000000c3";

/** @brief Stable definition-version identifier of builtin console-bound workflow `agent.run` version 1. */
export constexpr std::string_view workflow_agent_run_definition_id = "00000000-0000-7000-8000-0000000000c2";

/** @brief Thread-safe generator of canonical UUIDv7 identifiers. */
export class uuid_v7_source {
  std::mutex      _mutex;
  std::mt19937_64 _random;

public:
  /** @brief Seed the generator from `std::random_device`. */
  uuid_v7_source();

  /**
   * @brief Generate one fresh UUIDv7 identifier.
   * @return Lowercase hyphenated UUID text.
   */
  auto operator()() -> std::string;
};

} // namespace centurion::identity
