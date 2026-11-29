BEGIN;
UPDATE assets SET status = 'new' WHERE status = 'old';
COMMIT;
