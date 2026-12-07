from __future__ import annotations

from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from typing import Literal

from price_bot.normalizer.models import RatingProfile
from price_bot.normalizer.rating_profile import utc_now_iso
from price_bot.scrape.http import PriceBotHttpClient

# Where a profile's rates came from, recorded as ``provenance.source_mode``:
#   live     a fetch of the provider's published source; the only mode that is stored and published
#   fixture  a committed test fixture (``price-bot check-sources --fixture-dir``); never stored
#   manual   no public price list exists (self-hosted software); the profile carries no rates
SourceMode = Literal["live", "fixture", "manual"]
PUBLISHABLE_SOURCE_MODES = frozenset({"live", "manual"})


@dataclass(frozen=True)
class SourceDefinition:
    kind: str
    url: str | None = None
    fixture_name: str | None = None
    region: str | None = None
    enabled: bool = True
    priority: int = 100


@dataclass(frozen=True)
class FetchResult:
    source: SourceDefinition
    payload: bytes
    content_type: str | None
    mode: SourceMode
    fetched_at: str = field(default_factory=utc_now_iso)
    metadata: dict = field(default_factory=dict)
    http_status: int | None = None


class ProviderFetcher:
    """A provider whose prices come from its own published source.

    There is no built-in price table: rates are read from a live fetch (``fetch_live``), or, for
    offline parser checks only, from a committed fixture (``load_fixture``). Fixture profiles are
    marked ``source_mode: fixture`` and are never stored or published.
    """

    provider_key: str
    display_name: str
    api_family = "s3-compatible"
    requires_fetch = True

    def sources(self) -> list[SourceDefinition]:
        raise NotImplementedError

    def fetch_live(self) -> FetchResult:
        source = self.sources()[0]
        if not source.url:
            raise RuntimeError(f"{self.provider_key} has no live URL configured")
        client = PriceBotHttpClient()
        try:
            response = client.get(source.url)
        finally:
            client.close()
        return FetchResult(
            source=source,
            payload=response.content,
            content_type=response.headers.get("content-type"),
            mode="live",
            metadata={"mode": "live", "url": source.url, "final_url": str(response.url)},
            http_status=response.status_code,
        )

    def load_fixture(self, fixture_dir: Path) -> FetchResult:
        source = self.sources()[0]
        if not source.fixture_name:
            raise FileNotFoundError(f"{self.provider_key} has no fixture")
        fixture_path = fixture_dir / source.fixture_name
        return FetchResult(
            source=source,
            payload=fixture_path.read_bytes(),
            content_type=_content_type(source.fixture_name),
            mode="fixture",
            metadata={"mode": "fixture", "fixture": str(fixture_path)},
        )

    def build_profiles(
        self, payload: bytes, catalog_version: str, source_snapshot_sha256: str
    ) -> list[RatingProfile]:
        raise NotImplementedError

    def profiles_from(
        self,
        result: FetchResult,
        catalog_version: str,
        source_snapshot_sha256: str,
    ) -> list[RatingProfile]:
        """Parse a fetch and stamp every profile with where and when its rates were read."""
        profiles = self.build_profiles(result.payload, catalog_version, source_snapshot_sha256)
        for profile in profiles:
            profile.effective_at = result.fetched_at
            profile.provenance["source_mode"] = result.mode
            profile.provenance["retrieved_at"] = result.fetched_at
            profile.provenance["source_url"] = result.source.url
        return profiles


class ManualProviderFetcher(ProviderFetcher):
    """Self-hosted or operator-defined storage: no public price list exists to read.

    Its single profile carries no meters and says the operator must supply costs. Nothing is
    fetched, so nothing can be stale; the profile is published as ``source_mode: manual``.
    """

    requires_fetch = False
    documentation_url: str | None = None

    def sources(self) -> list[SourceDefinition]:
        return [SourceDefinition(kind="manual", url=None)]

    def fetch_live(self) -> FetchResult:
        raise RuntimeError(f"{self.provider_key} has no price list to fetch")

    def load_fixture(self, fixture_dir: Path) -> FetchResult:
        raise RuntimeError(f"{self.provider_key} has no price list to parse")

    def build_profiles(self, payload, catalog_version, source_snapshot_sha256):
        raise RuntimeError(f"{self.provider_key} has no price list to parse")

    def manual_profiles(self, catalog_version: str) -> list[RatingProfile]:
        profiles = self.build_manual_profiles(catalog_version)
        for profile in profiles:
            profile.provenance["source_mode"] = "manual"
            if self.documentation_url:
                profile.provenance["documentation_url"] = self.documentation_url
        return profiles

    def build_manual_profiles(self, catalog_version: str) -> list[RatingProfile]:
        raise NotImplementedError


def make_catalog_version() -> str:
    return datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")


def _content_type(name: str) -> str:
    if name.endswith(".json"):
        return "application/json"
    if name.endswith(".md"):
        return "text/markdown"
    if name.endswith(".html"):
        return "text/html"
    return "application/octet-stream"
