from __future__ import annotations

from price_bot.normalizer.rating_profile import base_profile
from price_bot.providers.base import ManualProviderFetcher


class MinioFetcher(ManualProviderFetcher):
    """MinIO is software the operator runs on their own hardware: there is no per-GB price list.

    AIStor/enterprise subscriptions are support plans, not metered storage, so nothing is scraped
    and the profile carries no rates.
    """

    provider_key = "minio"
    display_name = "MinIO"
    documentation_url = "https://min.io/pricing"

    def build_manual_profiles(self, catalog_version: str):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="operator",
            storage_class="manual",
            catalog_version=catalog_version,
            source_snapshot_sha256=None,
            confidence_level="low",
            confidence_score="0.20",
            confidence_reasons=["self-hosted software: the operator supplies all costs"],
            confidence_unknowns=[
                "operator storage cost",
                "operator egress cost",
                "operator request cost",
                "support subscription allocation",
            ],
            provenance={"provider_type": "self_hosted", "manual_required": True},
        )
        return [profile]
