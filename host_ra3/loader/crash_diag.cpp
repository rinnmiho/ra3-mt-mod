#include "host_ra3/loader/crash_diag.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace corona::host {

namespace {

constexpr uint32_t kMaxEbpFrames = 6u;
constexpr uint32_t kMaxScanFrames = 12u;
constexpr uint32_t kScanDwords = 192u; // 768 bytes above ESP
constexpr uint32_t kRawStackWords = 8u;

const char* base_filename(const char* path) noexcept {
    if (!path || !*path) return "unknown";
    const char* last = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '\\' || *p == '/') last = p + 1;
    }
    return (*last) ? last : path;
}

bool is_exec_protect(DWORD prot) noexcept {
    const DWORD base = prot & 0xFFu;
    return base == PAGE_EXECUTE || base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

bool safe_read_u32(uintptr_t addr, uint32_t* out) noexcept {
    if (addr < 0x10000u || (addr & 3u) != 0u) return false;
    __try {
        *out = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safe_read_bytes(uintptr_t addr, uint8_t* dst, size_t n) noexcept {
    if (addr < 0x10000u) return false;
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Verify that [ret_addr - 2 .. ret_addr - 6] looks like a real x86 CALL instruction
// so raw stack scanning penetrates FPO (/Oy) frames without flooding false pointers.
bool looks_like_call_return_site(uintptr_t ret_addr) noexcept {
    if (ret_addr < 0x10010u) return false;
    uint8_t b[7]{};
    if (!safe_read_bytes(ret_addr - 7u, b, 7u)) return false;
    // b[6] = [ret-1], b[5] = [ret-2], b[4] = [ret-3], b[3] = [ret-4], b[2] = [ret-5], b[1] = [ret-6], b[0] = [ret-7]
    // E8 rel32 (5 bytes): [ret-5] == 0xE8
    if (b[2] == 0xE8u) return true;
    // FF /2 indirect calls:
    //   2-byte: FF D0..D7 (call reg) or FF 10..17 (call [reg], mod=00 rm!=4,5) -> [ret-2]==0xFF, (b[6] & 0x38)==0x10
    if (b[5] == 0xFFu && (b[6] & 0x38u) == 0x10u) return true;
    //   3-byte: FF 50..57 disp8 (call [reg+disp8]) or FF 14 sib -> [ret-3]==0xFF, (b[5] & 0x38)==0x10
    if (b[4] == 0xFFu && (b[5] & 0x38u) == 0x10u) return true;
    //   4-byte: FF 54 sib disp8 -> [ret-4]==0xFF, (b[4] & 0x38)==0x10
    if (b[3] == 0xFFu && (b[4] & 0x38u) == 0x10u) return true;
    //   6-byte: FF 15 disp32 (call dword ptr [IAT]) or FF 90..97 disp32 -> [ret-6]==0xFF, (b[2] & 0x38)==0x10
    if (b[1] == 0xFFu && (b[2] & 0x38u) == 0x10u) return true;
    //   7-byte: FF 94 sib disp32 -> [ret-7]==0xFF, (b[1] & 0x38)==0x10
    if (b[0] == 0xFFu && (b[1] & 0x38u) == 0x10u) return true;
    return false;
}

bool resolve_code_addr(uintptr_t addr, char* mod_out, size_t mod_cap, uint32_t* rva_out) noexcept {
    if (addr < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT || !is_exec_protect(mbi.Protect)) return false;

    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(addr), &mod) || !mod) {
        return false;
    }
    char full[MAX_PATH]{};
    if (GetModuleFileNameA(mod, full, MAX_PATH) == 0) {
        std::snprintf(mod_out, mod_cap, "0x%08X", static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mod)));
    } else {
        std::snprintf(mod_out, mod_cap, "%s", base_filename(full));
    }
    *rva_out = static_cast<uint32_t>(addr - reinterpret_cast<uintptr_t>(mod));
    return true;
}

void append_fmt(char* buf, size_t cap, size_t& pos, const char* fmt, ...) noexcept {
    if (pos + 1u >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        const size_t avail = cap - pos - 1u;
        pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
    }
}

void append_timestamp_prefix(char* buf, size_t cap, size_t& pos) noexcept {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    append_fmt(buf, cap, pos, "[%02u:%02u:%02u.%03u] ",
               static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute),
               static_cast<unsigned>(st.wSecond), static_cast<unsigned>(st.wMilliseconds));
}

} // namespace

size_t format_crash_diagnostics(const EXCEPTION_POINTERS* ep,
                                const CrashRuntimeSnapshot& snap,
                                char* out_buf,
                                size_t out_cap) noexcept {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord || !out_buf || out_cap < 64u) {
        return 0u;
    }

    size_t pos = 0u;
    out_buf[0] = '\0';

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const auto* ctx = ep->ContextRecord;
    const uintptr_t eip = static_cast<uintptr_t>(ctx->Eip);
    const uintptr_t esp = static_cast<uintptr_t>(ctx->Esp);
    const uintptr_t ebp = static_cast<uintptr_t>(ctx->Ebp);
    const uint32_t rw = (ep->ExceptionRecord->NumberParameters >= 1)
        ? static_cast<uint32_t>(ep->ExceptionRecord->ExceptionInformation[0]) : 0u;
    const uint32_t fault = (ep->ExceptionRecord->NumberParameters >= 2)
        ? static_cast<uint32_t>(ep->ExceptionRecord->ExceptionInformation[1]) : 0u;

    char eip_mod[96] = "unknown";
    uint32_t eip_rva = 0u;
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(eip), &mod) && mod) {
        char full[MAX_PATH]{};
        if (GetModuleFileNameA(mod, full, MAX_PATH) > 0) {
            std::snprintf(eip_mod, sizeof(eip_mod), "%s", base_filename(full));
        }
        eip_rva = static_cast<uint32_t>(eip - reinterpret_cast<uintptr_t>(mod));
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    uint32_t va_free_mb = 0u;
    uint32_t va_total_mb = 0u;
    if (GlobalMemoryStatusEx(&ms)) {
        va_free_mb = static_cast<uint32_t>(ms.ullAvailVirtual / (1024ull * 1024ull));
        va_total_mb = static_cast<uint32_t>(ms.ullTotalVirtual / (1024ull * 1024ull));
    }

    // Line 1: Core crash summary + 32-bit VA headroom
    append_timestamp_prefix(out_buf, out_cap, pos);
    append_fmt(out_buf, out_cap, pos,
        "CRASH VEH: code=0x%08lX eip=0x%08X mod=%s+0x%08X rw=%u fault=0x%08X tid=%lu va_free=%uMB/%uMB\r\n",
        code, static_cast<uint32_t>(eip), eip_mod, eip_rva, rw, fault,
        static_cast<unsigned long>(GetCurrentThreadId()), va_free_mb, va_total_mb);

    // Line 2: Full GP registers + raw top-of-stack DWORDs
    append_timestamp_prefix(out_buf, out_cap, pos);
    append_fmt(out_buf, out_cap, pos,
        "CRASH REGS: eax=0x%08X ebx=0x%08X ecx=0x%08X edx=0x%08X esi=0x%08X edi=0x%08X ebp=0x%08X esp=0x%08X | sp[0..7]=",
        static_cast<uint32_t>(ctx->Eax), static_cast<uint32_t>(ctx->Ebx),
        static_cast<uint32_t>(ctx->Ecx), static_cast<uint32_t>(ctx->Edx),
        static_cast<uint32_t>(ctx->Esi), static_cast<uint32_t>(ctx->Edi),
        static_cast<uint32_t>(ebp), static_cast<uint32_t>(esp));
    for (uint32_t i = 0u; i < kRawStackWords; ++i) {
        uint32_t val = 0u;
        if (safe_read_u32(esp + static_cast<uintptr_t>(i) * 4u, &val)) {
            append_fmt(out_buf, out_cap, pos, "%s0x%08X", (i == 0u ? "" : " "), val);
        } else {
            append_fmt(out_buf, out_cap, pos, "%s<unreadable>", (i == 0u ? "" : " "));
            break;
        }
    }
    append_fmt(out_buf, out_cap, pos, "\r\n");

    // Line 3: Dual-mode call stack recovery (EBP chain + FPO-penetrating CALL-site stack scan)
    append_timestamp_prefix(out_buf, out_cap, pos);
    append_fmt(out_buf, out_cap, pos, "CRASH TRACE: #0 %s+0x%08X", eip_mod, eip_rva);

    uintptr_t recorded[kMaxEbpFrames + kMaxScanFrames + 1u]{};
    uint32_t rec_n = 0u;
    recorded[rec_n++] = eip;

    // 3a. EBP frame chain walk
    uintptr_t cur_ebp = ebp;
    for (uint32_t f = 0u; f < kMaxEbpFrames && cur_ebp >= esp; ++f) {
        uint32_t next_ebp = 0u;
        uint32_t ret_addr = 0u;
        if (!safe_read_u32(cur_ebp, &next_ebp) || !safe_read_u32(cur_ebp + 4u, &ret_addr)) break;
        char fmod[96]{};
        uint32_t frva = 0u;
        if (resolve_code_addr(ret_addr, fmod, sizeof(fmod), &frva)) {
            append_fmt(out_buf, out_cap, pos, " <- ebp:%s+0x%08X", fmod, frva);
            if (rec_n < (kMaxEbpFrames + kMaxScanFrames + 1u)) recorded[rec_n++] = ret_addr;
        }
        if (next_ebp <= cur_ebp || (next_ebp - cur_ebp) > 0x100000u) break;
        cur_ebp = next_ebp;
    }

    // 3b. FPO-safe CALL-site stack scan (catches callers even when RA3 omits frame pointers)
    uint32_t scanned_hits = 0u;
    for (uint32_t i = 0u; i < kScanDwords && scanned_hits < kMaxScanFrames; ++i) {
        uint32_t cand = 0u;
        if (!safe_read_u32(esp + static_cast<uintptr_t>(i) * 4u, &cand)) break;
        bool dup = false;
        for (uint32_t k = 0u; k < rec_n; ++k) {
            if (recorded[k] == cand) { dup = true; break; }
        }
        if (dup) continue;
        char fmod[96]{};
        uint32_t frva = 0u;
        if (resolve_code_addr(cand, fmod, sizeof(fmod), &frva) && looks_like_call_return_site(cand)) {
            append_fmt(out_buf, out_cap, pos, " <- sp+%X:%s+0x%08X", i * 4u, fmod, frva);
            if (rec_n < (kMaxEbpFrames + kMaxScanFrames + 1u)) recorded[rec_n++] = cand;
            ++scanned_hits;
        }
    }
    append_fmt(out_buf, out_cap, pos, "\r\n");

    // Line 4: Runtime state snapshot
    append_timestamp_prefix(out_buf, out_cap, pos);
    append_fmt(out_buf, out_cap, pos,
        "CRASH STATE: d3d9=%s(%uKB) fps=%.1f gpu_vb_peak=%u gpu_vb_capped=%llu part_peak=%u input_ev=%llu\r\n",
        snap.d3d9_name ? snap.d3d9_name : "unknown",
        snap.d3d9_size_kb,
        static_cast<double>(snap.live_fps),
        snap.gpu_vb_peak,
        static_cast<unsigned long long>(snap.gpu_vb_capped),
        snap.part_active_peak,
        static_cast<unsigned long long>(snap.input_events));

    return pos;
}

void append_crash_log_raw(const wchar_t* dll_dir_w, const char* text, size_t len) noexcept {
    if (!dll_dir_w || !*dll_dir_w || !text || len == 0u) return;
    wchar_t path[MAX_PATH + 32]{};
    const int n = std::swprintf(path, MAX_PATH + 32, L"%ls\\CoronaMT.log", dll_dir_w);
    if (n <= 0) return;
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0u;
    WriteFile(h, text, static_cast<DWORD>(len), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
}

} // namespace corona::host
