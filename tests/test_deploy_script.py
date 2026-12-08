"""deploy/ci-deploy.sh against a temporary root: stage, flip, health check, rollback and pruning.

The script runs with --root, so every host path lives under tmp_path and ci-host is a fake that records its calls and,
on restart, writes health.json as the daemon would. The binary is a fake too (its --version and validate), so nothing
here builds or starts the real daemon and every case takes milliseconds.
"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "deploy" / "ci-deploy.sh"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
UNIT = "vaulthalla-price-bot"

FAKE_BINARY = """#!/usr/bin/env bash
# A stand-in for vaulthalla-price-bot: --version, and validate as the test configures it.
case "$1" in
    --version) echo "vaulthalla-price-bot 0.1.0 (commit $FAKE_BUILD_COMMIT)" ;;
    validate) echo "validate $*" >> "$FAKE_LOG"; exit "${FAKE_VALIDATE_EXIT:-0}" ;;
    *) exit 2 ;;
esac
"""

# On restart, the daemon writes health.json; this one writes what FAKE_HEALTH_* say (status "none" writes nothing).
FAKE_CI_HOST = """#!/usr/bin/env bash
echo "ci-host $* -> $(readlink "$FAKE_ROOT/srv/vaulthalla-price-bot/current")" >> "$FAKE_LOG"
if [[ "$1 $2" == "service restart" && "${FAKE_HEALTH_STATUS}" != "none" ]]; then
    printf '{"commit": "%s", "started_at": "%s", "status": "%s", "version": "0.1.0"}\\n' \\
        "${FAKE_HEALTH_COMMIT}" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "${FAKE_HEALTH_STATUS}" \\
        > "$FAKE_ROOT/var/lib/vaulthalla-price-bot/public/health.json"
fi
"""


class Host:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.srv = root / "srv" / UNIT
        self.public = root / "var" / "lib" / UNIT / "public"
        self.log = root / "calls.log"
        (self.srv / "releases").mkdir(parents=True)
        self.public.mkdir(parents=True)
        (root / "etc" / UNIT).mkdir(parents=True)
        (root / "etc" / UNIT / "signing.pub").write_text("TEST public key\n")
        sbin = root / "usr" / "local" / "sbin"
        sbin.mkdir(parents=True)
        self._executable(sbin / "ci-host", FAKE_CI_HOST)
        self.binary = self._executable(root / "build" / UNIT, FAKE_BINARY)
        self.log.write_text("")

    @staticmethod
    def _executable(path: Path, text: str) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        path.chmod(0o755)
        return path

    def add_release(self, name: str, *, serve: bool = False) -> None:
        (self.srv / "releases" / name / "bin").mkdir(parents=True)
        if serve:
            self.serve(name)

    def serve(self, name: str) -> None:
        current = self.srv / "current"
        if current.is_symlink():
            current.unlink()
        current.symlink_to(f"releases/{name}")

    def current(self) -> str:
        return os.readlink(self.srv / "current")

    def releases(self) -> list[str]:
        return sorted(p.name for p in (self.srv / "releases").iterdir())

    def calls(self) -> list[str]:
        return self.log.read_text().splitlines()

    def deploy(self, *, health_status: str = "ok", health_commit: str = COMMIT, validate_exit: int = 0,
               build_commit: str = COMMIT) -> subprocess.CompletedProcess[str]:
        env = {
            "PATH": os.environ["PATH"],
            "FAKE_ROOT": str(self.root),
            "FAKE_LOG": str(self.log),
            "FAKE_BUILD_COMMIT": build_commit,
            "FAKE_HEALTH_STATUS": health_status,
            "FAKE_HEALTH_COMMIT": health_commit,
            "FAKE_VALIDATE_EXIT": str(validate_exit),
            "PRICE_BOT_DEPLOY_HEALTH_ATTEMPTS": "2",
            "PRICE_BOT_DEPLOY_HEALTH_INTERVAL": "0",
        }
        return subprocess.run(
            ["bash", str(SCRIPT), "--binary", str(self.binary), "--commit", COMMIT, "--root", str(self.root)],
            env=env, capture_output=True, text=True, timeout=30, check=False,
        )


@pytest.fixture
def host(tmp_path: Path) -> Host:
    return Host(tmp_path)


def new_releases(host: Host, before: list[str]) -> list[str]:
    return [name for name in host.releases() if name not in before]


def test_first_deploy_stages_flips_restarts_and_validates(host: Host) -> None:
    result = host.deploy()
    assert result.returncode == 0, result.stdout + result.stderr
    [name] = host.releases()
    assert host.current() == f"releases/{name}"
    staged = host.srv / "releases" / name / "bin" / UNIT
    assert staged.read_text() == host.binary.read_text()
    assert staged.stat().st_mode & 0o777 == 0o755
    assert host.calls() == [
        f"ci-host service restart {UNIT} -> releases/{name}",
        f"validate validate {host.public}/current --public-key {host.root}/etc/{UNIT}/signing.pub",
    ]
    assert "deployed release" in result.stdout


def test_success_keeps_the_newest_five_releases(host: Host) -> None:
    old = [f"2026120{day}T000000Z" for day in range(1, 8)]
    for name in old:
        host.add_release(name)
    host.serve(old[-1])
    result = host.deploy(health_status="degraded")
    assert result.returncode == 0, result.stdout + result.stderr
    [name] = new_releases(host, old)
    assert host.current() == f"releases/{name}"
    assert host.releases() == sorted(old[-4:] + [name])


def test_unhealthy_release_rolls_back_to_the_previous_one(host: Host) -> None:
    host.add_release("20261201T000000Z", serve=True)
    result = host.deploy(health_status="failing")
    assert result.returncode == 1
    assert "rolled back to releases/20261201T000000Z" in result.stderr
    assert host.current() == "releases/20261201T000000Z"
    [name] = new_releases(host, ["20261201T000000Z"])
    calls = host.calls()
    assert calls[0] == f"ci-host service restart {UNIT} -> releases/{name}"
    assert calls[1] == f"ci-host service status {UNIT} -> releases/{name}"
    assert calls[2] == f"ci-host service restart {UNIT} -> releases/20261201T000000Z"
    assert not any(call.startswith("validate") for call in calls)
    assert "not healthy after 2 checks: status failing" in result.stdout


def test_health_from_another_build_is_not_this_one(host: Host) -> None:
    host.add_release("20261201T000000Z", serve=True)
    result = host.deploy(health_commit="f" * 40)
    assert result.returncode == 1
    assert host.current() == "releases/20261201T000000Z"
    assert "reports 0.1.0 at ffff" in result.stdout


def test_no_health_written_rolls_back(host: Host) -> None:
    host.add_release("20261201T000000Z", serve=True)
    (host.public / "health.json").write_text(json.dumps(
        {"commit": COMMIT, "started_at": "2020-01-01T00:00:00Z", "status": "ok", "version": "0.1.0"}))
    result = host.deploy(health_status="none")
    assert result.returncode == 1
    assert "is before the restart" in result.stdout
    assert host.current() == "releases/20261201T000000Z"


def test_failed_validation_rolls_back(host: Host) -> None:
    host.add_release("20261201T000000Z", serve=True)
    result = host.deploy(validate_exit=1)
    assert result.returncode == 1
    assert "validate failed" in result.stdout
    assert host.current() == "releases/20261201T000000Z"


def test_unhealthy_first_deploy_stays_and_fails(host: Host) -> None:
    result = host.deploy(health_status="failing")
    assert result.returncode == 1
    assert "no previous release" in result.stderr
    [name] = host.releases()
    assert host.current() == f"releases/{name}"
    assert [c for c in host.calls() if "restart" in c] == [f"ci-host service restart {UNIT} -> releases/{name}"]


def test_a_binary_built_from_another_commit_is_refused_before_anything_changes(host: Host) -> None:
    host.add_release("20261201T000000Z", serve=True)
    result = host.deploy(build_commit="f" * 40)
    assert result.returncode == 1
    assert "not commit" in result.stderr
    assert host.releases() == ["20261201T000000Z"]
    assert host.calls() == []


def test_without_the_releases_directory_nothing_happens(host: Host) -> None:
    (host.srv / "releases").rmdir()
    result = host.deploy()
    assert result.returncode == 1
    assert "one-time host setup" in result.stderr
    assert host.calls() == []
