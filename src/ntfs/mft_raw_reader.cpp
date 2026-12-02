#include "ntfs/mft_raw_reader.h"
#include "core/utf8.h"
#include "core/flat_hash_map.h"

#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>

namespace hs {

bool apply_usa_fixup(u8* record_buf, u32 record_size, u32 bytes_per_sector) noexcept {
    if (!record_buf || record_size < sizeof(MftRecordHeader) || bytes_per_sector < 512) {
        return false;
    }
    const auto* hdr = reinterpret_cast<const MftRecordHeader*>(record_buf);
    if (hdr->magic != kMftMagicFile) return false;

    const u32 usa_off = hdr->usa_offset;
    const u32 usa_cnt = hdr->usa_count;
    if (usa_cnt < 2 || usa_off + usa_cnt * 2 > record_size) return false;

    const auto* usa = reinterpret_cast<const u16*>(record_buf + usa_off);
    const u16 usn = usa[0];
    const u32 sector_count = usa_cnt - 1;

    for (u32 i = 0; i < sector_count; ++i) {
        const u32 sector_end = (i + 1) * bytes_per_sector;
        if (sector_end > record_size) return false;
        auto* tail = reinterpret_cast<u16*>(record_buf + sector_end - 2);
        if (*tail != usn) return false; // Corrupt or torn sector
        *tail = usa[i + 1];
    }
    return true;
}

bool decode_data_runs(const u8* runs, size_t max_bytes, std::vector<MftExtent>& out_extents) {
    size_t pos = 0;
    i64 current_lcn = 0;
    while (pos < max_bytes) {
        const u8 header = runs[pos++];
        if (header == 0) break;

        const u8 len_bytes = header & 0x0Fu;
        const u8 off_bytes = (header >> 4) & 0x0Fu;
        if (len_bytes == 0 || len_bytes > 8 || off_bytes > 8) return false;
        if (pos + len_bytes + off_bytes > max_bytes) return false;

        u64 cluster_len = 0;
        for (u8 i = 0; i < len_bytes; ++i) {
            cluster_len |= static_cast<u64>(runs[pos++]) << (i * 8);
        }

        if (off_bytes == 0) {
            // Sparse run
            out_extents.push_back(MftExtent{ 0, cluster_len, true });
        } else {
            // Signed little-endian LCN delta
            i64 delta = 0;
            for (u8 i = 0; i < off_bytes; ++i) {
                delta |= static_cast<i64>(runs[pos++]) << (i * 8);
            }
            if (off_bytes < 8 && (delta & (1LL << (off_bytes * 8 - 1)))) {
                delta |= (~0LL << (off_bytes * 8));
            }
            current_lcn += delta;
            if (current_lcn < 0) return false;
            out_extents.push_back(MftExtent{ static_cast<u64>(current_lcn), cluster_len, false });
        }
    }
    return !out_extents.empty();
}

bool parse_mft_record(u8* record_buf, u32 record_size, u32 bytes_per_sector,
                      u64 record_index, ParsedMftRecord& out, u64 bytes_per_cluster) {
    out = ParsedMftRecord{};
    out.record_num = record_index;
    const u64 clus_sz = bytes_per_cluster ? bytes_per_cluster : 4096ULL;

    const auto* hdr = reinterpret_cast<const MftRecordHeader*>(record_buf);
    if (hdr->magic != kMftMagicFile) return false;
    if ((hdr->flags & kMftFlagInUse) == 0) return false;

    if (!apply_usa_fixup(record_buf, record_size, bytes_per_sector)) {
        return false;
    }

    out.in_use = true;
    out.is_dir = (hdr->flags & kMftFlagDirectory) != 0;
    out.base_record_num = hdr->base_record_ref & kFrnMask;

    u32 offset = hdr->attrs_offset;
    const u32 used_limit = std::min(record_size, hdr->bytes_used > 0 ? hdr->bytes_used : record_size);

    char utf8_tmp[1024];

    while (offset + 8 <= used_limit) {
        const auto* attr = reinterpret_cast<const MftAttrHeader*>(record_buf + offset);
        if (attr->type == kAttrEnd) break;
        if (attr->length < 16 || attr->length > record_size - offset) break;

        if (attr->type == kAttrStandardInfo && attr->non_resident == 0) {
            if (attr->length >= 24 && offset + 24 <= record_size) {
                const u32 val_off = offset + attr->resident.value_offset;
                if (attr->resident.value_length >= sizeof(MftStandardInfo) &&
                    val_off <= record_size &&
                    sizeof(MftStandardInfo) <= record_size - val_off) {
                    const auto* si = reinterpret_cast<const MftStandardInfo*>(record_buf + val_off);
                    out.has_si = true;
                    out.date_created  = si->creation_time;
                    out.date_modified = si->modified_time;
                    out.attrs         = si->file_attributes;
                }
            }
        } else if (attr->type == kAttrFileName && attr->non_resident == 0) {
            if (attr->length >= 24 && offset + 24 <= record_size) {
                const u32 val_off = offset + attr->resident.value_offset;
                if (attr->resident.value_length >= offsetof(MftFileNameAttr, name) &&
                    val_off <= record_size &&
                    attr->resident.value_length <= record_size - val_off) {
                    const auto* fn = reinterpret_cast<const MftFileNameAttr*>(record_buf + val_off);
                    const u32 name_bytes = static_cast<u32>(fn->name_length) * sizeof(wchar_t);
                    if (offsetof(MftFileNameAttr, name) + name_bytes <= attr->resident.value_length) {
                        const size_t n8 = utf16_to_utf8_buf(fn->name, fn->name_length, utf8_tmp, sizeof(utf8_tmp));
                        ParsedNameLink link{};
                        link.parent_frn = fn->parent_dir_ref & kFrnMask;
                        link.name_utf8.assign(utf8_tmp, n8);
                        link.ns       = fn->name_namespace;
                        link.fn_size  = fn->real_size;
                        link.fn_mtime = fn->modified_time;
                        link.fn_ctime = fn->creation_time;
                        out.names.push_back(std::move(link));
                    }
                }
            }
        } else if (attr->type == kAttrData) {
            if (attr->non_resident == 0) {
                // Resident $DATA: external allocated size is 0 (lives inside 1KB MFT record)
                if (attr->name_length == 0 && attr->length >= 24 && offset + 24 <= record_size) {
                    out.data_size = attr->resident.value_length;
                    out.has_unnamed_data = true;
                }
            } else if (attr->length >= 64 && offset + 64 <= record_size) {
                // Non-resident $DATA (both unnamed primary stream and named ADS streams)
                if (attr->name_length == 0 && attr->non_res.lowest_vcn == 0) {
                    out.data_size = attr->non_res.data_size;
                    out.has_unnamed_data = true;
                }
                const bool comp_or_sparse = (attr->flags & 0x8001u) != 0 ||
                                            attr->non_res.compression_unit > 0;
                if (comp_or_sparse) {
                    out.is_compressed_or_sparse = true;
                }
                const bool is_badclus = (record_index == 8ULL || out.base_record_num == 8ULL);
                const bool has_data_runs = (attr->non_res.data_runs_offset >= 64 &&
                                            attr->non_res.data_runs_offset < attr->length &&
                                            offset + attr->non_res.data_runs_offset < record_size);
                const bool first_run_sparse =
                    has_data_runs &&
                    record_buf[offset + attr->non_res.data_runs_offset] != 0u &&
                    ((record_buf[offset + attr->non_res.data_runs_offset] & 0xF0u) == 0u);

                if (is_badclus) {
                    // NTFS FRN 8 ($BadClus:$Bad) spans the entire volume as an unflagged sparse stream
                    // (flags == 0, compression_unit == 0). Count ONLY real non-sparse bad clusters!
                    if (has_data_runs) {
                        std::vector<MftExtent> extents;
                        decode_data_runs(record_buf + offset + attr->non_res.data_runs_offset,
                                         attr->length - attr->non_res.data_runs_offset,
                                         extents);
                        for (const auto& ex : extents) {
                            if (ex.sparse) {
                                out.is_compressed_or_sparse = true;
                            } else {
                                out.allocated_size += ex.cluster_count * clus_sz;
                            }
                        }
                    }
                    out.has_allocated = true;
                } else if (attr->non_res.lowest_vcn == 0) {
                    const bool has_compressed_size_field =
                        comp_or_sparse &&
                        attr->non_res.data_runs_offset >= 72 &&
                        attr->length >= 72 &&
                        offset + 72 <= record_size &&
                        (attr->name_length == 0 || attr->name_offset >= 72);
                    if (has_compressed_size_field) {
                        u64 comp_sz = 0;
                        std::memcpy(&comp_sz, record_buf + offset + 64, sizeof(comp_sz));
                        out.allocated_size += comp_sz;
                    } else if ((comp_or_sparse || first_run_sparse) && has_data_runs) {
                        std::vector<MftExtent> extents;
                        decode_data_runs(record_buf + offset + attr->non_res.data_runs_offset,
                                         attr->length - attr->non_res.data_runs_offset,
                                         extents);
                        for (const auto& ex : extents) {
                            if (ex.sparse) {
                                out.is_compressed_or_sparse = true;
                            } else {
                                out.allocated_size += ex.cluster_count * clus_sz;
                            }
                        }
                    } else {
                        out.allocated_size += attr->non_res.allocated_size;
                    }
                    out.has_allocated = true;
                }
            }
        }

        offset += attr->length;
    }

    return true;
}

namespace {

bool read_exact_at(HANDLE h, u64 offset, void* dst, u32 bytes) noexcept {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    u32 total = 0;
    while (total < bytes) {
        DWORD got = 0;
        if (!ReadFile(h, static_cast<u8*>(dst) + total, bytes - total, &got, nullptr) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

// Extracts $MFT's own $DATA data runs (including fragmented $MFT via $ATTRIBUTE_LIST)
bool extract_mft_extents(HANDLE h, const NTFS_VOLUME_DATA_BUFFER& vdata,
                         std::vector<MftExtent>& out_extents) {
    const u32 rec_sz  = vdata.BytesPerFileRecordSegment;
    const u32 sec_sz  = vdata.BytesPerSector;
    const u64 clus_sz = vdata.BytesPerCluster;
    if (rec_sz < 512 || rec_sz > 16384 || clus_sz == 0) return false;

    std::vector<u8> rec0(rec_sz);
    const u64 mft_byte_off = static_cast<u64>(vdata.MftStartLcn.QuadPart) * clus_sz;
    if (!read_exact_at(h, mft_byte_off, rec0.data(), rec_sz)) return false;
    if (!apply_usa_fixup(rec0.data(), rec_sz, sec_sz)) return false;

    const auto* hdr = reinterpret_cast<const MftRecordHeader*>(rec0.data());
    u32 off = hdr->attrs_offset;
    const u32 lim = std::min(rec_sz, hdr->bytes_used ? hdr->bytes_used : rec_sz);

    std::vector<u64> ext_rec_nums;
    while (off + 16 <= lim) {
        const auto* attr = reinterpret_cast<const MftAttrHeader*>(rec0.data() + off);
        if (attr->type == kAttrEnd) break;
        if (attr->length < 16 || attr->length > rec_sz - off) break;

        if (attr->type == kAttrData && attr->name_length == 0 && attr->non_resident == 1) {
            const u32 run_off = off + attr->non_res.data_runs_offset;
            if (run_off < off + attr->length) {
                decode_data_runs(rec0.data() + run_off, (off + attr->length) - run_off, out_extents);
            }
        } else if (attr->type == kAttrAttributeList && attr->non_resident == 0) {
            const u32 al_start = off + attr->resident.value_offset;
            const u32 al_end   = (al_start < rec_sz)
                ? (al_start + std::min(attr->resident.value_length, rec_sz - al_start))
                : al_start;
            u32 p = al_start;
            while (p + sizeof(MftAttrListEntry) <= al_end) {
                const auto* e = reinterpret_cast<const MftAttrListEntry*>(rec0.data() + p);
                if (e->record_length < 16) break;
                if (e->type == kAttrData && e->name_length == 0) {
                    const u64 ref = e->base_file_ref & kFrnMask;
                    if (ref != 0 && std::find(ext_rec_nums.begin(), ext_rec_nums.end(), ref) == ext_rec_nums.end()) {
                        ext_rec_nums.push_back(ref);
                    }
                }
                p += e->record_length;
            }
        }
        off += attr->length;
    }

    // If $MFT had extension records in $ATTRIBUTE_LIST, read their $DATA runs too
    for (u64 ext_rec : ext_rec_nums) {
        // Compute disk offset of ext_rec using extents gathered so far
        const u64 target_byte = ext_rec * rec_sz;
        u64 cur_byte = 0;
        u64 disk_off = 0;
        bool found = false;
        for (const auto& ex : out_extents) {
            const u64 ex_bytes = ex.cluster_count * clus_sz;
            if (target_byte >= cur_byte && target_byte + rec_sz <= cur_byte + ex_bytes) {
                disk_off = ex.lcn * clus_sz + (target_byte - cur_byte);
                found = true;
                break;
            }
            cur_byte += ex_bytes;
        }
        if (!found) continue;

        std::vector<u8> buf(rec_sz);
        if (!read_exact_at(h, disk_off, buf.data(), rec_sz)) continue;
        if (!apply_usa_fixup(buf.data(), rec_sz, sec_sz)) continue;

        const auto* eh = reinterpret_cast<const MftRecordHeader*>(buf.data());
        u32 eo = eh->attrs_offset;
        const u32 elim = std::min(rec_sz, eh->bytes_used ? eh->bytes_used : rec_sz);
        while (eo + 16 <= elim) {
            const auto* ea = reinterpret_cast<const MftAttrHeader*>(buf.data() + eo);
            if (ea->type == kAttrEnd) break;
            if (ea->length < 16 || ea->length > rec_sz - eo) break;
            if (ea->type == kAttrData && ea->name_length == 0 && ea->non_resident == 1) {
                const u32 ro = eo + ea->non_res.data_runs_offset;
                if (ro < eo + ea->length) {
                    decode_data_runs(buf.data() + ro, (eo + ea->length) - ro, out_extents);
                }
            }
            eo += ea->length;
        }
    }

    return !out_extents.empty();
}

// Filters out redundant DOS 8.3 short names while keeping all hard links in different parents
void filter_dos_short_names(std::vector<ParsedNameLink>& links) {
    if (links.size() <= 1) return;
    std::vector<ParsedNameLink> kept;
    kept.reserve(links.size());
    for (const auto& cand : links) {
        if (cand.ns == 2) {
            // Skip DOS 8.3 name if a Win32/POSIX name exists for the same parent
            bool has_long = false;
            for (const auto& other : links) {
                if (other.ns != 2 && other.parent_frn == cand.parent_frn) {
                    has_long = true;
                    break;
                }
            }
            if (has_long) continue;
        }
        kept.push_back(cand);
    }
    if (!kept.empty()) links.swap(kept);
}

std::string system_meta_name(u64 rec_idx) {
    switch (rec_idx) {
    case 0:  return "$MFT";
    case 1:  return "$MFTMirr";
    case 2:  return "$LogFile";
    case 3:  return "$Volume";
    case 4:  return "$AttrDef";
    case 6:  return "$Bitmap";
    case 7:  return "$Boot";
    case 8:  return "$BadClus";
    case 9:  return "$Secure";
    case 10: return "$UpCase";
    case 11: return "$Extend";
    default: return "$Meta_" + std::to_string(rec_idx);
    }
}

} // namespace

RawScanResult MftRawReader::scan_volume(
    const VolumeInfo& vol,
    const ScanProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag,
    MftScanOptions opts) {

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
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);

    if (h == INVALID_HANDLE_VALUE) {
        result.error_msg = "CreateFileW failed (requires elevation or HyperSearch service), err=" +
                           std::to_string(GetLastError());
        return result;
    }

    // 1. Capture USN Journal checkpoint BEFORE scanning MFT so zero changes are missed!
    USN_JOURNAL_DATA_V0 usn_data{};
    DWORD bytes_ret = 0;
    if (DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                        &usn_data, sizeof(usn_data), &bytes_ret, nullptr)) {
        result.volume.usn_journal_id = usn_data.UsnJournalID;
        result.volume.next_usn = usn_data.NextUsn;
    }

    // 2. Query NTFS volume geometry
    NTFS_VOLUME_DATA_BUFFER vdata{};
    if (!DeviceIoControl(h, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0,
                         &vdata, sizeof(vdata), &bytes_ret, nullptr)) {
        result.error_msg = "FSCTL_GET_NTFS_VOLUME_DATA failed, err=" + std::to_string(GetLastError());
        CloseHandle(h);
        return result;
    }

    const u32 rec_sz  = vdata.BytesPerFileRecordSegment;
    const u32 sec_sz  = vdata.BytesPerSector;
    const u64 clus_sz = vdata.BytesPerCluster;
    const u64 total_mft_bytes = static_cast<u64>(vdata.MftValidDataLength.QuadPart);
    const u64 estimated_records = (rec_sz > 0) ? (total_mft_bytes / rec_sz) : 0;

    // 3. Extract $MFT extents from Record 0
    std::vector<MftExtent> extents;
    if (!extract_mft_extents(h, vdata, extents)) {
        result.error_msg = "Failed to decode $MFT data runs";
        CloseHandle(h);
        return result;
    }

    // Pre-allocate staging containers
    result.records.reserve(static_cast<size_t>(estimated_records * 3 / 4 + 1024));
    result.names.reserve(static_cast<size_t>(estimated_records * 22 + 65536));

    // Extension records (rare: ~0.5% of files with huge $ATTRIBUTE_LIST)
    struct ExtPatch {
        bool has_si = false;
        bool has_data = false;
        bool has_allocated = false;
        bool is_compressed = false;
        u32  attrs = 0;
        u64  ctime = 0;
        u64  mtime = 0;
        u64  size = 0;
        u64  allocated_size = 0;
        std::vector<ParsedNameLink> extra_names;
    };
    std::unordered_map<u64, ExtPatch> ext_patches;
    FlatU64Map frn_to_first_idx(static_cast<size_t>(estimated_records / 2 + 1024));

    // 4. Stream $MFT extents in 8 MB sequential chunks
    constexpr u32 kChunkBytes = 8u * 1024u * 1024u;
    std::vector<u8> io_buf(kChunkBytes);

    u64 global_rec_index = 0;
    u64 bytes_processed  = 0;
    ParsedMftRecord parsed;

    for (const auto& ex : extents) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        const u64 ex_bytes = ex.cluster_count * clus_sz;
        if (ex.sparse) {
            global_rec_index += ex_bytes / rec_sz;
            bytes_processed  += ex_bytes;
            continue;
        }

        u64 ex_off = 0;
        while (ex_off < ex_bytes && bytes_processed < total_mft_bytes) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;

            const u64 remain_ex  = ex_bytes - ex_off;
            const u64 remain_mft = total_mft_bytes - bytes_processed;
            u64 to_read = std::min<u64>({ static_cast<u64>(kChunkBytes), remain_ex, remain_mft });
            // Align read size down to MFT record multiple (and sector multiple)
            to_read = (to_read / rec_sz) * rec_sz;
            if (to_read == 0) break;

            const u64 disk_off = ex.lcn * clus_sz + ex_off;
            if (!read_exact_at(h, disk_off, io_buf.data(), static_cast<u32>(to_read))) {
                break;
            }

            const u64 recs_in_chunk = to_read / rec_sz;
            for (u64 r = 0; r < recs_in_chunk; ++r) {
                const u64 rec_idx = global_rec_index + r;
                // Skip NTFS internal metadata records 0..15 except root dir 5 unless requested
                if (!opts.include_system_meta && rec_idx < 16 && rec_idx != 5) continue;

                u8* rec_ptr = io_buf.data() + r * rec_sz;
                if (!parse_mft_record(rec_ptr, rec_sz, sec_sz, rec_idx, parsed, clus_sz)) {
                    continue;
                }

                if (parsed.base_record_num != 0) {
                    // Extension record: store patch for base_record_num
                    auto& patch = ext_patches[parsed.base_record_num];
                    if (parsed.has_si) {
                        patch.has_si = true;
                        patch.attrs = parsed.attrs;
                        patch.ctime = parsed.date_created;
                        patch.mtime = parsed.date_modified;
                    }
                    if (parsed.has_unnamed_data) {
                        patch.has_data = true;
                        patch.size = parsed.data_size;
                    }
                    if (parsed.has_allocated) {
                        patch.has_allocated = true;
                        patch.allocated_size += parsed.allocated_size;
                    }
                    if (parsed.is_compressed_or_sparse) {
                        patch.is_compressed = true;
                    }
                    for (auto& nl : parsed.names) {
                        patch.extra_names.push_back(std::move(nl));
                    }
                    continue;
                }

                // Special handling for root directory (FRN 5)
                if (rec_idx == 5) {
                    RawRecord rr{};
                    rr.frn = 5;
                    rr.parent_frn = 5;
                    rr.date_modified = parsed.date_modified;
                    rr.date_created  = parsed.date_created;
                    rr.attrs = parsed.attrs | FILE_ATTRIBUTE_DIRECTORY;
                    rr.is_dir = 1;
                    rr.name_off = result.names.append(vol.root_path);
                    rr.name_len = static_cast<u16>(vol.root_path.size());
                    frn_to_first_idx.insert_or_assign(5, static_cast<u32>(result.records.size()));
                    result.records.push_back(rr);
                    continue;
                }

                // Skip empty 0-byte NTFS internal metadata files (e.g. healthy $BadClus, $Volume)
                if (opts.include_system_meta && rec_idx < 16 && rec_idx != 5 && !parsed.is_dir &&
                    parsed.allocated_size == 0 && parsed.data_size == 0) {
                    continue;
                }

                if (opts.include_system_meta && rec_idx < 16 && rec_idx != 5 &&
                    parsed.names.empty() && parsed.allocated_size > 0) {
                    ParsedNameLink syn{};
                    syn.parent_frn = 5;
                    syn.name_utf8  = system_meta_name(rec_idx);
                    syn.ns         = 1;
                    syn.fn_size    = parsed.data_size;
                    syn.fn_mtime   = parsed.date_modified;
                    syn.fn_ctime   = parsed.date_created;
                    parsed.names.push_back(std::move(syn));
                }

                filter_dos_short_names(parsed.names);
                if (parsed.names.empty()) continue;

                bool emitted_first = false;
                for (size_t li = 0; li < parsed.names.size(); ++li) {
                    const auto& nl = parsed.names[li];
                    if (nl.name_utf8.empty()) continue;
                    const bool is_root_meta = (nl.parent_frn == 5 && nl.name_utf8[0] == '$');
                    // Skip NTFS system dotfiles directly under root ($MFT, $Extend, etc.) unless requested
                    if (!opts.include_system_meta && is_root_meta) continue;

                    RawRecord rr{};
                    rr.frn           = rec_idx;
                    rr.parent_frn    = nl.parent_frn;
                    rr.file_size     = parsed.is_dir ? 0 : (parsed.has_unnamed_data ? parsed.data_size : nl.fn_size);
                    rr.date_modified = parsed.has_si ? parsed.date_modified : nl.fn_mtime;
                    rr.date_created  = parsed.has_si ? parsed.date_created  : nl.fn_ctime;
                    rr.attrs         = parsed.attrs | (parsed.is_dir ? FILE_ATTRIBUTE_DIRECTORY : 0u);
                    rr.is_dir        = parsed.is_dir ? 1 : 0;
                    if (!emitted_first) {
                        emitted_first = true;
                        rr.allocated_size = (opts.track_allocated && !parsed.is_dir) ? parsed.allocated_size : 0;
                        frn_to_first_idx.insert_or_assign(rec_idx, static_cast<u32>(result.records.size()));
                    } else {
                        rr.allocated_size = 0;
                        rr.flags |= kRawFlagHardlinkDup;
                    }
                    if (opts.track_allocated && parsed.is_compressed_or_sparse) {
                        rr.flags |= kRawFlagCompressed;
                    }
                    if (opts.include_system_meta &&
                        ((rec_idx < 16 && rec_idx != 5) ||
                         (is_root_meta && _stricmp(nl.name_utf8.c_str(), "$Recycle.Bin") != 0))) {
                        rr.flags |= kRawFlagSystemMeta;
                    }
                    rr.name_off      = result.names.append(nl.name_utf8);
                    rr.name_len      = static_cast<u16>(nl.name_utf8.size());
                    result.records.push_back(rr);
                }
            }

            global_rec_index += recs_in_chunk;
            bytes_processed  += to_read;
            ex_off           += to_read;

            if (progress_cb) {
                progress_cb(ScanProgress{ vol.drive_letter, result.records.size(), estimated_records });
            }
        }
    }

    // 5. Apply extension-record patches (file sizes / names stored in split MFT records)
    for (auto& [base_frn, patch] : ext_patches) {
        if (const u32* idx_ptr = frn_to_first_idx.find(base_frn)) {
            auto& rr = result.records[*idx_ptr];
            if (patch.has_data && !rr.is_dir && rr.file_size == 0) {
                rr.file_size = patch.size;
            }
            if (patch.has_si && rr.date_modified == 0) {
                rr.date_modified = patch.mtime;
                rr.date_created  = patch.ctime;
                rr.attrs         = patch.attrs;
            }
            if (opts.track_allocated && !rr.is_dir) {
                if (patch.has_allocated) {
                    rr.allocated_size += patch.allocated_size;
                }
                if (patch.is_compressed) {
                    rr.flags |= kRawFlagCompressed;
                }
            }
        } else if (!patch.extra_names.empty()) {
            filter_dos_short_names(patch.extra_names);
            bool emitted_first = false;
            for (const auto& nl : patch.extra_names) {
                if (nl.name_utf8.empty()) continue;
                const bool is_root_meta = (nl.parent_frn == 5 && nl.name_utf8[0] == '$');
                if (!opts.include_system_meta && is_root_meta) continue;
                RawRecord rr{};
                rr.frn           = base_frn;
                rr.parent_frn    = nl.parent_frn;
                rr.is_dir        = (patch.attrs & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
                rr.file_size     = rr.is_dir ? 0 : (patch.has_data ? patch.size : nl.fn_size);
                rr.date_modified = patch.has_si ? patch.mtime : nl.fn_mtime;
                rr.date_created  = patch.has_si ? patch.ctime : nl.fn_ctime;
                rr.attrs         = patch.attrs;
                if (!emitted_first) {
                    emitted_first = true;
                    rr.allocated_size = (opts.track_allocated && !rr.is_dir) ? patch.allocated_size : 0;
                } else {
                    rr.allocated_size = 0;
                    rr.flags |= kRawFlagHardlinkDup;
                }
                if (opts.track_allocated && patch.is_compressed) {
                    rr.flags |= kRawFlagCompressed;
                }
                if (opts.include_system_meta &&
                    ((base_frn < 16 && base_frn != 5) ||
                     (is_root_meta && _stricmp(nl.name_utf8.c_str(), "$Recycle.Bin") != 0))) {
                    rr.flags |= kRawFlagSystemMeta;
                }
                rr.name_off      = result.names.append(nl.name_utf8);
                rr.name_len      = static_cast<u16>(nl.name_utf8.size());
                result.records.push_back(rr);
            }
        }
    }

    CloseHandle(h);

    const auto t1 = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.volume.used_raw_mft = true;
    result.success = true;
    return result;
}

} // namespace hs
