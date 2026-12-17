# KineWinUnlock 2.0

[简体中文](README.md) · [Release notes](docs/发行说明.md) · [Build guide](docs/构建.md) · [Security](SECURITY.md)

Press Space or click the arrow to return to your Windows desktop when a selected device is connected. Requires Windows 11 22H2 or later on x64. You still need to sign in after boot or sign-out.

## Quick start

1. Extract `KineWinUnlock-2.0.0-win-x64.zip` to a new folder and run `启动管理面板.cmd`. If you downloaded the source, [build the package](docs/构建.md) first.
2. Under 管理 (Manage), choose 安装 (Install) or 更新 (Update) and approve the administrator prompt. First-time setup requires your Windows account password. A PIN won't work.
3. Select devices under 解锁方式 (Unlock methods) and save. Any one connected device is enough.
4. Lock with `Win+L`. Under Sign-in options, select the open padlock. When you see `Kine_Unlocked`, press Space, a character key or Enter, or click the arrow.

## Devices and device-free mode

Choose a Bluetooth device, 2.4 GHz receiver, USB peripheral, dock's USB hub or wired external display. A plugged-in receiver counts even when the mouse is off. A sleeping display may still appear connected.

**无锁 (device-free mode) is off by default. Enabling it lets anyone at the computer unlock your session.** Pause unlocking from the tray before leaving. Local administrators can decrypt the saved password. Avoid shared computers.

To uninstall, run `app\uninstall-admin.cmd`.

[Technical notes](docs/技术说明.md) · [GPL-3.0](LICENSE)
