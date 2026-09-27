/**
 * @file
 * @brief Implements `filesystem.workspace.read` over the daemon's workspace reader.
 * @see centurion.workspace_activity
 */
module centurion.workspace_activity;

import centurion.activity;
import centurion.async;
import centurion.crypto;
import centurion.daemon.workspace_read;
import centurion.extension;
import centurion.recorded_launch;
import centurion.store;
import etc.json;
import std;

namespace centurion::workspace_activity {
namespace {

constexpr std::array<std::string_view, 4> request_keys{"workspace", "path", "offset", "length"};

/** @brief The input schema, as frozen text for its digest. */
constexpr std::string_view input_schema =
    R"json({"workspace":"string","path":"string","offset":"integer?","length":"integer?"})json";

/** @brief The result schema: the daemon reader's canonical result, key for key. */
constexpr std::string_view result_schema =
    R"json({"actual_length":"integer","actual_offset":"integer","content":"string","content_encoding":"string",)json"
    R"json("normalized_path":"string","requested_length":"integer?","requested_offset":"integer","sha256":"string",)json"
    R"json("truncated":"boolean"})json";

auto refusal(std::string error_class, std::string message) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = error_class,
      .error_message_ = std::move(message),
      .error_json_    = std::format(R"json({{"code":"{}","retryable":false}})json", error_class),
      .retry_after_   = std::nullopt,
  };
}

class read_handler final : public extension::activity_handler {
  std::shared_ptr<const handler_settings> _settings;

public:
  explicit read_handler(std::shared_ptr<const handler_settings> settings) : _settings(std::move(settings)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    auto request = parse_request(context.claim_.activity_.input_json_);
    if (!request) {
      co_return refusal("workspace_read.invalid_input", request.error());
    }
    auto database = store::database::open(_settings->database_);
    if (!database) {
      co_return refusal("workspace_read.ledger_unavailable", std::string(database.error().message()));
    }
    auto workspace =
        recorded_launch::resolve_owned_workspace(*database, context.claim_.activity_.run_id_, request->workspace_id_);
    if (!workspace) {
      co_return refusal(workspace.error().refusal_ == recorded_launch::workspace_refusal::unowned_run
                            ? "workspace_read.unowned_run"
                        : workspace.error().refusal_ == recorded_launch::workspace_refusal::unknown_workspace
                            ? "workspace_read.unknown_workspace"
                            : "workspace_read.ledger_unavailable",
                        workspace.error().message_);
    }

    // Blocking filesystem work, off the executor's one thread.
    const auto root   = std::filesystem::path(workspace->canonical_daemon_path_);
    const auto limits = _settings->limits_;
    auto       read   = co_await async::offload([&root, &request, &limits] {
      auto reader = daemon::workspace_file_reader::open_root(root);
      if (!reader) {
        return std::expected<daemon::workspace_read_result, daemon::workspace_read_failure>(std::unexpected(reader.error()));
      }
      return reader->read(
          daemon::workspace_read_request{.path_ = request->path_, .offset_ = request->offset_, .length_ = request->length_},
          limits);
    });
    if (!read) {
      // The class only: a failure names no path and no content.
      const auto name = daemon::workspace_read_failure_name(read.error().classification_);
      co_return refusal(std::format("workspace_read.{}", name), std::format("the read was refused: {}", name));
    }
    co_return activity::execution_result{
        .status_        = activity::execution_status::succeeded,
        .result_json_   = std::move(read->canonical_json_),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

} // namespace

auto parse_request(std::string_view input_json) -> std::expected<read_request, std::string> {
  auto document = etc::json::document::parse(input_json);
  if (!document) {
    return std::unexpected(std::string{"filesystem.workspace.read input is not valid JSON"});
  }
  auto object = document->root().get_object();
  if (!object) {
    return std::unexpected(std::string{"filesystem.workspace.read input must be a JSON object"});
  }
  for (const auto& member : *object) {
    if (std::ranges::find(request_keys, member.key_) == request_keys.end()) {
      return std::unexpected(std::format("unknown key '{}' in filesystem.workspace.read input", member.key_));
    }
  }
  const auto member_of = [&](std::string_view key) -> std::optional<etc::json::value> {
    for (const auto& member : *object) {
      if (member.key_ == key) {
        return member.value_;
      }
    }
    return std::nullopt;
  };
  read_request request;
  for (const auto& [key, target] :
       {std::pair{std::string_view{"workspace"}, &request.workspace_id_}, std::pair{std::string_view{"path"}, &request.path_}}) {
    const auto                 value = member_of(key);
    std::optional<std::string> text;
    if (value) {
      if (auto found = value->get<std::string>(); found) {
        text = std::move(*found);
      }
    }
    if (!text || text->empty()) {
      return std::unexpected(std::format("filesystem.workspace.read requires a non-empty string '{}'", key));
    }
    *target = std::move(*text);
  }
  if (const auto offset = member_of("offset")) {
    const auto number = offset->get<std::int64_t>();
    if (!number || *number < 0) {
      return std::unexpected(std::string{"filesystem.workspace.read 'offset' must be a non-negative integer"});
    }
    request.offset_ = static_cast<std::uint64_t>(*number);
  }
  if (const auto length = member_of("length")) {
    const auto number = length->get<std::int64_t>();
    if (!number || *number < 0) {
      return std::unexpected(std::string{"filesystem.workspace.read 'length' must be a non-negative integer"});
    }
    request.length_ = static_cast<std::uint64_t>(*number);
  }
  return request;
}

auto descriptor() -> extension::activity_descriptor {
  return extension::activity_descriptor{
      .namespace_               = "filesystem",
      .name_                    = "workspace.read",
      .contract_version_        = 1,
      .input_schema_digest_     = crypto::sha256_hex(input_schema),
      .result_schema_digest_    = crypto::sha256_hex(result_schema),
      .result_nullable_         = false,
      .effect_                  = store::activity_effect::idempotent,
      .required_capabilities_   = {std::string(capability)},
      .max_concurrent_attempts_ = 4,
  };
}

auto extension_factory(handler_settings settings) -> extension::activity_factory {
  auto shared = std::make_shared<const handler_settings>(std::move(settings));
  return [shared]() -> std::unique_ptr<extension::activity_handler> { return std::make_unique<read_handler>(shared); };
}

} // namespace centurion::workspace_activity
