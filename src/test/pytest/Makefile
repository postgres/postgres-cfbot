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
	$(MKDIR_P) '$(DESTDIR)$(pgxsdir)/$(subdir)'

install: all installdirs
	$(INSTALL_DATA) $(top_srcdir)/pyproject.toml '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	$(INSTALL_DATA) $(srcdir)/pgtap.py '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'

uninstall:
	rm -f '$(DESTDIR)$(pgxsdir)/pyproject.toml'
	rm -f '$(DESTDIR)$(pgxsdir)/$(subdir)/pgtap.py'

endif
