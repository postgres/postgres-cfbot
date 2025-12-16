#-------------------------------------------------------------------------
#
# Makefile for src/test/pytest
#
# Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 1994, Regents of the University of California
#
# src/test/pytest/Makefile
#
#-------------------------------------------------------------------------

subdir = src/test/pytest
top_builddir = ../../..
include $(top_builddir)/src/Makefile.global

# Installed so that extensions can run pytest suites with PGXS.
# pyproject.toml goes to the top of the pgxs directory, because its pythonpath
# setting is relative to its own location.

ifeq ($(enable_pytest),yes)

installdirs:
	$(MKDIR_P) '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt'
	$(MKDIR_P) '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq'

install: all installdirs
	$(INSTALL_DATA) $(top_srcdir)/pyproject.toml '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	$(INSTALL_SCRIPT) $(srcdir)/preload-asan '$(DESTDIR)$(pgxsdir)/$(subdir)/preload-asan'
	$(INSTALL_DATA) $(srcdir)/pgtap.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/__init__.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/__init__.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/_asan.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_asan.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/_env.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_env.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/_signals.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_signals.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/bins.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/bins.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/fixtures.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/fixtures.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/paths.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/paths.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/portlock.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/portlock.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/proc.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/proc.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/server.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/server.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/util.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/util.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/wait.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/wait.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/libpq/__init__.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/__init__.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/libpq/_bindings.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_bindings.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/libpq/_conversions.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_conversions.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/libpq/_core.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_core.py'
	$(INSTALL_DATA) $(srcdir)/pgpyt/libpq/errors.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/errors.py'

uninstall:
	rm -f '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/preload-asan'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/__init__.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_asan.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_env.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/_signals.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/bins.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/fixtures.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/paths.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/portlock.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/proc.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/server.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/util.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/wait.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/__init__.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_bindings.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_conversions.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/_core.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgpyt/libpq/errors.py'

endif
