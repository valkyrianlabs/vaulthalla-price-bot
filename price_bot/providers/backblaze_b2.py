from __future__ import annotations

import re
from decimal import Decimal

from price_bot.normalizer.models import VersioningCapability
from price_bot.normalizer.rating_profile import base_profile, meter, op_map
from price_bot.providers.base import ProviderFetcher, SourceDefinition
from price_bot.scrape.parse import first_decimal, require_phrases, text_from_html

PRICING_PAGE_URL = "https://www.backblaze.com/cloud-storage/pricing"
TRANSACTION_PRICING_URL = "https://www.backblaze.com/cloud-storage/transaction-pricing"
FILE_VERSIONS_DOC_URL = "https://www.backblaze.com/docs/cloud-storage-file-versions"
LIFECYCLE_DOC_URL = "https://www.backblaze.com/docs/cloud-storage-lifecycle-rules"

CURATED = b"""<html><body><h1>Backblaze B2 Cloud Storage Pricing</h1>
<p>Pay-as-you-go storage is $6.95/TB/month. The first 10GB storage is free.</p>
<p>Class A, B, and C transactions are free. Class D transactions are $0.004 per 10,000 after the first 2,500 per day.</p>
<p>Egress is free up to 3x average monthly storage, then $0.01/GB.</p>
<p>B2 Overdrive is $15/TB/month with unlimited egress.</p>
<p>No minimum file size or duration.</p>
</body></html>"""

# Each price is matched against the page text with whitespace collapsed. The live page splits a
# price across elements ("$<span>6.95</span>/TB/30-days"), so every pattern allows whitespace
# between the currency sign, the number and the unit. Patterns are tried in order; the first
# match wins. The curated payload's phrasing stays last so it keeps parsing.
# A plan card is matched from its own heading: no other "Backblaze B2" heading and no other price
# may sit between the heading and its "Starts at" figure.
_CARD = r"(?:(?!Backblaze B2\b|\$).){0,400}?Starts at\s*\$\s*([0-9.]+)\s*/\s*TB"
STORAGE_PATTERNS = [
    r"at a rate of \$\s*([0-9.]+)\s*/\s*TB",
    r"Backblaze B2\s+(?!Overdrive)" + _CARD,
    r"storage is \$\s*([0-9.]+)\s*/?\s*TB\s*/\s*month",
]
CLASS_D_PATTERNS = [r"Class D.{0,80}?\$\s*([0-9.]+)\s+per\s+10,000"]
EGRESS_OVERAGE_PATTERNS = [
    r"overage is billed at \$\s*([0-9.]+)\s*(?:/|per)\s*GB",
    r"(?:beyond|above)\s+[0-9]+\s*[x×].{0,40}?\$\s*([0-9.]+)\s*/\s*GB",
    r"then \$\s*([0-9.]+)\s*/\s*GB",
]
FREE_EGRESS_MULTIPLE_PATTERNS = [
    r"free\s+(?:egress\s+)?up to\s+([0-9]+)\s*[x×]",
    r"Free\s+([0-9]+)\s*[x×]\s+monthly egress",
]
OVERDRIVE_PATTERNS = [
    r"Overdrive[^$]{0,300}?pricing starts at \$\s*([0-9.]+)\s*per\s*TB",
    r"Backblaze B2 Overdrive\b" + _CARD,
    r"Overdrive is \$\s*([0-9.]+)\s*/?\s*TB\s*/\s*month",
]

# Every S3 call Vaulthalla makes is Class A, B or C, and those are free for pay-as-you-go
# accounts. Class D is outbound event notifications only (transaction pricing page), which
# Vaulthalla never sends, so no operation maps to the class_d meter.
FREE_OPERATIONS = [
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
    "ListObjectVersions",
    "GetObjectVersion",
    "HeadObjectVersion",
    "CopyObjectVersion",
    "DeleteObjectVersion",
    "GetBucketVersioning",
    "PutBucketVersioning",
]


def b2_versioning() -> VersioningCapability:
    # Verified 2026-12-07: every B2 bucket keeps every file version (the file versions doc), a
    # replaced or deleted file becomes a hidden version, lifecycle rules
    # (daysFromHidingToDeleting) delete hidden versions after N days, storage is billed per
    # byte-hour of data stored with no minimum size or duration (pricing page), and all S3
    # calls on versions are free Class A/B/C transactions (transaction pricing page).
    return VersioningCapability(
        supported=True,
        status="supported",
        noncurrent_storage_billing="storage_class_rate",
        delete_marker_billing=None,
        noncurrent_expiration_lifecycle=True,
        lifecycle_expiration_request_charge=False,
        minimum_storage_duration_days=0,
        minimum_billable_object_size_bytes=0,
        irreversible_enable=True,
        documentation_urls=[
            FILE_VERSIONS_DOC_URL,
            LIFECYCLE_DOC_URL,
            PRICING_PAGE_URL,
            TRANSACTION_PRICING_URL,
        ],
        notes=[
            "Every B2 bucket keeps all file versions; versioning cannot be turned off.",
            "Old (hidden) versions are stored data and bill at the bucket's storage rate per "
            "byte-hour; there is no minimum file size or storage duration.",
            "Lifecycle rules (daysFromHidingToDeleting) delete old versions after a number of "
            "days; lifecycle deletion is not billed as a transaction.",
            "Hide markers (B2's delete markers) carry no file content; the pricing page does not "
            "describe billing them separately.",
        ],
    )


def _flat_text(payload: bytes) -> str:
    text = text_from_html(payload) if b"<html" in payload.lower() else payload.decode()
    return re.sub(r"\s+", " ", text)


class BackblazeB2Fetcher(ProviderFetcher):
    provider_key = "backblaze-b2"
    display_name = "Backblaze B2"

    def sources(self) -> list[SourceDefinition]:
        return [
            SourceDefinition(
                kind="html",
                url=PRICING_PAGE_URL,
                fixture_name="backblaze_b2.html",
            )
        ]

    def curated_payload(self) -> bytes:
        return CURATED

    def build_profiles(self, payload: bytes, catalog_version: str, source_snapshot_sha256: str):
        text = _flat_text(payload)
        require_phrases(text, ["Backblaze B2", "first 10GB", "Class D", "2,500", "Overdrive"])
        storage_tb = first_decimal(STORAGE_PATTERNS, text, label="B2 storage")
        class_d = first_decimal(CLASS_D_PATTERNS, text, label="B2 Class D")
        egress = first_decimal(EGRESS_OVERAGE_PATTERNS, text, label="B2 egress overage")
        free_egress_multiple = first_decimal(
            FREE_EGRESS_MULTIPLE_PATTERNS, text, label="B2 free egress multiple"
        )
        overdrive_tb = first_decimal(OVERDRIVE_PATTERNS, text, label="B2 Overdrive")
        return [
            self._profile(
                "standard",
                catalog_version,
                source_snapshot_sha256,
                storage_tb / Decimal("1000"),
                class_d,
                egress,
                free_egress_multiple,
                overdrive=False,
            ),
            self._profile(
                "overdrive",
                catalog_version,
                source_snapshot_sha256,
                overdrive_tb / Decimal("1000"),
                class_d,
                Decimal("0"),
                free_egress_multiple,
                overdrive=True,
            ),
        ]

    def _profile(
        self,
        storage_class: str,
        catalog_version: str,
        source_snapshot_sha256: str,
        storage_gb_rate: Decimal,
        class_d_rate: Decimal,
        egress_rate: Decimal,
        free_egress_multiple: Decimal,
        *,
        overdrive: bool,
    ):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="global",
            storage_class=storage_class,
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="medium-high",
            confidence_score="0.80",
            confidence_reasons=["official pricing page parser sentinels passed"],
            provenance={
                "source": "Backblaze B2 pricing page",
                "no_minimum_file_size_or_duration": True,
            },
            versioning=b2_versioning(),
        )
        profile.meters = {
            "storage": meter(
                "storage",
                "storage_byte_hours",
                "byte_hour",
                str(storage_gb_rate),
                "gb_month",
                billing_unit="gb_month",
                free_tier_amount=None if overdrive else "10",
                free_tier_unit=None if overdrive else "gb_month",
                free_tier_scope="none" if overdrive else "account_month",
            ),
            "egress": meter(
                "egress",
                "egress_bytes",
                "byte",
                str(egress_rate),
                "gb",
                billing_unit="gb",
                rules={}
                if overdrive
                else {"included_egress_multiple_of_storage": str(free_egress_multiple)},
            ),
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
            "class_d": meter(
                "class_d",
                "request",
                "operation",
                str(class_d_rate),
                "request_10000",
                billing_unit="request_10000",
                free_tier_amount="2500",
                free_tier_unit="operation",
                free_tier_scope="account_day",
            ),
        }
        profile.operation_map = {key: op_map("free_operations") for key in FREE_OPERATIONS}
        return profile
