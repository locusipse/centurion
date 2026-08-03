/**
 * @file
 * @brief Defines stable identities for Centurion's built-in workflow definitions.
 *
 * Store reconciliation and daemon admission share these constants so each built-in version retains an immutable
 * durable identity across startup, replay, and protocol presentation.
 * @see centurion.store
 * @see centurion.workflow
 */
export module centurion.identity;

import std;

namespace centurion::identity {

/** @brief Stable identifier of the builtin `fake.echo` workflow definition. */
export constexpr std::string_view builtin_workflow_definition_id = "00000000-0000-7000-8000-0000000000f1";

/** @brief Stable definition-version identifier of builtin `interactive.chat.turn` version 1. */
export constexpr std::string_view interactive_chat_workflow_v1_definition_id = "00000000-0000-7000-8000-0000000000c1";

/** @brief Stable definition-version identifier of builtin `interactive.chat.turn` version 2. */
export constexpr std::string_view interactive_chat_workflow_v2_definition_id = "00000000-0000-7000-8000-0000000000c3";

/** @brief Stable identity of generalized builtin interactive chat workflow version 3. */
export constexpr std::string_view interactive_chat_workflow_v3_definition_id = "00000000-0000-7000-8000-0000000000c4";

/** @brief Stable identity of generalized console-bound workflow agent version 2. */
export constexpr std::string_view workflow_agent_run_v2_definition_id = "00000000-0000-7000-8000-0000000000c5";

/** @brief Stable definition-version identifier of builtin console-bound workflow `agent.run` version 1. */
export constexpr std::string_view workflow_agent_run_definition_id = "00000000-0000-7000-8000-0000000000c2";

} // namespace centurion::identity
