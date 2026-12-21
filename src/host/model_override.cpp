/// @file
/// @brief The model override.
module centurion.host.model_override;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.host.start_choices;
import centurion.store;

namespace centurion::host::model_override {
namespace {

namespace cap  = engine::capability;
namespace json = engine::json;

class overriding final : public centurion::capability::forwarding {
  chooser _models;

public:
  overriding(std::shared_ptr<centurion::capability::declared_capability> inner, chooser models)
      : forwarding(std::move(inner)), _models(std::move(models)) {
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    auto const chosen = _models(context);
    if (!chosen) {
      co_return std::unexpected(
          cap::capability_failure{.code_      = "start_choices_unavailable",
                                  .message_   = "the models the run's start chose could not be read: " + chosen.error(),
                                  .retryable_ = false});
    }
    if (!*chosen) {
      co_return co_await inner()->call(std::move(context), input, limits);
    }
    auto const rewritten = apply(**chosen, input);
    if (!rewritten) {
      co_return co_await inner()->call(std::move(context), input, limits);
    }
    co_return co_await inner()->call(std::move(context), rewritten->root(), limits);
  }
};

} // namespace

auto apply(store::start_models const& models, engine::json::value input) -> std::optional<engine::json::document> {
  if (models.empty() || !input.get_object()) {
    return std::nullopt;
  }
  auto const vendor = input.at_key("vendor").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto const model  = input.at_key("model").and_then([](json::value const& v) { return v.get<std::string>(); });
  if (!vendor || !model) {
    return std::nullopt;
  }
  auto const chosen = start_choices::replacement(models, *vendor, *model);
  if (!chosen || *chosen == *model) {
    return std::nullopt;
  }
  auto out = json::writer{};
  out.begin_object();
  for (auto const member : *input.get_object()) {
    if (member.key_ == "model") {
      out.key("model").value(*chosen);
    } else {
      out.key(member.key_).value(member.value_);
    }
  }
  out.end_object();
  auto text = out.finish();
  if (!text) {
    return std::nullopt;
  }
  auto parsed = json::document::parse(*text);
  return parsed ? std::optional<json::document>{std::move(*parsed)} : std::nullopt;
}

auto wrap(std::shared_ptr<capability::declared_capability> inner, std::map<std::string, std::string, std::less<>> models)
    -> std::shared_ptr<capability::declared_capability> {
  auto chosen     = store::start_models{};
  chosen.vendors_ = std::move(models);
  return wrap_chosen(std::move(inner),
                     [chosen = std::move(chosen)](cap::capability_context const&) { return std::optional{chosen}; });
}

auto wrap_chosen(std::shared_ptr<capability::declared_capability> inner, chooser models)
    -> std::shared_ptr<capability::declared_capability> {
  return std::make_shared<overriding>(std::move(inner), std::move(models));
}

} // namespace centurion::host::model_override
