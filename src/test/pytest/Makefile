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
	$(MKDIR_P) '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg'
	$(MKDIR_P) '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq'

install: all installdirs
	$(INSTALL_DATA) $(top_srcdir)/pyproject.toml '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	$(INSTALL_DATA) $(srcdir)/pgtap.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'
	$(INSTALL_DATA) $(srcdir)/pypg/__init__.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/__init__.py'
	$(INSTALL_DATA) $(srcdir)/pypg/_env.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/_env.py'
	$(INSTALL_DATA) $(srcdir)/pypg/bins.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/bins.py'
	$(INSTALL_DATA) $(srcdir)/pypg/fixtures.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/fixtures.py'
	$(INSTALL_DATA) $(srcdir)/pypg/paths.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/paths.py'
	$(INSTALL_DATA) $(srcdir)/pypg/portlock.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/portlock.py'
	$(INSTALL_DATA) $(srcdir)/pypg/proc.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/proc.py'
	$(INSTALL_DATA) $(srcdir)/pypg/server.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/server.py'
	$(INSTALL_DATA) $(srcdir)/pypg/util.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/util.py'
	$(INSTALL_DATA) $(srcdir)/pypg/wait.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/wait.py'
	$(INSTALL_DATA) $(srcdir)/libpq/__init__.py '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/__init__.py'
	$(INSTALL_DATA) $(srcdir)/libpq/_bindings.py '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_bindings.py'
	$(INSTALL_DATA) $(srcdir)/libpq/_conversions.py '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_conversions.py'
	$(INSTALL_DATA) $(srcdir)/libpq/_core.py '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_core.py'
	$(INSTALL_DATA) $(srcdir)/libpq/errors.py '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/errors.py'

uninstall:
	rm -f '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/__init__.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/_env.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/bins.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/fixtures.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/paths.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/portlock.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/proc.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/server.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/util.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pypg/wait.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/__init__.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_bindings.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_conversions.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/_core.py'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/libpq/errors.py'

endif
