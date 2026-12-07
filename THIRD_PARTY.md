# Third-party code in the C++ price bot

Every dependency is a Meson wrap under `subprojects/`, pinned by the SHA-256 of its source archive (and of WrapDB's
build-file patch where one is used); Meson refuses an archive whose hash differs. Nothing is taken from the host: the
libraries are built from those archives and linked statically, and the headers are header-only, so a consumer of
`pricebot-core` / `pricebot-parse` (the server) gains no runtime package dependency. The archives are downloaded at
setup into `subprojects/packagecache/` (not committed).

Licences were read from each project's own licence file in the pinned archive, not from metadata. All are compatible
with distributing the price bot inside the server under AGPL-3.0-or-later (Apache-2.0 is compatible with the GPL
version 3 family; BSD and MIT licences are compatible with every GPL version).

| Dependency | Version | Licence (verified from) | Used for | Linked into |
| --- | --- | --- | --- | --- |
| [Gumbo](https://codeberg.org/gumbo-parser/gumbo-parser), the maintained fork | 0.14.1 | Apache-2.0 (`doc/COPYING`, full Apache 2.0 text; every source file's header). `src/utf8.c` also carries Bjoern Hoehrmann's MIT-licensed UTF-8 decoder, notice in that file. | Parsing provider pricing pages (HTML5 tree construction) | `pricebot-parse`, static |
| [PCRE2](https://github.com/PCRE2Project/pcre2) | 10.49 | BSD-3-Clause WITH PCRE2-exception (`LICENCE.md`). The JIT's separately licensed sljit code is not compiled (JIT disabled). | Regular expressions over page text: the reference's patterns use lazy quantifiers and lookarounds that `std::regex` handles poorly and differently per standard library | `pricebot-parse`, static |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.12.0 | MIT (`LICENSE.MIT`; SPDX header in `json.hpp`) | JSON parsing (through its SAX interface) and the in-memory document; serialization is our own (`src/core/json.cpp`) | header-only |
| [GoogleTest](https://github.com/google/googletest) | 1.18.0 | BSD-3-Clause (`LICENSE`) | Unit tests only; never built when the price bot is a subproject | tests only |

## Wrap details

| Wrap | Source archive | Build files |
| --- | --- | --- |
| `gumbo-parser.wrap` | Codeberg tag archive `0.14.1.tar.gz` | Our own, `subprojects/packagefiles/gumbo-parser/meson.build`: upstream's builds the library but declares no dependency object. WrapDB has only 0.12.1, which lacks the 0.14.x use-after-free fixes. Codeberg publishes no release asset for the tag, so the URL is the generated tag archive; it was fetched twice with the same hash, and a regenerated archive would fail the hash check rather than build. |
| `pcre2.wrap` | Upstream release `pcre2-10.49.tar.bz2` | WrapDB `pcre2_10.49-1` (MIT, The Meson development team, `LICENSE.build`) |
| `nlohmann_json.wrap` | Upstream release asset `include.zip` | WrapDB `nlohmann_json_3.12.0-1` (no patch needed) |
| `gtest.wrap` | Upstream tag archive `v1.18.0.tar.gz` | WrapDB `gtest_1.18.0-1` (MIT, The Meson development team, `LICENSE.build`) |

## Build choices

- **Static, hidden.** PCRE2 and Gumbo build with `default_library=static`; Gumbo's symbols are hidden.
- **PCRE2 without JIT** (`jit=disabled`): no executable memory in the server process or the sandboxed parse helper.
  `pcre2grep` and PCRE2's tests are not built. The WrapDB build always compiles the 16- and 32-bit and POSIX libraries
  too; only `libpcre2-8` is linked.
- **Pinned, not discovered.** PCRE2 and Gumbo are taken with `subproject()`, so even inside another project a host's
  shared `libpcre2-8` (Homebrew's has JIT) is never picked up. nlohmann/json goes through `dependency()` so that the
  server's own copy (its `meson.override_dependency('nlohmann_json')`, the same 3.12.0) is used when it consumes the
  price bot; in a top-level build `force_fallback_for` makes it the wrap.
- **Warnings.** Third-party sources build at warning level 1 (`-Wall`) and their headers are system headers; the
  project's own code builds at warning level 3 with no warnings.
- **Offline builds** (the server's Debian build uses `--wrap-mode=nodownload`) need the archives in a
  `packagecache/`; the server will carry them when it consumes the price bot (vaulthalla-server#547, P5).
