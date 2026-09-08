/**
 * @brief Bounded non-blocking handoff between an admitted application producer and gRPC I/O.
 *
 * Producers never wait for a slow client. The configured item and serialized-byte
 * ceilings refuse the first unsafe item; the owning service then returns its typed
 * durable cursor/offset so the client can resume without a delivery-state row.
 */
template <typename Item>
class bounded_stream_bridge {
  struct queued_item {
    Item        item_;
    std::size_t bytes_{};
  };

  std::mutex              _mutex;
  std::deque<queued_item> _items;
  std::size_t             _queued_bytes{};
  std::size_t             _maximum_items;
  std::size_t             _maximum_bytes;
  gate_outcome            _outcome{success_outcome()};
  std::stop_source        _stopped;
  std::coroutine_handle<> _waiter{};
  casync::executor*       _waiter_executor{};
  std::coroutine_handle<> _producer_waiter{};
  casync::executor*       _producer_waiter_executor{};
  std::coroutine_handle<> _call_waiter{};
  casync::executor*       _call_waiter_executor{};
  bool                    _closed{};
  bool                    _producer_completed{};
  bool                    _call_completed{};

  auto wake(std::coroutine_handle<> waiter, casync::executor* executor) -> void {
    if (waiter && executor != nullptr)
      executor->post([waiter] { waiter.resume(); });
  }

public:
  bounded_stream_bridge(std::size_t maximum_items, std::size_t maximum_bytes)
      : _maximum_items(maximum_items), _maximum_bytes(maximum_bytes) {
  }

  [[nodiscard]] auto push(Item item) -> bool {
    const auto              bytes = static_cast<std::size_t>(item.ByteSizeLong());
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (_stopped.stop_requested() || _closed || _items.size() >= _maximum_items || bytes > _maximum_bytes ||
          _queued_bytes > _maximum_bytes - bytes)
        return false;
      _items.push_back(queued_item{.item_ = std::move(item), .bytes_ = bytes});
      _queued_bytes += bytes;
      waiter   = std::exchange(_waiter, {});
      executor = std::exchange(_waiter_executor, nullptr);
    }
    wake(waiter, executor);
    return true;
  }

  auto close(gate_outcome outcome) -> void {
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (_closed)
        return;
      _outcome = std::move(outcome);
      _closed  = true;
      waiter   = std::exchange(_waiter, {});
      executor = std::exchange(_waiter_executor, nullptr);
    }
    wake(waiter, executor);
  }

  auto complete_producer(gate_outcome outcome) -> void {
    std::coroutine_handle<> item_waiter;
    casync::executor*       item_executor = nullptr;
    std::coroutine_handle<> producer_waiter;
    casync::executor*       producer_executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (!_closed) {
        _outcome      = std::move(outcome);
        _closed       = true;
        item_waiter   = std::exchange(_waiter, {});
        item_executor = std::exchange(_waiter_executor, nullptr);
      }
      _producer_completed = true;
      producer_waiter     = std::exchange(_producer_waiter, {});
      producer_executor   = std::exchange(_producer_waiter_executor, nullptr);
    }
    wake(item_waiter, item_executor);
    wake(producer_waiter, producer_executor);
  }

  auto complete_call() -> void {
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      _call_completed = true;
      waiter          = std::exchange(_call_waiter, {});
      executor        = std::exchange(_call_waiter_executor, nullptr);
    }
    wake(waiter, executor);
  }

  auto cancel() -> void {
    _stopped.request_stop();
    close(failure_outcome(cs::error(cs::error_code::cancelled, "gRPC stream consumer cancelled")));
  }

  [[nodiscard]] auto stop_token() const noexcept -> std::stop_token {
    return _stopped.get_token();
  }

  class next_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit next_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = !_owner->_items.empty() || _owner->_closed;
        if (!ready) {
          _owner->_waiter          = continuation;
          _owner->_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() -> std::expected<std::optional<Item>, gate_outcome> {
      std::scoped_lock lock(_owner->_mutex);
      if (!_owner->_items.empty()) {
        auto item = std::move(_owner->_items.front());
        _owner->_items.pop_front();
        _owner->_queued_bytes -= item.bytes_;
        return std::optional<Item>{std::move(item.item_)};
      }
      if (!_owner->_outcome.ok_)
        return std::unexpected(_owner->_outcome);
      return std::optional<Item>{};
    }
  };

  [[nodiscard]] auto next() -> next_awaitable {
    return next_awaitable(*this);
  }

  class producer_completion_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit producer_completion_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = _owner->_producer_completed;
        if (!ready) {
          _owner->_producer_waiter          = continuation;
          _owner->_producer_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() const noexcept -> void {
    }
  };

  [[nodiscard]] auto producer_completion() -> producer_completion_awaitable {
    return producer_completion_awaitable(*this);
  }

  class call_completion_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit call_completion_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = _owner->_call_completed;
        if (!ready) {
          _owner->_call_waiter          = continuation;
          _owner->_call_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() const noexcept -> void {
    }
  };

  [[nodiscard]] auto call_completion() -> call_completion_awaitable {
    return call_completion_awaitable(*this);
  }
};
