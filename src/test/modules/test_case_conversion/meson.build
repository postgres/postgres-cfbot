# Copyright (c) 2026, PostgreSQL Global Development Group

test_case_conversion = shared_module('test_case_conversion',
  'test_case_conversion.c',
  kwargs: pg_test_mod_args,
)
test_install_libs += test_case_conversion

test_install_data += files(
  'test_case_conversion.control',
  'test_case_conversion--1.0.sql',
)

tests += {
  'name': 'test_case_conversion',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'regress': {
    'sql': ['test_case_conversion'],
  },
}
