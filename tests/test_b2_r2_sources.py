"""Parsers against the pricing pages as the providers serve them (issue vaulthalla-server#547).

The fixtures are excerpts of the live pages captured 2026-12-07. The earlier fixtures were
hand-written sentences the real pages never contained, so a live refresh failed for Backblaze B2
("3x average" missing) and Cloudflare R2 (the docs moved to a Markdown table) while every test
passed.
"""

from __future__ import annotations

from decimal import Decimal
from pathlib import Path

import pytest

from price_bot.normalizer.rating_profile import profile_json_dict
from price_bot.providers.backblaze_b2 import CURATED as B2_CURATED
from price_bot.providers.backblaze_b2 import BackblazeB2Fetcher
from price_bot.providers.cloudflare_r2 import CURATED as R2_CURATED
from price_bot.providers.cloudflare_r2 import CloudflareR2Fetcher

FIXTURE_DIR = Path(__file__).parent / "fixtures" / "providers"


def rates(profile) -> dict[str, Decimal]:
    return {key: Decimal(str(m["tiers"][0]["rate"])) for key, m in profile_json_dict(profile)["meters"].items()}


@pytest.mark.parametrize(
    "payload",
    [(FIXTURE_DIR / "backblaze_b2.html").read_bytes(), B2_CURATED],
    ids=["live-page-2026-12", "curated"],
)
def test_b2_parses_live_page_layout_and_curated_payload(payload: bytes) -> None:
    profiles = {p.scope.storage_class: p for p in BackblazeB2Fetcher().build_profiles(payload, "c", "s")}
    assert set(profiles) == {"standard", "overdrive"}
    standard = profiles["standard"]
    assert standard.profile_id == "backblaze-b2/global/standard"
    assert rates(standard) == {
        "storage": Decimal("0.00695"),
        "egress": Decimal("0.01"),
        "free_operations": Decimal("0"),
        "class_d": Decimal("0.004"),
    }
    egress = profile_json_dict(standard)["meters"]["egress"]
    assert egress["rules"] == {"included_egress_multiple_of_storage": "3"}
    assert profile_json_dict(standard)["meters"]["storage"]["free_tier_amount"] == "10"
    overdrive = profiles["overdrive"]
    assert rates(overdrive)["storage"] == Decimal("0.015")
    assert rates(overdrive)["egress"] == Decimal("0")


def test_b2_overdrive_price_is_not_taken_from_the_standard_card() -> None:
    # Without the FAQ sentence the Overdrive figure must come from its own card, never from the
    # Backblaze B2 card that precedes it on the page.
    payload = (FIXTURE_DIR / "backblaze_b2.html").read_bytes()
    payload = payload.replace(b"pricing starts at $15 per TB/month", b"pricing is different")
    profiles = {p.scope.storage_class: p for p in BackblazeB2Fetcher().build_profiles(payload, "c", "s")}
    assert rates(profiles["overdrive"])["storage"] == Decimal("0.015")
    assert rates(profiles["standard"])["storage"] == Decimal("0.00695")


def test_b2_rejects_a_page_without_its_prices() -> None:
    with pytest.raises(ValueError):
        BackblazeB2Fetcher().build_profiles(b"<html><body>Backblaze B2</body></html>", "c", "s")


@pytest.mark.parametrize(
    "payload",
    [(FIXTURE_DIR / "cloudflare_r2.md").read_bytes(), R2_CURATED],
    ids=["live-docs-2026-12", "curated"],
)
def test_r2_parses_docs_table_and_curated_payload(payload: bytes) -> None:
    profiles = {p.scope.storage_class: p for p in CloudflareR2Fetcher().build_profiles(payload, "c", "s")}
    assert rates(profiles["standard"]) == {
        "storage": Decimal("0.015"),
        "request_class_a": Decimal("4.50"),
        "request_class_b": Decimal("0.36"),
        "free_operations": Decimal("0"),
        "egress": Decimal("0"),
    }
    assert rates(profiles["infrequent-access"]) == {
        "storage": Decimal("0.01"),
        "request_class_a": Decimal("9.00"),
        "request_class_b": Decimal("0.90"),
        "free_operations": Decimal("0"),
        "egress": Decimal("0"),
        "retrieval": Decimal("0.01"),
    }


def test_r2_refuses_a_table_that_charges_egress() -> None:
    payload = (FIXTURE_DIR / "cloudflare_r2.md").read_bytes().replace(
        b"| Egress (data transfer to Internet) | Free <sup>[1](#user-content-fn-1)</sup> | Free",
        b"| Egress (data transfer to Internet) | $0.05 / GB | Free",
        1,
    )
    with pytest.raises(ValueError, match="egress"):
        CloudflareR2Fetcher().build_profiles(payload, "c", "s")
