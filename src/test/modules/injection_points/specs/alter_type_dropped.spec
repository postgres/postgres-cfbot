setup
{
	CREATE EXTENSION injection_points;
	CREATE TABLE alter_type_tab (v int);
	CREATE VIEW alter_type_view AS SELECT v FROM alter_type_tab;
}

teardown
{
	DROP TABLE alter_type_tab;
	DROP EXTENSION injection_points;
}

session s1
setup
{
	SELECT injection_points_set_local();
	SELECT injection_points_attach('alter-column-type-dependent-found', 'wait');
}
step s1_alter	{ ALTER TABLE alter_type_tab ALTER COLUMN v TYPE bigint; }
teardown
{
	SELECT injection_points_detach('alter-column-type-dependent-found');
}

session s2
step s2_drop	{ DROP VIEW alter_type_view; }
step s2_wakeup	{ SELECT injection_points_wakeup('alter-column-type-dependent-found'); }

permutation s1_alter s2_drop s2_wakeup
