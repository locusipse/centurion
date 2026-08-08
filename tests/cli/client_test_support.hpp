/**
 * @file
 * @brief Shares the few test helpers common to both CLI suites.
 *
 * The suites are split by what they need to run: `cli_engine_tests.cpp` drives the client engine against local fakes,
 * while `cli_tests.cpp` composes daemon-private seams and pseudo-terminals. Only helpers used by both belong here, and
 * only ones depending on neither a module import nor a daemon header, so this stays includable from either side.
 */
#pragma once

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstddef>
#include <mutex>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>

namespace {

/** @brief The 64-character hex bearer token both suites present to a loopback listener. */
constexpr std::string_view valid_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

class concurrency_detecting_buffer : public std::streambuf {
  std::atomic_flag  _writing = ATOMIC_FLAG_INIT;
  std::atomic<bool> _overlap{};
  std::mutex        _text_mutex;
  std::string       _text;

  auto append(const char* text, std::size_t size) -> void {
    if (_writing.test_and_set()) {
      _overlap = true;
    }
    std::this_thread::yield();
    {
      const std::scoped_lock lock(_text_mutex);
      _text.append(text, size);
    }
    _writing.clear();
  }

protected:
  auto xsputn(const char* text, std::streamsize size) -> std::streamsize override {
    append(text, static_cast<std::size_t>(size));
    return size;
  }

  auto overflow(int_type character) -> int_type override {
    if (!traits_type::eq_int_type(character, traits_type::eof())) {
      const auto byte = traits_type::to_char_type(character);
      append(&byte, 1);
    }
    return character;
  }

public:
  [[nodiscard]] auto overlap() const noexcept -> bool {
    return _overlap.load();
  }

  [[nodiscard]] auto text() -> std::string {
    const std::scoped_lock lock(_text_mutex);
    return _text;
  }
};


} // namespace
