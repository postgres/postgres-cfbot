# Copyright (c) 2026, PostgreSQL Global Development Group

test_wait_timing_sources = files(
  'test_wait_timing.c',
)

if host_system == 'windows'
  test_wait_timing_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_wait_timing',
    '--FILEDESC', 'test_wait_timing - tests for the local wait event buffer',])
endif

test_wait_timing = shared_module('test_wait_timing',
  test_wait_timing_sources,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_wait_timing

test_install_data += files(
  'test_wait_timing.control',
  'test_wait_timing--1.0.sql',
)

tests += {
  'name': 'test_wait_timing',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'regress': {
    'sql': [
      'test_wait_timing',
      'wait_timing_errno',
    ],
  },
  'tap': {
    'tests': [
      't/001_exit_drain.pl',
    ],
  },
}
