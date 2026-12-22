# GT6 iOS 16.7.16 首次进入主屏幕（2026-12-22）

## 结果

2026-12-22 21:16（北京时间），realme GT6（RMX3800 / divo）以全 RAM 启动方式跑起 iOS 16.7.16（20H392）：
- 白苹果进度条走完后**跳过 Setup / 激活页**，直接进入 **SpringBoard 主屏幕**（状态栏时间、电池、底部 home 条）；
- 主屏小组件可用触摸交互（长按弹出 Remove Widget / Edit Home Screen）；
- 启动过程中 SpringBoard 无退出、0 条崩溃；Setup（com.apple.purplebuddy）不再被拉起；
- 之后在「设置」里“字体加粗”卡在 spinner、底部弹出 spinner 后自动回到主屏重绘；再进入设置列表可见 General / Control Center / Display & Brightness / Home Screen 等条目；
- 21:44 截图显示进入“正在设置语言…”（语言设置 spinner）。

证据截图：
- `hardware/ios16-homescreen/homescreen-widgets.png`（21:16 主屏：状态栏 4:19、小组件占位、home 条）
- `hardware/ios16-homescreen/settings-list.png`（21:41 设置列表）
- `hardware/ios16-homescreen/language-setup.png`（21:44 “正在设置语言…”）

## 成功组合（缺一不可）

| 环节 | 内容 |
| --- | --- |
| 内核 | `work/gui-kernel-payload-ram.bin`（GT6 gui 内核 payload，未改，未重编） |
| 根镜像 | `--gui-layout --skip-setup` 的 12 GiB HFSX RAM root，CI run `51041571135` / artifact `17541126607`，sha256 `587b1b1acb56cef8c9562c75e6f18ecbe72149e9eca35ae873fab488a09d4ddd` |
| 根内容 | ①4 份 Setup 跳过偏好（purplebuddy 等）；②`com.apple.springboard` 含 `MCForceShowCloudConfigurationUI=false`、`BKNoWatchdogs=true`、`FBLaunchWatchdogExceptions={com.apple.purplebuddy:100}`；③**原生容器** `/private/var/containers/Data/System/D90C94C4-F94E-4FCF-8A28-A93BE3846D8E/` 写入 `Library/internal/data_ark.plist`（`-ActivationState Activated` 等）与 `Library/activation_records/activation_record.plist` |
| 启动器 | **`divo-xnuloader-13g-v8.img`**（sha256 `3a3a6dc16a43a9fb2fea439ce2a2509ed07c5b5e579dce4744a05c425ee355d7`），由 `loader-v8.efi`（sha256 `8c19837a8d788a75c72a059784d4ae8cd82ed21a5f8e293bba8a665535802bf9`）打成 XNUP payload |
| 启动流程 | `fastboot boot` → 24×512 MiB `oem ramdisk`/`ramdisk-append` 上传根 → `oem run` |

## 关键修复：loader.c 重复的 /chosen 安全状态属性

`author-repo/xnuloader/loader.c` 在 `/chosen` 写了两次安全状态属性：

1. 先写 iBoot 出厂值：`certificate-production-status=1`、`effective-production-status-ap=1`、`certificate-security-mode=1`、`effective-security-mode-ap=1`；
2. 后写 ios-sweet 开发板值：`certificate-production-status=0`、`effective-production-status-ap=0`、`certificate-security-mode=1`、`effective-security-mode-sep=1`。

Apple 扁平设备树按名字取**第一个**匹配，因此 MobileGestalt / `mobileactivationd` 读到的是 (1,1,1,1)，`DeviceType.init` 不置 `should_hactivate`，Setup 永远停在 "Connect to Mac or to a PC with iTunes"。

删除第 1 组 4 行后，只留 (0,0,1,1)，`mobileactivationd` 走原生 Hactivation 分支；配合原生容器 data_ark + activation_record，Setup 被跳过、进入主屏。

源码与复现命令见 [`loader/README.md`](../loader/README.md)，编译产物在 `hardware/gt6-xnuloader-v8.efi`。

## 根镜像里的激活相关改动（`scripts/ios16_setup.py`）

| 路径 | 内容 |
| --- | --- |
| `com.apple.purplebuddy.plist` | `SetupDone=true`、`SetupFinishedAllSteps=true`、`SetupVersion=11`、`daemonizeNeedsToRun=false` |
| `com.apple.purplebuddy.notbackedup.plist` | 7 个 mini-buddy 标志全 false |
| `com.apple.managedconfiguration.notbackedup.plist` | `LockdownActivationIndicatesCloudConfigurationAvailable=false` |
| `com.apple.springboard.plist` | `MCForceShowCloudConfigurationUI=false`、`BKNoWatchdogs=true`、`FBLaunchWatchdogExceptions={com.apple.purplebuddy:100}` |
| `.../D90C94C4-…/Library/internal/data_ark.plist` | `-ActivationState=Activated`、`-BrickState=false`、`-BuildVersion=20H392`、`-ProductVersion=16.7.16`、`-DataMigrationCompleted=true`、`-PreSydroDataMigrationCompleted=true` |
| `.../D90C94C4-…/Library/activation_records/activation_record.plist` | `ActivationState=Activated`、`BuildVersion=20H392`、`ProductVersion=16.7.16` |
| `.../D90C94C4-…/.com.apple.mobile_container_manager.metadata.plist` | `MCMMetadataIdentifier=com.apple.mobileactivationd`，UUID 同上 |

注：`data_ark` / `activation_record` 的所有者为 501:501、模式 0600，容器为 root:root 0755。
早期尝试（2026-12-22 白天）曾把容器写成自造的 `9E6B5F7A-…`，`mobileactivationd` 未被识别；改用原生 `D90C94C4-…` 后仍停在激活页——真正缺的是 loader 的 `/chosen` 开发板属性被重复属性遮蔽。二者都具备后才进主屏。

## 复现步骤

1. 取 `divo-xnuloader-13g-v8.img`（或按 `loader/README.md` 用 `loader/loader.c` 重编）；
2. 取上面 sha 的 `--skip-setup` 12 GiB 根镜像，切成 24×512 MiB（`work/split-root-act.py` 形式）；
3. `fastboot boot divo-xnuloader-13g-v8.img`；
4. `fastboot -s xnuloader oem ramdisk` + `fastboot -s xnuloader stage chunk_000.bin`，之后每块先 `oem ramdisk-append` 再 `stage`；
5. `fastboot -s xnuloader stage gui-kernel-payload-ram.bin`，`fastboot -s xnuloader oem run`；
6. 等待约 8–10 分钟进度条完成 → 主屏。

## 状态与边界

- `hardware_verified` 仍按仓库惯例标注为实验性 bring-up 记录；该流程只在 RAM 中运行，不改 UFS。
- 主屏当前只显示小组件占位（大面积白块，应用图标区空白）；Settings 中修改"字体加粗"会卡在 spinner，app 图标/部分系统 UI 仍需继续修。
- 无障碍"小白球"（AssistiveTouch）尚未开启；需要修改根内偏好或可写目录后再验证。
- 未验证：Wi-Fi、App Store/DRM、GPU、音频、蜂窝。
