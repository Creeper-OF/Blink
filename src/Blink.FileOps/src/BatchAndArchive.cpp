#include "Blink/FileOps/FileOps.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_set>

namespace blink::ops {

namespace {

std::wstring RunHiddenCaptureUtf8(const std::wstring& cmd_line, DWORD* out_exit = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;

    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = cmd_line;
    const BOOL ok = CreateProcessW(
        nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);

    std::string raw;
    if (ok) {
        char buf[4096];
        DWORD read_bytes = 0;
        while (ReadFile(rd, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
            raw.append(buf, read_bytes);
            if (raw.size() > 8 * 1024 * 1024) break;
        }
        WaitForSingleObject(pi.hProcess, 15000);
        if (out_exit) GetExitCodeProcess(pi.hProcess, out_exit);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rd);

    if (raw.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), wide.data(), n);
    return wide;
}

std::wstring FileNameOf(const std::wstring& full) {
    const size_t slash = full.find_last_of(L'\\');
    return (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
}

std::string WideToUtf8Zip(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// ---------------------------------------------------------------------------
// Pure C++20 IEEE 802.3 CRC-32 + RFC 1951 LZ77 Fixed-Huffman DEFLATE + PKZIP
// ---------------------------------------------------------------------------
const std::array<uint32_t, 256>& Crc32Table() {
    static const std::array<uint32_t, 256> kTable = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    return kTable;
}

uint32_t UpdateCrc32(uint32_t crc, const uint8_t* data, size_t len) {
    const auto& tbl = Crc32Table();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = tbl[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

struct DeflateBitWriter {
    std::vector<uint8_t> out;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    void WriteBits(uint32_t val, int nbits) {
        bit_buf |= (val << bit_cnt);
        bit_cnt += nbits;
        while (bit_cnt >= 8) {
            out.push_back(static_cast<uint8_t>(bit_buf & 0xFFu));
            bit_buf >>= 8;
            bit_cnt -= 8;
        }
    }

    void WriteHuffMsb(uint32_t code, int nbits) {
        uint32_t rev = 0;
        for (int i = 0; i < nbits; ++i) {
            rev = (rev << 1) | ((code >> i) & 1u);
        }
        WriteBits(rev, nbits);
    }

    void EmitFixedLitLen(uint32_t sym) {
        if (sym <= 143) {
            WriteHuffMsb(0x30u + sym, 8);
        } else if (sym <= 255) {
            WriteHuffMsb(0x190u + (sym - 144u), 9);
        } else if (sym <= 279) {
            WriteHuffMsb(sym - 256u, 7);
        } else {
            WriteHuffMsb(0xC0u + (sym - 280u), 8);
        }
    }

    void EmitMatch(uint32_t length, uint32_t distance) {
        static constexpr uint16_t kLenBase[29] = {
            3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
            35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
        };
        static constexpr uint8_t kLenExtra[29] = {
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
            3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
        };
        static constexpr uint16_t kDistBase[30] = {
            1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
            257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
        };
        static constexpr uint8_t kDistExtra[30] = {
            0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
            7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
        };

        int lcode = 28;
        if (length < 258) {
            for (int i = 0; i < 28; ++i) {
                if (length < kLenBase[i + 1]) {
                    lcode = i;
                    break;
                }
            }
        }
        EmitFixedLitLen(257u + static_cast<uint32_t>(lcode));
        if (kLenExtra[lcode] > 0) {
            WriteBits(length - kLenBase[lcode], kLenExtra[lcode]);
        }

        int dcode = 29;
        for (int i = 0; i < 29; ++i) {
            if (distance < kDistBase[i + 1]) {
                dcode = i;
                break;
            }
        }
        WriteHuffMsb(static_cast<uint32_t>(dcode), 5);
        if (kDistExtra[dcode] > 0) {
            WriteBits(distance - kDistBase[dcode], kDistExtra[dcode]);
        }
    }

    void Flush() {
        if (bit_cnt > 0) {
            out.push_back(static_cast<uint8_t>(bit_buf & 0xFFu));
            bit_buf = 0;
            bit_cnt = 0;
        }
    }
};

std::vector<uint8_t> CompressDeflateFixed(const uint8_t* data, size_t len) {
    DeflateBitWriter bw;
    bw.out.reserve(len / 2 + 64);
    bw.WriteBits(1, 1); // BFINAL = 1
    bw.WriteBits(1, 2); // BTYPE = 01 (Fixed Huffman)

    constexpr size_t kWinSize = 32768;
    constexpr size_t kWinMask = kWinSize - 1;
    constexpr size_t kHashBits = 15;
    constexpr size_t kHashSize = 1u << kHashBits;
    std::vector<int32_t> head(kHashSize, -1);
    std::vector<int32_t> prev(kWinSize, -1);

    auto hash4 = [&](size_t pos) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, data + pos, 4);
        return (v * 0x1E35A7BDu) >> (32 - kHashBits);
    };

    size_t pos = 0;
    while (pos < len) {
        uint32_t best_len = 0;
        uint32_t best_dist = 0;

        if (pos + 4 <= len) {
            const uint32_t h = hash4(pos);
            int32_t cand = head[h];
            prev[pos & kWinMask] = cand;
            head[h] = static_cast<int32_t>(pos);

            const uint32_t max_len = static_cast<uint32_t>(std::min<size_t>(258, len - pos));
            int chain = 0;
            while (cand >= 0 && (pos - static_cast<size_t>(cand)) <= kWinSize && chain < 48) {
                ++chain;
                const size_t cpos = static_cast<size_t>(cand);
                if (data[cpos + best_len] == data[pos + best_len] && data[cpos] == data[pos]) {
                    uint32_t mlen = 0;
                    while (mlen < max_len && data[cpos + mlen] == data[pos + mlen]) {
                        ++mlen;
                    }
                    if (mlen >= 4 && mlen > best_len) {
                        best_len = mlen;
                        best_dist = static_cast<uint32_t>(pos - cpos);
                        if (mlen == max_len) break;
                    }
                }
                const int32_t next_cand = prev[cpos & kWinMask];
                if (next_cand >= cand) break;
                cand = next_cand;
            }
        }

        if (best_len >= 4) {
            bw.EmitMatch(best_len, best_dist);
            const size_t end_step = pos + best_len;
            ++pos;
            while (pos < end_step) {
                if (pos + 4 <= len) {
                    const uint32_t h = hash4(pos);
                    prev[pos & kWinMask] = head[h];
                    head[h] = static_cast<int32_t>(pos);
                }
                ++pos;
            }
        } else {
            bw.EmitFixedLitLen(data[pos]);
            ++pos;
        }
    }

    bw.EmitFixedLitLen(256); // End of block
    bw.Flush();
    return std::move(bw.out);
}

bool IsPrecompressedExt(const std::wstring& full_path) {
    const size_t dot = full_path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    const std::wstring ext = core::ToLowerFast(full_path.substr(dot + 1));
    static const std::unordered_set<std::wstring> kStoreExts = {
        L"zip", L"7z", L"rar", L"gz", L"tgz", L"xz", L"zst", L"bz2",
        L"png", L"jpg", L"jpeg", L"webp", L"gif", L"avif", L"heic",
        L"mp4", L"mkv", L"mov", L"webm", L"avi", L"mp3", L"flac", L"aac", L"ogg", L"m4a"
    };
    return kStoreExts.find(ext) != kStoreExts.end();
}

void FileTimeToZipDosTime(FILETIME ft_utc, uint16_t& out_dos_date, uint16_t& out_dos_time) {
    FILETIME local_ft{};
    WORD d = 0x21, t = 0x00; // Default 1980-01-01 00:00
    if ((ft_utc.dwLowDateTime != 0 || ft_utc.dwHighDateTime != 0) &&
        FileTimeToLocalFileTime(&ft_utc, &local_ft) &&
        FileTimeToDosDateTime(&local_ft, &d, &t)) {
        out_dos_date = d;
        out_dos_time = t;
    } else {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        const uint16_t yr = static_cast<uint16_t>(std::clamp<int>(now.wYear - 1980, 0, 127));
        out_dos_date = static_cast<uint16_t>((yr << 9) | (now.wMonth << 5) | now.wDay);
        out_dos_time = static_cast<uint16_t>((now.wHour << 11) | (now.wMinute << 5) | (now.wSecond / 2));
    }
}

bool WriteExact(HANDLE h, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t done = 0;
    while (done < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 1024 * 1024));
        DWORD wr = 0;
        if (!WriteFile(h, p + done, chunk, &wr, nullptr) || wr != chunk) return false;
        done += wr;
    }
    return true;
}

void AppendLe16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void AppendLe32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

struct ZipPlanEntry {
    std::wstring disk_path;
    std::string rel_utf8; // Forward-slash relative path inside ZIP (trailing '/' for dirs)
    bool is_dir = false;
    FILETIME mtime{};
    uint64_t size_bytes = 0;
};

void CollectZipPlanRecursive(const std::wstring& disk_path,
                             const std::wstring& rel_wide,
                             const std::wstring& dest_zip_lower,
                             std::vector<ZipPlanEntry>& out) {
    if (out.size() >= 65530) return;
    if (core::ToLowerFast(core::NormalizeDirectoryPath(disk_path)) == dest_zip_lower) {
        return; // Never pack the target .zip into itself!
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(disk_path.c_str(), GetFileExInfoStandard, &fad)) return;

    std::wstring clean_rel = rel_wide;
    for (auto& ch : clean_rel) {
        if (ch == L'\\') ch = L'/';
    }
    while (!clean_rel.empty() && clean_rel.front() == L'/') clean_rel.erase(clean_rel.begin());
    if (clean_rel.empty()) return;

    const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (is_dir) {
        if (clean_rel.back() != L'/') clean_rel.push_back(L'/');
        out.push_back({disk_path, WideToUtf8Zip(clean_rel), true, fad.ftLastWriteTime, 0});

        // Do not recurse into directory symlinks/junctions to prevent infinite loops
        if ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return;

        WIN32_FIND_DATAW fd{};
        const std::wstring pat = core::JoinPath(disk_path, L"*");
        HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (hf == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            const std::wstring child_disk = core::JoinPath(disk_path, fd.cFileName);
            const std::wstring child_rel = clean_rel + fd.cFileName;
            CollectZipPlanRecursive(child_disk, child_rel, dest_zip_lower, out);
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    } else {
        const uint64_t fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        out.push_back({disk_path, WideToUtf8Zip(clean_rel), false, fad.ftLastWriteTime, fsz});
    }
}

} // namespace

std::vector<BatchRenamePreview> PreviewBatchRename(
    const std::vector<std::wstring>& full_paths,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter) {
    std::vector<BatchRenamePreview> plan;
    plan.reserve(full_paths.size());
    std::unordered_set<std::wstring> seen_lower;

    int counter = 1;
    for (const auto& full : full_paths) {
        const std::wstring old_name = FileNameOf(full);
        const size_t dot = old_name.find_last_of(L'.');
        const bool has_ext = (dot != std::wstring::npos && dot > 0);
        std::wstring stem = has_ext ? old_name.substr(0, dot) : old_name;
        const std::wstring ext = has_ext ? old_name.substr(dot) : L"";

        if (!find_text.empty()) {
            size_t pos = 0;
            while ((pos = stem.find(find_text, pos)) != std::wstring::npos) {
                stem.replace(pos, find_text.size(), replace_text);
                pos += replace_text.size();
            }
        }

        std::wstring new_stem = prefix + stem + suffix;
        if (add_counter) {
            wchar_t num[16]{};
            std::swprintf(num, std::size(num), L"_%03d", counter++);
            new_stem += num;
        }

        const std::wstring new_name = new_stem + ext;
        const std::wstring low = core::ToLowerFast(new_name);
        const bool bad_chars = (new_name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos);
        const bool dup = !seen_lower.insert(low).second;

        plan.push_back({old_name, new_name, full, bad_chars || dup || new_name.empty()});
    }
    return plan;
}

OpResult ExecuteBatchRename(const std::vector<BatchRenamePreview>& plan, UndoManager* undo) {
    OpResult res;
    for (const auto& item : plan) {
        if (item.conflict) {
            res.message = L"批量重命名计划存在重名或非法字符冲突，已中止执行";
            return res;
        }
    }

    int renamed = 0;
    for (const auto& item : plan) {
        if (item.old_name == item.new_name) continue;
        auto r = RenamePath(item.full_old_path, item.new_name);
        if (!r.ok) {
            res.message = L"重命名 " + item.old_name + L" 失败：" + r.message;
            return res;
        }
        if (undo) {
            undo->Push({UndoKind::Rename, item.full_old_path, r.created_or_target_path});
        }
        ++renamed;
    }

    res.ok = true;
    res.message = L"已完成 " + std::to_wstring(renamed) + L" 项批量重命名";
    return res;
}

bool IsSupportedArchiveExt(const std::wstring& ext) {
    return ext == L"zip" || ext == L"7z" || ext == L"rar" ||
           ext == L"tar" || ext == L"gz" || ext == L"tgz" ||
           ext == L"xz" || ext == L"zst";
}

std::vector<ArchiveItem> ListArchiveEntries(const std::wstring& archive_path) {
    std::vector<ArchiveItem> out;
    if (archive_path.empty()) return out;

    // Windows 11 built-in tar.exe uses libarchive and natively reads ZIP, 7z, RAR, TAR, GZ, XZ, ZST.
    const std::wstring cmd = L"tar.exe -tf \"" + archive_path + L"\"";
    DWORD exit_code = 1;
    const std::wstring listing = RunHiddenCaptureUtf8(cmd, &exit_code);
    if (exit_code != 0 || listing.empty()) return out;

    std::wstringstream ss(listing);
    std::wstring line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (line.empty()) continue;
        const bool is_dir = (line.back() == L'/' || line.back() == L'\\');
        out.push_back({line, is_dir, 0});
        if (out.size() >= 2000) break;
    }
    return out;
}

OpResult ExtractArchiveToDir(const std::wstring& archive_path, const std::wstring& dest_dir) {
    OpResult res;
    if (archive_path.empty() || dest_dir.empty()) return res;
    CreateDirectoryW(dest_dir.c_str(), nullptr);

    const std::wstring cmd = L"tar.exe -xf \"" + archive_path + L"\" -C \"" + dest_dir + L"\"";
    DWORD exit_code = 1;
    RunHiddenCaptureUtf8(cmd, &exit_code);
    res.ok = (exit_code == 0);
    if (res.ok) {
        res.created_or_target_path = dest_dir;
        res.message = L"解压完成";
    } else {
        res.message = L"解压失败（可能压缩包受密码保护或格式不支持）";
    }
    return res;
}

std::wstring SuggestZipOutputPath(const std::vector<std::wstring>& source_paths) {
    if (source_paths.empty()) return {};
    const std::wstring first = core::NormalizeDirectoryPath(source_paths[0]);
    if (first.empty()) return {};
    const std::wstring parent = core::ParentDirectoryPath(first);
    if (parent.empty()) return {};

    std::wstring stem;
    if (source_paths.size() == 1) {
        const std::wstring leaf = FileNameOf(first);
        const DWORD attr = GetFileAttributesW(first.c_str());
        const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        const size_t dot = is_dir ? std::wstring::npos : leaf.find_last_of(L'.');
        stem = (dot != std::wstring::npos && dot > 0) ? leaf.substr(0, dot) : leaf;
    } else {
        stem = FileNameOf(parent);
        if (stem.empty() || (stem.size() <= 3 && stem.find(L':') != std::wstring::npos)) {
            const std::wstring leaf = FileNameOf(first);
            const size_t dot = leaf.find_last_of(L'.');
            stem = ((dot != std::wstring::npos && dot > 0) ? leaf.substr(0, dot) : leaf) + L"_归档";
        }
    }
    if (stem.empty()) stem = L"新建压缩包";

    std::wstring cand = core::JoinPath(parent, stem + L".zip");
    if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    for (int i = 2; i < 10000; ++i) {
        cand = core::JoinPath(parent, stem + L" (" + std::to_wstring(i) + L").zip");
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    }
    return cand;
}

OpResult CreateZipArchive(const std::vector<std::wstring>& source_paths, const std::wstring& dest_zip_path) {
    OpResult res;
    const std::wstring norm_dest = core::NormalizeDirectoryPath(dest_zip_path);
    if (source_paths.empty() || norm_dest.empty()) {
        res.message = L"无效的压缩源或目标路径";
        return res;
    }

    const std::wstring dest_lower = core::ToLowerFast(norm_dest);
    std::vector<ZipPlanEntry> plan;
    std::unordered_set<std::wstring> top_names_lower;
    for (const auto& raw_src : source_paths) {
        const std::wstring src = core::NormalizeDirectoryPath(raw_src);
        if (src.empty()) continue;
        std::wstring leaf = FileNameOf(src);
        if (leaf.empty()) continue;
        // Disambiguate if multiple sources from different folders share the same top-level name
        std::wstring unique_leaf = leaf;
        int dup = 2;
        while (!top_names_lower.insert(core::ToLowerFast(unique_leaf)).second) {
            const size_t dot = leaf.find_last_of(L'.');
            unique_leaf = (dot != std::wstring::npos && dot > 0)
                ? (leaf.substr(0, dot) + L"_" + std::to_wstring(dup++) + leaf.substr(dot))
                : (leaf + L"_" + std::to_wstring(dup++));
        }
        CollectZipPlanRecursive(src, unique_leaf, dest_lower, plan);
    }

    if (plan.empty()) {
        res.message = L"没有可压缩的有效文件或目录";
        return res;
    }
    if (plan.size() > 65530) {
        res.message = L"单次原生 ZIP 打包最多支持 65,530 个条目";
        return res;
    }

    HANDLE hz = CreateFileW(norm_dest.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hz == INVALID_HANDLE_VALUE) {
        res.win32_error = GetLastError();
        res.message = L"无法创建目标 ZIP 文件";
        return res;
    }

    struct CdRecord {
        std::string name_utf8;
        uint16_t method = 0;
        uint16_t dos_time = 0;
        uint16_t dos_date = 0;
        uint32_t crc32 = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t ext_attr = 0;
        uint32_t local_offset = 0;
    };
    std::vector<CdRecord> cd_records;
    cd_records.reserve(plan.size());

    uint64_t cur_offset = 0;
    bool ok = true;
    constexpr size_t kMaxInMemoryDeflate = 64ULL * 1024ULL * 1024ULL; // 64 MB

    for (const auto& item : plan) {
        if (item.rel_utf8.empty() || item.rel_utf8.size() > 65535) continue;
        if (cur_offset >= 0xFFFFFF00ULL || item.size_bytes >= 0xFFFFFF00ULL) {
            res.message = L"单个文件或压缩包超过 4 GB ZIP32 上限";
            ok = false;
            break;
        }

        uint16_t dos_date = 0, dos_time = 0;
        FileTimeToZipDosTime(item.mtime, dos_date, dos_time);

        if (item.is_dir) {
            std::vector<uint8_t> lfh;
            lfh.reserve(30 + item.rel_utf8.size());
            AppendLe32(lfh, 0x04034B50u);
            AppendLe16(lfh, 20);      // Version needed 2.0
            AppendLe16(lfh, 0x0800u); // UTF-8 filename flag
            AppendLe16(lfh, 0);       // Method 0 (Store)
            AppendLe16(lfh, dos_time);
            AppendLe16(lfh, dos_date);
            AppendLe32(lfh, 0);
            AppendLe32(lfh, 0);
            AppendLe32(lfh, 0);
            AppendLe16(lfh, static_cast<uint16_t>(item.rel_utf8.size()));
            AppendLe16(lfh, 0);
            lfh.insert(lfh.end(), item.rel_utf8.begin(), item.rel_utf8.end());

            if (!WriteExact(hz, lfh.data(), lfh.size())) { ok = false; break; }
            cd_records.push_back({item.rel_utf8, 0, dos_time, dos_date, 0, 0, 0, 0x10u, static_cast<uint32_t>(cur_offset)});
            cur_offset += lfh.size();
            continue;
        }

        HANDLE hf = CreateFileW(item.disk_path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            continue; // Skip locked/disappeared file cleanly
        }

        LARGE_INTEGER fsz_li{};
        if (!GetFileSizeEx(hf, &fsz_li) || fsz_li.QuadPart < 0 || static_cast<uint64_t>(fsz_li.QuadPart) >= 0xFFFFFF00ULL) {
            CloseHandle(hf);
            res.message = L"读取源文件大小失败或超过 4 GB 上限";
            ok = false;
            break;
        }
        const uint32_t raw_size = static_cast<uint32_t>(fsz_li.QuadPart);
        const bool try_deflate = (raw_size >= 32 && raw_size <= kMaxInMemoryDeflate && !IsPrecompressedExt(item.disk_path));

        if (raw_size <= kMaxInMemoryDeflate) {
            std::vector<uint8_t> raw(raw_size);
            size_t got_total = 0;
            bool rd_ok = true;
            while (got_total < raw_size) {
                DWORD got = 0;
                const DWORD ask = static_cast<DWORD>(std::min<size_t>(raw_size - got_total, 1024 * 1024));
                if (!ReadFile(hf, raw.data() + got_total, ask, &got, nullptr) || got == 0) {
                    rd_ok = false;
                    break;
                }
                got_total += got;
            }
            CloseHandle(hf);
            if (!rd_ok) { ok = false; break; }

            const uint32_t crc = UpdateCrc32(0, raw.data(), raw.size());
            std::vector<uint8_t> comp;
            uint16_t method = 0;
            if (try_deflate) {
                comp = CompressDeflateFixed(raw.data(), raw.size());
                if (comp.size() < raw.size()) {
                    method = 8; // DEFLATE
                }
            }
            const uint8_t* payload_ptr = (method == 8) ? comp.data() : raw.data();
            const uint32_t payload_len = static_cast<uint32_t>((method == 8) ? comp.size() : raw.size());

            std::vector<uint8_t> lfh;
            lfh.reserve(30 + item.rel_utf8.size());
            AppendLe32(lfh, 0x04034B50u);
            AppendLe16(lfh, (method == 8) ? 20 : 10);
            AppendLe16(lfh, 0x0800u);
            AppendLe16(lfh, method);
            AppendLe16(lfh, dos_time);
            AppendLe16(lfh, dos_date);
            AppendLe32(lfh, crc);
            AppendLe32(lfh, payload_len);
            AppendLe32(lfh, raw_size);
            AppendLe16(lfh, static_cast<uint16_t>(item.rel_utf8.size()));
            AppendLe16(lfh, 0);
            lfh.insert(lfh.end(), item.rel_utf8.begin(), item.rel_utf8.end());

            if (!WriteExact(hz, lfh.data(), lfh.size()) ||
                (payload_len > 0 && !WriteExact(hz, payload_ptr, payload_len))) {
                ok = false;
                break;
            }
            cd_records.push_back({
                item.rel_utf8, method, dos_time, dos_date, crc,
                payload_len, raw_size, 0x20u, static_cast<uint32_t>(cur_offset)
            });
            cur_offset += lfh.size() + payload_len;
        } else {
            // Streaming STORE path for large files (> 64 MB) with bounded 256 KB RAM footprint
            const uint32_t lfh_offset = static_cast<uint32_t>(cur_offset);
            std::vector<uint8_t> lfh;
            lfh.reserve(30 + item.rel_utf8.size());
            AppendLe32(lfh, 0x04034B50u);
            AppendLe16(lfh, 10);
            AppendLe16(lfh, 0x0800u);
            AppendLe16(lfh, 0);
            AppendLe16(lfh, dos_time);
            AppendLe16(lfh, dos_date);
            AppendLe32(lfh, 0); // Placeholder CRC32 (offset +14)
            AppendLe32(lfh, raw_size);
            AppendLe32(lfh, raw_size);
            AppendLe16(lfh, static_cast<uint16_t>(item.rel_utf8.size()));
            AppendLe16(lfh, 0);
            lfh.insert(lfh.end(), item.rel_utf8.begin(), item.rel_utf8.end());

            if (!WriteExact(hz, lfh.data(), lfh.size())) {
                CloseHandle(hf);
                ok = false;
                break;
            }

            std::vector<uint8_t> chunk(256 * 1024);
            uint32_t crc = 0;
            uint32_t streamed = 0;
            while (streamed < raw_size) {
                DWORD got = 0;
                const DWORD ask = static_cast<DWORD>(std::min<size_t>(chunk.size(), raw_size - streamed));
                if (!ReadFile(hf, chunk.data(), ask, &got, nullptr) || got == 0) {
                    ok = false;
                    break;
                }
                crc = UpdateCrc32(crc, chunk.data(), got);
                if (!WriteExact(hz, chunk.data(), got)) {
                    ok = false;
                    break;
                }
                streamed += got;
            }
            CloseHandle(hf);
            if (!ok) break;

            // Patch CRC32 in Local File Header
            LARGE_INTEGER crc_pos{};
            crc_pos.QuadPart = static_cast<LONGLONG>(lfh_offset) + 14;
            LARGE_INTEGER end_pos{};
            end_pos.QuadPart = static_cast<LONGLONG>(lfh_offset) + static_cast<LONGLONG>(lfh.size()) + streamed;
            uint8_t crc_le[4] = {
                static_cast<uint8_t>(crc & 0xFFu),
                static_cast<uint8_t>((crc >> 8) & 0xFFu),
                static_cast<uint8_t>((crc >> 16) & 0xFFu),
                static_cast<uint8_t>((crc >> 24) & 0xFFu)
            };
            if (!SetFilePointerEx(hz, crc_pos, nullptr, FILE_BEGIN) ||
                !WriteExact(hz, crc_le, 4) ||
                !SetFilePointerEx(hz, end_pos, nullptr, FILE_BEGIN)) {
                ok = false;
                break;
            }
            cd_records.push_back({
                item.rel_utf8, 0, dos_time, dos_date, crc,
                streamed, streamed, 0x20u, lfh_offset
            });
            cur_offset += lfh.size() + streamed;
        }
    }

    if (ok) {
        const uint32_t cd_offset = static_cast<uint32_t>(cur_offset);
        std::vector<uint8_t> cd_buf;
        cd_buf.reserve(cd_records.size() * 64 + 22);
        for (const auto& r : cd_records) {
            AppendLe32(cd_buf, 0x02014B50u);
            AppendLe16(cd_buf, 20); // Made by FAT/NTFS 2.0
            AppendLe16(cd_buf, (r.method == 8 || r.ext_attr == 0x10u) ? 20 : 10);
            AppendLe16(cd_buf, 0x0800u);
            AppendLe16(cd_buf, r.method);
            AppendLe16(cd_buf, r.dos_time);
            AppendLe16(cd_buf, r.dos_date);
            AppendLe32(cd_buf, r.crc32);
            AppendLe32(cd_buf, r.comp_size);
            AppendLe32(cd_buf, r.uncomp_size);
            AppendLe16(cd_buf, static_cast<uint16_t>(r.name_utf8.size()));
            AppendLe16(cd_buf, 0); // Extra len
            AppendLe16(cd_buf, 0); // Comment len
            AppendLe16(cd_buf, 0); // Disk start
            AppendLe16(cd_buf, 0); // Internal attr
            AppendLe32(cd_buf, r.ext_attr);
            AppendLe32(cd_buf, r.local_offset);
            cd_buf.insert(cd_buf.end(), r.name_utf8.begin(), r.name_utf8.end());
        }
        const uint32_t cd_size = static_cast<uint32_t>(cd_buf.size());

        // End of Central Directory (EOCD)
        AppendLe32(cd_buf, 0x06054B50u);
        AppendLe16(cd_buf, 0);
        AppendLe16(cd_buf, 0);
        AppendLe16(cd_buf, static_cast<uint16_t>(cd_records.size()));
        AppendLe16(cd_buf, static_cast<uint16_t>(cd_records.size()));
        AppendLe32(cd_buf, cd_size);
        AppendLe32(cd_buf, cd_offset);
        AppendLe16(cd_buf, 0);

        if (!WriteExact(hz, cd_buf.data(), cd_buf.size())) {
            ok = false;
        }
    }

    CloseHandle(hz);
    if (!ok) {
        DeleteFileW(norm_dest.c_str());
        if (res.message.empty()) res.message = L"打包 ZIP 压缩包失败";
        return res;
    }

    res.ok = true;
    res.created_or_target_path = norm_dest;
    res.message = L"已打包 " + std::to_wstring(cd_records.size()) + L" 项为 ZIP 压缩包";
    return res;
}

} // namespace blink::ops
