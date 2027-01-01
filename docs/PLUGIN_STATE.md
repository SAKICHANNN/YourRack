# Checked JUCE source changes

The Windows host uses JUCE 8.0.15 at [91ad83a](https://github.com/juce-framework/JUCE/tree/91ad83ae34a81e0833b1a2b0866f54846370ae53). [The patch script](https://github.com/SAKICHANNN/YourRack/blob/main/scripts/patch-juce-state.py) is the source of the changes. Run it only against a dedicated copy of this revision.

| Area | What changes |
| --- | --- |
| VST3 | State capture, lifecycle handling, reporting of activation latency and deferred restart notifications. |
| LV2 | Pending state capture and handling of state data in the bundled Lilv implementation. |
| Windows paths | UTF-8 support in the bundled Serd and Lilv sources. |
| Windows interface | UI Automation shutdown, DirectX adapter enumeration and Direct2D drawing behavior. |

CMake runs the script when configuring the graph. The script verifies nine source files against known SHA-256 values before writing. It handles already patched inputs and explicitly recognized prior revisions. Unknown contents stop the configuration. Upstream copyright notices and licenses still apply.

For a dedicated local checkout, verify the modifications with the following command.

```sh
python scripts/patch-juce-state.py .deps/JUCE --check
```

To return this copy to its known upstream state, stop all builds using it and run `python scripts/patch-juce-state.py .deps/JUCE --revert`. The next desktop configure will apply the patches again. If the check fails, keep the modified files for inspection and configure with a fresh, dedicated copy of the pinned revision.

For an update, review the upstream changes and the resulting diff, including plugin state round-trips, latency changes, editor open/close, non-ASCII paths and display changes. Updating a hash alone cannot establish compatibility.
