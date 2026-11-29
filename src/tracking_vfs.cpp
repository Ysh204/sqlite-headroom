#include "tracking_vfs.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <list>
#include <new>
#include <numeric>
#include <stdexcept>
#include <string>

namespace headroom {

std::int64_t Footprint::total() const {
    return std::accumulate(bytes.begin(), bytes.end(), std::int64_t{0});
}

struct TrackingVfs::Impl {
    struct Record {
        std::string path;
        FileKind kind;
        bool linked;
        unsigned handles;
        sqlite3_int64 size;
    };

    struct File {
        sqlite3_file base;
        sqlite3_io_methods methods;
        sqlite3_file* real;
        Impl* owner;
        Record* record;
    };

    sqlite3_vfs* parent = sqlite3_vfs_find(nullptr);
    sqlite3_vfs shim{};
    std::string vfs_name = "headroom-" + std::to_string(reinterpret_cast<std::uintptr_t>(this));
    std::list<Record> records;
    Footprint current;
    Footprint peak;

    static Impl& self(sqlite3_vfs* vfs) { return *static_cast<Impl*>(vfs->pAppData); }
    static File& file(sqlite3_file* f) { return *reinterpret_cast<File*>(f); }

    // Forward callbacks with the original VFS/file as their first argument.
    template<auto Method, class... Args>
    static auto pass_vfs(sqlite3_vfs* vfs, Args... args) {
        auto* real = self(vfs).parent;
        return (real->*Method)(real, args...);
    }

    template<auto Method, class... Args>
    static auto pass_io(sqlite3_file* f, Args... args) {
        auto* real = file(f).real;
        return (real->pMethods->*Method)(real, args...);
    }

    static FileKind classify(int flags) {
        if (flags & SQLITE_OPEN_WAL) return FileKind::wal;
        if (flags & SQLITE_OPEN_MAIN_DB) return FileKind::database;
        if (flags & (SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_SUBJOURNAL | SQLITE_OPEN_SUPER_JOURNAL))
            return FileKind::journal;
        return FileKind::temporary;
    }

    void resize(Record& rec, sqlite3_int64 size) {
        current.bytes[static_cast<std::size_t>(rec.kind)] += size - rec.size;
        rec.size = size;
        if (current.total() > peak.total()) peak = current;
    }

    auto find(const char* path) {
        return std::find_if(records.begin(), records.end(), [path](const Record& r) {
            return r.linked && r.path == path;
        });
    }

    Record* opened(const char* path, int flags, sqlite3_int64 size) {
        const bool linked = path && !(flags & SQLITE_OPEN_DELETEONCLOSE);
        auto it = linked ? find(path) : records.end();
        if (it == records.end()) {
            records.push_front({path ? path : "", classify(flags), linked, 0, 0});
            it = records.begin();
        }
        ++it->handles;
        resize(*it, size);
        return &*it;
    }

    void retire(Record& rec) {
        if (rec.linked || rec.handles) return;
        resize(rec, 0);
        records.erase(std::find_if(records.begin(), records.end(),
                                   [&rec](const Record& r) { return &r == &rec; }));
    }

    static int deleted(sqlite3_vfs* vfs, const char* name, int sync_dir) {
        auto& state = self(vfs);
        int rc = state.parent->xDelete(state.parent, name, sync_dir);
        if (rc == SQLITE_OK || rc == SQLITE_IOERR_DELETE_NOENT) {
            auto it = state.find(name);
            if (it != state.records.end()) {
                it->linked = false;
                state.retire(*it);
            }
        }
        return rc;
    }

    // fstat after a size-changing operation also sees VFS allocation rounding.
    // Counting write lengths would count overwrites as additional storage.
    static int observe(sqlite3_file* f, int operation_rc) {
        auto& wrapped = file(f);
        sqlite3_int64 actual{};
        int stat_rc = wrapped.real->pMethods->xFileSize(wrapped.real, &actual);
        if (stat_rc == SQLITE_OK) wrapped.owner->resize(*wrapped.record, actual);
        return operation_rc == SQLITE_OK ? stat_rc : operation_rc;
    }

    static int write(sqlite3_file* f, const void* buf, int n, sqlite3_int64 offset) {
        return observe(f, pass_io<&sqlite3_io_methods::xWrite>(f, buf, n, offset));
    }
    static int truncate(sqlite3_file* f, sqlite3_int64 size) {
        return observe(f, pass_io<&sqlite3_io_methods::xTruncate>(f, size));
    }
    static int control(sqlite3_file* f, int op, void* arg) {
        int rc = pass_io<&sqlite3_io_methods::xFileControl>(f, op, arg);
        if (op == SQLITE_FCNTL_SIZE_HINT && rc == SQLITE_OK) return observe(f, rc);
        return rc;
    }
    static int close(sqlite3_file* f) {
        auto& wrapped = file(f);
        int rc = pass_io<&sqlite3_io_methods::xClose>(f);
        sqlite3_free(wrapped.real);
        --wrapped.record->handles;
        wrapped.owner->retire(*wrapped.record);
        f->pMethods = nullptr;
        return rc;
    }

    static sqlite3_io_methods methods_for(const sqlite3_io_methods& real) {
        sqlite3_io_methods m{};
        m.iVersion = std::min(real.iVersion, 3);
        m.xClose = close;
        m.xRead = pass_io<&sqlite3_io_methods::xRead>;
        m.xWrite = write;
        m.xTruncate = truncate;
        m.xSync = pass_io<&sqlite3_io_methods::xSync>;
        m.xFileSize = pass_io<&sqlite3_io_methods::xFileSize>;
        m.xLock = pass_io<&sqlite3_io_methods::xLock>;
        m.xUnlock = pass_io<&sqlite3_io_methods::xUnlock>;
        m.xCheckReservedLock = pass_io<&sqlite3_io_methods::xCheckReservedLock>;
        m.xFileControl = control;
        m.xSectorSize = pass_io<&sqlite3_io_methods::xSectorSize>;
        m.xDeviceCharacteristics = pass_io<&sqlite3_io_methods::xDeviceCharacteristics>;
        if (m.iVersion >= 2 && real.xShmMap) {
            m.xShmMap = pass_io<&sqlite3_io_methods::xShmMap>;
            m.xShmLock = pass_io<&sqlite3_io_methods::xShmLock>;
            m.xShmBarrier = pass_io<&sqlite3_io_methods::xShmBarrier>;
            m.xShmUnmap = pass_io<&sqlite3_io_methods::xShmUnmap>;
        }
        if (m.iVersion >= 3 && real.xFetch) {
            m.xFetch = pass_io<&sqlite3_io_methods::xFetch>;
            m.xUnfetch = pass_io<&sqlite3_io_methods::xUnfetch>;
        }
        return m;
    }

    static int open(sqlite3_vfs* vfs, sqlite3_filename name, sqlite3_file* f, int flags, int* out) {
        auto& state = self(vfs);
        auto* wrapped = new (f) File{};
        // Only the scratch main DB is opened by this shim. Ordinary VACUUM
        // opens an anonymous temporary DB. Named secondary DBs are out of scope.
        if ((flags & SQLITE_OPEN_MAIN_DB) && name) {
            for (const auto& r : state.records)
                if (r.kind == FileKind::database && r.path != name) return SQLITE_CANTOPEN;
        }
        auto* real = static_cast<sqlite3_file*>(sqlite3_malloc(state.parent->szOsFile));
        if (!real) return SQLITE_NOMEM;
        std::memset(real, 0, static_cast<std::size_t>(state.parent->szOsFile));
        int rc = state.parent->xOpen(state.parent, name, real, flags, out);
        sqlite3_int64 size{};
        if (rc == SQLITE_OK) rc = real->pMethods->xFileSize(real, &size);
        if (rc == SQLITE_OK) {
            try {
                wrapped->record = state.opened(name, flags, size);
            } catch (const std::bad_alloc&) {
                rc = SQLITE_NOMEM;
            }
        }
        if (rc != SQLITE_OK) {
            if (real->pMethods) real->pMethods->xClose(real);
            sqlite3_free(real);
            return rc;
        }
        wrapped->real = real;
        wrapped->owner = &state;
        wrapped->methods = methods_for(*real->pMethods);
        wrapped->base.pMethods = &wrapped->methods;
        return SQLITE_OK;
    }

    Impl() {
        if (!parent) throw std::runtime_error("SQLite has no default filesystem");
        shim.iVersion = std::min(parent->iVersion, 3);
        shim.szOsFile = sizeof(File);
        shim.mxPathname = parent->mxPathname;
        shim.zName = vfs_name.c_str();
        shim.pAppData = this;
        shim.xOpen = open;
        shim.xDelete = deleted;
        shim.xAccess = pass_vfs<&sqlite3_vfs::xAccess>;
        shim.xFullPathname = pass_vfs<&sqlite3_vfs::xFullPathname>;
        if (parent->xDlOpen) {
            shim.xDlOpen = pass_vfs<&sqlite3_vfs::xDlOpen>;
            shim.xDlError = pass_vfs<&sqlite3_vfs::xDlError>;
            shim.xDlSym = pass_vfs<&sqlite3_vfs::xDlSym>;
            shim.xDlClose = pass_vfs<&sqlite3_vfs::xDlClose>;
        }
        shim.xRandomness = pass_vfs<&sqlite3_vfs::xRandomness>;
        shim.xSleep = pass_vfs<&sqlite3_vfs::xSleep>;
        shim.xCurrentTime = pass_vfs<&sqlite3_vfs::xCurrentTime>;
        if (parent->xGetLastError) shim.xGetLastError = pass_vfs<&sqlite3_vfs::xGetLastError>;
        if (shim.iVersion >= 2 && parent->xCurrentTimeInt64)
            shim.xCurrentTimeInt64 = pass_vfs<&sqlite3_vfs::xCurrentTimeInt64>;
        if (shim.iVersion >= 3 && parent->xSetSystemCall) {
            shim.xSetSystemCall = pass_vfs<&sqlite3_vfs::xSetSystemCall>;
            shim.xGetSystemCall = pass_vfs<&sqlite3_vfs::xGetSystemCall>;
            shim.xNextSystemCall = pass_vfs<&sqlite3_vfs::xNextSystemCall>;
        }
        if (sqlite3_vfs_register(&shim, 0) != SQLITE_OK)
            throw std::runtime_error("Cannot register SQLite's measuring filesystem");
    }

    ~Impl() { sqlite3_vfs_unregister(&shim); }
};

TrackingVfs::TrackingVfs() : impl_(std::make_unique<Impl>()) {}
TrackingVfs::~TrackingVfs() = default;
const char* TrackingVfs::name() const { return impl_->vfs_name.c_str(); }
void TrackingVfs::begin_interval() { impl_->peak = impl_->current; }
Footprint TrackingVfs::current() const { return impl_->current; }
Footprint TrackingVfs::peak() const { return impl_->peak; }

}
