/*-------------------------------------------------------------------------
 *
 * toast_dictionary.c
 *	  Lifecycle of compression dictionaries for TOAST.
 *
 * A dictionary-compressed datum cannot be read without its dictionary, so the
 * hard part of dictionary support is knowing when a dictionary may be
 * dropped.  Keeping every dictionary forever lets them pile up, and tracking
 * through pg_depend every table a compressed value might have been copied
 * into is unbounded.  This file instead keeps dictionary-compressed values
 * inside the column that owns their dictionary, which makes the lifecycle
 * local to that column:
 *
 * Ownership.  A pg_toast_dictionary row belongs to one (relid, attnum), like
 * a pg_statistic row, and nothing else ever references it.  DROP TABLE
 * deletes it through RemoveToastDictionaries().  The dictionaries of a
 * dropped column stay as long as its values do, until the next rewrite.
 *
 * Containment.  heap_fill_tuple() sets HEAP_HASEXTERNAL for a tuple holding
 * a dictionary-compressed datum, as it does for TOAST pointers, so every
 * path that already makes a tuple self-contained before it outlives its
 * source (composite datums, tuplestores, holdable cursors, syscache entries,
 * PL/pgSQL records) also reaches the datum.  detoast_external_attr() then
 * decompresses it, exactly as it fetches a TOAST pointer.  When a datum is
 * stored into a heap table, toast_tuple_init() keeps it compressed only if
 * the target column owns its dictionary (toast_dictionary_keep()), or if an
 * UPDATE leaves it unchanged, and decompresses it otherwise, so it is
 * recompressed, if at all, with the target column's own method.  The same
 * applies to index and BRIN tuples, which inline external values already.
 *
 * Commit before use.  A dictionary compresses nothing in the transaction
 * that created it, nor in that transaction's subtransactions: those compress
 * the column's values with plain zstd or lz4.  Other sessions see the
 * dictionary row only once that transaction has committed.  So no value is
 * ever compressed with a dictionary whose row could still roll back, and a
 * value kept in memory (a PL/pgSQL variable, say) across a rolled-back
 * subtransaction never refers to a dictionary that the rollback removed.
 *
 * Retirement.  Training a dictionary marks the previous one of the column
 * non-current.  A non-current dictionary stays readable until the table is
 * rewritten (VACUUM FULL, CLUSTER, REPACK, rewriting ALTER TABLE): during the
 * rewrite toast_dictionary_keep() rejects it, so every value using it is
 * recompressed with the current one, and finish_heap_swap() then marks it
 * retired with toast_dictionary_retire().  TRUNCATE removes every value, so
 * it does the same.  A retired dictionary is used for nothing new but stays
 * readable, and the next rewrite or truncation of the table in a later
 * transaction deletes it.
 *
 * Deletion waits for a later transaction because the retiring transaction
 * may itself still hold values compressed with the dictionary that it read
 * before the rewrite: a PL/pgSQL record variable of a function, for
 * instance, keeps the fields as stored.  Other sessions cannot hold such
 * values.  A session that read the table holds a lock on it until its
 * transaction ends, which the rewrite's AccessExclusiveLock waits for, and
 * values that outlive a transaction (holdable cursors, variables of
 * procedures that commit) are made self-contained first.  This is the same
 * protection TOAST data of a rewritten table relies on; on a hot standby,
 * replay of that lock conflicts with the standby's queries the same way.
 * The retiring transaction is told apart by the xmin of the retired row: a
 * retired row is never updated, only deleted, so its xmin is the
 * transaction that retired it.  If that transaction aborts, the update that
 * retired the row rolls back with it.  A table dropped in the transaction
 * that read its values takes its dictionaries with it, and reading such a
 * value afterwards fails, as reading a TOAST pointer of a dropped table
 * does.
 *
 * The cost falls on tables that use dictionaries: a dictionary-compressed
 * value is decompressed when it crosses a column boundary, and a tuple
 * holding one goes through the TOAST code on UPDATE and DELETE, as one with
 * a TOAST pointer does.  Copies of values compressed with any other method
 * are unchanged.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/access/common/toast_dictionary.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#ifdef USE_ZSTD
#include <zstd.h>
#include <zdict.h>
#endif

#ifdef USE_LZ4
#include <lz4.h>
#endif

#include "access/detoast.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/toast_compression.h"
#include "access/toast_dictionary.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/indexing.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"
#include "catalog/pg_database.h"
#include "catalog/pg_toast_dictionary.h"
#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "pgstat.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"

#define NO_ZSTD_SUPPORT() \
	ereport(ERROR, \
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED), \
			 errmsg("compression method %s not supported", "zstd_dict"), \
			 errdetail("This functionality requires the server to be built with %s support.", "zstd")))

#define NO_LZ4_SUPPORT() \
	ereport(ERROR, \
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED), \
			 errmsg("compression method %s not supported", "lz4_dict"), \
			 errdetail("This functionality requires the server to be built with %s support.", "lz4")))

#define DICT_MIN_SIZE		256
#define DICT_MAX_SIZE		(1024 * 1024)
#define DICT_MAX_SAMPLES	10000
#define DICT_SAMPLE_LIMIT	(128 * 1024)
/* zstd recommends samples totalling about 100 times the dictionary size */
#define DICT_SAMPLE_FACTOR	100

/*
 * The relation owning the dictionaries of rel's columns.  During a table
 * rewrite, values are written into a transient heap that stands for the
 * table being rewritten.
 */
static Oid
dict_owner_relid(Relation rel)
{
	if (OidIsValid(rel->rd_rel->relrewrite))
		return rel->rd_rel->relrewrite;
	return RelationGetRelid(rel);
}

/* Does this compression method char use a TOAST dictionary? */
static inline bool
dict_method(char cmethod)
{
	return (cmethod == TOAST_ZSTD_DICT_COMPRESSION ||
			cmethod == TOAST_LZ4_DICT_COMPRESSION);
}

/*
 * Does this column compress its values with a dictionary?  It needs a
 * dictionary method and a storage mode under which the toaster compresses
 * at all: PLAIN and EXTERNAL leave values uncompressed whatever the method.
 */
static inline bool
dict_attr_uses_dict(Form_pg_attribute att)
{
	return (!att->attisdropped && dict_method(att->attcompression) &&
			(att->attstorage == TYPSTORAGE_EXTENDED ||
			 att->attstorage == TYPSTORAGE_MAIN));
}

/*
 * Does relid.attnum (still) compress with a dictionary?  A dropped column
 * does not: a rewrite has replaced its values with nulls.  Nor does one whose
 * method or storage mode was changed away: a rewrite has decompressed its
 * values.
 */
static bool
dict_column_uses_dict(Oid relid, AttrNumber attnum)
{
	HeapTuple	tp;
	Form_pg_attribute att;
	bool		result;

	tp = SearchSysCache2(ATTNUM, ObjectIdGetDatum(relid),
						 Int16GetDatum(attnum));
	if (!HeapTupleIsValid(tp))
		return false;
	att = (Form_pg_attribute) GETSTRUCT(tp);
	result = dict_attr_uses_dict(att);
	ReleaseSysCache(tp);
	return result;
}

/* Look up one dictionary row of rel.attnum; current_only selects tdcurrent */
static HeapTuple
dict_lookup(Oid relid, AttrNumber attnum, bool current_only, Relation drel,
			SysScanDesc *scanp)
{
	ScanKeyData key[2];
	HeapTuple	tup;

	ScanKeyInit(&key[0], Anum_pg_toast_dictionary_tdrelid,
				BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(relid));
	ScanKeyInit(&key[1], Anum_pg_toast_dictionary_tdattnum,
				BTEqualStrategyNumber, F_INT2EQ, Int16GetDatum(attnum));
	*scanp = systable_beginscan(drel, ToastDictionaryRelidAttnumIndexId, true,
								NULL, attnum != 0 ? 2 : 1, key);
	while (HeapTupleIsValid(tup = systable_getnext(*scanp)))
	{
		if (!current_only ||
			((Form_pg_toast_dictionary) GETSTRUCT(tup))->tdcurrent)
			return tup;
	}
	return NULL;
}

/*
 * Was the version of the dictionary row in tup written by our own
 * transaction (or one of its subtransactions), which has not committed yet?
 */
static inline bool
dict_row_is_own(HeapTuple tup)
{
	return TransactionIdIsCurrentTransactionId(HeapTupleHeaderGetXmin(tup->t_data));
}

/*
 * May the dictionary in tup compress values, or values compressed with it be
 * kept as they are?  Only if it is its column's current dictionary, and the
 * transaction that created it has committed (see "Commit before use" above).
 * Nothing updates a row and leaves it current, so the xmin of a current row
 * is the transaction that created it.  A retired dictionary is never
 * current.  *own is set if tup was rejected only for being our own
 * transaction's.
 */
static bool
dict_row_usable(HeapTuple tup, bool *own)
{
	Form_pg_toast_dictionary d = (Form_pg_toast_dictionary) GETSTRUCT(tup);

	Assert(!(d->tdcurrent && d->tdretired));
	*own = d->tdcurrent && dict_row_is_own(tup);
	return d->tdcurrent && !*own;
}

/*
 * Current dictionary of a column, or InvalidOid.
 *
 * Called once per compressed value on the write path, so the result is cached
 * in the relcache entry, one slot per column, filled lazily from the catalog
 * here.  dict_install() changes the current dictionary only at maintenance
 * time and then issues CacheInvalidateRelcache(); invalidating the relcache
 * entry frees the cache, and the next call repopulates it with the new OID.
 *
 * A current dictionary created by our own transaction is not used, and that
 * result is not cached, since it holds only until the transaction commits.
 * The relcache invalidation that dict_install() queued would also drop it,
 * when it reaches this backend at its next transaction start; not caching
 * keeps the column from depending on that.  The cost is a catalog probe per
 * value compressed in the creating transaction.
 */
Oid
toast_dictionary_current(Relation rel, AttrNumber attnum)
{
	Relation	drel;
	SysScanDesc scan;
	HeapTuple	tup;
	Oid			result = InvalidOid;
	bool		own = false;
	int			natts = RelationGetNumberOfAttributes(rel);
	MemoryContext oldcxt;

	Assert(attnum >= 1 && attnum <= natts);

	/* fast path: a filled per-column cache entry */
	if (rel->rd_toastdictoids != NULL &&
		bms_is_member(attnum, rel->rd_toastdictvalid))
		return rel->rd_toastdictoids[attnum - 1];

	drel = table_open(ToastDictionaryRelationId, AccessShareLock);
	tup = dict_lookup(dict_owner_relid(rel), attnum, true, drel, &scan);
	if (tup && dict_row_usable(tup, &own))
		result = ((Form_pg_toast_dictionary) GETSTRUCT(tup))->oid;
	systable_endscan(scan);
	table_close(drel, AccessShareLock);

	if (own)
		return InvalidOid;

	/*
	 * Cache the result in a per-column array, kept in CacheMemoryContext so
	 * it lives as long as the relcache entry; RelationInvalidateRelation()
	 * and RelationDestroyRelation() free it.
	 */
	oldcxt = MemoryContextSwitchTo(CacheMemoryContext);
	if (rel->rd_toastdictoids == NULL)
		rel->rd_toastdictoids = palloc0_array(Oid, natts);
	rel->rd_toastdictoids[attnum - 1] = result;
	rel->rd_toastdictvalid = bms_add_member(rel->rd_toastdictvalid, attnum);
	MemoryContextSwitchTo(oldcxt);

	return result;
}

/*
 * Dictionary OID of a compressed-in-line dictionary datum.  value need hold
 * only the first VARHDRSZ_COMPRESSED_DICT bytes of the datum.
 */
Oid
toast_dict_datum_get_id(const varlena *value)
{
	Oid			dictid;

	if (VARSIZE(value) < VARHDRSZ_COMPRESSED_DICT)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal("compressed dictionary data is corrupt")));
	memcpy(&dictid, (const char *) value + VARHDRSZ_COMPRESSED_LONG,
		   sizeof(dictid));
	return dictid;
}

/*
 * May this compressed-in-line dictionary datum be stored as-is into
 * rel.attnum?  Only if that column owns the dictionary, the dictionary is
 * usable (see dict_row_usable()), and the column still compresses with a
 * dictionary.  Anything else is recompressed whenever it is written, which
 * is what lets a table rewrite retire dictionaries.
 */
bool
toast_dictionary_keep(Relation rel, AttrNumber attnum, const varlena *value)
{
	HeapTuple	tup;
	bool		result = false;
	Oid			relid = dict_owner_relid(rel);

	if (!dict_attr_uses_dict(TupleDescAttr(RelationGetDescr(rel), attnum - 1)))
		return false;

	tup = SearchSysCache1(TOASTDICTOID,
						  ObjectIdGetDatum(toast_dict_datum_get_id(value)));
	if (HeapTupleIsValid(tup))
	{
		Form_pg_toast_dictionary d = (Form_pg_toast_dictionary) GETSTRUCT(tup);
		bool		own;

		result = (d->tdrelid == relid && d->tdattnum == attnum &&
				  dict_row_usable(tup, &own));
		ReleaseSysCache(tup);
	}
	return result;
}

/*
 * The per-backend dictionary caches below hold DICT_CACHE_SIZE entries each,
 * keyed by dictionary OID, least recently used out.  More than one entry
 * matters whenever reads alternate between dictionaries: two dictionary
 * columns in one row, or one column retrained without a rewrite, whose old
 * and new values sit side by side.  With a single entry each such switch
 * re-fetches the dictionary and, for zstd, digests it again.
 */
#if defined(USE_ZSTD) || defined(USE_LZ4)
#define DICT_CACHE_SIZE 4

static uint64 dict_cache_clock = 0;

/*
 * Return the slot of dictid in ids[], or -1.  Marks a hit as just used.
 */
static int
dict_cache_lookup(Oid *ids, uint64 *used, Oid dictid)
{
	for (int i = 0; i < DICT_CACHE_SIZE; i++)
	{
		if (ids[i] == dictid)
		{
			used[i] = ++dict_cache_clock;
			return i;
		}
	}
	return -1;
}

/*
 * Pick the slot for a new entry: an empty one, else the least recently used.
 * Call it only after dict_fetch(), which may run invalidation callbacks that
 * empty the cache.
 */
static int
dict_cache_victim(Oid *ids, uint64 *used)
{
	int			victim = 0;

	for (int i = 0; i < DICT_CACHE_SIZE; i++)
	{
		if (!OidIsValid(ids[i]))
			return i;
		if (used[i] < used[victim])
			victim = i;
	}
	return victim;
}
#endif

#ifdef USE_ZSTD
/*
 * Per-backend cache of digested dictionaries.  Digesting builds the entropy
 * tables and costs far more than one small value's compression, so the
 * ZSTD_CDict/ZSTD_DDict objects are kept and dropped on invalidation of
 * pg_toast_dictionary.
 *
 * DICT_CACHE_SIZE entries per direction.
 */
static Oid	cdict_ids[DICT_CACHE_SIZE];
static uint32 cdict_hashes[DICT_CACHE_SIZE];
static uint64 cdict_used[DICT_CACHE_SIZE];
static ZSTD_CDict *cdicts[DICT_CACHE_SIZE];
static Oid	ddict_ids[DICT_CACHE_SIZE];
static uint32 ddict_hashes[DICT_CACHE_SIZE];
static uint64 ddict_used[DICT_CACHE_SIZE];
static ZSTD_DDict *ddicts[DICT_CACHE_SIZE];
static ZSTD_CCtx *dict_cctx = NULL;
static ZSTD_DCtx *dict_dctx = NULL;

static void
dict_cache_invalidate(Datum arg, SysCacheIdentifier cacheid, uint32 hashvalue)
{
	for (int i = 0; i < DICT_CACHE_SIZE; i++)
	{
		/*
		 * hashvalue == 0 is the "reset everything" signal; otherwise evict
		 * only entries whose dictionary row hashes to the changed one, so an
		 * unrelated pg_toast_dictionary change elsewhere does not throw away
		 * a backend's whole cache.  The hash is the one computed when the
		 * entry was cached; this callback must not touch the catalogs, since
		 * it can run when no transaction is in progress.
		 */
		if (cdicts[i] &&
			(hashvalue == 0 || cdict_hashes[i] == hashvalue))
		{
			ZSTD_freeCDict(cdicts[i]);
			cdicts[i] = NULL;
			cdict_ids[i] = InvalidOid;
		}
		if (ddicts[i] &&
			(hashvalue == 0 || ddict_hashes[i] == hashvalue))
		{
			ZSTD_freeDDict(ddicts[i]);
			ddicts[i] = NULL;
			ddict_ids[i] = InvalidOid;
		}
	}
}
#endif							/* USE_ZSTD */

#if defined(USE_ZSTD) || defined(USE_LZ4)
/*
 * Fetch a dictionary's bytes from the catalog.  Used by both the zstd and
 * the lz4 codecs, so it must not depend on USE_ZSTD alone.
 */
static bytea *
dict_fetch(Oid dictid)
{
	HeapTuple	tup;
	bytea	   *result;

#ifdef USE_ZSTD
	static bool registered = false;

	if (!registered)
	{
		CacheRegisterSyscacheCallback(TOASTDICTOID, dict_cache_invalidate,
									  (Datum) 0);
		registered = true;
	}
#endif

	tup = SearchSysCache1(TOASTDICTOID, ObjectIdGetDatum(dictid));
	if (!HeapTupleIsValid(tup))
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("compression dictionary %u does not exist", dictid)));
	result = DatumGetByteaPCopy(SysCacheGetAttrNotNull(TOASTDICTOID, tup,
													   Anum_pg_toast_dictionary_tddict));
	ReleaseSysCache(tup);
	return result;
}
#endif

#ifdef USE_ZSTD
static ZSTD_CDict *
dict_get_cdict(Oid dictid)
{
	int			slot = dict_cache_lookup(cdict_ids, cdict_used, dictid);

	if (slot >= 0)
		pgstat_count_toast_dict_cache_hits();
	else
	{
		bytea	   *d = dict_fetch(dictid);

		pgstat_count_toast_dict_cache_misses();

		slot = dict_cache_victim(cdict_ids, cdict_used);
		if (cdicts[slot])
			ZSTD_freeCDict(cdicts[slot]);
		cdict_ids[slot] = InvalidOid;
		cdicts[slot] = ZSTD_createCDict(VARDATA_ANY(d), VARSIZE_ANY_EXHDR(d),
										ZSTD_CLEVEL_DEFAULT);
		pfree(d);
		if (cdicts[slot] == NULL)
			elog(ERROR, "could not load compression dictionary %u", dictid);
		cdict_ids[slot] = dictid;
		cdict_hashes[slot] = GetSysCacheHashValue1(TOASTDICTOID,
												   ObjectIdGetDatum(dictid));
		cdict_used[slot] = ++dict_cache_clock;
	}
	if (dict_cctx == NULL && (dict_cctx = ZSTD_createCCtx()) == NULL)
		elog(ERROR, "could not create zstd compression context");
	return cdicts[slot];
}

static ZSTD_DDict *
dict_get_ddict(Oid dictid)
{
	int			slot = dict_cache_lookup(ddict_ids, ddict_used, dictid);

	if (slot >= 0)
		pgstat_count_toast_dict_cache_hits();
	else
	{
		bytea	   *d = dict_fetch(dictid);

		pgstat_count_toast_dict_cache_misses();

		slot = dict_cache_victim(ddict_ids, ddict_used);
		if (ddicts[slot])
			ZSTD_freeDDict(ddicts[slot]);
		ddict_ids[slot] = InvalidOid;
		ddicts[slot] = ZSTD_createDDict(VARDATA_ANY(d), VARSIZE_ANY_EXHDR(d));
		pfree(d);
		if (ddicts[slot] == NULL)
			elog(ERROR, "could not load compression dictionary %u", dictid);
		ddict_ids[slot] = dictid;
		ddict_hashes[slot] = GetSysCacheHashValue1(TOASTDICTOID,
												   ObjectIdGetDatum(dictid));
		ddict_used[slot] = ++dict_cache_clock;
	}
	if (dict_dctx == NULL)
	{
		size_t		ret;

		if ((dict_dctx = ZSTD_createDCtx()) == NULL)
			elog(ERROR, "could not create zstd decompression context");

		/*
		 * Only streaming decompression allocates a window buffer, and this
		 * context is used one-shot, but cap it as zstd_get_dctx() does in
		 * case a streaming slice path is added.
		 */
		ret = ZSTD_DCtx_setParameter(dict_dctx, ZSTD_d_windowLogMax,
									 ZSTD_TOAST_WINDOWLOG_MAX);
		if (ZSTD_isError(ret))
		{
			ZSTD_freeDCtx(dict_dctx);
			dict_dctx = NULL;
			elog(ERROR, "could not set zstd decompression window: %s",
				 ZSTD_getErrorName(ret));
		}
	}
	return ddicts[slot];
}
#endif							/* USE_ZSTD */

/*
 * Compress with the given dictionary.  The datum is laid out with
 * VARHDRSZ_COMPRESSED_DICT bytes of header; toast_compress_datum() fills in
 * va_tcinfo and the method byte.
 */
static varlena *
zstd_dict_compress_datum(const varlena *value, Oid dictid)
{
#ifndef USE_ZSTD
	NO_ZSTD_SUPPORT();
	return NULL;
#else
	int32		valsize = VARSIZE_ANY_EXHDR(value);
	size_t		max_size = ZSTD_compressBound(valsize);
	ZSTD_CDict *cd;
	varlena    *tmp;
	size_t		len;

	if (ZSTD_isError(max_size) || !AllocSizeIsValid(max_size))
		elog(ERROR, "toast object size is too big");
	cd = dict_get_cdict(dictid);
	tmp = (varlena *) palloc(max_size + VARHDRSZ_COMPRESSED_DICT);
	len = ZSTD_compress_usingCDict(dict_cctx,
								   (char *) tmp + VARHDRSZ_COMPRESSED_DICT,
								   max_size, VARDATA_ANY(value), valsize, cd);
	if (ZSTD_isError(len))
		elog(ERROR, "zstd compression failed: %s", ZSTD_getErrorName(len));
	if (len > (size_t) valsize)
	{
		pfree(tmp);
		return NULL;
	}
	memcpy((char *) tmp + VARHDRSZ_COMPRESSED_LONG, &dictid, sizeof(dictid));
	SET_VARSIZE_COMPRESSED(tmp, len + VARHDRSZ_COMPRESSED_DICT);
	return tmp;
#endif
}

static varlena *
zstd_dict_decompress_datum(const varlena *value)
{
#ifndef USE_ZSTD
	NO_ZSTD_SUPPORT();
	return NULL;
#else
	Oid			dictid = toast_dict_datum_get_id(value);
	uint32		extsize = VARDATA_COMPRESSED_GET_EXTSIZE(value);
	const char *frame = (const char *) value + VARHDRSZ_COMPRESSED_DICT;
	size_t		framelen = VARSIZE(value) - VARHDRSZ_COMPRESSED_DICT;
	ZSTD_DDict *dd = dict_get_ddict(dictid);
	unsigned	frame_dictid;
	varlena    *result;
	size_t		rawsize;

	/*
	 * A dictionary trained by ZDICT carries a 31-bit ID that zstd writes into
	 * every frame compressed with it, and training refuses a dictionary
	 * without one.  If the dictionary row of this OID is not the one the
	 * value was compressed with, which can only be the result of corruption
	 * or of a bug, say so rather than decoding with the wrong dictionary.  A
	 * frame without an ID is corrupt too: zstd would decode it with whatever
	 * dictionary it is given.  The IDs are random, so a wrong dictionary goes
	 * unnoticed only if the two happen to collide.
	 */
	frame_dictid = ZSTD_getDictID_fromFrame(frame, framelen);
	if (frame_dictid == 0 || frame_dictid != ZSTD_getDictID_fromDDict(dd))
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("compressed value does not match compression dictionary %u",
						dictid)));

	Assert(AllocSizeIsValid(extsize));	/* VARLENA_EXTSIZE_MASK ensures it */
	result = (varlena *) palloc(extsize + VARHDRSZ);
	rawsize = ZSTD_decompress_usingDDict(dict_dctx, VARDATA(result), extsize,
										 frame, framelen, dd);
	if (ZSTD_isError(rawsize) || rawsize != extsize)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal("compressed zstd data is corrupt")));
	SET_VARSIZE(result, rawsize + VARHDRSZ);
	return result;
#endif
}

/*
 * Prefix decompression.  For values below zstd's 128kB block size a prefix
 * costs a full decode anyway (see zstd_decompress_datum_slice).
 *
 * XXX: larger values are decoded in full too.  If prefixes of large
 * dictionary-compressed values matter, use the streaming loop of
 * zstd_decompress_datum_slice() with ZSTD_DCtx_refDDict().  That loop stops
 * in the middle of a frame, so dict_dctx must then be reset with
 * ZSTD_DCtx_reset(ZSTD_reset_session_only) before each use, as
 * zstd_get_dctx() does for plain zstd; without it the next value's decoding
 * continues the previous frame.  The one-shot call used now starts a new
 * frame each time and needs no reset.
 */
static varlena *
zstd_dict_decompress_datum_slice(const varlena *value, int32 slicelength)
{
	varlena    *result;

	/* Caller must have checked the requested size, but verify. */
	if (!AllocSizeIsValid(slicelength))
		elog(ERROR, "toast object size is too big");
	result = zstd_dict_decompress_datum(value);
	if (VARSIZE(result) - VARHDRSZ > slicelength)
		SET_VARSIZE(result, slicelength + VARHDRSZ);
	return result;
}

#ifdef USE_LZ4
/*
 * Per-backend cache of the dictionaries most recently used, keyed by OID,
 * DICT_CACHE_SIZE entries.  lz4 decompresses against the raw dictionary
 * bytes, so those are what is cached, with their fingerprint (see
 * lz4_dict_fingerprint()).  Dropped on invalidation of pg_toast_dictionary.
 *
 * From lz4 1.10, LZ4_attach_dictionary() is stable API, and compression also
 * caches a stream that LZ4_loadDict() has prepared from the bytes, attaching
 * it for each value instead of having LZ4_loadDict() hash the whole
 * dictionary again every time.  The output is the same, and for a 64kB
 * dictionary the setup for each value drops from about 18us to under 1us.
 * The prepared stream points into the cached bytes, so the two are always
 * dropped together.
 */
static Oid	lz4dict_ids[DICT_CACHE_SIZE];
static uint32 lz4dict_hashes[DICT_CACHE_SIZE];
static uint64 lz4dict_used[DICT_CACHE_SIZE];
static bytea *lz4dicts[DICT_CACHE_SIZE];
static uint32 lz4dict_fingerprints[DICT_CACHE_SIZE];
#if LZ4_VERSION_NUMBER >= 11000
#define LZ4_DICT_ATTACH
static LZ4_stream_t *lz4dict_streams[DICT_CACHE_SIZE];
#endif

/*
 * Backend-lifetime lz4 compression stream, as the zstd side keeps one CCtx:
 * creating and freeing a stream per value would cost a malloc each, and leak
 * it on an error between the two.  Callers reset it for each value by
 * attaching or loading the dictionary.
 */
static LZ4_stream_t *
lz4_get_cstream(void)
{
	static LZ4_stream_t *lz4_cstream = NULL;

	if (lz4_cstream == NULL && (lz4_cstream = LZ4_createStream()) == NULL)
		elog(ERROR, "could not create lz4 compression stream");
	return lz4_cstream;
}

/*
 * Fingerprint of a dictionary's bytes, stored in each lz4_dict datum after
 * the dictionary OID.  An lz4 block, unlike a zstd frame, does not record
 * which dictionary it was compressed with, and decoding it with another one
 * yields wrong data rather than an error; comparing fingerprints catches
 * that.  Hash indexes store the results of hash_bytes(), and pg_upgrade
 * keeps them, so it does not change across releases.
 */
static uint32
lz4_dict_fingerprint(const bytea *dict)
{
	return hash_bytes((const unsigned char *) VARDATA_ANY(dict),
					  VARSIZE_ANY_EXHDR(dict));
}

static void
lz4_dict_cache_invalidate(Datum arg, SysCacheIdentifier cacheid, uint32 hashvalue)
{
	for (int i = 0; i < DICT_CACHE_SIZE; i++)
	{
		if (lz4dicts[i] &&
			(hashvalue == 0 || lz4dict_hashes[i] == hashvalue))
		{
			pfree(lz4dicts[i]);
			lz4dicts[i] = NULL;
			lz4dict_ids[i] = InvalidOid;
#ifdef LZ4_DICT_ATTACH
			if (lz4dict_streams[i])
				pfree(lz4dict_streams[i]);
			lz4dict_streams[i] = NULL;
#endif
		}
	}
}

/*
 * Return the cache slot holding dictid, loading it if needed.
 */
static int
lz4_dict_slot(Oid dictid)
{
	static bool registered = false;
	int			slot;

	if (!registered)
	{
		CacheRegisterSyscacheCallback(TOASTDICTOID, lz4_dict_cache_invalidate,
									  (Datum) 0);
		registered = true;
	}
	slot = dict_cache_lookup(lz4dict_ids, lz4dict_used, dictid);
	if (slot >= 0)
		pgstat_count_toast_dict_cache_hits();
	else
	{
		bytea	   *d = dict_fetch(dictid);
		bytea	   *cached;

		pgstat_count_toast_dict_cache_misses();

		/*
		 * dict_fetch() allocates in the caller's (often short-lived) context,
		 * but this cache outlives one call, so keep a copy in
		 * CacheMemoryContext.
		 */
		cached = (bytea *) MemoryContextAlloc(CacheMemoryContext, VARSIZE(d));
		memcpy(cached, d, VARSIZE(d));
		pfree(d);
		slot = dict_cache_victim(lz4dict_ids, lz4dict_used);
		if (lz4dicts[slot])
			pfree(lz4dicts[slot]);
#ifdef LZ4_DICT_ATTACH
		if (lz4dict_streams[slot])
			pfree(lz4dict_streams[slot]);
		lz4dict_streams[slot] = NULL;
#endif
		lz4dicts[slot] = cached;
		lz4dict_fingerprints[slot] = lz4_dict_fingerprint(cached);
		lz4dict_ids[slot] = dictid;
		lz4dict_hashes[slot] = GetSysCacheHashValue1(TOASTDICTOID,
													 ObjectIdGetDatum(dictid));
		lz4dict_used[slot] = ++dict_cache_clock;
	}
	return slot;
}

/*
 * The bytes of dictionary dictid, and their fingerprint in *fingerprint.
 */
static bytea *
lz4_dict_get(Oid dictid, uint32 *fingerprint)
{
	int			slot = lz4_dict_slot(dictid);

	*fingerprint = lz4dict_fingerprints[slot];
	return lz4dicts[slot];
}

#ifdef LZ4_DICT_ATTACH
/*
 * Allocate in cxt a stream that LZ4_loadDict() has prepared from the given
 * dictionary bytes, for LZ4_attach_dictionary().  The stream points into
 * dict, which must outlive it.
 */
static LZ4_stream_t *
lz4_dict_load_stream(MemoryContext cxt, const char *dict, int dictlen)
{
	LZ4_stream_t *ds;

	ds = LZ4_initStream(MemoryContextAlloc(cxt, sizeof(LZ4_stream_t)),
						sizeof(LZ4_stream_t));
	if (ds == NULL)
		elog(ERROR, "could not initialize lz4 dictionary stream");
	LZ4_loadDict(ds, dict, dictlen);
	return ds;
}
#endif

/*
 * Make the backend's compression stream ready to compress one value with
 * dictionary dictid, and return the dictionary's fingerprint in
 * *fingerprint.
 */
static LZ4_stream_t *
lz4_dict_prepare_cstream(Oid dictid, uint32 *fingerprint)
{
	int			slot = lz4_dict_slot(dictid);
	LZ4_stream_t *stream = lz4_get_cstream();

	*fingerprint = lz4dict_fingerprints[slot];

#ifdef LZ4_DICT_ATTACH
	if (lz4dict_streams[slot] == NULL)
		lz4dict_streams[slot] =
			lz4_dict_load_stream(CacheMemoryContext,
								 VARDATA_ANY(lz4dicts[slot]),
								 VARSIZE_ANY_EXHDR(lz4dicts[slot]));
	LZ4_resetStream_fast(stream);
	LZ4_attach_dictionary(stream, lz4dict_streams[slot]);
#else
	LZ4_loadDict(stream, VARDATA_ANY(lz4dicts[slot]),
				 VARSIZE_ANY_EXHDR(lz4dicts[slot]));
#endif
	return stream;
}
#endif							/* USE_LZ4 */

/*
 * Compress with the given dictionary using lz4.  The datum is laid out with
 * VARHDRSZ_COMPRESSED_LZ4_DICT bytes of header, the dictionary OID and then
 * the dictionary's fingerprint following the long compressed header, and
 * then the lz4 block.  The uncompressed size is recovered from va_tcinfo at
 * read time, so lz4's block format (which does not store it) is enough.
 */
static varlena *
lz4_dict_compress_datum(const varlena *value, Oid dictid)
{
#ifndef USE_LZ4
	NO_LZ4_SUPPORT();
	return NULL;
#else
	int32		valsize = VARSIZE_ANY_EXHDR(value);
	int32		max_size = LZ4_compressBound(valsize);
	LZ4_stream_t *stream;
	uint32		fingerprint;
	varlena    *tmp;
	int32		len;

	/* LZ4_compressBound() returns 0 for input it cannot handle */
	if (max_size <= 0 || !AllocSizeIsValid(max_size))
		elog(ERROR, "toast object size is too big");
	stream = lz4_dict_prepare_cstream(dictid, &fingerprint);

	tmp = (varlena *) palloc(max_size + VARHDRSZ_COMPRESSED_LZ4_DICT);
	len = LZ4_compress_fast_continue(stream,
									 VARDATA_ANY(value),
									 (char *) tmp + VARHDRSZ_COMPRESSED_LZ4_DICT,
									 valsize, max_size, 1);
	if (len <= 0)
		elog(ERROR, "lz4 compression failed");
	if (len > valsize)
	{
		pfree(tmp);
		return NULL;
	}
	memcpy((char *) tmp + VARHDRSZ_COMPRESSED_LONG, &dictid, sizeof(dictid));
	memcpy((char *) tmp + VARHDRSZ_COMPRESSED_DICT, &fingerprint,
		   sizeof(fingerprint));
	SET_VARSIZE_COMPRESSED(tmp, len + VARHDRSZ_COMPRESSED_LZ4_DICT);
	return tmp;
#endif
}

static varlena *
lz4_dict_decompress_datum(const varlena *value)
{
#ifndef USE_LZ4
	NO_LZ4_SUPPORT();
	return NULL;
#else
	Oid			dictid = toast_dict_datum_get_id(value);
	uint32		extsize = VARDATA_COMPRESSED_GET_EXTSIZE(value);
	uint32		fingerprint;
	uint32		value_fingerprint;
	bytea	   *dict;
	varlena    *result;
	int32		rawsize;

	if (VARSIZE(value) < VARHDRSZ_COMPRESSED_LZ4_DICT)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal("compressed dictionary data is corrupt")));
	dict = lz4_dict_get(dictid, &fingerprint);

	/*
	 * If the dictionary row of this OID is not the one the value was
	 * compressed with, which can only be the result of corruption or of a
	 * bug, say so rather than decoding with the wrong dictionary.
	 */
	memcpy(&value_fingerprint, (const char *) value + VARHDRSZ_COMPRESSED_DICT,
		   sizeof(value_fingerprint));
	if (value_fingerprint != fingerprint)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("compressed value does not match compression dictionary %u",
						dictid)));

	Assert(AllocSizeIsValid(extsize));	/* VARLENA_EXTSIZE_MASK ensures it */
	result = (varlena *) palloc(extsize + VARHDRSZ);
	rawsize = LZ4_decompress_safe_usingDict((const char *) value + VARHDRSZ_COMPRESSED_LZ4_DICT,
											VARDATA(result),
											VARSIZE(value) - VARHDRSZ_COMPRESSED_LZ4_DICT,
											extsize,
											VARDATA_ANY(dict),
											VARSIZE_ANY_EXHDR(dict));
	if (rawsize < 0 || (uint32) rawsize != extsize)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal("compressed lz4 data is corrupt")));
	SET_VARSIZE(result, rawsize + VARHDRSZ);
	return result;
#endif
}

/*
 * Prefix decompression.  lz4's block API cannot stop early, so a prefix of a
 * dictionary-compressed value decodes the whole value and then truncates,
 * exactly as the non-dictionary lz4 slice path does for values whose true
 * size exceeds the slice.
 */
static varlena *
lz4_dict_decompress_datum_slice(const varlena *value, int32 slicelength)
{
	varlena    *result;

	/* Caller must have checked the requested size, but verify. */
	if (!AllocSizeIsValid(slicelength))
		elog(ERROR, "toast object size is too big");
	result = lz4_dict_decompress_datum(value);
	if (VARSIZE(result) - VARHDRSZ > slicelength)
		SET_VARSIZE(result, slicelength + VARHDRSZ);
	return result;
}

/*
 * The lz4 dictionary codec.  See DictCompressRoutine in toast_dictionary.h.
 */
static const DictCompressRoutine lz4_dict_routine = {
	.compress = lz4_dict_compress_datum,
	.decompress = lz4_dict_decompress_datum,
	.decompress_slice = lz4_dict_decompress_datum_slice,
};

/*
 * The zstd dictionary codec.  See DictCompressRoutine in
 * toast_dictionary.h.
 */
static const DictCompressRoutine zstd_dict_routine = {
	.compress = zstd_dict_compress_datum,
	.decompress = zstd_dict_decompress_datum,
	.decompress_slice = zstd_dict_decompress_datum_slice,
};

/*
 * Pick the dictionary codec for a compression method char (for compress) or
 * for the method byte already in a datum (for decompress).  Adding a codec is
 * one case here plus its DictCompressRoutine.
 */
static const DictCompressRoutine *
dict_routine_for_method(char cmethod)
{
	switch (cmethod)
	{
		case TOAST_ZSTD_DICT_COMPRESSION:
			return &zstd_dict_routine;
		case TOAST_LZ4_DICT_COMPRESSION:
			return &lz4_dict_routine;
		default:
			elog(ERROR, "invalid dictionary compression method %c", cmethod);
			return NULL;		/* keep compiler quiet */
	}
}

static const DictCompressRoutine *
dict_routine_for_id(ToastCompressionId cmid)
{
	switch (cmid)
	{
		case TOAST_ZSTD_DICT_COMPRESSION_ID:
			return &zstd_dict_routine;
		case TOAST_LZ4_DICT_COMPRESSION_ID:
			return &lz4_dict_routine;
		case TOAST_INVALID_COMPRESSION_ID:
			ereport(ERROR,
					(errcode(ERRCODE_DATA_CORRUPTED),
					 errmsg_internal("compressed dictionary data is corrupt")));
			return NULL;		/* keep compiler quiet */
		default:
			elog(ERROR, "invalid dictionary compression method id %d", cmid);
			return NULL;		/* keep compiler quiet */
	}
}

/*
 * Compress value with dictid using the codec named by cmethod, laying out the
 * dictionary header.  Returns NULL if the value did not get smaller.
 */
varlena *
toast_dict_compress_datum(const varlena *value, char cmethod, Oid dictid)
{
	return dict_routine_for_method(cmethod)->compress(value, dictid);
}

/*
 * Decompress a dictionary-compressed datum, dispatching on its method byte.
 * The datum may come from disk, so the header is checked first: a malformed
 * one dispatches nowhere, and toast_dict_datum_get_id() then also checks there is
 * room for the dictionary OID.
 */
varlena *
toast_dict_decompress_datum(const varlena *value)
{
	ToastCompressionId cmid = toast_inline_compression_id(value);
	varlena    *result;

	result = dict_routine_for_id(cmid)->decompress(value);
	pgstat_count_toast_dict_decompressed();
	return result;
}

varlena *
toast_dict_decompress_datum_slice(const varlena *value, int32 slicelength)
{
	ToastCompressionId cmid = toast_inline_compression_id(value);
	varlena    *result;

	result = dict_routine_for_id(cmid)->decompress_slice(value, slicelength);
	pgstat_count_toast_dict_decompressed();
	return result;
}

/*
 * Delete the dictionaries of a relation (attnum == 0) or of one column, next
 * to RemoveStatistics().  The values that used them go away at the same time.
 */
void
RemoveToastDictionaries(Oid relid, AttrNumber attnum)
{
	Relation	drel;
	SysScanDesc scan;
	HeapTuple	tup;

	drel = table_open(ToastDictionaryRelationId, RowExclusiveLock);
	tup = dict_lookup(relid, attnum, false, drel, &scan);
	for (; HeapTupleIsValid(tup); tup = systable_getnext(scan))
		CatalogTupleDelete(drel, &tup->t_self);
	systable_endscan(scan);
	table_close(drel, RowExclusiveLock);
}

/*
 * After relid has been rewritten, no stored value references a dictionary
 * that toast_dictionary_keep() rejects: non-current ones, and all of those
 * of a column that no longer uses a dictionary method.  The rewrite
 * recompressed those values, so mark such dictionaries retired.  TRUNCATE
 * calls this too, having removed every value.  Caller holds
 * AccessExclusiveLock on relid.
 *
 * Dictionaries that an earlier transaction retired are deleted here; those
 * our own transaction retired are kept, since it may still hold values that
 * use them (see "Retirement" above).
 */
void
toast_dictionary_retire(Oid relid)
{
	Relation	drel;
	SysScanDesc scan;
	HeapTuple	tup;
	int			nretired = 0;
	int			ndeleted = 0;

	drel = table_open(ToastDictionaryRelationId, RowExclusiveLock);
	tup = dict_lookup(relid, 0, false, drel, &scan);
	for (; HeapTupleIsValid(tup); tup = systable_getnext(scan))
	{
		Form_pg_toast_dictionary d = (Form_pg_toast_dictionary) GETSTRUCT(tup);

		if (d->tdretired)
		{
			if (!dict_row_is_own(tup))
			{
				CatalogTupleDelete(drel, &tup->t_self);
				pgstat_count_toast_dict_dicts_deleted();
				ndeleted++;
			}
		}
		else if (!d->tdcurrent || !dict_column_uses_dict(relid, d->tdattnum))
		{
			HeapTuple	newtup = heap_copytuple(tup);
			Form_pg_toast_dictionary newd;

			newd = (Form_pg_toast_dictionary) GETSTRUCT(newtup);
			newd->tdcurrent = false;
			newd->tdretired = true;
			CatalogTupleUpdate(drel, &newtup->t_self, newtup);
			heap_freetuple(newtup);
			pgstat_count_toast_dict_dicts_retired();
			nretired++;
		}
	}
	systable_endscan(scan);
	table_close(drel, RowExclusiveLock);

	if (nretired > 0 || ndeleted > 0)
		ereport(DEBUG1,
				errmsg_internal("retired %d and deleted %d compression dictionaries of relation %u",
								nretired, ndeleted, relid));
}

/*
 * Insert a dictionary for rel.attnum.  If current, make it the column's
 * current dictionary, marking the previous current one non-current.  dictid
 * and retired may be given (binary upgrade); otherwise the OID is chosen
 * here.
 */
static Oid
dict_install(Relation rel, AttrNumber attnum, Oid dictid, bool current,
			 bool retired, const void *dict, size_t dictlen)
{
	Relation	drel;
	SysScanDesc scan;
	HeapTuple	tup;
	Datum		values[Natts_pg_toast_dictionary];
	bool		nulls[Natts_pg_toast_dictionary] = {0};
	bytea	   *dictval;

	drel = table_open(ToastDictionaryRelationId, RowExclusiveLock);

	if (current)
	{
		tup = dict_lookup(RelationGetRelid(rel), attnum, true, drel, &scan);
		if (tup)
		{
			HeapTuple	newtup = heap_copytuple(tup);

			((Form_pg_toast_dictionary) GETSTRUCT(newtup))->tdcurrent = false;
			CatalogTupleUpdate(drel, &newtup->t_self, newtup);
			heap_freetuple(newtup);
		}
		systable_endscan(scan);
	}

	if (!OidIsValid(dictid))
		dictid = GetNewOidWithIndex(drel, ToastDictionaryOidIndexId,
									Anum_pg_toast_dictionary_oid);
	dictval = (bytea *) palloc(dictlen + VARHDRSZ);
	SET_VARSIZE(dictval, dictlen + VARHDRSZ);
	memcpy(VARDATA(dictval), dict, dictlen);

	values[Anum_pg_toast_dictionary_oid - 1] = ObjectIdGetDatum(dictid);
	values[Anum_pg_toast_dictionary_tdrelid - 1] =
		ObjectIdGetDatum(RelationGetRelid(rel));
	values[Anum_pg_toast_dictionary_tdattnum - 1] = Int16GetDatum(attnum);
	values[Anum_pg_toast_dictionary_tdcurrent - 1] = BoolGetDatum(current);
	values[Anum_pg_toast_dictionary_tdretired - 1] = BoolGetDatum(retired);
	values[Anum_pg_toast_dictionary_tddict - 1] = PointerGetDatum(dictval);
	tup = heap_form_tuple(RelationGetDescr(drel), values, nulls);
	CatalogTupleInsert(drel, tup);
	heap_freetuple(tup);
	table_close(drel, RowExclusiveLock);

	/*
	 * The current dictionary of this column changed.  Invalidate the owning
	 * relation's relcache entry so backends drop the cached
	 * current-dictionary OID (toast_dictionary_current()) and pick up the new
	 * one.
	 */
	CacheInvalidateRelcache(rel);

	/* let a later call in the same command see this one's changes */
	CommandCounterIncrement();

	return dictid;
}

#ifdef USE_ZSTD
/*
 * Training a dictionary reads a sample of the column, as ANALYZE does, so
 * require what ANALYZE requires (see vacuum_is_permitted_for_relation()): the
 * MAINTAIN privilege on the table, or ownership of the database.
 */
static void
dict_check_privilege(Oid relid, Form_pg_class classform)
{
	AclResult	aclresult;

	if (object_ownercheck(DatabaseRelationId, MyDatabaseId, GetUserId()) &&
		!classform->relisshared)
		return;
	aclresult = pg_class_aclcheck(relid, GetUserId(), ACL_MAINTAIN);
	if (aclresult != ACLCHECK_OK)
		aclcheck_error(aclresult, get_relkind_objtype(classform->relkind),
					   NameStr(classform->relname));
}

/* Checks for pg_train_toast_dictionary(); returns attnum */
static AttrNumber
dict_check_column(Relation rel, const char *colname)
{
	AttrNumber	attnum;
	Form_pg_attribute att;

	if (IsCatalogRelation(rel))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot use compression dictionaries on a system catalog")));
	if (RELATION_IS_OTHER_TEMP(rel))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot use compression dictionaries on temporary tables of other sessions")));

	attnum = get_attnum(RelationGetRelid(rel), colname);
	if (attnum <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("column \"%s\" of relation \"%s\" does not exist",
						colname, RelationGetRelationName(rel))));
	att = TupleDescAttr(RelationGetDescr(rel), attnum - 1);
	if (!dict_method(att->attcompression))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("column \"%s\" does not use a dictionary compression method",
						colname)));
	if (!dict_attr_uses_dict(att))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("column \"%s\" does not compress its values",
						colname),
				 errdetail("Dictionaries are used only with storage EXTENDED or MAIN.")));
	return attnum;
}
#endif							/* USE_ZSTD */

/*
 * pg_train_toast_dictionary(rel regclass, col name, dict_size int4)
 *
 * Train a compression dictionary from the column's current values and make
 * it the column's current dictionary, used once this transaction commits.
 * The previous one stays readable until the next rewrite of the table
 * retires it.  Returns the new dictionary's OID, or NULL if zstd's trainer,
 * which both codecs use, could not train one from the values found.
 *
 * Takes ShareUpdateExclusiveLock, like ANALYZE: DML continues, concurrent
 * training and DDL wait.
 *
 * XXX: this samples the first DICT_MAX_SAMPLES rows of a seqscan.  Training
 * from ANALYZE's block sample is the natural follow-up once the lifecycle is
 * agreed on.
 */
Datum
pg_train_toast_dictionary(PG_FUNCTION_ARGS)
{
#ifndef USE_ZSTD
	/* both codecs train with zstd's dictionary builder */
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("training compression dictionaries is not supported by this build"),
			 errdetail("This functionality requires the server to be built with %s support.", "zstd")));
	PG_RETURN_NULL();
#else
	Oid			relid = PG_GETARG_OID(0);
	char	   *colname = NameStr(*PG_GETARG_NAME(1));
	int32		dict_size = PG_GETARG_INT32(2);
	Relation	rel;
	AttrNumber	attnum;
	TableScanDesc scan;
	TupleTableSlot *slot;
	StringInfoData samples;
	size_t	   *sizes;
	int			nsamples = 0;
	void	   *dictbuf;
	size_t		dictlen;
	Oid			dictid;
	HeapTuple	classtup;
	Form_pg_class classform;
	size_t		budget;
	size_t		valuelimit;
	MemoryContext workcxt,
				oldcxt;

	if (dict_size < DICT_MIN_SIZE || dict_size > DICT_MAX_SIZE)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("dictionary size must be between %d and %d bytes",
						DICT_MIN_SIZE, DICT_MAX_SIZE)));

	PreventCommandDuringRecovery("pg_train_toast_dictionary()");

	/*
	 * Check the relation kind and the caller's privilege before taking a lock
	 * on the table, so that an unprivileged caller (the function is
	 * executable by PUBLIC) cannot take ShareUpdateExclusiveLock on an
	 * arbitrary relation and block its maintenance just by failing a check,
	 * the way VACUUM and ANALYZE check first.  Check again once the lock is
	 * held, in case the privilege or the owner changed meanwhile.
	 */
	classtup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
	if (!HeapTupleIsValid(classtup))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("relation with OID %u does not exist", relid)));
	classform = (Form_pg_class) GETSTRUCT(classtup);
	if (classform->relkind != RELKIND_RELATION &&
		classform->relkind != RELKIND_MATVIEW)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("cannot train a compression dictionary for relation \"%s\"",
						NameStr(classform->relname)),
				 errdetail_relkind_not_supported(classform->relkind)));
	dict_check_privilege(relid, classform);
	ReleaseSysCache(classtup);

	rel = table_open(relid, ShareUpdateExclusiveLock);
	dict_check_privilege(relid, rel->rd_rel);
	attnum = dict_check_column(rel, colname);

	/*
	 * Sampling and training allocate up to DICT_SAMPLE_FACTOR times the
	 * dictionary size (about 100 MB at a 1 MB dictionary) plus the sizes
	 * array and the trained dictionary.  Do it in a short-lived context so a
	 * call across many columns or partitions in one query does not accumulate
	 * that in the caller's (executor) context.
	 */
	workcxt = AllocSetContextCreate(CurrentMemoryContext,
									"pg_train_toast_dictionary",
									ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(workcxt);

	/*
	 * zstd wants about DICT_SAMPLE_FACTOR times the dictionary size in
	 * samples, and its trainer needs at least a handful of them; so take at
	 * most a tenth of that budget from any one value, or a single wide value
	 * at the start of the table would use it all up.
	 */
	budget = (size_t) dict_size * DICT_SAMPLE_FACTOR;
	valuelimit = Min((size_t) DICT_SAMPLE_LIMIT, budget / 10);

	initStringInfo(&samples);
	sizes = palloc_array(size_t, DICT_MAX_SAMPLES);
	slot = table_slot_create(rel, NULL);
	scan = table_beginscan(rel, GetActiveSnapshot(), 0, NULL, 0);
	while (nsamples < DICT_MAX_SAMPLES &&
		   table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool		isnull;
		Datum		d = slot_getattr(slot, attnum, &isnull);
		varlena    *v;
		size_t		len;

		CHECK_FOR_INTERRUPTS();
		if (isnull)
			continue;
		v = detoast_attr_slice((varlena *) DatumGetPointer(d), 0,
							   valuelimit);
		len = VARSIZE_ANY_EXHDR(v);
		if (samples.len + len > budget)
		{
			pfree(v);
			break;
		}
		if (len >= 8)
		{
			appendBinaryStringInfo(&samples, VARDATA_ANY(v), len);
			sizes[nsamples++] = len;
		}
		pfree(v);
	}
	table_endscan(scan);
	ExecDropSingleTupleTableSlot(slot);

	dictbuf = palloc(dict_size);
	dictlen = nsamples == 0 ? 0 :
		ZDICT_trainFromBuffer(dictbuf, dict_size, samples.data, sizes,
							  nsamples);

	/*
	 * ZDICT always gives a dictionary a nonzero ID, which zstd then writes
	 * into each frame; zstd_dict_decompress_datum() relies on it to catch a
	 * value decoded with the wrong dictionary.
	 */
	if (nsamples > 0 && !ZDICT_isError(dictlen) &&
		ZSTD_getDictID_fromDict(dictbuf, dictlen) == 0)
		elog(ERROR, "trained compression dictionary has no dictionary ID");

	if (nsamples == 0 || ZDICT_isError(dictlen))
	{
		ereport(NOTICE,
				(errmsg("could not train a compression dictionary for column \"%s\" from %d values",
						colname, nsamples)));
		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(workcxt);
		table_close(rel, NoLock);
		PG_RETURN_NULL();
	}

	dictid = dict_install(rel, attnum, InvalidOid, true, false, dictbuf,
						  dictlen);
	pgstat_count_toast_dict_dicts_trained();

	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(workcxt);
	table_close(rel, NoLock);

	PG_RETURN_OID(dictid);
#endif
}

/* One output row of pg_toast_dictionary_usage() */
typedef struct DictUsage
{
	Oid			dictid;
	AttrNumber	attnum;
	bool		current;
	bool		retired;
	int64		nvalues;
	int64		raw_bytes;
	int64		stored_bytes;
} DictUsage;

/*
 * pg_toast_dictionary_usage(rel regclass)
 *
 * One row for each dictionary of rel, with the number of values of its
 * column compressed with it and their decompressed and stored sizes.
 * Dictionaries with no values are included, so it shows which ones a
 * rewrite would retire.  Reads every row of rel, and of each value only
 * the header of its compressed data; decompresses nothing.
 *
 * Requires the SELECT privilege on the table, since the counts describe its
 * contents.  Dictionaries of dropped columns are reported with a NULL
 * attname.
 */
Datum
pg_toast_dictionary_usage(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	Relation	drel;
	SysScanDesc dscan;
	HeapTuple	tup;
	AclResult	aclresult;
	DictUsage  *usage = NULL;
	int			nusage = 0;
	int			maxusage = 0;
	Bitmapset  *dictatts = NULL;
	TupleDesc	tupdesc;

	InitMaterializedSRF(fcinfo, 0);

	/* Check the privilege before locking, as pg_train_toast_dictionary() */
	aclresult = pg_class_aclcheck(relid, GetUserId(), ACL_SELECT);
	if (aclresult != ACLCHECK_OK)
		aclcheck_error(aclresult, get_relkind_objtype(get_rel_relkind(relid)),
					   get_rel_name(relid));

	/*
	 * The counts cover every row of the table, so they would tell a user
	 * subject to row-level security about rows the policies hide.
	 */
	if (check_enable_rls(relid, InvalidOid, false) == RLS_ENABLED)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("pg_toast_dictionary_usage() is not supported for tables with row-level security enabled for the current user")));
	rel = table_open(relid, AccessShareLock);
	if (rel->rd_rel->relkind != RELKIND_RELATION &&
		rel->rd_rel->relkind != RELKIND_MATVIEW)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("relation \"%s\" cannot have compression dictionaries",
						RelationGetRelationName(rel)),
				 errdetail_relkind_not_supported(rel->rd_rel->relkind)));
	tupdesc = RelationGetDescr(rel);

	/* List the dictionaries, and note the columns that have any. */
	drel = table_open(ToastDictionaryRelationId, AccessShareLock);
	tup = dict_lookup(relid, 0, false, drel, &dscan);
	for (; HeapTupleIsValid(tup); tup = systable_getnext(dscan))
	{
		Form_pg_toast_dictionary d = (Form_pg_toast_dictionary) GETSTRUCT(tup);

		if (nusage == maxusage)
		{
			maxusage = Max(8, maxusage * 2);
			usage = usage ? repalloc_array(usage, DictUsage, maxusage) :
				palloc_array(DictUsage, maxusage);
		}
		usage[nusage].dictid = d->oid;
		usage[nusage].attnum = d->tdattnum;
		usage[nusage].current = d->tdcurrent;
		usage[nusage].retired = d->tdretired;
		usage[nusage].nvalues = 0;
		usage[nusage].raw_bytes = 0;
		usage[nusage].stored_bytes = 0;
		nusage++;
		dictatts = bms_add_member(dictatts, d->tdattnum);
	}
	systable_endscan(dscan);
	table_close(drel, AccessShareLock);

	/* Count the values of those columns compressed with each dictionary. */
	if (nusage > 0)
	{
		TableScanDesc scan;
		TupleTableSlot *slot;
		MemoryContext tmpcxt;
		MemoryContext oldcxt;

		tmpcxt = AllocSetContextCreate(CurrentMemoryContext,
									   "pg_toast_dictionary_usage",
									   ALLOCSET_SMALL_SIZES);
		slot = table_slot_create(rel, NULL);
		scan = table_beginscan(rel, GetActiveSnapshot(), 0, NULL, 0);
		while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
		{
			int			attnum = -1;

			CHECK_FOR_INTERRUPTS();
			oldcxt = MemoryContextSwitchTo(tmpcxt);
			while ((attnum = bms_next_member(dictatts, attnum)) >= 0)
			{
				bool		isnull;
				Datum		value;
				Oid			dictid;

				/* also a dropped column's value, which is still stored */
				value = slot_getattr(slot, attnum, &isnull);
				if (isnull)
					continue;
				dictid = toast_get_dictionary_id((varlena *) DatumGetPointer(value));
				if (!OidIsValid(dictid))
					continue;
				for (int i = 0; i < nusage; i++)
				{
					if (usage[i].dictid == dictid && usage[i].attnum == attnum)
					{
						usage[i].nvalues++;
						usage[i].raw_bytes += toast_raw_datum_size(value) - VARHDRSZ;
						usage[i].stored_bytes += toast_datum_size(value);
						break;
					}
				}
			}
			MemoryContextSwitchTo(oldcxt);
			MemoryContextReset(tmpcxt);
		}
		table_endscan(scan);
		ExecDropSingleTupleTableSlot(slot);
		MemoryContextDelete(tmpcxt);
	}

	for (int i = 0; i < nusage; i++)
	{
		Datum		values[8];
		bool		nulls[8] = {0};
		Form_pg_attribute att = TupleDescAttr(tupdesc, usage[i].attnum - 1);

		values[0] = Int16GetDatum(usage[i].attnum);
		if (att->attisdropped)
			nulls[1] = true;
		else
			values[1] = NameGetDatum(&att->attname);
		values[2] = ObjectIdGetDatum(usage[i].dictid);
		values[3] = BoolGetDatum(usage[i].current);
		values[4] = BoolGetDatum(usage[i].retired);
		values[5] = Int64GetDatum(usage[i].nvalues);
		values[6] = Int64GetDatum(usage[i].raw_bytes);
		values[7] = Int64GetDatum(usage[i].stored_bytes);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	table_close(rel, AccessShareLock);
	return (Datum) 0;
}

/*
 * binary_upgrade_add_toast_dictionary(rel regclass, attnum int2, dictid oid,
 *									   current bool, retired bool, dict bytea)
 *
 * pg_upgrade copies the heap files as they are, and with them the dictionary
 * OIDs embedded in each datum, so dictionaries are restored with their OIDs.
 */
Datum
binary_upgrade_add_toast_dictionary(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	AttrNumber	attnum = PG_GETARG_INT16(1);
	Oid			dictid = PG_GETARG_OID(2);
	bool		current = PG_GETARG_BOOL(3);
	bool		retired = PG_GETARG_BOOL(4);
	bytea	   *dict = PG_GETARG_BYTEA_PP(5);
	Relation	rel;

	if (!IsBinaryUpgrade)
		ereport(ERROR,
				(errcode(ERRCODE_CANT_CHANGE_RUNTIME_PARAM),
				 errmsg("function can only be called when server is in binary upgrade mode")));

	/*
	 * No dict_check_column() here: the column may have been switched to
	 * another compression method, or dropped, with old values still using
	 * these dictionaries until the table is rewritten.  pg_dump restores
	 * physical column numbers, so attnum is stable.
	 */
	rel = table_open(relid, AccessExclusiveLock);
	if (attnum <= 0 || attnum > RelationGetNumberOfAttributes(rel))
		elog(ERROR, "invalid attribute number %d for relation %u",
			 attnum, relid);
	if (current && retired)
		elog(ERROR, "a retired compression dictionary cannot be current");
	dict_install(rel, attnum, dictid, current, retired, VARDATA_ANY(dict),
				 VARSIZE_ANY_EXHDR(dict));
	table_close(rel, NoLock);

	PG_RETURN_VOID();
}
