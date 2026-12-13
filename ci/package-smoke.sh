#!/usr/bin/env bash
# Copyright (c) 2026 Valkyrian Labs LLC
#
# Clean-install smoke test of the built package in a stock Ubuntu 24.04 container, as root:
#
#   ci/run-ci --image docker.io/library/ubuntu:24.04@sha256:... --root bash ci/package-smoke.sh [DIR]
#
# DIR (default release/) holds exactly one vaulthalla-price-bot_*.deb. Checks that installing starts, enables and
# creates nothing beyond the binary, the unit and the system user; that the unit verifies; that `--version` reports the
# package version; that reinstalling is idempotent; that remove stops short of the state and purge removes it but
# never /etc/vaulthalla-price-bot (the operator's key); and that postinst reuses a leftover group of the same name.
set -euo pipefail

readonly PKG="vaulthalla-price-bot"
dir="${1:-release}"

fail() {
    echo "package-smoke: FAIL: $*" >&2
    exit 1
}

step() {
    echo "package-smoke: $*"
}

mapfile -t debs < <(find "${dir}" -maxdepth 1 -name "${PKG}_*.deb" | sort)
[ "${#debs[@]}" -eq 1 ] || fail "expected one ${PKG}_*.deb in ${dir}, found ${#debs[@]}"
deb="$(realpath "${debs[0]}")"
version="$(dpkg-deb -f "${deb}" Version)"
upstream="${version%-*}"

export DEBIAN_FRONTEND=noninteractive
apt-get -o Acquire::Retries=8 update -q >/dev/null
# systemd only for `systemd-analyze verify` (it is not running here: there is no PID 1 systemd in the container).
apt-get install -y -q --no-install-recommends systemd >/dev/null

no_enablement() {
    local found
    found="$(find /etc/systemd -name "${PKG}.service" 2>/dev/null)"
    if [ -n "${found}" ]; then
        echo "${found}" >&2
        fail "an enablement link or override for ${PKG}.service exists"
    fi
}

install_pkg() {
    apt-get install -y -q --no-install-recommends "${deb}" >/dev/null
}

step "install ${deb##*/}"
install_pkg
[ -x /usr/bin/${PKG} ] || fail "/usr/bin/${PKG} missing"
[ -f /usr/lib/systemd/system/${PKG}.service ] || fail "unit missing"
reported="$(/usr/bin/${PKG} --version)"
case "${reported}" in
    "${PKG} ${upstream}"*) step "--version: ${reported}" ;;
    *) fail "--version reports '${reported}', expected ${PKG} ${upstream}" ;;
esac
getent passwd "${PKG}" >/dev/null || fail "system user ${PKG} missing"
[ "$(getent passwd "${PKG}" | cut -d: -f7)" = /usr/sbin/nologin ] || fail "user ${PKG} has a login shell"
[ "$(id -u "${PKG}")" -lt 1000 ] || fail "user ${PKG} is not a system user"
[ "$(id -gn "${PKG}")" = "${PKG}" ] || fail "user ${PKG} is not in group ${PKG}"
no_enablement
[ ! -e /etc/${PKG} ] || fail "/etc/${PKG} was created (keys are the operator's)"
[ ! -e /var/lib/${PKG} ] || fail "/var/lib/${PKG} was created (nothing may run on install)"
if pgrep -f "/usr/bin/${PKG}" >/dev/null; then fail "${PKG} is running after install"; fi
systemd-analyze verify /usr/lib/systemd/system/${PKG}.service || fail "systemd-analyze verify failed"
step "installed: nothing enabled, running or created; unit verifies"

step "standalone publisher first start and restart in the disposable container"
export CONFIGURATION_DIRECTORY=/etc/$PKG RUNTIME_DIRECTORY=/run/$PKG-key
install -d -m 0755 "$CONFIGURATION_DIRECTORY"
install -d -m 0700 "$RUNTIME_DIRECTORY"
/usr/lib/$PKG/provision-key
test -s "$CONFIGURATION_DIRECTORY/signing.pub"
test ! -e "$CONFIGURATION_DIRECTORY/signing.key"
test "$(stat -c '%a' "$CONFIGURATION_DIRECTORY/signing.cred")" = 600
systemd-creds decrypt --name=signing.key "$CONFIGURATION_DIRECTORY/signing.cred" - |
    cmp - "$RUNTIME_DIRECTORY/signing.key"
mv "$CONFIGURATION_DIRECTORY/signing.cred" "$RUNTIME_DIRECTORY/original"
if /usr/lib/$PKG/provision-key; then fail "replaced a missing identity"; fi
mv "$RUNTIME_DIRECTORY/original" "$CONFIGURATION_DIRECTORY/signing.cred"
/usr/lib/$PKG/provision-key
rm -f "$RUNTIME_DIRECTORY/signing.key" "$RUNTIME_DIRECTORY/signing.cred" "$RUNTIME_DIRECTORY/signing.pub"
unset RUNTIME_DIRECTORY CONFIGURATION_DIRECTORY

step "reinstall (idempotent maintainer scripts)"
apt-get install -y -q --reinstall "${deb}" >/dev/null
dpkg-reconfigure "${PKG}" >/dev/null
no_enablement

step "remove"
# Stand-ins for what an operator and a run leave behind.
install -d -m 0755 /etc/${PKG} /var/lib/${PKG}/state
echo "not a real key" > /etc/${PKG}/signing.key
apt-get remove -y -q "${PKG}" >/dev/null
[ ! -e /usr/bin/${PKG} ] || fail "binary left after remove"
[ -d /var/lib/${PKG} ] || fail "remove deleted the state"
[ -f /etc/needrestart/conf.d/50-${PKG}.conf ] || fail "remove deleted the conffile"

step "purge"
apt-get purge -y -q "${PKG}" >/dev/null
[ ! -e /var/lib/${PKG} ] || fail "purge left /var/lib/${PKG}"
[ ! -e /etc/needrestart/conf.d/50-${PKG}.conf ] || fail "purge left the needrestart conffile"
[ ! -e /usr/lib/systemd/system/${PKG}.service ] || fail "purge left the unit"
[ -f /etc/${PKG}/signing.key ] || fail "purge deleted the operator's key"
status="$(dpkg-query -W -f '${Status}' "${PKG}" 2>/dev/null || true)"
case "${status}" in "" | *" not-installed") ;; *) fail "dpkg still knows ${PKG} after purge: ${status}" ;; esac
if ls /var/lib/dpkg/info/${PKG}.* >/dev/null 2>&1; then fail "dpkg still has ${PKG} metadata"; fi
no_enablement
getent passwd "${PKG}" >/dev/null || fail "purge removed the system user (it is kept)"
rm -rf "/etc/${PKG:?}"

step "install over a leftover group without its user"
userdel "${PKG}"
getent group "${PKG}" >/dev/null || groupadd --system "${PKG}"
install_pkg
[ "$(id -gn "${PKG}")" = "${PKG}" ] || fail "user ${PKG} did not join the existing group"
apt-get purge -y -q "${PKG}" >/dev/null

step "OK"
