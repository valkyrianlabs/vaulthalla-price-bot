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

The publish signs with a throwaway key made in a temporary directory. No key and no signature is
written under tests/goldens/.
"""

from __future__ import annotations

import argparse
import copy
import dataclasses
import hashlib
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
import price_bot.providers.aws_s3 as aws_s3  # noqa: E402
import price_bot.publish.artifacts as artifacts  # noqa: E402
from price_bot.config import Settings  # noqa: E402
from price_bot.db.models import Base  # noqa: E402
from price_bot.db.store import Store  # noqa: E402
from price_bot.providers import all_fetchers  # noqa: E402
from price_bot.publish.artifacts import publish_catalog  # noqa: E402
from price_bot.publish.freshness import apply_fetch_status  # noqa: E402

from support import FakeWeb  # noqa: E402

REFRESHES = [
    # (fetch time, catalog version, providers whose source is broken)
    ("2026-12-07T12:00:00Z", "20261207T120000Z", set()),
    ("2026-12-08T12:00:00Z", "20261208T120000Z", {"cloudflare-r2"}),
    ("2026-12-09T12:00:00Z", "20261209T120000Z", {"cloudflare-r2"}),
]
PUBLISHED_AT = "2026-12-09T12:30:00Z"

# A representative subset of the published tree: several providers, AWS with tiers and storage
# rules, the failing provider, one manual provider, and the manifest (which lists all of them).
ARTIFACTS = [
    "manifest.json",
    "profiles/aws-s3/us-east-1/standard.json",
    "profiles/aws-s3/us-east-1/standard-ia.json",
    "profiles/backblaze-b2/global/standard.json",
    "profiles/cloudflare-r2/global/standard.json",
    "profiles/digitalocean-spaces/global/standard.json",
    "profiles/storj/global/standard.json",
    "profiles/wasabi/global/pay-as-you-go.json",
    "profiles/minio/operator/manual.json",
]
SQLITE_ARTIFACTS = ["profiles/backblaze-b2/global/standard.json"]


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
        return out, [(out, ARTIFACTS, "artifacts"), (sqlite_out, SQLITE_ARTIFACTS, "sqlite")]
    finally:
        monkeypatch.undo()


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


def generate(target: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="price-bot-goldens-") as name:
        tmp = Path(name)
        with warnings.catch_warnings():
            # SQLAlchemy warns that SQLite stores Numeric as float: the point of sqlite/.
            warnings.simplefilter("ignore")
            _, trees = refresh_and_publish(tmp)
        for source, files, subdir in trees:
            for rel in files:
                destination = target / subdir / rel
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source / rel, destination)
    (target / "decimal-vectors.json").write_bytes(decimal_vectors())
    (target / "json-escapes.json").write_bytes(json_escapes())


def golden_files(root: Path) -> dict[str, bytes]:
    files = [
        *(f"artifacts/{rel}" for rel in ARTIFACTS),
        *(f"sqlite/{rel}" for rel in SQLITE_ARTIFACTS),
    ]
    files += ["decimal-vectors.json", "json-escapes.json"]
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
    differing = [rel for rel in expected if expected[rel] != actual[rel]]
    for rel in differing:
        print(f"differs: tests/goldens/{rel}")
    return 1 if differing else 0


if __name__ == "__main__":
    sys.exit(main())
