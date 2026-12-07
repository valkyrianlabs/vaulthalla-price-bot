from __future__ import annotations

from price_bot.normalizer.rating_profile import base_profile
from price_bot.providers.base import ManualProviderFetcher


class CephFetcher(ManualProviderFetcher):
    """Ceph Object Gateway is self-hosted infrastructure: there is no price list to read."""

    provider_key = "ceph"
    display_name = "Ceph Object Gateway"
    documentation_url = "https://docs.ceph.com/en/latest/radosgw/"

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
            confidence_reasons=["self-hosted infrastructure: the operator supplies all costs"],
            confidence_unknowns=["operator storage cost", "operator egress cost", "operator request cost"],
            provenance={"provider_type": "self_hosted", "manual_required": True},
        )
        return [profile]
