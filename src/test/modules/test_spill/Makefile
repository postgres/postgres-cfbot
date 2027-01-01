# src/test/modules/test_spill/Makefile

MODULE_big = test_spill
OBJS = \
	$(WIN32RES) \
	test_spill.o
PGFILEDESC = "test_spill - tests and benchmarks for spilling to temporary files"

EXTENSION = test_spill
DATA = test_spill--1.0.sql

TAP_TESTS = 1

# 004_bench.pl loads pg_stat_statements
EXTRA_INSTALL = contrib/pg_stat_statements

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = src/test/modules/test_spill
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
