CREATE EXTENSION test_case_conversion;

SELECT test_case_conversion_buffers('Ab' COLLATE "C", 'ab', 'AB');

DO $$
DECLARE
  upper_len integer;
BEGIN
  IF getdatabaseencoding() = 'UTF8'
     AND EXISTS (SELECT 1 FROM pg_collation
                 WHERE collprovider = 'i' AND collname <> 'unicode') THEN
    EXECUTE 'CREATE COLLATION test_case_conversion_icu '
            '(provider = icu, locale = ''und'')';
    EXECUTE 'SELECT test_case_conversion_buffers('
            '''ß'' COLLATE test_case_conversion_icu, ''ß'', ''SS'')';
    EXECUTE 'SELECT length(upper(''ß'' COLLATE test_case_conversion_icu))'
       INTO upper_len;
    IF upper_len <> 2 THEN
      RAISE EXCEPTION 'upper() returned length %, expected 2', upper_len;
    END IF;
    EXECUTE 'DROP COLLATION test_case_conversion_icu';
  END IF;
END;
$$;

DROP EXTENSION test_case_conversion;
