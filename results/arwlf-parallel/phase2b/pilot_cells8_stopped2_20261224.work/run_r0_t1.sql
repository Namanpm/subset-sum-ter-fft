.bail on
.headers off
.mode list
SET threads = 1;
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
.print @query
CREATE TABLE out AS
SELECT q.id AS a, x.id AS b, y.id AS c
FROM cells c
JOIN q ON q.fam = c.s
JOIN x ON x.fam = c.t
JOIN y ON y.fam = c.u AND y.p = (q.p + x.p + c.kappa) % 9223372036854775808::UBIGINT;
.print @export
COPY out TO 'C:/Users/naman/Desktop/subset-sum-ter-fft/results/arwlf-parallel/phase2b/pilot_cells8.jsonl.work/triples_r0_t1.csv' (FORMAT csv, HEADER false);
.timer off
.print @count
SELECT (SELECT count(*) FROM cells), (SELECT count(*) FROM q), (SELECT count(*) FROM x), (SELECT count(*) FROM y), (SELECT count(*) FROM out);
.print @plan
EXPLAIN
SELECT q.id AS a, x.id AS b, y.id AS c
FROM cells c
JOIN q ON q.fam = c.s
JOIN x ON x.fam = c.t
JOIN y ON y.fam = c.u AND y.p = (q.p + x.p + c.kappa) % 9223372036854775808::UBIGINT;
.print @end
