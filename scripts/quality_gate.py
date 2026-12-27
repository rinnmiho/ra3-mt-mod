import os, re, sys, subprocess
from collections import defaultdict

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MAX_LINES = 800

def check_line_limits():
    failures = []
    checked = 0
    for sub in ("core", "host_ra3", "tests"):
        for dp, _, fns in os.walk(os.path.join(ROOT, sub)):
            for fn in fns:
                if not fn.endswith((".h", ".hpp", ".c", ".cpp")):
                    continue
                p = os.path.join(dp, fn)
                lines = sum(1 for _ in open(p, "r", encoding="utf-8", errors="ignore"))
                checked += 1
                if lines > MAX_LINES:
                    failures.append(f"{os.path.relpath(p, ROOT)}: {lines} lines > {MAX_LINES}")
    print(f"[Gate 1] File length <= {MAX_LINES} lines: checked {checked} files, {len(failures)} failures")
    return failures

def check_include_dag_and_core_isolation():
    rx_inc = re.compile(r'^\s*#include\s+"([^"]+)"')
    graph = defaultdict(set)
    failures = []

    for sub in ("core", "host_ra3"):
        for dp, _, fns in os.walk(os.path.join(ROOT, sub)):
            for fn in fns:
                if not fn.endswith((".hpp", ".cpp")):
                    continue
                p = os.path.join(dp, fn)
                rel = os.path.relpath(p, ROOT).replace("\\", "/")
                txt = open(p, "r", encoding="utf-8", errors="ignore").read()
                for line in txt.splitlines():
                    m = rx_inc.match(line)
                    if m:
                        inc = m.group(1).replace("\\", "/")
                        graph[rel].add(inc)
                        # Route-C isolation: core/ MUST NEVER include host_ra3/!
                        if rel.startswith("core/") and inc.startswith("host_ra3/"):
                            failures.append(f"ISOLATION VIOLATION: {rel} includes {inc}")
                # Route-C isolation: core/ MUST NEVER reference hardcoded RA3 addresses or Detour APIs!
                if rel.startswith("core/"):
                    for bad in ("0x00416720", "0x006027D0", "0x004F81F0", "DetourAttach", "EnhancerCorona"):
                        if bad in txt:
                            failures.append(f"CORE CONTAMINATION: {rel} references {bad}")

    # Cycle detection (DFS 3-color)
    color = {}
    def dfs(u, stack):
        color[u] = 1
        for v in graph.get(u, ()):
            c = color.get(v, 0)
            if c == 1:
                failures.append(f"INCLUDE CYCLE: {' -> '.join(stack + [v])}")
            elif c == 0 and v in graph:
                dfs(v, stack + [v])
        color[u] = 2

    for node in list(graph.keys()):
        if color.get(node, 0) == 0:
            dfs(node, [node])

    print(f"[Gate 2] DAG 0-cycle & Route-C core isolation: {len(failures)} failures")
    return failures

def check_simd_and_pe(build_x86_dir):
    failures = []
    dll_mt = os.path.join(build_x86_dir, "CoronaMT.dll")
    dll_winmm = os.path.join(build_x86_dir, "winmm.dll")
    lib_core = os.path.join(build_x86_dir, "corona_core.lib")

    for p in (dll_mt, dll_winmm, lib_core):
        if not os.path.exists(p):
            failures.append(f"MISSING ARTIFACT: {p}")
    if failures:
        return failures

    # Find dumpbin.exe directly (avoids cmd /c nested quote-stripping issues!)
    dumpbin = None
    msvc_root = r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC"
    for dp, _, fns in os.walk(msvc_root):
        if "dumpbin.exe" in fns and "Hostx86\\x86" in dp:
            dumpbin = os.path.join(dp, "dumpbin.exe")
            break
    if not dumpbin:
        failures.append("dumpbin.exe not found in VS 2022 BuildTools")
        return failures

    # 1. Verify AVX2 vector instructions actually landed in compiled corona_core.lib!
    res = subprocess.run([dumpbin, "/disasm", lib_core], capture_output=True, text=True, errors="ignore")
    avx_hits = len(re.findall(r'\b(vmulps|vaddps|vsubps|vcmpps|vpor|vpcmpgtw|vpacksswb|vpermq|vmovups|vmovaps)\b', res.stdout))
    print(f"[Gate 3] Disassembly AVX2 verification in corona_core.lib: {avx_hits} AVX2 instructions landed")
    if avx_hits < 15:
        failures.append(f"AVX2 instructions too low ({avx_hits}) — check /arch:AVX2 codegen!")

    # 2. Verify winmm.dll exports timeGetTime/timeBeginPeriod/timeEndPeriod and CoronaMT.dll exports CoronaMT_Initialize
    res_w = subprocess.run([dumpbin, "/exports", dll_winmm], capture_output=True, text=True, errors="ignore")
    for sym in ("timeGetTime", "timeBeginPeriod", "timeEndPeriod", "waveOutOpen"):
        if sym not in res_w.stdout:
            failures.append(f"winmm.dll missing export: {sym}")

    res_m = subprocess.run([dumpbin, "/exports", dll_mt], capture_output=True, text=True, errors="ignore")
    for sym in ("CoronaMT_Initialize", "CoronaMT_Shutdown", "CoronaMT_DumpDiagnostics"):
        if sym not in res_m.stdout:
            failures.append(f"CoronaMT.dll missing export: {sym}")

    # 3. Verify CoronaMT.dll does NOT import kernel32!WaitOnAddress (must resolve dynamically from kernelbase.dll)
    res_i = subprocess.run([dumpbin, "/imports", dll_mt], capture_output=True, text=True, errors="ignore")
    if "WaitOnAddress" in res_i.stdout:
        failures.append("CoronaMT.dll statically imports WaitOnAddress instead of kernelbase.dll dynamic resolution")
    if "VCRUNTIME" in res_i.stdout or "MSVCP140" in res_i.stdout:
        failures.append("CoronaMT.dll dynamically links MSVC runtime instead of static /MT")

    print(f"[Gate 4] PE Exports/Imports security & proxy check: {len(failures)} failures")
    return failures

def check_ra3_binary_prologues():
    import struct
    ra3_path = r"B:\Red Alert 3\Data\ra3_1.12.game"
    if not os.path.exists(ra3_path):
        print("[Gate 5] SKIP: ra3_1.12.game not present at default path")
        return []
    raw = open(ra3_path, "rb").read()
    pe = struct.unpack_from("<I", raw, 0x3C)[0]
    ts = struct.unpack_from("<I", raw, pe + 8)[0]
    nsec = struct.unpack_from("<H", raw, pe + 6)[0]
    opt = pe + 24
    opt_sz = struct.unpack_from("<H", raw, pe + 20)[0]
    img_base = struct.unpack_from("<I", raw, opt + 28)[0]
    size_img = struct.unpack_from("<I", raw, opt + 56)[0]
    img = bytearray(size_img)
    for i in range(nsec):
        s = opt + opt_sz + i * 40
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", raw, s + 8)
        n = min(rsize, size_img - vaddr)
        if n > 0:
            img[vaddr:vaddr+n] = raw[rptr:rptr+n]

    failures = []
    if ts != 0x4A53BB67:
        failures.append(f"ra3_1.12.game PE timestamp 0x{ts:08X} != expected 0x4A53BB67")

    expected_sites = [
        ("lite_alloc",        0x00416720, bytes([0x56, 0x57, 0x8B, 0x3D, 0x98, 0x75, 0xCD, 0x00])),
        ("lite_alloc_aligned",0x004167A0, bytes([0x56, 0x57, 0x8B, 0x3D, 0x98, 0x75, 0xCD, 0x00])),
        ("lite_free",         0x00416830, bytes([0xA1, 0x98, 0x75, 0xCD, 0x00])),
        ("lite_msize",        0x00416880, bytes([0xA1, 0x98, 0x75, 0xCD, 0x00])),
        ("lite_free_cs",      0x00416C70, bytes([0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x1C])),
        ("ea_gen_free",       0x00A6DDE0, bytes([0x56, 0x57, 0x8B, 0xF9, 0x8B, 0xB7, 0xE8, 0x04, 0x00, 0x00])),
        ("ea_gen_chunksize",  0x00A6D2A0, bytes([0x56, 0x8B, 0xB1, 0xE8, 0x04, 0x00, 0x00])),
        ("ea_gen_usablesize", 0x00A6D230, bytes([0x56, 0x8B, 0xB1, 0xE8, 0x04, 0x00, 0x00])),
        ("GameEngine::update",0x006027D0, bytes([0x51, 0x53, 0x56, 0x8B, 0xF1])),
        ("GameEngine::phase", 0x00616130, bytes([0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x10])),
        ("GameLogic::phase",  0x004F81F0, bytes([0x83, 0xEC, 0x2C, 0x53, 0x55, 0x56])),
        ("PartitionMgr::upd", 0x00994E50, bytes([0x83, 0xEC, 0x0C, 0x56, 0x57, 0x8B, 0xF9])),
        ("CollisionGrid::upd",0x00998880, bytes([0x83, 0xEC, 0x4C, 0x53, 0x55, 0x56])),
        ("Drawable::update",  0x0053A730, bytes([0x83, 0xEC, 0x18, 0x80, 0x7C, 0x24, 0x1C, 0x00])),
        ("W3DView::buildCam", 0x005EB2F0, bytes([0x83, 0xEC, 0x3C, 0x0F, 0x57, 0xC0])),
        ("D3D9::beginScene",  0x009CCF40, bytes([0x83, 0xEC, 0x30, 0x56, 0x8B, 0xF1])),
        ("D3D9::flushEndSc",  0x009CC6E0, bytes([0x56, 0x8B, 0xF1, 0x8B, 0x06, 0x8B, 0x50, 0x10])),
        ("LightMgr::addPt",   0x009AFB80, bytes([0x83, 0xEC, 0x3C, 0x8B, 0x51, 0x58])),
        ("LightMgr::colAABB", 0x009B1CF0, bytes([0x81, 0xEC, 0xE8, 0x00, 0x00, 0x00])),
        ("LightMgr::colSph",  0x009B1EB0, bytes([0x81, 0xEC, 0xE8, 0x00, 0x00, 0x00])),
        ("FXParticle::bucket",0x005BF050, bytes([0x83, 0xEC, 0x08, 0x53, 0x55, 0x57])),
        ("FXParticle::addSys",0x006CAA60, bytes([0x51, 0x8B, 0x44, 0x24, 0x08])),
        ("FXParticle::remSys",0x006C7A90, bytes([0x53, 0x8B, 0x5C, 0x24, 0x08])),
        ("FXParticle::create",0x006D1DC0, bytes([0x57, 0x8B, 0xF9, 0x8B, 0x4C, 0x24, 0x0C])),
        ("FXParticle::gpuVB", 0x006CB6B0, bytes([0x83, 0xEC, 0x18, 0x53, 0x55, 0x56])),
        ("FXParticle::streak",0x006BDE60, bytes([0x81, 0xEC, 0x88, 0x00, 0x00, 0x00])),
        ("W3DQuad::addObj",   0x009B38C0, bytes([0x56, 0x8B, 0xF1, 0x8B, 0x56, 0x08])),
        ("W3DQuad::remObj",   0x009A8400, bytes([0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x04])),
        ("W3DScene::remObj",  0x009AD2C0, bytes([0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C])),
        ("W3DQuad::collect",  0x009B5FC0, bytes([0x53, 0x55, 0x56, 0x57, 0x8B, 0xF9])),
        ("W3DSkin::bones",    0x0099E560, bytes([0x53, 0x55, 0x8B, 0x6C, 0x24, 0x10])),
        ("Win32OS::service",  0x004FD2D0, bytes([0x83, 0xEC, 0x1C, 0x56, 0x8B, 0x35, 0x4C, 0x76, 0xBC, 0x00])),
        ("Win32Mouse::poll",  0x004FFEA0, bytes([0x33, 0xC0, 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1])),
        ("Win32Mouse::event", 0x005000E0, bytes([0x8B, 0x44, 0x24, 0x04, 0x83, 0xEC, 0x08])),
        ("Mouse::flushState", 0x00875C60, bytes([0x83, 0xEC, 0x18, 0x56, 0x8B, 0xF1])),
        ("D3D9::drawInst",    0x009BD7C0, bytes([0x8B, 0x44, 0x24, 0x10, 0x83, 0xEC, 0x08])),
        ("Path::scanPolyObj", 0x0068E960, bytes([0x83, 0xEC, 0x38, 0xA1, 0x30, 0x3E, 0xCE, 0x00])),
        ("ColMgr::resetPairs",0x00998010, bytes([0x8B, 0x81, 0x10, 0xAE, 0x00, 0x00])),
    ]
    for name, va, want in expected_sites:
        off = va - img_base
        have = bytes(img[off:off+len(want)])
        if have != want:
            failures.append(f"Prologue mismatch at {name} (0x{va:08X}): want={want.hex()} have={have.hex()}")
    print(f"[Gate 5] Live ra3_1.12.game binary prologue parity ({len(expected_sites)}/{len(expected_sites)} hooks): {len(failures)} failures")
    return failures

def main():
    build_x86 = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build-x86")
    all_failures = []
    all_failures.extend(check_line_limits())
    all_failures.extend(check_include_dag_and_core_isolation())
    all_failures.extend(check_simd_and_pe(build_x86))
    all_failures.extend(check_ra3_binary_prologues())
    if all_failures:
        print("\nQUALITY GATE FAILED:")
        for f in all_failures:
            print("  -", f)
        sys.exit(1)
    print("\nALL QUALITY GATES PASSED!")

if __name__ == "__main__":
    main()
