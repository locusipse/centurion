#!/bin/sh
set -eu

image=${CENTURIOND_TEST_IMAGE:-centurion-dev-centuriond:latest}
prefix=centurion-identity-guards-$$
config_volume=$prefix-config
db_volume=$prefix-db
uid_collision_config_volume=$prefix-uid-collision-config
uid_collision_db_volume=$prefix-uid-collision-db
gid_collision_config_volume=$prefix-gid-collision-config
gid_collision_db_volume=$prefix-gid-collision-db
installed_state_volume=$prefix-installed-state
installed_db_volume=$prefix-installed-db
fake_marker_volume=$prefix-fake-marker
unsafe_directory_volume=$prefix-unsafe-directory
tmp=$(mktemp -d)
cleanup() {
  docker volume rm -f "$config_volume" "$db_volume" \
    "$uid_collision_config_volume" "$uid_collision_db_volume" \
    "$gid_collision_config_volume" "$gid_collision_db_volume" \
    "$installed_state_volume" "$installed_db_volume" \
    "$fake_marker_volume" "$unsafe_directory_volume" >/dev/null 2>&1 || true
  rm -rf "$tmp"
}
trap cleanup EXIT HUP INT TERM
docker volume create "$config_volume" >/dev/null
docker volume create "$db_volume" >/dev/null
docker volume create "$uid_collision_config_volume" >/dev/null
docker volume create "$uid_collision_db_volume" >/dev/null
docker volume create "$gid_collision_config_volume" >/dev/null
docker volume create "$gid_collision_db_volume" >/dev/null
docker volume create "$installed_state_volume" >/dev/null
docker volume create "$installed_db_volume" >/dev/null
docker volume create "$fake_marker_volume" >/dev/null
docker volume create "$unsafe_directory_volume" >/dev/null

run_daemon() {
  docker run --rm \
    -e CENTURION_HOST_PLATFORM=linux \
    -e CENTURION_HOST_UID=1234 \
    -e CENTURION_HOST_GID=5678 \
    -v "$config_volume:/home/centurion/.centurion" \
    -v "$db_volume:/var/lib/centuriond" \
    "$image" --database /var/lib/centuriond/centurion.db \
      --migrations /usr/share/centuriond/migrations --migrate-only
}

if docker run --rm \
    -v "$config_volume:/home/centurion/.centurion" \
    -v "$db_volume:/var/lib/centuriond" \
    "$image" --migrate-only >"$tmp/missing.out" 2>&1; then
  echo "MISMATCH: missing identity unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'CENTURION_HOST_PLATFORM must be linux or darwin' "$tmp/missing.out"
echo "OK: missing platform identity fails clearly"

packaged_uid=$(docker run --rm --entrypoint awk "$image" -F: \
  '$1 != "root" && $1 != "centurion" && $3 != 0 { print $3; exit }' /etc/passwd)
[ -n "$packaged_uid" ] || { echo "MISMATCH: image has no packaged non-root uid for collision test" >&2; exit 1; }
if docker run --rm \
    -e CENTURION_HOST_PLATFORM=linux \
    -e CENTURION_HOST_UID="$packaged_uid" \
    -e CENTURION_HOST_GID=5678 \
    -v "$uid_collision_config_volume:/home/centurion/.centurion" \
    -v "$uid_collision_db_volume:/var/lib/centuriond" \
    "$image" --database /var/lib/centuriond/centurion.db \
      --migrations /usr/share/centuriond/migrations --migrate-only >"$tmp/uid-collision.out" 2>&1; then
  echo "MISMATCH: packaged uid collision unexpectedly succeeded" >&2
  exit 1
fi
grep -q "selected runtime uid $packaged_uid already belongs to another image account" "$tmp/uid-collision.out"
docker run --rm --entrypoint /bin/sh -v "$uid_collision_db_volume:/data" "$image" -c \
  'test -z "$(find /data -mindepth 1 -maxdepth 1 -print -quit)"'
echo "OK: packaged uid collision fails before daemon or migration execution"

packaged_gid=$(docker run --rm --entrypoint awk "$image" -F: \
  '$1 != "root" && $1 != "centurion" && $3 != 0 { print $3; exit }' /etc/group)
[ -n "$packaged_gid" ] || { echo "MISMATCH: image has no packaged non-root gid for collision test" >&2; exit 1; }
if docker run --rm \
    -e CENTURION_HOST_PLATFORM=linux \
    -e CENTURION_HOST_UID=1234 \
    -e CENTURION_HOST_GID="$packaged_gid" \
    -v "$gid_collision_config_volume:/home/centurion/.centurion" \
    -v "$gid_collision_db_volume:/var/lib/centuriond" \
    "$image" --database /var/lib/centuriond/centurion.db \
      --migrations /usr/share/centuriond/migrations --migrate-only >"$tmp/gid-collision.out" 2>&1; then
  echo "MISMATCH: packaged gid collision unexpectedly succeeded" >&2
  exit 1
fi
grep -q "selected runtime gid $packaged_gid already belongs to another image group" "$tmp/gid-collision.out"
docker run --rm --entrypoint /bin/sh -v "$gid_collision_db_volume:/data" "$image" -c \
  'test -z "$(find /data -mindepth 1 -maxdepth 1 -print -quit)"'
echo "OK: packaged gid collision fails before daemon or migration execution"

token=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef

# ADR-0008's installed layout mounts only config and token. Volume subpath
# mounts exercise that real mount topology without depending on Docker
# Desktop's host-bind ownership translation.
docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'printf "%s\n" "{}" >/state/config; printf %s "$1" >/state/token; chmod 0644 /state/config; chmod 0600 /state/token; chown 1234:5678 /state/config /state/token' sh "$token"
installed_before=$(docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'sha256sum /state/config /state/token; stat -c "%n %u:%g %a %h" /state/config /state/token')
docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -e CENTURION_CONFIG_BIND_MODE=files \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/config,volume-subpath=config,readonly" \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/token,volume-subpath=token" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --database /var/lib/centuriond/centurion.db \
    --migrations /usr/share/centuriond/migrations --migrate-only >/dev/null
installed_after=$(docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'sha256sum /state/config /state/token; stat -c "%n %u:%g %a %h" /state/config /state/token')
[ "$installed_after" = "$installed_before" ] || {
  echo "MISMATCH: installed file-bind preflight altered config or token" >&2
  exit 1
}
echo "OK: installed file-bind mode starts under mapped Linux uid without altering mounted config or token"

docker run --rm --entrypoint chmod -v "$installed_state_volume:/state" "$image" 0664 /state/config
unsafe_config_before=$(docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'sha256sum /state/config /state/token; stat -c "%n %u:%g %a %h" /state/config /state/token')
if docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -e CENTURION_CONFIG_BIND_MODE=files \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/config,volume-subpath=config,readonly" \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/token,volume-subpath=token" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --migrate-only >"$tmp/unsafe-config-mode.out" 2>&1; then
  echo "MISMATCH: group-writable installed config unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'config must not be group- or world-writable in files mode, found mode 664' \
  "$tmp/unsafe-config-mode.out"
unsafe_config_after=$(docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'sha256sum /state/config /state/token; stat -c "%n %u:%g %a %h" /state/config /state/token')
[ "$unsafe_config_after" = "$unsafe_config_before" ] || {
  echo "MISMATCH: rejected group-writable config or token was altered" >&2
  exit 1
}
docker run --rm --entrypoint chmod -v "$installed_state_volume:/state" "$image" 0644 /state/config
echo "OK: installed file-bind mode rejects group-writable config without altering either mounted file"

# A mounted file can counterfeit the marker's owner, mode, link count, and
# contents. Prove the entrypoint rejects the mount boundary itself before
# trusting any of those attributes, and that rejection does not mutate it or
# the installed config/token sources.
docker run --rm --entrypoint /bin/sh -v "$fake_marker_volume:/fixture" "$image" -c \
  'printf "%s\n" centurion-installed-file-bind-root-v1 >/fixture/marker; chown 0:0 /fixture/marker; chmod 0444 /fixture/marker; test "$(stat -c %h /fixture/marker)" = 1'
fake_marker_before=$(docker run --rm --entrypoint /bin/sh -v "$fake_marker_volume:/fixture" "$image" -c \
  'sha256sum /fixture/marker; stat -c "%u:%g %a %h" /fixture/marker')
if docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -e CENTURION_CONFIG_BIND_MODE=files \
  --mount "type=volume,src=$fake_marker_volume,dst=/home/centurion/.centurion/.centurion-image-config-root-v1,volume-subpath=marker,readonly" \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/config,volume-subpath=config,readonly" \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/token,volume-subpath=token" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --migrate-only >"$tmp/mounted-marker.out" 2>&1; then
  echo "MISMATCH: individually mounted counterfeit image marker unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'configuration-root marker must come from the image, not a mount point' "$tmp/mounted-marker.out"
fake_marker_after=$(docker run --rm --entrypoint /bin/sh -v "$fake_marker_volume:/fixture" "$image" -c \
  'sha256sum /fixture/marker; stat -c "%u:%g %a %h" /fixture/marker')
installed_after_rejection=$(docker run --rm --entrypoint /bin/sh -v "$installed_state_volume:/state" "$image" -c \
  'sha256sum /state/config /state/token; stat -c "%n %u:%g %a %h" /state/config /state/token')
[ "$fake_marker_after" = "$fake_marker_before" ] || {
  echo "MISMATCH: rejected counterfeit marker was altered" >&2
  exit 1
}
[ "$installed_after_rejection" = "$installed_before" ] || {
  echo "MISMATCH: mounted-marker rejection altered config or token" >&2
  exit 1
}
echo "OK: files mode rejects an individually mounted counterfeit marker without mutating any mounted file"

if docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -e CENTURION_CONFIG_BIND_MODE=files \
  --mount "type=volume,src=$installed_state_volume,dst=/home/centurion/.centurion/config,volume-subpath=config,readonly" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --migrate-only >"$tmp/missing-file-mount.out" 2>&1; then
  echo "MISMATCH: files mode without a token mount unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'files mode requires token to be an individual file mount' "$tmp/missing-file-mount.out"
echo "OK: installed file-bind mode rejects a missing individual token mount"

if docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -e CENTURION_CONFIG_BIND_MODE=invalid \
  -v "$config_volume:/home/centurion/.centurion" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --migrate-only >"$tmp/invalid-bind-mode.out" 2>&1; then
  echo "MISMATCH: invalid configuration bind mode unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'CENTURION_CONFIG_BIND_MODE must be directory or files' "$tmp/invalid-bind-mode.out"
echo "OK: configuration bind mode rejects unknown values"

docker run --rm --entrypoint /bin/sh -v "$unsafe_directory_volume:/config" "$image" -c \
  ': >/config/sentinel; chown 2345:6789 /config /config/sentinel; chmod 700 /config'
if docker run --rm \
  -e CENTURION_HOST_PLATFORM=linux \
  -e CENTURION_HOST_UID=1234 \
  -e CENTURION_HOST_GID=5678 \
  -v "$unsafe_directory_volume:/home/centurion/.centurion" \
  -v "$installed_db_volume:/var/lib/centuriond" \
  "$image" --migrate-only >"$tmp/unsafe-directory-owner.out" 2>&1; then
  echo "MISMATCH: unsafe development directory owner unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'is owned by uid 2345, expected 1234' "$tmp/unsafe-directory-owner.out"
unsafe_owner=$(docker run --rm --entrypoint stat -v "$unsafe_directory_volume:/config" "$image" -c %u /config)
[ "$unsafe_owner" = 2345 ] || { echo "MISMATCH: unsafe directory was re-owned to $unsafe_owner" >&2; exit 1; }
echo "OK: development directory-bind mode still refuses unsafe ownership without repair"

docker run --rm --entrypoint /bin/sh \
  -v "$config_volume:/config" "$image" -c \
  'chown 1234:5678 /config; chmod 700 /config; printf %s "$1" >/config/token; chmod 600 /config/token; chown 0:0 /config/token' sh "$token"
run_daemon >/dev/null
repaired=$(docker run --rm --entrypoint stat -v "$config_volume:/config" "$image" -c '%u:%g %a' /config/token)
[ "$repaired" = '1234:5678 600' ] || { echo "MISMATCH: repaired token stat is $repaired" >&2; exit 1; }
echo "OK: valid legacy root-owned 0600 token is narrowly repaired to 1234:5678"

docker run --rm --entrypoint /bin/sh \
  -v "$config_volume:/config" "$image" -c \
  'printf "%s0" "$1" >/config/token; chmod 600 /config/token; chown 0:0 /config/token' sh "$token"
if run_daemon >"$tmp/long-token.out" 2>&1; then
  echo "MISMATCH: 65-byte root-owned token unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'refusing to change ownership of root-owned token with invalid contents' "$tmp/long-token.out"
long_token_owner=$(docker run --rm --entrypoint stat -v "$config_volume:/config" "$image" -c '%u:%g' /config/token)
[ "$long_token_owner" = '0:0' ] || { echo "MISMATCH: invalid 65-byte token was chowned to $long_token_owner" >&2; exit 1; }
echo "OK: 65-byte root-owned token is rejected without changing ownership"

docker run --rm --entrypoint /bin/sh \
  -v "$config_volume:/config" "$image" -c \
  'printf "%s\000" "$1" >/config/token; chmod 600 /config/token; chown 0:0 /config/token' sh "$token"
if run_daemon >"$tmp/nul-token.out" 2>&1; then
  echo "MISMATCH: NUL-containing root-owned token unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'refusing to change ownership of root-owned token with invalid contents' "$tmp/nul-token.out"
nul_token_owner=$(docker run --rm --entrypoint stat -v "$config_volume:/config" "$image" -c '%u:%g' /config/token)
[ "$nul_token_owner" = '0:0' ] || { echo "MISMATCH: NUL-containing token was chowned to $nul_token_owner" >&2; exit 1; }
echo "OK: NUL-containing root-owned token is rejected without changing ownership"

docker run --rm --entrypoint chmod -v "$config_volume:/config" "$image" 0644 /config/token
if run_daemon >"$tmp/mode.out" 2>&1; then
  echo "MISMATCH: unsafe token mode unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'token must have mode 600' "$tmp/mode.out"
echo "OK: unsafe token mode fails clearly"

docker run --rm --entrypoint /bin/sh -v "$config_volume:/config" "$image" -c \
  'rm -f /config/token; ln -s /etc/passwd /config/token'
if run_daemon >"$tmp/symlink.out" 2>&1; then
  echo "MISMATCH: token symlink unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'token must be a regular file' "$tmp/symlink.out"
echo "OK: token symlink fails clearly"

docker run --rm --entrypoint /bin/sh -v "$config_volume:/config" -v "$db_volume:/data" "$image" -c \
  'rm -f /config/token /config/config; ln -s /missing/config /config/config; rm -f /data/*'
if run_daemon >"$tmp/dangling-config.out" 2>&1; then
  echo "MISMATCH: dangling config symlink unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'config must be a regular file' "$tmp/dangling-config.out"
echo "OK: dangling config symlink fails clearly"

docker run --rm --entrypoint /bin/sh -v "$config_volume:/config" "$image" -c \
  'rm -f /config/config /config/token; ln -s /missing/token /config/token'
if run_daemon >"$tmp/dangling-token.out" 2>&1; then
  echo "MISMATCH: dangling token symlink unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'token must be a regular file' "$tmp/dangling-token.out"
echo "OK: dangling token symlink fails clearly"

docker run --rm --entrypoint /bin/sh -v "$config_volume:/config" -v "$db_volume:/data" "$image" -c \
  'rm -f /config/token /data/*; printf %s "{}" >/config/config; chown 1234:5678 /config/config; ln -s /missing/database /data/centurion.db'
if run_daemon >"$tmp/dangling-database.out" 2>&1; then
  echo "MISMATCH: dangling database symlink unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'unexpected database symlink' "$tmp/dangling-database.out"
echo "OK: dangling database symlink fails clearly"

docker run --rm --entrypoint /bin/sh -v "$db_volume:/data" "$image" -c \
  'rm -f /data/*; : >/data/unexpected'
if run_daemon >"$tmp/data.out" 2>&1; then
  echo "MISMATCH: unexpected database-volume file succeeded" >&2
  exit 1
fi
grep -q 'unexpected entry in daemon-owned database volume' "$tmp/data.out"
echo "OK: unexpected database-volume content fails clearly"

echo "Container identity guard checks passed."
