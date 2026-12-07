from __future__ import annotations

from price_bot.normalizer.rating_profile import base_profile
from price_bot.providers.base import ManualProviderFetcher


class OtherFetcher(ManualProviderFetcher):
    """Any other S3-compatible provider: the operator supplies its pricing."""

    provider_key = "other"
    display_name = "Other S3-compatible"

    def build_manual_profiles(self, catalog_version: str):
        profile = base_profile(
            provider_id=self.provider_key,
            display_name=self.display_name,
            region="operator",
            storage_class="manual",
            catalog_version=catalog_version,
            source_snapshot_sha256=None,
            confidence_level="low",
            confidence_score="0.10",
            confidence_reasons=["manual profile required for unknown provider"],
            confidence_unknowns=["all provider-specific rates and billing rules"],
            provenance={"provider_type": "manual", "manual_required": True},
        )
        return [profile]
