#include <atomic>
#include <cwchar>
#include <cwctype>
#include <intrin.h>
#include <windows.h>

#pragma comment(linker, "/export:timeGetTime=_proxy_timeGetTime@0")
#pragma comment(linker, "/export:timeBeginPeriod=_proxy_timeBeginPeriod@4")
#pragma comment(linker, "/export:timeEndPeriod=_proxy_timeEndPeriod@4")
#pragma comment(linker, "/export:CloseDriver=winmmbase.CloseDriver")
#pragma comment(linker, "/export:DefDriverProc=winmmbase.DefDriverProc")
#pragma comment(linker, "/export:DriverCallback=winmmbase.DriverCallback")
#pragma comment(linker, "/export:DrvGetModuleHandle=winmmbase.DrvGetModuleHandle")
#pragma comment(linker, "/export:GetDriverModuleHandle=winmmbase.GetDriverModuleHandle")
#pragma comment(linker, "/export:OpenDriver=winmmbase.OpenDriver")
#pragma comment(linker, "/export:SendDriverMessage=winmmbase.SendDriverMessage")
#pragma comment(linker, "/export:auxGetDevCapsA=winmmbase.auxGetDevCapsA")
#pragma comment(linker, "/export:auxGetDevCapsW=winmmbase.auxGetDevCapsW")
#pragma comment(linker, "/export:auxGetNumDevs=winmmbase.auxGetNumDevs")
#pragma comment(linker, "/export:auxGetVolume=winmmbase.auxGetVolume")
#pragma comment(linker, "/export:auxOutMessage=winmmbase.auxOutMessage")
#pragma comment(linker, "/export:auxSetVolume=winmmbase.auxSetVolume")
#pragma comment(linker, "/export:midiConnect=winmmbase.midiConnect")
#pragma comment(linker, "/export:midiDisconnect=winmmbase.midiDisconnect")
#pragma comment(linker, "/export:midiInAddBuffer=winmmbase.midiInAddBuffer")
#pragma comment(linker, "/export:midiInClose=winmmbase.midiInClose")
#pragma comment(linker, "/export:midiInGetDevCapsA=winmmbase.midiInGetDevCapsA")
#pragma comment(linker, "/export:midiInGetDevCapsW=winmmbase.midiInGetDevCapsW")
#pragma comment(linker, "/export:midiInGetErrorTextA=winmmbase.midiInGetErrorTextA")
#pragma comment(linker, "/export:midiInGetErrorTextW=winmmbase.midiInGetErrorTextW")
#pragma comment(linker, "/export:midiInGetID=winmmbase.midiInGetID")
#pragma comment(linker, "/export:midiInGetNumDevs=winmmbase.midiInGetNumDevs")
#pragma comment(linker, "/export:midiInMessage=winmmbase.midiInMessage")
#pragma comment(linker, "/export:midiInOpen=winmmbase.midiInOpen")
#pragma comment(linker, "/export:midiInPrepareHeader=winmmbase.midiInPrepareHeader")
#pragma comment(linker, "/export:midiInReset=winmmbase.midiInReset")
#pragma comment(linker, "/export:midiInStart=winmmbase.midiInStart")
#pragma comment(linker, "/export:midiInStop=winmmbase.midiInStop")
#pragma comment(linker, "/export:midiInUnprepareHeader=winmmbase.midiInUnprepareHeader")
#pragma comment(linker, "/export:midiOutCacheDrumPatches=winmmbase.midiOutCacheDrumPatches")
#pragma comment(linker, "/export:midiOutCachePatches=winmmbase.midiOutCachePatches")
#pragma comment(linker, "/export:midiOutClose=winmmbase.midiOutClose")
#pragma comment(linker, "/export:midiOutGetDevCapsA=winmmbase.midiOutGetDevCapsA")
#pragma comment(linker, "/export:midiOutGetDevCapsW=winmmbase.midiOutGetDevCapsW")
#pragma comment(linker, "/export:midiOutGetErrorTextA=winmmbase.midiOutGetErrorTextA")
#pragma comment(linker, "/export:midiOutGetErrorTextW=winmmbase.midiOutGetErrorTextW")
#pragma comment(linker, "/export:midiOutGetID=winmmbase.midiOutGetID")
#pragma comment(linker, "/export:midiOutGetNumDevs=winmmbase.midiOutGetNumDevs")
#pragma comment(linker, "/export:midiOutGetVolume=winmmbase.midiOutGetVolume")
#pragma comment(linker, "/export:midiOutLongMsg=winmmbase.midiOutLongMsg")
#pragma comment(linker, "/export:midiOutMessage=winmmbase.midiOutMessage")
#pragma comment(linker, "/export:midiOutOpen=winmmbase.midiOutOpen")
#pragma comment(linker, "/export:midiOutPrepareHeader=winmmbase.midiOutPrepareHeader")
#pragma comment(linker, "/export:midiOutReset=winmmbase.midiOutReset")
#pragma comment(linker, "/export:midiOutSetVolume=winmmbase.midiOutSetVolume")
#pragma comment(linker, "/export:midiOutShortMsg=winmmbase.midiOutShortMsg")
#pragma comment(linker, "/export:midiOutUnprepareHeader=winmmbase.midiOutUnprepareHeader")
#pragma comment(linker, "/export:midiStreamClose=winmmbase.midiStreamClose")
#pragma comment(linker, "/export:midiStreamOpen=winmmbase.midiStreamOpen")
#pragma comment(linker, "/export:midiStreamOut=winmmbase.midiStreamOut")
#pragma comment(linker, "/export:midiStreamPause=winmmbase.midiStreamPause")
#pragma comment(linker, "/export:midiStreamPosition=winmmbase.midiStreamPosition")
#pragma comment(linker, "/export:midiStreamProperty=winmmbase.midiStreamProperty")
#pragma comment(linker, "/export:midiStreamRestart=winmmbase.midiStreamRestart")
#pragma comment(linker, "/export:midiStreamStop=winmmbase.midiStreamStop")
#pragma comment(linker, "/export:mixerClose=winmmbase.mixerClose")
#pragma comment(linker, "/export:mixerGetControlDetailsA=winmmbase.mixerGetControlDetailsA")
#pragma comment(linker, "/export:mixerGetControlDetailsW=winmmbase.mixerGetControlDetailsW")
#pragma comment(linker, "/export:mixerGetDevCapsA=winmmbase.mixerGetDevCapsA")
#pragma comment(linker, "/export:mixerGetDevCapsW=winmmbase.mixerGetDevCapsW")
#pragma comment(linker, "/export:mixerGetID=winmmbase.mixerGetID")
#pragma comment(linker, "/export:mixerGetLineControlsA=winmmbase.mixerGetLineControlsA")
#pragma comment(linker, "/export:mixerGetLineControlsW=winmmbase.mixerGetLineControlsW")
#pragma comment(linker, "/export:mixerGetLineInfoA=winmmbase.mixerGetLineInfoA")
#pragma comment(linker, "/export:mixerGetLineInfoW=winmmbase.mixerGetLineInfoW")
#pragma comment(linker, "/export:mixerGetNumDevs=winmmbase.mixerGetNumDevs")
#pragma comment(linker, "/export:mixerMessage=winmmbase.mixerMessage")
#pragma comment(linker, "/export:mixerOpen=winmmbase.mixerOpen")
#pragma comment(linker, "/export:mixerSetControlDetails=winmmbase.mixerSetControlDetails")
#pragma comment(linker, "/export:mmDrvInstall=winmmbase.mmDrvInstall")
#pragma comment(linker, "/export:mmGetCurrentTask=winmmbase.mmGetCurrentTask")
#pragma comment(linker, "/export:mmTaskBlock=winmmbase.mmTaskBlock")
#pragma comment(linker, "/export:mmTaskCreate=winmmbase.mmTaskCreate")
#pragma comment(linker, "/export:mmTaskSignal=winmmbase.mmTaskSignal")
#pragma comment(linker, "/export:mmTaskYield=winmmbase.mmTaskYield")
#pragma comment(linker, "/export:mmioAdvance=winmmbase.mmioAdvance")
#pragma comment(linker, "/export:mmioAscend=winmmbase.mmioAscend")
#pragma comment(linker, "/export:mmioClose=winmmbase.mmioClose")
#pragma comment(linker, "/export:mmioCreateChunk=winmmbase.mmioCreateChunk")
#pragma comment(linker, "/export:mmioDescend=winmmbase.mmioDescend")
#pragma comment(linker, "/export:mmioFlush=winmmbase.mmioFlush")
#pragma comment(linker, "/export:mmioGetInfo=winmmbase.mmioGetInfo")
#pragma comment(linker, "/export:mmioInstallIOProcA=winmmbase.mmioInstallIOProcA")
#pragma comment(linker, "/export:mmioInstallIOProcW=winmmbase.mmioInstallIOProcW")
#pragma comment(linker, "/export:mmioOpenA=winmmbase.mmioOpenA")
#pragma comment(linker, "/export:mmioOpenW=winmmbase.mmioOpenW")
#pragma comment(linker, "/export:mmioRead=winmmbase.mmioRead")
#pragma comment(linker, "/export:mmioRenameA=winmmbase.mmioRenameA")
#pragma comment(linker, "/export:mmioRenameW=winmmbase.mmioRenameW")
#pragma comment(linker, "/export:mmioSeek=winmmbase.mmioSeek")
#pragma comment(linker, "/export:mmioSendMessage=winmmbase.mmioSendMessage")
#pragma comment(linker, "/export:mmioSetBuffer=winmmbase.mmioSetBuffer")
#pragma comment(linker, "/export:mmioSetInfo=winmmbase.mmioSetInfo")
#pragma comment(linker, "/export:mmioStringToFOURCCA=winmmbase.mmioStringToFOURCCA")
#pragma comment(linker, "/export:mmioStringToFOURCCW=winmmbase.mmioStringToFOURCCW")
#pragma comment(linker, "/export:mmioWrite=winmmbase.mmioWrite")
#pragma comment(linker, "/export:waveInAddBuffer=winmmbase.waveInAddBuffer")
#pragma comment(linker, "/export:waveInClose=winmmbase.waveInClose")
#pragma comment(linker, "/export:waveInGetDevCapsA=winmmbase.waveInGetDevCapsA")
#pragma comment(linker, "/export:waveInGetDevCapsW=winmmbase.waveInGetDevCapsW")
#pragma comment(linker, "/export:waveInGetErrorTextA=winmmbase.waveInGetErrorTextA")
#pragma comment(linker, "/export:waveInGetErrorTextW=winmmbase.waveInGetErrorTextW")
#pragma comment(linker, "/export:waveInGetID=winmmbase.waveInGetID")
#pragma comment(linker, "/export:waveInGetNumDevs=winmmbase.waveInGetNumDevs")
#pragma comment(linker, "/export:waveInGetPosition=winmmbase.waveInGetPosition")
#pragma comment(linker, "/export:waveInMessage=winmmbase.waveInMessage")
#pragma comment(linker, "/export:waveInOpen=winmmbase.waveInOpen")
#pragma comment(linker, "/export:waveInPrepareHeader=winmmbase.waveInPrepareHeader")
#pragma comment(linker, "/export:waveInReset=winmmbase.waveInReset")
#pragma comment(linker, "/export:waveInStart=winmmbase.waveInStart")
#pragma comment(linker, "/export:waveInStop=winmmbase.waveInStop")
#pragma comment(linker, "/export:waveInUnprepareHeader=winmmbase.waveInUnprepareHeader")
#pragma comment(linker, "/export:waveOutBreakLoop=winmmbase.waveOutBreakLoop")
#pragma comment(linker, "/export:waveOutClose=winmmbase.waveOutClose")
#pragma comment(linker, "/export:waveOutGetDevCapsA=winmmbase.waveOutGetDevCapsA")
#pragma comment(linker, "/export:waveOutGetDevCapsW=winmmbase.waveOutGetDevCapsW")
#pragma comment(linker, "/export:waveOutGetErrorTextA=winmmbase.waveOutGetErrorTextA")
#pragma comment(linker, "/export:waveOutGetErrorTextW=winmmbase.waveOutGetErrorTextW")
#pragma comment(linker, "/export:waveOutGetID=winmmbase.waveOutGetID")
#pragma comment(linker, "/export:waveOutGetNumDevs=winmmbase.waveOutGetNumDevs")
#pragma comment(linker, "/export:waveOutGetPitch=winmmbase.waveOutGetPitch")
#pragma comment(linker, "/export:waveOutGetPlaybackRate=winmmbase.waveOutGetPlaybackRate")
#pragma comment(linker, "/export:waveOutGetPosition=winmmbase.waveOutGetPosition")
#pragma comment(linker, "/export:waveOutGetVolume=winmmbase.waveOutGetVolume")
#pragma comment(linker, "/export:waveOutMessage=winmmbase.waveOutMessage")
#pragma comment(linker, "/export:waveOutOpen=winmmbase.waveOutOpen")
#pragma comment(linker, "/export:waveOutPause=winmmbase.waveOutPause")
#pragma comment(linker, "/export:waveOutPrepareHeader=winmmbase.waveOutPrepareHeader")
#pragma comment(linker, "/export:waveOutReset=winmmbase.waveOutReset")
#pragma comment(linker, "/export:waveOutRestart=winmmbase.waveOutRestart")
#pragma comment(linker, "/export:waveOutSetPitch=winmmbase.waveOutSetPitch")
#pragma comment(linker, "/export:waveOutSetPlaybackRate=winmmbase.waveOutSetPlaybackRate")
#pragma comment(linker, "/export:waveOutSetVolume=winmmbase.waveOutSetVolume")
#pragma comment(linker, "/export:waveOutUnprepareHeader=winmmbase.waveOutUnprepareHeader")
#pragma comment(linker, "/export:waveOutWrite=winmmbase.waveOutWrite")
#pragma comment(linker, "/export:NotifyCallbackData=_fwd_winmm_0")
#pragma comment(linker, "/export:PlaySound=_fwd_winmm_1")
#pragma comment(linker, "/export:PlaySoundA=_fwd_winmm_2")
#pragma comment(linker, "/export:PlaySoundW=_fwd_winmm_3")
#pragma comment(linker, "/export:WOW32DriverCallback=_fwd_winmm_4")
#pragma comment(linker, "/export:WOW32ResolveMultiMediaHandle=_fwd_winmm_5")
#pragma comment(linker, "/export:WOWAppExit=_fwd_winmm_6")
#pragma comment(linker, "/export:aux32Message=_fwd_winmm_7")
#pragma comment(linker, "/export:joy32Message=_fwd_winmm_8")
#pragma comment(linker, "/export:joyConfigChanged=_fwd_winmm_9")
#pragma comment(linker, "/export:joyGetDevCapsA=_fwd_winmm_10")
#pragma comment(linker, "/export:joyGetDevCapsW=_fwd_winmm_11")
#pragma comment(linker, "/export:joyGetNumDevs=_fwd_winmm_12")
#pragma comment(linker, "/export:joyGetPos=_fwd_winmm_13")
#pragma comment(linker, "/export:joyGetPosEx=_fwd_winmm_14")
#pragma comment(linker, "/export:joyGetThreshold=_fwd_winmm_15")
#pragma comment(linker, "/export:joyReleaseCapture=_fwd_winmm_16")
#pragma comment(linker, "/export:joySetCapture=_fwd_winmm_17")
#pragma comment(linker, "/export:joySetThreshold=_fwd_winmm_18")
#pragma comment(linker, "/export:mci32Message=_fwd_winmm_19")
#pragma comment(linker, "/export:mciDriverNotify=_fwd_winmm_20")
#pragma comment(linker, "/export:mciDriverYield=_fwd_winmm_21")
#pragma comment(linker, "/export:mciExecute=_fwd_winmm_22")
#pragma comment(linker, "/export:mciFreeCommandResource=_fwd_winmm_23")
#pragma comment(linker, "/export:mciGetCreatorTask=_fwd_winmm_24")
#pragma comment(linker, "/export:mciGetDeviceIDA=_fwd_winmm_25")
#pragma comment(linker, "/export:mciGetDeviceIDFromElementIDA=_fwd_winmm_26")
#pragma comment(linker, "/export:mciGetDeviceIDFromElementIDW=_fwd_winmm_27")
#pragma comment(linker, "/export:mciGetDeviceIDW=_fwd_winmm_28")
#pragma comment(linker, "/export:mciGetDriverData=_fwd_winmm_29")
#pragma comment(linker, "/export:mciGetErrorStringA=_fwd_winmm_30")
#pragma comment(linker, "/export:mciGetErrorStringW=_fwd_winmm_31")
#pragma comment(linker, "/export:mciGetYieldProc=_fwd_winmm_32")
#pragma comment(linker, "/export:mciLoadCommandResource=_fwd_winmm_33")
#pragma comment(linker, "/export:mciSendCommandA=_fwd_winmm_34")
#pragma comment(linker, "/export:mciSendCommandW=_fwd_winmm_35")
#pragma comment(linker, "/export:mciSendStringA=_fwd_winmm_36")
#pragma comment(linker, "/export:mciSendStringW=_fwd_winmm_37")
#pragma comment(linker, "/export:mciSetDriverData=_fwd_winmm_38")
#pragma comment(linker, "/export:mciSetYieldProc=_fwd_winmm_39")
#pragma comment(linker, "/export:mid32Message=_fwd_winmm_40")
#pragma comment(linker, "/export:mmsystemGetVersion=_fwd_winmm_41")
#pragma comment(linker, "/export:mod32Message=_fwd_winmm_42")
#pragma comment(linker, "/export:mxd32Message=_fwd_winmm_43")
#pragma comment(linker, "/export:sndPlaySoundA=_fwd_winmm_44")
#pragma comment(linker, "/export:sndPlaySoundW=_fwd_winmm_45")
#pragma comment(linker, "/export:tid32Message=_fwd_winmm_46")
#pragma comment(linker, "/export:timeGetDevCaps=_fwd_winmm_47")
#pragma comment(linker, "/export:timeGetSystemTime=_fwd_winmm_48")
#pragma comment(linker, "/export:timeKillEvent=_fwd_winmm_49")
#pragma comment(linker, "/export:timeSetEvent=_fwd_winmm_50")
#pragma comment(linker, "/export:wid32Message=_fwd_winmm_51")
#pragma comment(linker, "/export:wod32Message=_fwd_winmm_52")

namespace {
using TimeGetTimeFn     = DWORD(WINAPI*)();
using TimeBeginPeriodFn = UINT(WINAPI*)(UINT);
using TimeEndPeriodFn   = UINT(WINAPI*)(UINT);
using CoronaInitFn      = int(WINAPI*)();

constexpr size_t kFwdCount = 53;
const char* const kFwdNames[kFwdCount] = {
    "NotifyCallbackData",
    "PlaySound",
    "PlaySoundA",
    "PlaySoundW",
    "WOW32DriverCallback",
    "WOW32ResolveMultiMediaHandle",
    "WOWAppExit",
    "aux32Message",
    "joy32Message",
    "joyConfigChanged",
    "joyGetDevCapsA",
    "joyGetDevCapsW",
    "joyGetNumDevs",
    "joyGetPos",
    "joyGetPosEx",
    "joyGetThreshold",
    "joyReleaseCapture",
    "joySetCapture",
    "joySetThreshold",
    "mci32Message",
    "mciDriverNotify",
    "mciDriverYield",
    "mciExecute",
    "mciFreeCommandResource",
    "mciGetCreatorTask",
    "mciGetDeviceIDA",
    "mciGetDeviceIDFromElementIDA",
    "mciGetDeviceIDFromElementIDW",
    "mciGetDeviceIDW",
    "mciGetDriverData",
    "mciGetErrorStringA",
    "mciGetErrorStringW",
    "mciGetYieldProc",
    "mciLoadCommandResource",
    "mciSendCommandA",
    "mciSendCommandW",
    "mciSendStringA",
    "mciSendStringW",
    "mciSetDriverData",
    "mciSetYieldProc",
    "mid32Message",
    "mmsystemGetVersion",
    "mod32Message",
    "mxd32Message",
    "sndPlaySoundA",
    "sndPlaySoundW",
    "tid32Message",
    "timeGetDevCaps",
    "timeGetSystemTime",
    "timeKillEvent",
    "timeSetEvent",
    "wid32Message",
    "wod32Message",
};
FARPROC g_fwd_procs[kFwdCount]{};
HMODULE g_self = nullptr;
std::atomic<HMODULE> g_real_winmm{nullptr};
std::atomic<TimeGetTimeFn> g_real_timeGetTime{nullptr};
std::atomic<TimeBeginPeriodFn> g_real_timeBeginPeriod{nullptr};
std::atomic<TimeEndPeriodFn> g_real_timeEndPeriod{nullptr};
std::atomic<bool> g_corona_booted{false};

bool is_current_thread_holding_loader_lock() noexcept {
    __try {
        const auto peb = static_cast<uintptr_t>(__readfsdword(0x30u));
        if (!peb) return false;
        const auto* cs = *reinterpret_cast<const CRITICAL_SECTION* const*>(peb + 0xA0u);
        if (!cs) return false;
        const auto cur_tid = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(GetCurrentThreadId()));
        return cs->OwningThread == cur_tid;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

HMODULE ensure_real_winmm() noexcept {
    HMODULE mod = g_real_winmm.load(std::memory_order_acquire);
    if (mod) return mod;
    wchar_t real_path[MAX_PATH + 32]{};
    const UINT n = GetSystemDirectoryW(real_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) return nullptr;
    size_t pos = n;
    if (real_path[pos - 1] != L'\\') real_path[pos++] = L'\\';
    constexpr wchar_t kWinmm[] = L"winmm.dll";
    std::wmemcpy(real_path + pos, kWinmm, sizeof(kWinmm) / sizeof(wchar_t));
    HMODULE loaded = LoadLibraryW(real_path);
    if (!loaded) return nullptr;
    g_real_timeGetTime.store(reinterpret_cast<TimeGetTimeFn>(GetProcAddress(loaded, "timeGetTime")), std::memory_order_release);
    g_real_timeBeginPeriod.store(reinterpret_cast<TimeBeginPeriodFn>(GetProcAddress(loaded, "timeBeginPeriod")), std::memory_order_release);
    g_real_timeEndPeriod.store(reinterpret_cast<TimeEndPeriodFn>(GetProcAddress(loaded, "timeEndPeriod")), std::memory_order_release);
    for (size_t i = 0; i < kFwdCount; ++i) {
        g_fwd_procs[i] = GetProcAddress(loaded, kFwdNames[i]);
    }
    HMODULE expected = nullptr;
    if (!g_real_winmm.compare_exchange_strong(expected, loaded, std::memory_order_acq_rel)) return expected;
    return loaded;
}

FARPROC __stdcall resolve_fwd(size_t idx) noexcept {
    ensure_real_winmm();
    return idx < kFwdCount ? g_fwd_procs[idx] : nullptr;
}

bool is_ra3_112_process() noexcept {
    wchar_t exe[MAX_PATH + 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const wchar_t* base = exe;
    for (DWORD i = 0; i < len; ++i) {
        if (exe[i] == L'\\' || exe[i] == L'/') base = exe + i + 1;
    }
    if (_wcsicmp(base, L"ra3_1.12.game") == 0) return true;
    // Also accept renamed cracked/60fps RA3 1.12 binaries (e.g. ra3_1.12_60fps.game)
    const size_t blen = std::wcslen(base);
    return (blen >= 13u && _wcsnicmp(base, L"ra3_1.12", 8u) == 0 &&
            _wcsicmp(base + blen - 5u, L".game") == 0);
}

void ensure_corona_mt_booted() noexcept {
    if (g_corona_booted.load(std::memory_order_acquire)) return;
    // Never call LoadLibraryW(CoronaMT.dll) or CoronaMT_Initialize() under OS Loader Lock
    // (e.g., if another DLL invokes timeGetTime/timeBeginPeriod inside its DllMain).
    // Defer cleanly to the next call outside Loader Lock!
    if (is_current_thread_holding_loader_lock()) return;
    bool expected = false;
    if (!g_corona_booted.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) return;
    if (!is_ra3_112_process()) return;
    wchar_t core_dll[MAX_PATH + 32]{};
    const DWORD len = GetModuleFileNameW(g_self, core_dll, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    DWORD slash = len;
    for (DWORD i = len; i > 0; --i) {
        if (core_dll[i - 1] == L'\\' || core_dll[i - 1] == L'/') {
            slash = i;
            break;
        }
    }
    if (slash == len || slash + 16 >= MAX_PATH + 32) return;
    constexpr wchar_t kCore[] = L"CoronaMT.dll";
    std::wmemcpy(core_dll + slash, kCore, sizeof(kCore) / sizeof(wchar_t));
    HMODULE h_mt = LoadLibraryW(core_dll);
    if (!h_mt) return;
    if (auto init_fn = reinterpret_cast<CoronaInitFn>(GetProcAddress(h_mt, "CoronaMT_Initialize"))) {
        init_fn();
    }
}
} // namespace

extern "C" {
DWORD WINAPI proxy_timeGetTime() {
    ensure_real_winmm();
    ensure_corona_mt_booted();
    if (auto fn = g_real_timeGetTime.load(std::memory_order_acquire)) return fn();
    return GetTickCount();
}
UINT WINAPI proxy_timeBeginPeriod(UINT uPeriod) {
    ensure_real_winmm();
    ensure_corona_mt_booted();
    if (auto fn = g_real_timeBeginPeriod.load(std::memory_order_acquire)) return fn(uPeriod);
    return 0;
}
UINT WINAPI proxy_timeEndPeriod(UINT uPeriod) {
    ensure_real_winmm();
    if (auto fn = g_real_timeEndPeriod.load(std::memory_order_acquire)) return fn(uPeriod);
    return 0;
}

#define DEFINE_FWD_THUNK(IDX) __declspec(naked) void __cdecl fwd_winmm_##IDX() { \
    __asm { mov eax, dword ptr [g_fwd_procs + (IDX) * 4] } \
    __asm { test eax, eax } \
    __asm { jnz ready_##IDX } \
    __asm { push IDX } \
    __asm { call resolve_fwd } \
    __asm { test eax, eax } \
    __asm { jz missing_##IDX } \
    __asm { ready_##IDX: jmp eax } \
    __asm { missing_##IDX: xor eax, eax } \
    __asm { ret } \
}
DEFINE_FWD_THUNK(0)
DEFINE_FWD_THUNK(1)
DEFINE_FWD_THUNK(2)
DEFINE_FWD_THUNK(3)
DEFINE_FWD_THUNK(4)
DEFINE_FWD_THUNK(5)
DEFINE_FWD_THUNK(6)
DEFINE_FWD_THUNK(7)
DEFINE_FWD_THUNK(8)
DEFINE_FWD_THUNK(9)
DEFINE_FWD_THUNK(10)
DEFINE_FWD_THUNK(11)
DEFINE_FWD_THUNK(12)
DEFINE_FWD_THUNK(13)
DEFINE_FWD_THUNK(14)
DEFINE_FWD_THUNK(15)
DEFINE_FWD_THUNK(16)
DEFINE_FWD_THUNK(17)
DEFINE_FWD_THUNK(18)
DEFINE_FWD_THUNK(19)
DEFINE_FWD_THUNK(20)
DEFINE_FWD_THUNK(21)
DEFINE_FWD_THUNK(22)
DEFINE_FWD_THUNK(23)
DEFINE_FWD_THUNK(24)
DEFINE_FWD_THUNK(25)
DEFINE_FWD_THUNK(26)
DEFINE_FWD_THUNK(27)
DEFINE_FWD_THUNK(28)
DEFINE_FWD_THUNK(29)
DEFINE_FWD_THUNK(30)
DEFINE_FWD_THUNK(31)
DEFINE_FWD_THUNK(32)
DEFINE_FWD_THUNK(33)
DEFINE_FWD_THUNK(34)
DEFINE_FWD_THUNK(35)
DEFINE_FWD_THUNK(36)
DEFINE_FWD_THUNK(37)
DEFINE_FWD_THUNK(38)
DEFINE_FWD_THUNK(39)
DEFINE_FWD_THUNK(40)
DEFINE_FWD_THUNK(41)
DEFINE_FWD_THUNK(42)
DEFINE_FWD_THUNK(43)
DEFINE_FWD_THUNK(44)
DEFINE_FWD_THUNK(45)
DEFINE_FWD_THUNK(46)
DEFINE_FWD_THUNK(47)
DEFINE_FWD_THUNK(48)
DEFINE_FWD_THUNK(49)
DEFINE_FWD_THUNK(50)
DEFINE_FWD_THUNK(51)
DEFINE_FWD_THUNK(52)
} // extern "C"

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
