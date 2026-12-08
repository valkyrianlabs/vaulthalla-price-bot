# Vaulthalla Price Bot release notes

<!-- vl-release:entry version=0.1.0 -->
## 0.1.0 — The price bot as a Debian package

_Released 2026-12-08_

### One catalog download and a runtime contract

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

### Packaging

The price bot now ships as its own Debian package, `vaulthalla-price-bot`, from the Valkyrian Labs APT repository,
released independently of Vaulthalla Server:

```bash
sudo apt install vaulthalla-price-bot
```

- It installs `/usr/bin/vaulthalla-price-bot` and the systemd unit `vaulthalla-price-bot.service`, and creates the
  system user `vaulthalla-price-bot`.
- Installing or upgrading starts nothing, enables nothing and restarts nothing: you enable the unit to run the bot
  standalone, or a Vaulthalla Server manages it. No maintainer script creates a key or contacts the network.
- The packaged unit runs the bot with the same hardening as the hosted instance, keeps its state in
  `/var/lib/vaulthalla-price-bot` and reads its signing key from `/etc/vaulthalla-price-bot/signing.key` through
  systemd credentials. `/usr/share/doc/vaulthalla-price-bot/README.Debian` explains the setup; an example nginx vhost
  is under `examples/`.
- Purging the package deletes the state directory, never the signing key.
- Gumbo, PCRE2 and nlohmann/json are built in statically from hash-pinned archives in the source tree: the package
  build downloads nothing. Each release carries the package, `SHA256SUMS` and its minisign signature.

### The bot confines itself before it fetches anything

- `run`, `refresh` and `check-sources` download provider pricing pages and parse them, so each now confines itself
  first, on Linux: a Landlock ruleset lets it write only under its state, public and `TMPDIR` directories and read
  only the resolver files and CA certificates besides; on kernels with Landlock ABI 4 (Linux 6.7 and later) it can open
  TCP connections only to ports 443 and 53 and never listen; and a seccomp filter refuses running programs, starting
  processes, unix sockets, anything that reaches into another process, and any change to a file's permissions,
  owner, extended attributes or times. A bug in a parser can no longer read or tamper with the data of the process
  that supervises the bot. It does not protect the bot's own signing key and published files: the bot still talks
  HTTPS and DNS to the internet.
- There is no switch to turn it off. Where it cannot confine itself (a kernel without Landlock, or a supervisor whose
  system call filter blocks it), `run` exits with the new status 77 without making a request, and `refresh` and
  `check-sources` exit 1. A supervisor must not restart it on 77 until the executable or the host changes.
- `contract` reports `"sandbox":"landlock+seccomp"` (`"none"` on builds for other systems, which cannot run these
  commands), and `health.json` has a `sandbox` object: the Landlock ABI, whether its network rules apply, and whether
  the seccomp filter is on.
- The systemd units allow the system calls this needs (`SystemCallFilter=@sandbox`) and are not restarted after 77.
  An installed copy of the unit must be updated before running this version, or the bot exits 77.
