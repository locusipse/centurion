/// @file
/// @brief The model override of a live eval.
module centurion.host.model_override;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;

namespace centurion::host::model_override {
namespace {

namespace cap  = engine::capability;
namespace json = engine::json;

class overriding final : public cap::capability {
  std::shared_ptr<cap::capability>                _inner;
  std::map<std::string, std::string, std::less<>> _models;

public:
  overriding(std::shared_ptr<cap::capability> inner, std::map<std::string, std::string, std::less<>> models)
      : _inner(std::move(inner)), _models(std::move(models)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _inner->descriptor();
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    auto const vendor = input.at_key("vendor").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const chosen = vendor ? _models.find(*vendor) : _models.end();
    if (chosen == _models.end() || !input.get_object()) {
      co_return co_await _inner->call(std::move(context), input, limits);
    }
    auto out = json::writer{};
    out.begin_object();
    for (auto const member : *input.get_object()) {
      if (member.key_ == "model") {
        out.key("model").value(std::string_view{chosen->second});
      } else {
        out.key(member.key_).value(member.value_);
      }
    }
    out.end_object();
    auto text     = out.finish();
    auto document = std::optional<json::document>{};
    if (text) {
      if (auto parsed = json::document::parse(*text)) {
        document = std::move(*parsed);
      }
    }
    if (!document) {
      co_return co_await _inner->call(std::move(context), input, limits);
    }
    co_return co_await _inner->call(std::move(context), document->root(), limits);
  }
};

} // namespace

auto wrap(std::shared_ptr<engine::capability::capability> inner, std::map<std::string, std::string, std::less<>> models)
    -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<overriding>(std::move(inner), std::move(models));
}

} // namespace centurion::host::model_override
