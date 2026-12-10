# Copyright (c) 2026, PostgreSQL Global Development Group

test_mcxt_sources = files(
  'test_mcxt.c',
)

if host_system == 'windows'
  test_mcxt_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_mcxt',
    '--FILEDESC', 'test_mcxt - test code for memory contexts',])
endif

test_mcxt = shared_module('test_mcxt',
  test_mcxt_sources,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_mcxt

test_install_data += files(
  'test_mcxt.control',
  'test_mcxt--1.0.sql',
)

tests += {
  'name': 'test_mcxt',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'regress': {
    'sql': [
      'test_mcxt',
    ],
  },
}
