/**
 * @file
 * @brief Implements the terminal TUI orchestration loop.
 *
 * The runtime coordinates the console controller, linked run observers, state reducer, controls, themes, and renderer
 * while serializing cross-thread events into one terminal-owned loop.
 * @see centurion.cli.tui_runtime
 * @see centurion.cli.tui_state
 */
module;

#include "ingress.hpp"

module centurion.cli.tui_runtime;

import centurion.cli.console_controller;
import centurion.cli.linked_run_observers;
import centurion.cli.tui_controls;
import centurion.cli.tui_state;
import centurion.cli.tui_theme;
import centurion.cli.tui_view;
import centurion.config;
import std;

namespace centurion::cli {
namespace {

struct controller_event_queue {
  std::mutex                       mutex_;
  std::deque<tui_controller_event> events_;

  auto push(tui_controller_event event) -> void {
    const std::scoped_lock lock(mutex_);
    events_.push_back(std::move(event));
  }

  auto pop() -> std::optional<tui_controller_event> {
    const std::scoped_lock lock(mutex_);
    if (events_.empty()) {
      return std::nullopt;
    }
    auto event = std::move(events_.front());
    events_.pop_front();
    return event;
  }
};

auto runtime_error(std::string message) -> ingress_error {
  return {.code_ = ingress_error_code::internal, .message_ = std::move(message)};
}

auto tui_selection(const console_model_selection_view& selection) -> tui_model_selection {
  return {
      .revision_ = selection.revision_, .mode_ = selection.mode_, .provider_ = selection.provider_, .model_ = selection.model_};
}

auto read_model_catalog(console_controller& controller, std::uint64_t operation_id,
                        const std::function<void(const tui_model_catalog_page_event&)>& observer = {})
    -> std::expected<tui_model_catalog_projection, ingress_error> {
  tui_state staging;
  staging = reduce_tui_state(
      staging, tui_model_operation_started_event{.operation_id_ = operation_id, .kind_ = tui_model_operation_kind::load_catalog});
  std::string page_token;
  for (std::size_t page_count = 0; page_count < maximum_tui_model_catalog_pages; ++page_count) {
    auto page = controller.model_catalog_page(page_token);
    if (!page) {
      return std::unexpected(std::move(page.error()));
    }
    tui_model_catalog_page_event event{.operation_id_          = operation_id,
                                       .page_token_            = std::move(page->page_token_),
                                       .next_page_token_       = std::move(page->next_page_token_),
                                       .rows_                  = {},
                                       .snapshot_key_          = std::move(page->snapshot_key_),
                                       .catalog_sequence_      = page->catalog_revision_,
                                       .availability_evidence_ = std::move(page->availability_evidence_)};
    event.rows_.reserve(page->models_.size());
    for (auto& model : page->models_) {
      event.rows_.push_back({.provider_           = std::move(model.provider_),
                             .model_              = std::move(model.model_),
                             .state_              = std::move(model.state_),
                             .reason_             = std::move(model.reason_),
                             .selection_eligible_ = model.selection_eligible_});
    }
    page_token = event.next_page_token_;
    staging    = reduce_tui_state(staging, event);
    if (staging.daemon_.model_picker_.status_ == tui_model_picker_status::error) {
      return std::unexpected(runtime_error(staging.daemon_.model_picker_.error_.value_or("invalid daemon model catalog")));
    }
    if (observer) {
      observer(event);
    }
    if (page_token.empty()) {
      return staging.daemon_.model_picker_.visible_catalog_;
    }
  }
  return std::unexpected(runtime_error("daemon model catalog exceeded the TUI page bound"));
}

auto read_model_picker(console_controller& controller, std::uint64_t operation_id)
    -> std::expected<tui_model_rehydrated_event, ingress_error> {
  auto catalog = read_model_catalog(controller, operation_id);
  if (!catalog) {
    return std::unexpected(std::move(catalog.error()));
  }
  auto selection = controller.current_model_selection();
  if (!selection) {
    return std::unexpected(std::move(selection.error()));
  }
  return tui_model_rehydrated_event{.catalog_ = std::move(*catalog), .selection_ = tui_selection(*selection)};
}

} // namespace

auto run_terminal_tui(const tui_runtime_options& options) -> std::expected<void, ingress_error> {
  console_controller commands(options.config_directory_);
  if (auto connected = commands.connect(); !connected) {
    return std::unexpected(std::move(connected.error()));
  }
  if (options.session_id_) {
    if (auto selected = commands.select_session(*options.session_id_); !selected) {
      return std::unexpected(std::move(selected.error()));
    }
  } else if (auto created = commands.create_session("terminal TUI"); !created) {
    return std::unexpected(std::move(created.error()));
  }
  if (auto sessions = commands.list_sessions(); !sessions) {
    return std::unexpected(std::move(sessions.error()));
  }

  auto initial_models = read_model_picker(commands, 1U);
  if (!initial_models) {
    return std::unexpected(std::move(initial_models.error()));
  }

  controller_event_queue            events;
  std::mutex                        selection_mutex;
  auto                              selected_session = *commands.state().session_id_;
  std::shared_ptr<std::stop_source> active_watch;
  std::stop_source                  lifetime;
  std::atomic<bool>                 follower_healthy{true};
  std::atomic<std::uint64_t>        model_cursor{initial_models->catalog_.catalog_sequence_};

  auto publish_snapshot = [&events](const console_controller& controller) {
    events.push(tui_console_snapshot_event{.state_ = controller.state()});
  };
  auto publish_error = [&events](const ingress_error& error) {
    events.push(tui_controller_error_event{.message_ = error.message_});
  };

  std::jthread follower([&](std::stop_token thread_stop) {
    while (!thread_stop.stop_requested() && !lifetime.get_token().stop_requested()) {
      std::string session;
      auto        watch_stop = std::make_shared<std::stop_source>();
      {
        const std::scoped_lock lock(selection_mutex);
        session      = selected_session;
        active_watch = watch_stop;
      }

      console_controller watcher(options.config_directory_);
      auto               ready = watcher.connect();
      if (ready) {
        ready = watcher.select_session(session);
      }
      if (ready) {
        if (auto sessions = watcher.list_sessions(); !sessions) {
          ready = std::unexpected(std::move(sessions.error()));
        }
      }
      if (!ready) {
        publish_error(ready.error());
        follower_healthy.store(false);
      } else {
        follower_healthy.store(true);
        linked_run_observers run_followers(
            options.config_directory_, session,
            [&events](const console_run_status_view& status) { events.push(tui_run_status_event{.status_ = status}); },
            [&publish_error](std::string_view, const ingress_error& error) { publish_error(error); });
        publish_snapshot(watcher);
        run_followers.observe(watcher.state());
        const auto followed        = watcher.follow({}, watch_stop->get_token(), [&](const console_entry_view&) {
          if (auto sessions = watcher.list_sessions(); !sessions) {
            publish_error(sessions.error());
          }
          publish_snapshot(watcher);
          run_followers.observe(watcher.state());
        });
        const auto stopped_locally = watch_stop->stop_requested();
        watch_stop->request_stop();
        run_followers.stop();
        if (!followed && !stopped_locally) {
          publish_error(followed.error());
          follower_healthy.store(false);
        }
      }

      {
        const std::scoped_lock lock(selection_mutex);
        if (active_watch == watch_stop) {
          active_watch.reset();
        }
      }
      if (!watch_stop->stop_requested()) {
        break;
      }
    }
  });

  std::jthread model_follower([&](std::stop_token thread_stop) {
    while (!thread_stop.stop_requested() && !lifetime.get_token().stop_requested()) {
      console_controller watcher(options.config_directory_);
      auto               connected = watcher.connect();
      if (!connected) {
        publish_error(connected.error());
      } else {
        const auto watched = watcher.watch_models(model_cursor.load(), false, lifetime.get_token(),
                                                  [&events, &model_cursor](std::uint64_t sequence) {
                                                    model_cursor.store(sequence);
                                                    events.push(tui_model_catalog_revision_event{.sequence_ = sequence});
                                                  });
        if (!watched && !lifetime.get_token().stop_requested()) {
          publish_error(watched.error());
        }
      }
      if (!thread_stop.stop_requested() && !lifetime.get_token().stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  });

  // Negotiate the workspace controls before the first snapshot so the projection
  // the TUI reducer gates its completions on is present from the opening frame
  // (task 5911). The reducer cannot perform a round trip itself, and
  // `refresh_workspace_controls` caches per connection, so this is the one place
  // the TUI can pay for the read. `commands` is never reconnected in this
  // function, so the negotiation holds for the life of the TUI; the follower
  // thread's own watcher never negotiates, and `apply_snapshot` retains this
  // advertisement across its unnegotiated snapshots rather than being clobbered
  // by them. Should `commands` ever gain a reconnect, its `connect` clears the
  // cache and the TUI fails closed on these two completions until the next
  // negotiation — the safe direction.
  static_cast<void>(commands.workspace_controls());
  tui_state initial;
  initial           = reduce_tui_state(initial, tui_console_snapshot_event{.state_ = commands.state()});
  initial           = reduce_tui_state(initial, *initial_models);
  const auto layout = config::resolve_paths(options.config_directory_);
  if (layout) {
    initial.presentation_.theme_id_ = load_tui_theme_id(layout->home_);
  }
  const auto reason = run_tui_event_loop(
      std::move(initial),
      {.cancellation_     = lifetime.get_token(),
       .connection_alive_ = [&follower_healthy] { return follower_healthy.load(); },
       .intent_sink_ =
           [&](const tui_controller_intent& intent) {
             std::expected<void, ingress_error> outcome;
             auto                               publish_command_snapshot = true;
             if (intent.kind_ == tui_intent_kind::submit_input) {
               outcome = commands.submit(intent.value_);
             } else if (intent.kind_ == tui_intent_kind::select_session) {
               outcome = commands.select_session(intent.value_);
               if (outcome) {
                 std::shared_ptr<std::stop_source> previous_watch;
                 {
                   const std::scoped_lock lock(selection_mutex);
                   selected_session = intent.value_;
                   previous_watch   = active_watch;
                 }
                 if (previous_watch) {
                   previous_watch->request_stop();
                 }
                 auto hydrated = read_model_picker(commands, commands.state().session_id_ ? intent.operation_id_ + 1U : 1U);
                 if (!hydrated) {
                   outcome = std::unexpected(std::move(hydrated.error()));
                 } else {
                   events.push(std::move(*hydrated));
                 }
               }
             } else if (intent.kind_ == tui_intent_kind::persist_theme) {
               publish_command_snapshot = false;
               if (!layout) {
                 events.push(tui_controller_error_event{
                     .message_ = std::format("could not resolve TUI settings: {}", layout.error().message())});
               } else if (auto saved = save_tui_theme_id(layout->home_, intent.value_); !saved) {
                 events.push(tui_controller_error_event{.message_ = saved.error()});
               }
             } else if (intent.kind_ == tui_intent_kind::load_models || intent.kind_ == tui_intent_kind::refresh_models) {
               publish_command_snapshot = false;
               if (intent.kind_ == tui_intent_kind::refresh_models) {
                 auto refreshed = commands.refresh_models();
                 if (!refreshed) {
                   outcome = std::unexpected(std::move(refreshed.error()));
                 }
               }
               if (outcome) {
                 auto catalog =
                     read_model_catalog(commands, intent.operation_id_, [&events](const auto& event) { events.push(event); });
                 if (!catalog) {
                   outcome = std::unexpected(std::move(catalog.error()));
                 }
               }
             } else if (intent.kind_ == tui_intent_kind::select_model) {
               publish_command_snapshot = false;
               auto selected            = commands.select_model(intent.expected_revision_, intent.provider_, intent.model_);
               if (!selected) {
                 outcome = std::unexpected(std::move(selected.error()));
               } else {
                 events.push(tui_model_selection_committed_event{.operation_id_ = intent.operation_id_,
                                                                 .selection_    = tui_selection(*selected)});
               }
             }
             if (!outcome) {
               if (intent.operation_id_ != 0U) {
                 events.push(tui_model_operation_error_event{.operation_id_ = intent.operation_id_,
                                                             .message_      = outcome.error().message_});
               } else {
                 publish_error(outcome.error());
               }
             } else if (publish_command_snapshot) {
               publish_snapshot(commands);
             }
           },
       .controller_event_source_ = [&events] { return events.pop(); }});

  lifetime.request_stop();
  std::shared_ptr<std::stop_source> final_watch;
  {
    const std::scoped_lock lock(selection_mutex);
    final_watch = active_watch;
  }
  if (final_watch) {
    final_watch->request_stop();
  }
  follower.request_stop();
  model_follower.request_stop();
  if (reason == tui_loop_exit_reason::connection_lost) {
    return std::unexpected(ingress_error{.code_ = ingress_error_code::internal, .message_ = "TUI lost the daemon connection"});
  }
  return {};
}

} // namespace centurion::cli
