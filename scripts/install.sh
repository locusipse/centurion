#!/bin/sh

# Install a host-specific, checkout-independent Centurion release as specified
# by ADR-0008. Persistent operator state is deliberately outside the immutable
# release transaction and is never replaced during an upgrade.
set -eu

fail() {
  echo "centurion installer error: $*" >&2
  exit 64
}

need() {
  command -v "$1" >/dev/null 2>&1 || fail "$1 is required"
}

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

need git
need docker
need python3

case $(uname -s) in
  Linux) host_platform=linux ;;
  Darwin) host_platform=darwin; need cmake ;;
  *) fail "unsupported host platform $(uname -s); expected Linux or Darwin" ;;
esac

host_uid=$(id -u)
host_gid=$(id -g)
case $host_uid:$host_gid in
  0:*|*:0) fail "installation must be run by a non-root user with a non-root primary group" ;;
  *[!0-9:]*|:*) fail "could not determine the invoking user's numeric uid and gid" ;;
esac

case ${HOME:-} in
  /*) user_home=$HOME ;;
  *) fail "HOME must be an absolute path" ;;
esac
case ${CENTURION_INSTALL_ROOT:-$user_home/.centurion} in
  /*) install_root=${CENTURION_INSTALL_ROOT:-$user_home/.centurion} ;;
  *) fail "CENTURION_INSTALL_ROOT must be an absolute path" ;;
esac

revision=$(git -C "$repo_root" rev-parse --verify 'HEAD^{commit}') ||
  fail "the source checkout has no readable Git revision"
case $revision in
  *[!0-9a-f]*|'') fail "Git returned an invalid revision: $revision" ;;
esac

# A commit-derived image tag must never describe uncommitted build input.
if [ -n "$(git -C "$repo_root" status --porcelain --untracked-files=all -- . \
    ':(exclude)build' ':(exclude)compile_commands.json')" ]; then
  fail "the source checkout has uncommitted build-relevant changes; commit or remove them before installing"
fi

release_dir=$install_root/releases/$revision
state_root=$install_root/cli-proxy-api
daemon_tag=centuriond:local-$revision
cli_tag=centurion-cli-artifact:local-$revision
stage=$install_root/.staging-$revision-$$
current_tmp=$install_root/.current-$$
bin_tmp=$install_root/.bin-$$
temporary_daemon_tag=centuriond:install-$revision-$$
install_lock=$install_root/.install.lock
claimed_daemon_tag=0
temporary_daemon_tag_owned=0
release_published=0
stage_owned=0
current_tmp_owned=0
bin_tmp_owned=0
daemon_id=

cleanup() {
  if [ "$stage_owned" = 1 ]; then
    rm -rf -- "$stage" 2>/dev/null || :
    stage_owned=0
  fi
  if [ "$current_tmp_owned" = 1 ]; then
    rm -f -- "$current_tmp" 2>/dev/null || :
    current_tmp_owned=0
  fi
  if [ "$bin_tmp_owned" = 1 ]; then
    rm -f -- "$bin_tmp" 2>/dev/null || :
    bin_tmp_owned=0
  fi
  if [ "$claimed_daemon_tag" = 1 ] && [ "$release_published" = 0 ] && [ -n "$daemon_id" ]; then
    cleanup_tag_id=$(docker image inspect --format '{{.Id}}' "$daemon_tag" 2>/dev/null || :)
    if [ "$cleanup_tag_id" = "$daemon_id" ]; then
      docker image rm "$daemon_tag" >/dev/null 2>&1 || :
    fi
    claimed_daemon_tag=0
  fi
  if [ "$temporary_daemon_tag_owned" = 1 ]; then
    docker image rm "$temporary_daemon_tag" >/dev/null 2>&1 || :
    temporary_daemon_tag_owned=0
  fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Walk every existing absolute-path component without following symlinks, then
# create only the installer-managed leaf directories through validated dirfds.
# This helper never opens, enumerates, parses, copies, or logs files below the
# cli-proxy-api/auth directory.
CENTURION_USER_HOME=$user_home CENTURION_INSTALL_ROOT=$install_root \
  CENTURION_UID=$host_uid python3 - <<'PY'
import os
import pathlib
import stat
import sys

root = pathlib.Path(os.environ["CENTURION_INSTALL_ROOT"])
home = pathlib.Path(os.environ["CENTURION_USER_HOME"])
uid = int(os.environ["CENTURION_UID"])

def fail(message):
    print(f"centurion installer error: {message}", file=sys.stderr)
    raise SystemExit(64)

def open_directory(parent, name, display):
    flags = os.O_RDONLY
    if hasattr(os, "O_DIRECTORY"):
        flags |= os.O_DIRECTORY
    if hasattr(os, "O_NOFOLLOW"):
        flags |= os.O_NOFOLLOW
    try:
        return os.open(name, flags, dir_fd=parent)
    except FileNotFoundError:
        raise
    except OSError:
        fail(f"{display} must be a real directory, not a symlink or special filesystem entry")

def open_absolute(path, create_leaf=False):
    if not path.is_absolute() or ".." in path.parts:
        fail(f"{path} must be an absolute path without parent traversal")
    descriptor = os.open("/", os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    components = path.parts[1:]
    try:
        for index, component in enumerate(components):
            display = pathlib.Path("/", *components[:index + 1])
            try:
                child = open_directory(descriptor, component, display)
            except FileNotFoundError:
                if create_leaf and index == len(components) - 1:
                    try:
                        os.mkdir(component, 0o700, dir_fd=descriptor)
                    except FileExistsError:
                        pass
                    except OSError as error:
                        fail(f"could not create {display}: {error}")
                    child = open_directory(descriptor, component, display)
                else:
                    raise
            os.close(descriptor)
            descriptor = child
        return descriptor
    except BaseException:
        os.close(descriptor)
        raise

def validate_protected_directory(descriptor, path):
    info = os.fstat(descriptor)
    if not stat.S_ISDIR(info.st_mode) or stat.S_ISLNK(info.st_mode):
        fail(f"{path} must be a real directory, not a symlink or special filesystem entry")
    if info.st_uid != uid:
        fail(f"{path} is not owned by the invoking user")
    if stat.S_IMODE(info.st_mode) != 0o700:
        fail(f"{path} must have mode 0700")
def ensure_protected_child(parent, name, path):
    try:
        descriptor = open_directory(parent, name, path)
    except FileNotFoundError:
        try:
            os.mkdir(name, 0o700, dir_fd=parent)
        except FileExistsError:
            pass
        except OSError as error:
            fail(f"could not create {path}: {error}")
        descriptor = open_directory(parent, name, path)
    validate_protected_directory(descriptor, path)
    return descriptor

# HOME is part of the default managed path, and an override can choose a
# different absolute ancestor chain. Validate both before creating anything.
home_descriptor = open_absolute(home)
os.close(home_descriptor)
root_descriptor = open_absolute(root, create_leaf=True)
validate_protected_directory(root_descriptor, root)
releases_descriptor = ensure_protected_child(root_descriptor, "releases", root / "releases")
state_descriptor = ensure_protected_child(root_descriptor, "cli-proxy-api", root / "cli-proxy-api")
auth_descriptor = ensure_protected_child(state_descriptor, "auth", root / "cli-proxy-api" / "auth")
logs_descriptor = ensure_protected_child(state_descriptor, "logs", root / "cli-proxy-api" / "logs")
os.close(auth_descriptor)
os.close(logs_descriptor)

current = root / "current"
try:
    info = os.stat("current", dir_fd=root_descriptor, follow_symlinks=False)
except FileNotFoundError:
    pass
else:
    if not stat.S_ISLNK(info.st_mode):
        fail(f"{current} must be the installer-managed release symlink")
    target = os.readlink("current", dir_fd=root_descriptor)
    parts = pathlib.PurePath(target).parts
    if (len(parts) != 2 or parts[0] != "releases" or len(parts[1]) != 40
            or any(character not in "0123456789abcdef" for character in parts[1])):
        fail(f"{current} must point directly to a revision child of releases")
    selected = root / target
    try:
        selected_info = os.stat(parts[1], dir_fd=releases_descriptor, follow_symlinks=False)
    except FileNotFoundError:
        fail(f"{current} points to a missing release: {target}")
    if not stat.S_ISDIR(selected_info.st_mode) or stat.S_ISLNK(selected_info.st_mode):
        fail(f"{current} must point to a real release directory")
    if selected_info.st_uid != uid or stat.S_IMODE(selected_info.st_mode) != 0o700:
        fail(f"{current} must point to an owner-only release directory")

stable_bin = root / "bin"
try:
    info = os.stat("bin", dir_fd=root_descriptor, follow_symlinks=False)
except FileNotFoundError:
    pass
else:
    if not stat.S_ISLNK(info.st_mode) or os.readlink("bin", dir_fd=root_descriptor) != "current/bin":
        fail(f"{stable_bin} must be the installer-managed symlink to current/bin")

config = root / "cli-proxy-api" / "config.yaml"
try:
    info = os.stat("config.yaml", dir_fd=state_descriptor, follow_symlinks=False)
except FileNotFoundError:
    pass
else:
    if not stat.S_ISREG(info.st_mode) or stat.S_ISLNK(info.st_mode) or info.st_nlink != 1:
        fail(f"{config} must be a uniquely linked regular file")
    if info.st_uid != uid or info.st_mode & 0o077:
        fail(f"{config} must be owned by the invoking user and owner-only")
os.close(state_descriptor)
os.close(releases_descriptor)
os.close(root_descriptor)
PY

umask 077

# Keep a kernel advisory lock for the complete installer transaction. The lock
# file is deliberately persistent: crash recovery is the kernel releasing the
# open-file lock, never a contender unlinking a pathname another process may
# just have acquired. Python's fcntl.flock is available on both supported host
# platforms and makes PID records diagnostic-only, so PID reuse cannot admit a
# second installer.
if [ -z "${CENTURION_INSTALL_LOCK_FD:-}" ]; then
  exec env "CENTURION_INSTALL_LOCK=$install_lock" \
    "CENTURION_INSTALL_SCRIPT=$script_dir/install.sh" \
    python3 - "$@" <<'PY'
import fcntl
import json
import os
import secrets
import stat
import sys

lock = os.environ["CENTURION_INSTALL_LOCK"]
flags = os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
try:
    descriptor = os.open(lock, flags, 0o600)
except OSError as error:
    print(f"centurion installer error: unsafe installation lock {lock}: {error}", file=sys.stderr)
    raise SystemExit(64)
info = os.fstat(descriptor)
if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid()
        or stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1):
    print(f"centurion installer error: {lock} must be a uniquely linked, owner-owned regular file with mode 0600", file=sys.stderr)
    raise SystemExit(64)
try:
    fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
except BlockingIOError:
    print("centurion installer error: another Centurion installation is already in progress", file=sys.stderr)
    raise SystemExit(64)

os.set_inheritable(descriptor, True)
environment = os.environ.copy()
environment["CENTURION_INSTALL_LOCK_FD"] = str(descriptor)
environment.pop("CENTURION_INSTALL_SCRIPT", None)
record = (json.dumps({"schema": 2, "pid": os.getpid(), "token": secrets.token_hex(16)},
                     sort_keys=True) + "\n").encode("utf-8")
os.ftruncate(descriptor, 0)
os.write(descriptor, record)
os.fsync(descriptor)
os.execve(os.environ["CENTURION_INSTALL_SCRIPT"],
          [os.environ["CENTURION_INSTALL_SCRIPT"], *sys.argv[1:]], environment)
PY
fi

# Reject a forged or accidentally inherited marker: the descriptor must be the
# still-locked inode at the validated installation-lock pathname, and its
# owner record must name this exact post-exec shell. A descendant may inherit
# the descriptor to keep the lock conservative across crashes, but it cannot
# reuse the marker to enter the transaction body.
CENTURION_INSTALL_LOCK=$install_lock CENTURION_INSTALL_SHELL_PID=$$ python3 - <<'PY'
import fcntl
import json
import os
import stat
import sys

try:
    descriptor = int(os.environ["CENTURION_INSTALL_LOCK_FD"])
    shell_pid = int(os.environ["CENTURION_INSTALL_SHELL_PID"])
    info = os.fstat(descriptor)
    path_info = os.lstat(os.environ["CENTURION_INSTALL_LOCK"])
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid()
            or stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1
            or (info.st_dev, info.st_ino) != (path_info.st_dev, path_info.st_ino)):
        raise ValueError
    fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
    os.lseek(descriptor, 0, os.SEEK_SET)
    record = json.loads(os.read(descriptor, 4096))
    if (record.get("schema") != 2 or record.get("pid") != shell_pid
            or not isinstance(record.get("token"), str)
            or len(record["token"]) != 32):
        raise ValueError
except (KeyError, ValueError, OSError, json.JSONDecodeError):
    print("centurion installer error: invalid inherited installation lock", file=sys.stderr)
    raise SystemExit(64)
PY
unset CENTURION_INSTALL_LOCK_FD

# Validate or publish the operator configuration in one no-follow helper. This
# is unconditional: no pathname-following shell existence decision may allow
# an unsafe winner to bypass validation.
CENTURION_CONFIG_SEED=$repo_root/packaging/installed/cli-proxy-api-config.yaml \
  CENTURION_CONFIG_DIR=$state_root \
  CENTURION_CONFIG_DEST=$state_root/config.yaml \
  CENTURION_CONFIG_TEMP=.config.yaml.seed.$$ python3 - <<'PY'
import os
import pathlib
import stat
import sys

source = os.environ["CENTURION_CONFIG_SEED"]
state_directory = pathlib.Path(os.environ["CENTURION_CONFIG_DIR"])
destination = os.environ["CENTURION_CONFIG_DEST"]
temporary = os.environ["CENTURION_CONFIG_TEMP"]
destination_name = "config.yaml"

def fail(message):
    print(f"centurion installer error: {message}", file=sys.stderr)
    raise SystemExit(64)

def open_absolute_directory(path):
    descriptor = os.open("/", os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        for component in path.parts[1:]:
            flags = (os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
                     | getattr(os, "O_NOFOLLOW", 0))
            child = os.open(component, flags, dir_fd=descriptor)
            os.close(descriptor)
            descriptor = child
        info = os.fstat(descriptor)
        if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid()
                or stat.S_IMODE(info.st_mode) != 0o700):
            fail(f"{path} must be an owner-owned real directory with mode 0700")
        return descriptor
    except BaseException:
        os.close(descriptor)
        raise

state_descriptor = open_absolute_directory(state_directory)

def validate_destination(allow_missing=False):
    flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
             | getattr(os, "O_NONBLOCK", 0))
    try:
        descriptor = os.open(destination_name, flags, dir_fd=state_descriptor)
    except FileNotFoundError:
        if allow_missing:
            return False
        fail(f"unsafe CLIProxyAPI configuration {destination}: it disappeared during validation")
    except OSError as error:
        fail(f"unsafe CLIProxyAPI configuration {destination}: {error}")
    try:
        info = os.fstat(descriptor)
        path_info = os.stat(destination_name, dir_fd=state_descriptor,
                            follow_symlinks=False)
        if (not stat.S_ISREG(info.st_mode) or stat.S_ISLNK(path_info.st_mode)
                or info.st_uid != os.getuid()
                or stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1
                or (info.st_dev, info.st_ino) != (path_info.st_dev, path_info.st_ino)):
            fail(f"{destination} must be a uniquely linked, owner-owned regular file with mode 0600")
    finally:
        os.close(descriptor)
    return True

if validate_destination(allow_missing=True):
    raise SystemExit(0)

flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
if hasattr(os, "O_NOFOLLOW"):
    flags |= os.O_NOFOLLOW
temporary_owned = False
try:
    descriptor = os.open(temporary, flags, 0o600, dir_fd=state_descriptor)
    temporary_owned = True
    try:
        with os.fdopen(descriptor, "wb", closefd=True) as output:
            descriptor = -1
            with open(source, "rb") as seed:
                while chunk := seed.read(65536):
                    output.write(chunk)
            output.flush()
            os.fsync(output.fileno())
    finally:
        if descriptor >= 0:
            os.close(descriptor)
    try:
        os.link(temporary, destination_name, src_dir_fd=state_descriptor,
                dst_dir_fd=state_descriptor, follow_symlinks=False)
    except FileExistsError:
        # Another invocation or the operator won publication. Never treat mere
        # existence as success: validate the exact no-follow inode before the
        # installer is allowed to continue.
        validate_destination()
    else:
        os.unlink(temporary, dir_fd=state_descriptor)
        temporary_owned = False
        validate_destination()
finally:
    if temporary_owned:
        try:
            os.unlink(temporary, dir_fd=state_descriptor)
        except FileNotFoundError:
            pass
    os.close(state_descriptor)
PY

# The installed stack uses file-only daemon binds so CLIProxyAPI credentials in
# the same dot-directory are never visible to centuriond. Materialize and
# validate the daemon configuration, token, and fixed service-plane policy
# files atomically before any image build or release swap. Empty credential
# placeholders preserve the default-off policy while giving an opted-in mTLS
# policy stable container paths to reference.
CENTURION_DAEMON_STATE_ROOT=$install_root \
  CENTURION_DAEMON_STATE_TEMP=.daemon-state-seed.$$ python3 - <<'PY'
import json
import os
import pathlib
import secrets
import stat
import sys

root = pathlib.Path(os.environ["CENTURION_DAEMON_STATE_ROOT"])
temporary_prefix = os.environ["CENTURION_DAEMON_STATE_TEMP"]
uid = os.getuid()

class JsonObject(list):
    pass

def reject_json_constant(value):
    raise ValueError(f"non-standard numeric constant {value} is not valid JSON")

def fail(message):
    print(f"centurion installer error: {message}", file=sys.stderr)
    raise SystemExit(64)

def open_absolute_directory(path):
    descriptor = os.open("/", os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        for component in path.parts[1:]:
            child = os.open(component, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
                            | getattr(os, "O_NOFOLLOW", 0), dir_fd=descriptor)
            os.close(descriptor)
            descriptor = child
        info = os.fstat(descriptor)
        if (info.st_uid != uid or stat.S_IMODE(info.st_mode) != 0o700):
            fail(f"{path} must be an owner-owned real directory with mode 0700")
        return descriptor
    except BaseException:
        os.close(descriptor)
        raise

root_fd = open_absolute_directory(root)

def open_validated(name, exact_mode=None):
    try:
        descriptor = os.open(name, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
                             | getattr(os, "O_NONBLOCK", 0), dir_fd=root_fd)
    except FileNotFoundError:
        return None
    except OSError as error:
        fail(f"unsafe daemon state {root / name}: {error}")
    info = os.fstat(descriptor)
    named = os.stat(name, dir_fd=root_fd, follow_symlinks=False)
    unsafe_mode = (stat.S_IMODE(info.st_mode) != exact_mode if exact_mode is not None
                   else bool(info.st_mode & 0o022))
    if (not stat.S_ISREG(info.st_mode) or stat.S_ISLNK(named.st_mode)
            or info.st_uid != uid or info.st_nlink != 1 or unsafe_mode
            or (info.st_dev, info.st_ino) != (named.st_dev, named.st_ino)):
        os.close(descriptor)
        fail(f"{root / name} must be a uniquely linked, owner-owned safe regular file"
             + (f" with mode {exact_mode:04o}" if exact_mode is not None else ""))
    return descriptor

def validate_config():
    descriptor = open_validated("config")
    if descriptor is None:
        return False
    try:
        with os.fdopen(descriptor, encoding="utf-8", closefd=False) as stream:
            pairs = json.load(stream, object_pairs_hook=JsonObject,
                              parse_constant=reject_json_constant)
    except (OSError, UnicodeError, json.JSONDecodeError, ValueError) as error:
        os.close(descriptor)
        fail(f"failed to parse {root / 'config'}: {error}")
    os.close(descriptor)
    if not isinstance(pairs, JsonObject):
        fail(f"{root / 'config'}: root must be a JSON object")
    values = [value for key, value in pairs if key == "port"]
    if len(values) > 1:
        fail(f'{root / "config"}: duplicate "port" keys are ambiguous')
    if values:
        port = values[0]
        if isinstance(port, bool) or not isinstance(port, int) or not 1 <= port <= 65535:
            fail(f'{root / "config"}: "port" must be a JSON integer from 1 through 65535')
    return True

def validate_token():
    descriptor = open_validated("token", 0o600)
    if descriptor is None:
        return False
    try:
        raw = os.read(descriptor, 128)
    finally:
        os.close(descriptor)
    try:
        token = raw.decode("ascii")
    except UnicodeError as error:
        fail(f"failed to parse {root / 'token'}: {error}")
    if token.endswith("\r\n"):
        token = token[:-2]
    elif token.endswith("\n") or token.endswith("\r"):
        token = token[:-1]
    if (len(token) != 64
            or any(character not in "0123456789abcdef" for character in token)):
        fail(f"{root / 'token'} must contain exactly 64 lowercase hexadecimal characters")
    return True

def validate_service_plane_file(name):
    descriptor = open_validated(name, 0o600)
    if descriptor is None:
        return False
    os.close(descriptor)
    return True

def publish(name, contents, validator):
    temporary = f"{temporary_prefix}.{name}.{secrets.token_hex(8)}"
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    descriptor = os.open(temporary, flags, 0o600, dir_fd=root_fd)
    try:
        with os.fdopen(descriptor, "wb", closefd=True) as output:
            descriptor = -1
            output.write(contents)
            output.flush()
            os.fsync(output.fileno())
        try:
            os.link(temporary, name, src_dir_fd=root_fd, dst_dir_fd=root_fd,
                    follow_symlinks=False)
        except FileExistsError:
            pass
        os.unlink(temporary, dir_fd=root_fd)
        os.fsync(root_fd)
        if not validator():
            fail(f"{root / name} disappeared during publication")
    finally:
        if descriptor >= 0:
            os.close(descriptor)
        try:
            os.unlink(temporary, dir_fd=root_fd)
        except FileNotFoundError:
            pass

try:
    if not validate_config():
        publish("config", b"{}\n", validate_config)
    if not validate_token():
        publish("token", (secrets.token_hex(32) + "\n").encode("ascii"), validate_token)
    if not validate_service_plane_file("service-plane.json"):
        publish("service-plane.json", b'{"schema":1,"remote":{"enabled":false}}\n',
                lambda: validate_service_plane_file("service-plane.json"))
    for name in ("service-plane-trust-roots.pem", "service-plane-certificate.pem",
                 "service-plane-private-key.pem"):
        if not validate_service_plane_file(name):
            publish(name, b"", lambda name=name: validate_service_plane_file(name))
finally:
    os.close(root_fd)
PY

# Configuration, token, and managed-path validation deliberately precede the
# first Docker invocation. A malformed local state must not touch image state.
docker compose version >/dev/null 2>&1 || fail "Docker Compose v2 is required"

verify_release() {
  release=$1
  CENTURION_RELEASE=$release CENTURION_REVISION=$revision \
    CENTURION_PLATFORM=$host_platform python3 - <<'PY'
import hashlib
import json
import os
import pathlib
import stat
import sys

release = pathlib.Path(os.environ["CENTURION_RELEASE"])
revision = os.environ["CENTURION_REVISION"]
platform = os.environ["CENTURION_PLATFORM"]

def fail(message):
    print(f"centurion installer error: {message}", file=sys.stderr)
    raise SystemExit(64)

if release.is_symlink() or not release.is_dir():
    fail(f"{release} must be an immutable release directory")
if release.stat().st_uid != os.getuid():
    fail(f"{release} is not owned by the invoking user")
if stat.S_IMODE(release.stat().st_mode) != 0o700:
    fail(f"{release} must have mode 0700")
required = {
    "bin/centurion": True,
    "bin/centurion-stack": True,
    "compose.yaml": False,
    "compose.remote-tls.yaml": False,
    "release.env": False,
    "release.json": False,
    "release-digests.json": False,
}
for relative, executable in required.items():
    path = release / relative
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or stat.S_ISLNK(info.st_mode) or info.st_nlink != 1:
        fail(f"{path} must be a uniquely linked regular file")
    if info.st_mode & 0o022:
        fail(f"{path} must not be group- or world-writable")
    if executable and not info.st_mode & stat.S_IXUSR:
        fail(f"{path} must be executable")
for path in release.rglob("*"):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or not (stat.S_ISDIR(info.st_mode) or stat.S_ISREG(info.st_mode)):
        fail(f"{path} must be a real directory or regular file")
    if stat.S_ISREG(info.st_mode) and info.st_nlink != 1:
        fail(f"{path} must be a uniquely linked regular file")
    if info.st_uid != os.getuid():
        fail(f"{path} is not owned by the invoking user")
    if info.st_mode & 0o022:
        fail(f"{path} must not be group- or world-writable")
metadata = json.loads((release / "release.json").read_text(encoding="utf-8"))
if metadata.get("schema") != 1 or metadata.get("revision") != revision:
    fail(f"{release}/release.json does not describe revision {revision}")
if metadata.get("host_platform") != platform:
    fail(f"{release} was installed for {metadata.get('host_platform')}, not {platform}")
image_id = metadata.get("daemon_image_id", "")
if not image_id.startswith("sha256:") or len(image_id) != 71:
    fail(f"{release}/release.json has an invalid daemon image id")
if metadata.get("daemon_image_tag") != f"centuriond:local-{revision}":
    fail(f"{release}/release.json has an invalid daemon image tag")

# The digest document covers every other regular release asset, including the
# metadata that authorizes the image. Its exact key set is itself validated so
# adding, removing, or replacing any CLI, launcher, Compose, env, library, or
# metadata file makes reuse fail closed.
digest_document = json.loads((release / "release-digests.json").read_text(encoding="utf-8"))
if digest_document.get("schema") != 1:
    fail(f"{release}/release-digests.json has an unsupported schema")
digests = digest_document.get("assets")
if not isinstance(digests, dict):
    fail(f"{release}/release-digests.json has no asset digest map")
actual_assets = {
    path.relative_to(release).as_posix()
    for path in release.rglob("*")
    if path.is_file() and path.name != "release-digests.json"
}
required_directories = {"bin", "lib"}
recorded_directories = digest_document.get("directories")
actual_directories = {
    path.relative_to(release).as_posix()
    for path in release.rglob("*")
    if path.is_dir()
}
if recorded_directories != sorted(required_directories) or actual_directories != required_directories:
    fail(f"{release}/release-digests.json does not describe the exact release directory topology")
if set(digests) != actual_assets:
    fail(f"{release}/release-digests.json does not describe the complete release")
for relative in sorted(actual_assets):
    expected = digests.get(relative)
    if not isinstance(expected, str) or len(expected) != 64 or any(c not in "0123456789abcdef" for c in expected):
        fail(f"{release}/release-digests.json has an invalid digest for {relative}")
    actual = hashlib.sha256((release / relative).read_bytes()).hexdigest()
    if actual != expected:
        fail(f"{release}/{relative} does not match its recorded digest")
print(image_id)
PY
}

if [ -L "$release_dir" ]; then
  fail "$release_dir must be a real release directory, not a symlink"
elif [ -e "$release_dir" ]; then
  recorded_id=$(verify_release "$release_dir")
  tag_id=$(docker image inspect --format '{{.Id}}' "$daemon_tag" 2>/dev/null) ||
    fail "the installed daemon image $daemon_tag is missing"
  [ "$tag_id" = "$recorded_id" ] ||
    fail "$daemon_tag resolves to $tag_id, not the installed release image $recorded_id"
else
  [ ! -e "$stage" ] || fail "unsafe pre-existing staging path: $stage"
  mkdir "$stage"
  stage_owned=1
  chmod 0700 "$stage"
  mkdir "$stage/bin" "$stage/lib"
  chmod 0755 "$stage/bin" "$stage/lib"

  if docker image inspect "$temporary_daemon_tag" >/dev/null 2>&1; then
    fail "refusing to replace pre-existing temporary daemon tag $temporary_daemon_tag"
  fi
  docker build --file "$repo_root/docker/centuriond.Dockerfile" --target runtime \
    --tag "$temporary_daemon_tag" "$repo_root"
  temporary_daemon_tag_owned=1
  daemon_id=$(docker image inspect --format '{{.Id}}' "$temporary_daemon_tag") ||
    fail "could not inspect the built daemon image"
  case $daemon_id in sha256:????????????????????????????????????????????????????????????????) ;; *)
    fail "Docker returned an invalid daemon image id: $daemon_id" ;;
  esac
  if old_id=$(docker image inspect --format '{{.Id}}' "$daemon_tag" 2>/dev/null); then
    [ "$old_id" = "$daemon_id" ] ||
      fail "refusing to replace immutable tag $daemon_tag ($old_id) with $daemon_id"
  else
    docker image tag "$temporary_daemon_tag" "$daemon_tag"
    claimed_daemon_tag=1
  fi

  if [ "$host_platform" = linux ]; then
    docker build --file "$repo_root/docker/centuriond.Dockerfile" \
      --build-arg 'CENTURION_CLI_RPATH=$ORIGIN/../lib' --target cli-artifact \
      --tag "$cli_tag" "$repo_root"
    docker run --rm --user "$host_uid:$host_gid" --volume "$stage:/output" "$cli_tag"
    [ -x "$stage/centurion" ] || fail "Linux CLI export did not produce an executable"
    mv "$stage/centurion" "$stage/bin/centurion"
    [ -d "$stage/lib" ] && [ -n "$(find "$stage/lib" -type f -o -type l | head -n 1)" ] ||
      fail "Linux CLI export did not include its pinned runtime libraries"
    # ADR-0008 permits only current plus the stable bin selection symlinks in
    # the managed tree.
    # Resolve the export image's SONAME links into ordinary installed files.
    CENTURION_LIB_DIR=$stage/lib python3 - <<'PY'
import os
import pathlib
import stat
import sys

root = pathlib.Path(os.environ["CENTURION_LIB_DIR"])
for path in root.iterdir():
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode):
        resolved = path.resolve(strict=True)
        try:
            resolved.relative_to(root.resolve())
        except ValueError:
            print(f"centurion installer error: runtime-library link escapes the bundle: {path}", file=sys.stderr)
            raise SystemExit(64)
        data = resolved.read_bytes()
        path.unlink()
        path.write_bytes(data)
        path.chmod(0o644)
    elif not stat.S_ISREG(info.st_mode):
        print(f"centurion installer error: unsafe runtime-library entry: {path}", file=sys.stderr)
        raise SystemExit(64)
PY
    # This executes the exported binary in its final bin/ + ../lib layout, so
    # an incompatible runpath or missing pinned runtime fails before publish.
    set +e
    "$stage/bin/centurion" --help >/dev/null 2>&1
    cli_probe_status=$?
    set -e
    [ "$cli_probe_status" = 0 ] ||
      fail "installed Linux CLI probe returned $cli_probe_status instead of its expected help status"
  else
    (cd "$repo_root" && cmake --preset release)
    (cd "$repo_root" && cmake --build --preset release --target centurion-cli)
    [ -x "$repo_root/build/release/bin/centurion" ] || fail "native macOS CLI build did not produce an executable"
    cp "$repo_root/build/release/bin/centurion" "$stage/bin/centurion"
  fi

  # Prove that the final installed executable includes both interactive entry
  # points.  Deliberately malformed invocations stop at argument parsing, so
  # this probe never connects to or mutates an operator daemon/session.
  for interactive_command in repl tui; do
    set +e
    interactive_probe=$(
      "$stage/bin/centurion" "$interactive_command" --centurion-install-probe 2>&1
    )
    interactive_probe_status=$?
    set -e
    [ "$interactive_probe_status" = 2 ] ||
      fail "installed $interactive_command command probe returned $interactive_probe_status instead of its expected usage status"
    expected_probe="usage: centurion $interactive_command [--config-dir <path>] [--session <id>]"
    [ "$interactive_probe" = "$expected_probe" ] ||
      fail "installed CLI does not expose the expected $interactive_command command"
  done

  launcher_source=$repo_root/packaging/installed/centurion-stack
  [ -f "$launcher_source" ] && [ ! -L "$launcher_source" ] ||
    fail "installed stack launcher source is missing or unsafe: $launcher_source"
  cp "$launcher_source" "$stage/bin/centurion-stack"
  cp "$repo_root/packaging/installed/compose.yaml" "$stage/compose.yaml"
  cp "$repo_root/packaging/installed/compose.remote-tls.yaml" "$stage/compose.remote-tls.yaml"
  chmod 0755 "$stage/bin/centurion" "$stage/bin/centurion-stack"
  chmod 0644 "$stage/compose.yaml" "$stage/compose.remote-tls.yaml"

  cat >"$stage/release.env" <<EOF
CENTURION_RELEASE_REVISION=$revision
CENTURIOND_IMAGE_ID=$daemon_id
CENTURIOND_IMAGE_TAG=$daemon_tag
EOF
  chmod 0644 "$stage/release.env"
  CENTURION_METADATA=$stage/release.json CENTURION_REVISION=$revision \
    CENTURION_IMAGE_ID=$daemon_id CENTURION_IMAGE_TAG=$daemon_tag \
    CENTURION_PLATFORM=$host_platform python3 - <<'PY'
import json
import os
import pathlib

metadata = {
    "schema": 1,
    "revision": os.environ["CENTURION_REVISION"],
    "host_platform": os.environ["CENTURION_PLATFORM"],
    "daemon_image_id": os.environ["CENTURION_IMAGE_ID"],
    "daemon_image_tag": os.environ["CENTURION_IMAGE_TAG"],
}
pathlib.Path(os.environ["CENTURION_METADATA"]).write_text(
    json.dumps(metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8")
PY
  chmod 0644 "$stage/release.json"
  CENTURION_RELEASE=$stage python3 - <<'PY'
import hashlib
import json
import os
import pathlib

release = pathlib.Path(os.environ["CENTURION_RELEASE"])
assets = {}
for path in sorted(release.rglob("*")):
    if path.is_file() and path.name != "release-digests.json":
        assets[path.relative_to(release).as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
(release / "release-digests.json").write_text(
    json.dumps({"schema": 1, "directories": ["bin", "lib"], "assets": assets},
               indent=2, sort_keys=True) + "\n",
    encoding="utf-8",
)
PY
  chmod 0644 "$stage/release-digests.json"
  verify_release "$stage" >/dev/null
  mv "$stage" "$release_dir"
  stage_owned=0
  release_published=1
  claimed_daemon_tag=0
  recorded_id=$daemon_id
fi

# Recheck the mutable diagnostic tag immediately before selecting the release.
tag_id=$(docker image inspect --format '{{.Id}}' "$daemon_tag" 2>/dev/null) ||
  fail "the installed daemon image $daemon_tag disappeared before selection"
[ "$tag_id" = "$recorded_id" ] ||
  fail "$daemon_tag changed before selection ($tag_id instead of $recorded_id)"

# The image ID is the runtime authority; after proving the diagnostic tag still
# names that exact content, verify its compiled console protocol metadata.
# Provider/chat readiness remains dynamic and is not asserted by this label.
console_capability=$(docker image inspect --format '{{ index .Config.Labels "io.centurion.capability.console" }}' "$recorded_id" 2>/dev/null) ||
  fail "could not inspect console capability metadata on installed daemon image $recorded_id"
[ "$console_capability" = 1 ] ||
  fail "installed daemon image $recorded_id does not advertise console capability version 1"
catalog_capability=$(docker image inspect --format '{{ index .Config.Labels "io.centurion.capability.console.command-catalog" }}' "$recorded_id" 2>/dev/null) ||
  fail "could not inspect command-catalog capability metadata on installed daemon image $recorded_id"
[ "$catalog_capability" = 9 ] ||
  fail "installed daemon image $recorded_id does not advertise command catalog version 9"

ln -s "releases/$revision" "$current_tmp"
current_tmp_owned=1
CENTURION_CURRENT_TMP=$current_tmp CENTURION_CURRENT=$install_root/current python3 - <<'PY'
import os
os.replace(os.environ["CENTURION_CURRENT_TMP"], os.environ["CENTURION_CURRENT"])
PY
current_tmp_owned=0
if [ ! -e "$install_root/bin" ] && [ ! -L "$install_root/bin" ]; then
  ln -s "current/bin" "$bin_tmp"
  bin_tmp_owned=1
  CENTURION_BIN_TMP=$bin_tmp CENTURION_BIN=$install_root/bin python3 - <<'PY'
import os
os.replace(os.environ["CENTURION_BIN_TMP"], os.environ["CENTURION_BIN"])
PY
  bin_tmp_owned=0
fi
trap - EXIT HUP INT TERM
cleanup

echo "Centurion $revision installed at $release_dir"
echo "Provider authentication persists at $state_root/auth"
echo "Add $install_root/bin to PATH (shell startup files were not modified)."
