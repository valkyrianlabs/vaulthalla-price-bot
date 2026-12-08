# Copyright (c) 2026 Valkyrian Labs LLC
#
# The C++ port of the price bot (vaulthalla-server#547). The Python package beside it (price_bot/, tests/*.py) stays
# the reference for behaviour and the artifact format until the port replaces it; nothing here reads or builds it.
#
# Two libraries for the server to consume as a subproject (`pricebot-core`, `pricebot-parse`) and the hosted daemon
# `vaulthalla-price-bot` with its host-only library (`pricebot_host`: libcurl and OpenSSL). As a subproject only the
# two libraries are built: no host library, no executable, no tests, nothing installed.
project('vaulthalla-price-bot', 'cpp',
  version: '0.1.0',
  meson_version: '>= 1.3.0',
  default_options: [
    'cpp_std=c++23',
    'warning_level=3',
    # Header-only and test-only dependencies come from the hash-pinned wraps in subprojects/, never from what the
    # host has installed. Meson honours this only in a top-level build; see json_dep for the subproject case.
    'force_fallback_for=nlohmann_json,gtest_main',
  ],
)

# ╭──────────────────────────────── DEPENDENCIES ────────────────────────────────╮
# All header-only or static: a consumer gains no runtime package dependency. Their headers are system headers, and
# their sources build at warning level 1 (-Wall) instead of this project's 3, so their warnings are not reported as
# ours: the build prints nothing but progress. Versions, licences and reasons: THIRD_PARTY.md.
third_party_options = ['default_library=static', 'warning_level=1']

# nlohmann/json 3.12.0, the release the server vendors (core/vendor/nlohmann). Inside the server, its
# meson.override_dependency('nlohmann_json') supplies that copy, so both sides build against the same headers.
json_dep = dependency('nlohmann_json', version: '>= 3.12.0', include_type: 'system')

# The libraries that link into the binary are taken from their wraps unconditionally (subproject(), not
# dependency()): as a subproject, dependency() would take a host's shared libpcre2-8 (Homebrew's, with JIT) and give
# the consumer a runtime package dependency.
# PCRE2, 8-bit only by use, no JIT (no executable memory), static.
pcre2_dep = subproject('pcre2',
  default_options: third_party_options + ['jit=disabled', 'grep=false', 'test=false'],
).get_variable('libpcre2_8').as_system()

# Gumbo (maintained fork), static, through the build file in subprojects/packagefiles/gumbo-parser/.
gumbo_dep = subproject('gumbo-parser', default_options: third_party_options).get_variable('gumbo_dep')

# ╭────────────────────────────────── LIBRARIES ─────────────────────────────────╮

inc = include_directories('include')
# Every target below sets implicit_include_directories: false. Meson would otherwise put the source root on the include
# path, where the VERSION file stands in for the standard <version> header on a case-insensitive filesystem (macOS).

# The commit, for --version and the daemon's health.json. Hex only: it lands in a string literal.
build_commit = get_option('commit').strip().to_lower()
if build_commit != '' and (build_commit.underscorify() != build_commit or build_commit.contains('_'))
  error('-Dcommit must be a hexadecimal git commit, not ' + build_commit)
endif

# Models, exact decimal, stable JSON, the profile constructors; the Parser, Transport, Signer/Verifier, Clock, StopSignal
# and StateStore interfaces; the compiled-in sources, the AWS offer trimming, refresh with fallback, the file state store,
# publish and validate; SHA-256 and base64. No dependency beyond nlohmann/json and the C++ and POSIX libraries.
pricebot_core_lib = static_library('pricebot_core',
  files(
    'src/core/aws_offers.cpp',
    'src/core/clock.cpp',
    'src/core/decimal.cpp',
    'src/core/digest.cpp',
    'src/core/files.cpp',
    'src/core/json.cpp',
    'src/core/models.cpp',
    'src/core/profile_builder.cpp',
    'src/core/publish.cpp',
    'src/core/refresh.cpp',
    'src/core/sources.cpp',
    'src/core/state.cpp',
    'src/core/stop.cpp',
    'src/core/version.cpp',
  ),
  include_directories: inc,
  implicit_include_directories: false,
  cpp_args: ['-DPRICEBOT_VERSION="' + meson.project_version() + '"', '-DPRICEBOT_COMMIT="' + build_commit + '"'],
  dependencies: [json_dep],
  install: false,
)
pricebot_core_dep = declare_dependency(
  include_directories: inc,
  link_with: pricebot_core_lib,
  dependencies: [json_dep],
  version: meson.project_version(),
)
meson.override_dependency('pricebot-core', pricebot_core_dep)

# The parsers (pricing pages, AWS offer snapshots, manual providers), their utilities (HTML text and tables through
# Gumbo, Python-compatible regexes through PCRE2), and the in-process Parser.
pricebot_parse_lib = static_library('pricebot_parse',
  files(
    'src/parse/dependencies.cpp',
    'src/parse/html.cpp',
    'src/parse/in_process_parser.cpp',
    'src/parse/providers/aws_s3.cpp',
    'src/parse/providers/backblaze_b2.cpp',
    'src/parse/providers/cloudflare_r2.cpp',
    'src/parse/providers/digitalocean_spaces.cpp',
    'src/parse/providers/manual.cpp',
    'src/parse/providers/storj.cpp',
    'src/parse/providers/wasabi.cpp',
    'src/parse/regex.cpp',
    'src/parse/scrape.cpp',
    'src/parse/text.cpp',
  ),
  include_directories: inc,
  implicit_include_directories: false,
  dependencies: [pricebot_core_dep, pcre2_dep, gumbo_dep],
  install: false,
)
pricebot_parse_dep = declare_dependency(
  include_directories: inc,
  link_with: pricebot_parse_lib,
  dependencies: [pricebot_core_dep, pcre2_dep, gumbo_dep],
  version: meson.project_version(),
)
meson.override_dependency('pricebot-parse', pricebot_parse_dep)

# ╭────────────────────────────── EXECUTABLE, TESTS ─────────────────────────────╮

if not meson.is_subproject()
  # ╭──────────────────────── HOST LIBRARY (daemon only) ──────────────────────╮
  # The hosted daemon's Transport (libcurl) and Ed25519 signer/verifier (OpenSSL libcrypto), from the system through
  # dependency(): never built as a subproject, so the server inherits neither (it injects its own transport and key-slot
  # signer). THIRD_PARTY.md lists them as host-only dependencies. Also the self-confinement (Landlock and a seccomp
  # filter, through raw system calls and classic BPF: no further library).
  curl_dep = dependency('libcurl', version: '>= 7.85.0')  # CURLOPT_PROTOCOLS_STR
  libcrypto_dep = dependency('libcrypto', version: '>= 3.0.0')  # EVP_PKEY_is_a, EVP_PKEY_CTX_new_from_name
  pricebot_host_lib = static_library('pricebot_host',
    files(
      'src/host/curl_transport.cpp',
      'src/host/openssl_signing.cpp',
      'src/host/sandbox.cpp',
    ),
    include_directories: inc,
    implicit_include_directories: false,
    dependencies: [pricebot_core_dep, curl_dep, libcrypto_dep],
    install: false,
  )
  # libcurl and libcrypto reach whatever links pricebot_host through the static library itself (Meson propagates a
  # static library's external dependencies); naming them here as well would put -lcurl on the link line twice.
  pricebot_host_dep = declare_dependency(
    include_directories: inc,
    link_with: pricebot_host_lib,
    dependencies: [pricebot_core_dep],
  )

  # The command line and the daemon loop (`run`), as a library so the tests drive them in process.
  pricebot_cli_lib = static_library('pricebot_cli',
    files('src/cli/cli.cpp', 'src/cli/daemon.cpp'),
    include_directories: inc,
    implicit_include_directories: false,
    dependencies: [pricebot_parse_dep, pricebot_host_dep],
    install: false,
  )
  pricebot_cli_dep = declare_dependency(
    include_directories: inc,
    link_with: pricebot_cli_lib,
    dependencies: [pricebot_parse_dep, pricebot_host_dep],
  )

  executable('vaulthalla-price-bot', files('src/main.cpp'),
    implicit_include_directories: false,
    dependencies: [pricebot_cli_dep],
    install: true,
  )

  if get_option('tests').allowed()
    gtest_dep = dependency('gtest_main', required: get_option('tests'), include_type: 'system',
      default_options: third_party_options)
    if gtest_dep.found()
      subdir('tests/unit')
    endif
  endif
endif
