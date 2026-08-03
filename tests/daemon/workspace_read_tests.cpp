/**
 * @file
 * @brief Verifies contained and bounded workspace file reads.
 *
 * The suite probes normalization, ranges, encodings, digests, symlink and traversal attacks, special files, cancellation,
 * queue limits, and root-descriptor containment in `centurion.daemon.workspace_read`.
 */
#include <catch2/catch_test_macros.hpp>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

import centurion.async;
import centurion.daemon.workspace_read;
import centurion.store;
import std;

namespace {

class read_workspace {
  std::filesystem::path _path;

public:
  explicit read_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("cwr-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~read_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _path;
  }

  auto write(std::string_view relative, std::string_view bytes) const -> void {
    const auto target = _path / relative;
    std::filesystem::create_directories(target.parent_path());
    std::ofstream stream(target, std::ios::binary | std::ios::trunc);
    REQUIRE(stream.is_open());
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(stream.good());
  }
};

class unix_socket_fixture {
  int                   _descriptor{-1};
  std::filesystem::path _path;

public:
  explicit unix_socket_fixture(std::filesystem::path path) : _path(std::move(path)) {
    _descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(_descriptor >= 0);
    const auto  native = _path.string();
    sockaddr_un address{};
    REQUIRE(native.size() < sizeof(address.sun_path));
    address.sun_family = AF_UNIX;
    std::ranges::copy(native, address.sun_path);
    REQUIRE(::bind(_descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  }

  ~unix_socket_fixture() {
    if (_descriptor >= 0)
      ::close(_descriptor);
  }
};

auto limits(std::uint64_t read_bytes = 256U * 1024U, std::uint64_t result_bytes = 384U * 1024U)
    -> centurion::store::workspace_read_tool_limits {
  auto value                  = centurion::store::workspace_read_tool_limits{};
  value.maximum_read_bytes_   = read_bytes;
  value.maximum_result_bytes_ = result_bytes;
  return value;
}

auto shared_reader(const read_workspace& workspace) -> std::shared_ptr<const centurion::daemon::workspace_file_reader> {
  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());
  return std::make_shared<centurion::daemon::workspace_file_reader>(std::move(*reader));
}

auto execution_request(const read_workspace& workspace, std::shared_ptr<centurion::daemon::workspace_read_fence> fence,
                       std::string path = "data.txt") -> centurion::daemon::workspace_read_execution_request {
  return centurion::daemon::workspace_read_execution_request{
      .logical_call_id_ = "019f0000-0000-7000-8000-000000000001",
      .attempt_id_      = "019f0000-0000-7000-8000-000000000002",
      .workspace_id_    = "019f0000-0000-7000-8000-000000000003",
      .generation_      = 1U,
      .reader_          = shared_reader(workspace),
      .read_            = {.path_ = std::move(path), .offset_ = 0U, .length_ = std::nullopt},
      .limits_          = limits(),
      .fence_           = std::move(fence),
  };
}

auto capture_execution(centurion::daemon::workspace_read_runtime&                         runtime,
                       centurion::daemon::workspace_read_execution_request                request,
                       std::optional<centurion::daemon::workspace_read_execution_result>& result)
    -> centurion::async::task<void> {
  result = co_await runtime.execute(std::move(request));
}

class telemetry_collector {
  mutable std::mutex                                       _mutex;
  std::condition_variable                                  _changed;
  std::vector<centurion::daemon::workspace_read_telemetry> _events;

public:
  auto record(const centurion::daemon::workspace_read_telemetry& event) -> void {
    {
      std::scoped_lock lock(_mutex);
      _events.push_back(event);
    }
    _changed.notify_all();
  }

  auto wait_for(centurion::daemon::workspace_read_event_status status) -> bool {
    std::unique_lock lock(_mutex);
    return _changed.wait_for(lock, std::chrono::seconds(2), [this, status] {
      return std::ranges::any_of(_events, [status](const auto& event) { return event.status_ == status; });
    });
  }

  [[nodiscard]] auto snapshot() const -> std::vector<centurion::daemon::workspace_read_telemetry> {
    std::scoped_lock lock(_mutex);
    return _events;
  }
};

} // namespace

TEST_CASE("workspace reader normalizes relative paths and returns canonical bounded UTF-8 ranges",
          "[daemon][workspace][tool][read][unit]") {
  using centurion::daemon::workspace_read_content_encoding;

  read_workspace workspace("utf8");
  workspace.write("sub/data.txt", "alpha\nbeta\n");
  workspace.write("empty.txt", "");
  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());

  auto ranged = reader->read({.path_ = "./sub//data.txt", .offset_ = 6U, .length_ = 4U}, limits());
  REQUIRE(ranged.has_value());
  CHECK(ranged->normalized_path_ == "sub/data.txt");
  CHECK(ranged->requested_offset_ == 6U);
  CHECK(ranged->requested_length_ == 4U);
  CHECK(ranged->actual_offset_ == 6U);
  CHECK(ranged->actual_length_ == 4U);
  CHECK_FALSE(ranged->truncated_);
  CHECK(ranged->content_encoding_ == workspace_read_content_encoding::utf8);
  CHECK(ranged->content_ == "beta");
  CHECK(ranged->sha256_ == "f44e64e75f3948e9f73f8dfa94721c4ce8cbb4f265c4790c702b2d41cfbf2753");
  CHECK(
      ranged->canonical_json_ ==
      R"json({"actual_length":4,"actual_offset":6,"content":"beta","content_encoding":"utf8","normalized_path":"sub/data.txt","requested_length":4,"requested_offset":6,"sha256":"f44e64e75f3948e9f73f8dfa94721c4ce8cbb4f265c4790c702b2d41cfbf2753","truncated":false})json");

  auto bounded = reader->read({.path_ = "sub/data.txt", .offset_ = 0U, .length_ = std::nullopt}, limits(4U));
  REQUIRE(bounded.has_value());
  CHECK(bounded->content_ == "alph");
  CHECK(bounded->actual_length_ == 4U);
  CHECK(bounded->truncated_);

  auto empty = reader->read({.path_ = "empty.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(empty.has_value());
  CHECK(empty->content_encoding_ == workspace_read_content_encoding::utf8);
  CHECK(empty->content_.empty());
  CHECK(empty->actual_length_ == 0U);
  CHECK(empty->sha256_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  auto redundant_path = std::string{};
  redundant_path.reserve(10'009U);
  for (std::size_t index = 0; index < 5'000U; ++index)
    redundant_path += "./";
  redundant_path += "empty.txt";
  auto normalized_by_canonical_size =
      reader->read({.path_ = std::move(redundant_path), .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(normalized_by_canonical_size.has_value());
  CHECK(normalized_by_canonical_size->normalized_path_ == "empty.txt");
}

TEST_CASE("workspace reader losslessly base64-encodes split UTF-8 and enforces frozen byte and result ceilings",
          "[daemon][workspace][tool][read][unit][bounds]") {
  using centurion::daemon::workspace_read_content_encoding;
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("binary");
  workspace.write("emoji.bin", std::string_view{"\xf0\x9f\x98\x80", 4U});
  workspace.write("raw.bin", std::string_view{"\x00\xff\x41", 3U});
  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());

  auto whole = reader->read({.path_ = "emoji.bin", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(whole.has_value());
  CHECK(whole->content_encoding_ == workspace_read_content_encoding::utf8);
  CHECK(whole->content_ == std::string_view{"\xf0\x9f\x98\x80", 4U});
  CHECK(whole->actual_length_ == 4U);
  CHECK(whole->sha256_ == "f0443a342c5ef54783a111b51ba56c938e474c32324d90c3a60c9c8e3a37e2d9");

  auto split = reader->read({.path_ = "emoji.bin", .length_ = 2U}, limits());
  REQUIRE(split.has_value());
  CHECK(split->content_encoding_ == workspace_read_content_encoding::base64);
  CHECK(split->content_ == "8J8=");
  CHECK(split->actual_length_ == 2U);
  CHECK(split->sha256_ == "3c1c36c746e9b9106e77cfc2ede3374d38a883e23fbcd3b20023e326008c5434");

  auto binary = reader->read({.path_ = "raw.bin", .offset_ = 0U, .length_ = 3U}, limits());
  REQUIRE(binary.has_value());
  CHECK(binary->content_encoding_ == workspace_read_content_encoding::base64);
  CHECK(binary->content_ == "AP9B");
  CHECK(binary->requested_length_ == 3U);
  CHECK(binary->actual_offset_ == 0U);
  CHECK(binary->actual_length_ == 3U);
  CHECK_FALSE(binary->truncated_);
  CHECK(binary->sha256_ == "a90a10503fbfc95789ff38a1bb5039cb71869ab9c0eb1cb51c4a9099f2933c6b");

  auto excessive_range = reader->read({.path_ = "emoji.bin", .length_ = 5U}, limits(4U));
  REQUIRE_FALSE(excessive_range.has_value());
  CHECK(excessive_range.error().classification_ == workspace_read_failure_class::range_out_of_bounds);

  auto excessive_result = reader->read({.path_ = "emoji.bin", .offset_ = 0U, .length_ = std::nullopt}, limits(4U, 64U));
  REQUIRE_FALSE(excessive_result.has_value());
  CHECK(excessive_result.error().classification_ == workspace_read_failure_class::result_too_large);
}

TEST_CASE("workspace reader accepts exact file path read and serialized-result boundaries",
          "[daemon][workspace][tool][read][unit][bounds][fixture]") {
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("exact-boundaries");
  constexpr auto exact_bytes = std::string_view{"0123456789abcdef0123456789abcdef"};
  workspace.write("1234567890abcdef", exact_bytes);
  workspace.write("over.bin", std::string(exact_bytes) + "x");
  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());

  auto exact_limits                = limits(exact_bytes.size());
  exact_limits.maximum_path_bytes_ = 16U;
  auto exact = reader->read({.path_ = "1234567890abcdef", .offset_ = 0U, .length_ = std::nullopt}, exact_limits);
  REQUIRE(exact.has_value());
  CHECK(exact->normalized_path_.size() == exact_limits.maximum_path_bytes_);
  CHECK(exact->actual_length_ == exact_limits.maximum_read_bytes_);
  CHECK_FALSE(exact->truncated_);
  CHECK(exact->content_ == exact_bytes);
  CHECK(exact->sha256_ == "3eb1bd439947eb762998e566ccc2e099c791118b2f40579cc4f7da2b5061b7f9");

  auto exact_result_limits                  = exact_limits;
  exact_result_limits.maximum_result_bytes_ = exact->canonical_json_.size();
  REQUIRE(reader->read({.path_ = "1234567890abcdef", .offset_ = 0U, .length_ = std::nullopt}, exact_result_limits).has_value());
  --exact_result_limits.maximum_result_bytes_;
  auto oversized = reader->read({.path_ = "1234567890abcdef", .offset_ = 0U, .length_ = std::nullopt}, exact_result_limits);
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().classification_ == workspace_read_failure_class::result_too_large);

  auto truncated = reader->read({.path_ = "over.bin", .offset_ = 0U, .length_ = std::nullopt}, limits(exact_bytes.size()));
  REQUIRE(truncated.has_value());
  CHECK(truncated->actual_length_ == exact_bytes.size());
  CHECK(truncated->truncated_);

  auto short_path_limits                = limits();
  short_path_limits.maximum_path_bytes_ = 15U;
  auto overlong_path = reader->read({.path_ = "1234567890abcdef", .offset_ = 0U, .length_ = std::nullopt}, short_path_limits);
  REQUIRE_FALSE(overlong_path.has_value());
  CHECK(overlong_path.error().classification_ == workspace_read_failure_class::path_too_long);
}

TEST_CASE("workspace reader retains root containment and rejects traversal symlinks and non-regular targets",
          "[daemon][workspace][tool][read][unit][containment]") {
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("containment");
  const auto     root     = workspace.path() / "root";
  const auto     retained = workspace.path() / "retained-root";
  const auto     outside  = workspace.path() / "outside";
  std::filesystem::create_directories(root / "directory");
  std::filesystem::create_directories(outside);
  {
    std::ofstream(root / "safe.txt") << "inside";
    std::ofstream(outside / "safe.txt") << "outside";
    std::ofstream(outside / "secret.txt") << "secret";
  }
  std::filesystem::create_directory_symlink(outside, root / "escape");
  std::filesystem::create_symlink(outside / "secret.txt", root / "escape-file");

  auto reader = centurion::daemon::workspace_file_reader::open_root(root);
  REQUIRE(reader.has_value());
  auto escaped = reader->read({.path_ = "escape/secret.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(escaped.has_value());
  CHECK(escaped.error().classification_ == workspace_read_failure_class::symlink_rejected);
  CHECK(centurion::daemon::workspace_read_failure_name(escaped.error().classification_) == "symlink_rejected");
  auto escaped_leaf = reader->read({.path_ = "escape-file", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(escaped_leaf.has_value());
  CHECK(escaped_leaf.error().classification_ == workspace_read_failure_class::symlink_rejected);

  auto directory = reader->read({.path_ = "directory", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(directory.has_value());
  CHECK(directory.error().classification_ == workspace_read_failure_class::not_regular);
  auto traversal = reader->read({.path_ = "../outside/secret.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(traversal.has_value());
  CHECK(traversal.error().classification_ == workspace_read_failure_class::invalid_path);

  std::filesystem::rename(root, retained);
  std::filesystem::create_directory_symlink(outside, root);
  auto retained_read = reader->read({.path_ = "safe.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(retained_read.has_value());
  CHECK(retained_read->content_ == "inside");

  auto replaced_root = centurion::daemon::workspace_file_reader::open_root(root);
  REQUIRE_FALSE(replaced_root.has_value());
  CHECK(replaced_root.error().classification_ == workspace_read_failure_class::symlink_rejected);
}

TEST_CASE("workspace reader deterministically resists leaf intermediate and root replacement races",
          "[daemon][workspace][tool][read][unit][containment][race]") {
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("replacement-races");
  const auto     root    = workspace.path() / "root";
  const auto     outside = workspace.path() / "outside";
  std::filesystem::create_directories(root / "inside");
  std::filesystem::create_directories(outside);
  {
    std::ofstream(root / "inside" / "leaf.txt") << "inside";
    std::ofstream(outside / "leaf.txt") << "outside";
  }
  auto reader = centurion::daemon::workspace_file_reader::open_root(root);
  REQUIRE(reader.has_value());

  std::filesystem::rename(root / "inside" / "leaf.txt", root / "inside" / "retained-leaf.txt");
  std::filesystem::create_symlink(outside / "leaf.txt", root / "inside" / "leaf.txt");
  auto leaf_swap = reader->read({.path_ = "inside/leaf.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(leaf_swap.has_value());
  CHECK(leaf_swap.error().classification_ == workspace_read_failure_class::symlink_rejected);

  std::filesystem::rename(root / "inside", root / "retained-inside");
  std::filesystem::create_directory_symlink(outside, root / "inside");
  auto intermediate_swap = reader->read({.path_ = "inside/leaf.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(intermediate_swap.has_value());
  CHECK(intermediate_swap.error().classification_ == workspace_read_failure_class::symlink_rejected);

  const auto retained_root = workspace.path() / "retained-root";
  std::filesystem::rename(root, retained_root);
  std::filesystem::create_directory_symlink(outside, root);
  auto root_swap = reader->read({.path_ = "retained-inside/retained-leaf.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(root_swap.has_value());
  CHECK(root_swap->content_ == "inside");
}

TEST_CASE("workspace reader rejects hostile path forms with stable redacted classifications",
          "[daemon][workspace][tool][read][unit][path][redaction]") {
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("hostile-paths");
  workspace.write("safe.txt", "safe");
  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());

  const auto invalid_paths = std::array{
      std::string{},
      std::string{"."},
      std::string{"././"},
      std::string{"/absolute/secret"},
      std::string{"//network/share"},
      std::string{"../secret"},
      std::string{"safe/../../secret"},
      std::string{"..\\secret"},
      std::string{"C:\\secret\\file"},
      std::string{"\\\\server\\share"},
      std::string{"safe\0secret", 11U},
      std::string{"\xff", 1U},
  };
  for (const auto& path : invalid_paths) {
    INFO("hostile path byte length: " << path.size());
    auto rejected = reader->read({.path_ = path, .offset_ = 0U, .length_ = std::nullopt}, limits());
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().classification_ == workspace_read_failure_class::invalid_path);
    const auto classification = centurion::daemon::workspace_read_failure_name(rejected.error().classification_);
    CHECK(classification == "invalid_path");
    CHECK_FALSE(classification.contains("secret"));
    CHECK(classification.size() < 32U);
  }

  auto normalized = reader->read({.path_ = ".//./safe.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(normalized.has_value());
  CHECK(normalized->normalized_path_ == "safe.txt");

  auto missing = reader->read({.path_ = "missing-secret.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().classification_ == workspace_read_failure_class::not_found);
  CHECK(centurion::daemon::workspace_read_failure_name(missing.error().classification_) == "not_found");
}

TEST_CASE("workspace reader rejects FIFOs sockets devices directories and deterministic permission failures",
          "[daemon][workspace][tool][read][unit][special-file][permission]") {
  using centurion::daemon::workspace_read_failure_class;

  read_workspace workspace("special-files");
  workspace.write("denied.txt", "permission-secret");
  std::filesystem::create_directory(workspace.path() / "directory");
  REQUIRE(::mkfifo((workspace.path() / "pipe").c_str(), 0600) == 0);
  unix_socket_fixture socket(workspace.path() / "socket");
  auto                reader = centurion::daemon::workspace_file_reader::open_root(workspace.path());
  REQUIRE(reader.has_value());

  for (const auto& path : {"directory", "pipe", "socket"}) {
    auto rejected = reader->read({.path_ = path, .offset_ = 0U, .length_ = std::nullopt}, limits());
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().classification_ == workspace_read_failure_class::not_regular);
  }

  auto devices = centurion::daemon::workspace_file_reader::open_root("/dev");
  REQUIRE(devices.has_value());
  auto device = devices->read({.path_ = "null", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE_FALSE(device.has_value());
  CHECK(device.error().classification_ == workspace_read_failure_class::not_regular);

  if (::geteuid() == 0) {
    SUCCEED("permission classification is skipped for a privileged test process");
  } else {
    REQUIRE(::chmod((workspace.path() / "denied.txt").c_str(), 0000) == 0);
    auto denied = reader->read({.path_ = "denied.txt", .offset_ = 0U, .length_ = std::nullopt}, limits());
    REQUIRE(::chmod((workspace.path() / "denied.txt").c_str(), 0600) == 0);
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().classification_ == workspace_read_failure_class::permission_denied);
  }
}

TEST_CASE("workspace read runtime bounds queue admission and cancels queued work before filesystem dispatch",
          "[daemon][workspace][tool][runtime][saturation][cancellation]") {
  using centurion::async::schedule_status;
  using centurion::daemon::workspace_read_execution_status;

  read_workspace workspace("runtime-saturation");
  workspace.write("data.txt", "bounded");
  centurion::async::blocking_executor pool({.worker_count_ = 1U, .queue_capacity_ = 1U});
  std::binary_semaphore               worker_started(0);
  std::binary_semaphore               release_worker(0);
  REQUIRE(pool.try_post([&] {
    worker_started.release();
    release_worker.acquire();
  }) == schedule_status::accepted);
  worker_started.acquire();
  REQUIRE(pool.try_post([] {}) == schedule_status::accepted);

  auto fence = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
  centurion::daemon::workspace_read_runtime                         runtime(pool);
  centurion::async::thread_executor                                 continuation;
  centurion::async::task_scope                                      scope(continuation);
  std::optional<centurion::daemon::workspace_read_execution_result> saturated;
  auto                                                              request = execution_request(workspace, fence);
  request.limits_.blocking_queue_admission_                                 = std::chrono::milliseconds(5);
  REQUIRE(scope.spawn(capture_execution(runtime, std::move(request), saturated)));
  auto joined = scope.join();
  REQUIRE(saturated.has_value());
  CHECK(saturated->status_ == workspace_read_execution_status::saturated);
  CHECK(saturated->retryable_);
  CHECK(joined.failures_.empty());
  release_worker.release();
  while (pool.pending() != 0U)
    std::this_thread::yield();

  std::binary_semaphore queued_worker_started(0);
  std::binary_semaphore queued_release(0);
  REQUIRE(pool.try_post([&] {
    queued_worker_started.release();
    queued_release.acquire();
  }) == schedule_status::accepted);
  queued_worker_started.acquire();
  std::atomic_size_t dispatch_count{};
  auto               operation = [&dispatch_count](const centurion::daemon::workspace_file_reader&     reader,
                                                   const centurion::daemon::workspace_read_request&    request,
                                                   const centurion::store::workspace_read_tool_limits& read_limits) {
    ++dispatch_count;
    return reader.read(request, read_limits);
  };
  auto cancel_fence = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
  centurion::daemon::workspace_read_runtime                         cancel_runtime(pool, {}, operation);
  centurion::async::task_scope                                      cancel_scope(continuation);
  std::optional<centurion::daemon::workspace_read_execution_result> cancelled;
  REQUIRE(cancel_scope.spawn(capture_execution(cancel_runtime, execution_request(workspace, cancel_fence), cancelled)));
  while (pool.pending() == 0U)
    std::this_thread::yield();
  REQUIRE(cancel_scope.request_stop());
  auto cancel_joined = cancel_scope.join();
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->status_ == workspace_read_execution_status::cancelled);
  CHECK(cancel_joined.failures_.empty());
  queued_release.release();
  std::binary_semaphore drained(0);
  while (pool.try_post([&drained] { drained.release(); }) != schedule_status::accepted)
    std::this_thread::yield();
  drained.acquire();
  CHECK(dispatch_count.load() == 0U);
}

TEST_CASE("workspace read runtime admits capacity only before the frozen queue boundary",
          "[daemon][workspace][tool][runtime][admission][boundary]") {
  using centurion::async::schedule_status;
  using centurion::daemon::workspace_read_execution_status;

  const auto exercise = [](std::chrono::steady_clock::duration capacity_at) {
    read_workspace workspace("runtime-admission-boundary");
    workspace.write("data.txt", "bounded");
    centurion::async::blocking_executor pool({.worker_count_ = 1U, .queue_capacity_ = 1U});
    std::binary_semaphore               worker_started(0);
    std::binary_semaphore               release_worker(0);
    REQUIRE(pool.try_post([&] {
      worker_started.release();
      release_worker.acquire();
    }) == schedule_status::accepted);
    worker_started.acquire();
    REQUIRE(pool.try_post([] {}) == schedule_status::accepted);

    centurion::async::manual_executor continuation;
    const auto                        started_at = continuation.now();
    auto                              release    = continuation.try_post_at(started_at + capacity_at, [&] {
      release_worker.release();
      while (pool.pending() != 0U)
        std::this_thread::yield();
    });
    REQUIRE(release.has_value());

    centurion::daemon::workspace_read_runtime runtime(pool);
    auto fence   = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
    auto request = execution_request(workspace, fence);
    request.limits_.blocking_queue_admission_ = std::chrono::milliseconds(10);
    request.limits_.read_deadline_            = std::chrono::milliseconds(100);
    centurion::async::task_scope                                      scope(continuation);
    std::optional<centurion::daemon::workspace_read_execution_result> result;
    REQUIRE(scope.spawn(capture_execution(runtime, std::move(request), result)));
    REQUIRE(continuation.run_until_idle() > 0U);
    continuation.advance_to(started_at + std::chrono::milliseconds(10));

    const auto real_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (scope.active() != 0U && std::chrono::steady_clock::now() < real_deadline) {
      continuation.run_until_idle();
      std::this_thread::yield();
    }
    REQUIRE(scope.active() == 0U);
    REQUIRE(result.has_value());
    CHECK(scope.join().failures_.empty());
    if (const auto release_at = started_at + capacity_at; continuation.now() < release_at)
      continuation.advance_to(release_at);
    return *result;
  };

  SECTION("capacity available on the final clock tick before the boundary is admitted") {
    const auto result = exercise(std::chrono::milliseconds(10) - std::chrono::steady_clock::duration{1});
    CHECK(result.status_ == workspace_read_execution_status::succeeded);
    CHECK(result.result_.has_value());
  }

  SECTION("capacity available exactly at the boundary is saturated") {
    const auto result = exercise(std::chrono::milliseconds(10));
    CHECK(result.status_ == workspace_read_execution_status::saturated);
    CHECK(result.retryable_);
  }

  SECTION("capacity available after the boundary is saturated") {
    const auto result = exercise(std::chrono::milliseconds(11));
    CHECK(result.status_ == workspace_read_execution_status::saturated);
    CHECK(result.retryable_);
  }
}

TEST_CASE("workspace read runtime makes cancellation beat late success and fences stale generations",
          "[daemon][workspace][tool][runtime][cancellation][generation]") {
  using centurion::daemon::workspace_read_event_status;
  using centurion::daemon::workspace_read_execution_status;

  read_workspace workspace("runtime-races");
  workspace.write("data.txt", "late secret bytes");
  centurion::async::blocking_executor pool({.worker_count_ = 1U, .queue_capacity_ = 2U});
  centurion::async::thread_executor   continuation;
  telemetry_collector                 telemetry;
  std::binary_semaphore               operation_started(0);
  std::binary_semaphore               release_operation(0);
  auto                                operation = [&](const centurion::daemon::workspace_file_reader&     reader,
                                                      const centurion::daemon::workspace_read_request&    request,
                                                      const centurion::store::workspace_read_tool_limits& read_limits) {
    operation_started.release();
    release_operation.acquire();
    return reader.read(request, read_limits);
  };
  centurion::daemon::workspace_read_runtime runtime(
      pool, [&telemetry](const auto& event) { telemetry.record(event); }, operation);
  auto fence = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
  centurion::async::task_scope                                      scope(continuation);
  std::optional<centurion::daemon::workspace_read_execution_result> cancelled;
  REQUIRE(scope.spawn(capture_execution(runtime, execution_request(workspace, fence), cancelled)));
  operation_started.acquire();
  REQUIRE(scope.request_stop());
  auto joined = scope.join();
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->status_ == workspace_read_execution_status::cancelled);
  CHECK(joined.failures_.empty());
  release_operation.release();
  REQUIRE(telemetry.wait_for(workspace_read_event_status::late_success));

  std::binary_semaphore stale_started(0);
  std::binary_semaphore stale_release(0);
  auto                  stale_operation = [&](const centurion::daemon::workspace_file_reader&     reader,
                                              const centurion::daemon::workspace_read_request&    request,
                                              const centurion::store::workspace_read_tool_limits& read_limits) {
    stale_started.release();
    stale_release.acquire();
    return reader.read(request, read_limits);
  };
  auto stale_fence = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
  centurion::daemon::workspace_read_runtime                         stale_runtime(pool, {}, stale_operation);
  centurion::async::task_scope                                      stale_scope(continuation);
  std::optional<centurion::daemon::workspace_read_execution_result> stale;
  REQUIRE(stale_scope.spawn(capture_execution(stale_runtime, execution_request(workspace, stale_fence), stale)));
  stale_started.acquire();
  REQUIRE(stale_fence->supersede("019f0000-0000-7000-8000-000000000002", 1U, "019f0000-0000-7000-8000-000000000004"));
  stale_release.release();
  auto stale_joined = stale_scope.join();
  REQUIRE(stale.has_value());
  CHECK(stale->status_ == workspace_read_execution_status::stale);
  CHECK_FALSE(stale->result_.has_value());
  CHECK(stale_joined.failures_.empty());
}

TEST_CASE("workspace read runtime returns and emits one coherent winner for deadline and stop permutations",
          "[daemon][workspace][tool][runtime][deadline][cancellation][telemetry]") {
  using centurion::async::schedule_status;
  using centurion::daemon::workspace_read_event_status;
  using centurion::daemon::workspace_read_execution_status;

  const auto exercise = [](bool stop_first) {
    read_workspace workspace("runtime-deadline-stop");
    workspace.write("data.txt", "bounded");
    centurion::async::blocking_executor pool({.worker_count_ = 1U, .queue_capacity_ = 1U});
    std::binary_semaphore               worker_started(0);
    std::binary_semaphore               release_worker(0);
    REQUIRE(pool.try_post([&] {
      worker_started.release();
      release_worker.acquire();
    }) == schedule_status::accepted);
    worker_started.acquire();
    REQUIRE(pool.try_post([] {}) == schedule_status::accepted);

    centurion::async::manual_executor         continuation;
    telemetry_collector                       telemetry;
    centurion::daemon::workspace_read_runtime runtime(
        pool, [&telemetry](const auto& event) { telemetry.record(event); }, {}, [&continuation] { return continuation.now(); });
    centurion::async::task_scope                        scope(continuation);
    const auto                                          boundary = continuation.now() + std::chrono::milliseconds(10);
    std::optional<centurion::async::timer_registration> stop;
    if (stop_first) {
      auto registration = continuation.try_post_at(boundary, [&scope] { static_cast<void>(scope.request_stop()); });
      REQUIRE(registration.has_value());
      stop = std::move(*registration);
    }

    auto fence   = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
    auto request = execution_request(workspace, fence);
    request.limits_.blocking_queue_admission_ = std::chrono::milliseconds(100);
    request.limits_.read_deadline_            = std::chrono::milliseconds(10);
    std::optional<centurion::daemon::workspace_read_execution_result> result;
    REQUIRE(scope.spawn(capture_execution(runtime, std::move(request), result)));
    REQUIRE(continuation.run_until_idle() > 0U);

    if (!stop_first) {
      auto registration = continuation.try_post_at(boundary, [&scope] { static_cast<void>(scope.request_stop()); });
      REQUIRE(registration.has_value());
      stop = std::move(*registration);
    }
    continuation.advance_to(boundary);
    REQUIRE(result.has_value());
    CHECK(scope.join().failures_.empty());

    const auto events   = telemetry.snapshot();
    const auto terminal = events | std::views::filter([](const auto& event) {
                            return event.status_ == workspace_read_event_status::cancelled ||
                                   event.status_ == workspace_read_event_status::deadline_exceeded;
                          }) |
                          std::ranges::to<std::vector>();
    REQUIRE(terminal.size() == 1U);
    CHECK(workspace_read_event_status_name(terminal.front().status_) == workspace_read_execution_status_name(result->status_));

    release_worker.release();
    std::binary_semaphore drained(0);
    while (pool.try_post([&drained] { drained.release(); }) != schedule_status::accepted)
      std::this_thread::yield();
    drained.acquire();
    return result->status_;
  };

  CHECK(exercise(true) == workspace_read_execution_status::cancelled);
  CHECK(exercise(false) == workspace_read_execution_status::deadline_exceeded);
}

TEST_CASE("workspace read runtime telemetry is structured and redacts paths content and host roots",
          "[daemon][workspace][tool][runtime][telemetry][redaction]") {
  using centurion::daemon::workspace_read_execution_status;

  read_workspace workspace("runtime-redaction");
  workspace.write("secret-folder/top-secret.txt", "super-secret-content");
  telemetry_collector                       telemetry;
  centurion::async::blocking_executor       pool({.worker_count_ = 1U, .queue_capacity_ = 2U});
  centurion::daemon::workspace_read_runtime runtime(pool, [&telemetry](const auto& event) { telemetry.record(event); });
  centurion::async::thread_executor         continuation;
  centurion::async::task_scope              scope(continuation);
  auto fence = std::make_shared<centurion::daemon::workspace_read_fence>("019f0000-0000-7000-8000-000000000002", 1U);
  std::optional<centurion::daemon::workspace_read_execution_result> result;
  REQUIRE(scope.spawn(capture_execution(runtime, execution_request(workspace, fence, "secret-folder/top-secret.txt"), result)));
  auto joined = scope.join();
  REQUIRE(result.has_value());
  CHECK(result->status_ == workspace_read_execution_status::succeeded);
  CHECK(joined.failures_.empty());
  const auto events = telemetry.snapshot();
  REQUIRE_FALSE(events.empty());
  for (const auto& event : events) {
    const auto json = centurion::daemon::workspace_read_telemetry_json(event);
    CHECK_FALSE(json.contains("secret-folder"));
    CHECK_FALSE(json.contains("top-secret"));
    CHECK_FALSE(json.contains("super-secret-content"));
    CHECK_FALSE(json.contains(workspace.path().string()));
    CHECK(event.path_sha256_.size() == 64U);
    CHECK(json.contains("workspace.read_file.v1"));
  }
}
