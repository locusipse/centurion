#!/bin/sh
# Exercise guest selection and stdin-only cache reuse without real login data.
set -eu

workspace=$(mktemp -d)
trap 'rm -rf "$workspace"' EXIT
export LOGIN_TEST_DIR="$workspace" CODEX_HOME="$workspace" DOCKER_HOST=unix:///test.sock
unset DOCKER_CONTEXT
export PATH="$workspace:$PATH"
printf '%s\n' 'fake disposable cache' > "$workspace/auth.json"

cat > "$workspace/codex" <<'FAKE'
#!/bin/sh
exit 0
FAKE
cat > "$workspace/docker" <<'FAKE'
#!/bin/sh
set -eu
ordinary=$(printf '%064d' 1)
disposable=$(printf '%064d' 2)
image=sha256:c57a94e963b6a97d7e1d5f17bd8e84103d3b13b88cb68bb80fd95aa303a2b151
storage='rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=128m'
case "$1" in
    inspect)
        # The older helper only inspects the ordinary guest.
        if [ "$5" = '{{.Id}}' ]; then
            printf '%s\n' "$ordinary"
        else
            case "$6" in
                centurion-colours-codex-exec|"$disposable")
                    printf '%s|/centurion-colours-codex-exec|%s|true|1000:1000|true|false|%s|%s\n' \
                        "$disposable" "$image" "${LOGIN_TEST_MOUNTS:-[]}" "$storage" ;;
                *) exit 1 ;;
            esac
        fi ;;
    exec)
        if [ "$2" = '-i' ]; then
            [ "$3" = "$disposable" ]
            cat > "$LOGIN_TEST_DIR/copied"
        elif [ "$2" = '-it' ]; then
            touch "$LOGIN_TEST_DIR/device-login"
            exit 99
        else
            shift
            if [ "$1" = '-e' ]; then shift 2; fi
            if [ "$1" = "$ordinary" ]; then exit 0; fi
            [ "$1" = "$disposable" ]
            case "$*" in
                *'login status'*) [ -f "$LOGIN_TEST_DIR/copied" ] ;;
                *) ;;
            esac
        fi ;;
    *) exit 1 ;;
esac
FAKE
chmod +x "$workspace/docker" "$workspace/codex"

helper="$(dirname "$0")/codex-guest-login.sh"
"$helper" centurion-colours-codex-exec
test -f "$workspace/copied"
cmp "$workspace/auth.json" "$workspace/copied"
test ! -e "$workspace/device-login"

rm "$workspace/copied"
if LOGIN_TEST_MOUNTS='[{}]' "$helper" centurion-colours-codex-exec; then
    echo 'login unexpectedly accepted a mounted guest' >&2
    exit 1
fi
test ! -e "$workspace/copied"
test ! -e "$workspace/device-login"
