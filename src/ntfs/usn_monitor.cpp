#include "ntfs/usn_monitor.h"
#include "ntfs/mft_structures.h"
#include "core/utf8.h"

#include <windows.h>
#include <winioctl.h>
#include <chrono>

namespace hs {

namespace {

constexpr DWORD kUsnReasonMask =
    USN_REASON_FILE_CREATE |
    USN_REASON_FILE_DELETE |
    USN_REASON_RENAME_OLD_NAME |
    USN_REASON_RENAME_NEW_NAME |
    USN_REASON_DATA_EXTEND |
    USN_REASON_DATA_TRUNCATION |
    USN_REASON_BASIC_INFO_CHANGE |
    USN_REASON_CLOSE;

void decode_usn_buffer(const u8* buf, DWORD got, u8 vol_id,
                       i64& out_next_usn, std::vector<FsChangeEvent>& out_events) {
    if (got <= sizeof(USN)) return;
    out_next_usn = *reinterpret_cast<const USN*>(buf);

    char utf8_tmp[1024];
    DWORD offset = sizeof(USN);
    while (offset < got) {
        const auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf + offset);
        if (rec->RecordLength == 0 || offset + rec->RecordLength > got) break;

        const u64 frn  = rec->FileReferenceNumber & kFrnMask;
        const u64 pfrn = rec->ParentFileReferenceNumber & kFrnMask;
        const DWORD reason = rec->Reason;

        if (frn >= 16) {
            const auto* wname = reinterpret_cast<const wchar_t*>(
                reinterpret_cast<const u8*>(rec) + rec->FileNameOffset);
            const size_t wlen = rec->FileNameLength / sizeof(wchar_t);
            const size_t n8 = utf16_to_utf8_buf(wname, wlen, utf8_tmp, sizeof(utf8_tmp));

            if (n8 > 0 && !(pfrn == 5 && utf8_tmp[0] == '$')) {
                FsChangeEvent ev{};
                ev.volume_id = vol_id;
                ev.frn = frn;
                ev.parent_frn = pfrn;
                ev.attrs = rec->FileAttributes;
                ev.is_dir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                ev.date_modified = static_cast<u64>(rec->TimeStamp.QuadPart);
                ev.name.assign(utf8_tmp, n8);

                if (reason & USN_REASON_FILE_DELETE) {
                    ev.kind = FsChangeKind::Delete;
                    out_events.push_back(std::move(ev));
                } else if (reason & USN_REASON_RENAME_NEW_NAME) {
                    ev.kind = FsChangeKind::Rename;
                    out_events.push_back(std::move(ev));
                } else if (reason & USN_REASON_FILE_CREATE) {
                    ev.kind = FsChangeKind::Create;
                    out_events.push_back(std::move(ev));
                } else if (reason & (USN_REASON_DATA_EXTEND | USN_REASON_DATA_TRUNCATION |
                                     USN_REASON_BASIC_INFO_CHANGE | USN_REASON_CLOSE)) {
                    ev.kind = FsChangeKind::Modify;
                    out_events.push_back(std::move(ev));
                }
            }
        }
        offset += rec->RecordLength;
    }
}

} // namespace

bool catch_up_usn_journal(const VolumeInfo& vol, i64& in_out_last_usn,
                          std::vector<FsChangeEvent>& out_events) {
    if (!vol.is_ntfs || vol.usn_journal_id == 0) return false;

    wchar_t dev_path[16];
    wsprintfW(dev_path, L"\\\\.\\%c:", vol.drive_letter);

    HANDLE h = CreateFileW(
        dev_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    USN_JOURNAL_DATA_V0 jd{};
    DWORD got = 0;
    if (!DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &got, nullptr)) {
        CloseHandle(h);
        return false;
    }

    // Journal was recreated or wrapped past our saved checkpoint -> full rescan required
    if (jd.UsnJournalID != vol.usn_journal_id || in_out_last_usn < jd.FirstUsn) {
        CloseHandle(h);
        return false;
    }

    if (in_out_last_usn >= jd.NextUsn) {
        CloseHandle(h);
        return true; // Already 100% up-to-date!
    }

    READ_USN_JOURNAL_DATA_V0 rjd{};
    rjd.StartUsn = in_out_last_usn;
    rjd.ReasonMask = kUsnReasonMask;
    rjd.ReturnOnlyOnClose = 0;
    rjd.Timeout = 0;
    rjd.BytesToWaitFor = 0; // Non-blocking catch-up
    rjd.UsnJournalID = jd.UsnJournalID;

    std::vector<u8> buf(256 * 1024);
    for (;;) {
        DWORD bytes = 0;
        if (!DeviceIoControl(h, FSCTL_READ_USN_JOURNAL, &rjd, sizeof(rjd),
                             buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
            break;
        }
        if (bytes <= sizeof(USN)) {
            if (bytes == sizeof(USN)) {
                in_out_last_usn = *reinterpret_cast<const USN*>(buf.data());
            }
            break;
        }
        i64 next_usn = rjd.StartUsn;
        decode_usn_buffer(buf.data(), bytes, vol.volume_id, next_usn, out_events);
        in_out_last_usn = next_usn;
        rjd.StartUsn = next_usn;
        if (next_usn >= jd.NextUsn) break;
    }

    CloseHandle(h);
    return true;
}

FsMonitor::~FsMonitor() {
    stop();
}

void FsMonitor::start(const std::vector<VolumeInfo>& volumes, ChangeBatchCallback cb) {
    stop();
    callback_ = std::move(cb);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    running_.store(true, std::memory_order_release);
    using_usn_.store(false, std::memory_order_release);

    for (size_t i = 0; i < volumes.size(); ++i) {
        const auto& v = volumes[i];
        if (v.is_ntfs && v.usn_journal_id != 0) {
            threads_.emplace_back(&FsMonitor::usn_worker, this, v);
        } else {
            threads_.emplace_back(&FsMonitor::dir_watch_worker, this, v);
        }
    }
}

void FsMonitor::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
}

void FsMonitor::usn_worker(VolumeInfo vol) {
    wchar_t dev_path[16];
    wsprintfW(dev_path, L"\\\\.\\%c:", vol.drive_letter);

    HANDLE h = CreateFileW(
        dev_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        // Fallback to ReadDirectoryChangesW if raw volume open denied
        dir_watch_worker(vol);
        return;
    }

    using_usn_.store(true, std::memory_order_release);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ev = static_cast<HANDLE>(stop_event_);
    std::vector<u8> buf(64 * 1024);
    std::vector<FsChangeEvent> batch;
    batch.reserve(256);

    READ_USN_JOURNAL_DATA_V0 rjd{};
    rjd.StartUsn = vol.next_usn;
    rjd.ReasonMask = kUsnReasonMask;
    rjd.ReturnOnlyOnClose = 0;
    rjd.Timeout = 1000000; // 100ms in 100ns units
    rjd.BytesToWaitFor = 1;
    rjd.UsnJournalID = vol.usn_journal_id;

    while (running_.load(std::memory_order_acquire)) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD got = 0;
        BOOL ok = DeviceIoControl(h, FSCTL_READ_USN_JOURNAL, &rjd, sizeof(rjd),
                                  buf.data(), static_cast<DWORD>(buf.size()), &got, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { ev, stop_ev };
                const DWORD count = stop_ev ? 2u : 1u;
                const DWORD wr = WaitForMultipleObjects(count, waits, FALSE, INFINITE);
                if (wr != WAIT_OBJECT_0 || !running_.load(std::memory_order_acquire)) {
                    CancelIoEx(h, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(h, &ov, &dummy, TRUE);
                    break;
                }
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) {
                    if (!running_.load(std::memory_order_acquire)) break;
                    if (stop_ev) WaitForSingleObject(stop_ev, 100);
                    else Sleep(100);
                    continue;
                }
            } else {
                if (!running_.load(std::memory_order_acquire)) break;
                if (stop_ev) WaitForSingleObject(stop_ev, 250);
                else Sleep(250);
                continue;
            }
        }

        if (got > sizeof(USN)) {
            i64 next_usn = rjd.StartUsn;
            batch.clear();
            decode_usn_buffer(buf.data(), got, vol.volume_id, next_usn, batch);
            rjd.StartUsn = next_usn;

            // Coalesce burst changes (~50ms) before notifying DB
            if (!batch.empty() && callback_ && running_.load(std::memory_order_acquire)) {
                callback_(batch, vol.volume_id, next_usn);
                if (stop_ev) WaitForSingleObject(stop_ev, 50);
                else Sleep(50);
            }
        }
    }

    CloseHandle(ev);
    CloseHandle(h);
}

void FsMonitor::dir_watch_worker(VolumeInfo vol) {
    std::wstring root_w = utf8_to_utf16(vol.root_path);
    if (!root_w.empty() && root_w.back() != L'\\') root_w.push_back(L'\\');

    HANDLE h = CreateFileW(
        root_w.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ev = static_cast<HANDLE>(stop_event_);
    std::vector<u8> buf(64 * 1024);
    std::vector<FsChangeEvent> batch;
    std::string pending_old_name;

    constexpr DWORD kFilter =
        FILE_NOTIFY_CHANGE_FILE_NAME |
        FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE |
        FILE_NOTIFY_CHANGE_LAST_WRITE;

    while (running_.load(std::memory_order_acquire)) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD got = 0;
        BOOL ok = ReadDirectoryChangesW(
            h, buf.data(), static_cast<DWORD>(buf.size()),
            TRUE, kFilter, &got, &ov, nullptr);
        if (!ok) {
            if (!running_.load(std::memory_order_acquire)) break;
            if (stop_ev) WaitForSingleObject(stop_ev, 250);
            else Sleep(250);
            continue;
        }
        HANDLE waits[2] = { ev, stop_ev };
        const DWORD count = stop_ev ? 2u : 1u;
        const DWORD wr = WaitForMultipleObjects(count, waits, FALSE, INFINITE);
        if (wr != WAIT_OBJECT_0 || !running_.load(std::memory_order_acquire)) {
            CancelIoEx(h, &ov);
            DWORD dummy = 0;
            GetOverlappedResult(h, &ov, &dummy, TRUE);
            break;
        }
        if (!GetOverlappedResult(h, &ov, &got, FALSE) || got == 0) {
            if (!running_.load(std::memory_order_acquire)) break;
            continue;
        }

        batch.clear();
        const u8* ptr = buf.data();
        for (;;) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr);
            const std::string rel = utf16_to_utf8(info->FileName, info->FileNameLength / sizeof(wchar_t));
            if (info->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                pending_old_name = rel;
            } else {
                FsChangeEvent ce{};
                ce.volume_id = vol.volume_id;
                ce.name = rel;
                ce.is_rel_path = true;
                if (info->Action == FILE_ACTION_ADDED) {
                    ce.kind = FsChangeKind::Create;
                } else if (info->Action == FILE_ACTION_REMOVED) {
                    ce.kind = FsChangeKind::Delete;
                } else if (info->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                    ce.kind = FsChangeKind::Rename;
                    ce.old_path = std::move(pending_old_name);
                    pending_old_name.clear();
                } else {
                    ce.kind = FsChangeKind::Modify;
                }
                batch.push_back(std::move(ce));
            }
            if (info->NextEntryOffset == 0) break;
            ptr += info->NextEntryOffset;
        }

        // Deduplicate burst Modify events for the same path to eliminate redundant stat/lock work
        if (batch.size() > 1) {
            std::vector<FsChangeEvent> dedup;
            dedup.reserve(batch.size());
            for (size_t i = 0; i < batch.size(); ++i) {
                if (batch[i].kind == FsChangeKind::Modify) {
                    bool dup = false;
                    for (size_t j = i + 1; j < batch.size(); ++j) {
                        if (batch[j].name == batch[i].name) { dup = true; break; }
                    }
                    if (dup) continue;
                }
                dedup.push_back(std::move(batch[i]));
            }
            batch.swap(dedup);
        }

        if (!batch.empty() && callback_ && running_.load(std::memory_order_acquire)) {
            callback_(batch, vol.volume_id, 0);
            if (stop_ev) WaitForSingleObject(stop_ev, 120);
            else Sleep(120);
        }
    }

    CloseHandle(ev);
    CloseHandle(h);
}

} // namespace hs
