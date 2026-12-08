- run, refresh and check-sources confine themselves before their first
  request: PR_SET_NO_NEW_PRIVS, Landlock (writes only under the state, public
  and TMPDIR directories; TCP connect only to 443 and 53 on ABI 4) and a
  seccomp filter (no exec, processes, unix sockets, other processes, or
  chmod/chown/xattr/utimes on any file).
- run exits 77 when it cannot confine itself; contract reports "sandbox" and
  health.json a sandbox object.
- Units: SystemCallFilter=@sandbox, RestartPreventExitStatus=64 77 78.
