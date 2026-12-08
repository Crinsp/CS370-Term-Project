#!/usr/bin/env bash
# Tests deploy.sh's VERSION bookkeeping (issue #87): VERSION names the last
# release that passed its health check, and a failed deploy leaves it alone
# and writes VERSION.failed instead. deploy.sh runs from a throwaway copy of
# the deploy tree whose scripts/setup-venv.sh and scripts/install-units.sh
# are stubs, with HOME pointed at a temp dir -- nothing here touches
# systemd, a real venv, or the real ~/.config.
#
# Run: bash tests/deploy_sh_test.sh
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

fail() { echo "FAIL: $1" >&2; exit 1; }

TREE="$WORK/srv"
mkdir -p "$TREE/scripts" "$WORK/home/.config/cs370"
cp "$REPO/deploy.sh" "$TREE/deploy.sh"
# Stub venv: a python that accepts anything (the import check).
cat > "$TREE/scripts/setup-venv.sh" <<'STUB'
#!/usr/bin/env bash
mkdir -p "$1/bin"
printf '#!/usr/bin/env bash\nexit 0\n' > "$1/bin/python"
chmod +x "$1/bin/python"
STUB
# Stub installer: exit status from $WORK/install_rc (default 0).
cat > "$TREE/scripts/install-units.sh" <<STUB
#!/usr/bin/env bash
exit "\$(cat "$WORK/install_rc" 2>/dev/null || echo 0)"
STUB
chmod +x "$TREE/deploy.sh" "$TREE/scripts/"*.sh
# An existing dashboard.env, so deploy.sh doesn't need a real python to
# generate one.
printf 'CS370_DASHBOARD_PASSWORD=x\n' > "$WORK/home/.config/cs370/dashboard.env"

deploy() { # deploy <tag>
    (cd "$TREE" && HOME="$WORK/home" XDG_RUNTIME_DIR="$WORK" GITHUB_REF_NAME="$1" \
        ./deploy.sh) > "$WORK/out" 2>&1
}

# --- 1. success writes VERSION, no VERSION.failed
echo 0 > "$WORK/install_rc"
deploy v1 || fail "healthy deploy exited nonzero: $(cat "$WORK/out")"
[ "$(cat "$TREE/VERSION")" = v1 ] || fail "VERSION is not v1 after a healthy deploy"
[ ! -e "$TREE/VERSION.failed" ] || fail "VERSION.failed exists after a healthy deploy"

# --- 2. a failed health check keeps the last good VERSION, marks the failure
echo 1 > "$WORK/install_rc"
deploy v2 && fail "deploy with a failing install-units.sh exited 0"
[ "$(cat "$TREE/VERSION")" = v1 ] || fail "VERSION changed on a failed deploy: $(cat "$TREE/VERSION")"
[ "$(cat "$TREE/VERSION.failed" 2>/dev/null)" = v2 ] || fail "VERSION.failed does not name v2"

# --- 3. the next healthy deploy clears the failure marker
echo 0 > "$WORK/install_rc"
deploy v3 || fail "healthy deploy after a failure exited nonzero: $(cat "$WORK/out")"
[ "$(cat "$TREE/VERSION")" = v3 ] || fail "VERSION is not v3"
[ ! -e "$TREE/VERSION.failed" ] || fail "VERSION.failed not cleared by a healthy deploy"

# --- 4. the self-signed dashboard certificate (issue #96): made once, key
#        private, never overwritten by a later deploy
TLS="$WORK/home/.config/cs370/tls"
[ -s "$TLS/cert.pem" ] && [ -s "$TLS/key.pem" ] || fail "no certificate/key in $TLS"
perm="$(stat -c %a "$TLS/key.pem" 2>/dev/null || stat -f %Lp "$TLS/key.pem")"
[ "$perm" = 600 ] || fail "key.pem has mode $perm, not 600"
openssl x509 -in "$TLS/cert.pem" -noout >/dev/null 2>&1 || fail "cert.pem is not a certificate"
before="$(cat "$TLS/cert.pem")"
deploy v4 || fail "deploy v4 exited nonzero: $(cat "$WORK/out")"
[ "$(cat "$TLS/cert.pem")" = "$before" ] || fail "a later deploy replaced the certificate"
[ ! -e "$TLS/cert.pem.tmp" ] && [ ! -e "$TLS/key.pem.tmp" ] || fail "temp files left behind"

echo "deploy_sh_test: all passed"
