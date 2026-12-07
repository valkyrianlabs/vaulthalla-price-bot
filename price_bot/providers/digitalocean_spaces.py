from __future__ import annotations

from decimal import Decimal

from price_bot.normalizer.rating_profile import base_profile, meter, op_map, storage_rule
from price_bot.providers.base import ProviderFetcher, SourceDefinition
from price_bot.scrape.parse import decimal_after, flat_text, require_phrases

PRICING_DOC_URL = "https://docs.digitalocean.com/products/spaces/details/pricing/index.html.md"

# Patterns run on the page text with whitespace collapsed. Markdown emphasis ("**Storage:**")
# or HTML elements may sit between a label and its figure, hence the [*:\s]* gaps.
BASE_FEE = r"Standard Storage subscription is\s*\$\s*([0-9.]+)\s*per month"
INCLUDED_STORAGE = r"subscription includes\s*([0-9,]+)\s*GiB of storage"
STORAGE = r"Additional storage beyond this allotment costs\s*\$\s*([0-9.]+)\s*per GiB per month"
INCLUDED_EGRESS = r"subscriptions include\s*([0-9,]+)\s*GiB of outbound data transfer"
EGRESS = r"Additional outbound transfer is\s*\$\s*([0-9.]+)\s*per GiB"
COLD_STORAGE = r"Storage[*:\s]*\$\s*([0-9.]+)\s*per GiB per month"
COLD_RETRIEVAL = r"Retrieval[*:\s]*\$\s*([0-9.]+)\s*per GiB retrieved"
COLD_MIN_DAYS = r"([0-9]+)-day minimum retention"
COLD_MIN_OBJECT_KIB = r"smaller than\s*([0-9]+)\s*KiB are billed as"
COLD_MIN_READ_KIB = r"([0-9]+)\s*KiB minimum retrieval charge"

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


def _number(value: Decimal) -> str:
    return str(int(value)) if value == value.to_integral_value() else str(value)


class DigitalOceanSpacesFetcher(ProviderFetcher):
    provider_key = "digitalocean-spaces"
    display_name = "DigitalOcean Spaces"

    def sources(self) -> list[SourceDefinition]:
        return [
            SourceDefinition(
                kind="markdown",
                url=PRICING_DOC_URL,
                fixture_name="digitalocean_spaces.md",
            )
        ]

    def build_profiles(self, payload: bytes, catalog_version: str, source_snapshot_sha256: str):
        text = flat_text(payload)
        require_phrases(text, ["Spaces", "Spaces Cold Storage", "Inbound bandwidth"])
        # Cold Storage figures are read only from their own section, so the Standard storage
        # sentence can never be taken for them.
        cold_at = text.lower().rfind("spaces cold storage is")
        if cold_at < 0:
            raise ValueError("DigitalOcean Spaces Cold Storage section not found")
        standard_text, cold_text = text[:cold_at], text[cold_at:]

        base_fee = decimal_after(BASE_FEE, standard_text, label="DO subscription")
        included_storage = decimal_after(INCLUDED_STORAGE, standard_text, label="DO included storage")
        storage = decimal_after(STORAGE, standard_text, label="DO storage")
        included_egress = decimal_after(INCLUDED_EGRESS, standard_text, label="DO included transfer")
        egress = decimal_after(EGRESS, standard_text, label="DO egress")
        cold_storage = decimal_after(COLD_STORAGE, cold_text, label="DO cold storage")
        retrieval = decimal_after(COLD_RETRIEVAL, cold_text, label="DO cold retrieval")
        cold_min_days = int(decimal_after(COLD_MIN_DAYS, cold_text, label="DO cold minimum days"))
        cold_min_object = int(decimal_after(COLD_MIN_OBJECT_KIB, cold_text, label="DO cold min object")) * 1024
        cold_min_read = int(decimal_after(COLD_MIN_READ_KIB, cold_text, label="DO cold min read")) * 1024
        return [
            self._standard(
                catalog_version,
                source_snapshot_sha256,
                base_fee=base_fee,
                storage=storage,
                egress=egress,
                included_storage=included_storage,
                included_egress=included_egress,
            ),
            self._cold(
                catalog_version,
                source_snapshot_sha256,
                storage=cold_storage,
                retrieval=retrieval,
                egress=egress,
                min_days=cold_min_days,
                min_object_bytes=cold_min_object,
                min_read_bytes=cold_min_read,
            ),
        ]

    def _standard(
        self,
        catalog_version: str,
        source_snapshot_sha256: str,
        *,
        base_fee: Decimal,
        storage: Decimal,
        egress: Decimal,
        included_storage: Decimal,
        included_egress: Decimal,
    ):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="global",
            storage_class="standard",
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="high",
            confidence_score="0.90",
            confidence_reasons=["official pricing docs (Markdown) parser sentinels passed"],
            provenance={"source": "DigitalOcean Spaces pricing docs"},
        )
        profile.meters = {
            "subscription": meter(
                "subscription", "fixed_monthly", "month", str(base_fee), "month", billing_unit="month"
            ),
            "storage": meter(
                "storage",
                "storage_byte_hours",
                "byte_hour",
                str(storage),
                "gib_month",
                billing_unit="gib_month",
                free_tier_amount=_number(included_storage),
                free_tier_unit="gib_month",
                free_tier_scope="account_month",
            ),
            "egress": meter(
                "egress",
                "egress_bytes",
                "byte",
                str(egress),
                "gib",
                billing_unit="gib",
                free_tier_amount=_number(included_egress),
                free_tier_unit="gib",
                free_tier_scope="account_month",
            ),
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
        }
        profile.operation_map = {key: op_map("free_operations") for key in OPERATIONS}
        return profile

    def _cold(
        self,
        catalog_version: str,
        source_snapshot_sha256: str,
        *,
        storage: Decimal,
        retrieval: Decimal,
        egress: Decimal,
        min_days: int,
        min_object_bytes: int,
        min_read_bytes: int,
    ):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="global",
            storage_class="cold",
            catalog_version=catalog_version,
            source_snapshot_sha256=source_snapshot_sha256,
            confidence_level="high",
            confidence_score="0.85",
            confidence_reasons=["official pricing docs (Markdown) parser sentinels passed"],
            confidence_unknowns=[
                "retrieval up to the month's average daily Cold Storage usage is free; not modeled",
                "the first 250 GiB-days of early deletion each month are free; not modeled",
                "whether Cold Storage egress draws on the subscription's shared transfer allowance",
            ],
            provenance={"source": "DigitalOcean Spaces pricing docs (Spaces Cold Storage)"},
        )
        retrieval_rule = {"minimum_retrieval_object_size_bytes": min_read_bytes}
        profile.meters = {
            "storage": meter(
                "storage",
                "storage_byte_hours",
                "byte_hour",
                str(storage),
                "gib_month",
                billing_unit="gib_month",
            ),
            "retrieval": meter(
                "retrieval",
                "retrieval_bytes",
                "byte",
                str(retrieval),
                "gib",
                billing_unit="gib",
                rules=retrieval_rule,
            ),
            # "Bandwidth pricing applies to both Spaces Standard Storage and Spaces Cold Storage."
            "egress": meter("egress", "egress_bytes", "byte", str(egress), "gib", billing_unit="gib"),
            "free_operations": meter("free_operations", "request", "operation", "0", "operation"),
        }
        profile.operation_map = {key: op_map("free_operations") for key in OPERATIONS}
        profile.storage_rules = [
            storage_rule(
                min_days=min_days,
                min_object_bytes=min_object_bytes,
                retrieval_rule=retrieval_rule,
            )
        ]
        return profile
