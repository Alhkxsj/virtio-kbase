# virtio-kbase 开发目标与实施路线图

> 未解决的问题、已知限制、未修 BUG 与长期计划（含 Rust 协议解析器）统一记录在 [ISSUES.md](ISSUES.md)。

> **项目定位**：面向 Android 15+ MediaTek GenieZone (`gzvm`) 虚拟机的 **Mali `kbase` Native Context (`vDRM`)** 原生 GPU 加速栈，并与通用 `VirGL` (`virtio-gpu-gl-pci`) 双轨共存。  
> **核心原则**：Mali CSF 机型默认走零中间层的 `virtio-gpu-kbase-pci`（Guest 自研 `PanVK-kbase` Vulkan 1.4 + Host 纯 C `libvirtio_kbase` 直连 `/dev/mali0` + `agl.c` 零拷贝上屏）；非 Mali 机型保留 `virtio-gpu-gl-pci`（`virglrenderer`）作为通用可选项。

---

## 一、已实测锁死的硬件事实（MT6991 / Mali-G925-Immortalis MC12 / 6.6.89-android15）

| 项目 | 实测结论 | 架构决策 |
| :--- | :--- | :--- |
| `/dev/gzvm` GPA 宽度 | `GZVM_CAP_VM_GPA_SIZE = 48` bits | 支持 64-bit 高地址 PCI BAR4 `hostmem` |
| `/dev/gzvm` 槽位上限 | **硬上限 10 槽 (`slot 0..9`)**，`slot >= 10` 报 `EINVAL`；槽位覆写报 `EFAULT` | **单槽固定 Arena**，开机映射一次，运行期绝不动态增删/覆写 `MemoryRegion` |
| `/dev/gzvm` 内存类型 | `dma_heap` (`VM_PFNMAP`) 触发 Stage-2 `GZVM_EXIT_EXCEPTION`；**`memfd` (shmem) 通过 Stage-2 正常读写** | Host-Visible Arena 固定采用 **`memfd`**；`dma_heap` 仅限 Host 侧 GPU-only Scanout |
| Stage-2 缓存属性 & 指令 | Stage-2 为 `Normal-WB`；Guest `dc cvac` (`3.3 ns/line`)、`dc civac` (`3.0 ns/line`) 0 trap | Guest 与 Host 均保持 `Normal-WB`（9.7 GB/s 写 + flush，27.6 GB/s 读） |
| `/dev/mali0` (`r49p1`, uAPI `1.30`) | `BASE_MEM_IMPORT_TYPE_USER_BUFFER` 支持导入 `memfd` 并接受 `BASE_MEM_COHERENT_SYSTEM`；返回 `BASE_MEM_NEED_MMAP` cookie 需 `mmap(PROT_NONE)` 获取真实 64-bit GPU VA；`HEAP_CREATE` 前需先 `MEM_JIT_INIT` | 每个 Guest 进程独立 `/dev/mali0` 上下文，共享同一块 `memfd` Arena（不同进程 GPU VA 隔离，仍仅占 1 个 `gzvm` 槽） |

---

## 二、仓库职责边界

1. **`/home/zl/gzvm/virtio-kbase`**（核心引擎，纯 C，零 virgl/GL/libdrm 依赖）
   - `include/kbase_proto.h`：Guest/Host 共享 `ccmd` 协议（二进制兼容 Mesa `vdrm_ccmd_req/rsp`）
   - `include/virtio_kbase.h`：VMM/QEMU C ABI
   - `src/`：`memfd` Arena、`mali_kbase` CSF/KCPU 封装、`ccmd` 分发
   - `tests/`：脱离 VM 的 Host 真机闭环测试
   - `kmod/`：预留 Phase 2 独立辅助内核模块 `kbase_vbridge.ko`
2. **`/home/zl/gzvm/qemu-gzvm`**（薄 VMM 胶水）
   - `accel/gzvm/gzvm-mem.c` & `include/system/gzvm_int.h`：实装 10 槽上限，放行单个 `virtio-kbase-arena` 高地址槽
   - `hw/display/virtio-gpu-kbase.c` & `virtio-gpu-pci-kbase.c`：VirtIO-GPU `DRM` capset + 单槽 Arena 零抖动映射 + `KCPU sync_file` 异步 fence + 保留 2D framebuffer
   - `ui/agl.c`：`EGL_EXT_image_dma_buf_import` 零拷贝上屏
3. **`/home/zl/gzvm/mesa-virtio`**（Guest PanVK，独立仓库和 `gzvm-virtio` 分支）
   - `scripts/stage-guest.sh` 在 virtio-kbase 仓库中，只构建、暂存到 `build/guest-stage/opt/virtio-kbase/panvk-<hash>/`。不写系统 ICD 目录，不覆盖原 Mesa。
   - Guest 的 GET_PROPS 和 Host 双向校验 EVENT_IO、SUBMIT_ACK、MEM_ALIAS、EXEC_VA、CSF、ARENA_IO_COHERENT。必须配套构建，旧 sysroot 中的静态库和头文件不能混用。
   - `src/panfrost/lib/kmod/virtio/`：基于 `vdrm_virtgpu` 实现 `kbase_virtio_kmod` + `kbase_virtio_csf`
   - 解耦 `SAME_VA` 假设（`addr.dev != addr.host`）
4. **`/home/zl/gzvm/als`**（Android 启动器）
   - 在 `Cfg.kt` / `Cmd.kt` / `MachineEditor.kt` 同时提供 `virtio-gpu-kbase-pci`（Mali 原生加速，默认）与 `virtio-gpu-gl-pci`（VirGL 通用加速）双选项，以及 `ramfb` / `off`

---

## 三、硬件安全红线（防宿主机 GPU Reset / MTK 看门狗重启）

1. 所有 `MEM_IMPORT`（`USER_BUFFER` / `UMM`）返回 `BASE_MEM_NEED_MMAP | BASE_MEM_SAME_VA` 时，**必须**先 `mmap(PROT_NONE)`，并硬断言真实 `gpu_va >= BASE_MEM_FIRST_FREE_ADDRESS` 且页对齐。
2. 任何 `CS_QUEUE_KICK` 前必须校验 `ring_va`、`seqno_va` 及指令长度/对齐合法；`ring` / `seqno` 元数据在 ACE-Lite 硬件上始终启用 `BASE_MEM_COHERENT_SYSTEM`。
3. **MTK 看门狗红线**：在联发科 Android 宿主机上，挂起的 CSF 队列会触发 GPU 看门狗导致整机重启。**禁止**反复用手工拼装的原始 CSF 字节码对宿主机 `/dev/mali0` 做试错测试；Host 端闭环已验证通过，后续全部由正式 Mesa PanVK 生成经过验证的 CSF 指令流。

---

## 四、里程碑与实时进度

### Phase 1：MVP 最小闭环（当前阶段）
- [x] **M1.0 清理与建库**：删除 `virglrenderer`，初始化 `/home/zl/gzvm/virtio-kbase`
- [x] **M1.1 协议与引擎**：完成 `kbase_proto.h`、`virtio_kbase.h` 及 `src/` 全套实现并编译安装 `libvirtio_kbase.a` + `virtio-kbase.pc`
- [x] **M1.2 Host 真机 Mali-G925 闭环自测**：已真机实测通过 `GET_PROPS` / `GET_TIMEINFO` / `ARENA_ALLOC` / `BO_ALLOC` / `dma_heap SCANOUT_BIND` / `HEAP_CREATE` / `CSG_CREATE` / `QUEUE_CREATE` / `CSF_SUBMIT` / `KCPU sync_file poll() SIGNALED` 及 **Mali-G925 真实读写 `memfd` Arena (`0x11223344 -> 0x11335577 PASS`)**
- [x] **M1.3 `qemu-gzvm` 集成与编译通过**：`gzvm-mem.c`、`agl.c`、`virtio-gpu-kbase.c`、`virtio-gpu-pci-kbase.c` 已零警告编译通过；`build.sh` 同时启用 `-Dvirglrenderer=enabled` 与 `-Dvirtio_kbase=enabled` 保持双后端共存
- [x] **M1.4 Mesa Guest `kbase_virtio` 后端**：已在 `mesa/src/panfrost/lib/kmod/` 实现 `virtio/kbase_virtio.{h,c}` 并接入 `kbase_kmod.c` 与 `kbase_csf.c`，`libpankmod_lib.a`（`-Dpanfrost-kmds=kbase -Dpanfrost-virtio=true`）已零警告编译通过
- [x] **M1.5a 全栈产物构建与启动器接线**：
  - Mesa Guest：完成 PanVK DRM render node 自动枚举 `kbase_virtio`、`kbase_kmod_get_timestamp()`、`kbase_kmod_alias_create/destroy` 兼容及 `addr.host` 解耦，已编出完整 `libvulkan_panfrost.so` + `panfrost_devenv_icd.aarch64.json`
  - Host VMM：已全量编译链接原生 Linux `qemu-system-aarch64`（零错误），静态验证 `-device virtio-gpu-kbase-pci,help` 注册正常；`build.sh` 与 `als` 已恢复 `virtio-gpu-gl-pci`（VirGL）与 `virtio-gpu-kbase-pci` 双选项共存
- [x] **M1.5b 路线 2（宿主 CLI 无头验证）**：已用原生 `qemu-gzvm/build/qemu-system-aarch64`（`-snapshot -display none -serial stdio`）启动 Ubuntu 26.10（Linux 7.3.0），全链路一次验收通过：
  - `dmesg` 识别 `virtio-gpu-kbase-pci`：`Host memory window: 0x10000000 +0x10000000`、`cap set 0: id 6, max-size 56`、单槽 `gzvm` 零抖动
  - `vulkaninfo --summary`：`EXIT=0`，枚举出 `Mali-G925-Immortalis MC12 (API 1.4.0, panvk Mesa 26.3.0-devel)`
  - `test_guest_vk`：`[COMPUTE] 1024/1024 exact matches -> PASS` + `[GRAPHICS] corner(0,0)=RGBA(0,128,255,255) center(128,128)=RGBA(255,0,204,255) -> PASS`（`EXIT=0`）
  - 新增 `VKBASE_CCMD_BO_WRITE = 19` 支持 `EXEC_VA` shader 二进制上传（遵守 Mali W^X 不混用 `GPU_WR | GPU_EX`）
- [ ] **M1.5c 路线 1（Android NDK + `als` + `agl.c` 零拷贝上屏）**：进行中
  - [x] Host 零拷贝链路修复：`virtio-gpu-kbase.c` 的 `y0_top` 由 `true` 改 `false`（与 udmabuf 一致，修复上下颠倒）；每个 resource 缓存 `QemuDmaBuf`/EGLImage 纹理，翻页只做指针切换（原来每帧 dup+eglCreateImage+glDeleteTextures）；`RESOURCE_UNREF`/unrealize 时才释放；校验 scanout 矩形越界
  - [x] `agl.c`：dma-buf 导入带 `EGL_DMA_BUF_PLANE0_MODIFIER_LO/HI`（为 AFBC/tiled 铺路）；主线程无 current context 时自动绑定 `qemu_egl_rn_ctx`；`release_dmabuf` 先摘下 scanout 并等待 presenter 空闲再删纹理（修复潜在 use-after-free）
  - [x] `build.sh`：`GZVM_BUILD_DIR`/`JOBS` 可覆盖（Android 产物放 `build-android/`，不污染原生 `build/`）；`virtio-kbase` 改为增量编译（原逻辑命中缓存后永远不更新 `.a`）；`tests/gzvm-build.sh` 校验 `virtio-gpu-kbase-pci` 必须打进二进制
  - [x] `als` Preflight：选 `virtio-gpu-kbase-pci` 时预检 `/dev/mali0`，非 Mali 机型给出“改用 VirGL”提示
  - [x] Android NDK 构建通过：`GZVM_BUILD_DIR=build-android JOBS=6 bash build.sh` → `build-android/android-gzvm.tar.gz`（含 `virtio-gpu-kbase-pci` + `virtio-gpu-gl-pci` 双后端，`gzvm-build.sh` 校验通过）；`jniLibs/arm64-v8a` 已拷入 `als/app/src/main/jniLibs/`（gitignored）
  - [x] 原生 ARM64 Android SDK 37.1 已配置在 `/home/zl/Android/Sdk`（官方 `platforms/android-37.1` + 官方 `build-tools/37.0.0` 覆盖 Commit451 原生 ARM64 `aapt2`/`aidl`/`zipalign`/`split-select` + 官方 Kitware ARM64 `cmake 4.1.2` + 软链现有 `/opt/android-ndk-r30-beta2`）；ALS Debug APK (`als/app/build/outputs/apk/debug/app-debug.apk`) 首次原生构建 `BUILD SUCCESSFUL`
  - [x] **Guest WSI 基础通路已接通**（Mesa + Host）：
    - Mesa `kbase_virtio` + `kbase_kmod.c`：`bo_export` / `bo_import` 走 `vdrm_bo_export_dmabuf` / `vdrm_dmabuf_to_handle`（导出/导入 BO 绕过 Guest BO cache 防串扰）；`panvk_wsi.c` 允许 `DRM_BUS_PCI`（virtio-gpu-kbase-pci）直出并暂锁 linear
    - Host `virtio-gpu-kbase.c`：`CTX_ATTACH_RESOURCE`/`CTX_DETACH_RESOURCE` 跨进程 Arena BO 绑定；`SET_SCANOUT_BLOB` 支持 `dma_heap` 零拷贝优先 + Arena BO `DisplaySurface` 直出 fallback
    - 已重编 `libvulkan_panfrost.so` 并重打 `scratch/guest-pkg.ext4`
  - [x] **全栈稳定性根治 + 真机部署验收**：
    - 彻底修完异步 fence UAF、`shmem` 并发覆写、`QUEUE_WAIT` 阻塞主循环、`dmesg 0x1203`、`Zink DEVICE_LOST`（`post_clean_timeline_l2`）以及 `gnome-shell` 登录界面 `SIGSEGV (pc=0x0)`（实现真正 KCPU `sync_file` 导出 `VK_KHR_external_semaphore_fd`/`fence_fd`）
    - 根治桌面登录 `ENOSPC` 卡死与 `1200x2600` AFBC 扫描花屏：PanVK 在 `virtio-kbase` 下拆分为 **2 个 Vulkan Heap**（Heap 0 `DEVICE_LOCAL` >= 2 GiB 直走 Host Mali `NO_MMAP` SLC Group 6 显存；Heap 1 256M Arena 专供 `HOST_VISIBLE`/scanout）；所有外部 dma-buf / DRM modifier 强制走 `DRM_FORMAT_MOD_LINEAR`（内部纹理/FBO 仍保持全速 AFBC/U-Interleaved）；`ui/agl.c` 同分辨率翻页复用 GLES 纹理消除闪烁
    - `-snapshot` 全套验收一次通过：2-Heap + **350 MiB `DEVICE_LOCAL` 显存压测**（突破 256 MiB Arena 上限）、**`1200x2600` GBM+Zink 线性 scanout 像素级 4/4 精确匹配**（`stride=4800, modifier=0x0`）、3 轮 `Zink eglinfo -B`（`EGL_ERRS=0`）、`gdm`/`gnome-shell` 稳定驻留（`CRASH_CNT=0`、`GDM_ERRS=0`）、`dmesg` 零错误（`DMESG_BAD=0`）、干净关机（`qemu_rc=0`）
    - 已将验收版 Guest 驱动 + 自动识别配置（`10-virtio-kbase.sh` + `/etc/profile.d`）写入正式 Ubuntu 镜像，并完成 Android `libqemu-gzvm.so` 重编与签名 ALS Debug APK 覆盖安装到手机
  - [x] **零拷贝 `dma_heap` 直出 + 全栈 WSI + AFBC 压缩协商**：已打通 `VKBASE_BLOB_ID_DMA_HEAP` 零拷贝上屏、`EGL_ANDROID_native_fence_sync` GPU-to-GPU 同步、`VK_KHR_wayland_surface` / `VK_KHR_xcb_surface` WSI 与 AFBC 16×16 SPARSE (含 YTR) modifier 协商；真机实测连续 5/5 次启动 25–29s 直达 GDM 与 GNOME 桌面，`vkmark` Wayland `mailbox` 6 场景平均 351 FPS（`vertex` 425 FPS、`texture` 379 FPS、`cube` 318 FPS），`vkcube` 正常运行，零错误零花屏

### Phase 2：性能压榨与长期扩展（已启动）
- [x] **异步 `ccmd` 批处理 + Guest 14-bucket BO Cache**：
  - Guest 侧 `kbase_virtio` 实现 14 档幂次（4 KiB–32 MiB，上限 64 MiB）Host-Visible Arena + GPU-Only 双 BO Cache；热路径 `alloc/map/free` 零 ioctl、零 mmap、零 VM-exit
  - `kbase_virtio_bo_write` 改为 `vdrm_send_req(..., false)` 异步入队批处理；Host `find_bo()` 升级为 O(1) 槽位直址索引
  - Route 2 实测：`200 x 64KB alloc+map+free = 0.38 ms`（**1.9 µs/op**）
- [x] **共享 `shmem` `queue_seqno[64]` 零退核快路径 + Host 无锁 `KCPU sync_file poll()` 等待**：
  - Host 在每次 ccmd 返回前同步活跃队列 `seqno` 至 `vkbase_shmem.queue_seqno[]`，Guest `kbase_virtio_queue_wait` 命中即 0 VM-exit 返回
  - 未完成时 Host 释放 `ctx->lock` 并以 `KCPU CQS_WAIT + FENCE_SIGNAL` 硬件中断 `poll()` 唤醒（消除 `usleep(50)` 抖动与跨线程锁竞争）
  - Route 2 实测：`100 x vkQueueSubmit+vkWaitForFences = 36.74 ms`（**367.4 µs/submit**，含完整 Guest->VirtIO->Host->Mali-G925 CSF->IRQ->Guest 闭环）
- [x] **Arena 容量可配置（256M / 512M）与节点池碎片管理**：`virt-gzvm.c` 扩 32-bit PCIe MMIO 至 736 MiB，ALS 启动器支持 `256M`/`512M` 切换，`vkbase_arena.c` 预分配 8192 节点池防泄漏
- [x] **真 `KBASE_IOCTL_MEM_ALIAS`、`TILER_HEAP_INIT_V2`、KCPU 异步 `sync_file` 导出（`VK_KHR_external_semaphore_fd`/`fence_fd`）**
- [x] **Guest WSI 零拷贝 `SCANOUT_DMAHEAP` + `SET_SCANOUT_BLOB` 接线 + AFBC modifier + 降提交延迟**：
  - 启用 `-Dplatforms=wayland,x11`，开放 `DRM_FORMAT_MOD_ARM_AFBC(16x16 | SPARSE [| YTR])` 协商与 `SCANOUT_BIND` modifier 透传，`agl.c` 去除 Android `libEGL` 扩展字符串门控并补 XR24/AR24 AFBC R/B swizzle 兼容
  - `kbase_virtio_csf_submit` 实装环形缓冲区余量预算异步流水线 + Host `arena_res` MRU 缓存 / `active_queue_mask` 位图 / 4 KiB 栈缓冲；`panvk_kbase_timeline.c` 改单次快检 + 事件驱动 KCPU `sync_file` 唤醒
  - 真机实测：`vkQueueSubmit` 从 367 µs 降至 **36.0 µs/submit（10.2×）**，`vkQueueWaitIdle` 同步往返从 3453 µs 降至 **1596 µs（2.16×）**，Mali-G925 Wayland `vkmark` 达 **351–425 FPS**
- [x] **GPU Fault/Tiler OOM/Timeout/Queue Fault 单上下文细粒度隔离**：`vkbase_events.c` 区分 `TILER_HEAP_OOM (ENOMEM)`、`TIMEOUT (ETIMEDOUT)`、`QUEUE_FAULT (EFAULT)`、`FATAL_GROUP`/`FATAL_QUEUE (EIO)` 并透传至 Guest `errno`（单元测试通过）；DVS 固件行为与 DVFS 升频联动待继续细化
- [x] **无锁 `fast_ring` 批处理合并 + 零分配提交 + 稳定性与 DVFS 采样深化（2026-12-26）**：
  - `VKBASE_CAP_FAST_RING` 8 KiB SPSC 无锁快速提交环 + 按需 0% CPU 休眠 Host worker 实时镜像 `queue_seqno`；`vkbase_submit.c` 合并就绪同形包共用单次硬件 doorbell（Mali-G925 实测 16 批 -16.7%、64 批 -22.1%）
  - Guest `kbase_virtio_csf_submit` 改为零 `malloc` 零中间拷贝分散-聚集（CPU 提交耗时 -9.5%～-36.8%）；修复过期 `latest_flush` 导致的计算旧值问题（48/48 全过）、QEMU DMA-BUF/软件帧缓冲切换 `SIGSEGV`（`vkbase_set_dmabuf_scanout`）、以及 500 µs 短等待提前超时（`ppoll` 统一截止时间，40/40 通过）
  - Host `panvk-kbase-powerd` DVFS 客户端接入真实队列重叠忙碌时间估算；新增跨端模拟回归套件 `scripts/test-guest-kmod.py`、`test_guest_bridge.c`、`test_guest_wait.c`；完整实测数据归档至 [docs/codex-2026-12-26/RESULTS.md](docs/codex-2026-12-26/RESULTS.md)
- [x] **Host/Guest 稳定性加固 + 长尾等待与 DVFS 突发唤醒 + 宿主机 Mesa 性能优化合入（2026-12-28，离线编译/单测通过，待镜像实测）**：
  - `virtio-kbase`：`vkbase_ccmd.c` 补齐 `handle_bo_sync` 禁 `USER_BUFFER` `MEM_SYNC`、alias 溢出、`csf_submit`/`queue_wait`/`scanout_bind` 边界、`fast_ring` 8 KiB 缓冲；`vkbase_worker_main` 增加 `setpriority(-4)` 与 `idle->busy` `vkbase_dvfs_wake_burst()`、`frame_us_ema`/`presents` 上报；新增 `tests/test_ccmd_fuzz.c` 离线回归（5/5 全过）
  - `mesa-virtio`：合入宿主机 Mesa clean-room 优化（KRAID CR-01 统计/哈希、CR-02 比较/clamp 融合与邻近标量常量复用、CR-03 分级消息延迟调度、CR-08 有上限延迟 BO 释放、CR-09 completion 池复用、CR-10 `PANVK_KBASE_TRIM_TLS`/`BO_PAD_PAGES`/`GPU_UNCACHED_SYSTEM`）与 `VKBASE_GUEST_SPIN_US` 调优
- [ ] **长尾等待实机复测（P1-LONGTAIL-WAIT）**：待镜像实测对比优化前后 1200×2600 P95 提交至完成延迟
- [ ] **独立辅助内核模块 `kmod/kbase_vbridge.ko`**（`ioeventfd/irqfd` 低延迟 CSF 踢队列与 fence 唤醒）
- [ ] **Zink / Wayland / 多进程重度游戏压测与调优**
