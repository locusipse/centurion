/// @file
/// @brief Checks a JSON value against a JSON Schema's structural keywords.
///
/// The `anthropic` vendor checks a structured answer against the turn's `response_schema` and each tool call's input
/// against its tool's `input_schema`. The check covers the keywords those schemas use for shape: `type`, `enum`,
/// `const`, `required`, `properties`, `additionalProperties`, `items`, `anyOf`, `oneOf`, `allOf`, `minItems`,
/// `maxItems`, `minProperties`, `maxProperties`, `minLength`, `maxLength`, `minimum`, `maximum`, `exclusiveMinimum` and
/// `exclusiveMaximum`. Any other keyword (`pattern`, `format`, `$ref`, ...) is not checked and never fails.
export module centurion.capabilities.json_check;

import std;
import centurion.engine.json;

export namespace centurion::capabilities::json_check {

/// The first place @p instance breaks @p schema.
/// @param schema A JSON Schema object (or `true`/`false`).
/// @param instance The value to check.
/// @return A JSON pointer to the failing value and the keyword it broke, or nothing when it conforms.
[[nodiscard]] auto violation(engine::json::value schema, engine::json::value instance) -> std::optional<std::string>;

/// Checks @p instance_json against @p schema_json.
/// @param schema_json A JSON Schema, as text.
/// @param instance_json The value, as text.
/// @return The violation, or nothing when it conforms; an unparsable text is a violation at the root.
[[nodiscard]] auto violation(std::string_view schema_json, std::string_view instance_json) -> std::optional<std::string>;

} // namespace centurion::capabilities::json_check
