module;

#include <cstdlib>
extern "C" {
#include <lauxlib.h>
#include <lua.h>
}
#include <simdjson.h>

module centurion.lua;

import centurion.async;
import centurion.workflow;
import std;

namespace centurion::lua {
namespace {

static_assert(LUA_VERSION_NUM == 505, "centurion.lua must be built against Lua 5.5");

constexpr auto hook_granularity = std::uint64_t{1000};
constexpr auto workflow_hash_seed = 0x43454E54U;

struct allocator_state {
  std::size_t used_{};
  std::size_t limit_{};
};

struct evaluation_state {
  std::uint64_t              remaining_instructions_{};
  std::optional<std::string> result_json_;
};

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

auto failure_result(std::string_view code) -> workflow::evaluation_result {
  return workflow::evaluation_result{
      .status_      = workflow::evaluation_status::failed,
      .result_json_ = std::nullopt,
      .error_json_ = std::format(R"json({{"code":"{}","message":"Lua workflow evaluation failed","retryable":false}})json", code),
      .replayed_commands_ = {},
      .activity_          = std::nullopt,
  };
}

auto evaluate(std::string_view source, sandbox_limits limits) -> workflow::evaluation_result {
  allocator_state allocation{.limit_ = limits.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return failure_result("lua_memory_limit");
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  evaluation_state                                  execution{
      .remaining_instructions_ = limits.instructions_,
      .result_json_            = std::nullopt,
  };
  *static_cast<evaluation_state**>(lua_getextraspace(state)) = std::addressof(execution);
  lua_sethook(state, instruction_hook, LUA_MASKCOUNT, static_cast<int>(hook_granularity));

  lua_createtable(state, 0, 1);
  lua_pushlightuserdata(state, std::addressof(execution));
  lua_pushcclosure(state, complete_workflow, 1);
  lua_setfield(state, -2, "complete");
  lua_setglobal(state, "workflow");

  const auto load_status = luaL_loadbufferx(state, source.data(), source.size(), "workflow", "t");
  if (load_status != LUA_OK) {
    return failure_result(load_status == LUA_ERRMEM ? "lua_memory_limit" : "invalid_workflow_source");
  }
  const auto runtime_status = lua_pcall(state, 0, 0, 0);
  if (runtime_status != LUA_OK) {
    return failure_result(runtime_status == LUA_ERRMEM ? "lua_memory_limit" : "lua_runtime_error");
  }
  if (!execution.result_json_) {
    return failure_result("workflow_incomplete");
  }
  simdjson::dom::parser parser;
  if (parser.parse(*execution.result_json_).error()) {
    return failure_result("invalid_workflow_result");
  }
  return workflow::evaluation_result{
      .status_            = workflow::evaluation_status::completed,
      .result_json_       = std::move(execution.result_json_),
      .error_json_        = std::nullopt,
      .replayed_commands_ = {},
      .activity_          = std::nullopt,
  };
}

} // namespace

auto language_version() noexcept -> std::string_view {
  return "5.5";
}

auto make_evaluator(sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  if (limits.memory_bytes_ < 64U * 1024U || limits.instructions_ < hook_granularity) {
    return std::unexpected("Lua sandbox requires at least 64 KiB and at least 1000 instructions");
  }
  return workflow::evaluator([limits](workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
    co_await async::reschedule();
    co_return evaluate(context.definition_.source_, limits);
  });
}

} // namespace centurion::lua
