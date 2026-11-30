#include "ntfs/usn_enum_reader.h"
#include "ntfs/mft_structures.h"
#include "core/utf8.h"

#include <windows.h>
#include <winioctl.h>
#include <chrono>
#include <vector>

namespace hs {

RawScanResult UsnEnumReader::scan_volume(
    const VolumeInfo& vol,
    const ScanProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag) {

    RawScanResult result;
    result.volume = vol;
    const auto t0 = std::chrono::steady_clock::now();

    wchar_t dev_path[16];
    wsprintfW(dev_path, L"\\\\.\\%c:", vol.drive_letter);

    HANDLE h = CreateFileW(
        dev_path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);

    if (h == INVALID_HANDLE_VALUE) {
        result.error_msg = "CreateFileW failed for FSCTL_ENUM_USN_DATA, err=" + std::to_string(GetLastError());
        return result;
    }

    USN_JOURNAL_DATA_V0 usn_data{};
    DWORD bytes_ret = 0;
    if (DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                        &usn_data, sizeof(usn_data), &bytes_ret, nullptr)) {
        result.volume.usn_journal_id = usn_data.UsnJournalID;
        result.volume.next_usn = usn_data.NextUsn;
    }

    // Add root directory entry (FRN 5 on NTFS)
    {
        RawRecord root{};
        root.frn = 5;
        root.parent_frn = 5;
        root.attrs = FILE_ATTRIBUTE_DIRECTORY;
        root.is_dir = 1;
        root.name_off = result.names.append(vol.root_path);
        root.name_len = static_cast<u16>(vol.root_path.size());
        result.records.push_back(root);
    }

    MFT_ENUM_DATA_V0 med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = usn_data.NextUsn ? usn_data.NextUsn : MAXLONGLONG;

    constexpr DWORD kBufSize = 1024 * 1024; // 1 MB ioctl buffer
    std::vector<u8> buf(kBufSize);
    char utf8_tmp[1024];

    for (;;) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        DWORD got = 0;
        const BOOL ok = DeviceIoControl(
            h, FSCTL_ENUM_USN_DATA,
            &med, sizeof(med),
            buf.data(), kBufSize,
            &got, nullptr);

        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            result.error_msg = "FSCTL_ENUM_USN_DATA failed, err=" + std::to_string(err);
            CloseHandle(h);
            return result;
        }
        if (got <= sizeof(USN)) break;

        med.StartFileReferenceNumber = *reinterpret_cast<DWORDLONG*>(buf.data());

        DWORD offset = sizeof(USN);
        while (offset < got) {
            const auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + offset);
            if (rec->RecordLength == 0 || offset + rec->RecordLength > got) break;

            const u64 frn = rec->FileReferenceNumber & kFrnMask;
            const u64 pfrn = rec->ParentFileReferenceNumber & kFrnMask;

            if (frn >= 16) {
                const auto* wname = reinterpret_cast<const wchar_t*>(
                    reinterpret_cast<const u8*>(rec) + rec->FileNameOffset);
                const size_t wlen = rec->FileNameLength / sizeof(wchar_t);
                const size_t n8 = utf16_to_utf8_buf(wname, wlen, utf8_tmp, sizeof(utf8_tmp));
                if (n8 > 0 && !(pfrn == 5 && utf8_tmp[0] == '$')) {
                    RawRecord rr{};
                    rr.frn = frn;
                    rr.parent_frn = pfrn;
                    rr.attrs = rec->FileAttributes;
                    rr.is_dir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
                    rr.date_modified = static_cast<u64>(rec->TimeStamp.QuadPart);
                    rr.name_off = result.names.append_raw(utf8_tmp, n8);
                    rr.name_len = static_cast<u16>(n8);
                    result.records.push_back(rr);
                }
            }
            offset += rec->RecordLength;
        }

        if (progress_cb && (result.records.size() & 0x3FFFu) < 256u) {
            progress_cb(ScanProgress{ vol.drive_letter, result.records.size(), 0 });
        }
    }

    CloseHandle(h);
    const auto t1 = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.volume.used_raw_mft = false;
    result.success = true;
    return result;
}

} // namespace hs
