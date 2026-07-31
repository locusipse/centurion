#!/bin/sh
set -eu

# Run the complete installed-distribution contract as one gate. The component
# checks use synthetic HOME/install roots and fake engine state where mutation
# is required; the Compose check uses the real Docker Compose parser. Nothing
# here addresses the operator's canonical ~/.centurion tree or project volume.
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

fail() {
  echo "installed stack check error: $*" >&2
  exit 1
}

for check in \
  check-cliproxyapi-oauth-callbacks.sh \
  check-installed-compose-bundle.sh \
  check-installer.sh \
  check-installed-stack-launcher.sh \
  check-installed-workspace-mapping.sh \
  check-installed-stack-integration.sh \
  check-installed-console-e2e.sh
do
  [ -x "$script_dir/$check" ] || fail "$script_dir/$check must be executable"
  "$script_dir/$check"
done

# Assert seams owned by separate implementation tasks so individually valid
# pieces cannot drift into a bundle that is not installable or operable.
python3 - "$repo_root" <<'PY'
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
installer = (root / "scripts/install.sh").read_text(encoding="utf-8")
launcher = (root / "packaging/installed/centurion-stack").read_text(encoding="utf-8")
compose = (root / "packaging/installed/compose.yaml").read_text(encoding="utf-8")
readme = (root / "README.md").read_text(encoding="utf-8")
dockerfile = (root / "docker/centuriond.Dockerfile").read_text(encoding="utf-8")
command_catalog = (root / "src/cmd/daemon/service/console_command.cpp").read_text(encoding="utf-8")
local_controls = (root / "src/cmd/cli/local_controls.cppm").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        print(f"MISMATCH: {message}", file=sys.stderr)
        raise SystemExit(1)


for asset in ("centurion-stack", "compose.yaml", "compose.remote-tls.yaml", "cli-proxy-api-config.yaml"):
    require(asset in installer, f"installer does not consume installed asset {asset}")

require('daemon_tag=centuriond:local-$revision' in installer,
        "installer no longer creates the revision diagnostic tag")
require("daemon_image_id" in installer and "daemon_image_id" in launcher,
        "exact daemon image identity is not carried from install to launch")
require("CENTURIOND_IMAGE_ID" in compose and "pull_policy: never" in compose,
        "installed Compose no longer pins local image content")
for command in ("repl", "tui"):
    require(f'expected_probe="usage: centurion $interactive_command ' in installer
            and 'for interactive_command in repl tui' in installer,
            f"installer no longer proves the installed {command} entry point")
require('io.centurion.capability.console="1"' in dockerfile and
        'io.centurion.capability.console.command-catalog="9"' in dockerfile and
        'does not advertise command catalog version 9' in installer,
        "installed daemon console capability metadata is not published and verified")
expected_commands = {
    "/help [command]",
    "/interaction answer <interaction-id> <answer>",
    "/interaction list [status] [page-token]",
    "/model explain",
    "/models refresh",
    "/run cancel <run-id>",
    "/run follow <run-id> <after-sequence>",
    "/run list [page-token]",
    "/run pause <run-id>",
    "/run resume <run-id>",
    "/run show <run-id>",
    "/session close",
    "/session list",
    "/session show",
    "/workflow list [page-token]",
    "/workflow run <definition-id> [input-json]",
    "/workflow show <definition-id>",
}
for usage in expected_commands:
    require(f'.usage_               = "{usage}"' in command_catalog,
            f"daemon command catalog is missing {usage!r}")
require('.version_  = 9U' in command_catalog,
        "daemon command catalog no longer reports version 9")
for control in ('"/exit"', '"/quit"', '":quit"'):
    require(control in local_controls,
            f"CLI local detach controls are missing {control}")
require('--project-name "$project"' in launcher and
        'compose_project_name=centurion' in launcher and
        'compose_project "$compose_project_name"' in launcher,
        "launcher no longer pins the stable centurion Compose project")
require("compose down" in launcher and "compose down -v" not in launcher,
        "ordinary down may remove persistent volumes")
require('compose.remote-tls.yaml' in launcher and 'remote_tls_enabled' in launcher,
        "remote TLS publication is not an explicitly policy-selected Compose overlay")
require('CENTURION_REMOTE_TLS_PORT' not in compose,
        "base installed Compose reserves a remote TLS port for local-only installs")
require("DELETE CENTURION AUTH LOGS AND DATABASE" in launcher,
        "destructive purge no longer requires its exact confirmation")
require("--codex-login" in launcher and "--claude-login" in launcher and
        "--antigravity-login" in launcher,
        "documented provider authentication routes are incomplete")
require("-oauth-callback-port" not in launcher and
        "CLIPROXYAPI_OAUTH_CALLBACK_PORT" not in launcher,
        "provider authentication still relies on a broken callback override")
for provider_port in ("1455", "54545", "51121"):
    require(f'--publish "127.0.0.1:$callback_port:$callback_port"' in launcher and
            provider_port in launcher,
            f"one-shot authentication does not encode provider callback {provider_port}")
for provider_default_port in ("8085:8085", "1455:1455", "54545:54545",
                              "51121:51121", "11451:11451"):
    require(provider_default_port not in compose,
            f"installed Compose still claims provider-default callback {provider_default_port}")

for phrase in ("~/.centurion/bin", "centurion-stack auth codex",
               "centurion-stack purge-state", "scripts/install.sh",
               "clean committed revision", "source checkout",
               "/models refresh", "credential-free release matrix",
               "paid-provider smoke"):
    require(phrase in readme, f"README installed workflow is missing {phrase!r}")

require(not re.search(r"(?m)^\s*(build|context|dockerfile):", compose),
        "installed Compose regained a checkout build definition")

print("OK: installer, launcher, Compose, and operator documentation share one installed-layout contract")
print("OK: exact image selection, provider auth persistence, ordinary shutdown, and explicit purge remain distinct")
print("OK: installed REPL/TUI entry points and daemon console capability are publication requirements")
print("OK: installed command catalog version 9 and all documented daemon/local controls are asserted")
print("OK: authentication uses one-shot provider-fixed callbacks without a persistent callback publication")
print("OK: aggregate validation uses synthetic install roots and never opens or mutates canonical Centurion state")
PY

echo "All installed distribution checks passed"
