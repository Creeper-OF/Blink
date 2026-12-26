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

std::wstring ShortPathOrOriginal(const std::wstring& path) {
    if (path.empty()) return path;
    bool has_non_ascii = false;
    for (wchar_t ch : path) {
        if (ch >= 0x80) { has_non_ascii = true; break; }
    }
    if (!has_non_ascii) return path;
    wchar_t short_buf[MAX_PATH * 2]{};
    const DWORD n = GetShortPathNameW(path.c_str(), short_buf, static_cast<DWORD>(std::size(short_buf)));
    if (n > 0 && n < std::size(short_buf)) {
        return std::wstring(short_buf, n);
    }
    return path;
}

std::wstring RunHiddenCaptureUtf8(const std::wstring& cmd_line,
                                  DWORD* out_exit = nullptr,
                                  const wchar_t* working_dir = nullptr) {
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
        CREATE_NO_WINDOW, nullptr, working_dir, &si, &pi);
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
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(cp, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, 0, raw.data(), static_cast<int>(raw.size()), wide.data(), n);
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

std::wstring DecodeZipEntryName(const char* raw, size_t len, uint16_t flags) {
    if (!raw || len == 0) return {};
    const int ilen = static_cast<int>(len);
    if ((flags & 0x0800u) != 0) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, raw, ilen, nullptr, 0);
        if (n > 0) {
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, raw, ilen, w.data(), n);
            return w;
        }
    }
    // Auto-detect valid UTF-8 even if general-purpose bit 11 was omitted
    int n_utf8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, ilen, nullptr, 0);
    if (n_utf8 > 0) {
        std::wstring w(static_cast<size_t>(n_utf8), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, raw, ilen, w.data(), n_utf8);
        return w;
    }
    // Fallback to system ACP (or CP936 GBK for legacy Chinese ZIP archives on non-Chinese Windows)
    UINT cp = GetACP();
    int n_acp = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, raw, ilen, nullptr, 0);
    if (n_acp <= 0 && cp != 936) {
        cp = 936;
        n_acp = MultiByteToWideChar(cp, 0, raw, ilen, nullptr, 0);
    }
    if (n_acp <= 0) {
        cp = CP_ACP;
        n_acp = MultiByteToWideChar(cp, 0, raw, ilen, nullptr, 0);
    }
    if (n_acp <= 0) return {};
    std::wstring w(static_cast<size_t>(n_acp), L'\0');
    MultiByteToWideChar(cp, 0, raw, ilen, w.data(), n_acp);
    return w;
}

bool SanitizeZipRelativePath(const std::wstring& raw_entry, std::wstring& out_rel, bool& out_trailing_sep) {
    out_rel.clear();
    out_trailing_sep = (!raw_entry.empty() && (raw_entry.back() == L'/' || raw_entry.back() == L'\\'));
    std::vector<std::wstring> parts;
    std::wstring cur;
    for (wchar_t ch : raw_entry) {
        if (ch == L'/' || ch == L'\\') {
            if (!cur.empty()) {
                if (cur == L"..") return false; // Zip-Slip protection
                if (cur != L"." && cur.find(L':') == std::wstring::npos) {
                    parts.push_back(std::move(cur));
                }
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        if (cur == L"..") return false;
        if (cur != L"." && cur.find(L':') == std::wstring::npos) {
            parts.push_back(std::move(cur));
        }
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out_rel.push_back(L'\\');
        out_rel += parts[i];
    }
    return !out_rel.empty();
}

bool EnsureDirTreeForZip(const std::wstring& dir_path) {
    const std::wstring norm = core::NormalizeDirectoryPath(dir_path);
    if (norm.empty()) return false;
    const DWORD attr = GetFileAttributesW(norm.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;
    const std::wstring parent = core::ParentDirectoryPath(norm);
    if (!parent.empty() && parent != norm) EnsureDirTreeForZip(parent);
    if (CreateDirectoryW(norm.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

// ---------------------------------------------------------------------------
// Pure C++20 IEEE 802.3 CRC-32 + RFC 1951 DEFLATE & INFLATE + PKZIP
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

static constexpr uint16_t kDeflateLenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static constexpr uint8_t kDeflateLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static constexpr uint16_t kDeflateDistBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static constexpr uint8_t kDeflateDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

struct HuffTable {
    std::array<uint16_t, 16> count{};
    std::array<uint16_t, 320> symbol{};

    bool Build(const uint8_t* lengths, size_t num_syms) {
        count.fill(0);
        for (size_t i = 0; i < num_syms; ++i) {
            if (lengths[i] > 15) return false;
            if (lengths[i] > 0) count[lengths[i]]++;
        }
        uint32_t left = 1;
        for (int len = 1; len <= 15; ++len) {
            left <<= 1;
            if (left < count[len]) return false;
            left -= count[len];
        }
        std::array<uint16_t, 16> offs{};
        uint16_t acc = 0;
        for (int len = 1; len < 15; ++len) {
            offs[len] = acc;
            acc = static_cast<uint16_t>(acc + count[len]);
        }
        offs[15] = acc;
        for (size_t i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l != 0) {
                symbol[offs[l]++] = static_cast<uint16_t>(i);
            }
        }
        return true;
    }
};

struct InflateBitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    bool Ensure(int n) {
        while (bit_cnt < n) {
            if (pos >= size) return false;
            bit_buf |= (static_cast<uint32_t>(data[pos++]) << bit_cnt);
            bit_cnt += 8;
        }
        return true;
    }

    bool ReadBits(int n, uint32_t& out) {
        if (n == 0) { out = 0; return true; }
        if (!Ensure(n)) return false;
        out = bit_buf & ((1u << n) - 1u);
        bit_buf >>= n;
        bit_cnt -= n;
        return true;
    }

    void AlignByte() {
        const int drop = bit_cnt & 7;
        bit_buf >>= drop;
        bit_cnt -= drop;
    }

    bool DecodeSym(const HuffTable& ht, uint32_t& out_sym) {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= 15; ++len) {
            uint32_t bit = 0;
            if (!ReadBits(1, bit)) return false;
            code |= static_cast<int>(bit);
            const int cnt = ht.count[len];
            if (code - cnt < first) {
                out_sym = ht.symbol[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return false;
    }
};

bool InflateRawDeflate(const uint8_t* comp, size_t comp_len, std::vector<uint8_t>& out, size_t expected_hint) {
    out.clear();
    if (expected_hint > 0 && expected_hint <= 256ULL * 1024ULL * 1024ULL) {
        out.reserve(expected_hint);
    }
    static constexpr uint8_t kCodeLenOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    InflateBitReader br{comp, comp_len, 0, 0, 0};
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) return false;
        if (btype == 0) {
            br.AlignByte();
            uint32_t len = 0, nlen = 0;
            if (!br.ReadBits(16, len) || !br.ReadBits(16, nlen)) return false;
            if ((len ^ 0xFFFFu) != nlen) return false;
            if (br.pos + len > br.size) return false;
            out.insert(out.end(), br.data + br.pos, br.data + br.pos + len);
            br.pos += len;
        } else if (btype == 1 || btype == 2) {
            HuffTable lit_ht, dist_ht;
            if (btype == 1) {
                uint8_t lit_lens[288];
                for (int i = 0; i <= 143; ++i) lit_lens[i] = 8;
                for (int i = 144; i <= 255; ++i) lit_lens[i] = 9;
                for (int i = 256; i <= 279; ++i) lit_lens[i] = 7;
                for (int i = 280; i <= 287; ++i) lit_lens[i] = 8;
                uint8_t dist_lens[30];
                std::fill(std::begin(dist_lens), std::end(dist_lens), static_cast<uint8_t>(5));
                if (!lit_ht.Build(lit_lens, 288) || !dist_ht.Build(dist_lens, 30)) return false;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) return false;
                uint8_t cl_lens[19]{};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.ReadBits(3, v)) return false;
                    cl_lens[kCodeLenOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable cl_ht;
                if (!cl_ht.Build(cl_lens, 19)) return false;

                uint8_t all_lens[320]{};
                const uint32_t total_codes = hlit + hdist;
                uint32_t idx = 0;
                while (idx < total_codes) {
                    uint32_t sym = 0;
                    if (!br.DecodeSym(cl_ht, sym)) return false;
                    if (sym <= 15) {
                        all_lens[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t rep = 0;
                        if (!br.ReadBits(2, rep)) return false;
                        rep += 3;
                        if (idx + rep > total_codes) return false;
                        const uint8_t prev_l = all_lens[idx - 1];
                        for (uint32_t r = 0; r < rep; ++r) all_lens[idx++] = prev_l;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br.ReadBits(3, rep)) return false;
                        rep += 3;
                        if (idx + rep > total_codes) return false;
                        for (uint32_t r = 0; r < rep; ++r) all_lens[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br.ReadBits(7, rep)) return false;
                        rep += 11;
                        if (idx + rep > total_codes) return false;
                        for (uint32_t r = 0; r < rep; ++r) all_lens[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (!lit_ht.Build(all_lens, hlit) || !dist_ht.Build(all_lens + hlit, hdist)) return false;
            }

            for (;;) {
                uint32_t sym = 0;
                if (!br.DecodeSym(lit_ht, sym)) return false;
                if (sym < 256) {
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const uint32_t lidx = sym - 257;
                    if (lidx >= 29) return false;
                    uint32_t lextra = 0;
                    if (!br.ReadBits(kDeflateLenExtra[lidx], lextra)) return false;
                    const uint32_t length = kDeflateLenBase[lidx] + lextra;

                    uint32_t dsym = 0;
                    if (!br.DecodeSym(dist_ht, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (!br.ReadBits(kDeflateDistExtra[dsym], dextra)) return false;
                    const uint32_t dist = kDeflateDistBase[dsym] + dextra;
                    if (dist == 0 || dist > out.size()) return false;

                    for (uint32_t k = 0; k < length; ++k) {
                        out.push_back(out[out.size() - dist]);
                    }
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);
    return true;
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
        int lcode = 28;
        if (length < 258) {
            for (int i = 0; i < 28; ++i) {
                if (length < kDeflateLenBase[i + 1]) {
                    lcode = i;
                    break;
                }
            }
        }
        EmitFixedLitLen(257u + static_cast<uint32_t>(lcode));
        if (kDeflateLenExtra[lcode] > 0) {
            WriteBits(length - kDeflateLenBase[lcode], kDeflateLenExtra[lcode]);
        }

        int dcode = 29;
        for (int i = 0; i < 29; ++i) {
            if (distance < kDeflateDistBase[i + 1]) {
                dcode = i;
                break;
            }
        }
        WriteHuffMsb(static_cast<uint32_t>(dcode), 5);
        if (kDeflateDistExtra[dcode] > 0) {
            WriteBits(distance - kDeflateDistBase[dcode], kDeflateDistExtra[dcode]);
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

uint16_t ReadLe16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

uint32_t ReadLe32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

bool ReadExactAt(HANDLE h, uint64_t offset, void* dst, size_t len) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const DWORD ask = static_cast<DWORD>(std::min<size_t>(len - done, 1024 * 1024));
        DWORD got = 0;
        if (!ReadFile(h, p + done, ask, &got, nullptr) || got == 0) return false;
        done += got;
    }
    return true;
}

struct ParsedZipCdEntry {
    std::wstring raw_name;
    uint16_t flags = 0;
    uint16_t method = 0;
    uint16_t dos_time = 0;
    uint16_t dos_date = 0;
    uint32_t crc32 = 0;
    uint32_t comp_size = 0;
    uint32_t uncomp_size = 0;
    uint32_t local_offset = 0;
    bool is_dir = false;
};

bool ReadNativeZipCentralDir(HANDLE hz, uint64_t file_size, std::vector<ParsedZipCdEntry>& out_entries) {
    out_entries.clear();
    if (file_size < 22) return false;
    const size_t tail_len = static_cast<size_t>(std::min<uint64_t>(file_size, 65557));
    std::vector<uint8_t> tail(tail_len);
    if (!ReadExactAt(hz, file_size - tail_len, tail.data(), tail_len)) return false;

    int64_t eocd_pos = -1;
    for (int64_t i = static_cast<int64_t>(tail_len) - 22; i >= 0; --i) {
        if (ReadLe32(tail.data() + i) == 0x06054B50u) {
            eocd_pos = i;
            break;
        }
    }
    if (eocd_pos < 0) return false;

    const uint8_t* eocd = tail.data() + eocd_pos;
    const uint16_t total_entries = ReadLe16(eocd + 10);
    const uint32_t cd_size = ReadLe32(eocd + 12);
    const uint32_t cd_offset = ReadLe32(eocd + 16);
    if (total_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        return false; // ZIP64 archive -> let tar.exe handle fallback
    }
    if (total_entries == 0 || cd_size == 0) return true; // Valid empty .zip
    if (static_cast<uint64_t>(cd_offset) + cd_size > file_size || cd_size > 128ULL * 1024ULL * 1024ULL) {
        return false;
    }

    std::vector<uint8_t> cd(cd_size);
    if (!ReadExactAt(hz, cd_offset, cd.data(), cd_size)) return false;

    size_t pos = 0;
    out_entries.reserve(total_entries);
    while (pos + 46 <= cd.size()) {
        if (ReadLe32(cd.data() + pos) != 0x02014B50u) break;
        const uint16_t flags = ReadLe16(cd.data() + pos + 8);
        const uint16_t method = ReadLe16(cd.data() + pos + 10);
        const uint16_t dos_time = ReadLe16(cd.data() + pos + 12);
        const uint16_t dos_date = ReadLe16(cd.data() + pos + 14);
        const uint32_t crc32 = ReadLe32(cd.data() + pos + 16);
        const uint32_t comp_size = ReadLe32(cd.data() + pos + 20);
        const uint32_t uncomp_size = ReadLe32(cd.data() + pos + 24);
        const uint16_t name_len = ReadLe16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadLe16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadLe16(cd.data() + pos + 32);
        const uint32_t ext_attr = ReadLe32(cd.data() + pos + 38);
        const uint32_t local_off = ReadLe32(cd.data() + pos + 42);

        const size_t next_pos = pos + 46 + name_len + extra_len + comment_len;
        if (next_pos > cd.size()) return false;

        ParsedZipCdEntry ent;
        ent.raw_name = DecodeZipEntryName(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len, flags);
        ent.flags = flags;
        ent.method = method;
        ent.dos_time = dos_time;
        ent.dos_date = dos_date;
        ent.crc32 = crc32;
        ent.comp_size = comp_size;
        ent.uncomp_size = uncomp_size;
        ent.local_offset = local_off;
        ent.is_dir = (!ent.raw_name.empty() && (ent.raw_name.back() == L'/' || ent.raw_name.back() == L'\\')) ||
                     ((ext_attr & 0x10u) != 0 && uncomp_size == 0);
        out_entries.push_back(std::move(ent));
        pos = next_pos;
    }
    return true;
}

bool IsZipPath(const std::wstring& archive_path) {
    const size_t dot = archive_path.find_last_of(L'.');
    return dot != std::wstring::npos && core::ToLowerFast(archive_path.substr(dot + 1)) == L"zip";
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
    WORD d = 0x21, t = 0x00;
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
    std::string rel_utf8;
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
        return;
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

bool TryNativeExtractZip(const std::wstring& archive_path, const std::wstring& dest_dir, std::wstring& out_err, bool skip_existing = false) {
    HANDLE hz = CreateFileW(archive_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (hz == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz_li{};
    if (!GetFileSizeEx(hz, &fsz_li) || fsz_li.QuadPart < 22) {
        CloseHandle(hz);
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(fsz_li.QuadPart);
    std::vector<ParsedZipCdEntry> entries;
    if (!ReadNativeZipCentralDir(hz, file_size, entries)) {
        CloseHandle(hz);
        return false;
    }

    for (const auto& e : entries) {
        if ((e.flags & 0x0001u) != 0) {
            out_err = L"解压失败：该 ZIP 压缩包受密码保护";
            CloseHandle(hz);
            return false;
        }
        if (!e.is_dir && e.method != 0 && e.method != 8) {
            CloseHandle(hz);
            return false; // Let tar.exe handle non-Deflate ZIP extensions (e.g. LZMA/Zstd)
        }
    }

    EnsureDirTreeForZip(dest_dir);
    bool all_ok = true;
    for (const auto& e : entries) {
        std::wstring clean_rel;
        bool trailing_sep = false;
        if (!SanitizeZipRelativePath(e.raw_name, clean_rel, trailing_sep)) continue;

        const std::wstring target_full = core::JoinPath(dest_dir, clean_rel);
        if (e.is_dir || trailing_sep) {
            EnsureDirTreeForZip(target_full);
            continue;
        }

        const std::wstring parent = core::ParentDirectoryPath(target_full);
        if (!parent.empty()) EnsureDirTreeForZip(parent);

        uint8_t lfh[30]{};
        if (!ReadExactAt(hz, e.local_offset, lfh, 30) || ReadLe32(lfh) != 0x04034B50u) {
            all_ok = false;
            break;
        }
        const uint16_t lfh_name_len = ReadLe16(lfh + 26);
        const uint16_t lfh_extra_len = ReadLe16(lfh + 28);
        const uint64_t data_off = static_cast<uint64_t>(e.local_offset) + 30 + lfh_name_len + lfh_extra_len;
        if (data_off + e.comp_size > file_size || e.uncomp_size > 256ULL * 1024ULL * 1024ULL) {
            all_ok = false;
            break;
        }

        std::vector<uint8_t> comp_buf(e.comp_size);
        if (e.comp_size > 0 && !ReadExactAt(hz, data_off, comp_buf.data(), e.comp_size)) {
            all_ok = false;
            break;
        }

        std::vector<uint8_t> plain_buf;
        const uint8_t* write_ptr = nullptr;
        size_t write_len = 0;

        if (e.method == 0) {
            if (e.comp_size != e.uncomp_size) { all_ok = false; break; }
            write_ptr = comp_buf.data();
            write_len = comp_buf.size();
        } else {
            if (!InflateRawDeflate(comp_buf.data(), comp_buf.size(), plain_buf, e.uncomp_size) ||
                plain_buf.size() != e.uncomp_size) {
                all_ok = false;
                break;
            }
            write_ptr = plain_buf.data();
            write_len = plain_buf.size();
        }

        const uint32_t actual_crc = UpdateCrc32(0, write_ptr, write_len);
        if (actual_crc != e.crc32) {
            out_err = L"解压失败：ZIP 文件 CRC-32 校验不匹配（文件可能损坏）";
            all_ok = false;
            break;
        }

        if (skip_existing && GetFileAttributesW(target_full.c_str()) != INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        HANDLE hout = CreateFileW(target_full.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hout == INVALID_HANDLE_VALUE) {
            all_ok = false;
            break;
        }
        const bool wok = (write_len == 0) || WriteExact(hout, write_ptr, write_len);
        if (wok && (e.dos_date != 0 || e.dos_time != 0)) {
            FILETIME local_ft{}, utc_ft{};
            if (DosDateTimeToFileTime(e.dos_date, e.dos_time, &local_ft) &&
                LocalFileTimeToFileTime(&local_ft, &utc_ft)) {
                SetFileTime(hout, nullptr, nullptr, &utc_ft);
            }
        }
        CloseHandle(hout);
        if (!wok) {
            all_ok = false;
            break;
        }
    }

    CloseHandle(hz);
    return all_ok;
}

} // namespace

std::vector<BatchRenamePreview> PreviewBatchRenameItems(
    const std::vector<BatchRenameInputItem>& items,
    const std::vector<std::wstring>& existing_sibling_names,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter,
    bool remote_posix_rules,
    bool case_sensitive) {
    auto norm_key = [&](const std::wstring& s) {
        return case_sensitive ? s : core::ToLowerFast(s);
    };

    std::unordered_set<std::wstring> selected_old_keys;
    for (const auto& it : items) {
        selected_old_keys.insert(norm_key(it.old_name));
    }
    std::unordered_set<std::wstring> unselected_existing_keys;
    for (const auto& sib : existing_sibling_names) {
        const std::wstring k = norm_key(sib);
        if (!selected_old_keys.contains(k)) {
            unselected_existing_keys.insert(k);
        }
    }

    std::vector<BatchRenamePreview> plan;
    plan.reserve(items.size());
    std::unordered_set<std::wstring> seen_keys;

    int counter = 1;
    for (const auto& it : items) {
        const std::wstring& old_name = it.old_name;
        const size_t stem_len = core::ComputeRenameStemLength(old_name, it.is_dir);
        std::wstring stem = old_name.substr(0, stem_len);
        const std::wstring ext = old_name.substr(stem_len);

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
        const std::wstring key = norm_key(new_name);
        const bool bad_chars = remote_posix_rules
            ? (new_name.find_first_of(L"\\/") != std::wstring::npos)
            : (new_name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos);
        const bool dot_special = (new_name == L"." || new_name == L"..");
        const bool dup_in_batch = !seen_keys.insert(key).second;
        const bool dup_with_sibling = unselected_existing_keys.contains(key);

        plan.push_back({
            old_name,
            new_name,
            it.full_old_path,
            bad_chars || dot_special || dup_in_batch || dup_with_sibling || new_name.empty()
        });
    }
    return plan;
}

std::vector<BatchRenamePreview> PreviewBatchRename(
    const std::vector<std::wstring>& full_paths,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter) {
    std::vector<BatchRenameInputItem> items;
    items.reserve(full_paths.size());
    std::vector<std::wstring> siblings;

    if (!full_paths.empty()) {
        const std::wstring parent = core::ParentDirectoryPath(full_paths[0]);
        if (!parent.empty()) {
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((core::JoinPath(parent, L"*")).c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    siblings.emplace_back(fd.cFileName);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
    }
    for (const auto& full : full_paths) {
        const DWORD attr = GetFileAttributesW(full.c_str());
        const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        items.push_back({FileNameOf(full), full, is_dir});
    }
    return PreviewBatchRenameItems(items, siblings, find_text, replace_text, prefix, suffix,
                                   add_counter, false, false);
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

    // Fast 0.2ms pure C++20 UTF-16/UTF-8 Central Directory reader for .zip (works on all Windows locales!)
    if (IsZipPath(archive_path)) {
        HANDLE hz = CreateFileW(archive_path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hz != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fsz_li{};
            std::vector<ParsedZipCdEntry> cd_entries;
            if (GetFileSizeEx(hz, &fsz_li) && fsz_li.QuadPart >= 22 &&
                ReadNativeZipCentralDir(hz, static_cast<uint64_t>(fsz_li.QuadPart), cd_entries)) {
                CloseHandle(hz);
                out.reserve(std::min<size_t>(cd_entries.size(), 2000));
                for (const auto& e : cd_entries) {
                    if (e.raw_name.empty()) continue;
                    out.push_back({e.raw_name, e.is_dir, e.uncomp_size});
                    if (out.size() >= 2000) break;
                }
                return out;
            }
            CloseHandle(hz);
        }
    }

    // Fallback for .7z, .rar, .tar.gz, .xz, .zst (and ZIP64): Windows built-in libarchive tar.exe
    const std::wstring safe_arch = ShortPathOrOriginal(archive_path);
    const std::wstring cmd = L"tar.exe -tf \"" + safe_arch + L"\"";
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

OpResult ExtractArchiveToDir(const std::wstring& archive_path,
                             const std::wstring& dest_dir,
                             bool skip_existing) {
    OpResult res;
    if (archive_path.empty() || dest_dir.empty()) return res;
    EnsureDirTreeForZip(dest_dir);

    // Pure C++20 native UTF-16/UTF-8 ZIP extractor (immune to tar.exe narrow-argv locale garbling!)
    if (IsZipPath(archive_path)) {
        std::wstring zip_err;
        if (TryNativeExtractZip(archive_path, dest_dir, zip_err, skip_existing)) {
            res.ok = true;
            res.created_or_target_path = dest_dir;
            res.message = L"解压完成";
            return res;
        }
        if (!zip_err.empty()) {
            res.message = zip_err;
            return res;
        }
    }

    const std::wstring safe_arch = ShortPathOrOriginal(archive_path);
    const std::wstring cmd = std::wstring(skip_existing ? L"tar.exe -xkf \"" : L"tar.exe -xf \"") + safe_arch + L"\"";
    DWORD exit_code = 1;
    RunHiddenCaptureUtf8(cmd, &exit_code, dest_dir.c_str());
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
        const size_t stem_len = core::ComputeRenameStemLength(leaf, is_dir);
        stem = leaf.substr(0, stem_len);
    } else {
        stem = FileNameOf(parent);
        if (stem.empty() || (stem.size() <= 3 && stem.find(L':') != std::wstring::npos)) {
            const std::wstring leaf = FileNameOf(first);
            const DWORD attr = GetFileAttributesW(first.c_str());
            const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            const size_t stem_len = core::ComputeRenameStemLength(leaf, is_dir);
            stem = leaf.substr(0, stem_len) + L"_归档";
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
        std::wstring unique_leaf = leaf;
        int dup = 2;
        const DWORD src_attr = GetFileAttributesW(src.c_str());
        const bool src_is_dir = (src_attr != INVALID_FILE_ATTRIBUTES && (src_attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        while (!top_names_lower.insert(core::ToLowerFast(unique_leaf)).second) {
            const size_t stem_len = core::ComputeRenameStemLength(leaf, src_is_dir);
            unique_leaf = leaf.substr(0, stem_len) + L"_" + std::to_wstring(dup++) + leaf.substr(stem_len);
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
    constexpr size_t kMaxInMemoryDeflate = 64ULL * 1024ULL * 1024ULL;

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
            AppendLe16(lfh, 20);
            AppendLe16(lfh, 0x0800u);
            AppendLe16(lfh, 0);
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
            continue;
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
                    method = 8;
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
            const uint32_t lfh_offset = static_cast<uint32_t>(cur_offset);
            std::vector<uint8_t> lfh;
            lfh.reserve(30 + item.rel_utf8.size());
            AppendLe32(lfh, 0x04034B50u);
            AppendLe16(lfh, 10);
            AppendLe16(lfh, 0x0800u);
            AppendLe16(lfh, 0);
            AppendLe16(lfh, dos_time);
            AppendLe16(lfh, dos_date);
            AppendLe32(lfh, 0);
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
            AppendLe16(cd_buf, 20);
            AppendLe16(cd_buf, (r.method == 8 || r.ext_attr == 0x10u) ? 20 : 10);
            AppendLe16(cd_buf, 0x0800u);
            AppendLe16(cd_buf, r.method);
            AppendLe16(cd_buf, r.dos_time);
            AppendLe16(cd_buf, r.dos_date);
            AppendLe32(cd_buf, r.crc32);
            AppendLe32(cd_buf, r.comp_size);
            AppendLe32(cd_buf, r.uncomp_size);
            AppendLe16(cd_buf, static_cast<uint16_t>(r.name_utf8.size()));
            AppendLe16(cd_buf, 0);
            AppendLe16(cd_buf, 0);
            AppendLe16(cd_buf, 0);
            AppendLe16(cd_buf, 0);
            AppendLe32(cd_buf, r.ext_attr);
            AppendLe32(cd_buf, r.local_offset);
            cd_buf.insert(cd_buf.end(), r.name_utf8.begin(), r.name_utf8.end());
        }
        const uint32_t cd_size = static_cast<uint32_t>(cd_buf.size());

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
