# Copyright (c) 2026 Valkyrian Labs LLC
#
# GoogleTest suite. Every test runs in milliseconds: no network, no sleeps, no child processes. The goldens under
# tests/goldens/ are Python reference output (tests/goldens/regenerate.py writes them).
pricebot_tests = executable('pricebot-tests',
  files(
    'test_decimal.cpp',
    'test_dependencies.cpp',
    'test_goldens.cpp',
    'test_json.cpp',
    'test_models.cpp',
  ),
  dependencies: [pricebot_parse_dep, gtest_dep],
  cpp_args: ['-DPRICEBOT_GOLDENS_DIR="' + meson.project_source_root() / 'tests' / 'goldens' + '"'],
  install: false,
)

test('pricebot', pricebot_tests, timeout: 60)
