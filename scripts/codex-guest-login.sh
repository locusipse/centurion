#!/bin/sh
# Sign in the local Colours guest. Keep token bytes out of arguments and logs.
set -eu

if [ "$#" -gt 1 ]; then
    echo 'Usage: codex-guest-login.sh [prepared Colours guest name or full ID]' >&2
    exit 2
fi
selector=${1:-centurion-colours-codex}
case "$selector" in
    centurion-colours-codex|centurion-colours-codex-exec|centurion-colours-codex-red|centurion-colours-codex-count|centurion-colours-codex-green) ;;
    *[!0-9a-f]*|'') echo 'Select a prepared Codex Colours guest by name or full ID.' >&2; exit 2 ;;
    *) [ "${#selector}" -eq 64 ] || { echo 'Supply the full Codex Colours guest ID.' >&2; exit 2; } ;;
esac

endpoint=${DOCKER_HOST:-}
if [ -n "${DOCKER_CONTEXT:-}" ] || [ -z "$endpoint" ]; then
    endpoint=$(docker context inspect --format '{{.Endpoints.docker.Host}}' "$(docker context show)")
fi
case "$endpoint" in
    unix:///*) ;;
    *) echo 'Select a local Docker Unix socket for the Colours guest.' >&2; exit 1 ;;
esac
# Use the same local endpoint and immutable container ID throughout the login.
unset DOCKER_CONTEXT
export DOCKER_HOST="$endpoint"
metadata=$(docker inspect --type container --format '{{.Id}}|{{.Name}}|{{.Image}}|{{.State.Running}}|{{.Config.User}}|{{.HostConfig.ReadonlyRootfs}}|{{.HostConfig.Privileged}}|{{json .Mounts}}|{{index .HostConfig.Tmpfs "/home/node"}}' "$selector")
IFS='|' read -r guest name image running user readonly privileged mounts storage <<EOF
$metadata
EOF
case "$name" in
    /centurion-colours-codex|/centurion-colours-codex-exec|/centurion-colours-codex-red|/centurion-colours-codex-count|/centurion-colours-codex-green) ;;
    *) echo 'The container is outside the prepared Codex Colours profiles.' >&2; exit 1 ;;
esac
case "$guest" in
    *[!0-9a-f]*|'') echo 'Docker returned an invalid guest ID.' >&2; exit 1 ;;
esac
if [ "${#guest}" -ne 64 ] || { [ "$selector" != "$guest" ] && [ "/$selector" != "$name" ]; } ||
    [ "$image" != 'sha256:c57a94e963b6a97d7e1d5f17bd8e84103d3b13b88cb68bb80fd95aa303a2b151' ] ||
    [ "$running" != true ] || [ "$user" != '1000:1000' ] || [ "$readonly" != true ] || [ "$privileged" != false ] ||
    [ "$mounts" != '[]' ] || [ "$storage" != 'rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=128m' ]; then
    echo 'Refusing login outside a running, prepared Codex Colours guest with a private temporary home.' >&2
    exit 1
fi
guest_home=/home/node/codex
ca=/home/node/codex-ca-bundle.pem
docker exec "$guest" sh -ec '
    dir=/home/node/codex
    [ "$(realpath -m "$dir")" = "$dir" ]
    umask 077
    mkdir -p "$dir"
'
docker exec "$guest" node -e 'require("node:fs").writeFileSync(process.argv[1], require("node:tls").rootCertificates.join("\n") + "\n", {mode: 0o600})' "$ca"
if docker exec -e CODEX_HOME="$guest_home" "$guest" codex login status >/dev/null 2>&1; then
    echo "The selected Colours guest is already signed in to Codex."
    exit 0
fi

cache=${CODEX_HOME:-"$HOME/.codex"}/auth.json
if [ -f "$cache" ] && [ -r "$cache" ] &&
    codex -c 'cli_auth_credentials_store="file"' login status >/dev/null 2>&1; then
    if docker exec -i "$guest" sh -ec '
        umask 077
        dir=/home/node/codex
        [ "$(realpath -m "$dir")" = "$dir" ]
        stage=$(mktemp -d "$dir/.login.XXXXXXXX")
        trap '\''rm -rf "$stage"'\'' EXIT
        cat > "$stage/auth.json"
        CODEX_HOME="$stage" codex -c '\''cli_auth_credentials_store="file"'\'' login status >/dev/null 2>&1
        mv -T "$stage/auth.json" "$dir/auth.json"
    ' < "$cache" && docker exec -e CODEX_HOME="$guest_home" "$guest" codex login status >/dev/null 2>&1; then
        echo 'Reused the local Codex login in the Colours guest.'
        exit 0
    fi
fi
exec docker exec -it -e CODEX_HOME="$guest_home" -e SSL_CERT_FILE="$ca" -e CODEX_CA_CERTIFICATE="$ca" "$guest" codex login --device-auth
