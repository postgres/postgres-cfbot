--
-- Verify system catalog foreign key relationships
--
DO $doblock$
declare
  fk record;
  nkeys integer;
  cmd text;
  err record;
begin
  for fk in select * from pg_get_catalog_foreign_keys()
  loop
    raise notice 'checking % % => % %',
      fk.fktable, fk.fkcols, fk.pktable, fk.pkcols;
    nkeys := array_length(fk.fkcols, 1);
    cmd := 'SELECT ctid';
    for i in 1 .. nkeys loop
      cmd := cmd || ', ' || quote_ident(fk.fkcols[i]);
    end loop;
    if fk.is_array then
      cmd := cmd || ' FROM (SELECT ctid';
      for i in 1 .. nkeys-1 loop
        cmd := cmd || ', ' || quote_ident(fk.fkcols[i]);
      end loop;
      cmd := cmd || ', unnest(' || quote_ident(fk.fkcols[nkeys]);
      cmd := cmd || ') as ' || quote_ident(fk.fkcols[nkeys]);
      cmd := cmd || ' FROM ' || fk.fktable::text || ') fk WHERE ';
    else
      cmd := cmd || ' FROM ' || fk.fktable::text || ' fk WHERE ';
    end if;
    if fk.is_opt then
      for i in 1 .. nkeys loop
        cmd := cmd || quote_ident(fk.fkcols[i]) || ' != 0 AND ';
      end loop;
    end if;
    cmd := cmd || 'NOT EXISTS(SELECT 1 FROM ' || fk.pktable::text || ' pk WHERE ';
    for i in 1 .. nkeys loop
      if i > 1 then cmd := cmd || ' AND '; end if;
      cmd := cmd || 'pk.' || quote_ident(fk.pkcols[i]);
      cmd := cmd || ' = fk.' || quote_ident(fk.fkcols[i]);
    end loop;
    cmd := cmd || ')';
    -- raise notice 'cmd = %', cmd;
    for err in execute cmd loop
      raise warning 'FK VIOLATION IN %(%): %', fk.fktable, fk.fkcols, err;
    end loop;
  end loop;
end
$doblock$;

--
-- Verify that relations and functions depend on their namespace
--
-- GetNamespaceRelations() and GetNamespaceFunctions() find the members of a
-- namespace through pg_depend, so every relation of a kind they can return,
-- and every function, must have a dependency on its namespace, unless the
-- namespace is pinned (OID below FirstUnpinnedObjectId, except public).

SELECT c.oid::regclass, c.relkind
FROM pg_class c
WHERE c.relkind IN ('r', 'v', 'm', 'S', 'f', 'p') AND
      (c.relnamespace >= 12000 OR c.relnamespace = 'public'::regnamespace) AND
      NOT EXISTS (SELECT 1 FROM pg_depend d
                  WHERE d.classid = 'pg_class'::regclass AND
                        d.objid = c.oid AND d.objsubid = 0 AND
                        d.refclassid = 'pg_namespace'::regclass AND
                        d.refobjid = c.relnamespace AND d.refobjsubid = 0);

SELECT p.oid::regprocedure, p.prokind
FROM pg_proc p
WHERE (p.pronamespace >= 12000 OR p.pronamespace = 'public'::regnamespace) AND
      NOT EXISTS (SELECT 1 FROM pg_depend d
                  WHERE d.classid = 'pg_proc'::regclass AND
                        d.objid = p.oid AND d.objsubid = 0 AND
                        d.refclassid = 'pg_namespace'::regclass AND
                        d.refobjid = p.pronamespace AND d.refobjsubid = 0);
