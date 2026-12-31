# Copyright (c) 2026, PostgreSQL Global Development Group

test_mcxt_sources = files(
	'test_mcxt_reporting.c',
)

if host_system == 'windows'
  test_mcxt_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_mcxt_reporting',
	'--FILEDESC', 'test_mcxt_reporting - test code for memory context reporting',])
endif

test_mcxt_reporting = shared_module('test_mcxt_reporting',
	test_mcxt_sources,
	kwargs: pg_test_mod_args,
)
test_install_libs += test_mcxt_reporting

test_install_data += files(
  'test_mcxt_reporting.control',
  'test_mcxt_reporting--1.0.sql',
)

tests += {
  'name': 'test_mcxt_reporting',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'env': {
       'enable_injection_points': get_option('injection_points') ? 'yes' : 'no',
    },
    'tests': [
      't/001_memcontext_inj.pl',
      't/002_basic.pl',
    ],
    # The injection points are cluster-wide, so disable installcheck
    'runningcheck': false,
  },
}
