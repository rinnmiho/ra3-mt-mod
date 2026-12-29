#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "winhttp.lib")

#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif

namespace {

constexpr UINT kResCoronaMtDll = 101u;
constexpr UINT kResWinmmDll    = 102u;
constexpr UINT kResCoronaMtIni = 103u;

constexpr const wchar_t* kBuiltinVersion = L"v1.0.6";
constexpr const wchar_t* kRepoOwner      = L"rinnmiho";
constexpr const wchar_t* kRepoName       = L"ra3-mt-mod";
constexpr const wchar_t* kReleasesUrl    = L"https://github.com/rinnmiho/ra3-mt-mod/releases";
constexpr const wchar_t* kUserAgent      = L"CoronaMT-Installer/1.0.6";

bool g_silent_test = false;

void show_msg(const std::wstring& text, const std::wstring& title, UINT icon, HWND owner = nullptr) noexcept {
    if (g_silent_test) {
        std::fwprintf(stdout, L"[%ls] %ls\n", title.c_str(), text.c_str());
        std::fflush(stdout);
    } else {
        MessageBoxW(owner, text.c_str(), title.c_str(), MB_OK | icon | (owner ? 0 : MB_TOPMOST));
    }
}

bool file_exists(const std::wstring& path) noexcept {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool dir_exists(const std::wstring& path) noexcept {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

bool dir_has_ra3_game_binary(const std::wstring& dir) noexcept {
    if (file_exists(dir + L"\\ra3_1.12.game")) return true;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\ra3_1.12*.game").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        bool found = false;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                found = true;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return found;
    }
    return false;
}

uint64_t get_file_size_u64(const std::wstring& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring trim_ws(std::wstring s) {
    auto is_sp = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!s.empty() && is_sp(s.front())) s.erase(s.begin());
    while (!s.empty() && is_sp(s.back())) s.pop_back();
    return s;
}

std::wstring trim_trailing_slashes(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    return p;
}

std::wstring resolve_ra3_data_dir(const std::wstring& picked) {
    if (picked.empty()) return {};
    const std::wstring clean = trim_trailing_slashes(picked);
    if (dir_has_ra3_game_binary(clean)) {
        return clean;
    }
    const std::wstring sub_data = clean + L"\\Data";
    if (dir_has_ra3_game_binary(sub_data)) {
        return sub_data;
    }
    return {};
}

bool is_ra3_running() noexcept {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            const std::wstring exe = pe.szExeFile;
            if (_wcsnicmp(exe.c_str(), L"ra3_1.12", 8) == 0 && exe.size() >= 13 &&
                _wcsicmp(exe.c_str() + exe.size() - 5, L".game") == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

std::wstring get_registry_ra3_dir() {
    const wchar_t* keys[] = {
        L"SOFTWARE\\WOW6432Node\\Electronic Arts\\Electronic Arts\\Red Alert 3",
        L"SOFTWARE\\Electronic Arts\\Electronic Arts\\Red Alert 3",
    };
    for (const wchar_t* sub : keys) {
        HKEY hkey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &hkey) == ERROR_SUCCESS) {
            wchar_t buf[MAX_PATH]{};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            const LONG rc = RegQueryValueExW(hkey, L"Install Dir", nullptr, &type,
                                             reinterpret_cast<LPBYTE>(buf), &sz);
            RegCloseKey(hkey);
            if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && buf[0] != L'\0') {
                std::wstring d = trim_trailing_slashes(buf);
                if (dir_exists(d)) return d;
            }
        }
    }
    return {};
}

// ============================================================================
// GitHub Release Online Fetch (Native WinHTTP, automatic proxy + redirect)
// ============================================================================
struct HttpResp {
    DWORD status = 0;
    std::wstring location;
    std::string body;
    bool ok = false;
};

HINTERNET open_winhttp_session(DWORD recv_timeout_ms) noexcept {
    HINTERNET h = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) {
        h = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!h) return nullptr;
    WinHttpSetTimeouts(h, 4000, 4000, 5000, static_cast<int>(recv_timeout_ms));
    DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
        protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
    }
    return h;
}

HttpResp http_get_single(HINTERNET hSession, const std::wstring& url,
                         const wchar_t* extra_headers, bool read_body,
                         size_t max_bytes = 32u * 1024u * 1024u) {
    HttpResp res{};
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        return res;
    }
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const INTERNET_PORT port = uc.nPort ? uc.nPort : (is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);

    HINTERNET hConn = WinHttpConnect(hSession, host, port, 0);
    if (!hConn) return res;

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path[0] ? path : L"/",
                                        nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConn);
        return res;
    }

    // Handle redirects manually so cross-host GitHub -> objects.githubusercontent.com works reliably
    DWORD disable_redir = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_redir, sizeof(disable_redir));

    if (extra_headers && extra_headers[0]) {
        WinHttpAddRequestHeaders(hReq, extra_headers, static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0;
        DWORD sz = sizeof(status);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX)) {
            res.status = status;
            res.ok = true;
        }
        wchar_t loc[2048]{};
        DWORD loc_sz = sizeof(loc);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                loc, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
            res.location = loc;
        }
        if (read_body && res.status >= 200 && res.status < 300) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                if (res.body.size() + avail > max_bytes) {
                    res.ok = false;
                    break;
                }
                const size_t old_sz = res.body.size();
                res.body.resize(old_sz + avail);
                DWORD got = 0;
                if (!WinHttpReadData(hReq, res.body.data() + old_sz, avail, &got)) {
                    res.ok = false;
                    break;
                }
                res.body.resize(old_sz + got);
            }
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    return res;
}

HttpResp http_get_follow(const std::wstring& start_url, const wchar_t* extra_headers,
                         DWORD recv_timeout_ms, size_t max_bytes = 32u * 1024u * 1024u) {
    HttpResp res{};
    HINTERNET hSession = open_winhttp_session(recv_timeout_ms);
    if (!hSession) return res;

    std::wstring cur = start_url;
    for (int hop = 0; hop < 8; ++hop) {
        res = http_get_single(hSession, cur, (hop == 0 ? extra_headers : nullptr), true, max_bytes);
        if (!res.ok) break;
        if ((res.status == 301 || res.status == 302 || res.status == 303 ||
             res.status == 307 || res.status == 308) && !res.location.empty()) {
            if (res.location.rfind(L"http://", 0) == 0 || res.location.rfind(L"https://", 0) == 0) {
                cur = res.location;
            } else if (res.location[0] == L'/') {
                URL_COMPONENTSW uc{};
                uc.dwStructSize = sizeof(uc);
                wchar_t host[256]{};
                uc.lpszHostName = host;
                uc.dwHostNameLength = 256;
                if (WinHttpCrackUrl(cur.c_str(), static_cast<DWORD>(cur.size()), 0, &uc)) {
                    cur = std::wstring(uc.nScheme == INTERNET_SCHEME_HTTPS ? L"https://" : L"http://") +
                          host + res.location;
                } else {
                    break;
                }
            } else {
                break;
            }
            continue;
        }
        break;
    }

    WinHttpCloseHandle(hSession);
    return res;
}

// ============================================================================
// Lightweight Depth-Aware JSON Helpers (No external dependencies)
// ============================================================================
std::string parse_json_string_at(const std::string& json, size_t quote_pos, size_t* out_next = nullptr) {
    if (quote_pos >= json.size() || json[quote_pos] != '"') return {};
    size_t pos = quote_pos + 1;
    std::string val;
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            const char esc = json[pos++];
            if (esc == '"' || esc == '\\' || esc == '/') val.push_back(esc);
            else if (esc == 'n') val.push_back('\n');
            else if (esc == 'r') val.push_back('\r');
            else if (esc == 't') val.push_back('\t');
            else if (esc == 'u' && pos + 4 <= json.size()) {
                // Best-effort decode ASCII/BMP \uXXXX to UTF-8
                unsigned cp = 0;
                bool hex_ok = true;
                for (int k = 0; k < 4; ++k) {
                    const char h = json[pos + k];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                    else { hex_ok = false; break; }
                }
                if (hex_ok) {
                    pos += 4;
                    if (cp < 0x80u) {
                        val.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800u) {
                        val.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                        val.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else {
                        val.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                        val.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        val.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    }
                }
            } else {
                val.push_back(esc);
            }
        } else if (c == '"') {
            if (out_next) *out_next = pos;
            return val;
        } else {
            val.push_back(c);
        }
    }
    return {};
}

std::string json_find_string(const std::string& json, const std::string& key, size_t start_pos = 0, size_t* out_next = nullptr) {
    const std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat, start_pos);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return {};
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return {};
    return parse_json_string_at(json, pos, out_next);
}

// Split a top-level JSON array "[ { ... }, { ... } ]" into raw object slices.
std::vector<std::string> split_json_array_objects(const std::string& json) {
    std::vector<std::string> objs;
    bool in_str = false;
    bool esc = false;
    int brace_depth = 0;
    size_t obj_start = std::string::npos;

    for (size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            if (brace_depth == 0) obj_start = i;
            ++brace_depth;
        } else if (c == '}') {
            if (brace_depth > 0) {
                --brace_depth;
                if (brace_depth == 0 && obj_start != std::string::npos) {
                    objs.push_back(json.substr(obj_start, i - obj_start + 1));
                    obj_start = std::string::npos;
                }
            }
        }
    }
    return objs;
}

// Find a string or boolean field strictly at depth=1 (top level of a JSON object `{ ... }`),
// preventing nested objects like `author.name` or `assets[].name` from colliding.
bool json_find_top_level_value_pos(const std::string& obj, const std::string& key, size_t& out_val_pos) {
    int brace_depth = 0;
    int bracket_depth = 0;
    size_t i = 0;
    while (i < obj.size()) {
        const char c = obj[i];
        if (c == '"') {
            size_t next = i + 1;
            const std::string tok = parse_json_string_at(obj, i, &next);
            if (next <= i) break;
            if (brace_depth == 1 && bracket_depth == 0 && tok == key) {
                size_t p = next;
                while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
                if (p < obj.size() && obj[p] == ':') {
                    ++p;
                    while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
                    out_val_pos = p;
                    return true;
                }
            }
            i = next;
            continue;
        }
        if (c == '{') ++brace_depth;
        else if (c == '}') --brace_depth;
        else if (c == '[') ++bracket_depth;
        else if (c == ']') --bracket_depth;
        ++i;
    }
    return false;
}

std::string json_find_top_level_string(const std::string& obj, const std::string& key) {
    size_t pos = 0;
    if (!json_find_top_level_value_pos(obj, key, pos)) return {};
    if (pos >= obj.size() || obj[pos] != '"') return {};
    return parse_json_string_at(obj, pos);
}

bool json_find_top_level_bool(const std::string& obj, const std::string& key, bool def_val = false) {
    size_t pos = 0;
    if (!json_find_top_level_value_pos(obj, key, pos)) return def_val;
    if (obj.compare(pos, 4, "true") == 0) return true;
    if (obj.compare(pos, 5, "false") == 0) return false;
    return def_val;
}

bool ends_with_ci(const std::string& s, const std::string& suf) noexcept {
    if (s.size() < suf.size()) return false;
    const size_t off = s.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suf[i]))) return false;
    }
    return true;
}

std::string extract_release_zip_url(const std::string& release_obj) {
    std::string zip_u8;
    size_t cur = 0;
    while (true) {
        size_t next = 0;
        const std::string u = json_find_string(release_obj, "browser_download_url", cur, &next);
        if (u.empty() || next <= cur) break;
        cur = next;
        if (ends_with_ci(u, "release.zip")) {
            return u;
        }
        if (zip_u8.empty() && ends_with_ci(u, ".zip")) {
            zip_u8 = u;
        }
    }
    return zip_u8;
}

struct GitHubReleaseInfo {
    bool ok = false;
    bool is_offline = false;
    bool is_latest = false;
    bool is_prerelease = false;
    std::wstring tag;
    std::wstring title;
    std::wstring published; // YYYY-MM-DD
    std::wstring zip_url;
    std::wstring method;
};

std::wstring make_fallback_zip_url(const std::wstring& tag) {
    return std::wstring(L"https://github.com/") + kRepoOwner + L"/" + kRepoName +
           L"/releases/download/" + tag + L"/CoronaMT_" + tag + L"_Release.zip";
}

GitHubReleaseInfo parse_release_object(const std::string& obj, const wchar_t* method_label) {
    GitHubReleaseInfo info{};
    if (json_find_top_level_bool(obj, "draft", false)) {
        return info;
    }
    const std::string tag_u8 = json_find_top_level_string(obj, "tag_name");
    const std::string zip_u8 = extract_release_zip_url(obj);
    if (tag_u8.empty() || zip_u8.empty()) {
        return info;
    }
    info.ok = true;
    info.is_prerelease = json_find_top_level_bool(obj, "prerelease", false);
    info.tag = utf8_to_wide(tag_u8);
    info.title = utf8_to_wide(json_find_top_level_string(obj, "name"));
    const std::string pub_u8 = json_find_top_level_string(obj, "published_at");
    if (pub_u8.size() >= 10) {
        info.published = utf8_to_wide(pub_u8.substr(0, 10));
    }
    info.zip_url = utf8_to_wide(zip_u8);
    info.method = method_label;
    return info;
}

GitHubReleaseInfo query_github_latest_release() {
    GitHubReleaseInfo info{};

    // Method 1: GitHub Releases API (exact tag_name + exact Release.zip asset URL)
    const std::wstring api_url = std::wstring(L"https://api.github.com/repos/") +
                                 kRepoOwner + L"/" + kRepoName + L"/releases/latest";
    const HttpResp api_r = http_get_follow(api_url, L"Accept: application/vnd.github+json\r\n", 6000, 1024u * 1024u);
    if (api_r.ok && api_r.status == 200 && !api_r.body.empty()) {
        info = parse_release_object(api_r.body, L"GitHub API");
        if (info.ok) {
            info.is_latest = true;
            return info;
        }
    }

    // Method 2: Non-rate-limited fallback via github.com/<owner>/<repo>/releases/latest 302 Location header
    HINTERNET hSession = open_winhttp_session(6000);
    if (hSession) {
        const std::wstring web_url = std::wstring(L"https://github.com/") +
                                     kRepoOwner + L"/" + kRepoName + L"/releases/latest";
        const HttpResp web_r = http_get_single(hSession, web_url, nullptr, false, 64u * 1024u);
        WinHttpCloseHandle(hSession);
        if (web_r.ok && (web_r.status == 301 || web_r.status == 302) && !web_r.location.empty()) {
            const std::wstring marker = L"/releases/tag/";
            const size_t p = web_r.location.find(marker);
            if (p != std::wstring::npos) {
                std::wstring tag = web_r.location.substr(p + marker.size());
                while (!tag.empty() && (tag.back() == L'/' || tag.back() == L'\r' || tag.back() == L'\n')) {
                    tag.pop_back();
                }
                if (!tag.empty()) {
                    info.ok = true;
                    info.is_latest = true;
                    info.tag = tag;
                    info.zip_url = make_fallback_zip_url(tag);
                    info.method = L"GitHub Releases 页面重定向";
                    return info;
                }
            }
        }
    }

    return info;
}

std::vector<GitHubReleaseInfo> query_github_releases_list(std::wstring* out_source = nullptr) {
    std::vector<GitHubReleaseInfo> list;

    // Tier 1: GitHub REST API (/releases?per_page=20)
    const std::wstring api_url = std::wstring(L"https://api.github.com/repos/") +
                                 kRepoOwner + L"/" + kRepoName + L"/releases?per_page=20";
    const HttpResp api_r = http_get_follow(api_url, L"Accept: application/vnd.github+json\r\n", 7000, 2u * 1024u * 1024u);
    if (api_r.ok && api_r.status == 200 && !api_r.body.empty()) {
        const auto objs = split_json_array_objects(api_r.body);
        bool marked_latest = false;
        for (const auto& obj : objs) {
            GitHubReleaseInfo rel = parse_release_object(obj, L"GitHub API");
            if (!rel.ok) continue;
            if (!marked_latest && !rel.is_prerelease) {
                rel.is_latest = true;
                marked_latest = true;
            }
            list.push_back(std::move(rel));
        }
        if (!list.empty()) {
            if (out_source) *out_source = L"GitHub API";
            return list;
        }
    }

    // Tier 2: Non-rate-limited HTML fallback (parse /releases/tag/<tag> links in page order)
    const std::wstring web_url = std::wstring(L"https://github.com/") +
                                 kRepoOwner + L"/" + kRepoName + L"/releases";
    const HttpResp web_r = http_get_follow(web_url, nullptr, 7000, 2u * 1024u * 1024u);
    if (web_r.ok && web_r.status == 200 && !web_r.body.empty()) {
        const std::string needle = "/rinnmiho/ra3-mt-mod/releases/tag/";
        size_t pos = 0;
        while ((pos = web_r.body.find(needle, pos)) != std::string::npos) {
            pos += needle.size();
            size_t end = pos;
            while (end < web_r.body.size()) {
                const char c = web_r.body[end];
                if (c == '"' || c == '\'' || c == '?' || c == '#' || c == '/' || c == '<' || c == ' ' || c == '\r' || c == '\n') {
                    break;
                }
                ++end;
            }
            if (end > pos && (end - pos) <= 48) {
                const std::wstring tag = utf8_to_wide(web_r.body.substr(pos, end - pos));
                bool dup = false;
                for (const auto& existing : list) {
                    if (_wcsicmp(existing.tag.c_str(), tag.c_str()) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup && !tag.empty()) {
                    GitHubReleaseInfo rel{};
                    rel.ok = true;
                    rel.is_latest = list.empty();
                    rel.tag = tag;
                    rel.zip_url = make_fallback_zip_url(tag);
                    rel.method = L"GitHub 页面解析";
                    list.push_back(std::move(rel));
                    if (list.size() >= 20) break;
                }
            }
            pos = end;
        }
        if (!list.empty()) {
            if (out_source) *out_source = L"GitHub Releases 网页";
            return list;
        }
    }

    // Tier 3: Latest release 302 redirect fallback
    GitHubReleaseInfo latest = query_github_latest_release();
    if (latest.ok) {
        if (out_source) *out_source = latest.method;
        list.push_back(std::move(latest));
    }
    return list;
}

GitHubReleaseInfo query_github_release_by_tag(const std::wstring& raw_tag) {
    GitHubReleaseInfo info{};
    const std::wstring clean = trim_ws(raw_tag);
    if (clean.empty()) return info;

    std::vector<std::wstring> candidates;
    candidates.push_back(clean);
    if (clean[0] != L'v' && clean[0] != L'V') {
        candidates.push_back(L"v" + clean);
    }

    // First try GitHub API /releases/tags/<tag> so exact asset filename is used
    for (const auto& tag : candidates) {
        const std::wstring api_url = std::wstring(L"https://api.github.com/repos/") +
                                     kRepoOwner + L"/" + kRepoName + L"/releases/tags/" + tag;
        const HttpResp r = http_get_follow(api_url, L"Accept: application/vnd.github+json\r\n", 6000, 1024u * 1024u);
        if (r.ok && r.status == 200 && !r.body.empty()) {
            GitHubReleaseInfo parsed = parse_release_object(r.body, L"GitHub Tag API");
            if (parsed.ok) return parsed;
        }
    }

    // Fallback when GitHub API is rate-limited: construct standard Release.zip URL
    const std::wstring fallback_tag = (clean[0] != L'v' && clean[0] != L'V' && clean[0] >= L'0' && clean[0] <= L'9')
        ? (L"v" + clean) : clean;
    info.ok = true;
    info.tag = fallback_tag;
    info.zip_url = make_fallback_zip_url(fallback_tag);
    info.method = L"GitHub 直链拼接";
    return info;
}

GitHubReleaseInfo make_offline_entry() {
    GitHubReleaseInfo off{};
    off.ok = true;
    off.is_offline = true;
    off.tag = kBuiltinVersion;
    off.title = L"本安装器内置离线副本（无需联网）";
    off.method = L"本地离线内置";
    return off;
}

// ============================================================================
// File IO, Archive Extraction, Offline/Online Install & Uninstall
// ============================================================================
bool write_bytes_to_file(const std::wstring& path, const void* data, size_t size, DWORD& out_err) noexcept {
    out_err = ERROR_SUCCESS;
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        out_err = GetLastError();
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(hf, data, static_cast<DWORD>(size), &written, nullptr);
    const DWORD werr = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(hf);
    if (!ok || written != static_cast<DWORD>(size)) {
        out_err = (werr != ERROR_SUCCESS) ? werr : ERROR_WRITE_FAULT;
        return false;
    }
    return true;
}

bool write_embedded_resource(UINT res_id, const std::wstring& dst_path, DWORD& out_err) noexcept {
    out_err = ERROR_SUCCESS;
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC hres = FindResourceW(mod, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!hres) { out_err = GetLastError(); return false; }
    HGLOBAL hglob = LoadResource(mod, hres);
    if (!hglob) { out_err = GetLastError(); return false; }
    const void* ptr = LockResource(hglob);
    const DWORD size = SizeofResource(mod, hres);
    if (!ptr || size == 0) { out_err = ERROR_INVALID_DATA; return false; }
    return write_bytes_to_file(dst_path, ptr, size, out_err);
}

bool run_hidden_cmd(std::wstring cmdline, DWORD timeout_ms) noexcept {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wr = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD exit_code = 1;
    if (wr == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (wr == WAIT_OBJECT_0 && exit_code == 0);
}

void remove_dir_recursive(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring child = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                remove_dir_recursive(child);
            } else {
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

std::wstring find_file_in_dir_tree(const std::wstring& root, const wchar_t* filename, int depth = 0) {
    if (depth > 4) return {};
    const std::wstring direct = root + L"\\" + filename;
    if (file_exists(direct)) return direct;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                const std::wstring found = find_file_in_dir_tree(root + L"\\" + fd.cFileName, filename, depth + 1);
                if (!found.empty()) {
                    FindClose(h);
                    return found;
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return {};
}

bool try_install_from_github(const GitHubReleaseInfo& rel, const std::wstring& data_dir,
                             std::wstring& out_err_msg) {
    out_err_msg.clear();
    if (!rel.ok || rel.zip_url.empty()) {
        out_err_msg = L"未能解析目标版本的 GitHub 下载地址。";
        return false;
    }

    const HttpResp dl = http_get_follow(rel.zip_url, nullptr, 20000, 32u * 1024u * 1024u);
    if (!dl.ok || dl.status != 200 || dl.body.size() < 64) {
        wchar_t buf[200]{};
        std::swprintf(buf, 200, L"从 GitHub 下载 %ls 失败（HTTP %lu，字节 %zu）。",
                      rel.tag.c_str(), dl.status, dl.body.size());
        out_err_msg = buf;
        return false;
    }
    if (!(static_cast<unsigned char>(dl.body[0]) == 'P' &&
          static_cast<unsigned char>(dl.body[1]) == 'K')) {
        out_err_msg = L"下载内容不是有效的 ZIP 压缩包（请检查版本号 Tag 是否存在对应 Release.zip）。";
        return false;
    }

    wchar_t tmp_base[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tmp_base) == 0) {
        out_err_msg = L"无法获取系统临时目录。";
        return false;
    }
    wchar_t sub[128]{};
    std::swprintf(sub, 128, L"CoronaMT_gh_%lu_%lu", GetCurrentProcessId(), GetTickCount());
    const std::wstring work_dir = std::wstring(tmp_base) + sub;
    const std::wstring ext_dir = work_dir + L"\\extract";
    CreateDirectoryW(work_dir.c_str(), nullptr);
    CreateDirectoryW(ext_dir.c_str(), nullptr);

    const std::wstring zip_path = work_dir + L"\\release.zip";
    DWORD werr = 0;
    if (!write_bytes_to_file(zip_path, dl.body.data(), dl.body.size(), werr)) {
        remove_dir_recursive(work_dir);
        out_err_msg = L"写入临时压缩包失败。";
        return false;
    }

    // Prefer Windows 10/11 built-in bsdtar (fast, zero PowerShell overhead), fallback to Expand-Archive
    bool extracted = run_hidden_cmd(
        L"tar.exe -xf \"" + zip_path + L"\" -C \"" + ext_dir + L"\"", 20000);
    if (!extracted) {
        extracted = run_hidden_cmd(
            L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '" +
            zip_path + L"' -DestinationPath '" + ext_dir + L"' -Force\"", 25000);
    }
    if (!extracted) {
        remove_dir_recursive(work_dir);
        out_err_msg = L"解压 GitHub 发布包失败。";
        return false;
    }

    struct ReqFile { const wchar_t* name; uint64_t min_bytes; bool required; };
    constexpr ReqFile kReq[] = {
        {L"CoronaMT.dll", 65536u, true},
        {L"winmm.dll",    16384u, true},
        {L"CoronaMT.ini", 32u,    false}, // very old builds may omit INI; fallback to embedded INI if needed
    };
    std::wstring src_paths[3];
    for (int i = 0; i < 3; ++i) {
        src_paths[i] = find_file_in_dir_tree(ext_dir, kReq[i].name);
        const bool valid = !src_paths[i].empty() && get_file_size_u64(src_paths[i]) >= kReq[i].min_bytes;
        if (!valid && kReq[i].required) {
            remove_dir_recursive(work_dir);
            out_err_msg = std::wstring(L"GitHub 压缩包缺少有效文件：") + kReq[i].name;
            return false;
        }
        if (!valid) {
            src_paths[i].clear();
        }
    }

    for (int i = 0; i < 3; ++i) {
        const std::wstring dst = data_dir + L"\\" + kReq[i].name;
        if (!src_paths[i].empty()) {
            if (!CopyFileW(src_paths[i].c_str(), dst.c_str(), FALSE)) {
                const DWORD err = GetLastError();
                remove_dir_recursive(work_dir);
                if (err == ERROR_ACCESS_DENIED) {
                    out_err_msg = L"写入目标目录权限不足（请右键【以管理员身份运行】）。";
                } else {
                    wchar_t ebuf[160]{};
                    std::swprintf(ebuf, 160, L"写入 %ls 失败（错误码 %lu），请确认游戏已关闭。", kReq[i].name, err);
                    out_err_msg = ebuf;
                }
                return false;
            }
        } else if (i == 2 && !file_exists(dst)) {
            DWORD ierr = 0;
            write_embedded_resource(kResCoronaMtIni, dst, ierr);
        }
    }

    remove_dir_recursive(work_dir);
    return true;
}

bool pick_folder_modern(std::wstring& out_dir) {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool ok = false;

    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        }
        dlg->SetTitle(L"请选择《红色警戒 3 (1.12)》游戏根目录（或 Data 文件夹）");
        dlg->SetOkButtonLabel(L"选择此文件夹");

        const std::wstring init_dir = get_registry_ra3_dir();
        if (!init_dir.empty()) {
            IShellItem* init_item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(init_dir.c_str(), nullptr, IID_PPV_ARGS(&init_item))) && init_item) {
                dlg->SetFolder(init_item);
                init_item->Release();
            }
        }

        if (SUCCEEDED(dlg->Show(nullptr))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                    out_dir = psz;
                    CoTaskMemFree(psz);
                    ok = true;
                }
                item->Release();
            }
        }
        dlg->Release();
    } else {
        BROWSEINFOW bi{};
        bi.lpszTitle = L"请选择《红色警戒 3 (1.12)》游戏根目录（或 Data 文件夹）";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t path[MAX_PATH]{};
            if (SHGetPathFromIDListW(pidl, path)) {
                out_dir = path;
                ok = true;
            }
            CoTaskMemFree(pidl);
        }
    }

    if (SUCCEEDED(hr_co)) CoUninitialize();
    return ok;
}

int do_install_offline(const std::wstring& data_dir, const std::wstring& extra_note = {}, HWND owner = nullptr) {
    struct Payload { UINT res_id; const wchar_t* name; };
    constexpr Payload kPayloads[] = {
        {kResCoronaMtDll, L"CoronaMT.dll"},
        {kResWinmmDll,    L"winmm.dll"},
        {kResCoronaMtIni, L"CoronaMT.ini"},
    };
    for (const auto& p : kPayloads) {
        DWORD err = 0;
        if (!write_embedded_resource(p.res_id, data_dir + L"\\" + p.name, err)) {
            if (err == ERROR_ACCESS_DENIED) {
                show_msg(
                    L"写入目标目录权限不足：\n" + data_dir +
                    L"\n\n请右键点击本程序，选择【以管理员身份运行】后重试。",
                    L"权限不足", MB_ICONERROR, owner);
                return 4;
            }
            wchar_t ebuf[128]{};
            std::swprintf(ebuf, 128, L"写入 %ls 失败（错误码 %lu）。\n请确认游戏已完全关闭后重试。", p.name, err);
            show_msg(ebuf, L"CoronaMT 安装失败", MB_ICONERROR, owner);
            return 5;
        }
    }
    std::wstring msg =
        std::wstring(L"CoronaMT ") + kBuiltinVersion + L" 安装成功！（来源：安装器内置离线版）\n\n" +
        L"已写入目录：" + data_dir + L"\n"
        L"已安装文件：CoronaMT.dll、winmm.dll、CoronaMT.ini\n";
    if (!extra_note.empty()) {
        msg += L"\n" + extra_note + L"\n";
    }
    msg += L"\n现在直接用日冕启动器、战网 3 (RA3BattleNet) 或原版启动器启动游戏即可自动加载优化。\n"
           L"（默认启用联机安全档配置；再次运行本程序可自由切换 GitHub 任意版本或卸载还原）";
    show_msg(msg, std::wstring(L"CoronaMT ") + kBuiltinVersion + L" 安装完成", MB_ICONINFORMATION, owner);
    return 0;
}

int do_install_smart(const std::wstring& data_dir, const GitHubReleaseInfo& rel,
                     bool force_online_only, HWND owner = nullptr) {
    if (rel.is_offline) {
        return do_install_offline(data_dir, {}, owner);
    }
    if (rel.ok) {
        std::wstring err_msg;
        if (try_install_from_github(rel, data_dir, err_msg)) {
            const std::wstring msg =
                L"CoronaMT " + rel.tag + L" 安装成功！（来源：GitHub 在线拉取）\n\n"
                L"已写入目录：" + data_dir + L"\n"
                L"已安装文件：CoronaMT.dll、winmm.dll、CoronaMT.ini\n"
                L"下载源：" + rel.zip_url + L"\n\n"
                L"现在直接用日冕启动器、战网 3 (RA3BattleNet) 或原版启动器启动游戏即可自动加载优化。\n"
                L"（再次运行本程序可随时自由切换任意 GitHub 版本或卸载还原）";
            show_msg(msg, L"CoronaMT " + rel.tag + L" 在线安装完成", MB_ICONINFORMATION, owner);
            return 0;
        }
        if (force_online_only) {
            show_msg(L"从 GitHub 拉取 " + rel.tag + L" 安装失败：\n" + err_msg,
                     L"在线拉取失败", MB_ICONERROR, owner);
            return 6;
        }
        return do_install_offline(
            data_dir,
            L"提示：GitHub 在线拉取未成功（" + err_msg + L"），已自动回退使用内置离线版。",
            owner);
    }
    if (force_online_only) {
        show_msg(L"无法连接 GitHub 获取目标版本信息（" + std::wstring(kReleasesUrl) + L"）。",
                 L"在线拉取失败", MB_ICONERROR, owner);
        return 6;
    }
    return do_install_offline(
        data_dir,
        L"提示：未能连接 GitHub 检查版本，已自动使用内置离线版安装。",
        owner);
}

int do_uninstall(const std::wstring& data_dir, HWND owner = nullptr) {
    const wchar_t* files[] = {
        L"CoronaMT.dll", L"winmm.dll", L"CoronaMT.ini",
        L"CoronaMT.log", L"CoronaMT_profile.log", L"CoronaMT.old.dll"
    };
    std::wstring removed;
    for (const wchar_t* f : files) {
        const std::wstring full = data_dir + L"\\" + f;
        if (file_exists(full)) {
            if (!DeleteFileW(full.c_str())) {
                const DWORD err = GetLastError();
                if (err == ERROR_ACCESS_DENIED) {
                    show_msg(L"删除文件权限不足，请右键【以管理员身份运行】后重试。", L"权限不足", MB_ICONERROR, owner);
                    return 4;
                }
            } else {
                if (!removed.empty()) removed += L"、";
                removed += f;
            }
        }
    }
    if (removed.empty()) {
        show_msg(L"该红警 3 目录中未检测到已安装的 CoronaMT 文件。\n目录：" + data_dir, L"无需卸载", MB_ICONINFORMATION, owner);
    } else {
        show_msg(L"CoronaMT 已卸载还原！\n\n目录：" + data_dir + L"\n已移除：" + removed, L"CoronaMT 卸载完成", MB_ICONINFORMATION, owner);
    }
    return 0;
}

// ============================================================================
// Native Win32 DPI-Aware GitHub Version Picker Dialog (Zero Dependencies)
// ============================================================================
enum PickerCtrlId : int {
    IDC_TITLE      = 1001,
    IDC_INFO       = 1002,
    IDC_LIST       = 1003,
    IDC_CUSTOM_LBL = 1004,
    IDC_CUSTOM_EDT = 1005,
    IDC_REFRESH    = 1006,
    IDC_OPEN_WEB   = 1007,
    IDC_STATUS     = 1008,
    IDC_INSTALL    = IDOK,
    IDC_UNINSTALL  = 1009,
    IDC_CANCEL     = IDCANCEL,
};

struct PickerState {
    std::wstring data_dir;
    bool already_installed = false;
    std::wstring fetch_source;
    std::vector<GitHubReleaseInfo> items;

    int exit_code = 0;

    HWND hwnd = nullptr;
    HWND h_info = nullptr;
    HWND h_list = nullptr;
    HWND h_edit = nullptr;
    HWND h_status = nullptr;
    HWND h_btn_install = nullptr;
    HWND h_btn_uninstall = nullptr;
    HWND h_btn_refresh = nullptr;
    HWND h_btn_web = nullptr;
    HWND h_btn_cancel = nullptr;
    HFONT h_font = nullptr;
    HFONT h_font_bold = nullptr;
    bool done = false;
};

int get_system_dpi() noexcept {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        using GetDpiSysFn = UINT(WINAPI*)();
        if (auto fn = reinterpret_cast<GetDpiSysFn>(GetProcAddress(u32, "GetDpiForSystem"))) {
            const UINT d = fn();
            if (d >= 96u) return static_cast<int>(d);
        }
    }
    HDC dc = GetDC(nullptr);
    const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi >= 96 ? dpi : 96;
}

int scale_px(int px, int dpi) noexcept {
    return MulDiv(px, dpi, 96);
}

std::wstring format_release_row(const GitHubReleaseInfo& r) {
    if (r.is_offline) {
        return L"[本地离线内置]  " + r.tag + L"  —  " + r.title;
    }
    std::wstring row = L"[GitHub 在线]  " + r.tag;
    if (r.is_latest) row += L"  ★最新";
    else if (r.is_prerelease) row += L"  [测试版]";
    if (!r.published.empty()) {
        row += L"  (" + r.published + L")";
    }
    if (!r.title.empty() && r.title != r.tag) {
        std::wstring short_title = r.title;
        if (short_title.size() > 48) {
            short_title = short_title.substr(0, 48) + L"...";
        }
        row += L"  |  " + short_title;
    }
    return row;
}

void populate_picker_list(PickerState* st) {
    SendMessageW(st->h_list, LB_RESETCONTENT, 0, 0);
    for (const auto& r : st->items) {
        const std::wstring row = format_release_row(r);
        SendMessageW(st->h_list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
    }
    if (!st->items.empty()) {
        SendMessageW(st->h_list, LB_SETCURSEL, 0, 0);
    }

    const size_t online_cnt = st->items.empty() ? 0 : (st->items.size() - 1);
    std::wstring info = L"游戏目录：" + st->data_dir + L"\r\n";
    info += std::wstring(L"当前状态：") +
            (st->already_installed ? L"已安装 CoronaMT（可直接切换任意版本或卸载还原）" : L"尚未安装 CoronaMT") +
            L"\r\n";
    if (online_cnt > 0) {
        wchar_t buf[160]{};
        std::swprintf(buf, 160, L"GitHub 状态：已获取 %zu 个在线发布版本（来源：%ls），点击列表任选即可拉取",
                      online_cnt, st->fetch_source.c_str());
        info += buf;
    } else {
        info += L"GitHub 状态：暂未连上 GitHub（可点击【刷新列表】重试，或直接安装本地离线内置版）";
    }
    SetWindowTextW(st->h_info, info.c_str());
}

void set_picker_busy(PickerState* st, bool busy, const wchar_t* status_text) {
    EnableWindow(st->h_list, busy ? FALSE : TRUE);
    EnableWindow(st->h_edit, busy ? FALSE : TRUE);
    EnableWindow(st->h_btn_install, busy ? FALSE : TRUE);
    EnableWindow(st->h_btn_refresh, busy ? FALSE : TRUE);
    EnableWindow(st->h_btn_web, busy ? FALSE : TRUE);
    EnableWindow(st->h_btn_cancel, busy ? FALSE : TRUE);
    EnableWindow(st->h_btn_uninstall, (!busy && st->already_installed) ? TRUE : FALSE);
    if (status_text) {
        SetWindowTextW(st->h_status, status_text);
    }
    SetCursor(LoadCursorW(nullptr, busy ? IDC_WAIT : IDC_ARROW));
    UpdateWindow(st->hwnd);
}

void trigger_picker_install(PickerState* st) {
    wchar_t buf[128]{};
    GetWindowTextW(st->h_edit, buf, 128);
    const std::wstring custom = trim_ws(buf);

    GitHubReleaseInfo target{};
    if (!custom.empty()) {
        const std::wstring busy_msg = L"正在向 GitHub 查询自定义版本 " + custom + L" 并下载安装，请稍候...";
        set_picker_busy(st, true, busy_msg.c_str());
        target = query_github_release_by_tag(custom);
    } else {
        const LRESULT sel = SendMessageW(st->h_list, LB_GETCURSEL, 0, 0);
        if (sel == LB_ERR || static_cast<size_t>(sel) >= st->items.size()) {
            show_msg(L"请先在上方列表中选择一个要安装的版本，或在下方输入自定义 Tag。",
                     L"未选择版本", MB_ICONWARNING, st->hwnd);
            return;
        }
        target = st->items[static_cast<size_t>(sel)];
        const std::wstring busy_msg = target.is_offline
            ? (L"正在写入本地离线内置版 " + target.tag + L"，请稍候...")
            : (L"正在从 GitHub 下载并安装 " + target.tag + L"，请稍候...");
        set_picker_busy(st, true, busy_msg.c_str());
    }

    const int rc = target.is_offline
        ? do_install_offline(st->data_dir, {}, st->hwnd)
        : do_install_smart(st->data_dir, target, true, st->hwnd);
    if (rc == 0) {
        st->exit_code = 0;
        st->done = true;
        DestroyWindow(st->hwnd);
        return;
    }

    // Keep picker open on error so the user can retry, fix a custom tag, or pick the offline copy
    st->already_installed = file_exists(st->data_dir + L"\\CoronaMT.dll") || file_exists(st->data_dir + L"\\winmm.dll");
    set_picker_busy(st, false, L"安装未完成：请重试、更换版本或选择最底部的本地离线内置版。");
}

LRESULT CALLBACK picker_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PickerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);
        if (id == IDC_LIST && code == LBN_DBLCLK) {
            trigger_picker_install(st);
            return 0;
        }
        if (id == IDC_INSTALL && code == BN_CLICKED) {
            trigger_picker_install(st);
            return 0;
        }
        if (id == IDC_UNINSTALL && code == BN_CLICKED) {
            set_picker_busy(st, true, L"正在卸载 CoronaMT 并还原原版目录...");
            const int rc = do_uninstall(st->data_dir, st->hwnd);
            if (rc == 0) {
                st->exit_code = 0;
                st->done = true;
                DestroyWindow(hwnd);
            } else {
                set_picker_busy(st, false, L"卸载未完成，请确认游戏已关闭并具备目录写入权限。");
            }
            return 0;
        }
        if (id == IDC_CANCEL && code == BN_CLICKED) {
            st->exit_code = 0;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_OPEN_WEB && code == BN_CLICKED) {
            ShellExecuteW(hwnd, L"open", kReleasesUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == IDC_REFRESH && code == BN_CLICKED) {
            set_picker_busy(st, true, L"正在重新连接 GitHub 拉取全部发布版本，请稍候...");
            std::wstring src;
            auto fresh = query_github_releases_list(&src);
            fresh.push_back(make_offline_entry());
            st->items = std::move(fresh);
            st->fetch_source = src;
            populate_picker_list(st);
            set_picker_busy(st, false, L"提示：双击列表中任意版本即可立即下载并安装 / 切换；也可在上方手动输入任意 Tag。");
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) {
            st->exit_code = 0;
            st->done = true;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool show_version_picker_window(PickerState& st) {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const wchar_t* cls_name = L"CoronaMT_VersionPickerWnd";

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = picker_wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = cls_name;
    RegisterClassExW(&wc);

    const int dpi = get_system_dpi();
    auto S = [dpi](int px) { return scale_px(px, dpi); };

    const int cw = S(700);
    const int ch = S(475);
    RECT wr{0, 0, cw, ch};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int ww = wr.right - wr.left;
    const int wh = wr.bottom - wr.top;
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;

    HWND hwnd = CreateWindowExW(
        0, cls_name, L"CoronaMT 安装与版本切换器（支持自由拉取 GitHub 任意版本）",
        style, sx, sy, ww, wh, nullptr, nullptr, hinst, &st);
    if (!hwnd) return false;
    st.hwnd = hwnd;

    st.h_font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    st.h_font_bold = CreateFontW(-S(16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    auto set_font = [&](HWND ctrl, bool bold = false) {
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? st.h_font_bold : st.h_font), TRUE);
    };

    const int pad = S(16);
    const int inner_w = cw - pad * 2;

    HWND h_title = CreateWindowExW(
        0, L"STATIC", L"请选择要安装的 CoronaMT 版本（支持自由切换新旧 GitHub Release）",
        WS_CHILD | WS_VISIBLE, pad, S(14), inner_w, S(24),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TITLE)), hinst, nullptr);
    set_font(h_title, true);

    st.h_info = CreateWindowExW(
        0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX, pad, S(44), inner_w, S(60),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_INFO)), hinst, nullptr);
    set_font(st.h_info);

    st.h_list = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
        pad, S(110), inner_w, S(215),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST)), hinst, nullptr);
    set_font(st.h_list);

    const int row_y = S(338);
    HWND h_clbl = CreateWindowExW(
        0, L"STATIC", L"自定义 Tag（可选，如 v1.0.3；留空用上方所选）：",
        WS_CHILD | WS_VISIBLE, pad, row_y + S(4), S(315), S(22),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CUSTOM_LBL)), hinst, nullptr);
    set_font(h_clbl);

    st.h_edit = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        pad + S(320), row_y, S(130), S(26),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CUSTOM_EDT)), hinst, nullptr);
    set_font(st.h_edit);

    st.h_btn_refresh = CreateWindowExW(
        0, L"BUTTON", L"刷新列表",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        pad + S(460), row_y, S(94), S(26),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_REFRESH)), hinst, nullptr);
    set_font(st.h_btn_refresh);

    st.h_btn_web = CreateWindowExW(
        0, L"BUTTON", L"打开网页",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        pad + S(562), row_y, S(106), S(26),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OPEN_WEB)), hinst, nullptr);
    set_font(st.h_btn_web);

    st.h_status = CreateWindowExW(
        0, L"STATIC", L"提示：双击列表中任意版本即可立即下载并安装 / 切换；如遇网络问题可选最底部的本地离线内置版。",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
        pad, S(376), inner_w, S(32),
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS)), hinst, nullptr);
    set_font(st.h_status);

    const int btn_y = S(418);
    const int btn_h = S(36);
    st.h_btn_install = CreateWindowExW(
        0, L"BUTTON", L"安装 / 切换所选版本",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        pad, btn_y, S(240), btn_h,
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_INSTALL)), hinst, nullptr);
    set_font(st.h_btn_install, true);

    st.h_btn_uninstall = CreateWindowExW(
        0, L"BUTTON", L"卸载还原原版",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        pad + S(254), btn_y, S(160), btn_h,
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_UNINSTALL)), hinst, nullptr);
    set_font(st.h_btn_uninstall);
    EnableWindow(st.h_btn_uninstall, st.already_installed ? TRUE : FALSE);

    st.h_btn_cancel = CreateWindowExW(
        0, L"BUTTON", L"退出",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        cw - pad - S(110), btn_y, S(110), btn_h,
        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CANCEL)), hinst, nullptr);
    set_font(st.h_btn_cancel);

    populate_picker_list(&st);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(st.h_list);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (st.h_font) DeleteObject(st.h_font);
    if (st.h_font_bold) DeleteObject(st.h_font_bold);
    return true;
}

void enable_dpi_awareness() noexcept {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (auto fn = reinterpret_cast<SetCtxFn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext"))) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        return;
    }
    using SetLegacyFn = BOOL(WINAPI*)();
    if (auto fn = reinterpret_cast<SetLegacyFn>(GetProcAddress(u32, "SetProcessDPIAware"))) {
        fn();
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    enable_dpi_awareness();
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring cli_mode;
    std::wstring cli_dir;
    std::wstring cli_tag;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--test-github-check") {
                g_silent_test = true;
                cli_mode = L"github-check";
            } else if (a == L"--test-list-releases") {
                g_silent_test = true;
                cli_mode = L"list-releases";
            } else if (a == L"--test-install-tag" && i + 2 < argc) {
                g_silent_test = true;
                cli_mode = L"install-tag";
                cli_tag = argv[++i];
                cli_dir = argv[++i];
            } else if (a == L"--test-online-install" && i + 1 < argc) {
                g_silent_test = true;
                cli_mode = L"online-install";
                cli_dir = argv[++i];
            } else if (a == L"--test-install" && i + 1 < argc) {
                g_silent_test = true;
                cli_mode = L"install";
                cli_dir = argv[++i];
            } else if (a == L"--test-uninstall" && i + 1 < argc) {
                g_silent_test = true;
                cli_mode = L"uninstall";
                cli_dir = argv[++i];
            }
        }
        LocalFree(argv);
    }

    if (cli_mode == L"github-check") {
        const GitHubReleaseInfo rel = query_github_latest_release();
        if (rel.ok) {
            show_msg(L"tag=" + rel.tag + L" | method=" + rel.method + L" | url=" + rel.zip_url,
                     L"GITHUB_OK", MB_ICONINFORMATION);
            return 0;
        }
        show_msg(L"Failed to query GitHub latest release.", L"GITHUB_FAIL", MB_ICONERROR);
        return 2;
    }

    if (cli_mode == L"list-releases") {
        std::wstring src;
        const auto list = query_github_releases_list(&src);
        if (list.empty()) {
            show_msg(L"Failed to fetch GitHub releases list.", L"RELEASES_FAIL", MB_ICONERROR);
            return 2;
        }
        std::wstring out = L"count=" + std::to_wstring(list.size()) + L" | source=" + src + L"\n";
        for (const auto& r : list) {
            out += L"  - " + r.tag + (r.is_latest ? L" [LATEST]" : L"") +
                   (r.published.empty() ? L"" : (L" (" + r.published + L")")) +
                   L" | url=" + r.zip_url + L"\n";
        }
        show_msg(out, L"RELEASES_OK", MB_ICONINFORMATION);
        return 0;
    }

    if (!g_silent_test && is_ra3_running()) {
        show_msg(
            L"检测到《红色警戒 3》(ra3_1.12.game) 正在运行。\n请先完全关闭游戏，再重新运行本安装程序。",
            L"请先关闭游戏", MB_ICONWARNING);
        return 3;
    }

    std::wstring picked = cli_dir;
    if (picked.empty()) {
        if (!pick_folder_modern(picked)) {
            return 0; // User cancelled
        }
    }

    const std::wstring data_dir = resolve_ra3_data_dir(picked);
    if (data_dir.empty()) {
        show_msg(
            L"未检测到《红色警戒 3 (1.12)》游戏文件夹！\n\n"
            L"所选路径：" + picked + L"\n"
            L"未在该目录及其 Data 子目录中找到 ra3_1.12*.game。\n"
            L"请重新运行，并选择正确的红警 3 根目录（例如 B:\\Red Alert 3）或 Data 文件夹。",
            L"未检测到红警 3 目录", MB_ICONWARNING);
        return 1;
    }

    if (cli_mode == L"install") return do_install_offline(data_dir);
    if (cli_mode == L"uninstall") return do_uninstall(data_dir);
    if (cli_mode == L"online-install") {
        const GitHubReleaseInfo rel = query_github_latest_release();
        return do_install_smart(data_dir, rel, true);
    }
    if (cli_mode == L"install-tag") {
        const GitHubReleaseInfo rel = query_github_release_by_tag(cli_tag);
        return do_install_smart(data_dir, rel, true);
    }

    // Interactive mode: fetch full GitHub Releases list and open native Win32 version picker
    PickerState st{};
    st.data_dir = data_dir;
    st.already_installed = file_exists(data_dir + L"\\CoronaMT.dll") || file_exists(data_dir + L"\\winmm.dll");
    st.items = query_github_releases_list(&st.fetch_source);
    st.items.push_back(make_offline_entry());

    if (!show_version_picker_window(st)) {
        // Fallback if window creation unexpectedly failed
        return do_install_offline(data_dir);
    }
    return st.exit_code;
}
