# Security policy

YourRack is in active development. Security fixes target the current source on the default branch. No older binary or driver release is maintained here.

## Report privately

Use [Report a vulnerability](https://github.com/SAKICHANNN/YourRack/security/advisories/new) on the repository's **Security** tab. If this option is unavailable, open a public issue asking for a private contact channel without including the vulnerability details.

Describe the affected revision, Windows version, how the issue was reached and what could be affected. Use a minimal example with synthetic data. Never send passwords, private keys, tokens, unredacted logs, personal recordings or third-party plugin binaries.

## Operating boundaries

- Run the desktop application without administrator privileges. Review a preset before loading it, especially if it refers to external plugins or files.
- Native audio plugins execute code. Install only software you trust. A worker process helps contain failures but is not a security sandbox.
- Check the selected output and restoration behavior before connecting Windows playback. Start at low hardware volume and avoid feeding the output back to the input.
- The experimental driver and APO are separate development projects. The normal desktop build does not need driver installation scripts. Do not change system signing policy to test them.
- Treat diagnostics as private. Review them for device identifiers, absolute paths, account names, audio and plugin state before sharing.

## 安全反馈

请通过 [Security 页面私下报告](https://github.com/SAKICHANNN/YourRack/security/advisories/new)。如果当前没有该入口，请只在公开议题中请求私下联系方式，勿公开漏洞细节、设备标识、个人路径、凭据或原始录音。普通桌面使用无需管理员权限。只加载可信插件与预设。
