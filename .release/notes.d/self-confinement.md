## The bot confines itself before it fetches anything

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
