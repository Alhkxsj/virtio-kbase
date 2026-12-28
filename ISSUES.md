# virtio-kbase 问题追踪：已知问题 / 未修 BUG / 后续计划

> 与 [ROADMAP.md](ROADMAP.md) 分工：ROADMAP 记里程碑和进度，本文件记**还没解决**的问题。
> 修复后把条目移到文末「已解决」并注明 commit/日期，不要直接删除。
>
> 优先级：**P0** 阻塞功能/可能崩机 · **P1** 影响正确性或明显性能 · **P2** 体验/可维护性 · **P3** 长期规划

---

## 一、未修 BUG

| ID | 优先级 | 位置 | 描述 | 建议方案 |
|---|---|---|---|---|
| P0-MMU-DUMP | P0 | MT6991 r49p1 | MMU 缺页处理在 CS_INSERT 未按 64 字节对齐时可能持锁转储不退出，三次归档符合此机制。08:25 转储为顶点与分块队列，首个缺页的 VA、类型、来源及内部命令未知。 | 已改提交对齐、整批发布与 USER_BUFFER 映射检查，参考内核两处转储限制 8 行。仅离线模拟，未部署。暂停在本机上测试。 |
| P1-LONGTAIL-WAIT | P1 | `virtio-kbase` / `mesa-virtio` | 1200×2600 三角形绘制 GPU 时间戳 P95 仅 119 µs，但 Guest 提交至完成 P95 达 962.5 µs（37/48 慢帧停在主机提交后至 GPU 首时间戳区间）。 | 已落地优化（待镜像实测验证）：`vkbase_ccmd.c` worker 线程命名 + `setpriority(-4)` 防 CFS 抢占、可调自旋预算 `VKBASE_WORKER_SPIN_US`/`VKBASE_WORKER_BUSY_SPIN_US`、`idle->busy` 立即触发 `vkbase_dvfs_wake_burst()` 并上报真实 `frame_us_ema`/`presents`/`idle_us`；Guest 侧新增 `VKBASE_GUEST_SPIN_US` 调优。 |

## 二、已知问题 / 限制

| ID | 优先级 | 描述 | 备注 |
|---|---|---|---|
| KI-002 | P1 | gzvm 硬上限 10 个 memslot，覆写报 `EFAULT`；`dma_heap`(`VM_PFNMAP`) 不能直接进 Stage-2 | 架构约束：坚持单槽 memfd Arena（256M/512M/1024M），Host-only `dma_heap` 用于零拷贝 scanout |
| KI-003 | P1 | 旧 Guest 把 CSF 事件和 timeline 放在 USER_BUFFER。新版改用宿主原生 CSF_EVENT 页，按实际字节范围读写，停用事件页缓存。 | 模拟双向读写通过。仍须在独立环境核对跨组唤醒、事件读取开销和真实硬件一致性。 |
| KI-004 | P2 | `vkbase_events.c` 已区分 `TILER_HEAP_OOM (ENOMEM)`、`TIMEOUT (ETIMEDOUT)`、`QUEUE_FAULT (EFAULT)`、`FATAL (EIO)` 并按单上下文隔离透传至 Guest；Host `vkbase_device.c` 已接入可选 `panvk-kbase-powerd` DVFS 客户端，实测 GED 满载频率可达 1430 MHz。 | 后续仅剩 DVS 固件行为细测。 |
| KI-006 | P2 | Guest 镜像缺 `libdisplay-info.so.2`，目前靠 `install-guest.sh` 安装到 `/usr/local/lib` | 正式发布可打 `.deb` 包（借鉴 DroidVM `droidvm-guest-additions`） |
| KI-007 | P2 | Termux 端跑分比 chroot 低（代码相同） | 待查：调度器/cgroup、CPU 亲和性、SELinux 域、`nice` 值 |
| KI-009 | P1 | **Guest `llvmpipe`（LLVM 22.1.8）在 MT6991 + `gzvm` 下触发 `SIGILL`（SVE 指令 `0x04a14001`）**：`gzvm` 屏蔽了 SVE 但 LLVM 22 按 `MIDR_EL1` 隐式开启 `+sve` | 已通过 `10-virtio-kbase.sh` 自动走 `Zink + PanVK` 全硬件加速绕过；`softpipe` 模式保留作兜底 |

## 三、硬件安全约束（不是 BUG，但所有改动必须遵守）
- **禁止**向宿主 `/dev/mali0` 直接发手写 CSF 字节码测试；GPU 执行一律走 Mesa PanVK 官方管线。
- **禁止**在 MT6991 上关闭 USER_BUFFER 系统一致性或静默回退到 LOCAL。保持 32–64 KiB 环及 64 字节对齐的 CS_INSERT。环大小本身不能防止内核故障转储无法退出。
- **禁止**对 `USER_BUFFER` Arena 调用 `KBASE_IOCTL_MEM_SYNC`，统一使用 ARM64 纯用户态 `dc cvac/civac + dsb sy`。
- 遇异常先只读排查 `/data/persist_log/pstore/pstore_last_kmsg` 与 `/data/persist_log/DCS/de/psw_multimedia_perf/watchcall_*`，禁止盲猜。
- 测试用户镜像必须加 `-snapshot`；高负载编译用 `nice`/`ionice` + 限制 `JOBS`。

## 四、后续计划（长期 / 待评估）

### PLAN-001（P3）Host 协议解析器改用 Rust
- **目标**：把 `virtio-kbase` Host 端的 ccmd 解码 + 校验层（`src/vkbase_ccmd.c` 的 `vkbase_ctx_submit_ccmd` 分发、各 `handle_*` 的长度/范围/BO 归属检查）用 Rust 重写，作为 Guest→Host 安全边界。
- **动机**：这里是解析不可信 Guest 输入的地方，C 实现易出越界、整数溢出、UAF；Rust 可在编译期消除这类问题。性能不是动机——热路径耗时在 VM-exit/KCPU 往返（实测 ~367 µs/submit），语言开销可忽略。
- **前置条件**：`kbase_proto.h` 协议冻结（Phase 2 结束、版本号稳定）后再做，避免两套实现同步改协议。
- **方案草案**：
  1. 新建 `virtio-kbase/rust/vkbase-proto`（`#![no_std]` 可选），用 `zerocopy`/`bytemuck` 定义 wire 结构，`bindgen` 从 `kbase_proto.h` 生成并 static-assert 布局一致。
  2. 只替换「解析+校验」层，输出已验证的强类型命令，仍调用现有 C 的 `vkbase_mali.c` 执行 ioctl（C ABI `extern "C"`），逐步迁移。
  3. 构建：meson 原生支持 Rust；Android 用 NDK target `aarch64-linux-android`，静态库链进 `libvirtio_kbase.a`。
  4. 参考：crosvm `rutabaga_gfx`、QEMU 新 Rust 设备框架、virglrenderer 的 drm native context 校验逻辑。
- **过渡期替代**：先给 C 解析器加 libFuzzer/AFL fuzz harness（喂随机 ccmd 流，Host 端 mock `/dev/mali0`，**不碰真 GPU**），把 Rust 迁移时的测试集一并积累下来。

### PLAN-002（P3）辅助内核模块 `kbase_vbridge.ko`
- `ioeventfd`/`irqfd` 直通减少 VM-exit；GPU DVFS boost 提示。需先评估 GKI 签名/加载限制。

### PLAN-003（P3）可配置 Arena + 多槽策略
- 512M/1G Arena；评估是否值得占用第 2 个 memslot 做大纹理专用区。

---

## 已解决（归档）

| ID | 日期 | 描述 | 修复 |
|---|---|---|---|
| — | 2026-12-25 | scanout `y0_top=true` 导致画面上下颠倒 | `virtio-gpu-kbase.c` 改 `false` |
| — | 2026-12-25 | 每次翻页重复 dup + `eglCreateImage` + 删纹理 | 按 resource 缓存 `QemuDmaBuf` |
| — | 2026-12-25 | `agl_gl_release_dmabuf` 删除 presenter 正在用的纹理（潜在 UAF） | 先摘 scanout 并等 idle |
| — | 2026-12-25 | dma-buf 导入不带 modifier | `agl.c` 补 `MODIFIER_LO/HI` |
| — | 2026-12-25 | `build.sh` 命中缓存后不再更新 `libvirtio_kbase.a` | 改增量编译 |
| — | 2026-12-25 | `virt-gzvm.c` 全局改 `VIRT_PCIE_MMIO=0x10000000/512M` 影响 VirGL (`virtio-gpu-gl-pci`) 启动 | `virt-gzvm.c` 按设备检测：仅 `virtio-gpu-kbase*` 扩到 `0x10000000/736M`，VirGL/ramfb 严格保持原版 `0x0B000000/16M` |
| BUG-002 | 2026-12-26 | `vkbase_cmd_ctx_destroy` 未清理 dmabuf 且过早删除 `res_map` 导致 Guest `dmesg` 报 `0x1203` | `ctx_destroy` 仅释放缓存 dmabuf 并置 `ctx_id=0`，保留 `res_map` 到 `RESOURCE_UNREF` |
| BUG-003 | 2026-12-26 | `vkbase_arena_free` 动态 `calloc` 失败会静默泄漏区间且无重叠保护 | 预分配 8192 节点池 + 双重释放/重叠区间校验 |
| BUG-004 | 2026-12-26 | `hostmem=256M` 写死无法满足大场景需求 | `virt-gzvm.c` 扩 32-bit PCIe MMIO 至 736 MiB，ALS 启动器新增 `256M`/`512M` 可选 |
| P0-UAF | 2026-12-26 | `virtio-gpu-kbase.c` 异步 fence `cmd->finished=true` 触发 QEMU `address_space_unmap` SIGSEGV | 挂入 `g->fenceq` + 覆写 `vbc->gl_flushed` + 15s 超时保护 + `ctx_destroy/unrealize` 清理 |
| P0-SHMEM | 2026-12-26 | 异步 `BO_WRITE` / `CSF_SUBMIT` 覆写 `shmem rsp_mem[0]` 破坏并发同步响应 | 移除异步 ccmd 写 `rsp_mem` + `get_rsp_ptr()` 边界与容量硬校验 |
| P0-STALL | 2026-12-26 | `QUEUE_WAIT` 阻塞 QEMU 单线程主循环导致音频/输入/显示卡顿 | 新增 `VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE` + 每队列独立 KCPU 队列 + 独立 `ring_idx=1..63` 硬件中断异步等待 |
| P0-DEVLOST | 2026-12-26 | `ZINK: vkQueueSubmit failed (VK_ERROR_DEVICE_LOST)`（`timeline->payload_bo` 滞留 Mali L2） | virtio 下无条件开启 `post_clean_timeline_l2` + 单行 `dc cvac/civac`，关闭 vCPU `WFE` 与 `tlwatch` 紧循环轮询 |
| P0-GDM-SEGV | 2026-12-26 | `gnome-shell` 登录界面每 3 秒 `SIGSEGV (pc=0x0)` 闪黑重启（Zink 无条件调用 `vkGetSemaphoreFdKHR`） | 恢复 `VK_KHR_external_semaphore_fd`/`fence_fd` 并实现真正 KCPU 硬件中断驱动的 `kbase_virtio_export_sync_file()` |
| P0-RING-KE | 2026-12-26 | 旧结论已撤回，64 KiB 环仍复现 | 见未关闭的 P0-MMU-DUMP。 |
| P0-ARENA-ENOSPC | 2026-12-26 | 登录 GNOME 桌面后 256 MiB Arena 耗尽（`gnome-shell` 连续 174 次 `buffer allocation failed: ENOSPC` 卡死退回登录页） | `panvk_physical_device.c` / `panvk_device_memory.c` 拆分为 2 个 Vulkan Heap（Heap 0 `DEVICE_LOCAL` 走 Host `NO_MMAP` Mali SLC Group 6 显存，Heap 1 256 MiB Arena 专供 `HOST_VISIBLE`/scanout）；`kbase_virtio` 收缩 `hv_cache` 至 8 MiB 并支持失败自动回收重试；`VKBASE_MAX_OBJECTS` 扩至 8192 |
| P0-AFBC-SCANOUT | 2026-12-26 | GNOME 桌面 `1200x2600` scanout 画面出现顶部彩色噪点条+蓝色横条纹撕裂（Zink 创建无 modifier 的外部 `OPTIMAL` scanout 时 PanVK 选了 AFBC/U-Interleaved，被 Host 按线性读取） | `panvk_image.c` / `panvk_physical_device.c` 在 `virtio-kbase` 下强制所有外部 dma-buf / DRM modifier 图像走 `DRM_FORMAT_MOD_LINEAR` 并禁外部 CRC（内部渲染目标/纹理仍全速 AFBC/U-Interleaved）；`ui/agl.c` 同分辨率翻页复用纹理改 `glTexSubImage2D` 消除每帧 12.5 MiB 纹理重建闪烁 |
| PRIME | 2026-12-26 | 重复导入关闭仍在使用的 GEM 句柄 | 隔离版 Mesa 用独立 GEM 索引，UBSan 模拟 2048 次并发重复导入通过 |
| STREAM | 2026-12-26 | 外层直接 CALL 没有核对资源边界 | 批次发布前核对命令池区间、分块堆与队列完成地址。事发映射仍未知 |
| DVS | 2026-12-26 | 低版本接口可能丢掉工作区或处理标志 | 拒绝无损传参失败、工作区过短和提前释放。仅模拟 |
| P0-CTX-ISOLATION | 2026-12-26 | 单上下文失败触发设备级 `submission_stopped` 熔断，导致 GDM 切桌面后 `gnome-shell` 永久创建失败黑屏，且 Android 端 `stderr` 丢失 | `vkbase_ctx_fail` 改为单上下文隔离（仅异常 quarantine 熔断设备）；新增 `vkbase_log` 接入 `logcat` |
| KI-001 / BUG-001 | 2026-12-26 | `dma_heap` 纯零拷贝 scanout 与全异步 GPU-to-GPU native fence 显示同步未打通，且 `agl.c` 因 MT6991 `libEGL.so` 省略扩展名字符串拦截 dma-buf 导入 | 打通 `VKBASE_BLOB_ID_DMA_HEAP` + 跨进程 UMM 导入 + `SET_SCANOUT_BLOB` 零拷贝直出；`agl.c` 直接探测 `eglCreateImageKHR` 并用 `EGL_ANDROID_native_fence_sync` + `eglWaitSyncKHR` 在渲染线程 GPU-to-GPU 等待，移除主线程 `eglSwapBuffers` 阻塞 |
| KI-008 | 2026-12-26 | 单槽 Arena 无法突破 512 MiB（highmem MMIO 触发 GZVM `INTERNAL_ERROR`） | `hw/pci/pci.c` (`pci_register_bar`) 与 `virtio-pci.c` 在 GZVM 下统一将所有非 RAM 寄存器 BAR（含 `qemu-xhci` 与 VirtIO modern BAR）强制保持 32-bit，仅 `virtio-gpu-hostmem` 走 64-bit `MMIO64`；`virt-gzvm.c` 为 `virtio-gpu-kbase` 开放 16 GiB 处 4 GiB 64-bit `MMIO64`（无需改 EDK2），完整 ALS 设备拓扑实测正常启动桌面；ALS 开放 `256M`/`512M`/`1024M` 选项 |
| P1-BLK-IO | 2026-12-26 | GZVM 磁盘 I/O 性能损失 84–92%（顺序读 380 MB/s、顺序写 232 MB/s） | 打通 GZVM 直通 MSI-X IRQFD（绕开 BQL，并规避 MTK 内核 `gzvm_irqfd.c` `vfs_poll` 丢事件 bug）+ `virtio-blk` `queue-size=1024` + `io_uring`；实测 `cache=none` 4T 顺序读 2079.6 MiB/s（100% 宿主机原生带宽）、顺序写 1610.9 MiB/s，`cache=writeback` 4T 读 4677.4 MiB/s |
| P0-GZVM-BAR0 | 2026-12-26 | 启动偶发“Display output is not active”（`virtio-pci 0000:00:04.0: bar unexpectedly changed to 0`，probe `-22`） | 反汇编 `gzvm.ko` 确认 `gzvm_vcpu_ioctl` 在 MMIO 退出遇挂起信号返回 `-ERESTARTSYS`；`gzvm-vcpu.c` 移除 `SIG_IPI` 的 `SA_RESTART` 并屏蔽 Android ART/Bionic 异步信号防内核静默重入喂 `0`，`gzvm.c` 补齐被中断 MMIO 写恢复；ALS 真机连续 5/5 次冷启 100% 通过 |
| KI-005 | 2026-12-26 | 外部 dma-buf / WSI 仅锁线性格式且 `mesa-virtio` 缺少 Wayland/X11 WSI 平台 | 重配 `-Dplatforms=wayland,x11`；`panvk_physical_device.c` 开放 16×16 SPARSE (含 YTR) AFBC modifier，`panvk_image.c` + `virtio-gpu-kbase.c` + `agl.c` 打通 `SCANOUT_BIND` modifier 透传与 MT6991 `libGLES_mali` AFBC 采样（去扩展名门控 + XR24/AR24 R/B swizzle 兼容）；实测 `vkmark` Wayland 6 场景 351–425 FPS 无花屏 |
| KI-010 | 2026-12-26 | `vkQueueSubmit` ~367 µs 往返延迟与 `vkQueueWaitIdle` 3453 µs 轮询延迟 | `kbase_virtio_csf_submit` 改环形余量预算异步流水线（满 50% 回退 `SUBMIT_ACK`）+ Host `arena_res` MRU / `active_queue_mask` / 4 KiB 栈缓冲；`panvk_kbase_timeline.c` 改单次快检 + 事件驱动 KCPU `sync_file` 等待；实测 `vkQueueSubmit` 降至 **36.0 µs/submit（10.2×）**，`vkQueueWaitIdle` 往返降至 **1596 µs（2.16×）** |
| P1-FAST-RING | 2026-12-26 | `vkmark --winsys headless` 仅 1,735 分（宿主机 21,874），`vkWaitForFences` 每次掉入 1.5 ms `futex` 盲睡且 GED 锁在 169–338 MHz | 新增 `VKBASE_CAP_FAST_RING`（`shmem` 8 KiB 无锁 SPSC 快速提交环 + 按需 park 0% CPU 的 Host worker 实时镜像 `queue_seqno` + 可选 `panvk-kbase-powerd` DVFS）；修复 `panvk_kbase_sync.c` 1 ms 切片与 `kbase_virtio_queue_wait` `<=2 ms` 阈值冲突；`export_sync_file` 已完成态改本地 `DRM_IOCTL_SYNCOBJ` 零 VM-exit。实测 `vkQueueSubmit` 降至 **0.7–1.0 µs**、`Depth-3` 空循环 **8.8 µs (113,646 FPS)**、`vkQueueWaitIdle` 降至 **81.7 µs**（原 2,105 µs）、GED 满频 **1,430 MHz**、`vkmark --winsys headless` 暴涨 **9×** 达 **15,534 分**（`effect2d` 达宿主机原生的 92.4%） |
| P0-STALE-FLUSH | 2026-12-26 | 逐轮更换输入的计算测试中，原版驱动 3/10（去掉复制版 5/10）轮次读到上一轮旧结果（Guest 读取跨 VM 过期的 `latest_flush` 跳过必要 L2 刷新） | Guest `kbase_csf.c` 在 virtio 路径固定返回 `0`（移除 `kbase_virtio_latest_flush`），Host `vkbase_ccmd.c` 停止发布 `sh->latest_flush` 使旧版 Guest 同时受益；48/48 轮 × 512 次变更输入逐项校验 100% 通过 |
| P0-SCANOUT-UAF | 2026-12-26 | GNOME/GDM 在 DMA-BUF 与软件帧缓冲间切换时 QEMU `SIGSEGV`（`qemu_console_resize` 释放旧 `DisplaySurface` 后 `scanout->ds` 留野指针被 Pixman 读取） | `virtio-gpu-kbase.c` 新增 `vkbase_set_dmabuf_scanout()` 置空 `scanout->ds`、`VIRTIO_GPU_CMD_SET_SCANOUT` 清理 `scanout_dmabuf`、仅在 `qemu_console_has_gl` 时挂接 scanout fence；连续 3 次停启 GDM + 30 轮 Vulkan 压测 0 崩溃 |
| P1-SHORT-WAIT | 2026-12-26 | Host worker 休眠时，Guest 500 µs 短等待在未登记 KCPU 完成通知前即提前返回 `ETIMEDOUT` | `kbase_virtio_queue_wait()` 统一自旋与 `ppoll`/KCPU fence 截止时间，锁外 `nanosleep` 并复核 `queue_generation`/上下文状态；独立短等待回归 40/40 通过 |
| P1-BATCH-COALESCE | 2026-12-26 | 连续小批次提交重复触发硬件 doorbell、Guest 每次提交 `malloc+memcpy`、上报给 `panvk-kbase-powerd` 的 GPU 忙碌时间恒为 0 | Host `vkbase_submit.c`/`vkbase_ccmd.c` 合并已就绪同形 `fast_ring` 包共用单次 `CS_INSERT` 与 doorbell（Mali-G925 实测 16 批 **-16.7%**、64 批 **-22.1%**）；Guest `kbase_csf.c`/`kbase_virtio.c` 改为零分配分散-聚集提交（Guest CPU 提交耗时 **-9.5%～-36.8%**）；Host 基于队列目标/完成序号估算重叠忙碌时间上报调频服务。详见 [docs/codex-2026-12-26/RESULTS.md](docs/codex-2026-12-26/RESULTS.md) |
| P0-RESET-UAF / P0-MULTI-FENCE / P0-BORROWED-VA | 2026-12-27 | QEMU `virtio-gpu-kbase` 缺 `vdc->reset` 导致重启 UAF/双释放；`vkbase_ctx_get_sync_fence` 多队列仅等最后一个队列；`handle_bo_free` 释放 `VKBASE_BO_DMA_HEAP` 未清理借用的 `dmabuf_res` 槽；`fast_ring` 与 `vdrm->reqbuf` 竞态及 `queue_unacked_bytes` 未更新；`gzvm-signal.c` 信号表竞态与 `EEXIST` 死循环；早期冷启跨核迁移偶发 PCI BAR/状态异常 | `virtio-gpu-kbase.c` 补齐 `vdc->reset`、缓存 AFBC modifier 与 `create_blob` 错误路径解绑；`vkbase_ccmd.c` 多队列改 `kcpu_signal_after_cqs_multi`、清理借用 `dmabuf_res`、worker 用 `CLOCK_MONOTONIC`+`trylock`+保持 `host_awake=1`+`MADV_HUGEPAGE`；`gzvm-signal.c` 改双缓冲原子发布；`gzvm-accel-ops.c` 加 15 秒早期启动 1:1 vCPU 亲和性稳定器；`fdmon-io_uring.c` 启用 `IORING_SETUP_COOP_TASKRUN`；`als` 开放每盘 `ioThreads`（1/2/4）与 `virtio-net-pci` 纯 modern 模式 |
| P1-WL-MAILBOX / P1-ZINK-SMALLBAR | 2026-12-27 | Wayland WSI `MAILBOX` 每帧触发 `VIRTGPU_EXECBUFFER` VM-exit 并用数千次/秒 `wl_surface.commit` 淹没 GNOME（`vkmark wayland` 仅 1,523 分）；Guest 2-Heap 拆分剥离 Heap 1 `DEVICE_LOCAL` 致 Zink 退回 staging 拷贝且残留 `non_coherent_timeline` 双重 L2 刷新，且 Guest 跑 Ubuntu 原版 `libgallium-26.2.4` 缺 15 项 PanVK 专用 Zink 优化 | `wsi_common_wayland.c` 按 Vulkan 规范实现单槽 `MAILBOX` `wl_surface.frame` 节流（100% 真 GPU 执行+零 VM-exit `shmem` 等待复用）；`panvk_physical_device.c` 恢复 Heap 1 小 BAR `DEVICE_LOCAL|HOST_VISIBLE|HOST_CACHED|HOST_COHERENT`；`panvk_kbase_compute_queue.inc` 移除过时 `non_coherent_timeline`；`kbase_virtio.c` 复用每设备已发信号 `DRM syncobj`；Guest `/opt/virtio-kbase/zink` 部署 `mesa-virtio` PanVK 专用 Zink 26.3（仅 `IS_KBASE=1` 生效，不影响 VirGL）。实测 `vkmark headless` **17,165**（原生 86.6%）、`vkmark wayland` **12,795**（+740%）、`vkmark xcb` **12,600**、`glmark2 X11` **12,928**（15.5× 提速，超原生 9,145）、`glmark2 wayland` **1,614**（5.0× 提速） |
| P1-CCMD-HARDEN | 2026-12-28 | Host `vkbase_ccmd.c` 存在多处边界/安全隐患：`handle_bo_sync` 对 `USER_BUFFER` Arena 调 `KBASE_IOCTL_MEM_SYNC`、`handle_bo_alias_create` 缺 `stride*count` 溢出校验、`handle_csf_submit` 缺 `nr_entries` 范围及 `find_queue` 空指针检查、`handle_queue_wait` ASYNC_FENCE 未拦 `target_seqno==0`、`handle_scanout_bind` 缺宽高/stride 越界校验、`drain_fast_ring_locked` 栈缓冲仅 4096B 小于 8192B 环；QEMU `vkbase_copy_guest_blob_rect` 缺偏移溢出保护 | 全部补齐边界/溢出/安全约束校验，`local_rec` 扩至 `VKBASE_FAST_RING_SIZE`（8192B），新增离线模糊/边界回归套件 `tests/test_ccmd_fuzz.c`（覆盖畸形头、溢出、BO_SYNC 零 ioctl、EVENT_IO 读写边界、fast_ring 错误单上下文隔离），离线单测 5/5 全过 |
