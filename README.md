<p align="center">
  <img src="assets/branding/yourrack-silver.png" alt="YourRack" width="300">
</p>

# YourRack

**A Windows audio rack for listening through headphones, speakers or a DAC.** Route a player or Windows playback through effects, compare the processed sound with the original, and save the chain for next time.

[简体中文](README.zh-CN.md) · [Release notes](docs/RELEASE-0.2.md) · [Build on Windows](docs/BUILDING.md) · [Connect a player](docs/LISTENING.md) · [Security](SECURITY.md)

**Windows x64 · 0.2.0** · The interface is in Simplified Chinese. You can build and edit a rack without a virtual device. To process a player or Windows playback, you need a separate audio input path such as an installed virtual cable.

![Adding a first effect between fixed input and output faders](docs/images/rack.png)

## Start listening

1. [Build the portable ZIP](docs/BUILDING.md#portable-zip) with `python scripts/build-portable.py` and extract the entire folder. Launch `YourRack.exe` as a normal user. Turn down the amplifier or headphones first.
2. For an installed VB-CABLE, send one player to **CABLE Input** in shared mode. In YourRack, open **设置系统声音** or **设置输入和输出**. Use **CABLE Input · 回采** and select your real listening device as output.
3. Choose **只接播放器** to keep Windows defaults unchanged. Start with an empty rack. Check both meters, raise the level gradually, then use **添加效果**. Lower the hardware volume before stopping.

Read the [connection guide](docs/LISTENING.md) for other inputs, Windows default playback and restoring direct sound.

## Explore a rack offline

1. Leave processing stopped and start with an empty rack.
2. In **系统输出** (System Output), press **Ctrl+F** and search for **声场太窄** (the soundstage feels too narrow).
3. Add **直觉调音** (Intuitive Voicing) to the draft and move **横向声场** (Stage Width). Click the number for exact entry or double-click the fader to reset.
4. Save and return. Search again to find the same control at its saved value. Changing a stored rack and connecting Windows playback are separate actions.

With a parallel preset saved and playback stopped, click a channel in **声音组合** to open its effect. If it holds several effects, you'll see a list for just that channel.

<details>
<summary>See an example of advanced routing</summary>

![Two parallel channels and eight effects in the advanced patch view](docs/images/routing.png)

</details>

## What you can do

| Task | Controls |
| --- | --- |
| Build a chain | Connect effects in series, create parallel channels or edit the routing directly. Each channel has its own inserts and level controls. |
| Shape the sound | Use parametric, dynamic or curve EQ, linear-phase options, spectral resonance reduction, crossfeed, convolution and headphone profiles. |
| Use plugins | Load compatible Windows x64 VST3, CLAP and LV2 effects. Bring your own plugins. |
| Compare | Check input and output levels, measure loudness and audition a bypass. Leave headroom when summing parallel channels. |
| Tune playback | Select shared or exclusive WASAPI, or use a compatible ASIO device. Available rates, buffers and sample formats depend on the route. |

Plugin latency, buffering and conversion all contribute to delay. A reported DSP delay alone does not measure end-to-end latency. Exclusive output also does not imply that the whole path is bit-perfect.

## Project status

This release targets the Windows x64 desktop. The portable build runs after extraction and stores user settings separately. A smaller set of DSP and transport tests builds without JUCE. The [virtual driver](drivers/virtual/README.md) and [APO](src/apo/DEPLOYMENT-REVIEW.md) are experimental source projects. The desktop build neither installs them nor needs them to edit a rack. No driver package, commercial plugin or signed installer is included.

[Contributing](CONTRIBUTING.md) · [Build and tests](docs/BUILDING.md) · [JUCE changes](docs/PLUGIN_STATE.md) · [Third-party notices](THIRD_PARTY.md)

## License

The application uses [AGPL-3.0-or-later](LICENSE). The independent virtual driver has its own [Microsoft Public License](drivers/virtual/LICENSE). Libraries, interface headers and data retain their [respective licenses and notices](THIRD_PARTY.md).
