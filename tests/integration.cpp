#include "profile.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace headroom;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void sql(sqlite3* db, const char* script) {
    if (sqlite3_exec(db, script, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error(sqlite3_errmsg(db));
}
std::string bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    require(in.good(), "missing fixture file");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
void expect_error(const fs::path& db, const std::string& migration, const char* part) {
    try { profile(db, migration); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(part) != std::string::npos) return;
        throw;
    }
    throw std::runtime_error("Expected migration failure: " + migration);
}

void check_profile(const fs::path& dir) {
    const auto input = dir / "old.db";
    sqlite3* raw{};
    const int open_rc = sqlite3_open(input.u8string().c_str(), &raw);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writer(raw, sqlite3_close);
    require(open_rc == SQLITE_OK, "cannot open fixture");
    sql(raw, "CREATE TABLE assets(id INTEGER PRIMARY KEY, v TEXT, data BLOB);"
             "WITH RECURSIVE rows(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM rows WHERE i<2048)"
             " INSERT INTO assets SELECT i, 'old', zeroblob(2000) FROM rows;");
    const auto before = bytes(input);
    auto r = profile(input, "-- header\n/* second\n comment */\nUPDATE assets SET v='new';");
    const auto& update = r.intervals.at(0);
    require(update.line == 4, "wrong SQL source line");
    require(update.peak.get(FileKind::journal) > 100000, "missed transient rollback journal");
    require(update.end.get(FileKind::journal) == 0, "deleted journal still counted");
    require(r.extra(update.peak) > r.extra(update.end), "peak should exceed statement boundary");
    require(r.final_database_bytes == r.baseline.get(FileKind::database), "unexpected final growth");
    require(bytes(input) == before, "source database changed");

    auto persist = profile(input, "PRAGMA journal_mode=PERSIST; UPDATE assets SET v='new'; UPDATE assets SET v='old';");
    const auto retained = persist.intervals.at(1).end.get(FileKind::journal);
    require(retained > 0 && persist.intervals.at(2).end.get(FileKind::journal) == retained,
            "a retained rollback journal should be counted once across transactions");

    auto sort = profile(input, "PRAGMA temp_store=FILE; PRAGMA cache_size=40;"
                               "SELECT data FROM assets ORDER BY data, -id;");
    const auto& ordered = sort.intervals.at(2);
    require(ordered.peak.get(FileKind::temporary) > 0, "missed a file-backed sort");
    require(ordered.end.get(FileKind::temporary) == 0, "deleted sort file still counted");

    auto vacuum = profile(input, "DELETE FROM assets; VACUUM;");
    require(vacuum.final_database_bytes < vacuum.baseline.get(FileKind::database), "VACUUM should shrink copy");
    auto trigger = profile(input, "; /* skip */ CREATE TRIGGER tr AFTER INSERT ON assets BEGIN\n"
                                  "UPDATE assets SET v='a;b' WHERE id=new.id; END;\nSELECT 1;");
    require(trigger.intervals.size() == 3 && trigger.intervals[1].line == 3, "trigger split incorrectly");
    auto empty = profile(input, "-- only a comment");
    require(empty.intervals.size() == 1 && empty.extra(empty.peak_interval().peak) == 0, "bad empty replay");
    expect_error(input, "BEGIN; DELETE FROM assets;", "open transaction");
    expect_error(input, "-- bad\nSELECT * FROM absent;", "line 2");
    expect_error(input, "SELECT 1;\rSELECT * FROM absent;", "line 2");
    expect_error(input, "SELECT '\xc0\x80';", "UTF-8");

    const auto external = dir / "outside.db";
    std::unique_ptr<char, decltype(&sqlite3_free)> target(sqlite3_mprintf("%Q", external.u8string().c_str()), sqlite3_free);
    expect_error(input, "ATTACH " + std::string(target.get()) + " AS other;", "line 1");
    expect_error(input, "VACUUM INTO " + std::string(target.get()) + ";", "line 1");
    require(!fs::exists(external), "migration wrote an external database");

    sql(raw, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
             "CREATE TABLE committed_in_wal(n); INSERT INTO committed_in_wal VALUES(42);");
    const auto main_before = bytes(input);
    const auto wal_path = fs::path(input).concat("-wal");
    const auto wal_before = bytes(wal_path);
    require(!wal_before.empty(), "fixture must have uncheckpointed data");
    auto live = profile(input, "CREATE TEMP TABLE verify(n CHECK(n=42));"
                               "INSERT INTO verify SELECT coalesce(sum(n),0) FROM committed_in_wal;"
                               "DELETE FROM committed_in_wal;");
    require(live.initial_journal_mode == "wal", "WAL mode was lost on backup");
    require(bytes(input) == main_before && bytes(wal_path) == wal_before, "live source files changed");
}
}

int main() {
    std::uint64_t nonce;
    sqlite3_randomness(sizeof(nonce), &nonce);
    auto root = fs::temp_directory_path() / ("headroom-test-" + std::to_string(nonce));
    if (!fs::create_directory(root)) return 1;
    int result = 0;
    try { check_profile(root); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; result = 1; }
    fs::remove_all(root);
    return result;
}
