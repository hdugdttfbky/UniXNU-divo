以 2026-12-22 实机结果更新（见 [docs/IOS16_HOMESCREEN.md](IOS16_HOMESCREEN.md)）：

## 2026-12-22 实机验证：`--skip-setup` 已能让 GT6 直接进主屏幕

- 根构建：`scripts/ios16-root-macos.py --gui-layout --skip-setup --size-gib 12`（CI run `51041571135`，artifact `17541126607`，sha256 `587b1b1a…`）。
- `--skip-setup` 现在除四份 Setup 偏好外，还写入：
  - `com.apple.springboard` 的 `BKNoWatchdogs=true` 与 `FBLaunchWatchdogExceptions={com.apple.purplebuddy:100}`；
  - 原生容器 `/private/var/containers/Data/System/D90C94C4-F94E-4FCF-8A28-A93BE3846D8E/` 下的
    `Library/internal/data_ark.plist`（`-ActivationState Activated` 等）与
    `Library/activation_records/activation_record.plist`（`ActivationState Activated`, `20H392/16.7.16`）。
- 启动器必须使用 **loader-v8**（删掉了 `/chosen` 里重复写的 1,1,1,1 安全状态属性，保留唯一的 (0,0,1,1) 开发板值，`mobileactivationd` 才会选 Hactivation）。见 [`loader/README.md`](../loader/README.md)、`hardware/gt6-xnuloader-v8.efi`。
- 实机结果：进度条走完后**跳过 Setup 与激活页，直接进入主屏幕**；Setup 进程不被拉起，SpringBoard 0 退出。首次启动主屏仅有小组件占位（白色区域），部分设置项（如加粗字体）会卡住，App 图标渲染仍待修。
- 因此 `--skip-setup`（配合 loader-v8 的开发板 `/chosen` 属性）已在 GT6 上实测到达主屏；`hardware_verified` 字段仍按仓库现有构建器的保守标注保留，待后续正式改写。
