#!/bin/sh
# Sign in the local Colours guest. Keep token bytes out of arguments and logs.
set -eu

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
guest=$(docker inspect --type container --format '{{.Id}}' centurion-colours-codex)
ca=/home/node/codex-ca-bundle.pem
docker exec "$guest" node -e 'require("node:fs").writeFileSync(process.argv[1], require("node:tls").rootCertificates.join("\n") + "\n", {mode: 0o600})' "$ca"
if docker exec "$guest" codex login status >/dev/null 2>&1; then
    echo "The Colours guest is already signed in to Codex."
    exit 0
fi

cache=${CODEX_HOME:-"$HOME/.codex"}/auth.json
if [ -f "$cache" ] && [ -r "$cache" ] &&
    codex -c 'cli_auth_credentials_store="file"' login status >/dev/null 2>&1; then
    storage=$(docker inspect --format '{{json .Mounts}} {{if index .HostConfig.Tmpfs "/home/node"}}tmpfs{{end}}' "$guest")
    if [ "$storage" != '[] tmpfs' ]; then
        echo 'Refusing to copy login data outside the prepared temporary guest home.' >&2
        exit 1
    fi
    if docker exec -i "$guest" sh -ec '
        umask 077
        dir=${CODEX_HOME:-"$HOME/.codex"}
        case "$(realpath -m "$dir")/" in /home/node/*) ;; *) exit 1 ;; esac
        mkdir -p "$dir"
        stage=$(mktemp -d "$dir/.login.XXXXXXXX")
        trap '\''rm -rf "$stage"'\'' EXIT
        cat > "$stage/auth.json"
        CODEX_HOME="$stage" codex -c '\''cli_auth_credentials_store="file"'\'' login status >/dev/null 2>&1
        mv "$stage/auth.json" "$dir/auth.json"
    ' < "$cache" && docker exec "$guest" codex login status >/dev/null 2>&1; then
        echo 'Reused the local Codex login in the Colours guest.'
        exit 0
    fi
fi
exec docker exec -it -e SSL_CERT_FILE="$ca" -e CODEX_CA_CERTIFICATE="$ca" "$guest" codex login --device-auth
