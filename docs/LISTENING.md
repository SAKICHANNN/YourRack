# Connect a player and listen

[中文接线指南](#中文接线指南) · [Build YourRack](BUILDING.md)

Start with one music player and a low hardware volume. This lets you verify the route before making it the Windows default. You can also edit a rack with playback stopped.

![Connection panel with example devices and a selected preset](images/setup.png)

*The screenshot uses test endpoints. Choose your own playback and capture devices.*

## A first route

A virtual cable provides two ends. The player sends audio to the **playback** end. YourRack reads the **recording** end and sends the processed result to a separate physical output.

| Part of the route | Example using an already installed VB-CABLE |
| --- | --- |
| Player output, shared mode | CABLE Input |
| YourRack input, capture mode | CABLE Output |
| YourRack output | The DAC or headphones you actually listen to |

1. Open **系统输出 → 设置系统声音**. Choose the virtual pair and the physical output. If offered, use **只选设备，暂不接通** to select devices without changing Windows playback.
2. Begin with a direct path and low output gain. **检查接线** or **准备接线** checks the route. Read the next button before clicking. **接通 Windows 并监听** can change Windows playback defaults. To keep other applications unchanged, return to **系统输出** and use **输入 ⋯ → 本次接入选项 → 本次仅启动处理** for this run. Select the virtual cable as the output in your player.
3. Watch the input meter, then the output meter. Raise hardware volume gradually. Add one effect and compare it at a similar loudness.
4. In **效果架**, inserts run from top to bottom. Select another channel to see its inserts. **高级接线** displays the same rack as a graph. Scroll to zoom and drag the background to pan.

A playback loopback input uses a different configuration. It captures the same playback endpoint the player feeds. Keep the physical output separate and never send YourRack's output back to its input. Start with shared output. Exclusive mode requires a format accepted by the listening device and may occupy it exclusively.

## If you hear silence

- **Neither meter moves.** Check the player's selected output, the cable direction and the Windows volume mixer. A muted entry and a muted physical output are different controls.
- **Only input moves.** Check the inserts, channel mute, solo, output mute and the master setting.
- **Both move.** Confirm the selected physical device and its hardware controls. A software meter cannot tell whether sound reached the headphones.

Before stopping, turn down the hardware. Direct playback may be considerably louder. **停止处理** stops processing. Check the restoration choice first. If the virtual endpoint remains selected, choose the physical output again in Windows and in the player. Use **恢复直出** if offered. Double-clicking the master knob may restore **0 dB**.

## 中文接线指南

建议先只接一个播放器。打开程序后先调低耳放或音箱音量，保留空机架，确认直通正常再加效果。

1. 在「系统输出 → 设置系统声音」选好虚拟入口和真正听音的设备。如果只想选好设备，点「只选设备，暂不接通」。
2. 以已经安装的 VB-CABLE 为例，播放器用共享模式输出到 **CABLE Input**。机架用「录音端接收」读 **CABLE Output**，机架输出选择自己的 DAC、耳机或音箱。用「播放端回采」时，播放器和机架输入选择同一虚拟播放端。机架的物理输出不能送回输入。
3. 先「检查接线」或「准备接线」，再核对下一步按钮。只处理播放器时，返回「系统输出」，点「输入 ⋯ → 本次接入选项 → 本次仅启动处理」，再把播放器输出切到虚拟播放端。选择「接通 Windows 并监听」可能切换 Windows 的常规和媒体默认输出。留意停止后的恢复选项。
4. 看输入、输出电平，再慢慢提高硬件音量。「效果架」从上到下依次处理。选中通道可以查看这条声路的效果。点「高级接线」能查看相同机架的连线，滚轮缩放，拖空白处平移。

**没声音时**，如果两端都没电平，检查播放器输出、虚拟声卡的两端和 Windows 音量混合器。如果只有输入有电平，检查效果、通道静音、独听和主输出。两端都有电平时，核对物理输出设备和硬件音量。

**停止前先降低硬件音量**。直出会绕过机架音量控制，可能突然变响。点「停止处理」，核对 Windows 和播放器是否回到日常听音设备。如果仍留在虚拟入口，使用「恢复直出」或手动切回。双击主音量旋钮可能会回到 **0 dB**。
