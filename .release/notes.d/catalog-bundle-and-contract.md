## One catalog download and a runtime contract

- Every publish also writes `catalog.bundle.json`: the manifest, every price profile and their signatures in one file,
  the same for every consumer. It is a container, not a new trust object: a consumer unpacks it and verifies each file
  as before. `vaulthalla-price-bot validate --bundle FILE --public-key PEM` checks one on its own.
- `vaulthalla-price-bot contract` prints the runtime contract a supervisor relies on (`docs/runtime-contract.md`):
  commands, environment, exit statuses and the fields of `health.json`.
- `PRICE_BOT_PROVIDERS` limits which live providers a run fetches and publishes, and
  `PRICE_BOT_SIGNING_PRIVATE_KEY_FD` delivers the signing key through an inherited file descriptor.
- `run` exits 64 for a usage error, 75 when another process holds the state directory and 78 for a configuration
  error. The systemd units no longer restart after 64 or 78.
- `PRICE_BOT_SIGNING_PUBLIC_KEY_PATH` naming a file that cannot be read now refuses to start instead of being ignored.
- A stalled download no longer delays a stop: the bot exits within seconds of SIGTERM.
