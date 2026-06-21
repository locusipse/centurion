export module centurion.engine;

import std;

export namespace centurion {

// A single agent session tracked by the engine.
class session {
  std::string _id;

public:
  session() = default;
  explicit session(std::string id) : _id(std::move(id)) {}

  [[nodiscard]] auto id() const -> std::string_view { return _id; }
};

// Core engine: owns and drives agent sessions. A pure module, consumed by the
// daemon and CLI.
class engine {
public:
  engine() = default;
};

}  // namespace centurion
