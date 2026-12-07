from __future__ import annotations

from collections.abc import Callable
from typing import Any

from price_bot.normalizer.models import RatingProfile, VersioningCapability
from price_bot.normalizer.rating_profile import (
    base_profile,
    meter,
    op_map,
    stable_json_bytes,
    storage_rule,
    tier,
    utc_now_iso,
)
from price_bot.providers import aws_offer
from price_bot.providers.aws_offer import (
    DEFAULT_REGIONS,
    DOCUMENTED_MINIMUMS,
    STORAGE_CLASS_DOC_URL,
    RateBand,
    RegionPrices,
)
from price_bot.providers.base import FetchResult, ProviderFetcher, SourceDefinition
from price_bot.scrape.http import PriceBotHttpClient

PRICING_PAGE_URL = "https://aws.amazon.com/s3/pricing/"

VERSIONING_DOC_URLS = [
    "https://docs.aws.amazon.com/AmazonS3/latest/userguide/Versioning.html",
    "https://docs.aws.amazon.com/AmazonS3/latest/userguide/DeleteMarker.html",
    "https://docs.aws.amazon.com/AmazonS3/latest/userguide/lifecycle-expire-general-considerations.html",
    STORAGE_CLASS_DOC_URL,
    PRICING_PAGE_URL,
]

VERSIONING_NOTES = [
    "Noncurrent versions are billed at the storage rate of their storage class.",
    "Each version is a full copy of the object, not a diff: three stored versions bill as three objects.",
    "Delete markers are billed as storage equal to the UTF-8 byte length of their key name.",
    "DELETE requests are free, including deletes of a specific version.",
    "Lifecycle expiration (including NoncurrentVersionExpiration) is not charged as a request, "
    "and expired objects stop accruing storage.",
    "Once enabled, versioning can only be suspended, never disabled; existing versions keep "
    "billing while suspended.",
    "LIST requests (including ListObjectVersions) are billed at the S3 Standard "
    "PUT/COPY/POST/LIST rate regardless of storage class.",
]

# Additive operation keys only: daemons that predate versioning support never send these, so
# they cannot change existing estimates.
VERSIONING_OPERATIONS = {
    "ListObjectVersions": "request_write",
    "GetObjectVersion": "request_read",
    "HeadObjectVersion": "request_read",
    "CopyObjectVersion": "request_write",
    "PutBucketVersioning": "request_write",
    "GetBucketVersioning": "request_read",
    "DeleteObjectVersion": "free_operations",
}


def aws_versioning(storage_class: str) -> VersioningCapability:
    minimums = DOCUMENTED_MINIMUMS[storage_class]
    notes = list(VERSIONING_NOTES)
    if minimums["minimum_storage_duration_days"]:
        notes.append(
            "Noncurrent versions in this class are subject to the "
            f"{minimums['minimum_storage_duration_days']}-day minimum storage duration and the "
            f"{minimums['minimum_billable_object_size_bytes']}-byte minimum billable object "
            "size; expiring or deleting a version early bills the remaining days."
        )
        notes.append(
            "This profile maps ListObjectVersions and ListObjectsV2 to this class's "
            "PUT/COPY/POST/LIST rate, which over-estimates LIST cost (AWS bills LIST at the "
            "S3 Standard rate)."
        )
    return VersioningCapability(
        supported=True,
        status="supported",
        noncurrent_storage_billing="storage_class_rate",
        delete_marker_billing="key_name_bytes",
        noncurrent_expiration_lifecycle=True,
        lifecycle_expiration_request_charge=False,
        minimum_storage_duration_days=minimums["minimum_storage_duration_days"],
        minimum_billable_object_size_bytes=minimums["minimum_billable_object_size_bytes"],
        irreversible_enable=True,
        documentation_urls=list(VERSIONING_DOC_URLS),
        notes=notes,
    )


class AwsS3Fetcher(ProviderFetcher):
    provider_key = "aws-s3"
    display_name = "AWS S3"

    def __init__(
        self,
        *,
        regions: tuple[str, ...] = DEFAULT_REGIONS,
        client_factory: Callable[[], Any] = PriceBotHttpClient,
    ) -> None:
        self.regions = regions
        self.client_factory = client_factory

    def sources(self) -> list[SourceDefinition]:
        return [
            SourceDefinition(
                kind="api",
                url=aws_offer.OFFER_URL_TEMPLATE.format(offer_code="AmazonS3", region="{region}"),
                fixture_name="aws_s3.json",
            )
        ]

    def fetch_live(self) -> FetchResult:
        # No fallback: a download or extraction failure fails this provider's refresh, and the
        # latest successful extraction stays published, marked as such.
        source = self.sources()[0]
        payload = stable_json_bytes(self.fetch_live_bundle())
        return FetchResult(
            source=source,
            payload=payload,
            content_type="application/json",
            mode="live",
            metadata={
                "mode": "live",
                "url": source.url,
                "regions": list(self.regions),
                "offers": list(aws_offer.OFFER_CODES),
            },
            http_status=200,
        )

    def fetch_live_bundle(self) -> dict[str, Any]:
        client = self.client_factory()
        try:
            return aws_offer.build_extract_bundle(
                self.regions,
                lambda code, region: aws_offer.download_offer_json(
                    client, aws_offer.offer_url(code, region)
                ),
                retrieved_at=utc_now_iso(),
            )
        finally:
            client.close()

    def build_profiles(self, payload: bytes, catalog_version: str, source_snapshot_sha256: str):
        regions = aws_offer.parse_payload(payload)
        return [
            self._profile(region_prices, storage_class, catalog_version, source_snapshot_sha256)
            for region_prices in regions
            for storage_class in sorted(region_prices.classes)
        ]

    def _profile(
        self,
        region_prices: RegionPrices,
        storage_class: str,
        catalog_version: str,
        source_snapshot_sha256: str,
    ) -> RatingProfile:
        prices = region_prices.classes[storage_class]
        minimums = DOCUMENTED_MINIMUMS[storage_class]
        provenance: dict[str, Any] = {
            "source": "AWS Price List Bulk API per-region offer files (AmazonS3 + AWSDataTransfer)",
            "pricing_page": PRICING_PAGE_URL,
            "offers": region_prices.offers,
            "documented_constants": {**minimums, "documentation_url": STORAGE_CLASS_DOC_URL},
            "notes": [
                "Request rates are converted from the Price List's per-request USD to per-1,000.",
                "Storage and egress carry the Price List volume tiers; estimators use the first tier.",
                "The AWS 100 GB/month account-wide data transfer free tier is not modeled.",
            ],
        }
        if region_prices.skus:
            provenance["skus"] = {
                **region_prices.skus.get(storage_class, {}),
                **region_prices.skus.get("shared", {}),
            }
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region=region_prices.region,
            storage_class=storage_class,
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="high",
            confidence_score="0.93",
            confidence_reasons=[
                "prices extracted from official AWS Price List Bulk API offer files",
                "minimum storage duration and object size are documented constants",
            ],
            provenance=provenance,
            versioning=aws_versioning(storage_class),
        )
        storage_meter = meter(
            "storage",
            "storage_byte_hours",
            "byte_hour",
            prices.storage_gb_month[0].rate,
            "gb_month",
            billing_unit="gb_month",
        )
        storage_meter.tiers = _tiers(prices.storage_gb_month, "gb_month")
        egress_meter = meter(
            "egress", "egress_bytes", "byte", region_prices.egress_gb[0].rate, "gb", billing_unit="gb"
        )
        egress_meter.tiers = _tiers(region_prices.egress_gb, "gb")
        profile.meters = {
            "storage": storage_meter,
            "request_write": meter(
                "request_write",
                "request",
                "operation",
                prices.request_tier1_per_1000,
                "request_1000",
                billing_unit="request_1000",
            ),
            "request_read": meter(
                "request_read",
                "request",
                "operation",
                prices.request_tier2_per_1000,
                "request_1000",
                billing_unit="request_1000",
            ),
            "egress": egress_meter,
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
        }
        if prices.retrieval_gb is not None:
            profile.meters["retrieval"] = meter(
                "retrieval", "retrieval_bytes", "byte", prices.retrieval_gb, "gb", billing_unit="gb"
            )
        profile.operation_map = {
            "ListObjectsV2": op_map("request_write"),
            "HeadObject": op_map("request_read"),
            "GetObject": op_map("request_read"),
            "PutObject": op_map("request_write"),
            "CopyObject": op_map("request_write"),
            "CreateMultipartUpload": op_map("request_write"),
            "UploadPart": op_map("request_write"),
            "UploadPartCopy": op_map("request_write"),
            "CompleteMultipartUpload": op_map("request_write"),
            "AbortMultipartUpload": op_map("free_operations"),
            "DeleteObject": op_map("free_operations"),
            # This class's Tier1 rate is AWS's lifecycle transition rate *into* the class
            # (transitions into S3 Standard do not exist), so the mapping is left as is.
            "LifecycleTransition": op_map("request_write"),
            "RestoreObject": op_map("request_write"),
            **{op: op_map(meter_key) for op, meter_key in VERSIONING_OPERATIONS.items()},
        }
        if minimums["minimum_storage_duration_days"] or minimums["minimum_billable_object_size_bytes"]:
            profile.storage_rules = [
                storage_rule(
                    min_days=minimums["minimum_storage_duration_days"] or None,
                    min_object_bytes=minimums["minimum_billable_object_size_bytes"] or None,
                )
            ]
        return profile


def _tiers(bands: list[RateBand], rate_unit: str):
    return [tier(band.rate, rate_unit, start=band.start, end=band.end) for band in bands]
