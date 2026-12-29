# Contributing to YourRack

[Build and test](docs/BUILDING.md) · [Report a security issue](SECURITY.md) · [简体中文](README.zh-CN.md)

For ordinary bugs, describe what you heard or saw, what you expected and the smallest steps that reproduce it. For routing problems, include the connection type, sample rate, buffer size, plugin format and whether bypass changes the behavior. For visual problems, include the window size and display scaling.

Keep device identifiers, file paths and account names out of issue reports. A short synthetic signal or a rack of built-in effects is often enough. Do not upload plugin binaries, copyrighted recordings or unreviewed session files.

## Making a change

1. Start with a focused branch. Keep the visible behavior and any saved-session compatibility requirements explicit.
2. Run the relevant checks from [the build guide](docs/BUILDING.md). Include the commands and their results. A numerical check, a screenshot and a listening test answer different questions.
3. For DSP changes, cover silence, peaks, bypass, block boundaries and relevant sample rates. Disclose added latency and gain. Keep allocation, blocking I/O and UI work outside audio callbacks.
4. For UI changes, check keyboard operation, small windows, display scaling and audio continuity during interaction. For routing work, keep the output recoverable if device selection, plugin loading or worker startup fails.
5. Submit source and small reproducible fixtures only. Preserve original notices and identify the origin and license of new assets or dependencies.

The desktop application, experimental driver and third-party code have distinct licenses. Keep those boundaries intact. See [the notices](THIRD_PARTY.md).

## 中文

普通问题请描述操作顺序、预期和实际结果。声音异常时可补充输入输出方式、采样率、缓冲、插件格式，以及旁通后是否仍能复现。请先删除用户名、本机路径、设备标识和录音等私人信息。涉及安全问题请走[私下报告渠道](SECURITY.md)。

提交改动时请说明影响、验证命令和结果。修改 DSP 时要标明新增延迟及增益变化。修改界面时请检查键盘操作、小窗口和缩放。保留第三方代码、素材和数据的原始许可。
