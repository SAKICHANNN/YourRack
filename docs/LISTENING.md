# Connect a player and listen

[中文接线指南](#中文接线指南) · [Build YourRack](BUILDING.md)

Start with one music player and a low hardware volume. This lets you verify the route before making it the Windows default. You can also edit a rack with playback stopped.

![The player-only option on the connection panel with example devices](images/setup.png)

*The screenshot uses test endpoints. Choose your own playback and capture devices.*

## A first route

A virtual cable provides two ends. The player sends audio to the **playback** end. YourRack reads the **recording** end and sends the processed result to a separate physical output.

| Part of the route | Example using an already installed VB-CABLE |
| --- | --- |
| Player output, shared mode | CABLE Input |
| YourRack input, capture mode | CABLE Output |
| YourRack output | The DAC or headphones you actually listen to |

1. Open **系统输出 → 设置系统声音**. Choose the virtual pair and your physical output. Start with shared output, an empty rack and low gain.
2. Choose **只接播放器** (player only). If the panel asks you to check or prepare the route, use **检查接线** or **准备接线** first. A high-rate device may need a larger processing buffer. Review the additional delay before accepting **调至 … 帧 · 只接播放器**, which also starts processing.
3. In the player, select the virtual playback end and start a track. Watch the input meter, then the output meter. Raise hardware volume gradually. Every app sending audio to that same virtual device will pass through the rack.
4. In **效果架**, inserts run from top to bottom. Add one effect and compare at a similar loudness. Select a channel to see its inserts. **高级接线** displays the same rack as a graph. Scroll to zoom and drag the background to pan.

**Choosing the scope.** Player-only mode keeps Windows defaults unchanged. If the cable already carries default playback, other apps may already be using it and the player-only button can be hidden. For a manually prepared route, **输入 ⋯ → 本次接入选项 → 本次仅启动处理** starts processing without switching the default. Choose **接通 Windows 并监听** only when you want to switch normal and media playback to the virtual device. Check the restore option before connecting.

A playback loopback input uses a different configuration. It captures the same playback endpoint the player feeds. Keep the physical output separate and never send YourRack's output back to its input. Start with shared output. Exclusive mode requires a format accepted by the listening device and may occupy it exclusively.

## If you hear silence

- **Neither meter moves.** Check the player's selected output, the cable direction and the Windows volume mixer. A muted entry and a muted physical output are different controls.
- **Only input moves.** Check the inserts, channel mute, solo, output mute and the master setting.
- **Both move.** Confirm the selected physical device and its hardware controls. A software meter cannot tell whether sound reached the headphones.

Before stopping, turn down the hardware. Direct playback may be considerably louder. **停止处理** stops processing. Check the restoration choice first. If the virtual endpoint remains selected, choose the physical output again in Windows and in the player. Use **恢复直出** if offered. Double-clicking the master knob may restore **0 dB**.

## 中文接线指南

建议先只接一个播放器。打开程序后先调低耳放或音箱音量，保留空机架，确认直通正常再加效果。

1. 打开「系统输出 → 设置系统声音」。以已安装的 VB-CABLE 为例，机架输入用「录音端接收」读 **CABLE Output**，输出选自己的 DAC、耳机或音箱，先用共享输出。
2. 点「只接播放器」。如果面板提示先检查或准备，按提示点「检查接线」或「准备接线」。高采样率设备有时需要更大的处理余量。看清增加的延迟再确认「调至 … 帧 · 只接播放器」，确认后会启动处理。
3. 在播放器里用共享模式输出到 **CABLE Input**，播放一首歌。先看输入、输出电平，再慢慢提高硬件音量。其他应用如果也选了这个虚拟入口，声音同样会经过机架。
4. 在「效果架」加一个效果，用相近的响度比较前后差别。效果按从上到下的顺序处理。点通道可以查看它的效果，点「高级接线」能查看同一机架的连线，滚轮缩放，拖动空白处平移。

**要处理哪些声音？**「只接播放器」保留 Windows 默认输出。如果虚拟入口已经是默认播放设备，其他应用可能也在用它，这时可能看不到这个按钮。手动准备好接线后，也可用「输入 ⋯ → 本次接入选项 → 本次仅启动处理」。需要切换 Windows 常规和媒体默认输出时才选「接通 Windows 并监听」，接通前核对停止后的恢复选项。

如果使用「播放端回采」，播放器和机架输入要选同一虚拟播放端。机架的物理输出不能送回输入。独占输出要求设备支持当前格式，使用时其他应用可能无声。

**没声音时**，如果两端都没电平，检查播放器输出、虚拟声卡的两端和 Windows 音量混合器。如果只有输入有电平，检查效果、通道静音、独听和主输出。两端都有电平时，核对物理输出设备和硬件音量。

**停止前先降低硬件音量**。直出会绕过机架音量控制，可能突然变响。点「停止处理」，核对 Windows 和播放器是否回到日常听音设备。如果仍留在虚拟入口，使用「恢复直出」或手动切回。双击主音量旋钮可能会回到 **0 dB**。
