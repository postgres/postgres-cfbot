# src/test/modules/test_case_conversion/Makefile

MODULE_big = test_case_conversion
OBJS = \
	$(WIN32RES) \
	test_case_conversion.o
PGFILEDESC = "test_case_conversion - tests for case conversion buffers"

EXTENSION = test_case_conversion
DATA = test_case_conversion--1.0.sql

REGRESS = test_case_conversion

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = src/test/modules/test_case_conversion
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
