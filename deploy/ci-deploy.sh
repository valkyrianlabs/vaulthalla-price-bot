#!/usr/bin/env bash
# Copyright (c) 2026 Valkyrian Labs LLC
#
# Deploys a built vaulthalla-price-bot on the VPS deploy runner (.github/workflows/deploy.yml; host setup in
# deploy/README.md). Runs as gh-runner (group deploy), whose only privilege is
# `sudo -n /usr/local/sbin/ci-host service restart|status <unit>`.
#
#   1. stage   /srv/vaulthalla-price-bot/releases/<UTC timestamp>/bin/vaulthalla-price-bot (0755)
#   2. flip    /srv/vaulthalla-price-bot/current -> releases/<timestamp>, atomically (rename over the old link)
#   3. restart the unit through ci-host
#   4. health  wait (bounded) until /var/lib/vaulthalla-price-bot/public/health.json reports this build's version and
#              commit, a started_at no earlier than the restart, and status ok or degraded; then the new binary's
#              `validate` must pass on public/current against /etc/vaulthalla-price-bot/signing.pub
#   5. prune   keep the newest 5 releases (never the one being served)
# If 4 fails, current goes back to the previous release, the unit is restarted on it, and the script fails; with no
# previous release the new one stays and the script fails.
#
# usage: deploy/ci-deploy.sh --binary PATH --commit SHA [--root DIR]
#   --root DIR   prefix every host path with DIR and run DIR/usr/local/sbin/ci-host directly (no sudo): for tests
# environment (tests): PRICE_BOT_DEPLOY_HEALTH_ATTEMPTS (60), PRICE_BOT_DEPLOY_HEALTH_INTERVAL (5 seconds)
set -euo pipefail

readonly UNIT="vaulthalla-price-bot"
readonly KEEP_RELEASES=5

die() {
    printf 'ci-deploy: error: %s\n' "$*" >&2
    exit 1
}

log() {
    printf 'ci-deploy: %s\n' "$*"
}

binary=""
commit=""
root=""
while (($# > 0)); do
    case "$1" in
        --binary) binary="${2:?--binary needs a path}"; shift 2 ;;
        --commit) commit="${2:?--commit needs a sha}"; shift 2 ;;
        --root) root="${2:?--root needs a directory}"; shift 2 ;;
        *) die "unknown argument: $1" ;;
    esac
done
[[ -n "${binary}" && -n "${commit}" ]] || die "usage: ci-deploy.sh --binary PATH --commit SHA [--root DIR]"
[[ -x "${binary}" ]] || die "${binary} is not an executable"
[[ "${commit}" =~ ^[0-9a-f]{7,64}$ ]] || die "--commit must be a lowercase hex git commit"
command -v python3 >/dev/null || die "python3 is required (JSON and an atomic rename)"

readonly srv="${root}/srv/${UNIT}"
readonly public="${root}/var/lib/${UNIT}/public"
readonly public_key="${root}/etc/${UNIT}/signing.pub"
readonly attempts="${PRICE_BOT_DEPLOY_HEALTH_ATTEMPTS:-60}"
readonly interval="${PRICE_BOT_DEPLOY_HEALTH_INTERVAL:-5}"
if [[ -n "${root}" ]]; then
    ci_host=("${root}/usr/local/sbin/ci-host")
else
    ci_host=(sudo -n /usr/local/sbin/ci-host)
fi

# What the build says it is: "vaulthalla-price-bot <version> (commit <sha>)".
version_line="$("${binary}" --version)"
read -r _ version _ <<<"${version_line}"
[[ "${version_line}" == *"(commit ${commit})" ]] || die "the binary reports \"${version_line}\", not commit ${commit}"

# Points `link` at `target` with one rename(2), so a reader sees the old release or the new one, never neither.
repoint() {
    local link="$1" target="$2"
    local temporary
    temporary="$(dirname -- "${link}")/.current.tmp-$$"
    rm -f -- "${temporary}"
    ln -s -- "${target}" "${temporary}"
    python3 -I -c 'import os, sys; os.replace(sys.argv[1], sys.argv[2])' "${temporary}" "${link}"
}

restart() {
    "${ci_host[@]}" service restart "${UNIT}"
}

# Whether health.json describes this build, started at or after $1 (epoch seconds), as ok or degraded. Prints why not.
healthy() {
    python3 -I - "${public}/health.json" "${version}" "${commit}" "$1" <<'PY'
import datetime, json, sys

path, version, commit, since = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
try:
    with open(path, encoding="utf-8") as f:
        health = json.load(f)
    started = datetime.datetime.strptime(health["started_at"], "%Y-%m-%dT%H:%M:%SZ")
    started = int(started.replace(tzinfo=datetime.timezone.utc).timestamp())
except (OSError, ValueError, KeyError, TypeError) as error:
    print(f"health.json unreadable: {error}")
    sys.exit(1)
problems = []
if health.get("version") != version or health.get("commit") != commit:
    problems.append(f"reports {health.get('version')} at {health.get('commit')}")
if started < since:
    problems.append(f"started_at {health['started_at']} is before the restart")
if health.get("status") not in ("ok", "degraded"):
    problems.append(f"status {health.get('status')}")
if problems:
    print("; ".join(problems))
    sys.exit(1)
print(f"status {health['status']}, started_at {health['started_at']}")
PY
}

# Waits for health.json, then validates what is served. Fails when either never comes right.
check() {
    local since="$1" release="$2" reason=""
    for ((i = 1; i <= attempts; i++)); do
        if reason="$(healthy "${since}")"; then
            log "health: ${reason}"
            if "${release}/bin/${UNIT}" validate "${public}/current" --public-key "${public_key}"; then
                return 0
            fi
            log "validate failed on ${public}/current"
            return 1
        fi
        if ((i < attempts)); then sleep "${interval}"; fi
    done
    log "health: not healthy after ${attempts} checks: ${reason}"
    return 1
}

prune() {
    local serving
    serving="$(basename -- "$(readlink -- "${srv}/current")")"
    local -a names=()
    local name
    while IFS= read -r name; do names+=("${name}"); done < <(
        find "${srv}/releases" -mindepth 1 -maxdepth 1 -type d -exec basename {} \; | LC_ALL=C sort -r
    )
    local index
    for ((index = KEEP_RELEASES; index < ${#names[@]}; index++)); do
        name="${names[index]}"
        [[ "${name}" == "${serving}" ]] && continue
        rm -rf -- "${srv:?}/releases/${name:?}"
        log "pruned release ${name}"
    done
}

# 1. stage
[[ -d "${srv}/releases" ]] || die "${srv}/releases does not exist (one-time host setup: deploy/README.md)"
stamp="$(date -u +%Y%m%dT%H%M%SZ)"
name="${stamp}"
for ((n = 1; ; n++)); do
    mkdir -m 0755 -- "${srv}/releases/${name}" 2>/dev/null && break
    ((n < 100)) || die "cannot create a release directory for ${stamp}"
    name="${stamp}-${n}"
done
release="${srv}/releases/${name}"
mkdir -m 0755 -- "${release}/bin"
install -m 0755 -- "${binary}" "${release}/bin/${UNIT}"
log "staged ${version_line} as release ${name}"

# 2. flip
previous=""
if [[ -L "${srv}/current" ]]; then
    previous="$(readlink -- "${srv}/current")"
fi
repoint "${srv}/current" "releases/${name}"
log "current -> releases/${name} (previous: ${previous:-none})"

# 3. restart
since="$(date -u +%s)"
# A unit that fails to start fails the health check below, which rolls back.
if restart; then log "restarted ${UNIT}"; else log "the restart of ${UNIT} reported a failure"; fi

# 4. health, or roll back
if check "${since}" "${release}"; then
    prune
    log "deployed release ${name}"
    exit 0
fi
"${ci_host[@]}" service status "${UNIT}" || true
if [[ -n "${previous}" ]]; then
    repoint "${srv}/current" "${previous}"
    restart || log "the restart on ${previous} failed too"
    die "release ${name} is unhealthy: rolled back to ${previous}"
fi
die "release ${name} is unhealthy and there is no previous release to roll back to: it stays in place"
