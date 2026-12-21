/// @file
/// @brief What a start chooses beyond its bundle.
module centurion.host.start_choices;

import std;
import centurion.engine.store;
import centurion.capabilities.agent_contract;
import centurion.capabilities.turn_contract;
import centurion.store;

namespace centurion::host::start_choices {
namespace {

constexpr auto vendors = std::array<std::string_view, 3>{"claude", "codex", "anthropic"};

auto is_vendor(std::string_view name) -> bool {
  return std::ranges::contains(vendors, name);
}

auto plain(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 128 && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

auto split(std::string_view text, char separator) -> std::vector<std::string_view> {
  auto out = std::vector<std::string_view>{};
  while (true) {
    auto const at = text.find(separator);
    out.push_back(text.substr(0, at));
    if (at == std::string_view::npos) {
      return out;
    }
    text.remove_prefix(at + 1);
  }
}

/// The models of one grant, by vendor.
struct granted {
  std::string_view                           capability_;
  capabilities::agent_contract::vendor_lists models_;
};

auto read_grants(std::span<engine::store::capability_grant const> grants) -> std::vector<granted> {
  auto out = std::vector<granted>{};
  for (auto const& grant : grants) {
    if (grant.capability_ == "agent.run") {
      if (auto limits = capabilities::agent_contract::validate_limits(grant.limits_json_)) {
        out.push_back({"agent.run", std::move(limits->models_)});
      }
    } else if (grant.capability_ == "turn.call") {
      if (auto limits = capabilities::turn_contract::validate_limits(grant.limits_json_)) {
        out.push_back({"turn.call", std::move(limits->models_)});
      }
    }
  }
  return out;
}

auto lists(granted const& grant, std::string_view vendor, std::string_view model) -> bool {
  return std::ranges::contains(capabilities::agent_contract::for_vendor(grant.models_, vendor), model);
}

} // namespace

auto add_model_choice(store::start_models& into, std::string_view text) -> std::expected<void, std::string> {
  for (auto const each : split(text, ',')) {
    auto const equals = each.find('=');
    if (equals == std::string_view::npos) {
      return std::unexpected(std::format("--model takes VENDOR=MODEL or OLD=MODEL, not '{}'", each.substr(0, 64)));
    }
    auto const name  = each.substr(0, equals);
    auto const model = each.substr(equals + 1);
    if (!plain(name) || !plain(model)) {
      return std::unexpected(
          std::format("--model '{}': names are letters, digits, '.', '_' and '-' only, at most 128 bytes", each.substr(0, 64)));
    }
    auto& target = is_vendor(name) ? into.vendors_ : into.models_;
    if (!target.emplace(std::string{name}, std::string{model}).second) {
      return std::unexpected(std::format("--model names {} twice", name));
    }
  }
  return {};
}

auto check_models_granted(store::start_models const& models, std::span<engine::store::capability_grant const> grants)
    -> std::expected<void, std::string> {
  auto const known = read_grants(grants);
  for (auto const& [vendor, model] : models.vendors_) {
    auto named = false;
    for (auto const& grant : known) {
      if (capabilities::agent_contract::for_vendor(grant.models_, vendor).empty()) {
        continue;
      }
      named = true;
      if (!lists(grant, vendor, model)) {
        return std::unexpected(
            std::format("--model {}={}: the model {} is not granted for the vendor {} by the bundle's {} grant", vendor, model,
                        model, vendor, grant.capability_));
      }
    }
    if (!named) {
      return std::unexpected(std::format("--model {}={}: no grant of the bundle names the vendor {}", vendor, model, vendor));
    }
  }
  for (auto const& [old_model, model] : models.models_) {
    auto named = false;
    for (auto const& grant : known) {
      for (auto const& [vendor, list] : grant.models_) {
        if (!std::ranges::contains(list, old_model)) {
          continue;
        }
        named = true;
        if (!std::ranges::contains(list, model)) {
          return std::unexpected(
              std::format("--model {}={}: the model {} is not granted for the vendor {} by the bundle's {} grant", old_model,
                          model, model, vendor, grant.capability_));
        }
      }
    }
    if (!named) {
      return std::unexpected(
          std::format("--model {}={}: no grant of the bundle names the model {}", old_model, model, old_model));
    }
  }
  return {};
}

/// What a reader holds: where to look, and what it has read.
struct reader::impl {
  where                                                                       where_; ///< Where to look.
  std::mutex                                                                  mutex_; ///< Guards `known_`.
  std::map<std::string, std::optional<store::start_choices_row>, std::less<>> known_; ///< What each root run's start chose.
};

reader::reader(where source) : _impl(std::make_shared<impl>(std::move(source))) {
}

auto reader::of_run(std::string_view root_run_id) const -> std::expected<std::optional<store::start_choices_row>, std::string> {
  auto const lock = std::scoped_lock{_impl->mutex_};
  if (auto const found = _impl->known_.find(root_run_id); found != _impl->known_.end()) {
    return found->second;
  }
  auto const& source    = _impl->where_;
  auto const  in_memory = source.engine_database_.string() == ":memory:" || source.engine_database_.string().starts_with("file:");
  if (in_memory || !source.store_file_) {
    return std::optional<store::start_choices_row>{};
  }
  auto database = engine::store::database::open(engine::store::options{.path_ = source.engine_database_, .create_ = false});
  if (!database) {
    return std::unexpected(std::string{database.error().message()});
  }
  auto const admission = engine::store::bundle_repository{*database}.admission(root_run_id);
  if (!admission) {
    return std::unexpected(std::string{admission.error().message()});
  }
  auto row = std::optional<store::start_choices_row>{};
  if (*admission) {
    auto opened = store::open_reader(*source.store_file_, source.identity_);
    if (!opened) {
      return std::unexpected(std::string{opened.error().message()});
    }
    if (*opened) {
      auto found = store::find_start_choices((*opened)->connection_, (*admission)->principal_, (*admission)->request_key_);
      if (!found) {
        return std::unexpected(std::string{found.error().message()});
      }
      row = std::move(*found);
    }
  }
  _impl->known_.emplace(std::string{root_run_id}, row);
  return row;
}

auto replacement(store::start_models const& models, std::string_view vendor, std::string_view model)
    -> std::optional<std::string_view> {
  if (auto const old = models.models_.find(model); old != models.models_.end()) {
    return std::string_view{old->second};
  }
  if (auto const by_vendor = models.vendors_.find(vendor); by_vendor != models.vendors_.end()) {
    return std::string_view{by_vendor->second};
  }
  return std::nullopt;
}

} // namespace centurion::host::start_choices
