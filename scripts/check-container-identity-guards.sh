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
tmp=$(mktemp -d)
cleanup() {
  docker volume rm -f "$config_volume" "$db_volume" \
    "$uid_collision_config_volume" "$uid_collision_db_volume" \
    "$gid_collision_config_volume" "$gid_collision_db_volume" >/dev/null 2>&1 || true
  rm -rf "$tmp"
}
trap cleanup EXIT HUP INT TERM
docker volume create "$config_volume" >/dev/null
docker volume create "$db_volume" >/dev/null
docker volume create "$uid_collision_config_volume" >/dev/null
docker volume create "$uid_collision_db_volume" >/dev/null
docker volume create "$gid_collision_config_volume" >/dev/null
docker volume create "$gid_collision_db_volume" >/dev/null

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
