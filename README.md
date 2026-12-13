# vaulthalla-price-bot

`vaulthalla-price-bot` is a standalone Python service/tooling repo for object-storage pricing profiles used by Vaulthalla. It fetches official provider pricing sources, stores raw and normalized data in Postgres, publishes signed static artifacts, and serves a small API so Vaulthalla installs do not scrape vendor pages locally.

## Install

The C++ daemon ships as the Debian package `vaulthalla-price-bot` (Ubuntu 24.04, amd64) from the Valkyrian Labs APT
repository, `apt.valkyrianlabs.com`:

```bash
sudo curl -fsSL https://apt.valkyrianlabs.com/pubkey.gpg -o /usr/share/keyrings/valkyrianlabs.gpg
echo "deb [arch=amd64 signed-by=/usr/share/keyrings/valkyrianlabs.gpg] https://apt.valkyrianlabs.com stable main" | sudo tee /etc/apt/sources.list.d/valkyrianlabs.list > /dev/null
sudo apt update
sudo apt install vaulthalla-price-bot
```

It installs `/usr/bin/vaulthalla-price-bot` and the unit `vaulthalla-price-bot.service`. The standalone unit provisions a local
publisher identity on first start. Vaulthalla Server can also manage the bot directly. In either case, installing or upgrading starts, enables and
restarts nothing. Setup: `/usr/share/doc/vaulthalla-price-bot/README.Debian`. Releases carry the package, `SHA256SUMS`
and `SHA256SUMS.minisig`, signed with the Valkyrian Labs release-signing key (see vaulthalla-server's README, "Verify a
release").

## Local setup

```bash
python -m venv .venv
source .venv/bin/activate
pip install -e ".[dev]"
```

Create a `.env` file with:

```dotenv
DATABASE_URL=postgresql+psycopg://user:password@localhost:5432/vaulthalla_price_bot
PRICE_BOT_RAW_DIR=data/raw
PRICE_BOT_PUBLIC_DIR=public/v1
PRICE_BOT_SIGNING_PRIVATE_KEY_PATH=.secrets/ed25519.key
PRICE_BOT_SIGNING_PUBLIC_KEY_PATH=.secrets/ed25519.pub
PRICE_BOT_LIVE=0
```

## Core commands

```bash
price-bot db init
price-bot sources list
price-bot refresh --live
price-bot normalize
price-bot publish --out public/v1
price-bot mirror-artifacts --out public-mirror/v1
price-bot validate public/v1/manifest.json
price-bot check-sources --fixture-dir tests/fixtures/providers
price-bot check-sources --live --provider wasabi
price-bot estimate --profile tests/fixtures/profiles/r2-standard.json --usage tests/fixtures/usage/r2-standard-free-tier.json
price-bot serve --host 127.0.0.1 --port 8080
```

- `refresh` fetches every provider's live pricing source, parses it and stores the profiles. It makes
  network requests, so it runs only with `--live` or `PRICE_BOT_LIVE=1`; without either it exits 2 and
  does nothing. There is no offline refresh: published rates only ever come from a live fetch. A
  provider whose fetch or parse fails is reported, recorded and skipped, and `refresh` exits 1 after
  storing the others.
- `normalize` re-derives profiles from each provider's latest successful live fetch, without
  requests, keeping that fetch's time.
- `check-sources` parses each provider's source (`--live`) or committed fixture (`--fixture-dir`) and
  prints the rates read. It never touches the database, so it is the way to test a parser or
  diagnose a failing source.

Run `refresh --live` and then `publish` once a day, and run `publish` even when `refresh` exits 1
(for example `price-bot refresh --live; price-bot publish --out public/v1`): publishing is what moves
`expires_at` forward and records failing sources in the artifacts.

## Where rates come from

The bot has no built-in prices. Every published profile records its origin in `provenance.source_mode`:

| `source_mode` | Meaning | Stored and published |
| --- | --- | --- |
| `live` | Read from a fetch of the provider's own pricing source | yes |
| `manual` | Self-hosted or operator-defined storage (MinIO, Ceph, Other): no public price list exists, so nothing is fetched and the profile has no meters (`manual_required: true`) | yes |
| `fixture` | Parsed from a committed test fixture by `check-sources --fixture-dir` | never |

`publish` takes, per provider, every profile of its latest successful refresh, and refuses any profile
whose `source_mode` is not `live` or `manual`. A provider that has never been fetched successfully
publishes no profile at all. A storage class the provider stops listing disappears at its next
successful refresh instead of being republished forever.

## Freshness, fallback and expiry

When a provider's fetch or parse fails, its latest successful profiles stay published, marked:

| Field | Meaning |
| --- | --- |
| `effective_at`, `provenance.retrieved_at` | When the rates were fetched from the provider's source |
| `provenance.source_url` | What was fetched |
| `provenance.latest_attempt.status` | `succeeded` or `failed`: the outcome of the most recent live attempt |
| `provenance.latest_attempt.attempted_at` | When that attempt ran |
| `provenance.latest_attempt.failing_since` | While failing: the first of the consecutive failed attempts |
| `provenance.latest_attempt.error` | While failing: the latest error (exception type and message) |
| `confidence.unknowns[0]` | While failing: a sentence naming the provider, `failing_since` and `retrieved_at`. Vaulthalla copies profile unknowns into every estimate it makes, so the warning reaches users without a server change. |

Manual profiles carry none of these (nothing is fetched).

`expires_at` (on every profile and its manifest entry) is the publish time plus 72 hours
(`ARTIFACT_TTL` in `price_bot/publish/freshness.py`). Publishing is daily, so 72 hours tolerates two
missed or failed runs. A consumer still holding an artifact after its `expires_at` knows the bot has
stopped publishing, which a failing source alone never causes: a live bot with a broken source keeps
publishing, with `latest_attempt.status: failed`. The database never stores `expires_at`. Only
`publish` sets it.

## Deployment

The hosted instance behind `storage-rates-api.vaulthalla.cloud` runs the C++ daemon (`vaulthalla-price-bot run`) under
systemd behind a static nginx vhost, and deploys from CI on every push to `main` that changes it, with a health check
and automatic rollback. Host setup, what CI does, rollback and key rotation: [`deploy/README.md`](deploy/README.md).
The Python service is no longer deployed; the package stays as the behaviour reference until the port replaces it.

## Vaulthalla consumption model

Vaulthalla should fetch byte-stable artifact endpoints when strict detached signature verification is enabled:

```text
GET /v1/artifacts/manifest.json
GET /v1/artifacts/manifest.json.sig
GET /v1/artifacts/profiles/{provider}/{region}/{storage_class}.json
GET /v1/artifacts/profiles/{provider}/{region}/{storage_class}.json.sig
GET /v1/artifacts/catalog/full.json.zst
GET /v1/artifacts/catalog/full.json.zst.sig
GET /v1/artifacts/schemas/{schema_name}
GET /v1/public-key
```

`/v1/public-key` exposes the configured Ed25519 public key as a diagnostic convenience. Vaulthalla should still support pinned local trust roots for production verification. The existing parsed JSON routes, including `/v1/manifest`, `/v1/profiles`, `/v1/resolve-profile`, and `/v1/estimate`, remain convenience API routes for callers that do not need exact published bytes.

No nginx changes are required because FastAPI serves the raw artifact routes. If a deployment prefers nginx static serving, the equivalent artifact mapping is:

```nginx
location /v1/artifacts/ {
    alias /srv/vaulthalla-price-bot/public/v1/;
    try_files $uri =404;
}

location = /v1/public-key {
    alias /srv/vaulthalla-price-bot/.secrets/ed25519.pub;
    default_type text/plain;
}
```

Each profile is deterministic JSON with decimal strings for rates and includes confidence, provenance, known exclusions, and a content hash.

The static artifact set is intended to be published periodically by this tool, not generated by Vaulthalla installs.

## Static mirror fallback

`price-bot mirror-artifacts --out <path>` copies the already-published signed artifact tree into a static mirror directory suitable for a public repository, static host, or release asset bundle:

```bash
price-bot publish --out public/v1
price-bot mirror-artifacts --out public-mirror/v1
make publish-static ARGS="--out public-mirror/v1"
```

The mirror contains `manifest.json`, detached signatures, `profiles/**`, `schemas/**`, and `catalog/full.json.zst` with its signature. Add `--include-public-key` only when publishing the public verification key is appropriate. Never publish `.secrets/ed25519.key` or any private signing material.

Vaulthalla may configure this static mirror as a fallback artifact base URL. The mirror host is only a transport fallback: detached signatures verified against Vaulthalla's pinned/configured public key remain the trust source, not GitHub, release assets, or the static file host.

One deployment pattern is a scheduled GitHub Actions workflow that runs a live refresh with secrets, publishes artifacts, validates the manifest, then commits only public artifacts or uploads them as release assets. Keep signing private keys in Actions secrets and write only public artifacts plus the optional public key to the repository or release.

## Provider coverage

| Provider | Source | Profiles |
| --- | --- | --- |
| AWS S3 | AWS Price List Bulk API per-region offer files | `standard`, `standard-ia` in us-east-1, us-east-2, us-west-2, eu-west-1, eu-central-1 |
| Cloudflare R2 | [Pricing docs](https://developers.cloudflare.com/r2/platform/pricing/) (served as Markdown), pricing table | `global/standard`, `global/infrequent-access` |
| Wasabi | [Pricing page](https://wasabi.com/pricing): Pay as You Go plan card and comparison table, which must agree | `global/pay-as-you-go` (90-day minimum duration, 1 TB monthly minimum as `minimum_monthly_usd`) |
| Backblaze B2 | [Pricing page](https://www.backblaze.com/cloud-storage/pricing) | `global/standard`, `global/overdrive` |
| DigitalOcean Spaces | [Pricing docs](https://docs.digitalocean.com/products/spaces/details/pricing/index.html.md) (Markdown) | `global/standard`, `global/cold` |
| Storj | [Simplified pricing page](https://storj.dev/dcs/pricing/simplified), tier table | `global/standard`, `global/advanced` (the Tiered and Legacy plans ended 2026-07-01) |
| MinIO | none: self-hosted software | `operator/manual`, no meters |
| Ceph | none: self-hosted software | `operator/manual`, no meters |
| Other | none: operator supplied | `operator/manual`, no meters |

Each parser fails loudly (and the provider keeps its latest successful profiles) when a figure it reads
is missing, stated twice with different values, or in an unexpected unit. Fixtures under
`tests/fixtures/providers/` are excerpts of the pages as served, with their original markup, so a test
breaks the way a live page would; refresh them from a live fetch when a provider changes its page.

## AWS S3 live extraction

AWS profiles are extracted from the official Price List Bulk API, one offer file per service and region:

```text
https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/<region>/index.json
https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AWSDataTransfer/current/<region>/index.json
```

Storage, request and retrieval SKUs come from `AmazonS3`. Internet egress comes from `AWSDataTransfer`
(`DataTransfer-Out-Bytes`, "AWS Outbound" to `External`): the `DataTransfer-Out-Bytes` SKU still present in the
`AmazonS3` offer is the $0 intra-AWS line, not internet egress.

`price_bot/providers/aws_offer.py` selects exactly one SKU per price by product family, region and usage type
(us-east-1 usage types are unprefixed, other regions carry a code such as `EUC1-`). It checks units (`GB-Mo`,
`Requests`, `GB`), USD and contiguous tiers, and converts per-request prices to per-1,000. A missing, ambiguous or
reshaped SKU fails the extraction rather than publishing a guess. Each download streams into a bounded spooled
temp file (64 MiB cap; current regional offers are about 0.5 to 1.5 MB). Only the selected SKUs are kept, still
in AWS shape, so the stored raw snapshot is about 44 KB for five regions and `price-bot normalize` can re-derive
profiles from it.

| Extracted per region | Price List source |
| --- | --- |
| Storage $/GB-month, all volume tiers | `TimedStorage-ByteHrs`, `TimedStorage-SIA-ByteHrs` |
| PUT/COPY/POST/LIST per 1k (`request_write`) | `Requests-Tier1`, `Requests-SIA-Tier1` |
| GET/HEAD/other per 1k (`request_read`) | `Requests-Tier2`, `Requests-SIA-Tier2` |
| IA retrieval $/GB | `Retrieval-SIA` |
| Internet egress $/GB, all volume tiers | `AWSDataTransfer` `DataTransfer-Out-Bytes` |

Minimum storage duration (30 days) and minimum billable object size (128 KiB) for STANDARD_IA are not in the
Price List; they are documented constants (`DOCUMENTED_MINIMUMS`, citing the
[storage class guide](https://docs.aws.amazon.com/AmazonS3/latest/userguide/storage-class-intro.html)).
GLACIER_IR is not published: its request and retrieval SKUs are missing from most regional offers.

If any download or extraction fails, the AWS refresh fails like any other provider's: the latest
successful extraction stays published, marked as failing. There is no fallback table.
`tests/test_aws_offer.py` checks the committed fixtures (`tests/fixtures/providers/aws_s3.json`,
`tests/fixtures/aws_offers/`) extract to the expected prices; regenerate them from a live fetch when AWS
changes prices. Profile `provenance` records the offer versions and URLs and the SKUs used.

Meters keep the published shape (`storage`, `request_write`, `request_read`, `egress`, `free_operations`, plus
`retrieval` for IA). Storage and egress now carry every Price List tier; estimators price the first tier. The
AWS 100 GB/month account-wide data transfer free tier is not modeled.

## Versioning capability block

Every profile has a top-level `versioning` object. The daemon uses it to price noncurrent versions and delete
markers locally. It is additive: older consumers ignore it. `supported` is always present, and `status` tells
"unsupported" (verified absent) apart from "unverified" (not researched yet). Both carry `supported: false`.

AWS S3 (STANDARD shown; STANDARD_IA has `minimum_storage_duration_days: 30` and
`minimum_billable_object_size_bytes: 131072`):

```json
"versioning": {
  "supported": true,
  "status": "supported",
  "noncurrent_storage_billing": "storage_class_rate",
  "delete_marker_billing": "key_name_bytes",
  "noncurrent_expiration_lifecycle": true,
  "lifecycle_expiration_request_charge": false,
  "minimum_storage_duration_days": 0,
  "minimum_billable_object_size_bytes": 0,
  "irreversible_enable": true,
  "documentation_urls": ["https://docs.aws.amazon.com/AmazonS3/latest/userguide/Versioning.html", "..."],
  "notes": ["Noncurrent versions are billed at the storage rate of their storage class.", "..."]
}
```

Cloudflare R2 (the [S3 API compatibility page](https://developers.cloudflare.com/r2/api/s3/api/) lists
Get/PutBucketVersioning as unimplemented and has no ListObjectVersions):

```json
"versioning": {
  "supported": false,
  "status": "unsupported",
  "reason": "Cloudflare R2 does not implement S3 object versioning (PutBucketVersioning/ListObjectVersions)",
  "documentation_urls": ["https://developers.cloudflare.com/r2/api/s3/api/"],
  "notes": ["..."]
}
```

All other providers publish `{"supported": false, "status": "unverified", "reason": "...", ...}` until
their versioning billing is researched. Consumers should show that as unknown cost, not as "versioning
unavailable".

AWS profiles also map the versioning operations as additive `operation_map` keys, which older daemons never send:
`ListObjectVersions`, `CopyObjectVersion` and `PutBucketVersioning` map to `request_write`; `GetObjectVersion`,
`HeadObjectVersion` and `GetBucketVersioning` map to `request_read`; `DeleteObjectVersion` maps to `free_operations`.
No meter with an existing `meter_type` is added, so older estimators cannot double count.

The block is persisted inside the `price_profile.provenance` JSON (no DDL) and restored by `profile_from_row`,
so it survives refresh, DB and publish. The regenerated `schemas/rating-profile-v1.schema.json` includes
`VersioningCapability`.

The Python estimator accepts an optional usage key `noncurrent_storage_byte_hours` (`{storage_class: byte_hours}`).
For profiles with `supported: true` it is priced at the class's first-tier storage rate, as a `noncurrent_storage`
breakdown line. Otherwise it is reported in `unknowns` and not priced. Inputs without the key are estimated exactly as before.

## Tests

```bash
make test                      # ruff + pytest; DB-backed tests skip without DATABASE_URL
DATABASE_URL=postgresql+psycopg://user:pw@127.0.0.1/throwaway make test
```

Tests never touch the network. Refresh and publish tests run the real CLI against a throwaway SQLite file,
with a fake web (`tests/support.py`) serving the real-page fixtures at each provider's URL through the
real fetch code, so source failures, the latest-successful fallback and expiry are exercised end to end.

Under pytest `.env` is never loaded (`tests/conftest.py`), so DB-backed tests run only against an explicitly
exported `DATABASE_URL`. Point it at a throwaway database, never the shared service database. CI
(`.github/workflows/ci.yml`) runs ruff and the offline tests.

## C++ port (in progress)

The bot is being ported to C++ (vaulthalla-server#547): libraries `pricebot-core` and `pricebot-parse` that the server
consumes as a Meson subproject, and the hosted daemon `vaulthalla-price-bot` with its host-only library `pricebot_host`
(libcurl and OpenSSL; never built as a subproject). The Python package stays the reference until the port replaces it.
Layout: `meson.build`, `include/pricebot/`, `src/`, `tests/unit/` (GoogleTest), `tests/goldens/` (Python reference
output the C++ must reproduce byte for byte), `subprojects/` (hash-pinned wraps; see `THIRD_PARTY.md`).

```bash
meson setup build && meson compile -C build && meson test -C build
.venv/bin/python tests/goldens/regenerate.py --check   # the goldens still match the Python reference
```

Building the daemon needs libcurl and OpenSSL development files (`libcurl4-openssl-dev libssl-dev` on Debian/Ubuntu).

### The daemon's commands

```bash
vaulthalla-price-bot keygen                        # new Ed25519 key pair; never overwrites; private key 0600
vaulthalla-price-bot run                           # the hosted daemon: refresh, publish, wait; SIGTERM stops it
vaulthalla-price-bot refresh --live                # fetch, parse and store every provider; exit 1 if any failed
vaulthalla-price-bot publish --out public/v1       # signed artifacts from the stored state, then validated
vaulthalla-price-bot publish --release             # the same, as a new release under PRICE_BOT_PUBLIC_DIR (as run does)
vaulthalla-price-bot validate public/v1            # against PRICE_BOT_SIGNING_PUBLIC_KEY_PATH or --public-key
vaulthalla-price-bot validate --bundle public/v1/catalog.bundle.json   # a catalog bundle on its own
vaulthalla-price-bot contract                      # the runtime contract, one line of JSON (docs/runtime-contract.md)
vaulthalla-price-bot check-sources --fixture-dir tests/fixtures/providers   # or --live; stores nothing
vaulthalla-price-bot --version
```

`refresh` and `check-sources` take `--provider KEY`. Configuration is the environment (no `.env` file is read):
`PRICE_BOT_STATE_DIR` (default `data/state`), `PRICE_BOT_PUBLIC_DIR` (`public/v1`), `PRICE_BOT_SIGNING_PRIVATE_KEY_PATH`
(`.secrets/ed25519.key`), `PRICE_BOT_SIGNING_PUBLIC_KEY_PATH` (`.secrets/ed25519.pub`), `PRICE_BOT_LIVE`,
`PRICE_BOT_REFRESH_INTERVAL` (`run`: seconds or `90m`/`24h`/`2d`, default `24h`, 15 minutes to 48 hours, each wait
jittered by up to 10%) and `TMPDIR` (AWS downloads; default `<state>/scratch`). `run`, `refresh` and `publish` hold an
exclusive lock on `<state>/vaulthalla-price-bot.lock`; a second one fails at once. For a supervising process (Vaulthalla
Server's watchdog) there are also `PRICE_BOT_PROVIDERS` (the live providers to fetch and publish) and
`PRICE_BOT_SIGNING_PRIVATE_KEY_FD` (the key through an inherited descriptor); `docs/runtime-contract.md` is the
normative contract, exit codes and `health.json` included.

`run` opens no listener. It refreshes every provider, publishes, writes `health.json` and waits, until SIGTERM or
SIGINT. On start it refreshes at once when no refresh is recorded or the latest is a full interval old; otherwise it
publishes from the stored state at once and waits out the remainder. It republishes after every refresh, even when every
source failed, so `expires_at` keeps moving while it runs. Each publish is written whole into
`<public>/releases/<UTC timestamp>/`, validated, and served by atomically repointing the `<public>/current` symlink (the
newest three are kept), so a reader never sees a manifest that disagrees with its signature. `<public>/health.json`
(format in `include/pricebot/daemon.hpp`) reports the contract, version, commit and `pid`, `started_at`, `updated_at`,
`last_refresh_at`, `last_publish_at`, `expires_at`, `next_refresh_at`, an overall `status` (`starting` before anything
is served, `ok`, `degraded` while some source fails, `failing` when nothing could be published), each provider's status, `retrieved_at` and `failing_since`, and the `sandbox` in force. Refresh,
fallback, freshness and expiry follow the sections above, with no database: each provider's latest successful profiles,
fetch time, payload and latest attempt live in `state/<provider>.json` (format in `include/pricebot/state.hpp`),
replaced atomically. Only the compiled-in source URLs are ever fetched. The AWS offers are trimmed by a streaming pass
(`include/pricebot/aws_offers.hpp`) that never holds a raw offer file in memory.

`run`, `refresh` and `check-sources` confine themselves before their first request (Linux only; normative text in
`docs/runtime-contract.md`, "Confinement"; code in `include/pricebot/host/sandbox.hpp`): `PR_SET_NO_NEW_PRIVS`, a
Landlock ruleset that allows writing only beneath the state, public and `TMPDIR` directories and reading only the
resolver files and CA certificates besides (on kernels with Landlock ABI 4, Linux 6.7 and later, also TCP connect only
to ports 443 and 53), and a seccomp filter that refuses exec, new processes, namespaces, unix sockets, anything touching
other processes, and changes to any file's mode, owner, extended attributes or times. A command that cannot confine
itself fetches nothing: `run` exits 77, the others 1. Builds for other systems report `"sandbox":"none"` in `contract`
and cannot run these commands. Under systemd, the unit's own `SystemCallFilter=` must allow `@sandbox` (both shipped
units do).

`publish` writes what the Python publisher writes, byte for byte for the same state and clock (signatures too), less
two parts the server never reads: `catalog/full.json.zst` (and the manifest's `full_catalog`) and `schemas/` (and the
manifest's `schemas`). It adds `public-key.pem` and `catalog.bundle.json` (every other file in one, served at
`GET /v1/catalog.bundle.json`; a container with no signature of its own, verified file by file), and removes profile
files an earlier publish wrote that the new manifest no longer lists. `tests/goldens/keys/TEST-ONLY-ed25519.*` is a test key derived from a public seed: never use
it for anything else.

## Accuracy caveats

Profiles exclude taxes, enterprise discounts, promotional credits, account-wide usage outside Vaulthalla, private contracts, destination-specific egress exceptions, and invoice rounding that cannot be derived from Vaulthalla metrics.

Confidence is lower for HTML-only sources and manual profiles. Self-host providers require operator-supplied infrastructure pricing.

## License

Copyright (C) 2025-2026 Valkyrian Labs LLC. Licensed under the GNU Affero General Public License, version 3 or
later (AGPL-3.0-or-later); see `LICENSE` and `NOTICE`. "Vaulthalla" and "Valkyrian Labs" are trademarks of
Valkyrian Labs LLC.
