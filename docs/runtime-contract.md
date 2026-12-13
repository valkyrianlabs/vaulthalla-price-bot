# Runtime contract, version 1

What a process that supervises `vaulthalla-price-bot` may rely on: Vaulthalla Server's watchdog, systemd, or anyone
else. It holds for a standalone instance as well. "Must" binds the price bot or the supervisor as stated; everything
not written here is not part of the contract. Constants live in `include/pricebot/contract.hpp`.

## 1. Discovery

`vaulthalla-price-bot contract` prints one line of JSON and exits 0. It reads no environment, takes no lock and makes no
request:

```json
{"artifact_format":"1.0","bundle":"1.0","commands":["run","refresh","publish","validate","check-sources","keygen","contract"],"commit":"<hex>","contract":1,"sandbox":"landlock+seccomp","version":"0.1.0"}
```

- `contract`: this document's version. It changes only on an incompatible change (section 9).
- `artifact_format`: the `schema_version` of `manifest.json` and every profile. `bundle`: that of `catalog.bundle.json`.
- `commit` is `null` when the build was not told its commit.
- `sandbox`: `landlock+seccomp` for a Linux build, which confines itself (section 8); `none` for any other build, which
  cannot, and whose `run` therefore always exits 77.

A supervisor must run `contract` before `run` and must not start `run` from an executable whose `contract` it does not
implement, or whose `contract` command fails. It should not start `run` from one whose `sandbox` is `none`.

## 2. Configuration

Only the environment is read (no `.env` file, no configuration file):

| Variable | Meaning |
| --- | --- |
| `PRICE_BOT_STATE_DIR` | State files and the instance lock (default `data/state`). |
| `PRICE_BOT_PUBLIC_DIR` | `releases/`, `current` and `health.json` (default `public/v1`). |
| `PRICE_BOT_PROVIDERS` | Provider coverage, below. |
| `PRICE_BOT_SIGNING_PRIVATE_KEY_PATH` | The Ed25519 private key, unencrypted PKCS#8 PEM. |
| `PRICE_BOT_SIGNING_PRIVATE_KEY_FD` | The same key, read from this inherited file descriptor. |
| `PRICE_BOT_SIGNING_PUBLIC_KEY_PATH` | Optional. When set, the private key must be its private half. |
| `PRICE_BOT_REFRESH_INTERVAL` | `run`'s refresh interval: seconds, or `90m`, `24h`, `2d`; 15 minutes to 48 hours (default 24 h). |
| `TMPDIR` | AWS offer downloads (default `<state>/scratch`). |

**Signing key.** At most one of `PRICE_BOT_SIGNING_PRIVATE_KEY_PATH` and `PRICE_BOT_SIGNING_PRIVATE_KEY_FD` may be set
(neither: `.secrets/ed25519.key`, for a standalone instance; a managed run sets one). The descriptor is read to its end
once, at start, at most 64 KiB, and closed whether or not it held a usable key; the bytes read are wiped once parsed.
Pass the read end of a pipe or a file opened read-only, without close-on-exec. The public key is derived from the
private key and written into every release as `public-key.pem`.

**Provider coverage.** `PRICE_BOT_PROVIDERS` is a comma-separated list of provider ids (`aws-s3`, `cloudflare-r2`,
`wasabi`, `backblaze-b2`, `digitalocean-spaces`, `storj`, `minio`, `ceph`, `other`), spaces around an id allowed.
- Unset: every provider (the hosted instance).
- Set: `run` and `refresh --live` fetch only the live providers listed, and `run` and `publish` publish only those.
  The manual providers (`minio`, `ceph`, `other`) fetch nothing and are always published.
- Set and empty: the manual providers only; nothing is fetched.
- An unknown id or an empty item is a configuration error.
- A provider dropped from the list keeps its last successful profiles in the state directory; they are not published
  while it is left out, and are published again (and refreshed when due) once it is back.

The bot fetches only its compiled-in pricing URLs.

## 3. Starting and stopping `run`

`run` opens no listener and writes only under the state directory, the public directory and `TMPDIR`. Every file it
writes is replaced atomically; a release becomes visible only when `current` is repointed to a complete, validated
release. Before its first request it confines itself (section 8), or exits 77.

SIGTERM and SIGINT stop `run` within 5 seconds, also in the middle of a download, and it then exits 0. A download cut
short by the stop is not recorded as the source's failure, and nothing half-published becomes visible. A supervisor
sends SIGTERM and may send SIGKILL after 10 seconds; SIGKILL loses nothing already published.

## 4. Exit status of `run`

| Status | Meaning | Supervisor |
| --- | --- | --- |
| 0 | Stopped by SIGTERM or SIGINT. | Restart only if it did not ask for the stop. |
| 64 | Usage error (unknown option or argument). | Do not restart this executable with these arguments. |
| 75 | Another process holds the state directory's lock. | Do not restart at once; back off (minutes), report it. |
| 77 | Cannot confine itself (section 8): no Landlock, or the confinement failed. Nothing was fetched. | Do not restart until the executable or the host changes; report it. |
| 78 | Configuration error: bad environment, unreadable or mismatched key, unknown provider. | Do not restart until the configuration or executable changes; report it. |
| other | A crash. | Restart with a capped backoff. |

A supervisor must not restart in a loop on 64, 77 or 78.

The other commands keep their own codes: 0 success; 1 failure (a provider failed in `refresh`, after the ones that
worked were saved; a source failed to parse in `check-sources`; `publish`, `validate` or `keygen` failed; a
configuration error; the lock is held; `refresh` or `check-sources` cannot confine itself); 2 a usage error, including an unknown `--provider` or one `PRICE_BOT_PROVIDERS`
leaves out, and `refresh` without `--live` or `PRICE_BOT_LIVE=1`.

## 5. One instance per state directory

`run`, `refresh` and `publish` hold an exclusive `flock` on `<state>/vaulthalla-price-bot.lock` for as long as they
run; the kernel releases it when the process ends, so there is never a stale lock. A second process on the same state
directory is refused at once (`run`: exit 75). A standalone unit and a managed run must therefore use different state
directories, and different public directories; the lock, not a convention, is what refuses the second one.

## 6. Liveness: `health.json`

`run` replaces `<public>/health.json` atomically right after start (before the first refresh), after every cycle, and
at least once per refresh interval while it waits:

```json
{"commit":null,"contract":1,"expires_at":"...","format":"vaulthalla.price-bot.health.v1","last_publish_at":"...",
 "last_refresh_at":"...","next_refresh_at":"...","pid":1234,"providers":{"storj":{"failing_since":null,
 "retrieved_at":"...","status":"ok"}},"sandbox":{"landlock_abi":4,"network_rules":true,"seccomp":true},
 "service":"vaulthalla-price-bot","started_at":"...","status":"ok","updated_at":"...","version":"0.1.0"}
```

- `pid` is the writing process: a supervisor checks it against its child to tell a fresh file from one an earlier
  process left behind. `contract` is this document's version.
- `status`: `starting` (no cycle finished yet and no release from an earlier run is served), `ok`, `degraded` (published,
  but some covered provider's latest attempt failed), `failing` (the latest cycle could not publish).
- `providers` lists the covered live providers and the manual ones: `status` `ok`, `failing`, `never_fetched` or
  `manual`, with `retrieved_at` and `failing_since`.
- `sandbox` is the confinement in force (section 8): `landlock_abi`, the kernel's Landlock ABI; `network_rules`, whether
  Landlock's TCP rules are applied (ABI 4 or later); `seccomp`, whether the filter is installed. A running `run` is
  always confined, so `seccomp` is `true` and `landlock_abi` at least 1.
- Times are ISO 8601 UTC, whole seconds. The file holds no error text, paths or secrets.

A refresh with every retry exhausted can take up to about three hours (ten AWS offers at 300 s, three attempts each),
during which the file is not rewritten. A supervisor should consider `run` hung when it is alive and `updated_at` is
older than the refresh interval plus three hours.

## 7. Artifacts

`<public>/current` points at `releases/<UTC timestamp>/`, which holds `manifest.json`, `manifest.json.sig`,
`profiles/<provider>/<region>/<class>.json` and `.json.sig` for every profile, `public-key.pem` and
`catalog.bundle.json`. Every profile and the manifest expire 72 hours after the publish that wrote them.

`catalog.bundle.json` (served as `GET /v1/catalog.bundle.json`) holds every file of the release except itself and
`public-key.pem`, as an object of relative path to the file's exact bytes as a JSON string:

```json
{"files":{"manifest.json":"...","manifest.json.sig":"...","profiles/aws-s3/us-east-1/standard.json":"...", "...":"..."},
 "kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0"}
```

It is a container, not a trust object, and has no signature of its own. A consumer:
1. refuses a bundle over 16 MiB, or one that is not exactly this shape (only `files`, `kind` and `schema_version`; every
   value a string; every key a plain relative path);
2. verifies `manifest.json` against `manifest.json.sig` with the publisher key it pins (never `public-key.pem`);
3. for every profile the manifest lists, requires the file and its signature in the bundle, its sha256 equal to the
   manifest's, and its signature valid under the exact Ed25519 PEM in the authenticated manifest's
   `profile_signing_key`. The daemon generates this key in memory for each publication. Only manifests
   without that field use the manifest signer directly for profiles. A profile key cannot authorize a manifest
   or any other generation.
4. refuses any file in the bundle that the manifest does not list.

`vaulthalla-price-bot validate --bundle FILE --public-key PEM` does exactly this; `validate DIR` also checks that a
directory's bundle holds exactly its files, byte for byte. A relay forwards the bundle's bytes unchanged and never
re-signs anything.

## 8. Confinement

`run`, `refresh` and `check-sources` fetch provider pages and parse them, so each confines itself before its first
request or parse: after the environment is parsed, the signing key read (and its descriptor closed), the state
directory's lock taken and the state, public and `TMPDIR` directories created, and before any thread starts. A command
that cannot confine itself makes no request at all: `run` exits 77, the others 1. There is no switch to turn it off and
no warning-only mode. `publish`, `validate`, `keygen` and `contract` fetch nothing and parse no pricing page; they are
not confined.

The confinement, on Linux:
- `PR_SET_NO_NEW_PRIVS`.
- **Landlock**, every filesystem right the kernel's ABI knows: read and write beneath the state directory, the public
  directory and `TMPDIR` (`check-sources --fixture-dir`: that directory, read-only); read-only `/etc/nsswitch.conf`,
  `/etc/hosts`, `/etc/host.conf`, `/etc/gai.conf`, the resolver configuration (`/etc/resolv.conf`, or the directory of
  its symlink target, such as `/run/systemd/resolve`), and libcurl's CA bundle (its directory) and CA directory;
  nothing anywhere else, and nothing may be executed. With Landlock ABI 4 or later (Linux 6.7) also TCP: connect only
  to ports 443 and 53 (DNS over TCP), never bind; on an older ABI the filesystem rules still apply and `health.json`
  reports the network rules as not applied. With ABI 6 or later, abstract unix sockets and signals are scoped to the
  process.
- **seccomp**, on every thread: no `execve`, no new processes (threads only), no namespaces, mounts, `ptrace`, other
  processes' memory, `bpf`, keyrings, kernel modules, `kexec`, `perf_event_open`, `userfaultfd`, `io_uring`, file
  handles, SysV IPC, POSIX message queues or `memfd_create`; signals, priorities and resource limits only for the
  process itself; no input pushed into a terminal; no change to any file's mode, owner, extended attributes or times,
  and no truncation by path (Landlock governs opening a file, not these; modes are set when the bot creates a file);
  no socket but TCP and UDP over IPv4 and IPv6 (no unix sockets, so no local service is reachable), and nothing
  listens.

Confinement protects everything outside the bot, not the bot itself: UDP to any address stays open (the resolver needs
it) and HTTPS to any address is its job, so a compromised parser could still send out the signing key the process holds
in memory, or alter its own state and published files.

Nothing a supervisor sets may depend on more than that: the bot reaches no proxy except one on port 443,
resolves names through the `dns` source of `nsswitch.conf` (modules that need a unix socket, such as `resolve`, are
found unavailable and skipped), and cannot run helpers. It needs Linux with Landlock enabled (`CONFIG_SECURITY_LANDLOCK`
and `landlock` in the active LSMs, as on Ubuntu 24.04) and a supervisor whose own system call filter allows
`landlock_create_ruleset`, `landlock_add_rule`, `landlock_restrict_self` and `seccomp` (systemd: `@sandbox`, which
`@system-service` leaves out).

## 9. Compatibility

The contract number changes when a command, variable, exit status or `health.json` field named here is removed or
changes meaning, or when the artifact or bundle format changes incompatibly. Adding an optional variable, a command or
a `health.json` field does not change it: readers ignore fields they do not know. The bundle's shape is fixed for
`schema_version` `1.0`; any change to it is a new `schema_version`.
