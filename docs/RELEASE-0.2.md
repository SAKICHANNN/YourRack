# YourRack 0.2.0

[简体中文](#中文版) · [Build a portable copy](BUILDING.md#portable-zip) · [Audio setup and recovery](LISTENING.md)

## Listening on Windows

Start with **只接播放器** to route a single player. Select the virtual input and a separate listening device, then choose the first effect between the input and output faders. The same effects and channel levels are available in the advanced patch view. Searching for a listening concern such as **声场太窄** takes you to the relevant control.

- The rack opens with six common choices. You can work on a draft with playback stopped. The setup screen, effect list and save action stay reachable in smaller windows.
- A deep shared output buffer can require extra time. **增大缓冲 · 只接播放器** shows the additional delay before starting playback. Manual buffer settings are still available.
- Linear-phase EQ now shares the filter multiplication across both channels while retaining independent audio histories. On deep WASAPI shared queues, the renderer can send the ready part of a block when there is enough audio for the next device wake. It keeps the normal protective stop for a sustained stall.

## Scope of the checks

These tests cover one Windows x64 machine. They use software loopback, render counters and controlled test signals. They cannot certify an amplifier, acoustic output, perceived sound quality or every combination of hardware and plugins.

| What was checked | Observation |
| --- | --- |
| Windows audio routing | Normal and media playback moved to a virtual cable. The test player used the new default. Stopping restored the previous outputs. Communications and recording endpoints stayed unchanged. |
| Effect processing | On a shared USB output, a −6 dB channel change measured −6.00 dB on both channels. With the test EQ engaged, the changes from bypass were −5.72 dB at 996 Hz and +0.76 dB at 3,024 Hz. |
| High sample rate | An earlier build stopped on a missed deadline after 286 seconds. A 600-second retest used a 48 kHz input, a 384 kHz shared output and linear-phase EQ. Five writes deferred part of the work. The final counters showed zero missed processing deadlines, dropped late packets, output clips or timestamp errors. |
| Third-party plugins | A chain of two VST3 effects in parallel with a dry path ran on 48 kHz shared and 44.1 kHz 24-bit exclusive output. Controlled VST3, CLAP and LV2 effects were checked separately. |
| Plugin windows | Two exclusive playback runs switched between the editors, saved the rack, returned from the meter view and released both windows. At 175% display scaling, a separate comparison menu test confirmed the menu stayed above the plugin, accepted the selection and returned to the same editor. |
| Portable build | The packaged executable loaded all 18 factory sessions and produced a nonzero finite signal through each. |

**Known limitation.** In two offline stress runs with a second UI test running, the hidden soothe2 1.1.2 editor did not acknowledge close in time after a save. Later runs passed, including both playback runs above. The cause remains open. Save your rack before switching plugin windows. If an editor stops responding, lower your hardware volume, stop processing and check the Windows playback device before restarting.

The interface is in Simplified Chinese. A virtual cable is required for the setup shown in the guide. Provide your own compatible plugins. The portable build is unsigned. It does not install a driver or register an APO. Before stopping system processing, turn down the hardware volume and review the restore choice. Direct sound can be louder.

## 中文版

在首页先选「只接播放器」，确认输入和输出都有电平，再点「添加效果」。常用效果直接列在两个推子之间。搜「声场太窄」可以打开相应的调音控件。没接设备时也能先编辑、保存效果架。详细步骤见[接线与恢复](LISTENING.md#中文接线指南)。

这版简化了机架、设置和保存操作，优化了高采样率下的线性相位 EQ 与共享输出。遇到缓冲不足，界面会先显示需要增加的延迟。在同一台设备上，旧构建约 286 秒后因处理超时停机。修复版在 48 kHz 输入、384 kHz 共享输出和线性相位 EQ 下连续运行了 10 分钟。5 次延后提交，记录到的处理超时、迟到丢帧、输出削波和时间戳错误均为 0。

实测覆盖一台 Windows x64 电脑。普通和媒体播放经虚拟声卡进入机架，选择停止后恢复时，原来的播放设备恢复正常。两款 VST3 串联后与干声并联，通过了 48 kHz 共享及 44.1 kHz / 24 位独占输出测试。结果来自数字信号和程序计数，仍需在自己的设备上核对音量和听感。

**插件窗口的已知限制**　两轮独占播放中都能切换两款插件、保存机架、从测量页返回并释放窗口。另一次在 175% 缩放下验证了对照菜单能盖住插件窗口并接受选择。离线压力测试中，同时运行另一组界面检查时，soothe2 1.1.2 隐藏面板有两次在保存后关闭超时。后续复测通过，原因仍未查明。切换前建议保存机架。面板失去响应时，先调低硬件音量、停止处理，核对 Windows 输出后再重启应用。

免安装包未签名，虚拟声卡和商业插件需另行准备。停止处理前先调低耳放或音箱音量。恢复原设备会绕过主音量，保留虚拟设备则可能在停止后无声。
