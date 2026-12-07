from __future__ import annotations

import ast
import inspect
from pathlib import Path

import pytest

from price_bot.providers import all_fetchers
from price_bot.providers import base as providers_base

from support import FIXTURE_DIR, fixture_profiles


def test_every_provider_fixture_parses_into_profiles() -> None:
    profile_counts: dict[str, int] = {}
    for profile in fixture_profiles():
        profile_counts[profile.provider.id] = profile_counts.get(profile.provider.id, 0) + 1
        assert profile.catalog_version == "test-catalog"
    assert profile_counts == {
        "aws-s3": 10,
        "cloudflare-r2": 2,
        "wasabi": 1,
        "backblaze-b2": 2,
        "digitalocean-spaces": 2,
        "storj": 2,
        "minio": 1,
        "ceph": 1,
        "other": 1,
    }


def test_fixture_loads_are_marked_fixture_and_stamped() -> None:
    for fetcher in all_fetchers():
        if not fetcher.requires_fetch:
            continue
        result = fetcher.load_fixture(FIXTURE_DIR)
        assert result.mode == "fixture"
        for profile in fetcher.profiles_from(result, "c", "abc123"):
            assert profile.provider.id == fetcher.provider_key
            assert profile.provenance["source_mode"] == "fixture"
            assert profile.provenance["retrieved_at"] == result.fetched_at
            assert profile.provenance["source_snapshot_sha256"] == "abc123"
            assert profile.effective_at == result.fetched_at


def test_manual_required_profiles_do_not_fake_hosted_rates() -> None:
    for fetcher in all_fetchers():
        if fetcher.requires_fetch:
            continue
        assert fetcher.provider_key in {"minio", "ceph", "other"}
        [profile] = fetcher.manual_profiles("c")
        assert profile.confidence.level == "low"
        assert profile.provenance["manual_required"] is True
        assert profile.provenance["source_mode"] == "manual"
        assert profile.provenance["source_snapshot_sha256"] is None
        assert profile.meters == {}
        with pytest.raises(RuntimeError):
            fetcher.fetch_live()


def test_no_provider_ships_built_in_prices() -> None:
    # Rates come only from a fetch of the provider's source: no provider module may define a
    # module-level bytes/dict price table or a curated fallback to fall back on.
    for fetcher in all_fetchers():
        module = inspect.getmodule(type(fetcher))
        tree = ast.parse(Path(module.__file__).read_text())
        for node in tree.body:
            if isinstance(node, ast.Assign | ast.AnnAssign):
                targets = node.targets if isinstance(node, ast.Assign) else [node.target]
                names = {target.id for target in targets if isinstance(target, ast.Name)}
                assert not any("CURATED" in name for name in names), (module.__name__, names)
                assert not (
                    isinstance(node.value, ast.Constant) and isinstance(node.value.value, bytes)
                ), (module.__name__, names)
        assert not hasattr(fetcher, "curated_payload"), fetcher.provider_key
    assert not hasattr(providers_base.ProviderFetcher, "fetch")
