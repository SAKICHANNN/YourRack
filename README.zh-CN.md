<p align="center">
  <img src="assets/branding/yourrack-silver.png" alt="YourRack" width="300">
</p>

# YourRack

**给 Windows 耳机、音箱和 DAC 使用的系统音频效果架。** 可以只处理一个播放器，也可以让跟随 Windows 默认输出的应用经过同一套 EQ、插件和音量控制。

[English](README.md) · [版本说明](docs/RELEASE-0.2.md#中文版) · [编译与测试](docs/BUILDING.md) · [接线与恢复](docs/LISTENING.md#中文接线指南) · [安全问题](SECURITY.md)

**Windows x64 · 0.2.0**　无需虚拟声卡即可编辑机架。要处理播放器或 Windows 的声音，需要独立音频入口，例如已经安装的虚拟声卡。

![输入和主输出固定在两侧，在中间选第一个效果](docs/images/rack.png)

## 先听到声音

1. 按[编译说明](docs/BUILDING.md#portable-zip)运行 `python scripts/build-portable.py`。完整解压生成的 ZIP，双击 `YourRack.exe`。先调低耳放或音箱音量。
2. 以已安装的 VB-CABLE 为例，在一个播放器里选 **CABLE Input** 共享输出。打开机架首页「设置系统声音」或「设置输入和输出」，输入选 **CABLE Input 的回采**，输出选实际的耳机、音箱或 DAC。
3. 点「只接播放器」，保留 Windows 默认输出。先用空机架，播放后确认两端都有电平，再慢慢提高音量，点「添加效果」。停止前先调低硬件音量。

其他输入方式、接通 Windows 默认声音、停止后恢复原设备，见[接线与恢复](docs/LISTENING.md#中文接线指南)。

## 暂时不接设备，先调听感

1. 从一个空机架开始，保持停止。
2. 在空机架的「系统输出」页按 **Ctrl+F**，搜「声场太窄」。
3. 选择「添加到草稿」，轻推「横向声场」。点下方数字能精确输入，双击推子可复位。
4. 保存并返回。再搜同一句话，打开时就能回到保存过的推子。按通道查找时也可以输入完整通道名，再加空格和听感，例如「Glass 声场太窄」。

如果保存的预设有并联通道，停止处理后可以直接点「声音组合」里的通道名。只有一个效果会直接打开面板，多个效果则列出该通道的效果供你选择。

<details>
<summary>查看进阶接线示例</summary>

![同一机架的高级接线视图，含两条并联通道和八台示例效果器](docs/images/routing.png)

</details>

## 机架里有什么

| 想做什么 | 可以怎么做 |
| --- | --- |
| 调整听感 | 用直觉调音、参数均衡、动态均衡、曲线 EQ、线性相位选项或频谱共振抑制。 |
| 调整耳机和空间 | 试用耳机校正曲线、交叉馈送和卷积。 |
| 添加插件 | 支持兼容的 Windows x64 VST3、CLAP、LV2 效果插件。第三方插件需自行取得。 |
| 串联与并联 | 效果架内从上往下依次处理。要混合多条声路，可以增加并联通道。需要单独接线时再打开「高级接线」。 |
| 比较原声 | 看输入、输出电平，测量响度，再切换处理与原声。并联叠加时请留出电平余量。 |
| 选择设备 | 支持 WASAPI 共享或独占输出，以及兼容的 ASIO 设备。采样率、位深和缓冲范围取决于硬件与当前声路。 |

机架报告的 DSP 延迟只覆盖部分声路，实际延迟还会受到输入输出缓冲、插件和采样率转换影响。选择独占输出也不能保证整条链路逐位不变。

## 项目状态

本版面向 Windows x64。打包后可直接解压运行，用户设置单独保存。可独立编译部分 DSP 与传输测试。[虚拟驱动](drivers/virtual/README.md)和 [APO](src/apo/DEPLOYMENT-REVIEW.md) 尚属实验项目。普通编译不会安装驱动。仓库不含签名安装包、第三方商业插件或驱动包。

桌面应用采用 [AGPL-3.0-or-later](LICENSE)。独立的虚拟驱动采用 [MS-PL](drivers/virtual/LICENSE)。第三方库、接口和数据保留[原有授权与署名](THIRD_PARTY.md)。

[参与贡献](CONTRIBUTING.md) · [JUCE 源码改动](docs/PLUGIN_STATE.md) · [反馈安全问题](SECURITY.md)
