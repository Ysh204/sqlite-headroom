#pragma once

#include "tracking_vfs.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace headroom {

struct Interval {
    std::size_t line; // Zero denotes connection close and its final checkpoint.
    std::string sql;
    Footprint peak;
    Footprint end;
};

struct Report {
    std::string sqlite_version;
    std::string initial_journal_mode;
    int page_size{};
    int wal_autocheckpoint{};
    int foreign_keys{};
    Footprint baseline;
    std::vector<Interval> intervals;
    std::int64_t final_database_bytes{};

    const Interval& peak_interval() const;
    std::int64_t extra(const Footprint& size) const;
};

Report profile(const std::filesystem::path& database, const std::string& migration);
Report profile_demo();

}
