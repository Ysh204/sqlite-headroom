PRAGMA page_size = 4096;
PRAGMA journal_mode = WAL;
CREATE TABLE assets(id INTEGER PRIMARY KEY, status TEXT, data BLOB);
WITH RECURSIVE rows(i) AS (
  VALUES(1) UNION ALL SELECT i + 1 FROM rows WHERE i < 16384
)
INSERT INTO assets SELECT i, 'old', zeroblob(900) FROM rows;
