#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
tmp=$(mktemp -d)
original_home=${HOME:?HOME must be set}
project_suffix=$(basename "$tmp" | tr '.' '-' | tr '[:upper:]' '[:lower:]' | tr -cd 'a-z0-9_-')
export COMPOSE_PROJECT_NAME="centurion-runtime-identity-${project_suffix}-$$"
[ "$COMPOSE_PROJECT_NAME" != centurion-dev ] || {
  echo "MISMATCH: runtime smoke must never use the operator's default Compose project" >&2
  exit 1
}
# HOME is isolated below so Compose bind-mounts a disposable credential tree;
# keep Docker Desktop's CLI plugin/config discovery anchored to the real home.
export DOCKER_CONFIG=${DOCKER_CONFIG:-$original_home/.docker}
cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if ! HOME=$tmp "$repo_root/scripts/compose.sh" down -v --remove-orphans >/dev/null 2>&1; then
    echo "MISMATCH: failed to remove isolated Compose project $COMPOSE_PROJECT_NAME" >&2
    status=1
  fi
  containers=$(docker ps -aq --filter "label=com.docker.compose.project=$COMPOSE_PROJECT_NAME")
  networks=$(docker network ls -q --filter "label=com.docker.compose.project=$COMPOSE_PROJECT_NAME")
  volumes=$(docker volume ls -q --filter "label=com.docker.compose.project=$COMPOSE_PROJECT_NAME")
  if [ -n "$containers$networks$volumes" ]; then
    echo "MISMATCH: isolated Compose resources remain after down -v: containers=[$containers] networks=[$networks] volumes=[$volumes]" >&2
    [ -z "$containers" ] || docker rm -f $containers >/dev/null 2>&1 || true
    [ -z "$networks" ] || docker network rm $networks >/dev/null 2>&1 || true
    [ -z "$volumes" ] || docker volume rm -f $volumes >/dev/null 2>&1 || true
    status=1
  else
    echo "OK: isolated Compose project removed all containers, networks, and named volumes"
  fi
  rm -rf "$tmp"
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p "$tmp/.centurion"
chmod 0700 "$tmp/.centurion"

echo "== building and starting the non-root daemon stack =="
echo "== isolated Compose project: $COMPOSE_PROJECT_NAME =="
HOME=$tmp "$repo_root/scripts/compose.sh" up -d --build centuriond
container_id=$(HOME=$tmp "$repo_root/scripts/compose.sh" ps -q centuriond)
[ -n "$container_id" ] || { echo "error: centuriond container did not start" >&2; exit 1; }

health=""
for _ in $(seq 1 40); do
  health=$(docker inspect --format '{{.State.Health.Status}}' "$container_id")
  [ "$health" = healthy ] && break
  [ "$health" = unhealthy ] && break
  sleep 1
done
[ "$health" = healthy ] || { HOME=$tmp "$repo_root/scripts/compose.sh" logs centuriond; exit 1; }
echo "OK: Compose health is green"

daemon_uid=$(HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond sh -c \
  "awk '/^Uid:/{print \$2}' /proc/1/status")
daemon_gid=$(HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond sh -c \
  "awk '/^Gid:/{print \$2}' /proc/1/status")
[ "$daemon_uid" != 0 ] || { echo "MISMATCH: daemon PID 1 runs as root" >&2; exit 1; }
echo "OK: daemon PID 1 runs as non-root uid=$daemon_uid"

HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond \
  /usr/local/bin/centuriond-entrypoint --healthcheck
echo "OK: healthcheck succeeds through the privilege-dropping entrypoint"

token_stat=$(HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond \
  stat -c '%u:%g %a' /home/centurion/.centurion/token)
case $token_stat in
  "$daemon_uid:"*" 600") ;;
  *) echo "MISMATCH: token ownership/mode is $token_stat" >&2; exit 1 ;;
esac
test -r "$tmp/.centurion/token"
echo "OK: token is mapped-owner 0600 and readable by the host user"

db_before=$(HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond \
  stat -c '%i %u:%g' /var/lib/centuriond/centurion.db)
HOME=$tmp "$repo_root/scripts/compose.sh" restart centuriond >/dev/null
for _ in $(seq 1 40); do
  health=$(docker inspect --format '{{.State.Health.Status}}' "$container_id")
  [ "$health" = healthy ] && break
  sleep 1
done
[ "$health" = healthy ] || exit 1
db_after=$(HOME=$tmp "$repo_root/scripts/compose.sh" exec -T centuriond \
  stat -c '%i %u:%g' /var/lib/centuriond/centurion.db)
[ "$db_before" = "$db_after" ] || { echo "MISMATCH: database stat changed: $db_before -> $db_after" >&2; exit 1; }
HOME=$tmp "$repo_root/scripts/compose.sh" exec -T --user "$daemon_uid:$daemon_gid" centuriond \
  sh -c 'test -s /var/lib/centuriond/centurion.db && test -w /var/lib/centuriond/centurion.db'
echo "OK: named-volume database remains persistent, mapped-owner writable, and non-empty across restart ($db_after)"

echo "Container runtime identity smoke passed."
