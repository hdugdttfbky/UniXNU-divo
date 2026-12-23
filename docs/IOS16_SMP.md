# GT6 iOS16 SMP 多核启用记录（2026-12-23）

## 结论

realme GT6（RMX3800 / divo / SM8650）在 UniXNU iOS 16.7.16 GUI 内核上已验证多核启动：

- `cpus=2` → `SWEET CPU: 2/2 CPUs initialized, SGI1 verified`
- `cpus=4` → `SWEET CPU: 4/4 CPUs initialized, SGI1 verified`
- `cpus=8` → `SWEET CPU: 8/8 CPUs initialized, SGI1 verified`（6×Cortex-A55 core 0-5 + 2×Cortex-A76 core 6-7，目前按同构 SMP 调度）

## 关键修复（GICR stride）

副核在 `PE_init_cpu() → pe_init_fiq() → find_gicr_pe_base()` 中按 Apple 默认 `GICR_PE_SIZE=0x20000` 步进 GICR 帧，而 SM8650 的 GICR stride 是 `0x40000`（loader DT `/arm-io/gic` 的 `redistributor-stride` 属性），导致 Core1 首次 Data Abort（ESR=0x96000010，FAR=gicr_base+0x80008，pc 在 `_pe_init_fiq+0x14c`）。

修复补丁 `ios16/0079-pe-fiq-gicr-stride.patch`：
- `pe_fiq.c` 增加 `gicr_pe_stride`（默认 `GICR_PE_SIZE`）；
- 启动核在 `pe_init_fiq()` 首次初始化时从 DT 读取 `redistributor-stride`（uint64）；
- `find_gicr_pe_base()` 循环按 `gicr_pe_stride` 步进。

## SMP 补丁链

| 补丁 | 内容 |
| --- | --- |
| `0065-sweet-smp-psci.patch` | SweetCPU 多核：PSCI `CPU_ON`（SMC）、`sweet_secondary_entry`、`startAll` 依次启动、SGI1 验证、topology `ml_set_max_cpus` |
| `0078-sweet-smp-8-cores.patch` | `SWEET_SMP_MAX_CPUS=8`，放开 A76 大核（0x600/0x700） |
| `0079-pe-fiq-gicr-stride.patch` | GICR stride 从 DT `redistributor-stride` 读取 |

`scripts/prepare-ios16.py` 的 GUI profile 自动应用这些补丁。

## 验证方法

1. CI：`ios16-xnu.yml`（profile=gui, touch=true）→ artifact `gt6-ios16-xnu`；`profile/kernel.macho` 包含 `redistributor-stride`、`sweet_secondary_entry`、`SWEET CPU:` 等字符串。
2. 本地打包 payload：`make-ram-payload.py kernel.macho out.bin --cmdline "... cpus=N bootcpu=0 ... sweetfb_hz=30 sweetfb_noconsole=1"`。
3. 全 RAM 启动（`fastboot boot divo-xnuloader-13g-v8.img` → 24×512MiB root → stage payload → `oem run`）。
4. COM39 控制台发送 `replay`：确认日志有 `SWEET CPU: requested=N selected=N`、各核 `PSCI CPU_ON rc=0`、`came alive; SGI1 OK`、`N/N CPUs initialized`；再 `sample` 确认 SpringBoard/backboardd 存活、无 panic。

## 已知事项

- `sweetfb_noconsole=1` 必须保留：去掉后 fbcon 会持续把内核日志画到帧缓冲上，遮挡 UI 截图；仅在需要看 panic 时临时去掉。
- `cpus=2` 首次启动到进度条结束耗时约 1 小时（极慢），`cpus=4`/`cpus=8` 的实测进度同样偏慢，功能正常。后续可进一步排查进度慢的原因（launchd 服务循环等）。
- 当前为同构 SMP：调度器未区分 A76 与 A55 性能差异（无 AMP/性能域），需后续优化。
- 副核 panic 后无 watchdog 自动复位（`wdt_arm()` 仅对 redwood 生效），失败需长按电源重启。

## 产物

- `work/gt6-kernel-artifact-v8/`（CI run 51210176255，artifact 17611923548，commit 6362ffc，kernel sha256 `44f81007…`）
- `work/gui-kernel-payload-ram-cpus2-v8.bin` / `-cpus4-v8.bin` / `-cpus8-v8.bin`
- `work/xnu-console-cpus2-v8.log`、`work/com-replay4.log`、`work/com-replay8.log`
