"""A provider whose source breaks must not keep the others from refreshing (vaulthalla-server#547).

Runs the real CLI against a throwaway SQLite file, never the service database.
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest
from typer.testing import CliRunner

from price_bot.cli import app
from price_bot.providers.cloudflare_r2 import CloudflareR2Fetcher

FIXTURE_DIR = Path(__file__).parent / "fixtures" / "providers"


def test_refresh_keeps_going_past_a_broken_provider_and_publishes_the_rest(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    env = {
        "DATABASE_URL": f"sqlite:///{tmp_path / 'price-bot.db'}",
        "PRICE_BOT_RAW_DIR": str(tmp_path / "raw"),
        "PRICE_BOT_SIGNING_PRIVATE_KEY_PATH": str(tmp_path / "keys" / "ed25519.key"),
        "PRICE_BOT_SIGNING_PUBLIC_KEY_PATH": str(tmp_path / "keys" / "ed25519.pub"),
        "PRICE_BOT_LIVE": "0",
    }
    for key, value in env.items():
        monkeypatch.setenv(key, value)

    def broken(self, payload, catalog_version, source_snapshot_sha256):
        raise ValueError("Parser sentinel phrase(s) missing: Egress is free")

    monkeypatch.setattr(CloudflareR2Fetcher, "build_profiles", broken)
    runner = CliRunner()
    assert runner.invoke(app, ["db", "init"]).exit_code == 0

    refreshed = runner.invoke(app, ["refresh", "--fixture-dir", str(FIXTURE_DIR)])
    assert refreshed.exit_code == 1, refreshed.output
    assert "cloudflare-r2: refresh failed" in refreshed.output
    assert "backblaze-b2: stored snapshot" in refreshed.output

    out = tmp_path / "public" / "v1"
    published = runner.invoke(app, ["publish", "--out", str(out)])
    assert published.exit_code == 0, published.output
    manifest = json.loads((out / "manifest.json").read_bytes())
    ids = {ref["profile_id"] for ref in manifest["profiles"]}
    assert "backblaze-b2/global/standard" in ids
    assert not any(profile_id.startswith("cloudflare-r2/") for profile_id in ids)
    assert (out / "profiles/backblaze-b2/global/standard.json.sig").exists()
