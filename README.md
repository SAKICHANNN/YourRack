<p align="center">
  <img src="assets/branding/yourrack-silver.png" alt="YourRack" width="300">
</p>

# YourRack

**A Windows audio rack for listening through headphones, speakers or a DAC.** Route a player or Windows playback through effects, compare the processed sound with the original, and save the chain for next time.

[简体中文](README.zh-CN.md) · [Build on Windows](docs/BUILDING.md) · [Connect a player](docs/LISTENING.md) · [Security](SECURITY.md)

![YourRack patch view showing two parallel channels, eight effects and fixed input and output controls](docs/images/routing.png)

*The advanced patch view with a demonstration rack. The simpler rack view manages the same connections. The current desktop interface is primarily in Simplified Chinese.*

## Try it without changing your playback device

1. [Build the desktop app](docs/BUILDING.md) and open `YourRack.exe`. Leave processing stopped.
2. In **系统输出** (System Output), press **Ctrl+F** and search for **声场太窄** (the soundstage feels too narrow).
3. Add **直觉调音** (Intuitive Voicing) to the draft and move **横向声场** (Stage Width). Click the number for exact entry or double-click the fader to reset.
4. Save and return. Search again to find the same control at its saved value. Changing a stored rack and connecting Windows playback are separate actions.

With a parallel preset saved and playback stopped, click a channel in **声音组合** to open its effect. If it holds several effects, you'll see a list for just that channel.

Ready to listen? Turn down your amplifier or headphones first. With a separate virtual cable available, choose **只接播放器** to [route a player](docs/LISTENING.md) while leaving Windows playback defaults in place.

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

This is a **source preview**. The Windows x64 desktop application is the main target. A smaller set of DSP and transport tests builds without JUCE. The [virtual driver](drivers/virtual/README.md) and [APO](src/apo/DEPLOYMENT-REVIEW.md) are experimental source projects. The desktop build neither installs them nor needs them to edit a rack. No driver package, commercial plugin or signed installer is included.

[Contributing](CONTRIBUTING.md) · [Build and tests](docs/BUILDING.md) · [JUCE changes](docs/PLUGIN_STATE.md) · [Third-party notices](THIRD_PARTY.md)

## License

The application uses [AGPL-3.0-or-later](LICENSE). The independent virtual driver has its own [Microsoft Public License](drivers/virtual/LICENSE). Libraries, interface headers and data retain their [respective licenses and notices](THIRD_PARTY.md).
