# src/test/modules/test_mcxt/Makefile

MODULE_big = test_mcxt
OBJS = \
	$(WIN32RES) \
	test_mcxt.o
PGFILEDESC = "test_mcxt - test code for memory contexts"

EXTENSION = test_mcxt
DATA = test_mcxt--1.0.sql

REGRESS = test_mcxt

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = src/test/modules/test_mcxt
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
