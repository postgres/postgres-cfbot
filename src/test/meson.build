# Copyright (c) 2022-2026, PostgreSQL Global Development Group

subdir('regress')
subdir('isolation')

subdir('authentication')
subdir('postmaster')
subdir('recovery')
subdir('subscription')
subdir('modules')

if ssl.found()
  subdir('ssl')
endif

if ldap.found()
  subdir('ldap')
endif

if gssapi.found()
  subdir('kerberos')
endif

if icu.found()
  subdir('icu')
endif

subdir('perl')

# Installed so that extensions can run pytest suites with PGXS.
# pyproject.toml goes to the top of the pgxs directory, because its pythonpath
# setting is relative to its own location.
install_data(
  meson.project_source_root() / 'pyproject.toml',
  install_dir: dir_pgxs)

install_data(
  'pytest/pgtap.py',
  install_dir: dir_pgxs / 'src/test/pytest')

install_data(
  'pytest/pypg/__init__.py',
  'pytest/pypg/_env.py',
  'pytest/pypg/bins.py',
  'pytest/pypg/fixtures.py',
  'pytest/pypg/paths.py',
  'pytest/pypg/portlock.py',
  'pytest/pypg/proc.py',
  'pytest/pypg/server.py',
  'pytest/pypg/util.py',
  'pytest/pypg/wait.py',
  install_dir: dir_pgxs / 'src/test/pytest/pypg')

install_data(
  'pytest/libpq/__init__.py',
  'pytest/libpq/_bindings.py',
  'pytest/libpq/_conversions.py',
  'pytest/libpq/_core.py',
  'pytest/libpq/errors.py',
  install_dir: dir_pgxs / 'src/test/pytest/libpq')
