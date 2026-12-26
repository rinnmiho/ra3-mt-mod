# CoronaMT — 红警 3（1.12）/ 日冕 Mod 无损渲染与多线程优化补丁

> **零侵入 · 原版无损画质 · 默认联机安全档 · 已适配战网 3 (`RA3BattleNet`)**  
> 不修改 `ra3_1.12.game`、不修改任何 `.big` / `.skudef` 文件，避免与日冕 `EnhancerCorona.dll` / `RA3LuaBridge.dll` / `Lyi.dll` / 战网 3 `NativeDll.dll` / `DXVK` 已知地址冲突，删除即还原。

---

## 更新日志

### v1.0.3（纯渲染安全默认档 · 响应联机不同步与指令失效反馈）
- **根据公测玩家在 8 人日冕自定义脚本图（如《血战太平洋》）中的开局不同步及偶发操作不生效反馈，默认配置收缩为“纯渲染线程（`T_RENDER`）安全档”**：
  1. **默认关闭全局 TLS 内存池 Hook（`enable_tls_allocator=0`）**：
     - 原因定位：原版 `0x00416720`（分配）会更新全局堆计数 `0x00CD75A4`/`0x00CD75A8`，而未 Hook 的 `0x00416830`（释放）在接管后会持续扣减导致 `0x00CD75A8` 下溢；同时复用块残留字节与独立 64KB 池指针顺序在复杂自定义脚本图下易引入联机 CRC 分叉，且在单线程主循环对局中几乎不带来帧率增益。
     - 除默认关闭外，也同步修复了 `alloc_hook.cpp` 的 `0x00CD75A4`/`0x00CD75A8` 计数平衡及 `TlsSlabAllocator` 复用块全清零，供单机手动开启测试。
  2. **默认关闭屏外 `Drawable::update` 降频与子系统 Hook（`enable_offscreen_drawable_cull=0` / `enable_subsystem_hooks=0`）**：
     - 原因定位：`0x0053A730` 内部负责更新表现世界矩阵、刷新模型状态并与逻辑对象交互；按本地相机视锥体跳过 7/8 帧更新会导致多端视角不对称（大图开局不同步风险）及切屏后点选/下令落空，且团战卡顿时单位均在屏内，该项对同屏团战帧率几乎无增益。
  3. **仅默认保留真正带来 4×–7× 帧率提升的两大纯渲染模块（共 4 个纯渲染线程 Hook）**：
     - `AVX2 PointLightGrid`（`0x009AFB80` / `0x009B1CF0` / `0x009B1EB0`）
     - `D3D9 State & Shader-Constant Dedup Cache`（`0x009CCF40` + `IDirect3DDevice9` 虚表），并在首次挂载时主动探测挂载 `IDirect3DStateBlock9::Apply` 以加固原生 Windows D3D9（无 DXVK）环境兼容性。
  4. **减少无意义线程与绑核干预**：纯渲染默认模式下不再启动 7 个闲置 Worker 线程（节省约 9 MB 32 位虚拟内存），且仅在双 CCD 处理器（`l3_groups > 1`）上绑定 CCD0，单 L3 处理器（如常见 Intel 处理器）不再干预线程亲和性。
- **安装器在线更新**：已安装 `v1.0.2` 新版安装器的玩家直接双击即可从 GitHub 在线拉取更新到 `v1.0.3`；本版本仍处于多环境公测阶段，如遇异常欢迎附 `Data\CoronaMT.log` 反馈。

### v1.0.2（联机确定性加固）
- **针对联机同步的 3 项防御性加固**（降低不同环境下的开局/中后期不同步风险，当前仍在多配置公测中）：
  - **TLS 内存池弹出块首指针清零**（`core/alloc/tls_slab_allocator.cpp`）：所有分配路径在返回块前将内部空闲链表指针 `node->next` 置 0，使新分配 OS 页块保持全 0（更贴近原版 `EA::GeneralAllocator` 行为），降低残留 ASLR 地址进入未初始化结构体并影响联机 CRC 的风险。
  - **宽字符 Unicode 路径读取与安全默认值**（`host_ra3/loader/config.hpp` / `config.cpp`）：改用 `GetPrivateProfileIntW` / `GetPrivateProfileStringW` / `_wfopen` 以适配中文/非 ANSI 安装路径；同时将 C++ 回退默认值改为 `enable_mt_collision=false`、`multiplayer_safe=true`，即使漏拷 `CoronaMT.ini` 也默认处于联机安全档。
  - **联机对局碰撞网自动回退**（`host_ra3/hooks/subsystem_hooks.cpp`）：当 `multiplayer_safe=1` 且检测到进入在线/局域网联机对局（`TheGameLogic + 0x148 == 1`）时，自动回退引擎原生碰撞网，避免误改配置导致碰撞顺序差异。
- **本地双端（一端无 Mod vs 另一端加载 Mod）局域网实测记录**：
  - 在本机环境下测试原版 1.12、无 `CoronaMT.ini`、日冕 3.259、4 人图（2 人 + 2 AI）共 6 场局域网双客户端对局，**139 / 139 轮锁步 CRC（含 `mode=1` 与 `mode=2`）一致，暂未复现不同步**。
  - 由于不同硬件配置、显卡驱动、原生 D3D9/DXVK 及战网实战地图组合复杂，如实际联机仍遇闪退或不同步，欢迎附 `Data\CoronaMT.log` 在 Issues 反馈。

### v1.0.1
- **修复已知战网 3（`RA3BattleNet`）启动黑屏弹出 `0xC0000409`（堆栈缓冲区溢出 / 系统错误）问题**：
  - 原因：战网 3 的 `NativeDll.dll`（V4 补丁模块）在初始化阶段会对 `ra3_1.12.game` 的 `0x00416830`（`kLiteFree`）入口 5 字节做校验，校验不通过时触发 `FailFast`（`__fastfail`，Windows 报告为 `0xC0000409`）。
  - 修改：移除对 `0x00416830` 的入口 Hook（TLS 内存池释放改由底层 `0x00A6DDE0` / `0x00A6D2A0` 接管），并在默认发布配置下跳过不必要的 `0x006027D0` / `0x00616130` / `0x004F81F0` 管线 Hook，避免与 `NativeDll.dll`、`EnhancerCorona.dll`、`RA3LuaBridge.dll`、`Lyi.dll` 已知地址重叠。
- **稳定性与环境兼容性加固**：
  - `winmm.dll` 代理层加入 OS Loader Lock 检测与零堆分配路径解析，避免在其他 DLL `DllMain` 期间触发重入加载；
  - 为 `CoronaMT_Initialize` / 诊断线程 / 碰撞更新补齐异常隔离屏障，防止 `noexcept` 触发 `std::terminate`；
  - 为 AVX2 光源网格与 AVX2 碰撞模块补充启动前 `CPUID AVX2` 检测，在无 AVX2 的老旧 CPU 上自动安全回退；
  - 修复宽字符路径（含中文/GBK 特殊字符）与 D3D9 常量数组边界检查。

---

## 一、实机性能提升（红警 3 1.12 + 日冕 Mod，1280×720，原生可操控真龙船全同屏）

通过实机 `T_RENDER` 渲染线程热点采样，定位并重构了原版红警 3 引擎长达 18 年的两大 `O(N²)` / `O(M×L)` 动态点光源暴力扫描瓶颈（`0x009B1EB0` / `0x009B1CF0` / `0x009AFB80`，合计占去渲染线程 74.7% 的 CPU 耗时）：

| 实机场景（原生可操控真 `CelestialMCV` 龙船，3.68× 全同屏） | 优化前（原版） | 优化后（`CoronaMT`） | 实测提升 |
|---|---:|---:|---:|
| **100 艘真龙船全同屏 — 渲染线程耗时 (`d3d`)** | 136.4 ms | **19.6 – 20.0 ms** | **6.8× 提速（-85.3%）** |
| **100 艘真龙船全同屏 — 实机帧率 (`FPS`)** | 6.2 FPS | **25.4 – 26.6 FPS** | **4.3× 帧率提升**（逼近 30 FPS 上限） |
| **100 艘真龙船拖动框选后 — 实机帧率 (`FPS`)** | 6.2 FPS | **25.4 FPS** | **4.1× 帧率提升** |
| **200 艘真龙船全同屏 — 渲染线程耗时 (`d3d`)** | 380.8 ms | **37.1 – 38.5 ms** | **10.0× 提速（-90.0%）** |
| **200 艘真龙船全同屏 — 实机帧率 (`FPS`)** | 2.0 FPS | **13.8 FPS** | **6.9× 帧率提升** |

### 底层核心模块基准提速（Ryzen 9 9955HX3D CCD0，x86 32-bit）
- **无锁 TLS Slab 内存分配器 vs 原版全局 `CRITICAL_SECTION` 堆锁**：**47× – 65× 提速**
- **AVX2 二维空间网格 + CCD0 多线程碰撞（3,000 单位）**：**25× – 31× 提速**
- **D3D9 帧内状态与着色器常量去重缓存**：消除约 **65% – 70%** 冗余状态提交
- **AVX2 动态点光源空间网格 (`PointLightGrid`)**：**100% 数学等价**，实机光照提交加速 **6.8× – 10.0×**

---

## 二、联机与录像安全性（900 帧锁步 CRC 实测认证）

在固定引擎逻辑随机种子（`InitRandom 0x00600970` + `InitGameLogicRandom 0x00600A30`）下，每 15 帧调用红警 3 原生联机同步校验函数 **`GameLogic::getCRC(0x004D7F40)`**（完整校验全部 2,113 个活跃对象、血量/坐标/武器状态、随机种子、阵营与 AI 状态）：

| 对比组（900 逻辑帧 / 60 个检查点） | 检查点一致率 | 第 900 帧 CRC | 结论 |
|---|---:|---|---|
| 纯原版 A vs 纯原版 B（确定性自检） | **60 / 60 (100%)** | `0x0036822E` | 基线 100% 确定 |
| 纯原版 vs `CoronaMT` 默认联机安全档（5 项优化） | **60 / 60 (100%)** | `0x0036822E` | **0 Desync（支持单边安装联机）** |
| 纯原版 vs `CoronaMT` 全开（含 8 线程 AVX2 碰撞） | **60 / 60 (100%)** | `0x0036822E` | **0 Desync** |

- **默认配置（`v1.0.3` 纯渲染安全档）**：仅启用 2 项纯 `T_RENDER` 渲染优化（AVX2 动态点光源网格 + D3D9 状态/常量去重缓存，外加双 CCD 处理器自动绑核），**不挂钩内存分配器、逻辑更新、单位表现更新、命令队列与网络模块**。
- 单人遭遇战或需要实验性多线程碰撞时，可在 `CoronaMT.ini` 中手动开启 `enable_subsystem_hooks=1` 与 `enable_mt_collision=1`（`multiplayer_safe=1` 时进入联机对局会自动回退原生碰撞）。

---

## 三、快速安装（单文件 EXE 一键安装器 · 支持 GitHub 在线拉取最新版）

1. 前往本仓库 **Releases** 页面下载单文件 **`CoronaMT_v1.0.3_Installer.exe`**（也可下载手动解压包 `CoronaMT_v1.0.3_Release.zip`）。
2. 双击运行 **`CoronaMT_v1.0.3_Installer.exe`**，在弹出的系统文件夹选择框中选中你的《红色警戒 3》游戏目录（根目录或 `Data` 子目录均可）。
   - 安装器会自动校验 `ra3_1.12.game`；若所选文件夹不是红警 3 目录，会弹窗提示“未检测到红警 3 目录”且不写入任何文件。
   - **内置 GitHub 在线拉取**：运行后会自动通过原生 `WinHTTP`（自动识别系统代理，支持 GitHub API 与 Releases 页面重定向双兜底）查询本仓库最新版本，可一键在线拉取最新 `Release.zip` 安装；若当前网络未连上 GitHub，则自动回退使用安装器内置离线版完成安装。
3. 提示安装成功后，和平时一样使用日冕启动器、战网 3 (`RA3BattleNet`) 或原版启动器启动游戏即可自动加载。
4. **一键更新 / 卸载**：再次双击 **`CoronaMT_v1.0.3_Installer.exe`** 并选择同一红警 3 目录，即可一键在线拉取新版覆盖更新或卸载还原（也可手动删除 `Data\` 中的 `CoronaMT.dll`、`winmm.dll`、`CoronaMT.ini`）。

> 注意：已本机实测通过战网 3 (`RA3BattleNet 2.0.1.0` / `NativeDll.dll 2.0.0.4`) 与日冕 Mod (`EnhancerCorona.dll` / `RA3LuaBridge.dll` / `Lyi.dll`) 启动进入 3D 对局。如遇其它带严格外部 DLL 白名单反作弊的第三方平台拦截 `Data\winmm.dll`，删除 `winmm.dll` 即可恢复原版。

---

## 四、从源码构建（Windows + MSVC + CMake + Ninja）

```powershell
# 配置并构建 x86 (RA3 宿主 DLL + 单元测试) 与 x64 (核心库 + 基准测试)
cmake -B build-x86 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-x86
.\build-x86\test_corona_core.exe
.\build-x86\test_concurrency_stress.exe
.\build-x86\test_host_safety.exe
```

## 五、架构概览（双层零环 DAG）

- `core/`（`corona_core`）：零 RA3 地址、零 Hook、同时支持 x86/x64 编译的独立多线程内核
  - `render_frame/point_light_grid.{hpp,cpp}`：AVX2 8 路 SoA 二维空间哈希动态点光源索引
  - `alloc/tls_slab_allocator.{hpp,cpp}`：无锁 Per-Thread TLS Slab 分配器
  - `spatial/aabb_broadphase.{hpp,cpp}`：CCD0 多线程 AVX2 2D 网格 3D AABB 碰撞宽相
  - `job/job_system.{hpp,cpp}`：CCD0/CCD1 拓扑感知 + `WaitOnAddress` Fork-Join 线程池
  - `pathfind/`、`shroud/`、`vfx_skin/`、`swarm/`、`base/`、`telemetry/`
- `host_ra3/`：RA3 1.12 x86 适配层、日冕 `EnhancerCorona`/`RA3LuaBridge` 冲突白名单审计、持久化跳板 InlineHook 与 LIFO 逆序关闸卸载。
- `tests/` & `scripts/quality_gate.py`：位精确一致性单测、16 线程并发压测、AVX2 反汇编指令审计、PE 安全检查与 20/20 入口字节门禁。
