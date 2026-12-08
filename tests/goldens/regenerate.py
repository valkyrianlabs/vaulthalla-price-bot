"""Regenerate the C++ port's golden files from the Python reference (vaulthalla-server#547, P0).

Run from the repository root with the reference installed (``pip install -e ".[dev]"``)::

    .venv/bin/python tests/goldens/regenerate.py           # rewrite the files under tests/goldens/
    .venv/bin/python tests/goldens/regenerate.py --check   # compare only; exit 1 on any difference

No network: providers are fetched through the real fetch code from the committed real-page fixtures
(``tests/support.py``'s fake web), and every clock the reference reads is fixed, so the output is
byte for byte reproducible. Three daily refreshes run, then one publish through the real publisher
(``publish_catalog``):

* refresh 1, 2026-12-07T12:00:00Z: every provider succeeds;
* refresh 2, 2026-12-08T12:00:00Z: Cloudflare R2's page comes back without its prices;
* refresh 3, 2026-12-09T12:00:00Z: R2 fails again, everything else succeeds;
* publish, 2026-12-09T12:30:00Z.

AWS goes through the real offer download and trimming (``AwsS3Fetcher.fetch_live_bundle``,
``build_extract_bundle``, ``download_offer_json``), with a fake client serving each region's offer
from the committed snapshot fixture at its offer URL (``tests/support.py``'s fake web returns the
fixture bundle instead, which would skip the trimming the C++ port reproduces).

So R2 publishes its 2026-12-07 rates marked ``latest_attempt.status: failed`` with
``failing_since`` 2026-12-08, every other provider its 2026-12-09 rates, and the manual providers
their rate-less profiles.

The refresh history is kept in memory rather than in the reference's database: the store's SQLite
backend hands every ``Numeric`` back at scale 10 (``0.0069500000``, ``0E-10``), which the production
store (PostgreSQL ``numeric``) does not. One profile that did go through a scratch SQLite store is
kept as well (``sqlite/``): Python output too, and it exercises the exponent forms of decimals.

``decimal-vectors.json`` records what Python's ``decimal`` gives for the operations the reference
normalizer uses, so the C++ decimal is checked against Python rather than against itself.
``json-escapes.json`` is the publisher's serializer (``stable_json_bytes``) applied to every character
class it treats differently, sorted keys and integer limits.

``parsers/`` (P1) holds what each parser makes of its real-source fixture, for the C++ parsers to
match byte for byte: ``inputs.json`` (the clock reading, catalog version and per-fixture snapshot
hash every parse gets), ``<provider>.profiles.json`` (``build_profiles`` through ``stable_json_bytes``;
AWS S3 from its offer-extract snapshot fixture; the manual providers' ``manual_profiles``),
``<provider>.text.json`` (page providers only: what the parse utilities read from the page:
``flat_text``, and for HTML the unflattened ``text_from_html`` and ``html_tables``), and ``cases.json``
(fixture variants and broken sources, each with the profiles or the ``"<Type>: <message>"`` the
reference produces for it; AWS cases may compose a snapshot from the raw offer fixtures under
``tests/fixtures/aws_offers/``), and ``utility-vectors.json`` (the parse utilities and the Python str
and ``re`` behaviour they rely on, over small edge-case inputs).

``artifacts/`` (P2) is the whole published directory, signatures included, signed with the fixed
TEST key under ``keys/`` (``TEST-ONLY-ed25519.key``: derived from a public seed, trusted by
nothing). Ed25519 is deterministic, so the C++ publisher must reproduce every byte, signatures
too. Two deliberate differences from the reference's publisher, both things the server never
reads: no ``catalog/full.json.zst`` (and no ``full_catalog`` in the manifest) and no ``schemas/``
(and no ``schemas`` in the manifest). The reference's own code writes the files; this script only
leaves those two keys out of the manifest it dumps, hashes and signs. ``public-key.pem`` is the
public key, as ``mirror-artifacts --include-public-key`` copies it. ``catalog.bundle.json`` is the
catalog bundle the C++ publisher adds (``bundle_from``): every other published file but the public key,
its exact bytes as a JSON string under its relative path, written with the stable JSON writer; the
reference has no bundle, so this script builds it from the files the reference wrote. ``signing-vectors.json`` holds
Ed25519 signatures of small messages with the same key; ``aws-trim.json`` is ``trim_offer`` over the
raw offer fixtures.
"""

from __future__ import annotations

import argparse
import copy
import dataclasses
import hashlib
import json
import re
import shutil
import sys
import tempfile
import warnings
from decimal import Decimal
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
GOLDENS = Path(__file__).resolve().parent
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(REPO / "tests"))

import orjson  # noqa: E402
import pytest  # noqa: E402

import price_bot.normalizer.rating_profile as rating_profile  # noqa: E402
import price_bot.providers.aws_offer as aws_offer  # noqa: E402
import price_bot.providers.aws_s3 as aws_s3  # noqa: E402
import price_bot.publish.artifacts as artifacts  # noqa: E402
from price_bot.config import Settings  # noqa: E402
from price_bot.db.models import Base  # noqa: E402
from price_bot.db.store import Store  # noqa: E402
from price_bot.providers import all_fetchers  # noqa: E402
from price_bot.publish.artifacts import publish_catalog  # noqa: E402
from price_bot.publish.freshness import apply_fetch_status  # noqa: E402
from price_bot.publish.signing import sign_bytes  # noqa: E402
from price_bot.scrape import parse as scrape  # noqa: E402

from support import FakeWeb  # noqa: E402

REFRESHES = [
    # (fetch time, catalog version, providers whose source is broken)
    ("2026-12-07T12:00:00Z", "20261207T120000Z", set()),
    ("2026-12-08T12:00:00Z", "20261208T120000Z", {"cloudflare-r2"}),
    ("2026-12-09T12:00:00Z", "20261209T120000Z", {"cloudflare-r2"}),
]
PUBLISHED_AT = "2026-12-09T12:30:00Z"

# The fixed TEST signing key (public seed; see the module docstring).
TEST_KEY = GOLDENS / "keys" / "TEST-ONLY-ed25519.key"
TEST_PUBLIC_KEY = GOLDENS / "keys" / "TEST-ONLY-ed25519.pub"
# What the C++ publisher does not write (see the module docstring).
NOT_PUBLISHED = ("catalog", "schemas")
ORIGINAL_FETCH_LIVE_BUNDLE = aws_s3.AwsS3Fetcher.fetch_live_bundle
SQLITE_ARTIFACTS = ["profiles/backblaze-b2/global/standard.json"]
# The catalog bundle (include/pricebot/publish.hpp): what it carries and what it leaves out.
BUNDLE_FILE = "catalog.bundle.json"
NOT_BUNDLED = (BUNDLE_FILE, "public-key.pem")

# The page parsers (P1): every input build_profiles sees besides the page, fixed.
PARSE_CLOCK = "2026-12-07T12:00:00Z"
PARSE_CATALOG_VERSION = "20261207T120000Z"
PAGE_PROVIDERS = ["backblaze-b2", "cloudflare-r2", "wasabi", "digitalocean-spaces", "storj"]
AWS_PROVIDER = "aws-s3"
MANUAL_PROVIDERS = ["minio", "ceph", "other"]
FIXTURE_DIR = REPO / "tests" / "fixtures" / "providers"
OFFER_DIR = REPO / "tests" / "fixtures" / "aws_offers"
BROKEN_PAGE = "<html><body><h1>Pricing</h1><p>Down for maintenance.</p></body></html>"

# Variants of the fixtures and broken pages: (name, provider, fixture or None, replacements, payload).
# A replacement is (old, new, count) on the fixture's bytes, as bytes.replace does it; `new` may be
# bytes (written to cases.json as hex). The reference's own tests come first.
PARSE_CASES = [
    # tests/test_b2_r2_sources.py
    ("b2-overdrive-from-its-own-card", "backblaze-b2", "backblaze_b2.html",
     [("pricing starts at $15 per TB/month", "pricing is different", -1)], None),
    ("b2-page-without-prices", "backblaze-b2", None, [], "<html><body>Backblaze B2</body></html>"),
    ("r2-egress-charged", "cloudflare-r2", "cloudflare_r2.md",
     [("| Egress (data transfer to Internet) | Free <sup>[1](#user-content-fn-1)</sup> | Free",
       "| Egress (data transfer to Internet) | $0.05 / GB | Free", 1)], None),
    ("r2-page-without-table", "cloudflare-r2", None, [],
     "R2 Class A Class B Infrequent Access. Egress is free."),
    # tests/test_wasabi_do_storj_sources.py
    ("wasabi-card-disagrees", "wasabi", "wasabi.html", [(">$7.99</p>", ">$8.49</p>", 1)], None),
    ("wasabi-egress-sentinel-gone", "wasabi", "wasabi.html",
     [("No fees for egress or API requests", "Low egress fees", -1)], None),
    ("do-cold-figure-only-from-cold-section", "digitalocean-spaces", "digitalocean_spaces.md",
     [("**Storage:** $0.007 per GiB per month", "**Storage:** see above", -1)], None),
    ("storj-overview-page", "storj", None, [],
     "<html><body><main><h1>Pricing Overview</h1><p>Simplified Pricing</p></main></body></html>"),
    # The page a provider serves while it is down (tests/support.py, FakeWeb.BROKEN_PAGE).
    *((f"{key}-broken-page", key, None, [], BROKEN_PAGE) for key in PAGE_PROVIDERS),
    # Figures that disagree, a wrong unit, a missing row or section, bytes that are not text.
    ("b2-standard-card-only", "backblaze-b2", "backblaze_b2.html",
     [("at a rate of $<span>6.95</span>", "at a rate shown above", -1)], None),
    ("b2-class-d-wrong-unit", "backblaze-b2", "backblaze_b2.html",
     [("$0.004 per 10,000 calls", "$0.004 per 1,000 calls", -1)], None),
    ("r2-ia-retrieval-missing", "cloudflare-r2", "cloudflare_r2.md",
     [("| Data Retrieval (processing) | None | $0.01 / GB |\n", "", -1)], None),
    ("r2-figure-not-a-number", "cloudflare-r2", "cloudflare_r2.md", [("$4.50 /", "$4.5.0 /", -1)], None),
    ("r2-invalid-utf8-replaced", "cloudflare-r2", "cloudflare_r2.md",
     [("R2 charges based", b"R2 \xff\xe2\x82 charges based", -1)], None),
    ("wasabi-table-disagrees", "wasabi", "wasabi.html", [("$7.99/month", "$8.49/month", -1)], None),
    ("wasabi-egress-fees-charged", "wasabi", "wasabi.html", [("<p>$0</p>", "<p>$0.01</p>", 1)], None),
    ("wasabi-table-cell-unreadable", "wasabi", "wasabi.html",
     [("$7.99/month", "\u20ac7,99 it's\u200b\u00a0per\tmonth", -1)], None),
    ("wasabi-without-table", "wasabi", "wasabi.html", [("Pay as You Go</span>", "PAYG</span>", -1)], None),
    ("do-cold-section-missing", "digitalocean-spaces", "digitalocean_spaces.md",
     [("Spaces Cold Storage is a low-cost", "Cold Storage is a low-cost", -1)], None),
    ("do-invalid-utf8", "digitalocean-spaces", "digitalocean_spaces.md",
     [("Last verified", b"Last \xe2\x82verified", -1)], None),
    ("storj-storage-wrong-unit", "storj", "storj.html", [("$7/TB/month", "$7/GB/month", -1)], None),
    ("storj-egress-row-missing", "storj", "storj.html", [("<strong>Egress cost</strong>", "<strong>Egress</strong>", -1)], None),
    ("storj-minimum-fee-missing", "storj", "storj.html", [("$5 minimum monthly fee", "minimum monthly fee", -1)], None),
]


def _snapshot(regions: dict) -> str:
    """A small inline AWS snapshot (compact JSON, sorted keys)."""
    return orjson.dumps({"format": aws_offer.EXTRACT_FORMAT, "regions": regions}, option=orjson.OPT_SORT_KEYS).decode()


_US = "us-east-1"
_RAW_US = {"AmazonS3": "AmazonS3-us-east-1.json", "AWSDataTransfer": "AWSDataTransfer-us-east-1.json"}
_RAW_EU = {"AmazonS3": "AmazonS3-eu-central-1.json", "AWSDataTransfer": "AWSDataTransfer-eu-central-1.json"}
_EMPTY_DT = {"offerCode": "AWSDataTransfer"}
_STORAGE_PRODUCT = {"productFamily": "Storage", "attributes": {"regionCode": _US, "usagetype": "TimedStorage-ByteHrs"}}

# AWS S3 snapshot variants: (name, fixture or None, bundle or None, replacements, payload). A bundle maps each region to
# the raw offer fixtures (tests/fixtures/aws_offers/) composed into a snapshot with stable_json_bytes; replacements
# then apply to that snapshot's bytes. The reference's own tests (tests/test_aws_offer.py) come first.
AWS_CASES = [
    ("aws-raw-offers-ignore-decoys", None, {"eu-central-1": _RAW_EU, _US: _RAW_US}, [], None),
    ("aws-offer-for-wrong-region", None, {"us-west-2": _RAW_US}, [], None),
    ("aws-ambiguous-sku", None, {_US: _RAW_US},
     [('"usagetype":"Requests-Annotation-Tier1"', '"usagetype":"Requests-Tier1"', 1)], None),
    ("aws-unit-drift", "aws_s3.json", None, [('"unit": "Requests"', '"unit": "Requests-1K"', -1)], None),
    ("aws-legacy-snapshot", None, None, [], '{"serviceCode": "AmazonS3", "region": "us-east-1"}'),
    ("aws-curated-snapshot", None, None, [], '{"format": "vaulthalla.aws-s3-curated.v1"}'),
    # Missing and drifted SKUs, prices and tiers in the real snapshot.
    ("aws-missing-sku", "aws_s3.json", None,
     [('"usagetype": "Requests-Tier1"', '"usagetype": "Requests-Tier9"', -1)], None),
    ("aws-wrong-offer-code", "aws_s3.json", None,
     [('"offerCode": "AWSDataTransfer"', '"offerCode": "AmazonS3"', 1)], None),
    ("aws-missing-usd", "aws_s3.json", None, [('"USD": ', '"EUR": ', 1)], None),
    ("aws-non-contiguous-tiers", "aws_s3.json", None,
     [('"beginRange": "10240"', '"beginRange": "10241"', 1)], None),
    ("aws-final-tier-closed", "aws_s3.json", None,
     [('"endRange": "Inf"', '"endRange": "999999999"', -1)], None),
    ("aws-price-not-a-number", "aws_s3.json", None,
     [('"USD": "0.0230000000"', '"USD": "0.023 USD"', -1)], None),
    # Malformed snapshots.
    ("aws-not-json", None, None, [], '{"format": "vaulthalla.aws-s3-offer-extract.v1", "regions": {'),
    ("aws-not-an-object", None, None, [], "[]"),
    ("aws-regions-missing", None, None, [], '{"format": "vaulthalla.aws-s3-offer-extract.v1"}'),
    ("aws-no-regions", None, None, [], _snapshot({})),
    ("aws-region-missing-offer", None, None, [], _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3"}}})),
    ("aws-offers-empty", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3"}, "AWSDataTransfer": _EMPTY_DT}})),
    ("aws-products-not-an-object", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3", "products": []}, "AWSDataTransfer": _EMPTY_DT}})),
    ("aws-usagetype-not-a-string", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3", "products": {"SKU": {
         "productFamily": "Storage", "attributes": {"regionCode": _US, "usagetype": 5}}}},
         "AWSDataTransfer": _EMPTY_DT}})),
    ("aws-term-missing", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3", "products": {"SKU": _STORAGE_PRODUCT}},
                      "AWSDataTransfer": _EMPTY_DT}})),
    ("aws-begin-range-missing", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3", "products": {"SKU": _STORAGE_PRODUCT},
                                   "terms": {"OnDemand": {"SKU": {"T": {"priceDimensions": {"D": {"unit": "GB-Mo"}}}}}}},
                      "AWSDataTransfer": _EMPTY_DT}})),
    ("aws-dimensions-not-an-object", None, None, [],
     _snapshot({_US: {"AmazonS3": {"offerCode": "AmazonS3", "products": {"SKU": _STORAGE_PRODUCT},
                                   "terms": {"OnDemand": {"SKU": {"T": {"priceDimensions": "D"}}}}},
                      "AWSDataTransfer": _EMPTY_DT}})),
]


class ManifestWithoutUnreadParts(artifacts.Manifest):
    """The reference's manifest, dumped without ``full_catalog`` and ``schemas`` (never read by the server)."""

    def model_dump(self, **kwargs):
        data = super().model_dump(**kwargs)
        data.pop("full_catalog", None)
        data.pop("schemas", None)
        return data


class OfferClient:
    """Serves each region's offer from the committed AWS snapshot fixture at its offer URL."""

    def __init__(self) -> None:
        bundle = json.loads((FIXTURE_DIR / "aws_s3.json").read_bytes())
        self.offers = aws_offer_pages(bundle)

    def download_to(self, url: str, sink, *, max_bytes: int) -> int:
        body = self.offers[url]
        if len(body) > max_bytes:
            raise ValueError(f"{url} exceeded {max_bytes} bytes")
        sink.seek(0)
        sink.truncate()
        sink.write(body)
        return len(body)

    def close(self) -> None:
        pass


def aws_offer_pages(bundle: dict) -> dict[str, bytes]:
    """{offer URL: the region's offer from a snapshot, as stable_json_bytes writes it}."""
    return {
        aws_offer.offer_url(code, region): rating_profile.stable_json_bytes(offer)
        for region, offers in bundle["regions"].items()
        for code, offer in offers.items()
    }


def live_bundle(fetcher) -> dict:
    """The real ``fetch_live_bundle`` (download, trim, validate) over ``OfferClient``."""
    fetcher.client_factory = OfferClient
    return ORIGINAL_FETCH_LIVE_BUNDLE(fetcher)


class Clock:
    def __init__(self) -> None:
        self.now = ""

    def __call__(self) -> str:
        return self.now


class ListStore:
    """What ``publish_catalog`` needs from a store: the profiles to publish."""

    def __init__(self, profiles) -> None:
        self.profiles = profiles

    def publishable_profiles(self, session):
        return self.profiles

    def record_publish(self, session, **kwargs) -> None:
        pass


def settings(tmp: Path) -> Settings:
    keys = tmp / "keys"
    if not keys.exists():
        keys.mkdir()
        shutil.copyfile(TEST_KEY, keys / "ed25519.key")
        shutil.copyfile(TEST_PUBLIC_KEY, keys / "ed25519.pub")
    return Settings(
        database_url=None,
        raw_dir=tmp / "raw",
        public_dir=tmp / "public",
        signing_private_key_path=tmp / "keys" / "ed25519.key",
        signing_public_key_path=tmp / "keys" / "ed25519.pub",
        live_enabled=False,
    )


def fetch_status(attempts: list[tuple[str, str, str | None]]) -> dict | None:
    """``Store.fetch_status`` over an in-memory attempt list of (time, status, error)."""
    if not attempts:
        return None
    latest = attempts[-1]
    if latest[1] == "success":
        return {"status": "succeeded", "attempted_at": latest[0]}
    failing = []
    for attempt in reversed(attempts):
        if attempt[1] == "success":
            break
        failing.append(attempt)
    return {
        "status": "failed",
        "attempted_at": latest[0],
        "failing_since": failing[-1][0],
        "error": latest[2] or "unknown error",
    }


def refresh_and_publish(tmp: Path) -> tuple[Path, list]:
    clock = Clock()
    monkeypatch = pytest.MonkeyPatch()
    for module in (rating_profile, artifacts, aws_s3):
        monkeypatch.setattr(module, "utc_now_iso", clock)
    web = FakeWeb(monkeypatch)
    monkeypatch.setattr(aws_s3.AwsS3Fetcher, "fetch_live_bundle", live_bundle)
    monkeypatch.setattr(artifacts, "Manifest", ManifestWithoutUnreadParts)
    monkeypatch.setattr(artifacts, "_write_schema", lambda path, model: None)
    try:
        latest: dict[str, list] = {}
        attempts: dict[str, list[tuple[str, str, str | None]]] = {}
        for fetched_at, catalog_version, broken in REFRESHES:
            clock.now = fetched_at
            for fetcher in all_fetchers():
                key = fetcher.provider_key
                if not fetcher.requires_fetch:
                    latest[key] = fetcher.manual_profiles(catalog_version)
                    continue
                (web.break_provider if key in broken else web.restore)(key)
                # As `price-bot refresh --live` does it (cli.py), less the database.
                try:
                    result = dataclasses.replace(fetcher.fetch_live(), fetched_at=fetched_at)
                    snapshot = hashlib.sha256(result.payload).hexdigest()
                    profiles = fetcher.profiles_from(result, catalog_version, snapshot)
                except Exception as exc:  # noqa: BLE001 -- recorded like the CLI records it
                    attempts.setdefault(key, []).append(
                        (fetched_at, "failed", f"{type(exc).__name__}: {exc}"[:500])
                    )
                    continue
                attempts.setdefault(key, []).append((fetched_at, "success", None))
                latest[key] = profiles

        # As Store.publishable_profiles does it: each provider's latest successful profiles,
        # marked with the outcome of its latest attempt.
        profiles = []
        for key, provider_profiles in latest.items():
            for profile in provider_profiles:
                if profile.provenance.get("source_mode") == "live":
                    apply_fetch_status(profile, fetch_status(attempts[key]))
                rating_profile.finalize_profile_integrity(profile)
                profiles.append(profile)
        profiles.sort(key=lambda item: item.profile_id)

        clock.now = PUBLISHED_AT
        out = tmp / "published"
        publish_catalog(None, ListStore(copy.deepcopy(profiles)), out, settings(tmp))
        for name in NOT_PUBLISHED:
            shutil.rmtree(out / name, ignore_errors=True)
        shutil.copyfile(settings(tmp).signing_public_key_path, out / "public-key.pem")
        (out / BUNDLE_FILE).write_bytes(bundle_from(out))

        # One provider through the reference's store on a scratch SQLite file and back.
        sqlite_out = tmp / "published-sqlite"
        store = Store(f"sqlite:///{tmp / 'price-bot.db'}")
        Base.metadata.create_all(store.engine)
        b2 = [copy.deepcopy(p) for p in profiles if p.provider.id == "backblaze-b2"]
        with store.session() as session:
            store.upsert_profiles(session, b2)
            session.commit()
            stored = store.publishable_profiles(session)
        publish_catalog(None, ListStore(stored), sqlite_out, settings(tmp))
        return out, [(out, tree_files(out), "artifacts"), (sqlite_out, SQLITE_ARTIFACTS, "sqlite")]
    finally:
        monkeypatch.undo()


def bundle_from(out: Path) -> bytes:
    """catalog.bundle.json for the published directory ``out``: a container, so no signature of its own."""
    files = {rel: (out / rel).read_bytes().decode("utf-8") for rel in tree_files(out) if rel not in NOT_BUNDLED}
    return rating_profile.stable_json_bytes(
        {"kind": "vaulthalla.price_catalog_bundle", "schema_version": "1.0", "files": files}
    )


def tree_files(root: Path) -> list[str]:
    return sorted(path.relative_to(root).as_posix() for path in root.rglob("*") if path.is_file())


def signing_vectors(tmp: Path) -> bytes:
    """Ed25519 signatures by the reference's signer (``sign_bytes``) with the TEST key."""
    messages = [b"", b"vaulthalla", bytes(range(256)) * 4, (GOLDENS / "json-escapes.json").read_bytes()]
    return rating_profile.stable_json_bytes(
        [{"message_hex": m.hex(), "signature": sign_bytes(m, settings(tmp))} for m in messages]
    )


# trim_offer over the raw offer fixtures: (fixture, region). The wrong region keeps nothing.
TRIM_CASES = [
    ("AmazonS3-us-east-1.json", "us-east-1"),
    ("AWSDataTransfer-us-east-1.json", "us-east-1"),
    ("AmazonS3-eu-central-1.json", "eu-central-1"),
    ("AWSDataTransfer-eu-central-1.json", "eu-central-1"),
    ("AmazonS3-us-east-1.json", "us-west-2"),
]


def aws_trim() -> bytes:
    cases = []
    for name, region in TRIM_CASES:
        offer = json.loads((OFFER_DIR / name).read_bytes())
        url = aws_offer.offer_url(offer["offerCode"], region)
        cases.append({"fixture": name, "region": region, "url": url,
                      "trimmed": aws_offer.trim_offer(offer, region, url=url)})
    try:
        aws_offer.trim_offer({"offerCode": "AmazonEC2"}, "us-east-1")
    except aws_offer.OfferExtractionError as exc:
        cases.append({"offer": {"offerCode": "AmazonEC2"}, "region": "us-east-1",
                      "error": f"{type(exc).__name__}: {exc}"})
    return rating_profile.stable_json_bytes(cases)


def plain(value: Decimal) -> str:
    return format(value, "f")


def decimal_vectors() -> bytes:
    """Python's answers for every decimal operation the reference normalizer performs."""
    texts = [
        "0",
        "-0",
        "0.0",
        "0.00",
        "00",
        "007.50",
        "1",
        "-1",
        "+1",
        "1000",
        "0.80",
        "0.0060",
        "0.00695",
        "6.95",
        "7.99",
        "0.000001",
        "0.0000001",
        "0.0000004000",
        "0.000000400",
        "0E-10",
        "0E+3",
        "1E+3",
        "1e3",
        "1.5E+2",
        "1.5e-7",
        "-2.5E-9",
        "123456789012345678901234567",
        "0.0230000000",
        "1.0000000000",
        "10.0000000000",
        ".5",
        "5.",
        "-.5",
        "1E-6",
        "1E-7",
        "12.345E+5",
        "100E-2",
        "0.1E-5",
    ]
    divisions = [
        ("6.95", "1000"),
        ("7", "1000"),
        ("6.00", "1000"),
        ("15", "1000"),
        ("0", "1000"),
        ("0.00", "1000"),
        ("10.0", "1000"),
        ("4.00", "1000"),
        ("1", "1000"),
        ("-6.95", "1000"),
        ("6.95", "-1000"),
        ("6.95", "1E+3"),
        ("6.95", "1000.0"),
        ("6.95", "10"),
        ("6.95", "1"),
        ("6.95", "0.1"),
        ("6.95", "0.001"),
        ("1E+5", "1000"),
        ("100", "100"),
        ("0.0000004", "1000"),
        ("1234567890123456789012345678", "1000"),
    ]
    multiplications = [
        ("0.0000004000", "1000"),
        ("0.0000050000", "1000"),
        ("0.005", "1000"),
        ("7.99", "1"),
        ("6.99", "1"),
        ("0", "1000"),
        ("0.00", "1000"),
        ("-1.5", "2"),
        ("-1.5", "-2"),
        ("0.5", "0.5"),
        ("1E+3", "1E-3"),
        ("4", "1000"),
        ("4.0", "1024"),
        ("0", "-1"),
    ]
    normalize_plain = [
        "0.0000004000",
        "0.0230000000",
        "1000",
        "1000.00",
        "0",
        "0.000",
        "0E-10",
        "1E+3",
        "-0.0",
        "0.40000",
        "12.50",
        "100",
        "4E-7",
        "0.0004000",
    ]
    comparisons = [
        ("7.99", "7.990"),
        ("0", "-0"),
        ("0", "0E-10"),
        ("1", "1.0000000000"),
        ("0.1", "0.09"),
        ("-1", "1"),
        ("1E+3", "999.999"),
        ("0.0060", "0.006"),
        ("-0.5", "-0.25"),
        ("2", "10"),
    ]
    integral = [
        "0",
        "1",
        "1.0",
        "1.5",
        "1000.000",
        "1E+3",
        "1E-3",
        "0E-10",
        "-7",
        "-7.25",
        "123.0001",
        "256",
        "4.0",
    ]
    vectors = {
        "str": {text: str(Decimal(text)) for text in texts},
        "plain": {text: plain(Decimal(text)) for text in texts},
        "divide": [[a, b, str(Decimal(a) / Decimal(b))] for a, b in divisions],
        "multiply": [[a, b, str(Decimal(a) * Decimal(b))] for a, b in multiplications],
        "normalize_plain": {text: plain(Decimal(text).normalize()) for text in normalize_plain},
        "compare": [
            [a, b, (Decimal(a) > Decimal(b)) - (Decimal(a) < Decimal(b))] for a, b in comparisons
        ],
        "integral": {
            text: {
                "is_integral": Decimal(text) == Decimal(text).to_integral_value(),
                "int": int(Decimal(text)),
                # digitalocean_spaces._number
                "number": str(int(Decimal(text)))
                if Decimal(text) == Decimal(text).to_integral_value()
                else str(Decimal(text)),
            }
            for text in integral
        },
    }
    return orjson.dumps(
        vectors, option=orjson.OPT_SORT_KEYS | orjson.OPT_APPEND_NEWLINE | orjson.OPT_INDENT_2
    )


def json_escapes() -> bytes:
    """``stable_json_bytes`` over every character class orjson escapes or passes through."""
    text = "".join(chr(code) for code in range(0x21)) + '"\\/\x7f\u00e9\u2028\u2029\U0001f600<>&'
    return rating_profile.stable_json_bytes(
        {
            "s": text,
            "b": [True, False, None],
            "i": [0, -1, 2**63 - 1, -(2**63), 2**64 - 1],
            "\u00e9": 1,
            "z": 2,
            "Z": 3,
            "": {},
            "e": [],
            "nested": {"b": {"d": [1, {"y": None, "x": "\u00fc"}], "c": ""}, "a": []},
        }
    )


def fetcher_for(provider_key: str):
    return next(f for f in all_fetchers() if f.provider_key == provider_key)


def parse_page(provider_key: str, payload: bytes):
    """``build_profiles`` with the fixed inputs: (profiles, None) or (None, "<Type>: <message>")."""
    monkeypatch = pytest.MonkeyPatch()
    monkeypatch.setattr(rating_profile, "utc_now_iso", lambda: PARSE_CLOCK)
    try:
        snapshot = hashlib.sha256(payload).hexdigest()
        profiles = fetcher_for(provider_key).build_profiles(payload, PARSE_CATALOG_VERSION, snapshot)
        return [rating_profile.profile_json_dict(p) for p in profiles], None
    except Exception as exc:  # noqa: BLE001 -- recorded as the CLI records it
        return None, f"{type(exc).__name__}: {exc}"
    finally:
        monkeypatch.undo()


def manual_profiles(provider_key: str):
    """``manual_profiles`` with the fixed clock and catalog version."""
    monkeypatch = pytest.MonkeyPatch()
    monkeypatch.setattr(rating_profile, "utc_now_iso", lambda: PARSE_CLOCK)
    try:
        profiles = fetcher_for(provider_key).manual_profiles(PARSE_CATALOG_VERSION)
        return [rating_profile.profile_json_dict(p) for p in profiles]
    finally:
        monkeypatch.undo()


def aws_bundle(bundle: dict) -> bytes:
    """An AWS snapshot composed from raw offer fixtures: {region: {offer code: fixture file}}."""
    regions = {
        region: {code: json.loads((OFFER_DIR / name).read_bytes()) for code, name in offers.items()}
        for region, offers in bundle.items()
    }
    return rating_profile.stable_json_bytes({"format": aws_offer.EXTRACT_FORMAT, "regions": regions})


def fixture_name(provider_key: str) -> str:
    return fetcher_for(provider_key).sources()[0].fixture_name


def as_text(value: str | bytes) -> dict:
    return {"hex": value.hex()} if isinstance(value, bytes) else {"text": value}


def parser_goldens() -> dict[str, bytes]:
    files: dict[str, bytes] = {}
    fixtures = {}
    for key in PAGE_PROVIDERS:
        name = fixture_name(key)
        payload = (FIXTURE_DIR / name).read_bytes()
        fixtures[key] = {"fixture": name, "sha256": hashlib.sha256(payload).hexdigest()}
        profiles, error = parse_page(key, payload)
        if error:
            raise SystemExit(f"{key}: the reference fails on its own fixture: {error}")
        files[f"parsers/{key}.profiles.json"] = rating_profile.stable_json_bytes(profiles)
        html = b"<html" in payload[:4096].lower()
        files[f"parsers/{key}.text.json"] = rating_profile.stable_json_bytes(
            {
                "flat_text": scrape.flat_text(payload),
                "html_text": scrape.text_from_html(payload) if html else None,
                "tables": [
                    {"headers": list(t.headers), "rows": {k: list(v) for k, v in t.rows.items()}}
                    for t in scrape.html_tables(payload)
                ]
                if html
                else None,
            }
        )
    name = fixture_name(AWS_PROVIDER)
    payload = (FIXTURE_DIR / name).read_bytes()
    fixtures[AWS_PROVIDER] = {"fixture": name, "sha256": hashlib.sha256(payload).hexdigest()}
    profiles, error = parse_page(AWS_PROVIDER, payload)
    if error:
        raise SystemExit(f"{AWS_PROVIDER}: the reference fails on its own fixture: {error}")
    files[f"parsers/{AWS_PROVIDER}.profiles.json"] = rating_profile.stable_json_bytes(profiles)
    for key in MANUAL_PROVIDERS:
        files[f"parsers/{key}.profiles.json"] = rating_profile.stable_json_bytes(manual_profiles(key))
    files["parsers/inputs.json"] = rating_profile.stable_json_bytes(
        {"generated_at": PARSE_CLOCK, "catalog_version": PARSE_CATALOG_VERSION, "fixtures": fixtures}
    )
    cases = []
    all_cases = [(name, key, fixture, None, replacements, inline) for name, key, fixture, replacements, inline in PARSE_CASES]
    all_cases += [(name, AWS_PROVIDER, *rest) for name, *rest in AWS_CASES]
    for name, key, fixture, bundle, replacements, inline in all_cases:
        if bundle:
            payload = aws_bundle(bundle)
        else:
            payload = (FIXTURE_DIR / fixture).read_bytes() if fixture else inline.encode()
        for old, new, count in replacements:
            new_bytes = new if isinstance(new, bytes) else new.encode()
            changed = payload.replace(old.encode(), new_bytes, count)
            if changed == payload:
                raise SystemExit(f"case {name}: {old!r} is not in {fixture}")
            payload = changed
        profiles, error = parse_page(key, payload)
        case = {
            "name": name,
            "provider": key,
            "fixture": fixture,
            "payload": inline,
            "replacements": [{"old": old, "new": as_text(new), "count": count} for old, new, count in replacements],
            "sha256": hashlib.sha256(payload).hexdigest(),
        }
        if bundle:
            case["bundle"] = bundle
        case.update({"error": error} if error else {"profiles": profiles})
        cases.append(case)
    files["parsers/cases.json"] = rating_profile.stable_json_bytes(cases)
    files["parsers/utility-vectors.json"] = utility_vectors()
    return files


UTILITY_HTML = [
    "<html><body><p>a<![CDATA[b]]>c</p></body></html>",
    "<html><body><svg><text><![CDATA[q]]></text></svg>z</body></html>",
    "\ufeff<html><body>x</body></html>",
    "<html><body><table>stray<tr><td>a</td><td>b</td></tr></table></body></html>",
    "<html><body><template><p>t</p></template><noscript>ns</noscript><textarea>ta</textarea>"
    "<ruby>r<rt>rt</rt><rp>(</rp></ruby></body></html>",
    "<html><body>a&nbsp;b \x00 c\x0cd&amp;e&lt;f &#8212; &euro;</body></html>",
    "<html><head><title>T</title><style>s</style><script>j<b>x</b></script></head><body>B<!-- c -->C</body></html>",
    "<html><body>$<span>6.95</span>/TB<br/>next  \n\t line \u2003 em</body></html>",
    "<html><body><table><tr><th>Item</th><th>Price</th></tr><tr><td colspan=2>Section</td></tr>"
    "<tr><td>Storage </td><td> $1 <span>/</span> TB</td></tr><tr><td>storage</td><td>dup</td></tr>"
    "<tr><td>Nested</td><td><table><tr><td>x</td><td>y</td></tr><tr><td>p</td><td>q</td></tr></table></td></tr>"
    "</table><table><tbody></tbody></table><table><caption>c</caption><tr><td>A</td><td>B</td></tr></table>"
    "</body></html>",
    "<html><body><table><thead><tr><td></td><td>Pay as You Go</td></tr></thead>"
    "<tbody><tr><td>Price\u00a0per TB</td><td><p><span>$7.99</span>/month</p></td></tr></tbody></table>"
    "<p>after<td>stray cell</td></p></body></html>",
    "<html><body><ul><li>one<li>two</ul><p>para<p>graph<div>block</div></body></html>",
    "<html><body><p>caf\u00e9 \u20ac5 \U0001F600</p></body></html>",
    # Tags the HTML5 tree builder ignores or converts where lxml builds elements (or the reverse): the string
    # boundaries must come out as lxml's.
    "<html><body><div>a<td class='x>y'>b<tr>c&amp;d<caption>e</div></body></html>",
    "<html><body><div>a</p>b</br>c</div></body></html>",
    "<html><body><div>a</span>b</div></body></html>",
    "<html><body><div>a<body>b<html lang=en>c<head>d</div></body></html>",
    "<html><body><div>a</body>b</div></body></html>",
    "<html><body><div>a</html>b</div></body></html>",
    "<html><body><form>x<div>a<form>b</div></form></body></html>",
    "<html><body><title>t<td>u</title><textarea>v<td>w</textarea></body></html>",
]
UTILITY_STRINGS = [
    "", "plain", "it's", 'say "hi"', "both ' and \"", "back\\slash", "tab\tnew\nline\rret",
    "\x00\x1f\x7f\x85\xa0\xad", "caf\u00e9 \u20ac", "\u200b\u2028\u3000\ufeff\ue000", "\U0001F600\U000E0001",
    "  \t lead and trail \u00a0\u2003\x1c ", "a\r\nb\rc\nd\x0be\x0cf\x1cg\x1dh\x1ei\x85j\u2028k\u2029l\n",
    "\n\nx\n", "|a| b |c|", "||", "\u0130STANBUL KELVIN \u212a", "MiXeD Case \u00c9",
]
UTILITY_REGEX = [
    (r"a\s+b", 0, "a\x85\x1c b"),
    (r"a\s+b", 0, "a\u2003\u00a0b"),
    (r"a[\s]+b", 0, "a\x1fb"),
    (r"a[^\s]b", 0, "a\x1fb"),
    (r"(k+)", re.IGNORECASE, "x\u212aKk"),
    (r"(s+)", re.IGNORECASE, "\u017fSs"),
    (r"(caf\u00e9)", re.IGNORECASE, "CAF\u00c9"),
    (r"B2\b(.)", 0, "B2_ B2\u00e9 B2 x"),
    (r"(.{0,3}?)c", 0, "abc"),
    (r"a.b", 0, "a\nb a\rb"),
    (r"(a.b)", re.DOTALL, "a\nb"),
    (r"(?:(?!X|\$).){0,5}?(Y)", 0, "aaY"),
    (r"(?:(?!X|\$).){0,5}?(Y)", 0, "aXY"),
    (r"\$\s*([0-9.]+)", 0, "cost $ 6.95/TB"),
    (r"(\w+)", 0, "\u00e9t\u00e9_1 x"),
    (r"(\d+)", 0, "\u0663\u0664 12"),
    (r"^(b)", re.MULTILINE, "a\nb"),
    (r"(\S+)", 0, "\x85word\x1c"),
    (r"x\Z", 0, "x\n"),
]
UTILITY_BYTES = [
    b"plain", b"\xef\xbb\xbfbom", b"caf\xc3\xa9", b"\xff", b"a\x80b", b"\xc3", b"\xe2\x82", b"\xe2x",
    b"\xe2\x82x", b"\xe0\x80\x80", b"\xed\xa0\x80", b"\xf0\x9f\x98", b"\xf0\x9f\x98\x80", b"\xf4\x90\x80\x80",
    b"\xc0\xaf", b"ok\xf5\x80tail",
]


def utility_vectors() -> bytes:
    def strict(raw: bytes):
        try:
            return {"text": raw.decode()}
        except UnicodeDecodeError as exc:
            return {"error": f"{type(exc).__name__}: {exc}"}

    def search(pattern: str, flags: int, subject: str):
        match = re.search(pattern, subject, flags)
        if match is None:
            return None
        return match.group(match.re.groups and 1 or 0)

    def tables(html: str):
        return [
            {"headers": list(t.headers), "rows": {k: list(v) for k, v in t.rows.items()}}
            for t in scrape.html_tables(html.encode())
        ]

    vectors = {
        "html": [
            {"html": h, "text": scrape.text_from_html(h.encode()), "tables": tables(h)} for h in UTILITY_HTML
        ],
        "strings": [
            {
                "s": s,
                "repr": repr(s),
                "strip": s.strip(),
                "collapse": re.sub(r"\s+", " ", s),
                "splitlines": s.splitlines(),
                "markdown_cells": [c.strip() for c in s.strip().strip("|").split("|")],
                "lower_finds": {w: s.lower().find(w) for w in ("istanbul", "kelvin k", "mixed case", "mixed")},
            }
            for s in UTILITY_STRINGS
        ],
        "regex": [
            {
                "pattern": p,
                "ignore_case": bool(f & re.IGNORECASE),
                "dot_all": bool(f & re.DOTALL),
                "multiline": bool(f & re.MULTILINE),
                "subject": subj,
                "match": search(p, f, subj),
            }
            for p, f, subj in UTILITY_REGEX
        ],
        "decode": [
            {"hex": raw.hex(), "strict": strict(raw), "replace": raw.decode("utf-8", errors="replace")}
            for raw in UTILITY_BYTES
        ],
    }
    return rating_profile.stable_json_bytes(vectors)


def generate(target: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="price-bot-goldens-") as name:
        tmp = Path(name)
        with warnings.catch_warnings():
            # SQLAlchemy warns that SQLite stores Numeric as float: the point of sqlite/.
            warnings.simplefilter("ignore")
            _, trees = refresh_and_publish(tmp)
        shutil.rmtree(target / "artifacts", ignore_errors=True)
        for source, files, subdir in trees:
            for rel in files:
                destination = target / subdir / rel
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source / rel, destination)
    (target / "decimal-vectors.json").write_bytes(decimal_vectors())
    (target / "json-escapes.json").write_bytes(json_escapes())
    with tempfile.TemporaryDirectory(prefix="price-bot-goldens-sign-") as name:
        (target / "signing-vectors.json").write_bytes(signing_vectors(Path(name)))
    (target / "aws-trim.json").write_bytes(aws_trim())
    for rel, content in parser_goldens().items():
        (target / rel).parent.mkdir(parents=True, exist_ok=True)
        (target / rel).write_bytes(content)


def golden_files(root: Path) -> dict[str, bytes]:
    files = [f"artifacts/{rel}" for rel in tree_files(root / "artifacts")] if (root / "artifacts").exists() else []
    files += [f"sqlite/{rel}" for rel in SQLITE_ARTIFACTS]
    files += ["decimal-vectors.json", "json-escapes.json", "parsers/inputs.json", "parsers/cases.json"]
    files += ["signing-vectors.json", "aws-trim.json"]
    files += ["parsers/utility-vectors.json"]
    files += [f"parsers/{key}.{kind}.json" for key in PAGE_PROVIDERS for kind in ("profiles", "text")]
    files += [f"parsers/{key}.profiles.json" for key in (AWS_PROVIDER, *MANUAL_PROVIDERS)]
    return {rel: (root / rel).read_bytes() if (root / rel).exists() else b"" for rel in files}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="compare with the committed goldens")
    args = parser.parse_args()
    if not args.check:
        generate(GOLDENS)
        print(f"wrote {len(golden_files(GOLDENS))} files under {GOLDENS.relative_to(REPO)}")
        return 0
    with tempfile.TemporaryDirectory(prefix="price-bot-goldens-check-") as name:
        fresh = Path(name)
        generate(fresh)
        expected, actual = golden_files(GOLDENS), golden_files(fresh)
    differing = sorted(rel for rel in expected.keys() | actual.keys() if expected.get(rel) != actual.get(rel))
    for rel in differing:
        print(f"differs: tests/goldens/{rel}")
    return 1 if differing else 0


if __name__ == "__main__":
    sys.exit(main())
