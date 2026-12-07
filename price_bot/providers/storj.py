from __future__ import annotations

import re
from decimal import Decimal

from price_bot.normalizer.rating_profile import base_profile, meter, op_map, storage_rule
from price_bot.providers.base import ProviderFetcher, SourceDefinition
from price_bot.scrape.parse import decimal_after, find_table, flat_text, require_phrases

# Storj's Simplified pricing (in effect since 2026-07-01) replaced the Tiered (Global
# Collaboration, Regional Workflows, Active Archive) and Legacy plans for every account without a
# custom contract; the overview page at /dcs/pricing only links to the per-plan pages.
PRICING_PAGE_URL = "https://storj.dev/dcs/pricing/simplified"
TIERS = ("Standard", "Advanced")

OPERATIONS = [
    "ListObjectsV2",
    "HeadObject",
    "GetObject",
    "PutObject",
    "CopyObject",
    "CreateMultipartUpload",
    "UploadPart",
    "UploadPartCopy",
    "CompleteMultipartUpload",
    "AbortMultipartUpload",
    "DeleteObject",
    "LifecycleTransition",
    "RestoreObject",
]


def _match(pattern: str, cell: str, *, label: str) -> Decimal:
    match = re.search(pattern, cell, flags=re.IGNORECASE)
    if not match:
        raise ValueError(f"Could not parse {label} from {cell!r}")
    return Decimal(match.group(1).replace(",", ""))


class StorjFetcher(ProviderFetcher):
    provider_key = "storj"
    display_name = "Storj"

    def sources(self) -> list[SourceDefinition]:
        return [SourceDefinition(kind="html", url=PRICING_PAGE_URL, fixture_name="storj.html")]

    def build_profiles(self, payload: bytes, catalog_version: str, source_snapshot_sha256: str):
        text = flat_text(payload)
        # Units are decimal ("1 TB = 1,000 GB") and usage is rounded up to whole GB per tier.
        require_phrases(text, ["Simplified", "1 TB = 1,000 GB", "rounded up to the nearest whole GB"])
        minimum_monthly = decimal_after(
            r"\$\s*([0-9.]+)\s*minimum monthly fee", text, label="Storj minimum monthly fee"
        )
        table = find_table(payload, list(TIERS), label="Storj")
        profiles = []
        for tier in TIERS:
            label = f"Storj {tier}"
            storage_tb = _match(
                r"\$\s*([0-9.]+)\s*/\s*TB\s*/\s*month",
                table.cell("Storage cost", tier),
                label=f"{label} storage",
            )
            egress_tb = _match(
                r"\$\s*([0-9.]+)\s*/\s*TB\b", table.cell("Egress cost", tier), label=f"{label} egress"
            )
            min_days = int(
                _match(r"([0-9]+)\s*days", table.cell("Minimum storage duration", tier), label=f"{label} duration")
            )
            min_object_kb = _match(
                r"([0-9]+)\s*kB", table.cell("Minimum object size", tier), label=f"{label} minimum object"
            )
            profiles.append(
                self._profile(
                    tier.lower(),
                    catalog_version,
                    source_snapshot_sha256,
                    storage_gb_rate=storage_tb / Decimal("1000"),
                    egress_gb_rate=egress_tb / Decimal("1000"),
                    min_days=min_days,
                    min_object_bytes=int(min_object_kb * 1000),
                    minimum_monthly=minimum_monthly,
                )
            )
        return profiles

    def _profile(
        self,
        storage_class: str,
        catalog_version: str,
        source_snapshot_sha256: str,
        *,
        storage_gb_rate: Decimal,
        egress_gb_rate: Decimal,
        min_days: int,
        min_object_bytes: int,
        minimum_monthly: Decimal,
    ):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="global",
            storage_class=storage_class,
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="high",
            confidence_score="0.88",
            confidence_reasons=["official Simplified pricing page table parsed"],
            provenance={
                "source": "Storj Simplified pricing docs",
                "minimum_monthly_usd": str(minimum_monthly),
            },
        )
        profile.meters = {
            "storage": meter(
                "storage",
                "storage_byte_hours",
                "byte_hour",
                str(storage_gb_rate),
                "gb_month",
                billing_unit="gb_month",
                rounding_rule="ceil_to_gb",
            ),
            "egress": meter(
                "egress",
                "egress_bytes",
                "byte",
                str(egress_gb_rate),
                "gb",
                billing_unit="gb",
                rounding_rule="ceil_to_gb",
            ),
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
        }
        profile.operation_map = {key: op_map("free_operations") for key in OPERATIONS}
        profile.storage_rules = [storage_rule(min_days=min_days, min_object_bytes=min_object_bytes)]
        return profile
