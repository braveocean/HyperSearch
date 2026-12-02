#pragma once

#include "core/types.h"
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace hs {

enum class FsChangeKind : u8 {
    Create = 0,
    Delete,
    Rename,
    Modify,
};

struct FsChangeEvent {
    u8           volume_id = 0;
    FsChangeKind kind = FsChangeKind::Create;
    u64          frn = 0;
    u64          parent_frn = 0;
    u64          file_size = 0;
    u64          date_modified = 0;
    u32          attrs = 0;
    bool         is_dir = false;
    std::string  name;          // UTF-8 filename (for NTFS USN) or relative path (for DirWatch)
    std::string  old_path;      // Optional (for ReadDirectoryChangesW renames)
    bool         is_rel_path = false;
};

using ChangeBatchCallback = std::function<void(const std::vector<FsChangeEvent>& batch,
                                               u8 vol_id, i64 latest_usn)>;

// Replays missed USN records between [last_usn, current_usn] on startup.
// Returns true if journal ID matched and offline catch-up succeeded (no full rescan needed!).
bool catch_up_usn_journal(const VolumeInfo& vol, i64& in_out_last_usn,
                          std::vector<FsChangeEvent>& out_events);

// Background real-time filesystem monitor:
// - Uses FSCTL_READ_USN_JOURNAL (0% idle CPU) for elevated NTFS volumes
// - Falls back to ReadDirectoryChangesW for non-admin / non-NTFS volumes
// - Coalesces rapid file storms into 50ms batches before notifying FileDatabase
class FsMonitor {
public:
    FsMonitor() = default;
    ~FsMonitor();

    FsMonitor(const FsMonitor&) = delete;
    FsMonitor& operator=(const FsMonitor&) = delete;

    void start(const std::vector<VolumeInfo>& volumes, ChangeBatchCallback cb);
    void stop();

    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }
    [[nodiscard]] bool is_using_usn() const noexcept { return using_usn_.load(); }

private:
    void usn_worker(VolumeInfo vol);
    void dir_watch_worker(VolumeInfo vol);

    std::atomic<bool>        running_{ false };
    std::atomic<bool>        using_usn_{ false };
    ChangeBatchCallback      callback_;
    std::vector<std::thread> threads_;
    void*                    stop_event_ = nullptr; // Manual-reset Win32 event for race-free stop()
};

} // namespace hs
