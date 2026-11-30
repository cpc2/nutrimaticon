project(
  'nutrimatic', ['cpp'],
  version: '0.1',
  default_options: [
    'cpp_std=c++17',
    # The internal libraries rely on static linking (which Conan's toolchain
    # also selects): shared ones don't pass their own dependencies on.
    'default_library=static',
    'warning_level=3',
    'werror=true',
    # (Meson otherwise leaves assert() on in release builds.)
    'b_ndebug=if-release',
  ],
)

# Disable warnings that openfst headers trigger
if meson.get_compiler('cpp').get_id() == 'clang'
  # clang-only args
  extra_toolchain_args = ['-Wno-deprecated-copy']
else
  # gcc-only args
  extra_toolchain_args = [
    '-Wno-dangling-pointer',
    '-Wno-missing-template-keyword',
  ]
endif
project_args = [
  '-Wno-ignored-qualifiers',
  '-Wno-sign-compare',
  '-Wno-overloaded-virtual',
  '-Wno-unused-parameter',
  '-Wno-vla',
] + extra_toolchain_args

add_project_arguments(
  project_args,
  language: ['cpp'],
)

# OpenFST is only used by the original (eager) expression engine, which is
# kept as a reference implementation for fuzz-expr; find-expr doesn't need it.
fst_dep = dependency('openfst', required: false)
tre_dep = dependency('tre')
xml2_dep = dependency('libxml-2.0')

index_lib = library(
  'index',
  ['index-reader.cpp', 'index-walker.cpp', 'index-writer.cpp', 'normalize.cpp'],
)

search_lib = library(
  'search',
  ['search-driver.cpp', 'search-printer.cpp'],
  link_with: [index_lib],
)

lazy_expr_lib = library(
  'lazy-expr',
  ['expr-lazy.cpp', 'word-list.cpp', 'item-db.cpp'],
  link_with: [search_lib],
)

# Word or phrase list -> list file for "@name" in patterns
executable('make-list', ['make-list.cpp', 'word-list.cpp'],
  link_with: index_lib, install: true)

foreach p : ['remove-markup']
  executable(p, p + '.cpp', dependencies: [tre_dep, xml2_dep], install: true)
endforeach

foreach p : ['make-index', 'make-phrase-index', 'merge-indexes', 'dump-index',
             'explore-index']
  executable(p, p + '.cpp', link_with: index_lib, install: true)
endforeach

# Wikidata dump -> phrase list for make-phrase-index (no dependencies)
executable('extract-wikidata', 'extract-wikidata.cpp', install: true)

foreach p : ['find-anagrams', 'find-phone-words']
  executable(p, p + '.cpp', link_with: search_lib, install: true)
endforeach

executable('find-expr', 'find-expr.cpp', link_with: lazy_expr_lib, install: true)

test_expr = executable('test-expr', 'test-expr.cpp',
  link_with: [lazy_expr_lib, index_lib])
test('test-expr', test_expr)

if fst_dep.found()
  # Original OpenFST engine, kept to cross-check the lazy engine
  fst_expr_lib = library(
    'expr', [
      'expr-anagram.cpp',
      'expr-filter.cpp',
      'expr-intersect.cpp',
      'expr-optimize.cpp',
      'expr-parse.cpp'
    ],
    link_with: [search_lib],
    dependencies: fst_dep,
  )
  fuzz_expr = executable('fuzz-expr', 'fuzz-expr.cpp',
    link_with: [fst_expr_lib, lazy_expr_lib, index_lib], dependencies: fst_dep)
  test('fuzz-expr', fuzz_expr, args: ['300'], timeout: 600)
endif
