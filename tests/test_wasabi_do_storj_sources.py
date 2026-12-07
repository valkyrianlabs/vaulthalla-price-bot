"""Wasabi, DigitalOcean Spaces and Storj parsers against their pages as served on 2026-12-07.

The fixtures are excerpts of the live pages (Wasabi and Storj HTML with their original markup,
the DigitalOcean docs page as served in Markdown). The earlier fixtures were hand-written
sentences the real pages never contained, so `refresh --live` failed for all three while every
test passed (vaulthalla-server#547).
"""

from __future__ import annotations

from decimal import Decimal

import pytest

from price_bot.normalizer.rating_profile import profile_json_dict
from price_bot.providers.digitalocean_spaces import DigitalOceanSpacesFetcher
from price_bot.providers.storj import StorjFetcher
from price_bot.providers.wasabi import WasabiFetcher

from support import FIXTURE_DIR


def rates(profile) -> dict[str, Decimal]:
    return {key: Decimal(str(m["tiers"][0]["rate"])) for key, m in profile_json_dict(profile)["meters"].items()}


def by_class(fetcher, payload: bytes) -> dict:
    return {p.scope.storage_class: p for p in fetcher.build_profiles(payload, "c", "s")}


WASABI = (FIXTURE_DIR / "wasabi.html").read_bytes()
DIGITALOCEAN = (FIXTURE_DIR / "digitalocean_spaces.md").read_bytes()
STORJ = (FIXTURE_DIR / "storj.html").read_bytes()


def test_wasabi_reads_pay_as_you_go_from_card_and_table() -> None:
    [profile] = WasabiFetcher().build_profiles(WASABI, "c", "s")
    assert profile.profile_id == "wasabi/global/pay-as-you-go"
    assert rates(profile) == {"storage": Decimal("7.99"), "egress": Decimal("0"), "free_operations": Decimal("0")}
    assert profile.meters["storage"].tiers[0].rate_unit == "tb_month"
    assert profile.storage_rules[0].minimum_storage_duration_days == 90
    assert profile.provenance["minimum_billable_storage_tb"] == "1"
    assert profile.provenance["minimum_monthly_usd"] == "7.99"
    assert all(entry.meter_key == "free_operations" for entry in profile.operation_map.values())


def test_wasabi_refuses_a_card_that_disagrees_with_the_table() -> None:
    changed = WASABI.replace(b">$7.99</p>", b">$8.49</p>", 1)
    assert changed != WASABI
    with pytest.raises(ValueError, match="disagree|different figures"):
        WasabiFetcher().build_profiles(changed, "c", "s")


def test_wasabi_refuses_a_page_that_starts_charging_egress() -> None:
    changed = WASABI.replace(b"No fees for egress or API requests", b"Low egress fees")
    with pytest.raises(ValueError, match="sentinel"):
        WasabiFetcher().build_profiles(changed, "c", "s")


def test_digitalocean_reads_standard_and_cold_storage() -> None:
    profiles = by_class(DigitalOceanSpacesFetcher(), DIGITALOCEAN)
    assert set(profiles) == {"standard", "cold"}
    standard = profiles["standard"]
    assert rates(standard) == {
        "subscription": Decimal("5.00"),
        "storage": Decimal("0.02"),
        "egress": Decimal("0.01"),
        "free_operations": Decimal("0"),
    }
    meters = profile_json_dict(standard)["meters"]
    assert meters["storage"]["free_tier_amount"] == "250"
    assert meters["egress"]["free_tier_amount"] == "1024"
    # The pricing page states no minimum object size for Standard Storage.
    assert standard.storage_rules == []
    cold = profiles["cold"]
    assert rates(cold) == {
        "storage": Decimal("0.007"),
        "retrieval": Decimal("0.01"),
        "egress": Decimal("0.01"),
        "free_operations": Decimal("0"),
    }
    rule = cold.storage_rules[0]
    assert rule.minimum_storage_duration_days == 30
    assert rule.minimum_billable_object_size_bytes == 131072
    assert rule.retrieval_rule == {"minimum_retrieval_object_size_bytes": 131072}


def test_digitalocean_cold_figures_come_only_from_the_cold_section() -> None:
    changed = DIGITALOCEAN.replace(b"**Storage:** $0.007 per GiB per month", b"**Storage:** see above")
    with pytest.raises(ValueError, match="cold storage"):
        DigitalOceanSpacesFetcher().build_profiles(changed, "c", "s")


def test_storj_reads_the_simplified_pricing_table() -> None:
    profiles = by_class(StorjFetcher(), STORJ)
    assert set(profiles) == {"standard", "advanced"}
    assert rates(profiles["standard"]) == {
        "storage": Decimal("0.007"),
        "egress": Decimal("0.007"),
        "free_operations": Decimal("0"),
    }
    assert rates(profiles["advanced"]) == {
        "storage": Decimal("0.01"),
        "egress": Decimal("0.007"),
        "free_operations": Decimal("0"),
    }
    for profile in profiles.values():
        assert profile.profile_id == f"storj/global/{profile.scope.storage_class}"
        rule = profile.storage_rules[0]
        assert rule.minimum_storage_duration_days == 30
        assert rule.minimum_billable_object_size_bytes == 50000
        assert profile.provenance["minimum_monthly_usd"] == "5"
        assert profile.meters["storage"].rounding_rule == "ceil_to_gb"
        assert "included_egress_multiple_of_storage" not in profile.meters["egress"].rules


def test_storj_refuses_the_overview_page_without_a_price_table() -> None:
    with pytest.raises(ValueError):
        StorjFetcher().build_profiles(
            b"<html><body><main><h1>Pricing Overview</h1><p>Simplified Pricing</p></main></body></html>",
            "c",
            "s",
        )
