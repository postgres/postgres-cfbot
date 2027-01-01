# Copyright (c) 2026, PostgreSQL Global Development Group

test_spill_sources = files(
  'test_spill.c',
)

if host_system == 'windows'
  test_spill_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_spill',
    '--FILEDESC', 'test_spill - tests and benchmarks for spilling to temporary files',])
endif

test_spill = shared_module('test_spill',
  test_spill_sources,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_spill

test_install_data += files(
  'test_spill.control',
  'test_spill--1.0.sql',
)

tests += {
  'name': 'test_spill',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'tests': [
      't/001_semantics.pl',
      't/002_stress.pl',
      't/003_window.pl',
      't/004_bench.pl',
    ],
  },
}
