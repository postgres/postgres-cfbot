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

# Installed so that extensions can run pytest suites with PGXS, only when
# pytest is enabled, like make does. pyproject.toml goes to the top of the pgxs
# directory, because its pythonpath setting is relative to its own location.
if pytest_enabled
  install_data(
    meson.project_source_root() / 'pyproject.toml',
    install_dir: dir_pgxs)

  install_data(
    'pytest/preload-asan',
    install_dir: dir_pgxs / 'src/test/pytest',
    install_mode: 'rwxr-xr-x')

  install_data(
    'pytest/pgtap.py',
    install_dir: dir_pgxs / 'src/test/pytest')

  install_data(
    'pytest/pgpyt/__init__.py',
    'pytest/pgpyt/_asan.py',
    'pytest/pgpyt/_env.py',
    'pytest/pgpyt/_signals.py',
    'pytest/pgpyt/bins.py',
    'pytest/pgpyt/fixtures.py',
    'pytest/pgpyt/paths.py',
    'pytest/pgpyt/portlock.py',
    'pytest/pgpyt/proc.py',
    'pytest/pgpyt/server.py',
    'pytest/pgpyt/util.py',
    'pytest/pgpyt/wait.py',
    install_dir: dir_pgxs / 'src/test/pytest/pgpyt')

  install_data(
    'pytest/pgpyt/libpq/__init__.py',
    'pytest/pgpyt/libpq/_bindings.py',
    'pytest/pgpyt/libpq/_conversions.py',
    'pytest/pgpyt/libpq/_core.py',
    'pytest/pgpyt/libpq/errors.py',
    install_dir: dir_pgxs / 'src/test/pytest/pgpyt/libpq')
endif
