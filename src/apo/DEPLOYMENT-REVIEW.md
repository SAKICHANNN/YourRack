# Audio Processing Object prototype

The main YourRack desktop signal path runs in user space and works independently of this experimental Windows audio effect.

The component and extension INF files are development inputs. The extension targets the project's own experimental root device. This source tree includes no signed package, catalog or registration step. Do not apply the extension to a production endpoint or change system signing policy.

Inspect the `AuraApo` and `AuraApoTests` targets in the [root build](../../CMakeLists.txt). The `apo-contract` test loads a local test build. Passing this test covers the tested interfaces and DSP behavior only. It does not establish registration, driver compatibility, activation by the Windows audio engine or real-time stability on a physical endpoint.

Keep deployment experiments on an isolated test system with a recovery path. A driver or APO release needs separate packaging, signing, real-device verification and rollback testing.
