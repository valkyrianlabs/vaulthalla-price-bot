## Packaging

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
