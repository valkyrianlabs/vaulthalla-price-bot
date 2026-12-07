"""What a refresh stores and a publish ships when sources work, break and recover.

Owner decision (vaulthalla-server#547, 2026-12-07): fallback prices are the latest successful
scrape, never built-in figures. Runs the real CLI against a throwaway SQLite file and a fake web
serving the real-page fixtures through the real fetch code; never the service database.
"""

from __future__ import annotations

import json
from datetime import datetime, timedelta
from pathlib import Path

import pytest
from typer.testing import CliRunner

from price_bot.cli import app
from price_bot.publish.artifacts import publish_catalog

from support import FakeWeb, fixture_profiles


@pytest.fixture
def env(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    values = {
        "DATABASE_URL": f"sqlite:///{tmp_path / 'price-bot.db'}",
        "PRICE_BOT_RAW_DIR": str(tmp_path / "raw"),
        "PRICE_BOT_SIGNING_PRIVATE_KEY_PATH": str(tmp_path / "keys" / "ed25519.key"),
        "PRICE_BOT_SIGNING_PUBLIC_KEY_PATH": str(tmp_path / "keys" / "ed25519.pub"),
        "PRICE_BOT_LIVE": "0",
    }
    for key, value in values.items():
        monkeypatch.setenv(key, value)
    # Catalog versions have one-second resolution; these refreshes run faster than that.
    versions = iter(f"20261207T{n:06d}Z" for n in range(1, 1000))
    monkeypatch.setattr("price_bot.providers.base.make_catalog_version", lambda: next(versions))
    assert CliRunner().invoke(app, ["db", "init"]).exit_code == 0
    return tmp_path


def run(*args: str, code: int = 0) -> str:
    result = CliRunner().invoke(app, list(args))
    assert result.exit_code == code, result.output
    return result.output


def publish(out: Path) -> tuple[dict, dict[str, dict]]:
    run("publish", "--out", str(out))
    run("validate", str(out / "manifest.json"))
    manifest = json.loads((out / "manifest.json").read_bytes())
    profiles = {ref["profile_id"]: json.loads((out / ref["href"]).read_bytes()) for ref in manifest["profiles"]}
    return manifest, profiles


def test_refresh_without_live_fetches_nothing_and_stores_nothing(env: Path, monkeypatch) -> None:
    web = FakeWeb(monkeypatch)
    output = run("refresh", code=2)
    assert "--live" in output
    assert web.requests == []
    result = CliRunner().invoke(app, ["publish", "--out", str(env / "out")])
    assert result.exit_code != 0
    assert "No profiles found" in str(result.exception)


def test_a_provider_never_fetched_successfully_publishes_no_profile(env: Path, monkeypatch) -> None:
    web = FakeWeb(monkeypatch)
    web.break_provider("cloudflare-r2")
    output = run("refresh", "--live", code=1)
    assert "cloudflare-r2: refresh failed" in output
    assert "backblaze-b2: stored snapshot" in output

    _, profiles = publish(env / "out")
    assert "backblaze-b2/global/standard" in profiles
    assert not any(profile_id.startswith("cloudflare-r2/") for profile_id in profiles)
    assert (env / "out/profiles/backblaze-b2/global/standard.json.sig").exists()


def test_latest_successful_fetch_stays_published_marked_failed_until_it_recovers(
    env: Path, monkeypatch
) -> None:
    web = FakeWeb(monkeypatch)
    run("refresh", "--live")
    _, first = publish(env / "v1")
    r2 = first["cloudflare-r2/global/standard"]
    retrieved_at = r2["provenance"]["retrieved_at"]
    assert r2["provenance"]["source_mode"] == "live"
    assert r2["provenance"]["source_url"] == "https://developers.cloudflare.com/r2/platform/pricing/"
    assert r2["provenance"]["latest_attempt"]["status"] == "succeeded"
    assert r2["effective_at"] == retrieved_at
    assert not any("failed to refresh" in item for item in r2["confidence"]["unknowns"])

    web.break_provider("cloudflare-r2")
    run("refresh", "--live", code=1)
    _, second = publish(env / "v2")
    stale = second["cloudflare-r2/global/standard"]
    attempt = stale["provenance"]["latest_attempt"]
    assert attempt["status"] == "failed"
    assert attempt["failing_since"] == attempt["attempted_at"]
    assert "Parser sentinel" in attempt["error"]
    # The rates and their fetch time are the earlier success's, not built-in figures.
    assert stale["provenance"]["retrieved_at"] == retrieved_at
    assert stale["meters"] == r2["meters"]
    assert stale["catalog_version"] == r2["catalog_version"]
    note = stale["confidence"]["unknowns"][0]
    assert note.startswith("Cloudflare R2 price source has failed to refresh since ")
    assert retrieved_at in note
    # Every R2 profile of that refresh stays, marked the same way.
    ia = second["cloudflare-r2/global/infrequent-access"]["provenance"]["latest_attempt"]
    assert ia == attempt
    # Providers that still work moved on to the new refresh.
    assert second["backblaze-b2/global/standard"]["catalog_version"] != r2["catalog_version"]
    assert second["backblaze-b2/global/standard"]["provenance"]["latest_attempt"]["status"] == "succeeded"

    run("refresh", "--live", code=1)
    _, third = publish(env / "v3")
    again = third["cloudflare-r2/global/standard"]["provenance"]["latest_attempt"]
    assert again["failing_since"] == attempt["failing_since"]
    assert third["cloudflare-r2/global/standard"]["provenance"]["retrieved_at"] == retrieved_at

    web.restore("cloudflare-r2")
    run("refresh", "--live")
    _, fourth = publish(env / "v4")
    recovered = fourth["cloudflare-r2/global/standard"]
    assert recovered["provenance"]["latest_attempt"]["status"] == "succeeded"
    assert recovered["provenance"]["retrieved_at"] >= retrieved_at
    assert recovered["catalog_version"] != r2["catalog_version"]
    assert not any("failed to refresh" in item for item in recovered["confidence"]["unknowns"])


def test_profiles_expire_72_hours_after_publish(env: Path, monkeypatch) -> None:
    FakeWeb(monkeypatch)
    run("refresh", "--live")
    manifest, profiles = publish(env / "out")
    generated = datetime.fromisoformat(manifest["generated_at"].replace("Z", "+00:00"))
    expected = (generated + timedelta(hours=72)).isoformat().replace("+00:00", "Z")
    assert {ref["expires_at"] for ref in manifest["profiles"]} == {expected}
    assert {profile["expires_at"] for profile in profiles.values()} == {expected}


def test_manual_providers_publish_rateless_profiles_without_a_fetch(env: Path, monkeypatch) -> None:
    web = FakeWeb(monkeypatch)
    run("refresh", "--live")
    assert not any("min.io" in url or "ceph.com" in url for url in web.requests)
    _, profiles = publish(env / "out")
    for profile_id in ("minio/operator/manual", "ceph/operator/manual", "other/operator/manual"):
        profile = profiles[profile_id]
        assert profile["meters"] == {}
        assert profile["provenance"]["source_mode"] == "manual"
        assert profile["provenance"]["manual_required"] is True
        assert "retrieved_at" not in profile["provenance"]
        assert "latest_attempt" not in profile["provenance"]
        assert profile["provenance"].get("source_snapshot_sha256") is None


def test_normalize_keeps_the_fetch_time_of_the_snapshot(env: Path, monkeypatch) -> None:
    FakeWeb(monkeypatch)
    run("refresh", "--live", "--provider", "storj")
    _, before = publish(env / "v1")
    run("normalize", "--provider", "storj")
    _, after = publish(env / "v2")
    for profile_id in ("storj/global/standard", "storj/global/advanced"):
        assert after[profile_id]["catalog_version"] != before[profile_id]["catalog_version"]
        assert after[profile_id]["provenance"]["retrieved_at"] == before[profile_id]["provenance"]["retrieved_at"]
        assert after[profile_id]["meters"] == before[profile_id]["meters"]


def test_check_sources_parses_fixtures_without_a_database(monkeypatch) -> None:
    monkeypatch.delenv("DATABASE_URL", raising=False)
    output = CliRunner().invoke(
        app, ["check-sources", "--fixture-dir", "tests/fixtures/providers"], env={"COLUMNS": "200"}
    ).output
    assert "storj/global/standard (fixture): egress=0.007/gb" in output
    assert "wasabi/global/pay-as-you-go (fixture)" in output
    assert "storage=7.99/tb_month" in output


class ListStore:
    def __init__(self, profiles) -> None:
        self.profiles = profiles

    def publishable_profiles(self, session):
        return self.profiles

    def record_publish(self, session, **kwargs) -> None:
        pass


def test_publish_refuses_profiles_not_read_from_a_live_fetch(tmp_path: Path, monkeypatch) -> None:
    monkeypatch.setenv("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH", str(tmp_path / "ed25519.key"))
    monkeypatch.setenv("PRICE_BOT_SIGNING_PUBLIC_KEY_PATH", str(tmp_path / "ed25519.pub"))
    from price_bot.config import load_settings

    parsed = [p for p in fixture_profiles() if p.provider.id == "wasabi"]
    with pytest.raises(RuntimeError, match="not read from a live fetch"):
        publish_catalog(None, ListStore(parsed), tmp_path / "out", load_settings())
    parsed[0].provenance["source_mode"] = "fixture"
    with pytest.raises(RuntimeError, match="not read from a live fetch"):
        publish_catalog(None, ListStore(parsed), tmp_path / "out", load_settings())
