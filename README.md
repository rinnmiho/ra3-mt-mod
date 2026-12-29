# CoronaMT — 红警 3（1.12）/ 日冕 Mod 无损渲染与多线程优化补丁

> **零侵入 · 原版无损画质 · 默认联机安全档 · 已适配战网 3 (`RA3BattleNet`)**  
> 不修改 `ra3_1.12.game`、不修改任何 `.big` / `.skudef` 文件，避免与日冕 `EnhancerCorona.dll` / `RA3LuaBridge.dll` / `Lyi.dll` / 战网 3 `NativeDll.dll` / `DXVK` 已知地址冲突，删除即还原。

---

## 更新日志

### v1.0.6（塔防/重脚本图场景卡顿优化 · 自由拉取 GitHub 任意版本安装器）
- **1. 缓解塔防与重脚本自定义图高频增删场景对象引发的卡顿（`W3DScene` 零分配索引重构）**：
  - 新增零每操作堆分配的开放寻址哈希表 `FlatPtrMap`（后移删除无墓碑，`core/render_frame/flat_ptr_map.hpp`），替换 `host_ra3/hooks/scene_opt_hooks.cpp` 中原有的 `std::unordered_map`，消除重脚本图高频增删渲染对象时的 CRT 堆锁与节点分配抖动；
  - 修复 `W3DScene::removeRenderObj`（`0x009AD2C0`）回退路径触发整张表重建的风暴，改为 `O(1)` 原地尾部交换同步索引；
  - 消除粒子热路径中 32 位 x86 的 64 位原子计数器（`lock cmpxchg8b`）总线锁开销。
- **2. 单文件安装器升级为「自由拉取 GitHub 任意版本」版本管理器**：
  - 选定红警 3 目录（兼容原版 `ra3_1.12.game` 及学习版 `ra3_1.12*.game`）后，自动弹出 DPI 自适应原生 Win32 版本选择器，实时列出 GitHub Releases 全部历史与最新版本（支持 API / 网页解析 / 302 重定向三级兜底）；
  - 支持双击或点击按钮自由升级/回退任意历史版本、手动输入自定义 Tag（如 `v1.0.3` 或 `1.0.5`）、一键刷新列表、打开 GitHub 发布页查看更新日志、本地离线内置版兜底与一键卸载还原。
- **本机全静音实机验证记录（`v1.0.6` 最终二进制）**：
  - **战网 3 (`RA3BattleNet` `NativeDll.dll 2.0.0.4`) + 原版 1.12 + `v1.0.6`**：正常拉起并获取中继节点（363 行战网日志），20s 存活 0 崩溃、无 `0xC0000409`。
  - **战网 3 + 日冕 3.259（`corona_3.259.skudef` + `EnhancerCorona.dll` + `RA3LuaBridge.dll`）+ DXVK + `CnCFpsUnlocker.dll` + `v1.0.6` 多方同开**：全部正常初始化挂载，369 行战网日志，20s 存活 0 崩溃。
  - **日冕 3.259 双端局域网联机锁步 CRC（主机纯日冕 vs 客机日冕 + `v1.0.6`，810 帧）**：**`18 / 18`（100%）** 一致（含 `F=450 mode=2` 全量校验），未复现不同步。
  - **原版 1.12 四人图 + 2 AI 双端局域网联机锁步 CRC（主机纯原版 vs 客机 `v1.0.6`，1,260 帧）**：**`28 / 28`（100%）** 一致（含 `F=450` / `F=900` `mode=2` 全量校验），未复现不同步。
  - **500 vs 500 实机高负载遥测与 Astra Render 共存**：粒子合批 `186,009 -> 6,180`、粒子链表 `o1_hits=32,834` / `0 rebuilds`、场景 `quad_rem_o1=11,272` / `0 fb`、`LogicOpt` 306 万次寻路扫描 88.26% 提前退出，0 崩溃；Astra `adopt` 模式 `AstraRender=1` 自动退让 3 个重叠地址正常运行。
  - 历史版本 `v1.0.5`、`v1.0.4`、`v1.0.3` 等均保留在 Releases 中，可随时在新版安装器内一键切换回退；如在特定自定义图或联机环境中遇到异常，欢迎附 `Data\CoronaMT.log` 在 Issues 反馈。

### v1.0.5（比特级无损逻辑加速 · DrawInstanced 直通优化 · 学习版 60 帧兼容加固）
- **1. 比特级无损 `GameLogic` 热点加速（`enable_logic_opt=1`，默认开启，经双端局域网实机锁步 CRC 验证）**：
  - **`PathfindPolyScan` 寻路多边形扫描提前退出（`0x0068E960`）**：100% 复现原版整数定点数扫描线与边界规则，按扫描行一次性裁剪并命中目标即提前退出（实机 500v500 交战 288 万次扫描中 88.36% 命中提前退出，该函数自身采样占比由 `13.5%` 降至 `6.3%`，调用栈占比由 `21.5%` 降至 `12.8%`）。
  - **`AVX2 ColReset` 碰撞哈希桶跳过（`0x00998010`）**：使用 AVX2 8 桶向量跳过 `CollisionManager` 1,171 个哈希桶中的空桶，并保持与原版完全一致的遍历顺序、链表状态及 `ECX` 寄存器约定。
- **2. `T_RENDER` 实例化渲染直通路径（`DrawInstanced 0x009BD7C0`）**：
  - 对批量实例化绘制（`inst_count >= 2`）将 9 项不变参数提到循环外并直接提交每实例常量矩阵与 DrawCall，避免反复冲击 D3D9 状态去重缓存，并在批末精确失效对应寄存器掩码。
- **3. 消除 32 位热路径 64 位原子开销与统计修复**：
  - 将单线程热路径（`LogicOpt`、`PointLightGrid`）的 64 位诊断计数从 `std::atomic<uint64_t>` 改为普通 `uint64_t`，消除 32 位 x86 上的 `lock cmpxchg8b` 原子循环开销；修复 `part_peak` 活跃粒子峰值统计。
- **4. 学习版 / 60 帧魔改 `ra3_1.12.game` 兼容性加固**：
  - PE 校验新增 3 处 `.text` 不可变函数头锚点回退（不再误拒非原版 `TimeDateStamp` 的学习版二进制）；`winmm.dll` 同步适配 `ra3_1.12*.game` 命名变体；启动日志 `ENV:` 准确探测 `0x00BB3C59 -> 0x00CAF9D4` 帧率上限（输出 `RenderCap=30` 或 `RenderCap=60(patched)`），且与 60 帧补丁修改位零地址重叠。
- **本机实机验证记录**：
  - **500 vs 500 天启坦克全员贴脸同时开火（同 DXVK，1280×720）**：纯原版平均 `5.02 FPS`（`199.2 ms/帧`）；`v1.0.5` 默认无损联机安全档（`cap=0`）平均 `10.41 FPS`（`96.1 ms/帧`，约 `2.07×`）；手动开启 `particle_max_per_template=24`（仍联机安全）平均 `25.89 FPS`（`38.6 ms/帧`）。
  - **双端局域网联机锁步 CRC（主机纯原版无 Mod vs 客机 `v1.0.5` 全开默认项，4 人图含 2 AI，1,260 帧）**：`28 / 28` 次 `SEND_CRC`（含 `F=450`/`F=900` 全量 `mode=2`）全部一致，未复现不同步或崩溃。
  - **Astra Render 共存与魔改 60 帧学习版实测**：自动退让与 `RenderCap=60(patched)` 探测均正常工作，0 崩溃；保留 `v1.0.3`、`v1.0.4` 供按需回退。

### v1.0.4（粒子与场景渲染深度优化 · 高回报率鼠标聚合 · DXVK+高帧率共存 · Astra 自动兼容 · 增强崩溃诊断）
- **1. 粒子系统全链路纯渲染优化（`enable_particle_batch_opt=1` / `enable_particle_list_opt=1`，默认开启，纯渲染层不触碰逻辑与联机 CRC）**：
  - **模板合批归并（`0x005BF050`）**：在 `FXParticleSystemManager::renderBucket` 中按 `(draw_vtable, template_ptr)` 稳定归并同模板粒子发射器，合并动态顶点缓冲提交与 DrawCall，并提供可选渲染上限配置 `particle_max_per_template=0`（默认 `0` 无损不限制）。
  - **SSE 拖尾/粒子顶点内核（`0x006BDE60`）**：使用 SSE 加速 `StreakRibbon` 拖尾块遍历与粒子顶点构建。
  - **O(1) 粒子链表索引（`0x006CAA60` / `0x006C7A90`）**：消除原版大团战下粒子发射器链表的 `O(N)` 扫描插入/删除开销（与原版语义对齐，5,000 次随机操作一致性校验通过）。
  - **自适应洪峰保护（`0x006D1DC0`，`particle_flood_cap=32` / `particle_flood_threshold=1200`）**：常规对局（活跃粒子系统 < 1200）完全不干预；极端千单位/8 人大团战洪峰时，仅对同模板重复的非关键特效发射器做上限保护（保护优先级 6 的超武/信标等关键特效）。
  - **GPU 粒子显存/虚拟地址防爆护盾（`0x006CB6B0`，`gpu_particle_vb_cap=256` / `gpu_particle_min_free_va_mb=512`）**：在 `GPUParticlePool::allocNewVB` 限制 80 KB 动态 VB 无限膨胀并在 32 位剩余虚拟内存低于阈值时停止扩容，缓解原生 D3D9 / 高帧率补丁在极端交战下虚拟地址耗尽引发的 `0x009C6C48` 空指针崩溃。
- **2. 场景渲染管线优化（`W3DScene`，默认开启，纯渲染层无损）**：
  - **O(1) 场景列表维护（`0x009B38C0` / `0x009A8400` / `0x009AD2C0`）**、**AVX2 视锥体剔除（`0x009B5FC0`）** 与 **AVX2 骨骼蒙皮调色板收集（`0x0099E560`）**。
- **3. 高回报率鼠标（1000Hz–8000Hz）`WM_MOUSEMOVE` 帧内聚合（`enable_input_opt=1`，默认开启，纯客户端输入层）**：
  - 在 `0x005000E0` / `0x00875C60` / `0x004FD2D0` / `0x004FFEA0` 合并同一帧内连续冗余的鼠标移动事件，防止高回报率鼠标在帧率波动时塞满 64 槽原版输入队列而顶掉点击/框选/下令事件；按键、滚轮与拖拽端点全部无损原序保留。
- **4. DXVK 与 120 FPS 高帧率补丁（`CnCFpsUnlocker.dll`）共存侧载（`sideload_sage_unlocked=1`）**：
  - 保留 8 MB DXVK `d3d9.dll` 时，若 `Data\` 同目录存在 `CnCFpsUnlocker.dll`，通过动态加载 `mscoree.dll`（CLR v4.0）自动侧载高帧率/1.5× 视角/自动维修补丁，无需替换 DXVK 的 `d3d9.dll`。
- **5. Astra Render 自动探测与无冲突共存**：
  - 运行时自动检测 Astra Render（`tail70/47/46_runtime.dll` 及 `TAIL46/47/70_ENABLE` 环境变量与入口字节），检测到时自动仅退让 3 个重叠的粒子管理器地址（`0x006CAA60` / `0x006C7A90` / `0x006D1DC0`），其余 D3D9、光源、粒子合批、场景剔除、输入优化与防爆护盾保持生效。
- **6. 增强型 VEH 崩溃诊断与启动环境识别**：
  - 崩溃日志改用零堆分配 Win32 直写，记录剩余 32 位虚拟内存（`va_free`）、完整通用寄存器、EBP 链 + 可穿透 FPO（`/Oy`）的 `CALL` 指令校验栈回溯以及当前 `d3d9`/粒子/帧率状态快照；启动日志 `ENV:` 同步标注 `d3d9.dll` 体积与来源，便于社区反馈排查。
- **实机与门禁验证记录**：
  - 本机测试原版 1.12 与日冕 3.259（2560×1440，500 vs 500 天启连续交战 54 秒，DXVK + 高帧率补丁 + CoronaMT 同开）：粒子更新耗时由 `89.08 ms/f` 降至 `0.90 ms/f`，峰值帧耗时由 `7563 ms` 降至 `574.5 ms`，进程内存稳定在 `1640–1656 MB`、剩余虚拟地址 `1757 MB`，期间未发生崩溃；Astra `launch_manual.py --mode adopt` 四者同开实机启动正常、自动退让生效。
  - 当前仍保留 `v1.0.3` 发布版供按需回退，如在实际联机或单机遇到异常，欢迎附 `Data\CoronaMT.log` 在 Issues 反馈。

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

- **默认配置（`v1.0.6` 联机安全默认档）**：默认启用纯渲染优化（AVX2 动态点光源网格 + 粒子合批/SSE 拖尾/O(1) 链表/洪峰与显存防爆护盾 + W3D 场景零分配 `FlatPtrMap`/AVX2 剔除蒙皮 + D3D9 状态/常量去重缓存与 `DrawInstanced` 直通优化 + 双 CCD 绑核）、高回报率鼠标移动聚合以及经双端实机锁步 CRC 验证的比特级无损逻辑加速（`PathfindPolyScan` / `AVX2 ColReset`），**不挂钩内存分配器、单位表现更新、命令队列与网络模块**。
- 单人遭遇战或需要实验性多线程碰撞时，可在 `CoronaMT.ini` 中手动开启 `enable_subsystem_hooks=1` 与 `enable_mt_collision=1`（`multiplayer_safe=1` 时进入联机对局会自动回退原生碰撞）。

---

## 三、快速安装（单文件 EXE 版本管理器 · 支持自由拉取 GitHub 任意版本）

1. 前往本仓库 **Releases** 页面下载单文件 **`CoronaMT_v1.0.6_Installer.exe`**（也可下载手动解压包 `CoronaMT_v1.0.6_Release.zip`）。
2. 双击运行 **`CoronaMT_v1.0.6_Installer.exe`**，在弹出的系统文件夹选择框中选中你的《红色警戒 3》游戏目录（根目录或 `Data` 子目录均可）。
   - 安装器会自动校验 `ra3_1.12*.game`；若所选文件夹不是红警 3 目录，会弹窗提示“未检测到红警 3 目录”且不写入任何文件。
   - **内置 GitHub 任意版本自由拉取**：选完目录后会打开原生版本选择器，通过 `WinHTTP`（自动识别系统代理，支持 GitHub API / Releases 网页 / 302 重定向三级兜底）列出仓库全部历史与最新版本；你可以自由双击安装最新版、回退任意旧版、手动输入自定义 Tag（如 `v1.0.3`），或选择底部的本地离线内置版。
3. 提示安装成功后，和平时一样使用日冕启动器、战网 3 (`RA3BattleNet`) 或原版启动器启动游戏即可自动加载。
4. **一键切换版本 / 卸载**：再次双击 **`CoronaMT_v1.0.6_Installer.exe`** 并选择同一红警 3 目录，即可随时切换任意 GitHub 版本或点击【卸载还原原版】（也可手动删除 `Data\` 中的 `CoronaMT.dll`、`winmm.dll`、`CoronaMT.ini`）。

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
- `tests/` & `scripts/quality_gate.py`：位精确一致性单测、16 线程并发压测、AVX2 反汇编指令审计、PE 安全检查与 35/35 入口字节门禁。
