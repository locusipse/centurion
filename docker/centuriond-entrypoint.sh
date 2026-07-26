#!/bin/sh

# ADR-0006: initialize only Centurion-owned paths while privileged, then run
# every daemon operation (including the healthcheck) as the selected non-root
# identity. This is deliberately not a general-purpose root command runner.
set -eu

fail() {
  echo "centuriond container identity error: $*" >&2
  exit 64
}

is_nonzero_id() {
  case $1 in
    ''|*[!0-9]*|0) return 1 ;;
    *) return 0 ;;
  esac
}

case ${CENTURION_HOST_PLATFORM:-} in
  linux)
    is_nonzero_id "${CENTURION_HOST_UID:-}" ||
      fail "CENTURION_HOST_UID must be the invoking Linux user's non-zero numeric uid; start the stack with scripts/compose.sh"
    is_nonzero_id "${CENTURION_HOST_GID:-}" ||
      fail "CENTURION_HOST_GID must be the invoking Linux user's non-zero numeric gid; start the stack with scripts/compose.sh"
    runtime_uid=$CENTURION_HOST_UID
    runtime_gid=$CENTURION_HOST_GID
    ;;
  darwin)
    # Docker Desktop virtualizes host bind ownership. macOS ids are not Linux
    # host ownership and must not be copied into the VM namespace.
    runtime_uid=1000
    runtime_gid=1000
    ;;
  *)
    fail "CENTURION_HOST_PLATFORM must be linux or darwin; start the stack with scripts/compose.sh"
    ;;
esac

config_dir=/home/centurion/.centurion
data_dir=/var/lib/centuriond
config_bind_mode=${CENTURION_CONFIG_BIND_MODE:-directory}

case $config_bind_mode in
  directory|files) ;;
  *) fail "CENTURION_CONFIG_BIND_MODE must be directory or files" ;;
esac

# Keep a real image-local identity for diagnostics and libraries that resolve
# the effective uid through NSS. Reject an accidental collision rather than
# aliasing the daemon to an unrelated packaged account.
if awk -F: -v uid="$runtime_uid" '$3 == uid && $1 != "centurion" { found = 1 } END { exit !found }' /etc/passwd; then
  fail "selected runtime uid $runtime_uid already belongs to another image account"
fi
if awk -F: -v gid="$runtime_gid" '$3 == gid && $1 != "centurion" { found = 1 } END { exit !found }' /etc/group; then
  fail "selected runtime gid $runtime_gid already belongs to another image group"
fi
sed -i '/^centurion:/d' /etc/passwd
sed -i '/^centurion:/d' /etc/group
printf 'centurion:x:%s:\n' "$runtime_gid" >>/etc/group
printf 'centurion:x:%s:%s:Centurion daemon:/home/centurion:/usr/sbin/nologin\n' \
  "$runtime_uid" "$runtime_gid" >>/etc/passwd

validate_bound_file() {
  path=$1
  label=$2
  [ -L "$path" ] && fail "$label must be a regular file, not a symlink or special file: $path"
  [ ! -e "$path" ] && return 0
  [ -f "$path" ] || fail "$label must be a regular file, not a symlink or special file: $path"
}

[ ! -L "$config_dir" ] && [ -d "$config_dir" ] ||
  fail "$config_dir must be a real directory"

config_owner=$(stat -c %u "$config_dir")
if [ "$config_bind_mode" = files ]; then
  # ADR-0008's installed topology mounts only the two files. A root-owned
  # image-layer parent would otherwise be unwritable by a mapped Linux uid.
  # The marker proves this is the directory baked into this image rather than
  # an operator-controlled directory bind. Change only the parent inode; the
  # mounted files are validated below and are never chowned or chmodded here.
  marker=$config_dir/.centurion-image-config-root-v1
  mountpoint -q "$config_dir" &&
    fail "$config_dir must be the image-local directory in files mode, not a mount point"
  mountpoint -q "$marker" &&
    fail "files mode configuration-root marker must come from the image, not a mount point"
  [ ! -L "$marker" ] && [ -f "$marker" ] ||
    fail "files mode requires the image-local configuration-root marker"
  [ "$(stat -c '%u:%g:%a:%h' "$marker")" = 0:0:444:1 ] ||
    fail "files mode configuration-root marker metadata is invalid"
  [ "$(cat "$marker")" = centurion-installed-file-bind-root-v1 ] ||
    fail "files mode configuration-root marker contents are invalid"
  case $config_owner in
    0|"$runtime_uid") ;;
    *) fail "$config_dir has unexpected image-layer owner uid $config_owner in files mode" ;;
  esac

  validate_bound_file "$config_dir/config" config
  validate_bound_file "$config_dir/token" token
  [ -e "$config_dir/config" ] && mountpoint -q "$config_dir/config" ||
    fail "files mode requires config to be an individual file mount"
  [ -e "$config_dir/token" ] && mountpoint -q "$config_dir/token" ||
    fail "files mode requires token to be an individual file mount"

  chown "$runtime_uid:$runtime_gid" "$config_dir"
  chmod 0700 "$config_dir"
else
  if [ "$CENTURION_HOST_PLATFORM" = linux ] && [ "$config_owner" != "$runtime_uid" ]; then
    fail "$config_dir is owned by uid $config_owner, expected $runtime_uid; on the host run: sudo chown $(printf '%s:%s' "$runtime_uid" "$runtime_gid") \"\$HOME/.centurion\""
  fi

  # Docker Desktop's VM ownership is not the macOS account identity. Give the
  # fixed fallback identity access to the directory bind without recursively
  # rewriting host configuration.
  if [ "$CENTURION_HOST_PLATFORM" = darwin ]; then
    chown "$runtime_uid:$runtime_gid" "$config_dir"
  fi
  chmod 0700 "$config_dir"

  validate_bound_file "$config_dir/config" config
  validate_bound_file "$config_dir/token" token
fi

is_exact_token_file() {
  path=$1
  # Inspect bytes through od instead of a shell variable: command substitution
  # cannot represent NUL and strips trailing newlines. The only repairable
  # legacy credential is exactly 64 lowercase ASCII hex bytes.
  od -An -v -t x1 "$path" | awk '
    {
      for (field = 1; field <= NF; ++field) {
        ++count
        if ($field !~ /^(3[0-9]|6[1-6])$/) invalid = 1
      }
    }
    END { exit invalid || count != 64 }
  '
}

if [ -e "$config_dir/config" ]; then
  config_file_owner=$(stat -c %u "$config_dir/config")
  config_file_mode=$(stat -c %a "$config_dir/config")
  config_file_links=$(stat -c %h "$config_dir/config")
  if [ "$config_bind_mode" = files ]; then
    [ "$config_file_links" = 1 ] || fail "config must have exactly one hard link in files mode"
    config_write_bits=$(stat -c %A "$config_dir/config" | cut -c6,9)
    case $config_write_bits in
      *w*) fail "config must not be group- or world-writable in files mode, found mode $config_file_mode" ;;
    esac
  fi
  if [ "$config_file_owner" != "$runtime_uid" ] && [ "$CENTURION_HOST_PLATFORM" = linux ]; then
    fail "config is owned by uid $config_file_owner, expected $runtime_uid; repair its ownership on the host"
  fi
fi

if [ -e "$config_dir/token" ]; then
  token_owner=$(stat -c %u "$config_dir/token")
  token_mode=$(stat -c %a "$config_dir/token")
  token_links=$(stat -c %h "$config_dir/token")
  [ "$token_mode" = 600 ] || fail "token must have mode 600, found $token_mode; on the host run: chmod 600 \"\$HOME/.centurion/token\""
  if [ "$config_bind_mode" = files ]; then
    [ "$token_links" = 1 ] || fail "token must have exactly one hard link in files mode"
    if [ "$CENTURION_HOST_PLATFORM" = linux ] && [ "$token_owner" != "$runtime_uid" ]; then
      fail "token is owned by uid $token_owner, expected $runtime_uid; repair its ownership on the host"
    fi
  elif [ "$token_owner" = 0 ] && [ "$runtime_uid" != 0 ]; then

    # Narrow legacy repair: only the known token, only a regular 0600 file,
    # and only after validating its exact byte representation.
    is_exact_token_file "$config_dir/token" ||
      fail "refusing to change ownership of root-owned token with invalid contents: $config_dir/token"
    chown "$runtime_uid:$runtime_gid" "$config_dir/token"
  elif [ "$token_owner" != "$runtime_uid" ]; then
    fail "token is owned by uid $token_owner, expected $runtime_uid; repair its ownership on the host"
  fi
fi

[ ! -L "$data_dir" ] && [ -d "$data_dir" ] || fail "$data_dir must be a real directory"
for entry in "$data_dir"/* "$data_dir"/.[!.]* "$data_dir"/..?*; do
  [ -L "$entry" ] && fail "unexpected database symlink: $entry"
  [ -e "$entry" ] || continue
  case ${entry##*/} in
    centurion.db|centurion.db-wal|centurion.db-shm)
      [ -f "$entry" ] || fail "unexpected database file type: $entry"
      chown "$runtime_uid:$runtime_gid" "$entry"
      ;;
    artifacts)
      # Artifact staging and publication roots are created beside the durable
      # database by the daemon before it becomes ready. A healthcheck re-enters
      # this entrypoint, so admit only that real directory; its children remain
      # subject to the daemon's owner-only artifact-root validation.
      [ -d "$entry" ] || fail "artifact root must be a real directory: $entry"
      chown "$runtime_uid:$runtime_gid" "$entry"
      ;;
    *) fail "unexpected entry in daemon-owned database volume: $entry" ;;
  esac
done
chown "$runtime_uid:$runtime_gid" "$data_dir"
chmod 0700 "$data_dir"

# ADR-0032 service-plane runtime directory. The daemon composes an owner-only
# Unix gRPC listener that binds its socket beneath ~/.centurion/runtime and
# validates that directory is owner-owned mode 0700 (centurion::config
# load_service_plane_snapshot). Compose mounts a dedicated named volume here so
# the socket lives on a real filesystem (never a virtiofs bind) and stays
# isolated per project; a fresh named volume is root-owned, so give the mapped
# daemon identity exclusive ownership before it binds. The daemon only creates
# and unlinks its own socket — it never repairs this directory's ownership, and
# this is deliberately not a general-purpose runtime command runner.
runtime_dir=$config_dir/runtime
[ ! -L "$runtime_dir" ] || fail "$runtime_dir must be a real directory, not a symlink"
if [ -e "$runtime_dir" ] && [ ! -d "$runtime_dir" ]; then
  fail "$runtime_dir must be a real directory"
fi
mkdir -p "$runtime_dir"
for entry in "$runtime_dir"/* "$runtime_dir"/.[!.]* "$runtime_dir"/..?*; do
  [ -L "$entry" ] && fail "unexpected symlink in the service-plane runtime directory: $entry"
  [ -e "$entry" ] || continue
  case ${entry##*/} in
    centuriond-v1.sock)
      # A stale socket from a prior run; the daemon's unlink guard clears it.
      [ -S "$entry" ] || fail "unexpected non-socket at the service-plane socket path: $entry"
      chown "$runtime_uid:$runtime_gid" "$entry"
      ;;
    *) fail "unexpected entry in the service-plane runtime directory: $entry" ;;
  esac
done
chown "$runtime_uid:$runtime_gid" "$runtime_dir"
chmod 0700 "$runtime_dir"

if [ "$#" -eq 1 ] && [ "$1" = --healthcheck ]; then
  # ADR-0004's in-container target is fixed even when the host publishes a
  # config-resolved non-default port. Probe the same target Compose passes to
  # the long-lived daemon instead of re-reading the host-facing config port.
  set -- /usr/local/bin/centuriond --healthcheck --listen-port 47932
else
  case ${1:-} in
    --*) set -- /usr/local/bin/centuriond "$@" ;;
    *) fail "only centuriond options and --healthcheck are supported" ;;
  esac
fi

exec setpriv --reuid="$runtime_uid" --regid="$runtime_gid" --clear-groups --no-new-privs "$@"
