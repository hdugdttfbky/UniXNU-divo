# GT6 xnuloader sources (divo fork, loader-v8)

Copied from `author-repo/xnuloader/` (UniXNU divo bring-up tree, not a git repo)
at the point of the loader-v8 fix that reached the iOS 16.7.16 Home Screen on GT6
(RMX3800, 2026-12-22).

## The fix

`loader.c` writes `/chosen` for the XNU device tree. It previously appended the four
security-status properties twice:

1. `certificate-production-status=1`, `effective-production-status-ap=1`,
   `certificate-security-mode=1`, `effective-security-mode-ap=1` (iBoot-like factory
   values), then
2. the ios-sweet development-board tuple
   `certificate-production-status=0`, `effective-production-status-ap=0`,
   `certificate-security-mode=1`, `effective-security-mode-sep=1`.

Apple's flat device tree looks up the first match of a property name, so MobileGestalt
and `mobileactivationd` read tuple (1,1,1,1): `should_hactivate` was never set, and
Setup stayed on "Connect to Mac or to a PC with iTunes". Removing the first block leaves
a single (0,0,1,1) tuple. With that plus the native activation container/records seeded
by `--skip-setup`, Setup is skipped and SpringBoard reaches the Home Screen.

## Build (with the author-repo prefix)

The loader needs the helper headers under `author-repo/xnu/files/...`; build from
`author-repo/xnuloader/` with WSL clang 18:

```sh
clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector \
  -fshort-wchar -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter \
  -DHACKIOS_GIULIA=1 -DHACKIOS_STORAGE_WRITES=0 -DPAYLOAD_BASE=0xA8000000ULL \
  -c loader.c -o loader-v8.obj
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /base:0xB8000000 /timestamp:0 /out:loader-v8.efi loader-v8.obj
python3 mkpayload.py -o ../../work/_usb-payload-v8.bin loader.efi=loader-v8.efi --usb
python3 ../../author-repo/pack-boot-divo.py \
  --mu ../../work/uefi-divo --dtb ../../work/_old_dtb.bin \
  --payload ../../work/_usb-payload-v8.bin --output ../../work/divo-xnuloader-13g-v8.img
```

Hashes: `loader-v8.efi` sha256 `8c19837a8d788a75c72a059784d4ae8cd82ed21a5f8e293bba8a665535802bf9`;
`divo-xnuloader-13g-v8.img` sha256 `3a3a6dc16a43a9fb2fea439ce2a2509ed07c5b5e579dce4744a05c425ee355d7`
(payload sha256 `7be2a004ad2f5c90fdda92e339559a1f7e545e9550e99b2f6a65f4c3785ac284`).
