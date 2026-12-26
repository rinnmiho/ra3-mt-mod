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

constexpr const wchar_t* kBuiltinVersion = L"v1.0.3";
constexpr const wchar_t* kRepoOwner      = L"rinnmiho";
constexpr const wchar_t* kRepoName       = L"ra3-mt-mod";
constexpr const wchar_t* kReleasesUrl    = L"https://github.com/rinnmiho/ra3-mt-mod/releases";
constexpr const wchar_t* kUserAgent      = L"CoronaMT-Installer/1.0.3";

bool g_silent_test = false;

void show_msg(const std::wstring& text, const std::wstring& title, UINT icon) noexcept {
    if (g_silent_test) {
        std::fwprintf(stdout, L"[%ls] %ls\n", title.c_str(), text.c_str());
        std::fflush(stdout);
    } else {
        MessageBoxW(nullptr, text.c_str(), title.c_str(), MB_OK | icon | MB_TOPMOST);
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

std::wstring trim_trailing_slashes(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    return p;
}

std::wstring resolve_ra3_data_dir(const std::wstring& picked) {
    if (picked.empty()) return {};
    const std::wstring clean = trim_trailing_slashes(picked);
    if (file_exists(clean + L"\\ra3_1.12.game")) {
        return clean;
    }
    const std::wstring sub_data = clean + L"\\Data";
    if (file_exists(sub_data + L"\\ra3_1.12.game")) {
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
            if (_wcsicmp(pe.szExeFile, L"ra3_1.12.game") == 0) {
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

std::string json_find_string(const std::string& json, const std::string& key, size_t start_pos = 0, size_t* out_next = nullptr) {
    const std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat, start_pos);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return {};
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return {};
    ++pos;
    std::string val;
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            const char esc = json[pos++];
            if (esc == '"' || esc == '\\' || esc == '/') val.push_back(esc);
            else if (esc == 'n') val.push_back('\n');
            else if (esc == 'r') val.push_back('\r');
            else if (esc == 't') val.push_back('\t');
            else val.push_back(esc);
        } else if (c == '"') {
            if (out_next) *out_next = pos;
            return val;
        } else {
            val.push_back(c);
        }
    }
    return {};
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

struct GitHubReleaseInfo {
    bool ok = false;
    std::wstring tag;
    std::wstring zip_url;
    std::wstring method; // L"GitHub API" or L"GitHub Releases Redirect"
};

GitHubReleaseInfo query_github_latest_release() {
    GitHubReleaseInfo info{};

    // Method 1: GitHub Releases API (gets exact tag_name + exact Release.zip asset URL)
    const std::wstring api_url = std::wstring(L"https://api.github.com/repos/") +
                                 kRepoOwner + L"/" + kRepoName + L"/releases/latest";
    const HttpResp api_r = http_get_follow(api_url, L"Accept: application/vnd.github+json\r\n", 6000, 1024u * 1024u);
    if (api_r.ok && api_r.status == 200 && !api_r.body.empty()) {
        const std::string tag_u8 = json_find_string(api_r.body, "tag_name");
        std::string zip_u8;
        size_t cur = 0;
        while (true) {
            size_t next = 0;
            const std::string u = json_find_string(api_r.body, "browser_download_url", cur, &next);
            if (u.empty() || next <= cur) break;
            cur = next;
            if (ends_with_ci(u, "release.zip")) {
                zip_u8 = u;
                break;
            }
            if (zip_u8.empty() && ends_with_ci(u, ".zip")) {
                zip_u8 = u;
            }
        }
        if (!tag_u8.empty() && !zip_u8.empty()) {
            info.ok = true;
            info.tag = utf8_to_wide(tag_u8);
            info.zip_url = utf8_to_wide(zip_u8);
            info.method = L"GitHub API";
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
                    info.tag = tag;
                    info.zip_url = std::wstring(L"https://github.com/") + kRepoOwner + L"/" + kRepoName +
                                   L"/releases/download/" + tag + L"/CoronaMT_" + tag + L"_Release.zip";
                    info.method = L"GitHub Releases 页面重定向";
                    return info;
                }
            }
        }
    }

    return info;
}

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

std::wstring find_file_in_dir_tree(const std::wstring& root, const wchar_t* filename) {
    const std::wstring direct = root + L"\\" + filename;
    if (file_exists(direct)) return direct;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                const std::wstring sub = root + L"\\" + fd.cFileName + L"\\" + filename;
                if (file_exists(sub)) {
                    FindClose(h);
                    return sub;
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
        out_err_msg = L"未能解析 GitHub 最新版本下载地址。";
        return false;
    }

    const HttpResp dl = http_get_follow(rel.zip_url, nullptr, 15000, 32u * 1024u * 1024u);
    if (!dl.ok || dl.status != 200 || dl.body.size() < 64) {
        wchar_t buf[160]{};
        std::swprintf(buf, 160, L"从 GitHub 下载失败（HTTP %lu，字节 %zu）。", dl.status, dl.body.size());
        out_err_msg = buf;
        return false;
    }
    if (!(static_cast<unsigned char>(dl.body[0]) == 'P' &&
          static_cast<unsigned char>(dl.body[1]) == 'K')) {
        out_err_msg = L"下载内容不是有效的 ZIP 压缩包。";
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

    struct ReqFile { const wchar_t* name; uint64_t min_bytes; };
    constexpr ReqFile kReq[] = {
        {L"CoronaMT.dll", 65536u},
        {L"winmm.dll",    16384u},
        {L"CoronaMT.ini", 64u},
    };
    std::wstring src_paths[3];
    for (int i = 0; i < 3; ++i) {
        src_paths[i] = find_file_in_dir_tree(ext_dir, kReq[i].name);
        if (src_paths[i].empty() || get_file_size_u64(src_paths[i]) < kReq[i].min_bytes) {
            remove_dir_recursive(work_dir);
            out_err_msg = std::wstring(L"GitHub 压缩包缺少有效文件：") + kReq[i].name;
            return false;
        }
    }

    for (int i = 0; i < 3; ++i) {
        const std::wstring dst = data_dir + L"\\" + kReq[i].name;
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
    }

    remove_dir_recursive(work_dir);
    return true;
}

// ============================================================================
// Folder Picker & Embedded Offline Install / Uninstall
// ============================================================================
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

int do_install_offline(const std::wstring& data_dir, const std::wstring& extra_note = {}) {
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
                    L"权限不足", MB_ICONERROR);
                return 4;
            }
            wchar_t ebuf[128]{};
            std::swprintf(ebuf, 128, L"写入 %ls 失败（错误码 %lu）。\n请确认游戏已完全关闭后重试。", p.name, err);
            show_msg(ebuf, L"CoronaMT 安装失败", MB_ICONERROR);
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
           L"（默认启用联机安全档配置；再次运行本程序可在线检查更新或卸载还原）";
    show_msg(msg, std::wstring(L"CoronaMT ") + kBuiltinVersion + L" 安装完成", MB_ICONINFORMATION);
    return 0;
}

int do_install_smart(const std::wstring& data_dir, const GitHubReleaseInfo& rel, bool force_online_only) {
    if (rel.ok) {
        std::wstring err_msg;
        if (try_install_from_github(rel, data_dir, err_msg)) {
            const std::wstring msg =
                L"CoronaMT " + rel.tag + L" 安装成功！（来源：GitHub 在线拉取）\n\n"
                L"已写入目录：" + data_dir + L"\n"
                L"已安装文件：CoronaMT.dll、winmm.dll、CoronaMT.ini\n"
                L"发布页面：" + std::wstring(kReleasesUrl) + L"\n\n"
                L"现在直接用日冕启动器、战网 3 (RA3BattleNet) 或原版启动器启动游戏即可自动加载优化。\n"
                L"（默认启用联机安全档配置；再次运行本程序可在线拉取新版或卸载还原）";
            show_msg(msg, L"CoronaMT " + rel.tag + L" 在线安装完成", MB_ICONINFORMATION);
            return 0;
        }
        if (force_online_only) {
            show_msg(L"GitHub 在线拉取安装失败：\n" + err_msg, L"在线安装失败", MB_ICONERROR);
            return 6;
        }
        return do_install_offline(
            data_dir,
            L"提示：GitHub 在线拉取未成功（" + err_msg + L"），已自动回退使用内置离线版。");
    }
    if (force_online_only) {
        show_msg(L"无法连接 GitHub 获取最新版本信息（" + std::wstring(kReleasesUrl) + L"）。",
                 L"在线拉取失败", MB_ICONERROR);
        return 6;
    }
    return do_install_offline(
        data_dir,
        L"提示：未能连接 GitHub 检查最新版本，已自动使用内置离线版安装。");
}

int do_uninstall(const std::wstring& data_dir) {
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
                    show_msg(L"删除文件权限不足，请右键【以管理员身份运行】后重试。", L"权限不足", MB_ICONERROR);
                    return 4;
                }
            } else {
                if (!removed.empty()) removed += L"、";
                removed += f;
            }
        }
    }
    if (removed.empty()) {
        show_msg(L"该红警 3 目录中未检测到已安装的 CoronaMT 文件。\n目录：" + data_dir, L"无需卸载", MB_ICONINFORMATION);
    } else {
        show_msg(L"CoronaMT 已卸载还原！\n\n目录：" + data_dir + L"\n已移除：" + removed, L"CoronaMT 卸载完成", MB_ICONINFORMATION);
    }
    return 0;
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
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--test-github-check") {
                g_silent_test = true;
                cli_mode = L"github-check";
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
            L"未在该目录及其 Data 子目录中找到 ra3_1.12.game。\n"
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

    // Interactive mode: query GitHub Releases latest version first (fast timeout, safe offline fallback)
    const GitHubReleaseInfo rel = query_github_latest_release();
    const bool already_installed = file_exists(data_dir + L"\\CoronaMT.dll") || file_exists(data_dir + L"\\winmm.dll");

    if (already_installed) {
        std::wstring ver_line;
        if (rel.ok) {
            ver_line = L"GitHub 最新版本：" + rel.tag + L"（本安装器内置：" + kBuiltinVersion + L"）\n\n"
                       L"• 点【是 (Y)】：从 GitHub 在线拉取最新 " + rel.tag + L" 覆盖更新（失败自动回退内置版）\n";
        } else {
            ver_line = L"GitHub 状态：暂未连上（将使用安装器内置离线版 " + std::wstring(kBuiltinVersion) + L"）\n\n"
                       L"• 点【是 (Y)】：使用内置离线版 " + std::wstring(kBuiltinVersion) + L" 覆盖重装\n";
        }
        const int choice = MessageBoxW(
            nullptr,
            (L"检测到该红警 3 目录已安装 CoronaMT：\n" + data_dir + L"\n\n" +
             ver_line +
             L"• 点【否 (N)】：卸载 CoronaMT 还原原版\n"
             L"• 点【取消】：退出不做改动").c_str(),
            L"CoronaMT 一键安装器（支持 GitHub 在线更新）",
            MB_YESNOCANCEL | MB_ICONQUESTION | MB_TOPMOST);
        if (choice == IDYES) return do_install_smart(data_dir, rel, false);
        if (choice == IDNO) return do_uninstall(data_dir);
        return 0;
    }

    // Fresh install: if GitHub is reachable, let user choose Online Pull vs Built-in Offline
    if (rel.ok) {
        const bool has_newer = (rel.tag != kBuiltinVersion);
        const std::wstring head = has_newer
            ? (L"检测到 GitHub 已有更新版本 " + rel.tag + L"（本安装器内置版本：" + kBuiltinVersion + L"）！\n")
            : (L"已连接 GitHub，当前最新版本为 " + rel.tag + L"（与本安装器内置版本一致）。\n");
        const int choice = MessageBoxW(
            nullptr,
            (head +
             L"目标目录：" + data_dir + L"\n"
             L"发布页面：" + kReleasesUrl + L"\n\n"
             L"• 点【是 (Y)】：从 GitHub 在线拉取 " + rel.tag + L" 并安装（失败自动回退内置版）\n"
             L"• 点【否 (N)】：直接使用内置离线版 " + kBuiltinVersion + L" 安装\n"
             L"• 点【取消】：退出").c_str(),
            L"CoronaMT 一键安装器（支持 GitHub 在线拉取）",
            MB_YESNOCANCEL | MB_ICONQUESTION | MB_TOPMOST);
        if (choice == IDYES) return do_install_smart(data_dir, rel, false);
        if (choice == IDNO) return do_install_offline(data_dir);
        return 0;
    }

    // Offline / GitHub unreachable -> install built-in version directly
    return do_install_smart(data_dir, rel, false);
}
