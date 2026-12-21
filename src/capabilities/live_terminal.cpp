/// @file
/// @brief Contains the live registry and enforces bounded, authorized views.
module centurion.capabilities.live_terminal;

import std;
import centurion.engine.crypto;

namespace centurion::capabilities::live_terminal {
namespace {

constexpr std::size_t   max_sessions     = 256;
constexpr std::size_t   max_screen_bytes = 64 * 1024;
constexpr std::uint16_t max_dimension    = 512;

auto valid_identity(std::string_view value) -> bool {
  return !value.empty() && value.size() <= 128 && std::ranges::all_of(value, [](char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_' ||
           ch == '.';
  });
}

auto valid_screen(screen const& frame) -> bool {
  if (!frame.columns_ || !frame.rows_ || frame.columns_ > max_dimension || frame.rows_ > max_dimension ||
      frame.text_.size() > max_screen_bytes) {
    return false;
  }
  for (auto index = std::size_t{0}; index < frame.text_.size();) {
    auto const lead = static_cast<unsigned char>(frame.text_[index++]);
    if (lead < 0x80) {
      if ((lead < 0x20 && lead != '\n') || lead == 0x7f) {
        return false;
      }
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) {
      return false;
    }
    auto const extra = lead < 0xe0 ? 1U : lead < 0xf0 ? 2U : 3U;
    if (frame.text_.size() - index < extra) {
      return false;
    }
    auto const next = static_cast<unsigned char>(frame.text_[index]);
    if ((lead == 0xc2 && next < 0xa0) || (lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
        (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90)) {
      return false;
    }
    for (auto offset = 0U; offset < extra; ++offset) {
      if ((static_cast<unsigned char>(frame.text_[index++]) & 0xc0U) != 0x80U) {
        return false;
      }
    }
  }
  return true;
}

struct active {
  attempt               owner_;
  bool                  allow_content_;
  std::uint64_t         revision_{};
  std::optional<screen> frame_{};
};

} // namespace

/// @cond implementation
struct registry_state {
  std::mutex                                 mutex_;
  std::map<std::string, active, std::less<>> entries_;
};
/// @endcond

registration::registration(std::shared_ptr<registry_state> const& state, std::string id) : _state(state), _id(std::move(id)) {
}

registration::registration(registration&&) noexcept = default;

auto registration::operator=(registration&& other) noexcept -> registration& {
  if (this != &other) {
    reset();
    _state = std::move(other._state);
    _id    = std::move(other._id);
  }
  return *this;
}

registration::~registration() {
  reset();
}

auto registration::id() const noexcept -> std::string_view {
  return _id;
}

auto registration::publish(screen frame) const -> bool {
  auto state = _state.lock();
  if (!state || !valid_screen(frame)) {
    return false;
  }
  auto const lock = std::lock_guard(state->mutex_);
  auto const item = state->entries_.find(_id);
  if (item == state->entries_.end() || !item->second.allow_content_) {
    return false;
  }
  auto& current = item->second;
  if (current.frame_ == frame) {
    return true;
  }
  if (current.revision_ == std::numeric_limits<std::uint64_t>::max()) {
    return false;
  }
  current.frame_ = std::move(frame);
  ++current.revision_;
  return true;
}

void registration::withdraw() const noexcept {
  if (auto state = _state.lock()) {
    auto const lock = std::lock_guard(state->mutex_);
    if (auto const item = state->entries_.find(_id); item != state->entries_.end()) {
      item->second.frame_.reset();
    }
  }
}

void registration::reset() noexcept {
  if (auto state = _state.lock()) {
    auto const lock = std::lock_guard(state->mutex_);
    state->entries_.erase(_id);
  }
  _state.reset();
  _id.clear();
}

registry::registry(authorize policy) : _state(std::make_shared<registry_state>()), _authorize(std::move(policy)) {
}

auto registry::permission(std::string_view principal, std::string_view run) const noexcept -> access {
  if (principal.empty() || !_authorize) {
    return access::denied;
  }
  try {
    auto const result = _authorize(principal, run);
    return result == access::metadata || result == access::screen ? result : access::denied;
  } catch (...) {
    return access::denied;
  }
}

auto registry::activate(attempt owner, bool allow_content) -> std::optional<registration> {
  if (!valid_identity(owner.run_) || !valid_identity(owner.activity_) || !valid_identity(owner.attempt_)) {
    return std::nullopt;
  }
  auto       id   = engine::crypto::random_hex_token();
  auto const lock = std::lock_guard(_state->mutex_);
  if (_state->entries_.size() >= max_sessions ||
      !_state->entries_.try_emplace(id, active{.owner_ = std::move(owner), .allow_content_ = allow_content}).second) {
    return std::nullopt;
  }
  return registration(_state, std::move(id));
}

auto registry::list(std::string_view principal, filter selection) const -> std::vector<entry> {
  auto found = std::vector<entry>{};
  {
    auto const lock = std::lock_guard(_state->mutex_);
    for (auto const& [id, session] : _state->entries_) {
      auto const& owner = session.owner_;
      if ((selection.run_.empty() || owner.run_ == selection.run_) &&
          (selection.attempt_.empty() || owner.attempt_ == selection.attempt_)) {
        found.push_back({.session_ = id, .owner_ = owner});
      }
    }
  }
  std::erase_if(found, [&](entry const& item) { return permission(principal, item.owner_.run_) == access::denied; });
  auto const lock = std::lock_guard(_state->mutex_);
  std::erase_if(found, [&](entry const& item) { return !_state->entries_.contains(item.session_); });
  return found;
}

auto registry::read(std::string_view principal, std::string_view id, std::uint64_t revision) const -> snapshot {
  auto run = std::string{};
  {
    auto const lock = std::lock_guard(_state->mutex_);
    auto const item = _state->entries_.find(id);
    if (item == _state->entries_.end()) {
      return {};
    }
    run = item->second.owner_.run_;
  }
  auto const allowed = permission(principal, run);
  if (allowed == access::denied) {
    return {};
  }
  auto const lock = std::lock_guard(_state->mutex_);
  auto const item = _state->entries_.find(id);
  if (item == _state->entries_.end() || item->second.owner_.run_ != run) {
    return {};
  }
  auto const& current = item->second;
  if (!current.allow_content_ || allowed != access::screen) {
    return {.state_ = availability::withheld};
  }
  if (!current.frame_) {
    return {.state_ = availability::waiting};
  }
  if (revision == current.revision_) {
    return {.state_ = availability::unchanged, .revision_ = revision};
  }
  return {.state_ = availability::ready, .revision_ = current.revision_, .screen_ = current.frame_};
}

} // namespace centurion::capabilities::live_terminal
