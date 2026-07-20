module;

#include <spdlog/spdlog.h>

module etc.log;

import etc.json;
import std;

namespace etc::log {
namespace {

// The module mirrors the level so sink delivery filters identically to the
// spdlog transport without querying it, and guards the sink so installation
// is serialized against delivery from logging threads.
std::atomic<level> current_level{level::info};
std::mutex sink_mutex;
std::function<void(record const&)> current_sink; // NOLINT(cert-err58-cpp)

auto to_spdlog(level severity) -> spdlog::level::level_enum {
  switch (severity) {
  case level::trace:
    return spdlog::level::trace;
  case level::debug:
    return spdlog::level::debug;
  case level::info:
    return spdlog::level::info;
  case level::warn:
    return spdlog::level::warn;
  case level::error:
    return spdlog::level::err;
  case level::critical:
    return spdlog::level::critical;
  }
  return spdlog::level::info;
}

} // namespace

auto set_level(level minimum) -> void {
  current_level.store(minimum, std::memory_order_relaxed);
  spdlog::set_level(to_spdlog(minimum));
}

auto set_sink(std::function<void(record const&)> sink) -> void {
  std::scoped_lock lock{sink_mutex};
  current_sink = std::move(sink);
}

auto emit(level severity, std::string_view message, std::span<field const> fields) -> void {
  if (severity < current_level.load(std::memory_order_relaxed)) {
    return;
  }
  if (fields.empty()) {
    spdlog::log(to_spdlog(severity), "{}", message);
  } else {
    // The transport line is a readable best effort: logfmt-style key=value
    // pairs after the message. The sink and to_json carry full fidelity.
    std::string line{message};
    for (auto const& attached : fields) {
      line.push_back(' ');
      line.append(attached.key_);
      line.push_back('=');
      std::visit([&line](auto const& value) { std::format_to(std::back_inserter(line), "{}", value); },
                 attached.value_);
    }
    spdlog::log(to_spdlog(severity), "{}", line);
  }
  // Copy the sink out under the lock and invoke it outside, so a sink that
  // itself logs (or replaces the sink) cannot re-enter the non-recursive
  // mutex, and other logging threads are never blocked behind a user callback.
  std::function<void(record const&)> sink_copy;
  {
    std::scoped_lock lock{sink_mutex};
    sink_copy = current_sink;
  }
  if (sink_copy) {
    sink_copy(record{.level_ = severity, .message_ = message, .fields_ = fields});
  }
}

auto emit(level severity, std::string_view message) -> void {
  emit(severity, message, {});
}

auto to_json(record const& observed) -> std::string {
  etc::json::writer writer;
  writer.begin_object();
  writer.key("level").value(level_name(observed.level_));
  writer.key("message").value(observed.message_);
  for (auto const& attached : observed.fields_) {
    writer.key(attached.key_);
    std::visit(
        [&writer](auto const& value) {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, double>) {
            // JSON has no non-finite numbers; the textual form in a string
            // loses less than dropping the record.
            if (!std::isfinite(value)) {
              writer.value(std::format("{}", value));
              return;
            }
          }
          writer.value(value);
        },
        attached.value_);
  }
  writer.end_object();
  auto text = writer.finish();
  return text ? std::move(*text) : std::string{};
}

} // namespace etc::log
