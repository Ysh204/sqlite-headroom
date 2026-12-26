# sqlite-headroom

Find out how much extra disk space a SQLite migration uses and which SQL statement first crosses your budget. The C++ CLI opens an existing database read-only, takes a consistent snapshot, runs your SQL on the snapshot, and measures file growth as SQLite writes. It runs locally.

## Try the built-in example

After a Ninja build, run the example from PowerShell.

```powershell
.\build\sqlite-headroom.exe --demo --budget 15MiB
```

The example changes a three-letter status in 16,384 rows. On SQLite 3.54.1 the main database finishes at exactly its starting size. Its write-ahead log (WAL) needs another 16,875,552 bytes along the way.

```text
Peak extra space    16.09 MiB  (16875552 bytes)
Peak observed at    line 3  COMMIT;
Budget              15.00 MiB  EXCEEDED by 1.09 MiB
First over budget   line 3  COMMIT;
Final DB growth     0 B

  Peak extra     End extra  Statement
         0 B           0 B  line 1  BEGIN;
   14.40 MiB     14.40 MiB  line 2  UPDATE assets SET status = 'new' WHERE status = 'old';
   16.09 MiB     16.09 MiB  line 3  COMMIT;
   16.09 MiB           0 B  Connection close
```

The table includes the footprint already present when each interval starts. The final row starts with the log still on disk. SQLite closes the last connection and removes it. Changing the budget to `20MiB` makes this same migration pass. The demo uses the normal snapshot and replay path. [Fixture SQL](examples/seed.sql) · [Migration SQL](examples/upgrade.sql)

## Build from source

You need a C compiler, a C++17 compiler, and CMake 3.24 or later. Ninja or your platform's usual CMake generator drives the build. The first configure downloads the official SQLite **3.54.1** amalgamation, checks its pinned SHA3-256 digest, and compiles the C source into the executable. Subsequent runs of the CLI work offline. [SQLite downloads](https://sqlite.org/download.html)

**Windows with Visual Studio.** Install the Desktop development with C++ workload and CMake tools. Run these commands from a Developer PowerShell in this project directory.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
.\build\sqlite-headroom.exe --demo --budget 20MiB
```

With the Visual Studio multi-configuration generator, use a separate build directory, build with `--config Release`, pass `-C Release` to CTest, and run the executable under `Release\`.

**Linux or macOS.** Configure and build from the project directory.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/sqlite-headroom --demo --budget 20MiB
```

For an offline configure, add `-DHEADROOM_SQLITE_ARCHIVE=/absolute/path/to/sqlite-amalgamation-3540100.zip` to the first command. CMake verifies the same digest for either source. To install into a chosen directory, run `cmake --install build --prefix <directory> --config Release`. The CLI goes under `bin`.

## Run a real migration

Supply a database from the **old** app version with a representative amount of data, then the SQL file the **new** version would execute. Choose a budget for *additional* space available during the upgrade. Here `old.db` and `upgrade.sql` stand for your files.

```sh
sqlite-headroom old.db upgrade.sql
sqlite-headroom old.db upgrade.sql --budget 64MiB
sqlite-headroom old.db upgrade.sql --budget 64MiB --json
```

Sizes accept whole bytes or an integer with `B`, `KiB`, `MiB`, or `GiB`. Equality passes. The replay runs to completion after crossing the threshold so you can see the peak. A migration error takes precedence over a budget result.

| Exit code | Meaning for a build or CI job |
| --- | --- |
| `0` | SQL completed and the peak fit the budget, or you requested measurement alone. |
| `1` | SQL completed and the measured peak exceeded the budget. |
| `2` | Input, snapshot, measurement, or SQL execution failed. Details go to standard error. |

Use the exit code to gate a release. With `--json`, standard output holds one report with integer byte counts, the SQLite version and initial settings, the first over-budget location, the overage, final main-file growth, and each statement's peak and ending usage. The file breakdown at each peak shows the simultaneous sizes. SQL lines start at 1. A null line identifies connection cleanup. A null `peak_at` means usage never rose above baseline. The JSON includes the submitted statement text.

## How the measurement works

1. **Capture a consistent starting database.** Open the source read-only and use `sqlite3_backup_init`, `sqlite3_backup_step`, and `sqlite3_backup_finish` to copy committed content into a unique temporary directory. This includes committed pages still in the source WAL. Close the source, open the scratch copy in the source's persistent journal mode, and take the baseline. [SQLite Backup API](https://sqlite.org/backup.html)
2. **Execute the actual SQL.** SQLite's `sqlite3_prepare_v3` returns the end of each complete statement. Run it with `sqlite3_step` and finalize it before proceeding. This preserves transaction boundaries and handles semicolons in strings and trigger bodies. The report records the migration file's line number for each top-level statement. [SQLite statement preparation](https://sqlite.org/c3ref/prepare.html)
3. **Observe the files underneath the SQL engine.** A virtual filesystem (VFS) is SQLite's interface to the operating system. Our shim delegates to the platform's normal implementation. It identifies files on open, reads their logical lengths after writes, truncation, and successful allocation hints, and tracks deletion and close. This catches a journal or disk-backed sort file that grows and disappears within one statement. [SQLite VFS architecture](https://sqlite.org/vfs.html) · [File callbacks](https://sqlite.org/c3ref/io_methods.html)
4. **Find the highest simultaneous total.** At every observed size change, add the live lengths of the main database, WAL, rollback or statement journals, and other SQLite temporary files. Save the largest total and its breakdown. Subtract the starting total to get the extra bytes. Rewriting a page inside an existing file adds zero to its length. File peaks reached at different times never get added together.
5. **Measure close and report the result.** A commit can flush pages dirtied by earlier statements. Closing the last connection can also checkpoint and remove a WAL. The report attributes a peak to the operation running when it was observed and shows the preceding statements for context. Final database growth comes from the closed scratch database. [SQLite write-ahead logging](https://sqlite.org/wal.html)

## What to account for when using a result

- **Database size, SQLite build, and settings matter.** v0.1 replays one database and one UTF-8 SQL script on one connection using bundled SQLite. WAL and rollback mode are supported. The report shows starting journal mode, page size, foreign-key setting, and automatic checkpoint threshold. Put application-specific connection pragmas and transaction boundaries in the script. Concurrent application readers, ORM callbacks, application-defined functions, and separately loaded extensions are outside this replay.
- **The budget covers logical file lengths on the replay.** Scratch-copy creation, an existing source WAL, the WAL shared-memory index (`-shm`), application backups, filesystem allocation overhead, and free-space fluctuations from other processes are excluded. SQLite temp files can reside on another volume. The machine running the profiler needs space for both the baseline copy and its growth.
- **The source participates as a normal read-only SQLite client.** The profiler executes migration SQL only on the scratch copy. SQLite can create or update coordination files such as `-shm` and can create an empty `-wal` beside a WAL-mode source. For a pristine source directory, pass a separate consistent backup. [Read-only WAL databases](https://sqlite.org/wal.html#read_only_databases)
- **Migration scope is one database.** Ordinary `VACUUM` is supported. Named `ATTACH` and `VACUUM INTO` are rejected to keep user-selected output databases outside the replay. A script ending with an open transaction is an error. Pass SQL from your application.
- **Timing measurements serve a different purpose.** Reading file lengths on the write path adds overhead. Use the reported bytes for capacity testing and run a separate benchmark for production execution time.

## Technology and code map

| Component | Role |
| --- | --- |
| [C++17 CLI](src/main.cpp) | Parses budgets and paths, emits text or JSON, and returns a CI exit code. Windows uses wide command-line arguments for Unicode paths. |
| [Replay engine](src/profile.cpp) | Owns the database snapshot, scratch directory, SQL execution, source lines, and report. SQLite handles locks, journaling, and checkpoints. |
| [Measuring VFS](src/tracking_vfs.cpp) | Tracks open and retained files and captures simultaneous peaks. Anonymous temporary files are tracked by handle. SQLite sorter worker threads are disabled for this single-connection measurement. |
| [CMake build](CMakeLists.txt) | Pins and links SQLite, embeds the demo SQL, builds the CLI, registers tests, and installs the executable. |
| [Integration tests](tests/integration.cpp) and [CLI tests](tests/cli.cmake) | Exercise transient journals and sorts, a live WAL snapshot, input preservation, transaction errors, line attribution, exact budget boundaries, and normal CLI file inputs. |

To follow one migration through the code, start with `profile()`, follow `run_statements()` into the VFS write callback, then look at `Report::peak_interval()` and the CLI's budget comparison.

## License

MIT. See [LICENSE](LICENSE). SQLite itself is in the public domain.
