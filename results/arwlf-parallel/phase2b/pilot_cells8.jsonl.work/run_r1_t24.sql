.bail on
.headers off
.mode list
SET threads = 24;
SET memory_limit = '13107MiB';
SET temp_directory = '';
SET preserve_insertion_order = false;
SET enable_progress_bar = false;
.timer on
.print @load
CREATE TABLE cells AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/cells.csv', header = true, columns = {'cell': 'USMALLINT', 's': 'UTINYINT', 't': 'UTINYINT', 'u': 'UTINYINT', 'kappa': 'UTINYINT'});
CREATE TABLE q AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/q.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
CREATE TABLE x AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/x.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
CREATE TABLE y AS SELECT * FROM read_csv('C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8_export/y.csv', header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});
.timer off
.print @inputs
SELECT CASE WHEN count(*) = 8 THEN count(*) ELSE error('cells row count mismatch') END FROM cells;
SELECT CASE WHEN count(*) = 455840 THEN count(*) ELSE error('q row count mismatch') END FROM q;
SELECT CASE WHEN count(*) = 861929 THEN count(*) ELSE error('x row count mismatch') END FROM x;
SELECT CASE WHEN count(*) = 861925 THEN count(*) ELSE error('y row count mismatch') END FROM y;
.print @settings
SELECT current_setting('threads'), current_setting('memory_limit'), current_setting('temp_directory'), current_setting('preserve_insertion_order');
SELECT CASE WHEN current_setting('threads') = 24 AND current_setting('temp_directory') = '' AND NOT current_setting('preserve_insertion_order') THEN true ELSE error('unexpected DuckDB settings') END;
.print @plan
EXPLAIN (FORMAT JSON) CREATE TABLE out AS
SELECT pairs.a, pairs.b, y.id AS c
FROM (
  SELECT q.id AS a, x.id AS b, c.u,
         (q.p + x.p + c.kappa) & 9223372036854775807::UBIGINT AS target_p
  FROM cells c
  JOIN q ON q.fam = c.s
  JOIN x ON x.fam = c.t
) pairs
JOIN y ON y.fam = pairs.u AND y.p = pairs.target_p;
.print @query
.timer on
CREATE TABLE out AS
SELECT pairs.a, pairs.b, y.id AS c
FROM (
  SELECT q.id AS a, x.id AS b, c.u,
         (q.p + x.p + c.kappa) & 9223372036854775807::UBIGINT AS target_p
  FROM cells c
  JOIN q ON q.fam = c.s
  JOIN x ON x.fam = c.t
) pairs
JOIN y ON y.fam = pairs.u AND y.p = pairs.target_p;
.print @export
COPY out TO 'C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8.jsonl.work/triples_r1_t24.csv' (FORMAT csv, HEADER false);
.timer off
.print @count
SELECT count(*) FROM out;
.print @end
