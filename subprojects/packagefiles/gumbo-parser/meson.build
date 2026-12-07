# Build file for Gumbo 0.14.1 (Apache-2.0) as vaulthalla-price-bot consumes it, overlaid on the upstream tag archive by
# subprojects/gumbo-parser.wrap. It replaces upstream's meson.build: the same twelve library sources, built as a static
# library with hidden symbols, plus the dependency object upstream does not declare. No tests, examples, Python
# bindings or fuzzers.
project('gumbo-parser', 'c',
  version: '0.14.1',
  license: 'Apache-2.0',
  license_files: ['doc/COPYING'],
  meson_version: '>= 1.3.0',
  default_options: ['c_std=c99', 'default_library=static'],
)

gumbo_lib = static_library('gumbo',
  files(
    'src/attribute.c',
    'src/char_ref.c',
    'src/char_ref_gperf.c',
    'src/error.c',
    'src/parser.c',
    'src/string_buffer.c',
    'src/string_piece.c',
    'src/tag.c',
    'src/tokenizer.c',
    'src/utf8.c',
    'src/util.c',
    'src/vector.c',
  ),
  gnu_symbol_visibility: 'hidden',
  install: false,
)

gumbo_dep = declare_dependency(
  include_directories: include_directories('src', is_system: true),
  link_with: gumbo_lib,
  version: meson.project_version(),
)
meson.override_dependency('gumbo', gumbo_dep)
