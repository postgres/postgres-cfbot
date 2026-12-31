-- MCV import validation is independent of planner slot selection.
CREATE SCHEMA stats_import_mcv;
CREATE TABLE stats_import_mcv.none (v integer) WITH (autovacuum_enabled = false);
CREATE TABLE stats_import_mcv.freq (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);
CREATE TABLE stats_import_mcv.sorted (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);
CREATE TABLE stats_import_mcv.both (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);

CREATE FUNCTION stats_import_mcv.restore(relname text,
  vals text DEFAULT NULL, freqs real[] DEFAULT NULL,
  sorted_vals text DEFAULT NULL, sorted_freqs real[] DEFAULT NULL)
RETURNS boolean LANGUAGE SQL
BEGIN ATOMIC
  SELECT pg_restore_attribute_stats(
    'schemaname', 'stats_import_mcv', 'relname', relname,
    'attname', 'v', 'inherited', false,
    'most_common_vals', vals, 'most_common_freqs', freqs,
    'most_common_vals_value_sorted', sorted_vals,
    'most_common_freqs_value_sorted', sorted_freqs);
END;

-- No MCVs, kind 1 alone, and both kinds are accepted.  Kind 8 alone is not.
-- The paired lists deliberately have different orders.
SELECT stats_import_mcv.restore('none');
SELECT stats_import_mcv.restore('freq', '{3,1,2}', '{0.5,0.3,0.2}');
SELECT stats_import_mcv.restore('sorted', NULL, NULL, '{1,2,3}', '{0.3,0.2,0.5}');
SELECT stats_import_mcv.restore('both', '{3,1,2}', '{0.5,0.3,0.2}',
                              '{1,2,3}', '{0.3,0.2,0.5}');
SELECT tablename, most_common_vals IS NOT NULL AS has_freq,
       most_common_vals_value_sorted IS NOT NULL AS has_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv'
ORDER BY tablename;

-- A missing counterpart can be added in a separate call.  NULL arguments
-- retain existing slots, and a consistent partial update remains valid.
SELECT stats_import_mcv.restore('freq', NULL, NULL, '{1,2,3}', '{0.3,0.2,0.5}');
SELECT stats_import_mcv.restore('sorted', '{3,1,2}', '{0.5,0.3,0.2}');
SELECT stats_import_mcv.restore('sorted', NULL, NULL, '{1,2,3}', '{0.3,0.2,0.5}');
SELECT stats_import_mcv.restore('both', '{3,1,2}', '{0.5,0.3,0.2}');
SELECT stats_import_mcv.restore('both', NULL, NULL, '{1,2,3}', '{0.3,0.2,0.5}');
SELECT stats_import_mcv.restore('both');

-- Repair statistics made by an earlier patch that allowed kind 8 alone.
-- A metadata-only import must reject that state and retain all old fields.
CREATE TABLE stats_import_mcv.legacy (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('legacy', '{3,1,2}', '{0.5,0.3,0.2}',
                              '{1,2,3}', '{0.3,0.2,0.5}');
UPDATE pg_statistic SET stakind1 = 0, staop1 = 0, stacoll1 = 0,
  stavalues1 = NULL, stanumbers1 = NULL
WHERE starelid = 'stats_import_mcv.legacy'::regclass AND staattnum = 1;
SELECT pg_restore_attribute_stats('schemaname', 'stats_import_mcv',
  'relname', 'legacy', 'attname', 'v', 'inherited', false, 'avg_width', 17);
SELECT avg_width, most_common_vals IS NOT NULL AS has_freq,
       most_common_vals_value_sorted IS NOT NULL AS has_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv' AND tablename = 'legacy';
SELECT stats_import_mcv.restore('legacy', NULL, NULL, '{1,2,3}', '{0.3,0.2,0.5}');
SELECT stats_import_mcv.restore('legacy', '{3,1,2}', '{0.5,0.3,0.2}');
SELECT most_common_vals IS NOT NULL AS has_freq,
       most_common_vals_value_sorted IS NOT NULL AS has_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv' AND tablename = 'legacy';

-- Every failed update must leave all old statistics on this attribute intact.
CREATE FUNCTION stats_import_mcv.rejected(vals text, freqs real[],
                                        sorted_vals text, sorted_freqs real[])
RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE
  oldstats jsonb;
  newstats jsonb;
  restored boolean;
BEGIN
  SELECT to_jsonb(s) INTO oldstats FROM pg_statistic s
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
  restored := stats_import_mcv.restore('both', vals, freqs,
                                     sorted_vals, sorted_freqs);
  SELECT to_jsonb(s) INTO newstats FROM pg_statistic s
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
  RETURN restored IS FALSE AND oldstats = newstats;
END;
$$;

SELECT label, stats_import_mcv.rejected(vals, freqs, sorted_vals, sorted_freqs)
FROM (VALUES
  ('different_counts', NULL, NULL, '{1,2}', '{0.3,0.2}'::real[]),
  ('different_values', '{4,1,2}', '{0.5,0.3,0.2}'::real[], NULL, NULL),
  ('different_frequencies', NULL, NULL, '{1,2,3}', '{0.4,0.2,0.4}'::real[]),
  ('wrong_pairing', '{3,2,1}', '{0.5,0.3,0.2}'::real[], NULL, NULL),
  ('negative_frequency', NULL, NULL, '{1,2,3}', '{-0.1,0.2,0.5}'::real[]),
  ('zero_frequency', NULL, NULL, '{1,2,3}', '{0,0.2,0.5}'::real[]),
  ('large_frequency', NULL, NULL, '{1,2,3}', '{1.1,0.2,0.5}'::real[]),
  ('nan_frequency', NULL, NULL, '{1,2,3}', '{NaN,0.2,0.5}'::real[]),
  ('infinite_frequency', NULL, NULL, '{1,2,3}', '{Infinity,0.2,0.5}'::real[]),
  ('excess_total', NULL, NULL, '{1,2,3}', '{0.4,0.4,0.4}'::real[]),
  ('frequency_order', '{1,2,3}', '{0.3,0.5,0.2}'::real[], NULL, NULL),
  ('value_order', NULL, NULL, '{2,1,3}', '{0.2,0.3,0.5}'::real[]),
  ('duplicate_value', NULL, NULL, '{1,1,3}', '{0.3,0.2,0.5}'::real[]),
  ('null_value', NULL, NULL, '{1,NULL,3}', '{0.3,0.2,0.5}'::real[]),
  ('null_frequency', NULL, NULL, '{1,2,3}', '{0.3,NULL,0.5}'::real[]),
  ('empty_values', NULL, NULL, '{}', '{0.3,0.2,0.5}'::real[]),
  ('empty_frequencies', NULL, NULL, '{1,2,3}', '{}'::real[]),
  ('array_dimensions', NULL, NULL, '{1,2,3}', '{{0.3,0.2,0.5}}'::real[]),
  ('length_mismatch', NULL, NULL, '{1,2,3}', '{0.3,0.2}'::real[]),
  -- Even a valid changed counterpart must not be committed on failure.
  ('bad_freq_good_sorted', '{1,BAD,3}', '{0.5,0.3,0.2}'::real[],
                           '{1,2,4}', '{0.3,0.2,0.5}'::real[]),
  ('good_freq_bad_sorted', '{4,1,2}', '{0.5,0.3,0.2}'::real[],
                           '{1,BAD,4}', '{0.3,0.2,0.5}'::real[]),
  ('missing_freq_arg', '{4,1,2}', NULL,
                       '{1,2,4}', '{0.3,0.2,0.5}'::real[]),
  ('missing_sorted_arg', '{4,1,2}', '{0.5,0.3,0.2}'::real[],
                         NULL, '{0.3,0.2,0.5}'::real[])
) AS cases(label, vals, freqs, sorted_vals, sorted_freqs);

-- A conflicting partial update rejects the MCV changes, while unrelated
-- attribute statistics retain the existing WARNING-and-partial-update API.
SELECT pg_restore_attribute_stats('schemaname', 'stats_import_mcv',
  'relname', 'both', 'attname', 'v', 'inherited', false,
  'avg_width', 17, 'most_common_vals', '{4,1,2}'::text,
  'most_common_freqs', '{0.5,0.3,0.2}'::real[]);
SELECT avg_width, most_common_vals, most_common_freqs,
       most_common_vals_value_sorted, most_common_freqs_value_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv' AND tablename = 'both';

-- Updating both lists together succeeds, including ties in frequency.
SELECT stats_import_mcv.restore('both', '{4,2,1}', '{0.4,0.3,0.3}',
                              '{1,2,4}', '{0.3,0.3,0.4}');
SELECT most_common_vals, most_common_vals_value_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv' AND tablename = 'both';
-- Reordering equally frequent kind-1 values needs no change to kind 8.
SELECT stats_import_mcv.restore('both', '{4,1,2}', '{0.4,0.3,0.3}');

-- Allow the rounding error from storing individual frequencies as float4.
CREATE TABLE stats_import_mcv.rounding (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('rounding', '{1,2}', '{0.6,0.4}',
                              '{1,2}', '{0.6,0.4}');

-- Consistency compares exact representations, not only SQL equality.
CREATE TABLE stats_import_mcv.numeric_values (v numeric)
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('numeric_values', '{1,2}', '{0.6,0.4}',
                              '{1.0,2}', '{0.6,0.4}');
SELECT stats_import_mcv.restore('numeric_values', '{1.0,2}', '{0.6,0.4}',
                              '{1.0,2}', '{0.6,0.4}');
CREATE DOMAIN stats_import_mcv.intdomain AS integer;
CREATE TABLE stats_import_mcv.domain_values (v stats_import_mcv.intdomain)
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('domain_values', '{3,1,2}', '{0.5,0.3,0.2}',
                              '{1,2,3}', '{0.3,0.2,0.5}');
CREATE TABLE stats_import_mcv.no_order (v json)
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('no_order', '{1,2}', '{0.6,0.4}',
                              '{1,2}', '{0.6,0.4}');

-- A larger permutation checks that matching is independent of array indexes.
CREATE TABLE stats_import_mcv.many (LIKE stats_import_mcv.none)
  WITH (autovacuum_enabled = false);
WITH items AS (
  SELECT g, (((g * 37) % 101 + 1)::double precision / 10000)::real AS f
  FROM generate_series(1,99) g
)
SELECT stats_import_mcv.restore('many',
  array_agg(g ORDER BY f DESC)::text, array_agg(f ORDER BY f DESC),
  array_agg(g ORDER BY g)::text, array_agg(f ORDER BY g)) FROM items;
SELECT cardinality(most_common_freqs) AS count_freq,
       cardinality(most_common_freqs_value_sorted) AS count_sorted
FROM pg_stats WHERE schemaname = 'stats_import_mcv' AND tablename = 'many';

-- These distinct text values have identical hashes.  A collision must neither
-- be treated as a duplicate nor allow a mismatched value-frequency pairing.
CREATE TABLE stats_import_mcv.collision (v text COLLATE "C")
  WITH (autovacuum_enabled = false);
SELECT hashtext('15601' COLLATE "C") = hashtext('180514' COLLATE "C") AS collision;
SELECT stats_import_mcv.restore('collision', '{180514,15601}', '{0.6,0.4}',
                              '{15601,180514}', '{0.4,0.6}');
SELECT stats_import_mcv.restore('collision', NULL, NULL,
                              '{15601,180514}', '{0.6,0.4}');
SELECT most_common_vals, most_common_freqs, most_common_vals_value_sorted,
       most_common_freqs_value_sorted FROM pg_stats
WHERE schemaname = 'stats_import_mcv' AND tablename = 'collision';

CREATE TABLE stats_import_mcv.long_values (v text COLLATE "C")
  WITH (autovacuum_enabled = false);
SELECT stats_import_mcv.restore('long_values',
  ARRAY[repeat('z',2048),repeat('a',2048)]::text, '{0.6,0.4}',
  ARRAY[repeat('a',2048),repeat('z',2048)]::text, '{0.4,0.6}');

-- Expression MCVs use the same checks.  As for other expression import
-- failures, an invalid expression prevents replacing the old expression array.
CREATE STATISTICS stats_import_mcv.expr ON (v + 0), (v + 1)
  FROM stats_import_mcv.none;
CREATE FUNCTION stats_import_mcv.restore_expr(expr jsonb)
RETURNS boolean LANGUAGE SQL
BEGIN ATOMIC
  SELECT pg_restore_extended_stats('schemaname', 'stats_import_mcv',
    'relname', 'none', 'statistics_schemaname', 'stats_import_mcv',
    'statistics_name', 'expr', 'inherited', false,
    'exprs', jsonb_build_array(expr,
      '{"most_common_vals":"{1}","most_common_freqs":"{0.5}"}'::jsonb));
END;
SELECT stats_import_mcv.restore_expr('{}');
SELECT stats_import_mcv.restore_expr(
  '{"most_common_vals":"{3,1,2}","most_common_freqs":"{0.5,0.3,0.2}"}');
SELECT stats_import_mcv.restore_expr(
  '{"most_common_vals_value_sorted":"{1,2,3}","most_common_freqs_value_sorted":"{0.3,0.2,0.5}"}');
SELECT stats_import_mcv.restore_expr(
  '{"most_common_vals":"{3,1,2}","most_common_freqs":"{0.5,0.3,0.2}",
    "most_common_vals_value_sorted":"{1,2,3}","most_common_freqs_value_sorted":"{0.3,0.2,0.5}"}');

CREATE FUNCTION stats_import_mcv.rejected_expr(expr jsonb)
RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE
  restored boolean;
  oldstats jsonb;
  newstats jsonb;
BEGIN
  SELECT to_jsonb(s) INTO oldstats FROM pg_statistic_ext_data s
    WHERE stxoid = (SELECT oid FROM pg_statistic_ext
                   WHERE stxnamespace = 'stats_import_mcv'::regnamespace
                     AND stxname = 'expr');
  restored := stats_import_mcv.restore_expr(expr);
  SELECT to_jsonb(s) INTO newstats FROM pg_statistic_ext_data s
    WHERE stxoid = (SELECT oid FROM pg_statistic_ext
                   WHERE stxnamespace = 'stats_import_mcv'::regnamespace
                     AND stxname = 'expr');
  RETURN restored IS FALSE AND oldstats = newstats;
END;
$$;
SELECT label, stats_import_mcv.rejected_expr(expr::jsonb)
FROM (VALUES
  ('value_sorted_only', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{0.3,0.2}"}'),
  ('different_values', '{"most_common_vals":"{3,1,2}","most_common_freqs":"{0.5,0.3,0.2}","most_common_vals_value_sorted":"{1,2,4}","most_common_freqs_value_sorted":"{0.3,0.2,0.5}"}'),
  ('different_counts', '{"most_common_vals":"{3,1,2}","most_common_freqs":"{0.5,0.3,0.2}","most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{0.3,0.2}"}'),
  ('wrong_pairing', '{"most_common_vals":"{3,2,1}","most_common_freqs":"{0.5,0.3,0.2}","most_common_vals_value_sorted":"{1,2,3}","most_common_freqs_value_sorted":"{0.3,0.2,0.5}"}'),
  ('value_order', '{"most_common_vals":"{1,2}","most_common_freqs":"{0.3,0.2}","most_common_vals_value_sorted":"{2,1}","most_common_freqs_value_sorted":"{0.2,0.3}"}'),
  ('duplicate_value', '{"most_common_vals_value_sorted":"{1,1}","most_common_freqs_value_sorted":"{0.3,0.2}"}'),
  ('nan_frequency', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{NaN,0.2}"}'),
  ('negative_frequency', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{-0.1,0.2}"}'),
  ('infinite_frequency', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{Infinity,0.2}"}'),
  ('excess_total', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{0.8,0.8}"}'),
  ('frequency_order', '{"most_common_vals":"{1,2}","most_common_freqs":"{0.2,0.3}"}'),
  ('missing_pair', '{"most_common_vals_value_sorted":"{1,2}"}'),
  ('null_frequency', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{NULL,0.2}"}'),
  ('empty_values', '{"most_common_vals_value_sorted":"{}","most_common_freqs_value_sorted":"{0.2}"}'),
  ('length_mismatch', '{"most_common_vals_value_sorted":"{1,2}","most_common_freqs_value_sorted":"{0.2}"}')
) AS cases(label, expr);

-- Kind 1 records equality; kind 8 records its actual ordering operator.
-- Check both import paths and freshly generated column/expression statistics.
CREATE FUNCTION stats_import_mcv.has_operator_pair(s pg_statistic)
RETURNS boolean LANGUAGE SQL
BEGIN ATOMIC
  SELECT count(*) FILTER (WHERE kind = 1 AND op = '=(integer,integer)'::regoperator) = 1
     AND count(*) FILTER (WHERE kind = 8 AND op = '<(integer,integer)'::regoperator) = 1
  FROM (VALUES (s.stakind1, s.staop1), (s.stakind2, s.staop2),
               (s.stakind3, s.staop3), (s.stakind4, s.staop4),
               (s.stakind5, s.staop5), (s.stakind6, s.staop6)) slots(kind, op);
END;
CREATE TABLE stats_import_mcv.generated AS
  SELECT g % 3 AS v FROM generate_series(1,300) g;
ALTER TABLE stats_import_mcv.generated SET (autovacuum_enabled = false);
CREATE STATISTICS stats_import_mcv.generated_expr ON (v + 1)
  FROM stats_import_mcv.generated;
ANALYZE stats_import_mcv.generated;
DO $$
DECLARE
  s pg_statistic;
  badop oid;
  before_stats jsonb;
  restored boolean;
BEGIN
  FOR s IN SELECT * FROM pg_statistic
    WHERE starelid IN ('stats_import_mcv.both'::regclass,
                      'stats_import_mcv.generated'::regclass) AND staattnum = 1
  LOOP
    ASSERT stats_import_mcv.has_operator_pair(s), 'incorrect column MCV operators';
  END LOOP;
  FOR s IN SELECT (d.stxdexpr[1]).* FROM pg_statistic_ext_data d
    JOIN pg_statistic_ext e ON e.oid = d.stxoid
    WHERE e.stxnamespace = 'stats_import_mcv'::regnamespace
      AND e.stxname IN ('expr', 'generated_expr')
  LOOP
    ASSERT stats_import_mcv.has_operator_pair(s), 'incorrect expression MCV operators';
  END LOOP;

  -- Reject old kind-8 equality metadata and the wrong sorting direction.
  -- Metadata-only imports must leave every field unchanged on rejection.
  FOREACH badop IN ARRAY ARRAY['=(integer,integer)'::regoperator::oid,
                              '>(integer,integer)'::regoperator::oid]
  LOOP
    UPDATE pg_statistic SET staop2 = badop
      WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
    SELECT to_jsonb(t) INTO before_stats FROM pg_statistic t
      WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
    restored := pg_restore_attribute_stats('schemaname', 'stats_import_mcv',
      'relname', 'both', 'attname', 'v', 'inherited', false, 'avg_width', 91);
    ASSERT restored IS FALSE, 'accepted invalid kind-8 operator';
    ASSERT before_stats = (SELECT to_jsonb(t) FROM pg_statistic t
      WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1),
      'failed metadata import changed statistics';
  END LOOP;
  UPDATE pg_statistic SET staop2 = '<(integer,integer)'::regoperator,
                          staop1 = '<>(integer,integer)'::regoperator
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
  SELECT to_jsonb(t) INTO before_stats FROM pg_statistic t
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
  restored := pg_restore_attribute_stats('schemaname', 'stats_import_mcv',
    'relname', 'both', 'attname', 'v', 'inherited', false, 'avg_width', 91);
  ASSERT restored IS FALSE, 'accepted incompatible kind-1 operator';
  ASSERT before_stats = (SELECT to_jsonb(t) FROM pg_statistic t
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1),
    'failed equality metadata import changed statistics';
  UPDATE pg_statistic SET staop1 = '=(integer,integer)'::regoperator
    WHERE starelid = 'stats_import_mcv.both'::regclass AND staattnum = 1;
END;
$$;

-- Generate kind 8 from the final kind-1 members, including a frequency tie.
-- The histogram must use the same members after they are sorted by position.
CREATE TABLE stats_import_mcv.generated_order AS
  SELECT v FROM (VALUES (10,6), (20,6), (30,9), (40,2)) AS counts(v,n)
  CROSS JOIN LATERAL generate_series(1,n);
ALTER TABLE stats_import_mcv.generated_order SET (autovacuum_enabled = false);
ALTER TABLE stats_import_mcv.generated_order ALTER COLUMN v SET STATISTICS 2;
ANALYZE stats_import_mcv.generated_order;
SELECT most_common_vals::text AS freq_order,
       most_common_vals_value_sorted::text AS value_order,
       most_common_freqs[1] = most_common_freqs_value_sorted[2] AND
       most_common_freqs[2] = most_common_freqs_value_sorted[1] AS same_frequencies,
       histogram_bounds::text AS remaining_values
FROM pg_stats
WHERE schemaname = 'stats_import_mcv' AND tablename = 'generated_order';

-- Kind 8 still needs value order when there is no histogram to generate.
DELETE FROM stats_import_mcv.generated_order WHERE v = 40;
ANALYZE stats_import_mcv.generated_order;
SELECT most_common_vals::text AS freq_order,
       most_common_vals_value_sorted::text AS value_order,
       histogram_bounds IS NULL AS no_histogram
FROM pg_stats
WHERE schemaname = 'stats_import_mcv' AND tablename = 'generated_order';

-- A singleton needs no sort; an empty MCV list produces neither kind.
DELETE FROM stats_import_mcv.generated_order WHERE v <> 30;
ANALYZE stats_import_mcv.generated_order;
SELECT most_common_vals::text AS freq_order,
       most_common_vals_value_sorted::text AS value_order,
       most_common_freqs = '{1}'::real[] AND
       most_common_freqs_value_sorted = '{1}'::real[] AS full_frequency
FROM pg_stats
WHERE schemaname = 'stats_import_mcv' AND tablename = 'generated_order';
TRUNCATE stats_import_mcv.generated_order;
INSERT INTO stats_import_mcv.generated_order SELECT generate_series(1,20);
ANALYZE stats_import_mcv.generated_order;
SELECT most_common_vals IS NULL AS no_freq_mcv,
       most_common_vals_value_sorted IS NULL AS no_value_mcv,
       histogram_bounds IS NOT NULL AS has_histogram
FROM pg_stats
WHERE schemaname = 'stats_import_mcv' AND tablename = 'generated_order';

-- Boolean estimates must use the frequency-sorted first MCV.  An imported
-- list need not account for the whole non-null population, so deriving the
-- other boolean frequency from the value-sorted first item changes estimates.
CREATE TABLE stats_import_mcv.boolean_order AS
  SELECT g % 2 = 0 AS v FROM generate_series(1,1000) g;
ALTER TABLE stats_import_mcv.boolean_order SET (autovacuum_enabled = false);
SELECT pg_restore_relation_stats('schemaname', 'stats_import_mcv',
  'relname', 'boolean_order',
  'relpages', GREATEST(1, pg_relation_size('stats_import_mcv.boolean_order') /
                        current_setting('block_size')::integer)::integer,
  'reltuples', 1000::real);
SELECT pg_restore_attribute_stats('schemaname', 'stats_import_mcv',
  'relname', 'boolean_order', 'attname', 'v', 'inherited', false,
  'null_frac', 0.1::real, 'avg_width', 1, 'n_distinct', 2::real,
  'most_common_vals', '{t,f}', 'most_common_freqs', '{0.3,0.2}'::real[],
  'most_common_vals_value_sorted', '{f,t}',
  'most_common_freqs_value_sorted', '{0.2,0.3}'::real[]);
CREATE STATISTICS stats_import_mcv.boolean_expr ON ((v::integer) = 1)
  FROM stats_import_mcv.boolean_order;
SELECT pg_restore_extended_stats('schemaname', 'stats_import_mcv',
  'relname', 'boolean_order', 'statistics_schemaname', 'stats_import_mcv',
  'statistics_name', 'boolean_expr', 'inherited', false,
  'exprs', '[{"null_frac":"0.1","avg_width":"1","n_distinct":"2",
             "most_common_vals":"{t,f}","most_common_freqs":"{0.3,0.2}",
             "most_common_vals_value_sorted":"{f,t}",
             "most_common_freqs_value_sorted":"{0.2,0.3}"}]'::jsonb);
DO $$
DECLARE
  representation integer;
  subject text;
  predicate text;
  expected_rows integer;
  plan json;
BEGIN
  FOR representation IN 1..2 LOOP
    FOREACH subject IN ARRAY ARRAY['v', '(v::integer = 1)']
    LOOP
      FOR predicate, expected_rows IN
        SELECT * FROM (VALUES ('IS TRUE', 300), ('IS NOT TRUE', 700),
                              ('IS FALSE', 600), ('IS NOT FALSE', 400),
                              ('IS UNKNOWN', 100), ('IS NOT UNKNOWN', 900))
                      AS expectations(predicate, expected_rows)
      LOOP
        EXECUTE 'EXPLAIN (FORMAT JSON) SELECT * FROM '
                'stats_import_mcv.boolean_order WHERE ' || subject || ' ' ||
                predicate INTO plan;
        ASSERT (plan->0->'Plan'->>'Plan Rows')::integer = expected_rows,
               format('unexpected estimate for %s %s: %s', subject, predicate, plan);
      END LOOP;
    END LOOP;
    -- Repeat all six predicates with kind 1 alone.
    UPDATE pg_statistic SET stakind2 = 0
      WHERE starelid = 'stats_import_mcv.boolean_order'::regclass
        AND staattnum = 1 AND stakind2 = 8;
    UPDATE pg_statistic_ext_data d
      SET stxdexpr[1] = jsonb_populate_record(d.stxdexpr[1], '{"stakind2":0}')
      WHERE stxoid = (SELECT oid FROM pg_statistic_ext
                     WHERE stxnamespace = 'stats_import_mcv'::regnamespace
                       AND stxname = 'boolean_expr');
  END LOOP;
END;
$$;

-- Input conversion may drop both a column and its domain.  Check before
-- parsing another MCV list or consulting the converted array's type metadata.
CREATE FUNCTION stats_import_mcv.drop_domain_during_import(v integer)
RETURNS boolean LANGUAGE plpgsql AS $$
BEGIN
  IF v = 99 THEN
    DROP DOMAIN stats_import_mcv.reentrant_dom CASCADE;
  ELSIF v = 97 AND EXISTS (SELECT FROM pg_attribute
    WHERE attrelid = 'stats_import_mcv.reentrant'::regclass
      AND attname = 'v' AND NOT attisdropped) THEN
    ALTER TABLE stats_import_mcv.reentrant RENAME COLUMN v TO renamed;
  ELSIF v = 96 THEN
    DROP DOMAIN stats_import_mcv.reentrant_dom CASCADE;
    ALTER TABLE stats_import_mcv.reentrant RENAME COLUMN spare TO v;
  END IF;
  RETURN true;
END;
$$;
CREATE DOMAIN stats_import_mcv.reentrant_dom AS integer
  CHECK (stats_import_mcv.drop_domain_during_import(VALUE));
CREATE TABLE stats_import_mcv.reentrant
  (v stats_import_mcv.reentrant_dom, spare integer);
CREATE STATISTICS stats_import_mcv.reentrant_stat ON (COALESCE(v, v))
  FROM stats_import_mcv.reentrant;

-- Suppress cascade notices and the soft conversion warning in these cases.
-- Unexpected errors and assertion failures still fail the regression test.
SET client_min_messages = error;
DO $$
DECLARE
  c record;
  oldstats jsonb;
  oldextstats jsonb;
  exprdata jsonb;
  target_oid oid;
BEGIN
  ASSERT stats_import_mcv.restore('reentrant', '{1}', '{1}', '{1}', '{1}');
  ASSERT pg_restore_extended_stats(
    'schemaname', 'stats_import_mcv', 'relname', 'reentrant',
    'statistics_schemaname', 'stats_import_mcv',
    'statistics_name', 'reentrant_stat', 'inherited', false,
    'exprs', '[{"most_common_vals":"{1}","most_common_freqs":"{1}",
               "most_common_vals_value_sorted":"{1}",
               "most_common_freqs_value_sorted":"{1}"}]'::jsonb);
  SELECT to_jsonb(s) INTO STRICT oldstats FROM pg_statistic s
    WHERE starelid = 'stats_import_mcv.reentrant'::regclass AND staattnum = 1;
  SELECT oid INTO STRICT target_oid FROM pg_statistic_ext
    WHERE stxnamespace = 'stats_import_mcv'::regnamespace
      AND stxname = 'reentrant_stat';
  SELECT to_jsonb(d) INTO STRICT oldextstats FROM pg_statistic_ext_data d
    WHERE stxoid = target_oid;

  FOR c IN SELECT * FROM (VALUES
    ('kind1', '{99}'::text, NULL::text),
    ('first_list', '{99}', '{1}'),
    ('second_list', '{1}', '{99}'),
    ('kind8', NULL, '{99}'),
    -- Replacing the name must not hide deletion of the original attribute.
    ('same_name_replacement', '{96}', NULL),
    -- A later invalid element fails conversion after the domain check ran.
    ('first_failed_conversion', '{99,BAD}', '{1}'),
    ('second_failed_conversion', '{1}', '{99,BAD}')
  ) AS cases(label, vals, sorted_vals)
  LOOP
    BEGIN
      PERFORM pg_restore_attribute_stats(
        'schemaname', 'stats_import_mcv', 'relname', 'reentrant',
        'attname', 'v', 'inherited', false, 'avg_width', 99,
        'most_common_vals', c.vals,
        'most_common_freqs', CASE WHEN c.vals IS NOT NULL THEN '{1}'::real[] END,
        'most_common_vals_value_sorted', c.sorted_vals,
        'most_common_freqs_value_sorted',
          CASE WHEN c.sorted_vals IS NOT NULL THEN '{1}'::real[] END);
      RAISE EXCEPTION 'column import did not detect deletion: %', c.label;
    EXCEPTION WHEN undefined_column THEN
      ASSERT SQLERRM = 'could not restore statistics for column "v": it was dropped during the import',
        format('unexpected error for %s: %s', c.label, SQLERRM);
    END;

    -- The error must roll back the DDL and every part of the stats update.
    ASSERT EXISTS (SELECT FROM pg_attribute
      WHERE attrelid = 'stats_import_mcv.reentrant'::regclass
        AND attnum = 1 AND NOT attisdropped);
    ASSERT oldstats = (SELECT to_jsonb(s) FROM pg_statistic s
      WHERE starelid = 'stats_import_mcv.reentrant'::regclass AND staattnum = 1);
    ASSERT oldextstats = (SELECT to_jsonb(d) FROM pg_statistic_ext_data d
      WHERE stxoid = target_oid);

    exprdata := jsonb_strip_nulls(jsonb_build_object(
      'most_common_vals', c.vals,
      'most_common_freqs', CASE WHEN c.vals IS NOT NULL THEN '{1}' END,
      'most_common_vals_value_sorted', c.sorted_vals,
      'most_common_freqs_value_sorted',
        CASE WHEN c.sorted_vals IS NOT NULL THEN '{1}' END));
    BEGIN
      PERFORM pg_restore_extended_stats(
        'schemaname', 'stats_import_mcv', 'relname', 'reentrant',
        'statistics_schemaname', 'stats_import_mcv',
        'statistics_name', 'reentrant_stat', 'inherited', false,
        'exprs', jsonb_build_array(exprdata));
      RAISE EXCEPTION 'expression import did not detect deletion: %', c.label;
    EXCEPTION WHEN undefined_object THEN
      ASSERT SQLERRM = 'could not restore extended statistics object "stats_import_mcv.reentrant_stat": it was dropped during the import',
        format('unexpected error for %s: %s', c.label, SQLERRM);
    END;
    ASSERT EXISTS (SELECT FROM pg_statistic_ext WHERE oid = target_oid);
    ASSERT oldstats = (SELECT to_jsonb(s) FROM pg_statistic s
      WHERE starelid = 'stats_import_mcv.reentrant'::regclass AND staattnum = 1);
    ASSERT oldextstats = (SELECT to_jsonb(d) FROM pg_statistic_ext_data d
      WHERE stxoid = target_oid);
  END LOOP;

  -- A rename keeps the original attribute and must still allow the import.
  ASSERT stats_import_mcv.restore('reentrant', '{97}', '{1}', '{97}', '{1}');
  ASSERT EXISTS (SELECT FROM pg_attribute
    WHERE attrelid = 'stats_import_mcv.reentrant'::regclass
      AND attnum = 1 AND attname = 'renamed' AND NOT attisdropped);
  ASSERT EXISTS (SELECT FROM pg_statistic
    WHERE starelid = 'stats_import_mcv.reentrant'::regclass AND staattnum = 1);
  ALTER TABLE stats_import_mcv.reentrant RENAME COLUMN renamed TO v;
END;
$$;
RESET client_min_messages;


SET client_min_messages = warning;
DROP SCHEMA stats_import_mcv CASCADE;
RESET client_min_messages;
