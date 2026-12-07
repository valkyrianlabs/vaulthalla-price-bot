"""How a published profile says how fresh its rates are.

A provider's published profiles are always its latest successful live fetch. When later attempts
fail, those profiles stay published and say so:

* ``provenance.retrieved_at``: when the rates were fetched from the provider's source.
* ``provenance.latest_attempt``: the outcome of the most recent live fetch attempt,
  ``{"status": "succeeded", "attempted_at": ...}`` or
  ``{"status": "failed", "attempted_at": ..., "failing_since": ..., "error": ...}``, where
  ``failing_since`` is the first of the consecutive failed attempts.
* While failing, a sentence in ``confidence.unknowns`` (which Vaulthalla already copies into every
  estimate it makes from the profile).

``expires_at`` is set at publish time to ``generated_at + ARTIFACT_TTL``: a consumer holding a
profile past its ``expires_at`` knows the bot stopped publishing, not just that one source broke.
"""

from __future__ import annotations

from datetime import datetime, timedelta

from price_bot.normalizer.models import RatingProfile

# The bot publishes once a day (refresh + publish timer). 72 hours tolerates two missed or failed
# daily runs (a host reboot, a transient outage) before artifacts read as expired, and is still
# well inside a week, so a dead bot is noticed within three days.
ARTIFACT_TTL = timedelta(hours=72)


def expires_at(generated_at: str) -> str:
    generated = datetime.fromisoformat(generated_at.replace("Z", "+00:00"))
    return (generated + ARTIFACT_TTL).isoformat().replace("+00:00", "Z")


def stale_note(profile: RatingProfile, failing_since: str) -> str:
    return (
        f"{profile.provider.display_name} price source has failed to refresh since {failing_since}; "
        f"these rates are from the latest successful fetch at "
        f"{profile.provenance.get('retrieved_at') or 'an unknown time'} and current prices may differ"
    )


def apply_fetch_status(profile: RatingProfile, status: dict | None) -> None:
    """Record the provider's latest live fetch attempt on a profile built from an earlier success."""
    if status is None:
        return
    profile.provenance["latest_attempt"] = status
    if status["status"] == "failed":
        note = stale_note(profile, status["failing_since"])
        if note not in profile.confidence.unknowns:
            profile.confidence.unknowns.insert(0, note)
