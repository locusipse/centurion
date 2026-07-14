module;

#include <cstdlib>
extern "C" {
#include <lauxlib.h>
#include <lua.h>
}
#include <simdjson.h>

module centurion.lua;

import centurion.async;
import centurion.store;
import centurion.workflow;
import std;

namespace centurion::lua {
namespace {

static_assert(LUA_VERSION_NUM == 505, "centurion.lua must be built against Lua 5.5");

constexpr auto hook_granularity   = std::uint64_t{1000};
constexpr auto workflow_hash_seed = 0x43454E54U;

struct allocator_state {
  std::size_t used_{};
  std::size_t limit_{};
};

struct evaluation_state {
  std::uint64_t                             remaining_instructions_{};
  std::string_view                          input_json_;
  std::span<const store::activity>          activities_;
  std::vector<workflow::activity_command>   replayed_commands_;
  std::optional<workflow::activity_command> activity_;
  std::optional<std::string>                result_json_;
  std::optional<std::string>                error_json_;
};

int activity_boundary_sentinel;
int activity_failure_sentinel;
int invalid_history_sentinel;

constexpr auto sha256_constants = std::array{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

auto sha256(std::string_view input) -> std::string {
  std::vector<std::uint8_t> bytes(input.begin(), input.end());
  const auto                bit_length = static_cast<std::uint64_t>(bytes.size()) * 8U;
  bytes.push_back(0x80U);
  while ((bytes.size() % 64U) != 56U) {
    bytes.push_back(0U);
  }
  for (auto shift = 56; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<std::uint8_t>(bit_length >> static_cast<unsigned>(shift)));
  }

  std::array state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  for (std::size_t offset = 0; offset < bytes.size(); offset += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16U; ++index) {
      const auto base = offset + index * 4U;
      words[index]    = (static_cast<std::uint32_t>(bytes[base]) << 24U) | (static_cast<std::uint32_t>(bytes[base + 1U]) << 16U) |
                        (static_cast<std::uint32_t>(bytes[base + 2U]) << 8U) | static_cast<std::uint32_t>(bytes[base + 3U]);
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
      const auto s0 = std::rotr(words[index - 15U], 7) ^ std::rotr(words[index - 15U], 18) ^ (words[index - 15U] >> 3U);
      const auto s1 = std::rotr(words[index - 2U], 17) ^ std::rotr(words[index - 2U], 19) ^ (words[index - 2U] >> 10U);
      words[index]  = words[index - 16U] + s0 + words[index - 7U] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto sum1       = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const auto choose     = (e & f) ^ ((~e) & g);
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
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }
  return std::format("{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}", state[0], state[1], state[2], state[3], state[4],
                     state[5], state[6], state[7]);
}

auto limited_allocate(void* context, void* memory, std::size_t old_size, std::size_t new_size) noexcept -> void* {
  auto& allocator = *static_cast<allocator_state*>(context);
  if (!memory) {
    old_size = 0;
  }
  if (new_size == 0) {
    std::free(memory);
    allocator.used_ -= std::min(allocator.used_, old_size);
    return nullptr;
  }
  const auto growth = new_size > old_size ? new_size - old_size : 0U;
  if (growth > allocator.limit_ - std::min(allocator.limit_, allocator.used_)) {
    return nullptr;
  }
  auto* resized = std::realloc(memory, new_size);
  if (resized) {
    allocator.used_ -= std::min(allocator.used_, old_size);
    allocator.used_ += new_size;
  }
  return resized;
}

auto current_evaluation(lua_State* state) noexcept -> evaluation_state& {
  return **static_cast<evaluation_state**>(lua_getextraspace(state));
}

auto instruction_hook(lua_State* state, lua_Debug*) -> void {
  auto& evaluation = current_evaluation(state);
  if (evaluation.remaining_instructions_ <= hook_granularity) {
    luaL_error(state, "workflow instruction limit exceeded");
    return;
  }
  evaluation.remaining_instructions_ -= hook_granularity;
}

auto complete_workflow(lua_State* state) -> int {
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "workflow.complete may be called only once");
  }
  std::size_t length{};
  const auto* result = luaL_checklstring(state, 1, &length);
  evaluation.result_json_.emplace(result, length);
  return 0;
}

auto workflow_input(lua_State* state) -> int {
  const auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  lua_pushlstring(state, evaluation.input_json_.data(), evaluation.input_json_.size());
  return 1;
}

auto stop_evaluation(lua_State* state, int& sentinel) -> int {
  lua_pushlightuserdata(state, std::addressof(sentinel));
  return lua_error(state);
}

auto run_activity(lua_State* state) -> int {
  auto&       evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "workflow.activity cannot be called after workflow.complete");
  }
  std::size_t command_key_length{};
  std::size_t activity_type_length{};
  std::size_t input_length{};
  const auto* command_key   = luaL_checklstring(state, 1, &command_key_length);
  const auto* activity_type = luaL_checklstring(state, 2, &activity_type_length);
  const auto* input         = luaL_checklstring(state, 3, &input_length);
  if (command_key_length == 0U || activity_type_length == 0U) {
    return luaL_error(state, "workflow.activity requires non-empty command key and activity type");
  }
  std::string           input_json(input, input_length);
  simdjson::dom::parser parser;
  if (parser.parse(input_json).error()) {
    return luaL_error(state, "workflow.activity input must be valid JSON");
  }
  workflow::activity_command command{
      .command_key_                = std::string(command_key, command_key_length),
      .activity_type_              = std::string(activity_type, activity_type_length),
      .effect_                     = store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = std::move(input_json),
      .input_sha256_               = sha256(std::string_view(input, input_length)),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
  };
  const auto ordinal = evaluation.replayed_commands_.size();
  if (ordinal >= evaluation.activities_.size()) {
    evaluation.activity_ = std::move(command);
    return stop_evaluation(state, activity_boundary_sentinel);
  }

  const auto& recorded = evaluation.activities_[ordinal];
  evaluation.replayed_commands_.push_back(std::move(command));
  if (recorded.status_ == store::activity_status::completed && recorded.result_json_) {
    lua_pushlstring(state, recorded.result_json_->data(), recorded.result_json_->size());
    return 1;
  }
  if (recorded.status_ == store::activity_status::failed || recorded.status_ == store::activity_status::cancelled ||
      recorded.status_ == store::activity_status::abandoned) {
    evaluation.error_json_ = recorded.error_json_.value_or(
        R"json({"code":"activity_failed","message":"Durable activity did not complete","retryable":false})json");
    return stop_evaluation(state, activity_failure_sentinel);
  }
  evaluation.error_json_ =
      R"json({"code":"invalid_activity_history","message":"Workflow resumed before its activity was terminal","retryable":false})json";
  return stop_evaluation(state, invalid_history_sentinel);
}

auto failure_result(std::string_view code, std::vector<workflow::activity_command> replayed_commands = {},
                    std::optional<std::string> error_json = std::nullopt) -> workflow::evaluation_result {
  return workflow::evaluation_result{
      .status_      = workflow::evaluation_status::failed,
      .result_json_ = std::nullopt,
      .error_json_  = error_json.value_or(
          std::format(R"json({{"code":"{}","message":"Lua workflow evaluation failed","retryable":false}})json", code)),
      .replayed_commands_ = std::move(replayed_commands),
      .activity_          = std::nullopt,
  };
}

auto evaluate(workflow::evaluation_context context, host_api api, sandbox_limits limits) -> workflow::evaluation_result {
  allocator_state allocation{.limit_ = limits.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return failure_result("lua_memory_limit");
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  evaluation_state                                  execution{
      .remaining_instructions_ = limits.instructions_,
      .input_json_             = context.run_.input_json_,
      .activities_             = context.activities_,
      .replayed_commands_      = {},
      .activity_               = std::nullopt,
      .result_json_            = std::nullopt,
      .error_json_             = std::nullopt,
  };
  *static_cast<evaluation_state**>(lua_getextraspace(state)) = std::addressof(execution);
  lua_sethook(state, instruction_hook, LUA_MASKCOUNT, static_cast<int>(hook_granularity));

  lua_createtable(state, 0, api == host_api::durable_v1 ? 3 : 1);
  lua_pushlightuserdata(state, std::addressof(execution));
  lua_pushcclosure(state, complete_workflow, 1);
  lua_setfield(state, -2, "complete");
  if (api == host_api::durable_v1) {
    lua_pushlightuserdata(state, std::addressof(execution));
    lua_pushcclosure(state, workflow_input, 1);
    lua_setfield(state, -2, "input");
    lua_pushlightuserdata(state, std::addressof(execution));
    lua_pushcclosure(state, run_activity, 1);
    lua_setfield(state, -2, "activity");
  }
  lua_setglobal(state, "workflow");

  const auto load_status =
      luaL_loadbufferx(state, context.definition_.source_.data(), context.definition_.source_.size(), "workflow", "t");
  if (load_status != LUA_OK) {
    return failure_result(load_status == LUA_ERRMEM ? "lua_memory_limit" : "invalid_workflow_source");
  }
  const auto runtime_status = lua_pcall(state, 0, 0, 0);
  if (runtime_status != LUA_OK) {
    if (lua_islightuserdata(state, -1)) {
      auto* sentinel = lua_touserdata(state, -1);
      if (sentinel == std::addressof(activity_boundary_sentinel)) {
        return workflow::evaluation_result{
            .status_            = workflow::evaluation_status::schedule_activity,
            .result_json_       = std::nullopt,
            .error_json_        = std::nullopt,
            .replayed_commands_ = std::move(execution.replayed_commands_),
            .activity_          = std::move(execution.activity_),
        };
      }
      if (sentinel == std::addressof(activity_failure_sentinel) || sentinel == std::addressof(invalid_history_sentinel)) {
        return failure_result("activity_failed", std::move(execution.replayed_commands_), std::move(execution.error_json_));
      }
    }
    return failure_result(runtime_status == LUA_ERRMEM ? "lua_memory_limit" : "lua_runtime_error",
                          std::move(execution.replayed_commands_));
  }
  if (!execution.result_json_) {
    return failure_result("workflow_incomplete", std::move(execution.replayed_commands_));
  }
  simdjson::dom::parser parser;
  if (parser.parse(*execution.result_json_).error()) {
    return failure_result("invalid_workflow_result", std::move(execution.replayed_commands_));
  }
  return workflow::evaluation_result{
      .status_            = workflow::evaluation_status::completed,
      .result_json_       = std::move(execution.result_json_),
      .error_json_        = std::nullopt,
      .replayed_commands_ = std::move(execution.replayed_commands_),
      .activity_          = std::nullopt,
  };
}

} // namespace

auto language_version() noexcept -> std::string_view {
  return "5.5";
}

auto engine_version(host_api api) noexcept -> std::string_view {
  return api == host_api::completion_v0 ? "lua-5.5" : "lua-5.5-v1";
}

auto make_evaluator(sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  return make_evaluator(host_api::completion_v0, limits);
}

auto make_evaluator(host_api api, sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  if (limits.memory_bytes_ < 64U * 1024U || limits.instructions_ < hook_granularity) {
    return std::unexpected("Lua sandbox requires at least 64 KiB and at least 1000 instructions");
  }
  return workflow::evaluator([api, limits](workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
    co_await async::reschedule();
    co_return evaluate(std::move(context), api, limits);
  });
}

} // namespace centurion::lua
