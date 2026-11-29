#include "profile.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <climits>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace headroom;
using Budget = std::optional<std::int64_t>;

constexpr char usage[] =
    "sqlite-headroom DATABASE MIGRATION.sql [--budget SIZE] [--json]\n"
    "sqlite-headroom --demo [--budget SIZE] [--json]\n"
    "sqlite-headroom --help | --version\n\n"
    "Replay SQL on a private database snapshot and measure peak extra logical file bytes.\n"
    "SIZE is a nonnegative integer in bytes or with B, KiB, MiB, or GiB.\n"
    "Exit 0: within budget. Exit 1: budget exceeded. Exit 2: input or migration error.\n";

std::int64_t parse_bytes(std::string_view value) {
    std::int64_t count{};
    const auto end = value.data() + value.size();
    const auto [rest, ec] = std::from_chars(value.data(), end, count);
    if (ec != std::errc{} || value.front() == '-')
        throw std::runtime_error("Invalid budget (example: 15MiB)");
    const std::string_view unit(rest, static_cast<std::size_t>(end - rest));
    std::int64_t scale = 1;
    if (unit == "KiB") scale = 1024;
    else if (unit == "MiB") scale = 1024 * 1024;
    else if (unit == "GiB") scale = 1024 * 1024 * 1024;
    else if (!unit.empty() && unit != "B") throw std::runtime_error("Unknown budget unit (use B, KiB, MiB, or GiB)");
    if (count > std::numeric_limits<std::int64_t>::max() / scale)
        throw std::runtime_error("Budget exceeds the supported size");
    return count * scale;
}

std::string human(std::int64_t bytes) {
    if (bytes > -1024 && bytes < 1024) return std::to_string(bytes) + " B";
    double n = static_cast<double>(bytes);
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    std::size_t i = 0;
    while ((n <= -1024 || n >= 1024) && i < 6) { n /= 1024; ++i; }
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << n << ' ' << units[i];
    return out.str();
}

std::string preview(std::string_view sql) {
    std::string result;
    bool space = false;
    for (unsigned char c : sql) {
        if (c <= 0x20 || c == 0x7f) { space = true; continue; }
        if (result.size() >= 85 && (c & 0xc0) != 0x80) return result + "...";
        if (space && !result.empty()) result += ' ';
        space = false;
        result += static_cast<char>(c);
    }
    return result;
}

std::string label(const Interval& row) {
    return row.line ? "line " + std::to_string(row.line) + "  " + preview(row.sql) : row.sql;
}

std::string quoted_json(std::string_view value) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 0x20) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + '"';
}

void json_files(const Footprint& f) {
    std::cout << "{\"database\":" << f.get(FileKind::database) << ",\"wal\":" << f.get(FileKind::wal)
              << ",\"journal\":" << f.get(FileKind::journal) << ",\"temporary\":" << f.get(FileKind::temporary) << '}';
}

void json_location(const Interval& row) {
    std::cout << "{\"line\":" << (row.line ? std::to_string(row.line) : "null")
              << ",\"sql\":" << quoted_json(row.sql) << '}';
}

void print_json(const Report& r, Budget budget, const Interval* over) {
    const auto& peak = r.peak_interval();
    std::cout << "{\"schema_version\":1,\"metric\":\"logical_file_bytes\",\"sqlite_version\":" << quoted_json(r.sqlite_version)
              << ",\"initial_settings\":{\"journal_mode\":" << quoted_json(r.initial_journal_mode)
              << ",\"page_size\":" << r.page_size << ",\"wal_autocheckpoint_pages\":" << r.wal_autocheckpoint
              << ",\"foreign_keys\":" << r.foreign_keys << "},\"baseline_bytes\":";
    json_files(r.baseline);
    std::cout << ",\"peak_extra_bytes\":" << r.extra(peak.peak) << ",\"peak_at\":";
    if (r.extra(peak.peak) > 0) json_location(peak); else std::cout << "null";
    std::cout << ",\"files_at_peak_bytes\":";
    json_files(peak.peak);
    std::cout << ",\"final_database_growth_bytes\":" << r.final_database_bytes - r.baseline.get(FileKind::database)
              << ",\"budget_bytes\":" << (budget ? std::to_string(*budget) : "null")
              << ",\"over_budget_bytes\":" << (budget ? std::to_string(std::max<std::int64_t>(0, r.extra(peak.peak) - *budget)) : "null")
              << ",\"budget_exceeded\":" << (over ? "true" : "false") << ",\"first_over_budget\":";
    if (over) json_location(*over); else std::cout << "null";
    std::cout << ",\"intervals\":[";
    bool first = true;
    for (const auto& row : r.intervals) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"at\":";
        json_location(row);
        std::cout << ",\"peak_extra_bytes\":" << r.extra(row.peak)
                  << ",\"end_extra_bytes\":" << r.extra(row.end) << ",\"files_at_peak_bytes\":";
        json_files(row.peak);
        std::cout << '}';
    }
    std::cout << "]}\n";
}

void print_text(const Report& r, Budget budget, const Interval* over) {
    const auto& peak = r.peak_interval();
    std::cout << "Peak extra space    " << human(r.extra(peak.peak)) << "  (" << r.extra(peak.peak) << " bytes)\n";
    if (r.extra(peak.peak) > 0) std::cout << "Peak observed at    " << label(peak) << '\n';
    if (budget) {
        std::cout << "Budget              " << human(*budget);
        if (over) std::cout << "  EXCEEDED by " << human(r.extra(peak.peak) - *budget) << '\n';
        else std::cout << "  PASS\n";
        if (over) std::cout << "First over budget   " << label(*over) << '\n';
    }
    std::cout << "Final DB growth     " << human(r.final_database_bytes - r.baseline.get(FileKind::database))
              << "\n\nSQLite " << r.sqlite_version << " | initial journal=" << r.initial_journal_mode
              << " | page=" << r.page_size << " B | autocheckpoint=" << r.wal_autocheckpoint
              << " pages | foreign_keys=" << r.foreign_keys << '\n'
              << "Baseline files      " << human(r.baseline.total()) << '\n'
              << "Files at peak       DB " << human(peak.peak.get(FileKind::database))
              << " | WAL " << human(peak.peak.get(FileKind::wal))
              << " | journal " << human(peak.peak.get(FileKind::journal))
              << " | temp " << human(peak.peak.get(FileKind::temporary)) << "\n\n"
              << "  Peak extra     End extra  Statement\n";
    for (const auto& row : r.intervals)
        std::cout << std::setw(12) << human(r.extra(row.peak)) << "  " << std::setw(12) << human(r.extra(row.end))
                  << "  " << label(row) << '\n';
    std::cout << "\nLogical file sizes on the replay copy. WAL shared memory and filesystem allocation overhead are excluded.\n";
}

std::string read_script(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open migration file: " + path.u8string());
    const auto size = std::filesystem::file_size(path);
    if (size > INT_MAX) throw std::runtime_error("Migration file is too large");
    std::string sql(static_cast<std::size_t>(size), '\0');
    if (!in.read(sql.data(), static_cast<std::streamsize>(size)))
        throw std::runtime_error("Cannot read migration file: " + path.u8string());
    return sql;
}

int run(const std::vector<std::string>& args) {
    if (args == std::vector<std::string>{"--help"} || args == std::vector<std::string>{"-h"}) {
        std::cout << usage;
        return 0;
    }
    if (args == std::vector<std::string>{"--version"}) {
        std::cout << "sqlite-headroom " << HEADROOM_VERSION << " (SQLite " << sqlite3_libversion() << ")\n";
        return 0;
    }
    bool demo = false, json = false, options = true;
    Budget budget;
    std::vector<std::string> paths;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (options && arg == "--") options = false;
        else if (options && arg == "--demo") demo = true;
        else if (options && arg == "--json") json = true;
        else if (options && arg == "--budget") {
            if (budget || ++i == args.size()) throw std::runtime_error("Expected one --budget SIZE");
            budget = parse_bytes(args[i]);
        } else if (options && !arg.empty() && arg.front() == '-') throw std::runtime_error("Unknown option: " + arg);
        else paths.push_back(arg);
    }
    if ((demo && !paths.empty()) || (!demo && paths.size() != 2))
        throw std::runtime_error(usage);

    const auto r = demo ? profile_demo() : profile(std::filesystem::u8path(paths[0]), read_script(std::filesystem::u8path(paths[1])));
    const Interval* over = nullptr;
    if (budget) {
        for (const auto& row : r.intervals) {
            if (r.extra(row.peak) > *budget) { over = &row; break; }
        }
    }
    if (json) print_json(r, budget, over); else print_text(r, budget, over);
    return over ? 1 : 0;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) args.push_back(std::filesystem::path(argv[i]).u8string());
        return run(args);
    } catch (const std::exception& e) {
        std::cerr << "sqlite-headroom: " << e.what() << '\n';
        return 2;
    }
}
