#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/ThreadPool.h"

#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string ExtractJsonStringField(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\"";
    const size_t k = json.find(pat);
    if (k == std::string::npos) return {};
    const size_t colon = json.find(':', k + pat.size());
    if (colon == std::string::npos) return {};
    const size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return {};
    std::string val;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) {
            val.push_back(json[++i]);
        } else if (json[i] == '"') {
            break;
        } else {
            val.push_back(json[i]);
        }
    }
    return val;
}

std::string ExtractJsonIdRaw(const std::string& json) {
    const size_t k = json.find("\"id\"");
    if (k == std::string::npos) return "null";
    size_t p = json.find(':', k + 4);
    if (p == std::string::npos) return "null";
    ++p;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) ++p;
    if (p >= json.size()) return "null";
    if (json[p] == '"') {
        const size_t end = json.find('"', p + 1);
        return (end != std::string::npos) ? json.substr(p, end - p + 1) : "null";
    }
    size_t end = p;
    while (end < json.size() && json[end] != ',' && json[end] != '}' && json[end] != ' ') ++end;
    return json.substr(p, end - p);
}

int RunMcpLoop(const std::wstring& index_path) {
    blink::core::ThreadPool pool;
    blink::core::BlkIndex idx;
    idx.Open(index_path);

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const std::string method = ExtractJsonStringField(line, "method");
        const std::string id_raw = ExtractJsonIdRaw(line);

        if (method == "initialize") {
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id_raw
                      << ",\"result\":{\"protocolVersion\":\"2024-11-05\","
                      << "\"capabilities\":{\"tools\":{}},"
                      << "\"serverInfo\":{\"name\":\"blinkctl\",\"version\":\"2.0.0\"}}}\n"
                      << std::flush;
        } else if (method == "tools/list") {
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id_raw
                      << ",\"result\":{\"tools\":["
                      << "{\"name\":\"blink_status\",\"description\":\"Read-only BLK6 index status\","
                      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                      << "{\"name\":\"blink_find\",\"description\":\"Sub-millisecond file/folder search (supports Pinyin and ext:)\","
                      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"root\":{\"type\":\"string\"}},\"required\":[\"query\"]}},"
                      << "{\"name\":\"blink_tree_size\",\"description\":\"Instant pre-rolled subfolder sizes\","
                      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"}},\"required\":[\"root\"]}}"
                      << "]}}\n" << std::flush;
        } else if (method == "tools/call") {
            if (!idx.IsOpen()) idx.Open(index_path);
            const std::string tool = ExtractJsonStringField(line, "name");
            std::ostringstream text;
            if (tool == "blink_status") {
                text << "open=" << (idx.IsOpen() ? "true" : "false")
                     << " nodes=" << idx.NodeCount()
                     << " volumes=" << idx.VolumeCount()
                     << " open_ms=" << idx.LastOpenMs();
            } else if (tool == "blink_find") {
                blink::core::BlkSearchQuery q;
                q.text = Utf8ToWide(ExtractJsonStringField(line, "query"));
                q.root_filter = Utf8ToWide(ExtractJsonStringField(line, "root"));
                q.max_results = 100;
                const auto res = idx.Search(q, &pool);
                text << "matches=" << res.total_matches << " elapsed_ms=" << res.elapsed_ms << "\n";
                for (const auto& h : res.hits) {
                    text << WideToUtf8(h.full_path) << "\n";
                }
            } else if (tool == "blink_tree_size") {
                const auto root = Utf8ToWide(ExtractJsonStringField(line, "root"));
                const auto rows = idx.TreeSizes(root, 30);
                for (const auto& r : rows) {
                    text << r.size_bytes << "\t" << WideToUtf8(r.full_path) << "\n";
                }
            }
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id_raw
                      << ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\""
                      << JsonEscape(text.str()) << "\"}]}}\n" << std::flush;
        }
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    // Fast, disk-free SSH_ASKPASS responder for Blink's SFTP password authentication
    wchar_t ask_mode[8]{};
    if (GetEnvironmentVariableW(L"BLINK_SSH_ASKPASS_MODE", ask_mode, static_cast<DWORD>(std::size(ask_mode))) > 0 &&
        wcscmp(ask_mode, L"1") == 0) {
        wchar_t pw[1024]{};
        const DWORD n = GetEnvironmentVariableW(L"BLINK_SSH_PASS", pw, static_cast<DWORD>(std::size(pw)));
        if (n > 0 && n < std::size(pw)) {
            std::cout << WideToUtf8(std::wstring(pw, n)) << "\n";
            std::cout.flush();
            SecureZeroMemory(pw, sizeof(pw));
            return 0;
        }
        return 1;
    }

    if (argc < 2) {
        std::cout << "blinkctl v2 - Sub-millisecond Read-Only File Index CLI & MCP Bridge\n"
                  << "Commands:\n"
                  << "  blinkctl status [--index <file>] [--json]\n"
                  << "  blinkctl build [--root <dir> ...] [--out <file>]\n"
                  << "  blinkctl find <query> [--root <dir>] [--limit N] [--dirs] [--files] [--index <file>] [--json]\n"
                  << "  blinkctl tree-size <dir> [--top N] [--index <file>] [--json]\n"
                  << "  blinkctl stat <path> [--json]\n"
                  << "  blinkctl mcp [--index <file>]\n";
        return 0;
    }

    const std::wstring cmd = argv[1];
    std::wstring index_path = blink::core::ResolveBestIndexPath();
    std::wstring root_filter;
    std::vector<std::wstring> build_roots;
    bool json_out = false;
    bool dirs_only = false;
    bool files_only = false;
    uint32_t limit = 100;
    std::vector<std::wstring> pos;

    for (int i = 2; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--json") json_out = true;
        else if (a == L"--dirs") dirs_only = true;
        else if (a == L"--files") files_only = true;
        else if ((a == L"--index" || a == L"--out") && i + 1 < argc) index_path = argv[++i];
        else if (a == L"--root" && i + 1 < argc) {
            root_filter = argv[++i];
            build_roots.push_back(root_filter);
        } else if ((a == L"--limit" || a == L"--top") && i + 1 < argc) {
            limit = static_cast<uint32_t>(std::max(1, _wtoi(argv[++i])));
        } else {
            pos.push_back(a);
        }
    }

    if (cmd == L"mcp") {
        return RunMcpLoop(index_path);
    }

    if (cmd == L"build") {
        if (build_roots.empty()) {
            for (const auto& d : blink::core::EnumerateDrives()) {
                if (d.drive_type == DRIVE_FIXED) build_roots.push_back(d.root);
            }
        }
        blink::core::ThreadPool pool;
        const auto st = blink::core::BuildBlkIndex(build_roots, index_path, &pool, true);
        if (!st.error.empty()) {
            std::cerr << "error: " << WideToUtf8(st.error) << "\n";
            return 1;
        }
        std::cout << "{\"nodes\":" << st.node_count
                  << ",\"volumes\":" << st.volume_count
                  << ",\"used_mft\":" << (st.used_mft ? "true" : "false")
                  << ",\"scan_ms\":" << st.scan_ms
                  << ",\"write_ms\":" << st.write_ms
                  << ",\"file_bytes\":" << st.index_file_bytes
                  << ",\"output\":\"" << JsonEscape(WideToUtf8(st.output_path)) << "\"}\n";
        return 0;
    }

    if (cmd == L"stat") {
        if (pos.empty()) return 1;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(pos[0].c_str(), GetFileExInfoStandard, &fad)) {
            std::cerr << "{\"exists\":false}\n";
            return 1;
        }
        const uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::cout << "{\"exists\":true,\"is_dir\":" << (is_dir ? "true" : "false")
                  << ",\"size_bytes\":" << sz
                  << ",\"path\":\"" << JsonEscape(WideToUtf8(pos[0])) << "\"}\n";
        return 0;
    }

    blink::core::BlkIndex idx;
    if (!idx.Open(index_path)) {
        std::cerr << "Index not found or unreadable: " << WideToUtf8(index_path) << "\n";
        return 2;
    }

    if (cmd == L"status") {
        std::cout << "{\"open\":true,\"nodes\":" << idx.NodeCount()
                  << ",\"volumes\":" << idx.VolumeCount()
                  << ",\"mmap_open_ms\":" << idx.LastOpenMs()
                  << ",\"last_usn\":" << idx.Header().last_usn
                  << ",\"index_path\":\"" << JsonEscape(WideToUtf8(idx.FilePath())) << "\"}\n";
        return 0;
    }

    if (cmd == L"find") {
        std::wstring qtext;
        for (size_t i = 0; i < pos.size(); ++i) {
            if (i > 0) qtext.push_back(L' ');
            qtext += pos[i];
        }
        blink::core::ThreadPool pool;
        blink::core::BlkSearchQuery q{qtext, root_filter, dirs_only, files_only, limit};
        const auto res = idx.Search(q, &pool);

        if (json_out) {
            std::cout << "{\"total_matches\":" << res.total_matches
                      << ",\"elapsed_ms\":" << res.elapsed_ms
                      << ",\"mmap_open_ms\":" << idx.LastOpenMs()
                      << ",\"hits\":[";
            for (size_t i = 0; i < res.hits.size(); ++i) {
                const auto& h = res.hits[i];
                if (i > 0) std::cout << ",";
                std::cout << "{\"path\":\"" << JsonEscape(WideToUtf8(h.full_path))
                          << "\",\"is_dir\":" << ((h.flags & blink::core::kBlkFlagDir) ? "true" : "false")
                          << ",\"size_bytes\":" << h.size_bytes << "}";
            }
            std::cout << "]}\n";
        } else {
            std::cout << "# " << res.total_matches << " matches in " << res.elapsed_ms
                      << " ms (mmap open " << idx.LastOpenMs() << " ms)\n";
            for (const auto& h : res.hits) {
                std::cout << WideToUtf8(h.full_path) << "\n";
            }
        }
        return 0;
    }

    if (cmd == L"tree-size") {
        if (pos.empty()) return 1;
        const auto rows = idx.TreeSizes(pos[0], limit);
        if (json_out) {
            std::cout << "[";
            for (size_t i = 0; i < rows.size(); ++i) {
                if (i > 0) std::cout << ",";
                std::cout << "{\"path\":\"" << JsonEscape(WideToUtf8(rows[i].full_path))
                          << "\",\"is_dir\":" << (rows[i].is_dir ? "true" : "false")
                          << ",\"size_bytes\":" << rows[i].size_bytes << "}";
            }
            std::cout << "]\n";
        } else {
            for (const auto& r : rows) {
                std::cout << WideToUtf8(blink::core::FormatFileSize(r.size_bytes))
                          << "\t" << WideToUtf8(r.full_path) << "\n";
            }
        }
        return 0;
    }

    return 1;
}
