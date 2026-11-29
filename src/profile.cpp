#include "profile.hpp"
#include "demo_sql.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace headroom {
namespace {
namespace fs = std::filesystem;
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

class Scratch {
public:
    fs::path path;

    Scratch() {
        const auto root = fs::temp_directory_path();
        for (int attempt = 0; attempt < 16; ++attempt) {
            std::uint64_t nonce{};
            sqlite3_randomness(sizeof(nonce), &nonce);
            auto candidate = root / ("sqlite-headroom-" + std::to_string(nonce));
#ifdef _WIN32
            if (!fs::create_directory(candidate)) continue;
#else
            if (::mkdir(candidate.c_str(), 0700) != 0) {
                if (errno == EEXIST) continue;
                throw std::system_error(errno, std::generic_category(), "creating scratch directory");
            }
#endif
            path = std::move(candidate);
            return;
        }
        throw std::runtime_error("Cannot create a unique scratch directory");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

Db open_db(const fs::path& path, int flags, const char* vfs = nullptr) {
    sqlite3* raw{};
    const auto filename = fs::absolute(path).u8string();
    int rc = sqlite3_open_v2(filename.c_str(), &raw, flags | SQLITE_OPEN_PRIVATECACHE, vfs);
    Db db(raw, sqlite3_close_v2);
    if (rc != SQLITE_OK)
        throw std::runtime_error("Cannot open " + filename + " (" + (raw ? sqlite3_errmsg(raw) : sqlite3_errstr(rc)) + ")");
    sqlite3_busy_timeout(raw, 2000);
    return db;
}

void exec(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error(sqlite3_errmsg(db));
}

std::string scalar(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw{};
    int rc = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Statement stmt(raw, sqlite3_finalize);
    if (rc != SQLITE_OK || sqlite3_step(raw) != SQLITE_ROW)
        throw std::runtime_error(sqlite3_errmsg(db));
    const auto* value = sqlite3_column_text(raw, 0);
    if (!value) throw std::runtime_error("Missing value for " + std::string(sql));
    return reinterpret_cast<const char*>(value);
}

std::string snapshot(const fs::path& input, const fs::path& copy) {
    auto src = open_db(input, SQLITE_OPEN_READONLY);
    const auto mode = scalar(src.get(), "PRAGMA main.journal_mode");
    auto dst = open_db(copy, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    auto* backup = sqlite3_backup_init(dst.get(), "main", src.get(), "main");
    if (!backup) throw std::runtime_error("Cannot start SQLite backup: " + std::string(sqlite3_errmsg(dst.get())));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int rc;
    do {
        rc = sqlite3_backup_step(backup, -1);
        if (rc != SQLITE_BUSY && rc != SQLITE_LOCKED) break;
        sqlite3_sleep(25);
    } while (std::chrono::steady_clock::now() < deadline);
    const int finish_rc = sqlite3_backup_finish(backup);
    if (rc != SQLITE_DONE || finish_rc != SQLITE_OK) {
        const auto* reason = sqlite3_errstr(rc != SQLITE_DONE ? rc : finish_rc);
        throw std::runtime_error("Cannot snapshot input database: " + std::string(reason));
    }
    return mode;
}

// Plain VACUUM internally attaches a temporary database with an empty filename.
// Explicit ATTACH and the named output of VACUUM INTO fall outside this replay.
int authorize(void* ctx, int op, const char* first, const char* second, const char*, const char*) {
    if (op == SQLITE_ATTACH)
        return *static_cast<bool*>(ctx) && first && *first == '\0' ? SQLITE_OK : SQLITE_DENY;
    if (op == SQLITE_PRAGMA && first && second &&
        (!sqlite3_stricmp(first, "temp_store_directory") || !sqlite3_stricmp(first, "data_store_directory")))
        return SQLITE_DENY;
    return SQLITE_OK;
}

bool sql_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

// SQL excerpts are emitted in JSON. Reject malformed input here so all report
// strings remain valid UTF-8, including excerpts carried through from SQLite.
bool valid_sql_text(std::string_view sql) {
    std::size_t i = 0;
    while (i < sql.size()) {
        const auto lead = static_cast<unsigned char>(sql[i++]);
        if (lead == 0) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        const unsigned length = lead < 0xe0 ? 1 : (lead < 0xf0 ? 2 : 3);
        if (length > sql.size() - i) return false;
        const auto next = static_cast<unsigned char>(sql[i]);
        if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next > 0x9f) ||
            (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next > 0x8f)) return false;
        for (unsigned j = 0; j < length; ++j)
            if ((static_cast<unsigned char>(sql[i++]) & 0xc0) != 0x80) return false;
    }
    return true;
}

std::size_t skip_trivia(std::string_view sql, std::size_t at) {
    while (at < sql.size()) {
        if (sql_space(sql[at]) || sql[at] == ';') {
            ++at;
        } else if (sql.compare(at, 2, "--") == 0) {
            auto next = sql.find('\n', at + 2);
            at = next == sql.npos ? sql.size() : next + 1;
        } else if (sql.compare(at, 2, "/*") == 0) {
            auto next = sql.find("*/", at + 2);
            at = next == sql.npos ? sql.size() : next + 2;
        } else {
            break;
        }
    }
    return at;
}

void run_statements(sqlite3* db, const std::string& sql, TrackingVfs& vfs, Report& report, bool& stepping) {
    if (sql.size() > INT_MAX || !valid_sql_text(sql))
        throw std::runtime_error("Expected a UTF-8 SQL script under 2 GiB with no NUL bytes");
    std::size_t at = sql.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    std::size_t line = 1, counted = 0;
    while ((at = skip_trivia(sql, at)) < sql.size()) {
        for (; counted < at; ++counted) {
            const char c = sql[counted];
            if (c == '\n' || (c == '\r' && sql[counted + 1] != '\n')) ++line;
        }
        const char* start = sql.data() + at;
        const char* tail = start;
        sqlite3_stmt* raw{};
        vfs.begin_interval();
        int rc = sqlite3_prepare_v3(db, start, static_cast<int>(sql.size() - at), 0, &raw, &tail);
        Statement stmt(raw, sqlite3_finalize);
        const bool has_statement = stmt != nullptr;
        if (rc == SQLITE_OK && has_statement) {
            stepping = true;
            do { rc = sqlite3_step(raw); } while (rc == SQLITE_ROW);
            stepping = false;
            const int finish_rc = sqlite3_finalize(stmt.release());
            if (rc == SQLITE_DONE) rc = finish_rc;
        }
        if (rc != SQLITE_OK)
            throw std::runtime_error("Migration line " + std::to_string(line) + ": " + sqlite3_errmsg(db));
        if (has_statement) report.intervals.push_back({line, std::string(start, tail), vfs.peak(), vfs.current()});
        at = static_cast<std::size_t>(tail - sql.data());
    }
    if (!sqlite3_get_autocommit(db))
        throw std::runtime_error("Migration ended with an open transaction (missing COMMIT or ROLLBACK)");
}
}

Report profile(const std::filesystem::path& database, const std::string& migration) {
    Scratch scratch;
    const auto copy = scratch.path / "replay.db";
    const auto mode = snapshot(database, copy);
    TrackingVfs vfs;
    bool stepping = false;
    auto db = open_db(copy, SQLITE_OPEN_READWRITE, vfs.name());
    Report report;
    report.sqlite_version = sqlite3_libversion();
    report.initial_journal_mode = scalar(db.get(), mode == "wal" ? "PRAGMA journal_mode=WAL" : "PRAGMA journal_mode=DELETE");
    if (mode != report.initial_journal_mode)
        throw std::runtime_error("Could not reproduce source journal mode: " + mode);
    report.page_size = std::stoi(scalar(db.get(), "PRAGMA page_size"));
    report.wal_autocheckpoint = std::stoi(scalar(db.get(), "PRAGMA wal_autocheckpoint"));
    report.foreign_keys = std::stoi(scalar(db.get(), "PRAGMA foreign_keys"));
    report.baseline = vfs.current();
    if (sqlite3_set_authorizer(db.get(), authorize, &stepping) != SQLITE_OK)
        throw std::runtime_error("Cannot install the migration authorizer");
    run_statements(db.get(), migration, vfs, report, stepping);

    // The last WAL connection can checkpoint on close. Attribute this work to
    // SQLite cleanup, even when the migration ends in a SELECT or is empty.
    vfs.begin_interval();
    if (sqlite3_close(db.get()) != SQLITE_OK) throw std::runtime_error("Cannot close replay connection");
    db.release();
    report.intervals.push_back({0, "Connection close", vfs.peak(), vfs.current()});
    report.final_database_bytes = static_cast<std::int64_t>(fs::file_size(copy));
    return report;
}

Report profile_demo() {
    Scratch fixture;
    const auto path = fixture.path / "old.db";
    {
        auto db = open_db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        exec(db.get(), seed_sql);
    }
    return profile(path, upgrade_sql);
}

const Interval& Report::peak_interval() const {
    return *std::max_element(intervals.begin(), intervals.end(), [](const Interval& a, const Interval& b) {
        return a.peak.total() < b.peak.total();
    });
}

std::int64_t Report::extra(const Footprint& size) const {
    return std::max<std::int64_t>(0, size.total() - baseline.total());
}
}
