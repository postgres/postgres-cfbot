-- Tests for SASLprep

CREATE EXTENSION test_saslprep;

-- Incomplete UTF-8 sequence.
SELECT test_saslprep('\xef');

-- Range of ASCII characters.
SELECT
    CASE
      WHEN a = 0   THEN '<NUL>'
      WHEN a < 32  THEN '<CTL_' || a::text || '>'
      WHEN a = 127 THEN '<DEL>'
      ELSE chr(a) END AS dat,
    set_byte('\x00'::bytea, 0, a) AS byt,
    test_saslprep(set_byte('\x00'::bytea, 0, a)) AS saslprep
  FROM generate_series(0,127) AS a;

-- Test prohibited code points and bidi rules after normalization
WITH cases(name, src, expected_status, expected_res) AS (
    VALUES
    ('step3', decode('61cd80', 'hex'),
     'SUCCESS', decode('c3a0', 'hex')),
    ('step4', decode('efac9d', 'hex'),
     'PROHIBITED', NULL::bytea)
)
SELECT name,
       status,
       encode(res, 'hex') AS result,
       status = expected_status
           AND res IS NOT DISTINCT FROM expected_res AS passed
FROM cases
CROSS JOIN LATERAL test_saslprep(src)
ORDER BY name COLLATE "C";

-- Test SASLprep, code points unassigned in Unicode 3.2 must be rejected
-- before normalization.
WITH cases(name, src, expected_status, expected_res) AS (
    VALUES
    -- Code points unassigned in Unicode 3.2 that normalize
    -- to assigned characters using newer Unicode data.
    ('unassigned Greek', 'cfb9',
     'PROHIBITED', NULL),
    ('unassigned modifier', 'e1b4ac',
     'PROHIBITED', NULL)
)
SELECT name,
       actual.status,
       encode(actual.res, 'hex') AS result,
       actual.status = expected_status
         AND encode(actual.res, 'hex')
             IS NOT DISTINCT FROM expected_res AS passed
FROM cases
CROSS JOIN LATERAL test_saslprep(
    decode(cases.src, 'hex')
) AS actual
ORDER BY name COLLATE "C";

-- Test Unicode 3.2 normalization mappings for the five code
-- points affected by Corrigendum #4.
WITH cases(name, src, expected_status, expected_res) AS (
    VALUES
    -- Unicode 3.2, Corrigendum #4
    ('U+2f868 from U+2136a to U+36fc', 'f0afa1a8' , 'SUCCESS', 'f0a18daa'),
    ('U+2f874 from U+5f33 to U+5f53',  'f0afa1b4' , 'SUCCESS', 'e5bcb3'),
    ('U+2f91f from U+43ab to U+243ab', 'f0afa49f' , 'SUCCESS', 'e48eab'),
    ('U+2f95f from U+7aae to U+7aee',  'f0afa59f' , 'SUCCESS', 'e7aaae'),
    ('U+2f9bf from U+4d57 to U+45d7',  'f0afa6bf' , 'SUCCESS', 'e4b597')
)
SELECT name,
       actual.status,
       encode(actual.res, 'hex') AS result,
       actual.status = expected_status
         AND encode(actual.res, 'hex')
             IS NOT DISTINCT FROM expected_res AS passed
FROM cases
CROSS JOIN LATERAL test_saslprep(
    decode(cases.src, 'hex')
) AS actual
ORDER BY name COLLATE "C";

DROP EXTENSION test_saslprep;
