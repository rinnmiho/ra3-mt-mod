#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "uuid.lib")

namespace {

constexpr UINT kResCoronaMtDll = 101u;
constexpr UINT kResWinmmDll    = 102u;
constexpr UINT kResCoronaMtIni = 103u;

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

    HANDLE hf = CreateFileW(dst_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        out_err = GetLastError();
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(hf, ptr, size, &written, nullptr);
    const DWORD werr = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(hf);
    if (!ok || written != size) {
        out_err = (werr != ERROR_SUCCESS) ? werr : ERROR_WRITE_FAULT;
        return false;
    }
    return true;
}

int do_install(const std::wstring& data_dir) {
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
    show_msg(
        L"CoronaMT v1.0.1 安装成功！\n\n"
        L"已写入目录：" + data_dir + L"\n"
        L"已安装文件：CoronaMT.dll、winmm.dll、CoronaMT.ini\n\n"
        L"现在直接用日冕启动器、战网 3 (RA3BattleNet) 或原版启动器启动游戏即可自动加载优化。\n"
        L"（默认已开启单边联机安全模式并完整兼容战网 3，不影响联机与录像回放；再次运行本程序可一键更新或卸载）",
        L"CoronaMT 安装完成", MB_ICONINFORMATION);
    return 0;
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
        show_msg(L"CoronaMT 已彻底卸载还原！\n\n目录：" + data_dir + L"\n已移除：" + removed, L"CoronaMT 卸载完成", MB_ICONINFORMATION);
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
            if (a == L"--test-install" && i + 1 < argc) {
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

    if (cli_mode == L"install") return do_install(data_dir);
    if (cli_mode == L"uninstall") return do_uninstall(data_dir);

    // Interactive mode: if already installed in this RA3 folder, offer Reinstall/Update OR Uninstall!
    if (file_exists(data_dir + L"\\CoronaMT.dll") || file_exists(data_dir + L"\\winmm.dll")) {
        const int choice = MessageBoxW(
            nullptr,
            (L"检测到该红警 3 目录已安装 CoronaMT：\n" + data_dir +
             L"\n\n• 点【是 (Y)】：覆盖更新 / 重新安装最新版本\n"
             L"• 点【否 (N)】：彻底卸载 CoronaMT 还原原版\n"
             L"• 点【取消】：退出不做改动").c_str(),
            L"CoronaMT 一键安装器",
            MB_YESNOCANCEL | MB_ICONQUESTION | MB_TOPMOST);
        if (choice == IDYES) return do_install(data_dir);
        if (choice == IDNO) return do_uninstall(data_dir);
        return 0;
    }

    return do_install(data_dir);
}
