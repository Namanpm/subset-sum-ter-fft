.bail on
.headers off
.mode list
.output C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_explain/explain_old_new.log
SET threads = 1;
SET memory_limit = '13107MiB';
SET temp_directory = '';
SET preserve_insertion_order = false;
SET enable_progress_bar = false;
CREATE TABLE cells AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/cells.csv', header = true, columns = {'cell': 'USMALLINT', 's': 'UTINYINT', 't': 'UTINYINT', 'u': 'UTINYINT', 'kappa': 'UTINYINT'});
CREATE TABLE q AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/q.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
CREATE TABLE x AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/x.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
CREATE TABLE y AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/y.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
.print @rows cells q x y
SELECT (SELECT count(*) FROM cells), (SELECT count(*) FROM q), (SELECT count(*) FROM x), (SELECT count(*) FROM y);
.print @old_plan pilot SQL of commit 72e9d98 (EXPLAIN only, nothing executed)
EXPLAIN
SELECT q.id AS a, x.id AS b, y.id AS c
FROM cells c
JOIN q ON q.fam = c.s
JOIN x ON x.fam = c.t
JOIN y ON y.fam = c.u AND y.p = (q.p + x.p + c.kappa) % 9223372036854775808::UBIGINT;
.print @new_plan uncommitted join_sql(58, 5) (EXPLAIN only, nothing executed)
EXPLAIN
SELECT pairs.a, pairs.b, y.id AS c
FROM (
  SELECT q.id AS a, x.id AS b, c.u,
         (q.p + x.p + c.kappa) & 9223372036854775807::UBIGINT AS target_p
  FROM cells c
  JOIN q ON q.fam = c.s
  JOIN x ON x.fam = c.t
) pairs
JOIN y ON y.fam = pairs.u AND y.p = pairs.target_p;
.print @end
