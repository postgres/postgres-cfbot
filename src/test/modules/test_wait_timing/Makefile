# src/test/modules/test_wait_timing/Makefile

MODULE_big = test_wait_timing
OBJS = \
	$(WIN32RES) \
	test_wait_timing.o
PGFILEDESC = "test_wait_timing - tests for the local wait event buffer"

EXTENSION = test_wait_timing
DATA = test_wait_timing--1.0.sql

TAP_TESTS = 1
REGRESS = test_wait_timing wait_timing_errno

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = src/test/modules/test_wait_timing
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
