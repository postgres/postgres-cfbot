# Keep foreign key locks across ALTER TABLE preparation and rewriting.

setup
{
 CREATE TABLE pk (a int PRIMARY KEY, b int);
 CREATE TABLE other (a int PRIMARY KEY);
 CREATE UNLOGGED TABLE fk (a int REFERENCES pk, b int);
 INSERT INTO pk VALUES (1, 1);
 INSERT INTO fk VALUES (1, 1);
 CREATE FUNCTION wait_lock(i int) RETURNS bigint LANGUAGE plpgsql AS
 $$ BEGIN PERFORM pg_advisory_lock(1); PERFORM pg_advisory_unlock(1); RETURN i; END $$;
}
teardown
{
 DROP TABLE fk, pk, other;
 DROP FUNCTION wait_lock(int);
}
session s1
setup { SET deadlock_timeout = '10ms'; }
step fk1 { ALTER TABLE fk SET LOGGED, ALTER b TYPE bigint USING wait_lock(b); }
step pk1 { ALTER TABLE pk SET UNLOGGED, ALTER b TYPE bigint USING wait_lock(b); }
step add1 { ALTER TABLE fk SET LOGGED, ADD FOREIGN KEY (b) REFERENCES other NOT VALID; }
session s2
setup { SET deadlock_timeout = '100s'; }
step pk2 { ALTER TABLE pk SET UNLOGGED; }
step fk2 { ALTER TABLE fk SET LOGGED; }
session s3
step lock { SELECT pg_advisory_lock(1); }
step unlock { SELECT pg_advisory_unlock(1); }
step hold { BEGIN; LOCK TABLE other; }
step release { COMMIT; }
permutation lock fk1 pk2 unlock
permutation lock pk1 fk2 unlock
permutation hold add1 pk2 release
