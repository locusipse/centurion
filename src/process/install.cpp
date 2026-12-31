/// @file
/// @brief Registration of the process capabilities and the check activity.
module centurion.process.install;

import std;
import centurion.capability;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.process.clock;
import centurion.process.exec;
import centurion.process.grants;

// The text of lua/check.lua, written into a generated source by CMake. `extern "C"` keeps the name out of the module.
extern "C" {
/// The bytes of lua/check.lua, from the generated source.
extern char const centurion_process_check_lua[];
/// The length of centurion_process_check_lua, without a terminator.
extern unsigned long const centurion_process_check_lua_size;
/// The bytes of lua/commit.lua, from the generated source.
extern char const centurion_process_commit_lua[];
/// The length of centurion_process_commit_lua, without a terminator.
extern unsigned long const centurion_process_commit_lua_size;
}

namespace centurion::process {
namespace {

constexpr auto stream_schema =
    R"({"type":"object","required":["text","truncated","lossy","bytes"],"additionalProperties":false,)"
    R"("properties":{"text":{"type":"string"},"truncated":{"type":"boolean"},"lossy":{"type":"boolean"},)"
    R"("bytes":{"type":"integer","minimum":0}}})";

// The text is the version's identity, not what a call is checked against: `process.exec` reads the input, refuses a key it
// does not know and takes more fields than these (`remove_new_files`, `output_bytes`, `output_keep`, `hold_folder`, the
// first read by the activity itself). It stays as it is while old calls mean what they meant, since a step that waits is
// claimed only by the same digest.
auto input_schema() -> std::string {
  return R"({"type":"object","required":["argv"],"additionalProperties":false,"properties":{)"
         R"("argv":{"type":"array","minItems":1,"maxItems":256,"items":{"type":"string"}},)"
         R"("cwd":{"type":"string"},)"
         R"("env":{"type":"object","additionalProperties":{"type":"string"}},)"
         R"("stdin":{"type":"string"},)"
         R"("deadline_ms":{"type":"integer","minimum":1},)"
         R"("name":{"type":"string","maxLength":128}}})";
}

auto result_schema() -> std::string {
  return std::format(R"({{"type":"object","required":["name","passed","exit_status","signal","timed_out","stdout","stderr"],)"
                     R"("additionalProperties":false,"properties":{{)"
                     R"("name":{{"type":["string","null"]}},"passed":{{"type":"boolean"}},)"
                     R"("exit_status":{{"type":["integer","null"]}},"signal":{{"type":["integer","null"]}},)"
                     R"("timed_out":{{"type":"boolean"}},"stdout":{},"stderr":{}}}}})",
                     stream_schema, stream_schema);
}

auto commit_input_schema() -> std::string {
  return R"({"type":"object","required":["message","step_key"],"additionalProperties":false,"properties":{)"
         R"("message":{"type":"string","minLength":1,"maxLength":16384},)"
         R"("step_key":{"type":"string","minLength":1,"maxLength":160,"pattern":"^[A-Za-z0-9._/-]+$"},)"
         R"("branch":{"type":"string","minLength":1,"maxLength":128},)"
         R"("base":{"type":"string","pattern":"^[0-9a-f]{40}$"}}})";
}

auto commit_result_schema() -> std::string {
  return R"({"type":"object","required":["step_key","commit","branch","created"],"additionalProperties":false,"properties":{)"
         R"("step_key":{"type":"string"},"commit":{"type":"string"},"branch":{"type":["string","null"]},)"
         R"("created":{"type":"boolean"}}})";
}

} // namespace

auto commit_input_schema_digest() -> std::string {
  return engine::crypto::sha256_hex(commit_input_schema());
}

auto commit_result_schema_digest() -> std::string {
  return engine::crypto::sha256_hex(commit_result_schema());
}

auto check_input_schema_digest() -> std::string {
  return engine::crypto::sha256_hex(input_schema());
}

auto check_result_schema_digest() -> std::string {
  return engine::crypto::sha256_hex(result_schema());
}

auto install(engine::extension::registry& registry, engine::runtime::runtime_options& options, exec::options exec)
    -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{.namespace_            = "centurion",
                                                                 .name_                 = "check",
                                                                 .contract_version_     = 1,
                                                                 .input_schema_digest_  = check_input_schema_digest(),
                                                                 .result_schema_digest_ = check_result_schema_digest(),
                                                                 .result_nullable_      = false,
                                                                 .effect_ = engine::store::activity_effect::idempotent,
                                                                 .required_capabilities_   = {std::string{grants::exec_name}},
                                                                 .max_concurrent_attempts_ = 4};
  auto       source     = engine::extension::lua_activity_source{
      .surface_      = "lua-5.5-activity-v1",
      .source_       = std::string(centurion_process_check_lua, centurion_process_check_lua_size),
      .modules_      = {},
      .memory_bytes_ = check_memory_bytes,
      .instructions_ = 0};
  if (auto registered = registry.register_lua_activity(descriptor, std::move(source)); !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto authorized = registry.authorize(descriptor.qualified_name(), {std::string{grants::exec_name}}); !authorized) {
    return std::unexpected(std::move(authorized.error()));
  }
  // One commit at a time: the steps share one worktree and one index.
  auto const commit_descriptor =
      engine::extension::activity_descriptor{.namespace_               = "centurion",
                                             .name_                    = "commit",
                                             .contract_version_        = 1,
                                             .input_schema_digest_     = commit_input_schema_digest(),
                                             .result_schema_digest_    = commit_result_schema_digest(),
                                             .result_nullable_         = false,
                                             .effect_                  = engine::store::activity_effect::idempotent,
                                             .required_capabilities_   = {std::string{grants::exec_name}},
                                             .max_concurrent_attempts_ = 1};
  auto commit_source = engine::extension::lua_activity_source{
      .surface_      = "lua-5.5-activity-v1",
      .source_       = std::string(centurion_process_commit_lua, centurion_process_commit_lua_size),
      .modules_      = {},
      .memory_bytes_ = check_memory_bytes,
      .instructions_ = 0};
  if (auto registered = registry.register_lua_activity(commit_descriptor, std::move(commit_source)); !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto authorized = registry.authorize(commit_descriptor.qualified_name(), {std::string{grants::exec_name}}); !authorized) {
    return std::unexpected(std::move(authorized.error()));
  }
  // Their grants are checked after the grants the options already check: the runtime's, then these.
  capability::install(options, {exec::make_capability(std::move(exec)), clock::make_capability()},
                      {.order_ = capability::check_order::after, .reserved_ = {}});
  return {};
}

} // namespace centurion::process
