#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
compose_file=$repo_root/packaging/installed/compose.yaml
config_seed=$repo_root/packaging/installed/cli-proxy-api-config.yaml
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

command -v docker >/dev/null 2>&1 || {
  echo "error: docker not found on PATH" >&2
  exit 2
}
command -v python3 >/dev/null 2>&1 || {
  echo "error: python3 not found on PATH" >&2
  exit 2
}
command -v openssl >/dev/null 2>&1 || {
  echo "error: openssl not found on PATH" >&2
  exit 2
}

user_home=$tmp/home
install_root=$user_home/.centurion
mkdir -p \
  "$user_home/.centurion" \
  "$install_root/cli-proxy-api/auth" \
  "$install_root/cli-proxy-api/logs"
cp "$config_seed" "$install_root/cli-proxy-api/config.yaml"
printf '{}\n' >"$install_root/config"
printf '%064d\n' 0 >"$install_root/token"

# Keep this remote-enabled fixture daemon-valid: the remote listener requires
# a concrete bind, mutually authenticated TLS material, and an exact client
# leaf-fingerprint-to-principal authority mapping.
openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
  -subj '/CN=centurion-installed-fixture-ca' \
  -keyout "$tmp/service-plane-ca-key.pem" \
  -out "$install_root/service-plane-trust-roots.pem" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes \
  -subj '/CN=centurion-installed-fixture-server' \
  -keyout "$install_root/service-plane-private-key.pem" \
  -out "$tmp/service-plane-server.csr" >/dev/null 2>&1
openssl x509 -req -days 1 \
  -in "$tmp/service-plane-server.csr" \
  -CA "$install_root/service-plane-trust-roots.pem" \
  -CAkey "$tmp/service-plane-ca-key.pem" -CAcreateserial \
  -out "$install_root/service-plane-certificate.pem" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes \
  -subj '/CN=centurion-installed-fixture-client' \
  -keyout "$tmp/service-plane-client-key.pem" \
  -out "$tmp/service-plane-client.csr" >/dev/null 2>&1
openssl x509 -req -days 1 \
  -in "$tmp/service-plane-client.csr" \
  -CA "$install_root/service-plane-trust-roots.pem" \
  -CAkey "$tmp/service-plane-ca-key.pem" -CAcreateserial \
  -out "$tmp/service-plane-client-certificate.pem" >/dev/null 2>&1
remote_principal_fingerprint=$(openssl x509 -in "$tmp/service-plane-client-certificate.pem" -outform DER | openssl dgst -sha256 -r | awk '{print $1}')
printf '%s\n' "{\"schema\":1,\"remote\":{\"enabled\":true,\"bind\":\"0.0.0.0:7443\",\"trust_roots\":\"/home/centurion/.centurion/service-plane-trust-roots.pem\",\"certificate\":\"/home/centurion/.centurion/service-plane-certificate.pem\",\"private_key\":\"/home/centurion/.centurion/service-plane-private-key.pem\",\"principals\":{\"$remote_principal_fingerprint\":{\"principal\":\"installed-fixture-client\",\"scopes\":[\"run.start\",\"artifact.read\"]}}}}" >"$install_root/service-plane.json"
chmod 0600 \
  "$install_root/service-plane.json" \
  "$install_root/service-plane-trust-roots.pem" \
  "$install_root/service-plane-certificate.pem" \
  "$install_root/service-plane-private-key.pem"

image_id=sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
config_json=$(
  CENTURION_INSTALL_ROOT=$install_root \
  CENTURION_USER_HOME=$user_home \
  CENTURIOND_IMAGE_ID=$image_id \
  CENTURIOND_IMAGE_TAG=centuriond:local-deadbeef \
  CENTURION_RELEASE_REVISION=deadbeef \
  CENTURION_HOST_PLATFORM=linux \
  CENTURION_HOST_UID=1234 \
  CENTURION_HOST_GID=5678 \
  CENTURION_CLIPROXYAPI_UID=1234 \
  CENTURION_CLIPROXYAPI_GID=5678 \
  CENTURION_PUBLISHED_PORT=49123 \
  CENTURION_REMOTE_TLS_PORT=7443 \
  CLIPROXYAPI_PORT=028317 \
    docker compose --project-directory "$install_root" \
      --file "$compose_file" config --format json
)

remote_config_json=$(
  CENTURION_INSTALL_ROOT=$install_root \
  CENTURION_USER_HOME=$user_home \
  CENTURIOND_IMAGE_ID=$image_id \
  CENTURIOND_IMAGE_TAG=centuriond:local-deadbeef \
  CENTURION_RELEASE_REVISION=deadbeef \
  CENTURION_HOST_PLATFORM=linux \
  CENTURION_HOST_UID=1234 \
  CENTURION_HOST_GID=5678 \
  CENTURION_CLIPROXYAPI_UID=1234 \
  CENTURION_CLIPROXYAPI_GID=5678 \
  CENTURION_PUBLISHED_PORT=49123 \
  CENTURION_REMOTE_TLS_PORT=7443 \
  CLIPROXYAPI_PORT=028317 \
    docker compose --project-directory "$install_root" \
      --file "$compose_file" \
      --file "$repo_root/packaging/installed/compose.remote-tls.yaml" config --format json
)

python3 - "$config_json" "$remote_config_json" "$repo_root" "$user_home" "$install_root" "$config_seed" "$remote_principal_fingerprint" <<'PY'
import json
import pathlib
import stat
import sys

config = json.loads(sys.argv[1])
remote_config = json.loads(sys.argv[2])
repo_root = pathlib.Path(sys.argv[3]).resolve()
user_home = pathlib.Path(sys.argv[4]).resolve()
install_root = pathlib.Path(sys.argv[5]).resolve()
config_seed = pathlib.Path(sys.argv[6])
remote_principal_fingerprint = sys.argv[7]


def fail(message: str) -> None:
    print(f"MISMATCH: {message}", file=sys.stderr)
    raise SystemExit(1)


def require(condition: bool, message: str) -> None:
    if not condition:
        fail(message)


require(config.get("name") == "centurion", "installed project identity is not 'centurion'")
services = config.get("services", {})
proxy = services.get("centurion-cli-proxy-api")
daemon = services.get("centuriond")
require(proxy is not None and daemon is not None, "installed services are incomplete")

for service_name, service in services.items():
    require("build" not in service, f"{service_name} retains a build definition")

expected_id = "sha256:" + "a" * 64
require(daemon.get("image") == expected_id, "daemon does not consume the exact supplied image reference")
require(daemon.get("pull_policy") == "never", "daemon image may be pulled instead of using installed content")
require(
    daemon.get("labels")
    == {
        "io.centurion.release.daemon-image-id": expected_id,
        "io.centurion.release.daemon-image-tag": "centuriond:local-deadbeef",
        "io.centurion.release.revision": "deadbeef",
    },
    "daemon release metadata labels do not match installer inputs",
)

daemon_environment = daemon.get("environment", {})
for key, value in {
    "CENTURION_HOST_PLATFORM": "linux",
    "CENTURION_HOST_UID": "1234",
    "CENTURION_HOST_GID": "5678",
    "CENTURION_CONFIG_BIND_MODE": "files",
    "CENTURION_CONTAINER_BIND": "1",
}.items():
    require(daemon_environment.get(key) == value, f"daemon environment {key} is not {value!r}")

proxy_environment = proxy.get("environment", {})
require(proxy.get("user") == "1234:5678", "CLIProxyAPI does not use the supplied non-root identity")
require(proxy_environment.get("HOME") == "/home/cliproxyapi", "CLIProxyAPI HOME is not explicit")
proxy_ports = proxy.get("ports", [])
require(
    {(port.get("host_ip"), int(port.get("published")), int(port.get("target"))) for port in proxy_ports}
    == {("127.0.0.1", 28317, 8317)},
    "CLIProxyAPI persistently publishes something other than its dedicated loopback API",
)


def mount_at(service: dict, target: str) -> dict:
    matches = [mount for mount in service.get("volumes", []) if mount.get("target") == target]
    require(len(matches) == 1, f"expected one mount at {target}, found {len(matches)}")
    return matches[0]


db_mount = mount_at(daemon, "/var/lib/centuriond")
require(db_mount.get("type") == "volume" and db_mount.get("source") == "centuriond-db", "daemon database is not the stable named volume")

# ADR-0032 service-plane runtime directory: the composed owner-only Unix
# listener's socket lives on a daemon-owned named volume, never a host bind (a
# Unix socket does not survive the virtiofs boundary), keeping the socket path
# stable and isolated per Compose project.
runtime_mount = mount_at(daemon, "/home/centurion/.centurion/runtime")
require(runtime_mount.get("type") == "volume" and runtime_mount.get("source") == "centuriond-runtime",
        "daemon service-plane runtime directory is not the stable named volume")
expected_daemon_mounts = {
    "/home/centurion/.centurion/config": (install_root / "config", True),
    "/home/centurion/.centurion/token": (install_root / "token", False),
    "/home/centurion/.centurion/service-plane.json": (install_root / "service-plane.json", True),
    "/home/centurion/.centurion/service-plane-trust-roots.pem": (install_root / "service-plane-trust-roots.pem", True),
    "/home/centurion/.centurion/service-plane-certificate.pem": (install_root / "service-plane-certificate.pem", True),
    "/home/centurion/.centurion/service-plane-private-key.pem": (install_root / "service-plane-private-key.pem", True),
}
for target, (source, read_only) in expected_daemon_mounts.items():
    mount = mount_at(daemon, target)
    require(mount.get("type") == "bind", f"{target} is not a host file bind")
    require(pathlib.Path(mount.get("source", "")).resolve() == source,
            f"{target} has the wrong installed source")
    require(bool(mount.get("read_only", False)) is read_only,
            f"{target} has the wrong write policy")

remote_policy = json.loads((install_root / "service-plane.json").read_text(encoding="utf-8")).get("remote", {})
for path in (
    install_root / "service-plane.json",
    install_root / "service-plane-trust-roots.pem",
    install_root / "service-plane-certificate.pem",
    install_root / "service-plane-private-key.pem",
):
    require(stat.S_IMODE(path.stat().st_mode) == 0o600,
            f"remote fixture file {path.name} must have mode 0600")
require(remote_policy.get("enabled") is True, "fixture does not enable the remote listener")
require(remote_policy.get("bind") == "0.0.0.0:7443", "remote fixture omits its container-reachable bind")
require(
    {name: remote_policy.get(name) for name in ("trust_roots", "certificate", "private_key")}
    == {
        "trust_roots": "/home/centurion/.centurion/service-plane-trust-roots.pem",
        "certificate": "/home/centurion/.centurion/service-plane-certificate.pem",
        "private_key": "/home/centurion/.centurion/service-plane-private-key.pem",
    },
    "remote fixture does not use the literal mounted TLS paths",
)
principals = remote_policy.get("principals", {})
require(set(principals) == {remote_principal_fingerprint}, "remote fixture lacks the exact client certificate authority")
require(
    principals[remote_principal_fingerprint]
    == {"principal": "installed-fixture-client", "scopes": ["run.start", "artifact.read"]},
    "remote fixture authority does not grant the expected principal and scopes",
)

expected_proxy_mounts = {
    "/CLIProxyAPI/config.yaml": (install_root / "cli-proxy-api/config.yaml", True),
    "/home/cliproxyapi/.cli-proxy-api": (install_root / "cli-proxy-api/auth", False),
    "/CLIProxyAPI/logs": (install_root / "cli-proxy-api/logs", False),
}
for target, (source, read_only) in expected_proxy_mounts.items():
    mount = mount_at(proxy, target)
    require(mount.get("type") == "bind", f"{target} is not a host bind")
    require(pathlib.Path(mount.get("source", "")).resolve() == source, f"{target} has the wrong installed source")
    require(bool(mount.get("read_only", False)) is read_only, f"{target} has the wrong write policy")

auth_source = install_root / "cli-proxy-api/auth"
for mount in daemon.get("volumes", []):
    if mount.get("type") != "bind":
        continue
    source = pathlib.Path(mount.get("source", "")).resolve()
    require(source != install_root, "daemon can access the complete installation root")
    require(install_root / "cli-proxy-api" not in (source, *source.parents),
            f"daemon can access CLIProxyAPI state through {source}")
for service_name, service in services.items():
    if service_name == "centurion-cli-proxy-api":
        continue
    for mount in service.get("volumes", []):
        if mount.get("type") == "bind":
            require(pathlib.Path(mount.get("source", "")).resolve() != auth_source, f"{service_name} can access CLIProxyAPI credentials")

for service_name, service in services.items():
    for mount in service.get("volumes", []):
        if mount.get("type") != "bind":
            continue
        source = pathlib.Path(mount.get("source", "")).resolve()
        require(repo_root not in (source, *source.parents), f"{service_name} bind depends on the source checkout: {source}")
        require(user_home in (source, *source.parents), f"{service_name} bind escapes the synthetic user home: {source}")

daemon_ports = daemon.get("ports", [])
require(
    {(port.get("host_ip"), int(port.get("published")), int(port.get("target"))) for port in daemon_ports}
    == {("127.0.0.1", 49123, 47932)},
    "local-only daemon Compose configuration publishes a remote TLS port",
)
remote_daemon = remote_config.get("services", {}).get("centuriond", {})
remote_ports = remote_daemon.get("ports", [])
require(
    {(port.get("host_ip"), int(port.get("published")), int(port.get("target"))) for port in remote_ports}
    == {("127.0.0.1", 49123, 47932), ("127.0.0.1", 7443, 7443)},
    "remote-TLS overlay does not publish exactly the validated loopback port",
)

seed = config_seed.read_text(encoding="utf-8")
require('auth-dir: "/home/cliproxyapi/.cli-proxy-api"' in seed, "CLIProxyAPI seed does not use the absolute auth mount")
require("~/.cli-proxy-api" not in seed, "CLIProxyAPI seed relies on tilde expansion")

print("OK: daemon service-plane runtime directory is the never-bind-mounted named volume 'centuriond-runtime'")
print("OK: installed Compose resolves from a synthetic checkout-independent root")
print("OK: daemon uses the supplied exact image reference and release metadata")
print("OK: installed services contain no build definitions or checkout bind paths")
print("OK: local-only Compose publishes only the daemon port; the remote-TLS overlay adds its validated loopback port")
print("OK: remote-enabled service-plane policy and each mTLS reference use literal read-only installed binds")
print("OK: CLIProxyAPI config/auth/log binds use stable host state with exclusive credential ownership")
print("OK: CLIProxyAPI persistently publishes only one dedicated API port")
PY
