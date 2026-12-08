# Copyright (c) 2026 Valkyrian Labs LLC
#
# GoogleTest suite. Every test runs in milliseconds: no network, no sleeps, and one child process only (the real
# confinement in test_sandbox.cpp, which would otherwise confine the test runner; skipped without Landlock). The one live
# check, test_live.cpp, is skipped unless PRICE_BOT_LIVE_TESTS=1. The goldens under
# tests/goldens/ are Python reference output (tests/goldens/regenerate.py writes them); the parsers read the
# committed real-source fixtures under tests/fixtures/providers/ and the raw AWS offers under tests/fixtures/aws_offers/.
pricebot_tests = executable('pricebot-tests',
  files(
    'test_aws_offers.cpp',
    'test_contract.cpp',
    'test_core_io.cpp',
    'test_daemon.cpp',
    'test_decimal.cpp',
    'test_dependencies.cpp',
    'test_goldens.cpp',
    'test_json.cpp',
    'test_live.cpp',
    'test_models.cpp',
    'test_parse_utilities.cpp',
    'test_parsers.cpp',
    'test_refresh.cpp',
    'test_sandbox.cpp',
    'test_signing.cpp',
  ),
  # libcrypto directly as well: test_signing.cpp builds keys through OpenSSL, and a static library passes on its
  # dependencies' link flags but not their include directories (Homebrew's OpenSSL is not on the default path).
  dependencies: [pricebot_cli_dep, gtest_dep, libcrypto_dep],
  cpp_args: [
    '-DPRICEBOT_GOLDENS_DIR="' + meson.project_source_root() / 'tests' / 'goldens' + '"',
    '-DPRICEBOT_FIXTURES_DIR="' + meson.project_source_root() / 'tests' / 'fixtures' / 'providers' + '"',
  ],
  install: false,
)

test('pricebot', pricebot_tests, timeout: 60)
