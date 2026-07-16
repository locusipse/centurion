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

  controller_event_queue            events;
  std::mutex                        selection_mutex;
  auto                              selected_session = *commands.state().session_id_;
  std::shared_ptr<std::stop_source> active_watch;
  std::stop_source                  lifetime;
  std::atomic<bool>                 follower_healthy{true};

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

  tui_state initial;
  initial           = reduce_tui_state(initial, tui_console_snapshot_event{.state_ = commands.state()});
  const auto layout = config::resolve_paths(options.config_directory_);
  if (layout) {
    initial.presentation_.theme_id_ = load_tui_theme_id(layout->home_);
  }
  const auto reason =
      run_tui_event_loop(std::move(initial),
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
                                  }
                                } else if (intent.kind_ == tui_intent_kind::persist_theme) {
                                  publish_command_snapshot = false;
                                  if (!layout) {
                                    events.push(tui_controller_error_event{
                                        .message_ = std::format("could not resolve TUI settings: {}", layout.error().message())});
                                  } else if (auto saved = save_tui_theme_id(layout->home_, intent.value_); !saved) {
                                    events.push(tui_controller_error_event{.message_ = saved.error()});
                                  }
                                }
                                if (!outcome) {
                                  publish_error(outcome.error());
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
  if (reason == tui_loop_exit_reason::connection_lost) {
    return std::unexpected(ingress_error{.code_ = ingress_error_code::internal, .message_ = "TUI lost the daemon connection"});
  }
  return {};
}

} // namespace centurion::cli
