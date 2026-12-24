#include <cstdio>
#include <cstdlib>
#include <windows.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (gle=%lu)\n",                            \
                         __FILE__, __LINE__, #cond, GetLastError());                        \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

int main() {
    std::printf("=== CoronaMT Drop-In Proxy (winmm.dll + CoronaMT.dll) Live Load Test ===\n");

    HMODULE h_winmm = LoadLibraryW(L"winmm.dll");
    CHECK(h_winmm != nullptr);

    using TimeGetTimeFn = DWORD(WINAPI*)();
    using TimeBeginFn   = UINT(WINAPI*)(UINT);
    using TimeEndFn     = UINT(WINAPI*)(UINT);
    using WaveDevsFn    = UINT(WINAPI*)();

    auto p_tgt = reinterpret_cast<TimeGetTimeFn>(GetProcAddress(h_winmm, "timeGetTime"));
    auto p_tbp = reinterpret_cast<TimeBeginFn>(GetProcAddress(h_winmm, "timeBeginPeriod"));
    auto p_tep = reinterpret_cast<TimeEndFn>(GetProcAddress(h_winmm, "timeEndPeriod"));
    auto p_wav = reinterpret_cast<WaveDevsFn>(GetProcAddress(h_winmm, "waveOutGetNumDevs"));

    CHECK(p_tgt != nullptr);
    CHECK(p_tbp != nullptr);
    CHECK(p_tep != nullptr);
    CHECK(p_wav != nullptr);

    CHECK(p_tbp(1) == 0);
    const DWORD t0 = p_tgt();
    Sleep(5);
    const DWORD t1 = p_tgt();
    CHECK(t1 >= t0);
    CHECK(p_tep(1) == 0);
    (void)p_wav(); // Must forward cleanly to winmmbase.dll without crash!

    // Also load CoronaMT.dll directly and verify exported C API + non-RA3 safe skip!
    HMODULE h_mt = LoadLibraryW(L"CoronaMT.dll");
    CHECK(h_mt != nullptr);
    using InitFn = int(WINAPI*)();
    using ShutFn = void(WINAPI*)();
    auto p_init = reinterpret_cast<InitFn>(GetProcAddress(h_mt, "CoronaMT_Initialize"));
    auto p_shut = reinterpret_cast<ShutFn>(GetProcAddress(h_mt, "CoronaMT_Shutdown"));
    CHECK(p_init != nullptr);
    CHECK(p_shut != nullptr);

    // Must safely return 0 (skip hooking) because host exe is test_winmm_proxy.exe, not ra3_1.12.game!
    CHECK(p_init() == 0);
    p_shut();

    FreeLibrary(h_mt);
    FreeLibrary(h_winmm);
    std::printf("  [PASS] winmm.dll proxy forwards cleanly & CoronaMT.dll safely skips non-RA3 host\n");
    return 0;
}
