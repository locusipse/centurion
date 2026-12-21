/// @file
/// @brief Implements the one-turn gate and handles refusals before forwarding inputs.
module centurion.capabilities.session_turn;

import centurion.engine.crypto;
import std;

namespace centurion::capabilities::session_turn {

gate::gate(std::string session, std::string turn, std::string prompt_sha256)
    : _session(std::move(session)), _turn(std::move(turn)), _prompt_sha256(std::move(prompt_sha256)) {
  if (_session.empty() || _turn.size() > 128 || _prompt_sha256.size() != 64 ||
      !std::ranges::all_of(_prompt_sha256, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) {
    _state = state::invalid_binding;
  }
}

auto gate::active() const noexcept -> bool {
  return _state < state::completed;
}

void gate::observe(observation event) {
  if (!active()) {
    return;
  }
  switch (event.kind_) {
  case kind::trust:
    _state = state::trust_blocked;
    return;
  case kind::permission:
    _state = state::permission_blocked;
    return;
  case kind::interrupt:
    _state = state::interrupted;
    return;
  default:
    break;
  }
  if (event.session_ != _session) {
    _state = state::session_mismatch;
    return;
  }
  switch (event.kind_) {
  case kind::session_start:
    _state = _state == state::waiting_for_session ? state::waiting_for_composer : state::unexpected_event;
    break;
  case kind::composer_ready:
    if (_state == state::waiting_for_composer) {
      _state = state::ready;
    } else if (_state == state::waiting_for_return) {
      _state = state::completed;
    }
    break;
  case kind::prompt_submitted:
    if (_state != state::waiting_for_submit) {
      _state = state::unexpected_event;
    } else if (event.turn_.empty() || event.turn_.size() > 128 || (!_turn.empty() && event.turn_ != _turn)) {
      _state = state::turn_mismatch;
    } else if (event.prompt_sha256_ != _prompt_sha256) {
      _state = state::prompt_mismatch;
    } else {
      if (_turn.empty()) {
        _turn = event.turn_;
      }
      _state = state::waiting_for_stop;
    }
    break;
  case kind::stop:
    if (_state != state::waiting_for_stop) {
      _state = state::unexpected_event;
    } else {
      _state = event.turn_ == _turn ? state::waiting_for_return : state::turn_mismatch;
    }
    break;
  default:
    _state = state::unexpected_event;
    break;
  }
}

auto gate::submit(std::string_view prompt, std::function<bool(std::string_view)> const& send) -> bool {
  if (!active()) {
    return false;
  }
  if (_state != state::ready) {
    _state = state::unexpected_event;
    return false;
  }
  if (engine::crypto::sha256_hex(prompt) != _prompt_sha256) {
    _state = state::prompt_mismatch;
    return false;
  }
  // The transport may synchronously deliver an observation. Record the send attempt first.
  _state = state::waiting_for_submit;
  try {
    if (send(prompt)) {
      return true;
    }
  } catch (...) {
    // A transport that threw may already have sent some bytes. Never send again.
  }
  if (active() || _state == state::completed) {
    _state = state::submission_unknown;
  }
  return false;
}

auto gate::status() const noexcept -> state {
  return _state;
}

} // namespace centurion::capabilities::session_turn
