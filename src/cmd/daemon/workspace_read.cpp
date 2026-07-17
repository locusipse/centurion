module;

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.daemon.workspace_read;

import std;

namespace centurion::daemon {
namespace {

class file_descriptor {
  int _value{-1};

public:
  explicit file_descriptor(int value = -1) noexcept : _value(value) {
  }

  ~file_descriptor() {
    if (_value >= 0)
      ::close(_value);
  }

  file_descriptor(file_descriptor&& other) noexcept : _value(std::exchange(other._value, -1)) {
  }

  auto operator=(file_descriptor&& other) noexcept -> file_descriptor& {
    if (this != &other) {
      if (_value >= 0)
        ::close(_value);
      _value = std::exchange(other._value, -1);
    }
    return *this;
  }

  file_descriptor(const file_descriptor&)                    = delete;
  auto operator=(const file_descriptor&) -> file_descriptor& = delete;

  [[nodiscard]] auto get() const noexcept -> int {
    return _value;
  }

  [[nodiscard]] auto release() noexcept -> int {
    return std::exchange(_value, -1);
  }
};

constexpr auto sha256_constants =
    std::array{0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
               0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
               0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
               0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
               0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
               0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
               0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
               0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

auto sha256(std::string_view input) -> std::string {
  auto       bytes     = std::vector<std::uint8_t>(input.begin(), input.end());
  const auto bit_count = static_cast<std::uint64_t>(bytes.size()) * 8U;
  bytes.push_back(0x80U);
  while (bytes.size() % 64U != 56U)
    bytes.push_back(0U);
  for (int shift = 56; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(bit_count >> shift));
  auto hash = std::array{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  for (std::size_t block = 0; block < bytes.size(); block += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16U; ++index) {
      const auto offset = block + index * 4U;
      words[index]      = (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
                          (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
                          (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) | bytes[offset + 3U];
    }
    for (std::size_t index = 16U; index < words.size(); ++index) {
      const auto sigma0 = std::rotr(words[index - 15U], 7) ^ std::rotr(words[index - 15U], 18) ^ (words[index - 15U] >> 3U);
      const auto sigma1 = std::rotr(words[index - 2U], 17) ^ std::rotr(words[index - 2U], 19) ^ (words[index - 2U] >> 10U);
      words[index]      = words[index - 16U] + sigma0 + words[index - 7U] + sigma1;
    }
    auto [a, b, c, d, e, f, g, h] = hash;
    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto sum1       = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const auto choose     = (e & f) ^ (~e & g);
      const auto temporary1 = h + sum1 + choose + sha256_constants[index] + words[index];
      const auto sum0       = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
      const auto majority   = (a & b) ^ (a & c) ^ (b & c);
      const auto temporary2 = sum0 + majority;
      h                     = g;
      g                     = f;
      f                     = e;
      e                     = d + temporary1;
      d                     = c;
      c                     = b;
      b                     = a;
      a                     = temporary1 + temporary2;
    }
    for (std::size_t index = 0; index < hash.size(); ++index)
      hash[index] += std::array{a, b, c, d, e, f, g, h}[index];
  }
  return std::format("{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}", hash[0], hash[1], hash[2], hash[3], hash[4], hash[5],
                     hash[6], hash[7]);
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto normalize_relative_path(std::string_view input, std::uint64_t maximum_bytes)
    -> std::expected<std::pair<std::string, std::vector<std::string>>, workspace_read_failure> {
  if (input.empty() || input.contains('\0') || input.contains('\\') || !valid_utf8(input) || input.starts_with('/'))
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::invalid_path});
  std::vector<std::string> components;
  std::size_t              normalized_size{};
  auto                     remaining = input;
  while (!remaining.empty()) {
    const auto separator = remaining.find('/');
    const auto component = remaining.substr(0, separator);
    if (component == "..")
      return std::unexpected(workspace_read_failure{workspace_read_failure_class::invalid_path});
    if (!component.empty() && component != ".") {
      const auto separator_bytes = components.empty() ? 0U : 1U;
      if (component.size() > maximum_bytes || normalized_size > maximum_bytes - component.size() ||
          separator_bytes > maximum_bytes - normalized_size - component.size())
        return std::unexpected(workspace_read_failure{workspace_read_failure_class::path_too_long});
      normalized_size += separator_bytes + component.size();
      components.emplace_back(component);
    }
    if (separator == std::string_view::npos)
      break;
    remaining.remove_prefix(separator + 1U);
  }
  if (components.empty())
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::invalid_path});
  std::string normalized = components.front();
  for (std::size_t index = 1; index < components.size(); ++index)
    normalized += '/' + components[index];
  if (normalized.size() > maximum_bytes)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::path_too_long});
  return std::pair{std::move(normalized), std::move(components)};
}

auto open_retrying(const char* path, int flags) noexcept -> int {
  int descriptor;
  do {
    descriptor = ::open(path, flags);
  } while (descriptor < 0 && errno == EINTR);
  return descriptor;
}

auto openat_retrying(int parent, const char* path, int flags) noexcept -> int {
  int descriptor;
  do {
    descriptor = ::openat(parent, path, flags);
  } while (descriptor < 0 && errno == EINTR);
  return descriptor;
}

auto classify_open_failure(int parent, const std::string& component, int failure) -> workspace_read_failure_class {
  if (failure == ENOENT)
    return workspace_read_failure_class::not_found;
  if (failure == EACCES || failure == EPERM)
    return workspace_read_failure_class::permission_denied;
  if (failure == ELOOP)
    return workspace_read_failure_class::symlink_rejected;
  if (failure == ENOTDIR) {
    struct stat metadata{};
    if (::fstatat(parent, component.c_str(), &metadata, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(metadata.st_mode))
      return workspace_read_failure_class::symlink_rejected;
    return workspace_read_failure_class::not_regular;
  }
  struct stat metadata{};
  if (::fstatat(parent, component.c_str(), &metadata, AT_SYMLINK_NOFOLLOW) == 0) {
    if (S_ISLNK(metadata.st_mode))
      return workspace_read_failure_class::symlink_rejected;
    if (!S_ISREG(metadata.st_mode))
      return workspace_read_failure_class::not_regular;
  }
  return workspace_read_failure_class::io_failure;
}

auto base64(std::string_view bytes) -> std::string {
  constexpr auto alphabet = std::string_view{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
  std::string    result;
  result.reserve(((bytes.size() + 2U) / 3U) * 4U);
  for (std::size_t index = 0; index < bytes.size(); index += 3U) {
    const auto first  = static_cast<unsigned char>(bytes[index]);
    const auto second = index + 1U < bytes.size() ? static_cast<unsigned char>(bytes[index + 1U]) : 0U;
    const auto third  = index + 2U < bytes.size() ? static_cast<unsigned char>(bytes[index + 2U]) : 0U;
    const auto value  = (static_cast<std::uint32_t>(first) << 16U) | (static_cast<std::uint32_t>(second) << 8U) | third;
    result.push_back(alphabet[(value >> 18U) & 0x3fU]);
    result.push_back(alphabet[(value >> 12U) & 0x3fU]);
    result.push_back(index + 1U < bytes.size() ? alphabet[(value >> 6U) & 0x3fU] : '=');
    result.push_back(index + 2U < bytes.size() ? alphabet[value & 0x3fU] : '=');
  }
  return result;
}

auto json_string(std::string_view value) -> std::string {
  constexpr auto digits = std::string_view{"0123456789abcdef"};
  std::string    result;
  result.reserve(value.size() + 2U);
  result.push_back('"');
  for (const auto character : value) {
    const auto byte = static_cast<unsigned char>(character);
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (byte < 0x20U) {
        result += "\\u00";
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0fU]);
      } else {
        result.push_back(character);
      }
    }
  }
  result.push_back('"');
  return result;
}

auto canonical_result_json(const workspace_read_result& result) -> std::string {
  const auto requested_length = result.requested_length_ ? std::to_string(*result.requested_length_) : std::string{"null"};
  return std::format(
      "{{\"actual_length\":{},\"actual_offset\":{},\"content\":{},\"content_encoding\":\"{}\","
      "\"normalized_path\":{},\"requested_length\":{},\"requested_offset\":{},\"sha256\":\"{}\",\"truncated\":{}}}",
      result.actual_length_, result.actual_offset_, json_string(result.content_),
      workspace_read_content_encoding_name(result.content_encoding_), json_string(result.normalized_path_), requested_length,
      result.requested_offset_, result.sha256_, result.truncated_ ? "true" : "false");
}

auto execution_event(workspace_read_execution_status status) -> workspace_read_event_status {
  switch (status) {
  case workspace_read_execution_status::succeeded:
    return workspace_read_event_status::succeeded;
  case workspace_read_execution_status::failed:
    return workspace_read_event_status::failed;
  case workspace_read_execution_status::cancelled:
    return workspace_read_event_status::cancelled;
  case workspace_read_execution_status::deadline_exceeded:
    return workspace_read_event_status::deadline_exceeded;
  case workspace_read_execution_status::saturated:
    return workspace_read_event_status::saturated;
  case workspace_read_execution_status::stopped:
    return workspace_read_event_status::stopped;
  case workspace_read_execution_status::stale:
    return workspace_read_event_status::stale;
  }
  std::unreachable();
}

class workspace_read_execution_state : public std::enable_shared_from_this<workspace_read_execution_state> {
  workspace_read_execution_request                         _request;
  workspace_read_operation                                 _operation;
  workspace_read_telemetry_sink                            _telemetry;
  workspace_read_clock                                     _clock;
  std::chrono::steady_clock::time_point                    _submitted_at;
  mutable std::mutex                                       _mutex;
  std::coroutine_handle<>                                  _continuation;
  async::executor*                                         _continuation_executor{};
  async::blocking_executor*                                _blocking_executor{};
  std::optional<std::stop_callback<std::function<void()>>> _cancellation;
  std::optional<async::timer_registration>                 _deadline;
  std::optional<async::timer_registration>                 _admission_retry;
  std::chrono::steady_clock::time_point                    _admission_deadline;
  std::optional<workspace_read_execution_result>           _candidate;
  std::optional<workspace_read_execution_status>           _control;
  bool                                                     _resume_scheduled{};
  bool                                                     _consumed{};
  bool                                                     _late_emitted{};

  auto schedule_resume_locked() -> bool {
    if (_resume_scheduled || _consumed)
      return false;
    _resume_scheduled = true;
    return true;
  }

  auto post_resume() -> void {
    const auto continuation = _continuation;
    _continuation_executor->post([continuation] { continuation.resume(); });
  }

  auto cancel_admission_retry() -> void {
    std::optional<async::timer_registration> retry;
    {
      std::scoped_lock lock(_mutex);
      if (_admission_retry) {
        retry.emplace(std::move(*_admission_retry));
        _admission_retry.reset();
      }
    }
    if (retry)
      retry->cancel();
  }

  auto cancel_timers() -> void {
    std::optional<async::timer_registration> deadline;
    std::optional<async::timer_registration> retry;
    {
      std::scoped_lock lock(_mutex);
      if (_deadline) {
        deadline.emplace(std::move(*_deadline));
        _deadline.reset();
      }
      if (_admission_retry) {
        retry.emplace(std::move(*_admission_retry));
        _admission_retry.reset();
      }
    }
    if (deadline)
      deadline->cancel();
    if (retry)
      retry->cancel();
  }

  auto result_for(workspace_read_execution_status status) const -> workspace_read_execution_result {
    return workspace_read_execution_result{
        .status_     = status,
        .attempt_id_ = _request.attempt_id_,
        .generation_ = _request.generation_,
        .result_     = std::nullopt,
        .failure_    = std::nullopt,
        .retryable_  = status == workspace_read_execution_status::saturated,
    };
  }

  auto emit(workspace_read_event_status status, const workspace_read_execution_result* result = nullptr) const noexcept -> void {
    if (!_telemetry)
      return;
    const auto               elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(_clock() - _submitted_at);
    workspace_read_telemetry event{
        .logical_call_id_ = _request.logical_call_id_,
        .attempt_id_      = _request.attempt_id_,
        .workspace_id_    = _request.workspace_id_,
        .generation_      = _request.generation_,
        .path_sha256_     = sha256(_request.read_.path_),
        .status_          = status,
        .failure_         = result && result->failure_ ? std::optional{result->failure_->classification_} : std::nullopt,
        .byte_count_      = result && result->result_ ? std::optional{result->result_->actual_length_} : std::nullopt,
        .latency_ms_      = elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U,
        .retryable_       = result && result->retryable_,
    };
    try {
      _telemetry(event);
    } catch (...) {
    }
  }

  auto control(workspace_read_execution_status status) -> void {
    bool                                       resume{};
    std::optional<workspace_read_event_status> late;
    workspace_read_execution_result            late_result = result_for(status);
    {
      std::scoped_lock lock(_mutex);
      if (_consumed)
        return;
      if (!_control || status == workspace_read_execution_status::cancelled) {
        _control = status;
      }
      if (_candidate && !_late_emitted &&
          (_candidate->status_ == workspace_read_execution_status::succeeded ||
           _candidate->status_ == workspace_read_execution_status::failed)) {
        late = _candidate->status_ == workspace_read_execution_status::succeeded ? workspace_read_event_status::late_success
                                                                                 : workspace_read_event_status::late_failure;
        late_result   = *_candidate;
        _late_emitted = true;
      }
      resume = schedule_resume_locked();
    }
    cancel_timers();
    if (late)
      emit(*late, std::addressof(late_result));
    if (resume)
      post_resume();
  }

  auto attempt_admission() -> void {
    {
      std::scoped_lock lock(_mutex);
      if (_control || _consumed)
        return;
    }
    if (_continuation_executor->now() >= _admission_deadline) {
      control(workspace_read_execution_status::saturated);
      return;
    }

    const auto state  = shared_from_this();
    const auto status = _blocking_executor->try_post([state] { state->run(); });
    if (status == async::schedule_status::accepted) {
      cancel_admission_retry();
      emit(workspace_read_event_status::queued);
      return;
    }
    if (status == async::schedule_status::stopped) {
      control(workspace_read_execution_status::stopped);
      return;
    }

    const auto now = _continuation_executor->now();
    if (now >= _admission_deadline) {
      control(workspace_read_execution_status::saturated);
      return;
    }
    constexpr auto retry_interval = std::chrono::milliseconds(1);
    auto           retry_at       = std::min(now + retry_interval, _admission_deadline);
    constexpr auto clock_tick     = std::chrono::steady_clock::duration{1};
    if (retry_at == _admission_deadline && _admission_deadline - now > clock_tick)
      retry_at -= clock_tick;
    const auto weak         = weak_from_this();
    auto       registration = _continuation_executor->try_post_at(retry_at, [weak] {
      if (auto state = weak.lock()) {
        {
          std::scoped_lock lock(state->_mutex);
          state->_admission_retry.reset();
        }
        state->attempt_admission();
      }
    });
    if (!registration) {
      control(registration.error() == async::schedule_status::stopped ? workspace_read_execution_status::stopped
                                                                      : workspace_read_execution_status::saturated);
      return;
    }
    bool cancel{};
    {
      std::scoped_lock lock(_mutex);
      cancel = _control.has_value() || _consumed;
      if (!cancel)
        _admission_retry = std::move(*registration);
    }
    if (cancel)
      registration->cancel();
  }

public:
  workspace_read_execution_state(workspace_read_execution_request request, workspace_read_operation operation,
                                 workspace_read_telemetry_sink telemetry, workspace_read_clock clock)
      : _request(std::move(request)), _operation(std::move(operation)), _telemetry(std::move(telemetry)),
        _clock(std::move(clock)), _submitted_at(_clock()) {
  }

  auto arm(std::coroutine_handle<> continuation, async::executor& executor, async::blocking_executor& blocking_executor,
           std::stop_token token) -> void {
    _continuation          = continuation;
    _continuation_executor = std::addressof(executor);
    _blocking_executor     = std::addressof(blocking_executor);
    _admission_deadline    = executor.now() + _request.limits_.blocking_queue_admission_;
    const auto weak        = weak_from_this();
    _cancellation.emplace(token, std::function<void()>([weak] {
                            if (auto state = weak.lock()) {
                              state->_request.fence_->cancel(state->_request.attempt_id_, state->_request.generation_);
                              state->control(workspace_read_execution_status::cancelled);
                            }
                          }));
    if (!token.stop_requested()) {
      auto registration = executor.try_post_at(executor.now() + _request.limits_.read_deadline_, [weak] {
        if (auto state = weak.lock()) {
          state->_request.fence_->cancel(state->_request.attempt_id_, state->_request.generation_);
          state->control(workspace_read_execution_status::deadline_exceeded);
        }
      });
      if (registration) {
        bool cancel{};
        {
          std::scoped_lock lock(_mutex);
          cancel = _control.has_value() || _consumed;
          if (!cancel)
            _deadline = std::move(*registration);
        }
        if (cancel)
          registration->cancel();
      }
    }
    attempt_admission();
  }

  auto run() -> void {
    if (!_request.fence_->accepts(_request.attempt_id_, _request.generation_)) {
      control(_request.fence_->cancelled(_request.attempt_id_, _request.generation_) ? workspace_read_execution_status::cancelled
                                                                                     : workspace_read_execution_status::stale);
      return;
    }
    emit(workspace_read_event_status::started);
    auto                            outcome = _operation(*_request.reader_, _request.read_, _request.limits_);
    workspace_read_execution_result candidate{
        .status_     = outcome ? workspace_read_execution_status::succeeded : workspace_read_execution_status::failed,
        .attempt_id_ = _request.attempt_id_,
        .generation_ = _request.generation_,
        .result_     = outcome ? std::optional{std::move(*outcome)} : std::nullopt,
        .failure_    = outcome ? std::nullopt : std::optional{outcome.error()},
        .retryable_  = false,
    };

    bool                        resume{};
    bool                        emit_late{};
    workspace_read_event_status late_status{};
    {
      std::scoped_lock lock(_mutex);
      if (_control || !_request.fence_->accepts(_request.attempt_id_, _request.generation_)) {
        const auto fenced = _control.value_or(_request.fence_->cancelled(_request.attempt_id_, _request.generation_)
                                                  ? workspace_read_execution_status::cancelled
                                                  : workspace_read_execution_status::stale);
        if (!_late_emitted) {
          _late_emitted = true;
          emit_late     = true;
          late_status   = candidate.status_ == workspace_read_execution_status::succeeded
                              ? workspace_read_event_status::late_success
                              : workspace_read_event_status::late_failure;
        }
        if (!_control)
          _control = fenced;
      } else {
        _candidate = candidate;
      }
      resume = schedule_resume_locked();
    }
    cancel_timers();
    if (emit_late)
      emit(late_status, std::addressof(candidate));
    if (resume)
      post_resume();
  }

  auto consume() -> workspace_read_execution_result {
    workspace_read_execution_result result = result_for(workspace_read_execution_status::stopped);
    bool                            emit_late{};
    workspace_read_execution_result late_result = result;
    workspace_read_event_status     late_status{};
    {
      std::scoped_lock lock(_mutex);
      _consumed = true;
      if (_control) {
        result = result_for(*_control);
        if (_candidate && !_late_emitted &&
            (_candidate->status_ == workspace_read_execution_status::succeeded ||
             _candidate->status_ == workspace_read_execution_status::failed)) {
          late_result   = *_candidate;
          late_status   = _candidate->status_ == workspace_read_execution_status::succeeded
                              ? workspace_read_event_status::late_success
                              : workspace_read_event_status::late_failure;
          _late_emitted = true;
          emit_late     = true;
        }
      } else if (!_request.fence_->accepts(_request.attempt_id_, _request.generation_)) {
        result = result_for(_request.fence_->cancelled(_request.attempt_id_, _request.generation_)
                                ? workspace_read_execution_status::cancelled
                                : workspace_read_execution_status::stale);
      } else if (_candidate) {
        result = std::move(*_candidate);
      }
    }
    cancel_timers();
    emit(execution_event(result.status_), std::addressof(result));
    if (emit_late)
      emit(late_status, std::addressof(late_result));
    return result;
  }
};

class workspace_read_awaitable {
  async::blocking_executor*                       _executor;
  std::shared_ptr<workspace_read_execution_state> _state;

public:
  workspace_read_awaitable(async::blocking_executor& executor, std::shared_ptr<workspace_read_execution_state> state)
      : _executor(std::addressof(executor)), _state(std::move(state)) {
  }

  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  template <typename Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    const auto state    = _state;
    const auto executor = _executor;
    state->arm(continuation, continuation.promise().current_executor(), *executor, continuation.promise().stop_token());
  }

  auto await_resume() -> workspace_read_execution_result {
    return _state->consume();
  }
};

} // namespace

auto workspace_read_failure_name(workspace_read_failure_class value) noexcept -> std::string_view {
  switch (value) {
  case workspace_read_failure_class::invalid_path:
    return "invalid_path";
  case workspace_read_failure_class::path_too_long:
    return "path_too_long";
  case workspace_read_failure_class::range_out_of_bounds:
    return "range_out_of_bounds";
  case workspace_read_failure_class::root_unavailable:
    return "root_unavailable";
  case workspace_read_failure_class::not_found:
    return "not_found";
  case workspace_read_failure_class::permission_denied:
    return "permission_denied";
  case workspace_read_failure_class::symlink_rejected:
    return "symlink_rejected";
  case workspace_read_failure_class::not_regular:
    return "not_regular";
  case workspace_read_failure_class::io_failure:
    return "io_failure";
  case workspace_read_failure_class::result_too_large:
    return "result_too_large";
  }
  std::unreachable();
}

auto workspace_read_content_encoding_name(workspace_read_content_encoding value) noexcept -> std::string_view {
  switch (value) {
  case workspace_read_content_encoding::utf8:
    return "utf8";
  case workspace_read_content_encoding::base64:
    return "base64";
  }
  std::unreachable();
}

workspace_read_fence::workspace_read_fence(std::string attempt_id, std::uint64_t generation)
    : _attempt_id(std::move(attempt_id)), _generation(generation) {
}

auto workspace_read_fence::accepts(std::string_view attempt_id, std::uint64_t generation) const -> bool {
  std::scoped_lock lock(_mutex);
  return !_cancelled && _attempt_id == attempt_id && _generation == generation;
}

auto workspace_read_fence::cancel(std::string_view attempt_id, std::uint64_t generation) -> bool {
  std::scoped_lock lock(_mutex);
  if (_cancelled || _attempt_id != attempt_id || _generation != generation)
    return false;
  _cancelled = true;
  ++_generation;
  return true;
}

auto workspace_read_fence::supersede(std::string_view attempt_id, std::uint64_t generation, std::string next_attempt_id) -> bool {
  std::scoped_lock lock(_mutex);
  if (_cancelled || _attempt_id != attempt_id || _generation != generation || next_attempt_id.empty())
    return false;
  _attempt_id = std::move(next_attempt_id);
  ++_generation;
  return true;
}

auto workspace_read_fence::cancelled(std::string_view attempt_id, std::uint64_t generation) const -> bool {
  std::scoped_lock lock(_mutex);
  return _cancelled && _attempt_id == attempt_id && _generation == generation + 1U;
}

auto workspace_read_execution_status_name(workspace_read_execution_status value) noexcept -> std::string_view {
  switch (value) {
  case workspace_read_execution_status::succeeded:
    return "succeeded";
  case workspace_read_execution_status::failed:
    return "failed";
  case workspace_read_execution_status::cancelled:
    return "cancelled";
  case workspace_read_execution_status::deadline_exceeded:
    return "deadline_exceeded";
  case workspace_read_execution_status::saturated:
    return "saturated";
  case workspace_read_execution_status::stopped:
    return "stopped";
  case workspace_read_execution_status::stale:
    return "stale";
  }
  std::unreachable();
}

auto workspace_read_event_status_name(workspace_read_event_status value) noexcept -> std::string_view {
  switch (value) {
  case workspace_read_event_status::queued:
    return "queued";
  case workspace_read_event_status::started:
    return "started";
  case workspace_read_event_status::succeeded:
    return "succeeded";
  case workspace_read_event_status::failed:
    return "failed";
  case workspace_read_event_status::cancelled:
    return "cancelled";
  case workspace_read_event_status::deadline_exceeded:
    return "deadline_exceeded";
  case workspace_read_event_status::saturated:
    return "saturated";
  case workspace_read_event_status::stopped:
    return "stopped";
  case workspace_read_event_status::stale:
    return "stale";
  case workspace_read_event_status::late_success:
    return "late_success";
  case workspace_read_event_status::late_failure:
    return "late_failure";
  }
  std::unreachable();
}

auto workspace_read_telemetry_json(const workspace_read_telemetry& value) -> std::string {
  const auto failure = value.failure_ ? json_string(workspace_read_failure_name(*value.failure_)) : std::string{"null"};
  const auto bytes   = value.byte_count_ ? std::to_string(*value.byte_count_) : std::string{"null"};
  return std::format("{{\"attempt_id\":{},\"byte_count\":{},\"failure_class\":{},\"generation\":{},\"latency_ms\":{},"
                     "\"logical_call_id\":{},\"path_sha256\":{},\"retryable\":{},\"status\":{},\"tool_name\":"
                     "\"workspace.read_file.v1\",\"tool_version\":1,\"workspace_id\":{}}}",
                     json_string(value.attempt_id_), bytes, failure, value.generation_, value.latency_ms_,
                     json_string(value.logical_call_id_), json_string(value.path_sha256_), value.retryable_ ? "true" : "false",
                     json_string(workspace_read_event_status_name(value.status_)), json_string(value.workspace_id_));
}

workspace_read_runtime::workspace_read_runtime(async::blocking_executor& executor, workspace_read_telemetry_sink telemetry,
                                               workspace_read_operation operation, workspace_read_clock clock)
    : _executor(std::addressof(executor)), _operation(std::move(operation)), _telemetry(std::move(telemetry)),
      _clock(std::move(clock)) {
  if (!_operation) {
    _operation = [](const workspace_file_reader& reader, const workspace_read_request& request,
                    const store::workspace_read_tool_limits& limits) { return reader.read(request, limits); };
  }
  if (!_clock)
    _clock = [] { return std::chrono::steady_clock::now(); };
}

auto workspace_read_runtime::execute(workspace_read_execution_request request) const
    -> async::task<workspace_read_execution_result> {
  if (!request.reader_ || !request.fence_) {
    co_return workspace_read_execution_result{
        .status_     = workspace_read_execution_status::failed,
        .attempt_id_ = std::move(request.attempt_id_),
        .generation_ = request.generation_,
        .result_     = std::nullopt,
        .failure_    = workspace_read_failure{workspace_read_failure_class::root_unavailable},
        .retryable_  = false,
    };
  }
  auto state = std::make_shared<workspace_read_execution_state>(std::move(request), _operation, _telemetry, _clock);
  co_return co_await workspace_read_awaitable(*_executor, std::move(state));
}

workspace_file_reader::workspace_file_reader(int root_descriptor) noexcept : _root_descriptor(root_descriptor) {
}

workspace_file_reader::~workspace_file_reader() {
  if (_root_descriptor >= 0)
    ::close(_root_descriptor);
}

workspace_file_reader::workspace_file_reader(workspace_file_reader&& other) noexcept
    : _root_descriptor(std::exchange(other._root_descriptor, -1)) {
}

auto workspace_file_reader::operator=(workspace_file_reader&& other) noexcept -> workspace_file_reader& {
  if (this != &other) {
    if (_root_descriptor >= 0)
      ::close(_root_descriptor);
    _root_descriptor = std::exchange(other._root_descriptor, -1);
  }
  return *this;
}

auto workspace_file_reader::open_root(const std::filesystem::path& root)
    -> std::expected<workspace_file_reader, workspace_read_failure> {
  const auto& native = root.native();
  if (native.empty() || native.contains('\0'))
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::root_unavailable});
  const auto descriptor = open_retrying(native.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    const auto  failure = errno;
    struct stat metadata{};
    const auto  root_is_symlink =
        (failure == ELOOP || failure == ENOTDIR) && ::lstat(native.c_str(), &metadata) == 0 && S_ISLNK(metadata.st_mode);
    const auto classification = root_is_symlink                         ? workspace_read_failure_class::symlink_rejected
                                : failure == EACCES || failure == EPERM ? workspace_read_failure_class::permission_denied
                                                                        : workspace_read_failure_class::root_unavailable;
    return std::unexpected(workspace_read_failure{classification});
  }
  return workspace_file_reader(descriptor);
}

auto normalize_workspace_read_request(const workspace_read_request& request, const store::workspace_read_tool_limits& limits)
    -> std::expected<store::workspace_read_arguments, workspace_read_failure> {
  if (limits.maximum_path_bytes_ == 0U || limits.maximum_read_bytes_ == 0U)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::range_out_of_bounds});
  auto normalized = normalize_relative_path(request.path_, limits.maximum_path_bytes_);
  if (!normalized)
    return std::unexpected(normalized.error());
  if ((request.length_ && *request.length_ > limits.maximum_read_bytes_) ||
      request.offset_ > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) ||
      (request.length_ && *request.length_ > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - request.offset_) ||
      limits.maximum_read_bytes_ > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::range_out_of_bounds});
  return store::workspace_read_arguments{
      .normalized_path_ = std::move(normalized->first),
      .offset_          = request.offset_,
      .length_          = request.length_,
  };
}

auto workspace_file_reader::read(const workspace_read_request& request, const store::workspace_read_tool_limits& limits) const
    -> std::expected<workspace_read_result, workspace_read_failure> {
  if (_root_descriptor < 0 || limits.maximum_path_bytes_ == 0U || limits.maximum_read_bytes_ == 0U ||
      limits.maximum_result_bytes_ == 0U)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::root_unavailable});
  auto arguments = normalize_workspace_read_request(request, limits);
  if (!arguments)
    return std::unexpected(arguments.error());
  auto normalized = normalize_relative_path(arguments->normalized_path_, limits.maximum_path_bytes_);
  if (!normalized)
    return std::unexpected(normalized.error());
  const auto& [normalized_path, components] = *normalized;
  int             parent                    = _root_descriptor;
  file_descriptor opened_directory;
  for (std::size_t index = 0; index + 1U < components.size(); ++index) {
    const auto descriptor = openat_retrying(parent, components[index].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor < 0)
      return std::unexpected(workspace_read_failure{classify_open_failure(parent, components[index], errno)});
    opened_directory = file_descriptor(descriptor);
    parent           = opened_directory.get();
  }
  const auto final_descriptor =
      openat_retrying(parent, components.back().c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (final_descriptor < 0)
    return std::unexpected(workspace_read_failure{classify_open_failure(parent, components.back(), errno)});
  file_descriptor file(final_descriptor);
  struct stat     metadata{};
  if (::fstat(file.get(), &metadata) != 0)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::io_failure});
  if (!S_ISREG(metadata.st_mode))
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::not_regular});
  if (metadata.st_size < 0)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::io_failure});

  const auto file_size     = static_cast<std::uint64_t>(metadata.st_size);
  const auto actual_offset = std::min(request.offset_, file_size);
  const auto remaining     = file_size - actual_offset;
  const auto requested     = request.length_.value_or(limits.maximum_read_bytes_);
  const auto target        = std::min(remaining, requested);
  if (actual_offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - target)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::range_out_of_bounds});

  std::string raw(static_cast<std::size_t>(target), '\0');
  std::size_t total{};
  while (total < raw.size()) {
    const auto count = ::pread(file.get(), raw.data() + total, raw.size() - total,
                               static_cast<off_t>(actual_offset + static_cast<std::uint64_t>(total)));
    if (count < 0) {
      if (errno == EINTR)
        continue;
      return std::unexpected(workspace_read_failure{workspace_read_failure_class::io_failure});
    }
    if (count == 0)
      break;
    total += static_cast<std::size_t>(count);
  }
  raw.resize(total);

  const auto            content_is_utf8 = valid_utf8(raw);
  workspace_read_result result{
      .normalized_path_  = normalized_path,
      .requested_offset_ = request.offset_,
      .requested_length_ = request.length_,
      .actual_offset_    = actual_offset,
      .actual_length_    = static_cast<std::uint64_t>(raw.size()),
      .truncated_        = !request.length_ && remaining > target,
      .content_encoding_ = content_is_utf8 ? workspace_read_content_encoding::utf8 : workspace_read_content_encoding::base64,
      .content_          = content_is_utf8 ? raw : base64(raw),
      .sha256_           = sha256(raw),
      .canonical_json_   = {},
  };
  result.canonical_json_ = canonical_result_json(result);
  if (result.canonical_json_.size() > limits.maximum_result_bytes_)
    return std::unexpected(workspace_read_failure{workspace_read_failure_class::result_too_large});
  return result;
}

} // namespace centurion::daemon
