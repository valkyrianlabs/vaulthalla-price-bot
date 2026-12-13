<!-- vl-release:generated-local -- regenerate with `vlr install-local-skill` after changing release.toml; local edits are overwritten -->
# Vaulthalla Price Bot: release specifics

Generated from this repository's `release.toml`. The general workflow is in `SKILL.md`;
this file says how it applies here.

## Files

| Purpose | Path |
|---|---|
| Release contract | `release.toml` |
| Staged changelog (keep current) | `.release/CHANGELOG_NEXT.md` |
| Staged release notes (keep current) | `.release/RELEASE_NOTES_NEXT.md` |
| Published release notes (do not edit) | `RELEASE_NOTES.md` |
| Published Debian changelog (do not edit) | `debian/changelog` |

## Versions

- Canonical: `VERSION`
- Kept in sync by `vlr version …`: `meson.build` (meson), `pyproject.toml` (pyproject), `price_bot/__init__.py` (regex), `price_bot/api/main.py` (regex), `tests/unit/test_dependencies.cpp` (regex)
- Tags: `vX.Y.Z` on branch `main`; GitHub release title: `vX.Y.Z — <title>`

## Release channels

- **Debian packages** (built by `vlr build-deb` from `debian/`, revision 1):
  - `vaulthalla-price-bot`: architecture `amd64`; must ship `usr/bin/vaulthalla-price-bot`, `usr/lib/systemd/system/vaulthalla-price-bot.service`, `usr/lib/systemd/system/vaulthalla-price-bot-key.service`, `usr/lib/vaulthalla-price-bot/provision-key`, `etc/needrestart/conf.d/50-vaulthalla-price-bot.conf`, `usr/share/doc/vaulthalla-price-bot/copyright`; must never ship `etc/systemd/*`, `lib/systemd/*`, `usr/lib/systemd/system/*.socket`, `usr/lib/systemd/system/*.timer`, `usr/lib/systemd/system/*.path`, `etc/vaulthalla-price-bot/*`, `usr/share/doc/vaulthalla-price-bot/examples/*.key`, `usr/share/doc/vaulthalla-price-bot/examples/*.pub`, `var/*`, `srv/*`, `usr/include/*`, `usr/lib/*.a`, `usr/lib/*/*.a`, `usr/lib/*/pkgconfig/*`, `usr/lib/pkgconfig/*`, `usr/share/pkgconfig/*`, `usr/lib/python3/*`; ships byte-identical copies of `debian/vaulthalla-price-bot.service`
  - pre-build: `sh -c git rev-parse HEAD > .release-commit`
- **APT**: https://apt.valkyrianlabs.com (suite `stable`, components main), published by release CI with `vlr publish-deb`
- **Signed checksums**: `vlr sign` signs `SHA256SUMS` (minisign-ed25519) with the key in `RELEASE_SIGNING_KEY` (release CI's signing job only); `vlr github-release` refuses to publish unless the signature verifies with a trusted key (pinned: `8AFA8F425EA5D71E`). Never commit or log a private key; rotation: `vlr help signing`

## Before considering substantial work complete

```sh
vlr check
```
