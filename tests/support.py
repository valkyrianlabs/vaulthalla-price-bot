"""Shared test helpers: fixture profiles and a fake web serving the real-page fixtures."""

from __future__ import annotations

import json
from pathlib import Path

import httpx
import pytest

from price_bot.normalizer.models import RatingProfile
from price_bot.providers import all_fetchers
from price_bot.providers.aws_s3 import AwsS3Fetcher
from price_bot.providers.base import FetchResult
from price_bot.scrape.http import PriceBotHttpClient

FIXTURE_DIR = Path(__file__).parent / "fixtures" / "providers"


def fixture_profiles(
    catalog_version: str = "test-catalog", source_snapshot_sha256: str = "abc123"
) -> list[RatingProfile]:
    """Every provider's profiles: parsed from the committed fixtures, plus the manual ones.

    Parsed straight from ``build_profiles``, so they carry no ``source_mode`` and could not be
    published; ``as_live`` stamps them as a live fetch would.
    """
    profiles: list[RatingProfile] = []
    for fetcher in all_fetchers():
        if fetcher.requires_fetch:
            payload = fetcher.load_fixture(FIXTURE_DIR).payload
            profiles.extend(fetcher.build_profiles(payload, catalog_version, source_snapshot_sha256))
        else:
            profiles.extend(fetcher.manual_profiles(catalog_version))
    return profiles


def live_fixture_profiles(catalog_version: str = "test-catalog") -> list[RatingProfile]:
    """Fixture profiles stamped as if fetched live (for publish tests without a database)."""
    profiles: list[RatingProfile] = []
    for fetcher in all_fetchers():
        if not fetcher.requires_fetch:
            profiles.extend(fetcher.manual_profiles(catalog_version))
            continue
        fixture = fetcher.load_fixture(FIXTURE_DIR)
        live = FetchResult(
            source=fixture.source,
            payload=fixture.payload,
            content_type=fixture.content_type,
            mode="live",
            fetched_at="2026-12-07T12:00:00Z",
        )
        profiles.extend(fetcher.profiles_from(live, catalog_version, "abc123"))
    return profiles


class FakeWeb:
    """Serves each provider's real-page fixture at its live URL, through the real fetch code.

    ``break_provider`` makes a provider's page come back without its prices (a parse failure),
    ``restore`` serves the fixture again.
    """

    BROKEN_PAGE = b"<html><body><h1>Pricing</h1><p>Down for maintenance.</p></body></html>"

    def __init__(self, monkeypatch: pytest.MonkeyPatch) -> None:
        self.pages: dict[str, bytes] = {}
        self.broken: set[str] = set()
        self.requests: list[str] = []
        self._keys: dict[str, str] = {}
        for fetcher in all_fetchers():
            source = fetcher.sources()[0]
            if fetcher.requires_fetch and source.fixture_name:
                self.pages[source.url] = (FIXTURE_DIR / source.fixture_name).read_bytes()
                self._keys[fetcher.provider_key] = source.url
        web = self

        def get(client: PriceBotHttpClient, url: str) -> httpx.Response:
            web.requests.append(url)
            if url not in web.pages:
                raise httpx.ConnectError(f"no fixture for {url}")
            body = web.BROKEN_PAGE if url in web.broken else web.pages[url]
            return httpx.Response(200, content=body, request=httpx.Request("GET", url))

        def bundle(fetcher: AwsS3Fetcher) -> dict:
            url = web._keys["aws-s3"]
            web.requests.append(url)
            if url in web.broken:
                raise httpx.ConnectError("pricing.us-east-1.amazonaws.com unreachable")
            return json.loads(web.pages[url])

        monkeypatch.setattr(PriceBotHttpClient, "get", get)
        monkeypatch.setattr(AwsS3Fetcher, "fetch_live_bundle", bundle)

    def break_provider(self, provider_key: str) -> None:
        self.broken.add(self._keys[provider_key])

    def restore(self, provider_key: str) -> None:
        self.broken.discard(self._keys[provider_key])
