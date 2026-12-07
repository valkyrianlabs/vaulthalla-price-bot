from __future__ import annotations

import re
from decimal import Decimal

from price_bot.normalizer.rating_profile import base_profile, meter, op_map, storage_rule
from price_bot.providers.base import ProviderFetcher, SourceDefinition
from price_bot.scrape.parse import (
    agreeing_decimal,
    find_table,
    flat_text,
    price_in,
    require_phrases,
)

PRICING_PAGE_URL = "https://wasabi.com/pricing"
PAYG = "Pay as You Go"

# The Pay as You Go price is stated on its plan card ("Starting at" / "$7.99" / "TB/month" are
# separate elements) and in the calculator blurb; every place that matches must agree with each
# other and with the comparison table below.
STORAGE_PATTERNS = [
    r"Pay as You Go(?:(?!Reserved Capacity|\$).){0,300}?Starting at\s*\$\s*([0-9.]+)\s*/?\s*TB\s*/\s*month",
    r"starting at \$\s*([0-9.]+)\s*per\s*TB\s*/\s*month",
]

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


def _int_in(cell: str, pattern: str, *, label: str) -> int:
    match = re.search(pattern, cell, flags=re.IGNORECASE)
    if not match:
        raise ValueError(f"Could not parse {label} from {cell!r}")
    return int(match.group(1))


class WasabiFetcher(ProviderFetcher):
    provider_key = "wasabi"
    display_name = "Wasabi"

    def sources(self) -> list[SourceDefinition]:
        return [SourceDefinition(kind="html", url=PRICING_PAGE_URL, fixture_name="wasabi.html")]

    def build_profiles(self, payload: bytes, catalog_version: str, source_snapshot_sha256: str):
        text = flat_text(payload)
        require_phrases(text, ["Wasabi", "No fees for egress or API requests"])
        table = find_table(payload, [PAYG], label="Wasabi")

        card_price = agreeing_decimal(STORAGE_PATTERNS, text, label="Wasabi Pay as You Go TB-month")
        table_price = price_in(table.cell("Price per TB", PAYG), label="Wasabi table price per TB")
        if card_price != table_price:
            raise ValueError(
                f"Wasabi plan card (${card_price}) and comparison table (${table_price}) disagree"
            )
        if price_in(table.cell("Egress & API fees", PAYG), label="Wasabi egress & API fees") != 0:
            raise ValueError("Wasabi comparison table no longer lists egress and API fees as $0")
        min_days = _int_in(
            table.cell("Minimum storage duration", PAYG), r"([0-9]+)\s*days", label="minimum duration"
        )
        min_tb = Decimal(
            _int_in(
                table.cell("Minimum monthly charge", PAYG),
                r"tied to\s*([0-9]+)\s*TB",
                label="minimum monthly storage",
            )
        )

        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="global",
            storage_class="pay-as-you-go",
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="medium-high",
            confidence_score="0.80",
            confidence_reasons=[
                "official pricing page: plan card and comparison table agree",
            ],
            confidence_unknowns=[
                "regional variations / contractual plans",
                "reserved capacity (RCS) pricing is quoted per contract and not modeled",
                "the free-egress fair-use policy in the pricing FAQ is not modeled",
            ],
            provenance={
                "source": "Wasabi pricing page",
                # "Minimum monthly charge: tied to 1 TB active storage per account", and Pay as You
                # Go bills nothing but storage, so the floor is that much storage at the TB rate.
                "minimum_billable_storage_tb": str(min_tb),
                "minimum_monthly_usd": str(card_price * min_tb),
            },
        )
        profile.meters = {
            "storage": meter(
                "storage",
                "storage_byte_hours",
                "byte_hour",
                str(card_price),
                "tb_month",
                billing_unit="tb_month",
            ),
            "egress": meter("egress", "egress_bytes", "byte", "0", "gb", billing_unit="gb"),
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
        }
        profile.operation_map = {key: op_map("free_operations") for key in OPERATIONS}
        profile.storage_rules = [storage_rule(min_days=min_days)]
        return [profile]
