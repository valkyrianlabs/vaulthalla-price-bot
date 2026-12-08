- Package the daemon as vaulthalla-price-bot: /usr/bin/vaulthalla-price-bot and
  /usr/lib/systemd/system/vaulthalla-price-bot.service, neither enabled nor
  started on install or upgrade, and not restarted by needrestart.
- Create the system user vaulthalla-price-bot in postinst when absent; purge
  removes /var/lib/vaulthalla-price-bot and never /etc/vaulthalla-price-bot.
- Build the wraps from archives committed under subprojects/packagecache/
  (--wrap-mode=nodownload) with -O3, hardening and reproducible build flags;
  run the unit tests during the build.
