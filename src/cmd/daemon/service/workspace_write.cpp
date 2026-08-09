/**
 * @file
 * @brief Implements contained conditional whole-file mutation beneath a registered workspace root.
 *
 * Traversal, leaf validation, and the rename all resolve against retained directory handles, so no
 * pathname is re-resolved after validation; the preimage digest is proven before any byte is
 * written, and the new content lands by temp-file-and-rename rather than through an existing inode.
 * @see centurion.daemon.workspace_write
 * @see centurion.daemon.workspace_read
 */
module;

#include <cerrno>
#include <fcntl.h>
// renameat is declared by <stdio.h>, not by <unistd.h>, on both supported platforms.
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.daemon.workspace_write;

import centurion.crypto;
import centurion.daemon.workspace_read;
import etc.json;
import std;

namespace centurion::daemon {
namespace {

// The mutation primitive reuses the read primitive's traversal wholesale rather than restating it,
// because two traversals that must agree are two traversals that can disagree. What is translated
// here is only the vocabulary: the read primitive's failure classes are a strict subset of this
// one's, and every value maps to the same rule under a different name.
auto translate(workspace_read_failure_class value) noexcept -> workspace_write_failure_class {
  switch (value) {
  case workspace_read_failure_class::invalid_path:
    return workspace_write_failure_class::invalid_path;
  case workspace_read_failure_class::path_too_long:
    return workspace_write_failure_class::path_too_long;
  case workspace_read_failure_class::range_out_of_bounds:
    return workspace_write_failure_class::content_too_large;
  case workspace_read_failure_class::root_unavailable:
    return workspace_write_failure_class::root_unavailable;
  case workspace_read_failure_class::not_found:
    return workspace_write_failure_class::not_found;
  case workspace_read_failure_class::permission_denied:
    return workspace_write_failure_class::permission_denied;
  case workspace_read_failure_class::symlink_rejected:
    return workspace_write_failure_class::symlink_rejected;
  case workspace_read_failure_class::not_regular:
    return workspace_write_failure_class::not_regular;
  case workspace_read_failure_class::io_failure:
    return workspace_write_failure_class::io_failure;
  case workspace_read_failure_class::result_too_large:
    return workspace_write_failure_class::result_too_large;
  }
  std::unreachable();
}

auto refuse(workspace_write_failure_class value) -> std::unexpected<workspace_write_failure> {
  return std::unexpected(workspace_write_failure{value});
}

auto close_retrying(int descriptor) noexcept -> int {
  // EINTR from close leaves the descriptor in an unspecified state on some platforms and closed on
  // Linux; retrying would risk closing a descriptor another thread had already been handed. The
  // portable contract is to treat the descriptor as gone, so the return value is reported and the
  // call is never repeated.
  return ::close(descriptor);
}

// Flush one file's contents as hard as the platform allows. Darwin's fsync commits to the device
// but not through its write cache; F_FULLFSYNC is the call that does, and it is what the recovery
// proof needs, because a postimage that survives the process but not the machine would let recovery
// read a preimage for a mutation that had already been reported complete.
auto flush_file(int descriptor) noexcept -> bool {
#if defined(__APPLE__)
  if (::fcntl(descriptor, F_FULLFSYNC) == 0)
    return true;
  // F_FULLFSYNC is unsupported on some filesystems, where it reports ENOTSUP or EINVAL and fsync
  // remains the strongest available flush. Any other failure is a real I/O failure.
  if (errno != ENOTSUP && errno != EINVAL)
    return false;
#endif
  int outcome;
  do {
    outcome = ::fsync(descriptor);
  } while (outcome != 0 && errno == EINTR);
  return outcome == 0;
}

// Directories are flushed with plain fsync on both platforms. F_FULLFSYNC is defined for a
// directory descriptor on Darwin but has no defined effect on a directory's entries, and the
// portable guarantee that the rename is durable once the directory is synced is what this needs.
auto flush_directory(int descriptor) noexcept -> bool {
  int outcome;
  do {
    outcome = ::fsync(descriptor);
  } while (outcome != 0 && errno == EINTR);
  return outcome == 0;
}

auto write_fully(int descriptor, std::string_view bytes) noexcept -> bool {
  std::size_t total{};
  while (total < bytes.size()) {
    const auto count = ::write(descriptor, bytes.data() + total, bytes.size() - total);
    if (count < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (count == 0)
      return false;
    total += static_cast<std::size_t>(count);
  }
  return true;
}

auto read_fully(int descriptor, std::uint64_t size) -> std::expected<std::string, workspace_write_failure> {
  std::string bytes(static_cast<std::size_t>(size), '\0');
  std::size_t total{};
  while (total < bytes.size()) {
    const auto count = ::pread(descriptor, bytes.data() + total, bytes.size() - total, static_cast<off_t>(total));
    if (count < 0) {
      if (errno == EINTR)
        continue;
      return refuse(workspace_write_failure_class::io_failure);
    }
    if (count == 0)
      break;
    total += static_cast<std::size_t>(count);
  }
  bytes.resize(total);
  return bytes;
}

// The canonical durable form of one mutation result. Keys are emitted in lexicographic order, which
// is the canonical contract rather than a formatting preference. The writer's sticky error reports
// structural misuse that this fixed shape cannot produce, so `finish()` unwraps with a fallback no
// input reaches.
auto canonical_result_json(const workspace_write_result& result) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("bytes_written").value(result.bytes_written_);
  out.key("created").value(result.created_);
  out.key("normalized_path").value(result.normalized_path_);
  out.key("postimage_sha256").value(result.postimage_sha256_);
  out.key("preimage_sha256");
  if (result.preimage_sha256_) {
    out.value(*result.preimage_sha256_);
  } else {
    out.null();
  }
  out.end_object();
  return out.finish().value_or(std::string{});
}

constexpr auto created_file_mode       = 0644U;
constexpr auto temporary_file_mode     = 0600U;
constexpr auto temporary_name_attempts = 8U;

} // namespace

auto workspace_write_failure_name(workspace_write_failure_class value) noexcept -> std::string_view {
  switch (value) {
  case workspace_write_failure_class::invalid_path:
    return "invalid_path";
  case workspace_write_failure_class::path_too_long:
    return "path_too_long";
  case workspace_write_failure_class::root_unavailable:
    return "root_unavailable";
  case workspace_write_failure_class::not_found:
    return "not_found";
  case workspace_write_failure_class::already_exists:
    return "already_exists";
  case workspace_write_failure_class::permission_denied:
    return "permission_denied";
  case workspace_write_failure_class::symlink_rejected:
    return "symlink_rejected";
  case workspace_write_failure_class::not_regular:
    return "not_regular";
  case workspace_write_failure_class::multiply_linked:
    return "multiply_linked";
  case workspace_write_failure_class::preimage_conflict:
    return "preimage_conflict";
  case workspace_write_failure_class::content_not_utf8:
    return "content_not_utf8";
  case workspace_write_failure_class::content_too_large:
    return "content_too_large";
  case workspace_write_failure_class::io_failure:
    return "io_failure";
  case workspace_write_failure_class::result_too_large:
    return "result_too_large";
  case workspace_write_failure_class::durability_unproven:
    return "durability_unproven";
  }
  std::unreachable();
}

workspace_write_plan::workspace_write_plan(workspace_descriptor parent, std::string leaf, workspace_write_result result,
                                           store::workspace_mutation_operation operation, std::string content, unsigned int mode)
    : _parent(std::move(parent)), _leaf(std::move(leaf)), _result(std::move(result)), _operation(operation),
      _content(std::move(content)), _mode(mode) {
}

auto workspace_write_plan::normalized_path() const noexcept -> const std::string& {
  return _result.normalized_path_;
}

auto workspace_write_plan::operation() const noexcept -> store::workspace_mutation_operation {
  return _operation;
}

auto workspace_write_plan::preimage_sha256() const noexcept -> const std::optional<std::string>& {
  return _result.preimage_sha256_;
}

auto workspace_write_plan::postimage_sha256() const noexcept -> const std::string& {
  return _result.postimage_sha256_;
}

auto workspace_write_plan::content_unchanged() const noexcept -> bool {
  return _result.preimage_sha256_.has_value() && *_result.preimage_sha256_ == _result.postimage_sha256_;
}

auto workspace_write_plan::valid() const noexcept -> bool {
  return _parent.get() >= 0;
}

workspace_file_writer::workspace_file_writer(int root_descriptor) noexcept : _root_descriptor(root_descriptor) {
}

workspace_file_writer::~workspace_file_writer() {
  if (_root_descriptor >= 0)
    close_retrying(_root_descriptor);
}

workspace_file_writer::workspace_file_writer(workspace_file_writer&& other) noexcept
    : _root_descriptor(std::exchange(other._root_descriptor, -1)) {
}

auto workspace_file_writer::operator=(workspace_file_writer&& other) noexcept -> workspace_file_writer& {
  if (this != &other) {
    if (_root_descriptor >= 0)
      close_retrying(_root_descriptor);
    _root_descriptor = std::exchange(other._root_descriptor, -1);
  }
  return *this;
}

auto workspace_file_writer::open_root(const std::filesystem::path& root)
    -> std::expected<workspace_file_writer, workspace_write_failure> {
  // The root is opened by exactly the rules the reader applies, including the refusal to follow a
  // symlinked root, so a mutation can never reach a root a read could not. The reader's own opener
  // is delegated to rather than restated, and only its retained descriptor is taken over.
  auto reader = workspace_file_reader::open_root(root);
  if (!reader)
    return refuse(translate(reader.error().classification_));
  return workspace_file_writer(reader->release_root());
}

auto workspace_file_writer::plan(const workspace_write_request& request, const store::workspace_read_tool_limits& limits) const
    -> std::expected<workspace_write_plan, workspace_write_failure> {
  if (_root_descriptor < 0 || limits.maximum_path_bytes_ == 0U || limits.maximum_read_bytes_ == 0U ||
      limits.maximum_result_bytes_ == 0U)
    return refuse(workspace_write_failure_class::root_unavailable);

  // The operation decides the shape of the expected preimage, and the two cannot disagree. This
  // mirrors the durable `workspace_mutations_preimage_matches_operation` constraint rather than
  // trusting a caller to have already applied it.
  const auto replacing = request.operation_ == store::workspace_mutation_operation::replace_with_expected_digest;
  if (replacing != request.expected_sha256_.has_value())
    return refuse(workspace_write_failure_class::invalid_path);
  if (!workspace_text_is_utf8(request.content_))
    return refuse(workspace_write_failure_class::content_not_utf8);
  if (request.content_.size() > limits.maximum_read_bytes_)
    return refuse(workspace_write_failure_class::content_too_large);

  auto normalized = normalize_workspace_relative_path(request.path_, limits.maximum_path_bytes_);
  if (!normalized)
    return refuse(translate(normalized.error().classification_));
  const auto& components = normalized->components_;

  auto traversed = open_workspace_parent_directory(_root_descriptor, components);
  if (!traversed)
    return refuse(translate(traversed.error().classification_));
  // The plan must own its parent handle so that it stays valid independently of this writer and so
  // that nothing between validation and the rename resolves the parent's name a second time. Where
  // the leaf sits directly beneath the root the traversal produces no handle, so the root is
  // duplicated rather than borrowed.
  workspace_descriptor parent(traversed->get() >= 0 ? traversed->release() : ::fcntl(_root_descriptor, F_DUPFD_CLOEXEC, 0));
  if (parent.get() < 0)
    return refuse(workspace_write_failure_class::io_failure);

  const auto&                leaf = components.back();
  std::optional<std::string> preimage;
  auto                       mode = created_file_mode;

  const auto existing = workspace_openat(parent.get(), leaf.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (existing < 0) {
    const auto failure = errno;
    // A creation's preimage is the target's absence, so ENOENT is exactly what it requires and
    // every other failure is the same refusal it would be for a replacement.
    if (!(failure == ENOENT && !replacing))
      return refuse(translate(classify_workspace_open_failure(parent.get(), leaf, failure)));
  } else {
    workspace_descriptor target(existing);
    if (!replacing)
      return refuse(workspace_write_failure_class::already_exists);
    struct stat metadata{};
    if (::fstat(target.get(), &metadata) != 0)
      return refuse(workspace_write_failure_class::io_failure);
    // Only regular files are writable. The open above already refused a symlinked leaf through
    // O_NOFOLLOW, so what remains to refuse here is a directory, device, socket, or fifo.
    if (!S_ISREG(metadata.st_mode))
      return refuse(workspace_write_failure_class::not_regular);
    // The single-link check. A regular file carrying a second directory entry may be a hardlink
    // farmed to a target outside the root, and nothing observable from this inode says whether it
    // is. Refusing every multiply-linked leaf is the only answer that does not depend on being able
    // to enumerate the other links, which no portable interface offers.
    if (metadata.st_nlink != 1U)
      return refuse(workspace_write_failure_class::multiply_linked);
    if (metadata.st_size < 0)
      return refuse(workspace_write_failure_class::io_failure);
    const auto size = static_cast<std::uint64_t>(metadata.st_size);
    // A preimage that cannot be digested within the frozen ceiling cannot be proven, and an
    // unproven preimage is exactly what the conditional surface exists to refuse.
    if (size > limits.maximum_read_bytes_)
      return refuse(workspace_write_failure_class::content_too_large);
    auto bytes = read_fully(target.get(), size);
    if (!bytes)
      return std::unexpected(bytes.error());
    preimage = crypto::sha256_hex(*bytes);
    // Permission bits carry across a replacement; privilege bits do not. ADR-0040 authorizes
    // writing regular files, not propagating setuid, setgid, or sticky onto a new inode whose
    // contents an untrusted model chose — a preserved setuid bit would name the daemon's own uid as
    // the identity those bytes execute as, which is the host-compromise class the decision exists
    // to keep closed. Preserving 0777 keeps an operator's executable script executable, which is
    // what CCA-011 actually requires.
    mode = static_cast<unsigned int>(metadata.st_mode) & 0777U;
  }

  // Optimistic concurrency, and the whole of what preserves an operator's concurrent edits: a file
  // touched since the digest was taken no longer matches, and the mutation is refused rather than
  // silently clobbering the change.
  if (preimage != request.expected_sha256_)
    return refuse(workspace_write_failure_class::preimage_conflict);

  // The canonical result is settled here, while refusing is still free. Every field is already
  // known, so the serialized-size ceiling is a plan-phase decision; deferring it past the rename
  // would report a failure for a mutation whose postimage is durable, and the evidence row recorded
  // between the two phases would resolve against a state contradicting the reported outcome.
  workspace_write_result result{
      .normalized_path_  = normalized->normalized_,
      .created_          = request.operation_ == store::workspace_mutation_operation::create_if_absent,
      .preimage_sha256_  = std::move(preimage),
      .postimage_sha256_ = crypto::sha256_hex(request.content_),
      .bytes_written_    = static_cast<std::uint64_t>(request.content_.size()),
      .canonical_json_   = {},
  };
  result.canonical_json_ = canonical_result_json(result);
  if (result.canonical_json_.size() > limits.maximum_result_bytes_)
    return refuse(workspace_write_failure_class::result_too_large);

  return workspace_write_plan(std::move(parent), leaf, std::move(result), request.operation_, request.content_, mode);
}

auto workspace_file_writer::commit(workspace_write_plan plan) const
    -> std::expected<workspace_write_result, workspace_write_failure> {
  if (!plan.valid())
    return refuse(workspace_write_failure_class::root_unavailable);
  const auto parent = plan._parent.get();

  // The temporary lives in the same directory handle the rename will resolve against, because a
  // rename is only atomic within one filesystem and only a handle proves the two names share a
  // directory. O_EXCL makes the name's novelty the kernel's decision rather than a check-then-use.
  std::string          temporary;
  workspace_descriptor staged;
  for (auto attempt = 0U; attempt < temporary_name_attempts; ++attempt) {
    auto       candidate  = std::format(".centurion-write-{}.tmp", crypto::random_hex_token());
    const auto descriptor = [&] {
      int value;
      do {
        value = ::openat(parent, candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         static_cast<mode_t>(temporary_file_mode));
      } while (value < 0 && errno == EINTR);
      return value;
    }();
    if (descriptor >= 0) {
      temporary = std::move(candidate);
      staged    = workspace_descriptor(descriptor);
      break;
    }
    if (errno != EEXIST)
      return refuse(errno == EACCES || errno == EPERM ? workspace_write_failure_class::permission_denied
                                                      : workspace_write_failure_class::io_failure);
  }
  if (staged.get() < 0)
    return refuse(workspace_write_failure_class::io_failure);

  // Every failure from here forward removes the staged entry, so a refused mutation leaves the
  // directory exactly as it found it rather than accumulating debris an operator must recognize.
  const auto discard = [&](workspace_write_failure_class classification) {
    ::unlinkat(parent, temporary.c_str(), 0);
    return refuse(classification);
  };

  if (!write_fully(staged.get(), plan._content))
    return discard(workspace_write_failure_class::io_failure);
  if (::fchmod(staged.get(), static_cast<mode_t>(plan._mode)) != 0)
    return discard(workspace_write_failure_class::io_failure);
  // The content is flushed before the rename, never after. A rename made durable ahead of the bytes
  // it points at would let recovery observe a directory entry whose file holds neither the recorded
  // preimage nor the recorded postimage, which is precisely the ambiguous outcome the ordering
  // exists to make unreachable.
  if (!flush_file(staged.get()))
    return discard(workspace_write_failure_class::io_failure);
  if (close_retrying(staged.release()) != 0)
    return discard(workspace_write_failure_class::io_failure);

  // Both names resolve against the same already-open parent handle, so the rename cannot be
  // redirected by anything that replaced a path component after the traversal validated it.
  if (::renameat(parent, temporary.c_str(), parent, plan._leaf.c_str()) != 0)
    return discard(errno == EACCES || errno == EPERM ? workspace_write_failure_class::permission_denied
                                                     : workspace_write_failure_class::io_failure);
  // Past this point the temporary name no longer exists, so a failure must not unlink it -- and,
  // more importantly, must not claim the mutation did not happen. The rename above published the
  // new directory entry; a failed directory flush leaves that entry visible to the very next read
  // and unproven only against power loss. `io_failure` would be a lie here, because every other
  // site that returns it means the target was left untouched, and a caller cannot tell two
  // identical classifications apart. This is the one classification that follows a real effect.
  if (!flush_directory(parent))
    return refuse(workspace_write_failure_class::durability_unproven);

  // The result was settled and bounds-checked at plan time, so there is nothing left here that can
  // refuse. Once the rename is durable the mutation has happened, and this phase reports it rather
  // than deciding anything about it.
  return std::move(plan._result);
}

} // namespace centurion::daemon
