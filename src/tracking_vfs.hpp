#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace headroom {

enum class FileKind : std::size_t { database, wal, journal, temporary, count };

struct Footprint {
    std::array<std::int64_t, static_cast<std::size_t>(FileKind::count)> bytes{};
    std::int64_t total() const;
    std::int64_t get(FileKind kind) const { return bytes[static_cast<std::size_t>(kind)]; }
};

// One private SQLite connection uses this shim. Each interval is a SQL statement
// or connection close. The peak is one simultaneous snapshot of all live files.
class TrackingVfs {
public:
    TrackingVfs();
    ~TrackingVfs();
    TrackingVfs(const TrackingVfs&) = delete;
    TrackingVfs& operator=(const TrackingVfs&) = delete;

    const char* name() const;
    void begin_interval();
    Footprint current() const;
    Footprint peak() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
