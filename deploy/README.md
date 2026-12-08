# Deploying the hosted price bot

> **The Debian package `vaulthalla-price-bot` is the supported way to install the price bot** (README, "Install";
> packaging in `debian/`, released by `.github/workflows/release.yml`). Its unit runs `/usr/bin/vaulthalla-price-bot`
> with the same user, paths, key and hardening as the unit here. The CI deploy described below (a binary under
> `/srv/vaulthalla-price-bot/current`, `systemd/vaulthalla-price-bot.service`, `ci-deploy.sh`) is transitional: it
> keeps the hosted instance running until that instance installs the published package. Until then, a unit in
> `/etc/systemd/system/` (this one) takes precedence over the packaged `/usr/lib/systemd/system/` unit of the same name.

The C++ daemon `vaulthalla-price-bot run` behind `storage-rates-api.vaulthalla.cloud`. It is only for Valkyrian Labs'
central instance; self-hosting nodes will run the price bot libraries inside the server instead
(vaulthalla-server#547). Ubuntu 24.04 with `g++-14`, `meson` (1.3.2 or later), `ninja`, `libcurl4-openssl-dev`,
`libssl-dev`, `python3`, nginx and certbot.

| What | Where |
| --- | --- |
| Binary (one per release, written by CI) | `/srv/vaulthalla-price-bot/releases/<UTC timestamp>/bin/vaulthalla-price-bot` |
| Release being run | `/srv/vaulthalla-price-bot/current` → `releases/<...>` |
| Unit | `vaulthalla-price-bot.service` (`systemd/vaulthalla-price-bot.service`), user `vaulthalla-price-bot` |
| Signing key | `/etc/vaulthalla-price-bot/signing.key` (root, 0600; handed to the unit with `LoadCredential=`) |
| Public key | `/etc/vaulthalla-price-bot/signing.pub` (0644) |
| State (per-provider files, lock, AWS scratch) | `/var/lib/vaulthalla-price-bot/state/` (0700) |
| Published files | `/var/lib/vaulthalla-price-bot/public/`: `releases/<UTC timestamp>/`, `current` → `releases/<...>`, `health.json` |
| Vhost | `nginx/vaulthalla-price-bot.conf`, static only |

The daemon opens no listener. Every 24 hours (±10%) it refreshes every provider, publishes the signed artifacts as a
new release under `public/releases/`, points `public/current` at it, and rewrites `public/health.json`; nginx serves
them. A restart publishes again at once from the stored state, and refreshes at once only if the last refresh is a full
interval old. Logs go to the journal: `journalctl -u vaulthalla-price-bot`.

The host's configuration (the user, the unit, the vhost, the `ci-host` allowlist entry, directory ownership) is
captured in the private infra repository: a change made on the host needs the matching change there, and a change to
the unit or vhost here needs the host updated by hand (CI never installs either).

## One-time host setup

Run as an administrator, in this order. Nothing here is secret except the private key, which never leaves the host.

1. Create the system user (no shell, no home):

   ```bash
   sudo adduser --system --group --no-create-home --home /nonexistent --shell /usr/sbin/nologin vaulthalla-price-bot
   ```

2. Create the configuration directory:

   ```bash
   sudo install -d -o root -g root -m 0755 /etc/vaulthalla-price-bot
   ```

3. Generate the signing key pair there. Until CI has deployed a binary, build one from this repository first
   (`meson setup build --buildtype=release && meson compile -C build`):

   ```bash
   sudo env PRICE_BOT_SIGNING_PRIVATE_KEY_PATH=/etc/vaulthalla-price-bot/signing.key \
            PRICE_BOT_SIGNING_PUBLIC_KEY_PATH=/etc/vaulthalla-price-bot/signing.pub \
            ./build/vaulthalla-price-bot keygen
   sudo chown root:root /etc/vaulthalla-price-bot/signing.key /etc/vaulthalla-price-bot/signing.pub
   sudo chmod 0600 /etc/vaulthalla-price-bot/signing.key
   sudo chmod 0644 /etc/vaulthalla-price-bot/signing.pub
   ```

   `keygen` never overwrites an existing key. The public key is what the server pins.

4. Install and enable the unit (it starts with the first deploy, once `current` exists):

   ```bash
   sudo install -m 0644 deploy/systemd/vaulthalla-price-bot.service /etc/systemd/system/
   sudo systemd-analyze verify /etc/systemd/system/vaulthalla-price-bot.service
   sudo systemctl daemon-reload
   sudo systemctl enable vaulthalla-price-bot.service
   ```

   Before the first deploy `systemd-analyze verify` reports only that the binary under `current` does not exist yet.

5. Allow CI to restart it: add the line `vaulthalla-price-bot` to `/etc/ci-host/services`.

6. Create the release directory, owned by the deploy runner and readable by the service user:

   ```bash
   sudo install -d -o gh-runner -g deploy -m 2775 /srv/vaulthalla-price-bot
   sudo install -d -o gh-runner -g deploy -m 2775 /srv/vaulthalla-price-bot/releases
   ```

7. Install the vhost (`server_name storage-rates-api.vaulthalla.cloud`). If the certificate does not exist yet, issue
   it first with `sudo certbot certonly --nginx -d storage-rates-api.vaulthalla.cloud`; the file already carries the
   lines certbot manages.

   ```bash
   sudo install -m 0644 deploy/nginx/vaulthalla-price-bot.conf /etc/nginx/sites-available/
   sudo ln -sfn /etc/nginx/sites-available/vaulthalla-price-bot.conf /etc/nginx/sites-enabled/vaulthalla-price-bot.conf
   ```

8. Check the configuration: `sudo nginx -t`.

9. Reload nginx: `sudo systemctl reload nginx`.

Then trigger the first deploy (push to `main`, or run the `deploy` workflow by hand). `/health`, the manifest and the
public key answer 404 until the daemon's first cycle has published.

## What CI does

`.github/workflows/deploy.yml` runs on a push to `main` that touches the C++ sources, `include/`, the Meson files,
`subprojects/`, `deploy/` or the workflow (and by hand), one run at a time, on the VPS deploy runner. It builds a release
build with `gcc-14` (`-Dcommit=<sha>`, so `--version` and `health.json` name the commit), with two compile jobs under
`nice`, runs the unit tests, then `deploy/ci-deploy.sh`:

1. stages the binary as `/srv/vaulthalla-price-bot/releases/<UTC timestamp>/bin/vaulthalla-price-bot` (0755);
2. points `/srv/vaulthalla-price-bot/current` at it with one atomic rename, remembering the previous target;
3. restarts the unit with `sudo -n /usr/local/sbin/ci-host service restart vaulthalla-price-bot`;
4. waits up to five minutes (a first start refreshes live) for `public/health.json` to report this build's version and
   commit, a `started_at` after the restart, and status `ok` or `degraded`; then runs the new binary's `validate` on
   `public/current` against `/etc/vaulthalla-price-bot/signing.pub`;
5. keeps the newest five releases.

If step 4 fails, `current` goes back to the previous release, the unit is restarted on it and the job fails. With no
previous release (the first deploy) the new one stays in place and the job fails. A failed build or test never reaches
step 2.

## Rolling back

Push a revert commit to `main`: CI builds and deploys it like any other. Never repoint `current` or restart by hand
outside CI except to recover a host CI cannot reach.

## Rotating the signing key

The server pins the public key, so a rotation is a coordinated change: ship the new public key to the server (as an
additional trusted key) before the bot signs with it, and drop the old one only after every artifact signed with it has
expired (72 hours).

1. Generate the new pair beside the old one, as in setup step 3, into `/etc/vaulthalla-price-bot/signing.key.new` and
   `signing.pub.new`.
2. Release the server with the new public key trusted alongside the old.
3. Replace the key files and restart, which publishes at once with the new key:

   ```bash
   sudo mv /etc/vaulthalla-price-bot/signing.key.new /etc/vaulthalla-price-bot/signing.key
   sudo mv /etc/vaulthalla-price-bot/signing.pub.new /etc/vaulthalla-price-bot/signing.pub
   sudo systemctl restart vaulthalla-price-bot
   ```

4. Check `journalctl -u vaulthalla-price-bot` and `/health`, and that
   `curl -s https://storage-rates-api.vaulthalla.cloud/v1/public-key` is the new key.
5. After 72 hours, release the server without the old key, and destroy the old private key.

## Running commands by hand

`run`, `refresh` and `publish` take an exclusive lock on `state/vaulthalla-price-bot.lock`, so while the unit runs a
hand-run `refresh` or `publish` fails at once instead of interleaving with it. To republish, restart the unit. Reading
commands work any time:

```bash
/srv/vaulthalla-price-bot/current/bin/vaulthalla-price-bot validate /var/lib/vaulthalla-price-bot/public/current \
    --public-key /etc/vaulthalla-price-bot/signing.pub
/srv/vaulthalla-price-bot/current/bin/vaulthalla-price-bot check-sources --live --provider wasabi
```

## Request logging

The vhost keeps no request log (`access_log off`, on the HTTPS server and on the port-80 redirect), does not log
missing files, and writes its error log at `crit` only. That is what this configuration does, and anyone can read it
here; it is an operational assurance, not something a client can verify remotely.
