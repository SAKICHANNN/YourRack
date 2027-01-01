# Building YourRack

The desktop target is Windows x64. Use a short local path and a build directory outside OneDrive or any other synchronizer. Use NTFS for the Windows system-route tests. Run builds and the desktop app as a normal user.

## Windows desktop

Install Visual Studio 2022 or Build Tools 2022 with the **Desktop development with C++** workload and a Windows SDK, CMake 3.22 or newer, Git, and Python 3.10 or newer. The reference build used MSVC 14.44, Windows SDK 10.0.26100, CMake 3.31 and Python 3.14.

### Portable ZIP

Use PowerShell with the tools above on the PATH. This route builds the x64 Release app with the static MSVC runtime, leaves out plugin test fixtures and exports the built-in presets. It also includes the listening guide, headphone data, notices and a SHA-256 manifest. No Python packages are needed.

```powershell
git clone https://github.com/SAKICHANNN/YourRack.git
Set-Location YourRack
python scripts/build-portable.py
```

Extract the entire `dist/YourRack-0.2.0-Windows-x64.zip` and run **YourRack.exe**. Keep the folders beside it. See [Connect a player](LISTENING.md) before using a virtual device. A virtual cable and third-party plugins are separate installs.

Build in a fresh directory when switching between toolchains. The script reuses `build/portable-x64` and refuses to overwrite an existing ZIP. For a second build, use `--output dist/my-build.zip`. Set `--jobs 1` if memory is tight.

### Development build

The following commands build the application with its test fixtures. Start in the parent directory or skip the first two commands if you already have the source tree open.

```powershell
git clone https://github.com/SAKICHANNN/YourRack.git
Set-Location YourRack
cmake -S . -B build/windows -G "Visual Studio 17 2022" -A x64
cmake --build build/windows --config Release --target AuraRack --parallel 2
.\build\windows\AuraRack_artefacts\Release\YourRack.exe
```

The internal target is still named `AuraRack` for compatibility. The executable is **YourRack.exe**. If you hit memory pressure, build with `--parallel 1`. The desktop target includes controlled plugin fixtures by default. None of the commands above install a driver, register an APO or switch playback devices.

For Ninja users, run the next two commands in a **Developer PowerShell for VS 2022** configured for x64.

```powershell
cmake -S . -B build/ninja -G "Ninja Multi-Config" -DCMAKE_CONFIGURATION_TYPES=Release
cmake --build build/ninja --config Release --target AuraRack --parallel 2
```

### Dependencies

With no local override, CMake downloads source archives for [JUCE](https://github.com/juce-framework/JUCE/tree/91ad83ae34a81e0833b1a2b0866f54846370ae53) and [CLAP](https://github.com/free-audio/clap/tree/195b42a004144fab0b3cf95e9c067187d15365b7) and verifies their SHA-256 digests against [CMakeLists.txt](../CMakeLists.txt). The first configure can take several minutes as it also builds `juceaide`.

If a checksum fails, keep verification enabled. [GitHub may change archive compression](https://docs.github.com/en/repositories/working-with-files/using-files/downloading-source-code-archives) without changing the source tree. Report the affected revision and use a dedicated checkout of that exact commit as described below.

To reuse local sources, place dedicated copies at `.deps/JUCE` and `.deps/clap` before configuration. Alternatively, with those paths absent, pass `-DFETCHCONTENT_SOURCE_DIR_JUCE=<absolute path>` and `-DFETCHCONTENT_SOURCE_DIR_CLAP=<absolute path>`. Pin both checkouts to the exact revisions above. **Configuration patches the selected JUCE source tree in place.** Never point it at a shared checkout. Read the [patch notes](PLUGIN_STATE.md) before upgrading.

## DSP tests without the GUI

This subset needs CMake and a C++20 compiler. It builds without Windows audio devices, JUCE, CLAP, or a third-party plugin folder. Use a separate directory so the desktop options stay intact.

```sh
cmake -S . -B build/dsp -DAURA_BUILD_WINDOWS_APP=OFF -DAURA_BUILD_GRAPH=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/dsp --config Release --parallel 2
ctest --test-dir build/dsp -C Release --output-on-failure --no-tests=error
```

This runs 19 tests covering loudness, peak measurement, filtering, convolution, conversion, clocks and capture continuity. Check the embedded impulse responses separately with `python scripts/verify-kemar.py`.

### Windows route contract

From the configured Windows tree, build the two test executables and select the contract test.

```powershell
cmake --build build/windows --config Release --target AuraSystemRouteTests AuraWorkerLifecycleFixture --parallel 2
ctest --test-dir build/windows -C Release -R "^system-route-contract$" --output-on-failure --no-tests=error
```

This check uses a hard link to verify that Windows can distinguish an alias of a running program from an unrelated copy. Keep the executable and test directory on the **same NTFS volume**. On exFAT the hard link cannot be created. A successful test does not certify a physical device or a real-time playback path.

## Windows 中文速查

安装 Visual Studio 2022 的「使用 C++ 的桌面开发」工作负载、Windows SDK、CMake、Git 和 Python。用上方第一组命令或在源码根目录运行 `python scripts/build-portable.py`。将 `dist` 中的 ZIP 完整解压后双击 `YourRack.exe`，保留旁边的数据文件。重新打包可用 `--output dist/my-build.zip` 指定新文件名。首次配置会下载固定版本的依赖，并修改这个项目专用的 JUCE 副本，请勿指向其他项目共用的 JUCE 目录。

内部构建目标是 `AuraRack`，启动文件是 `YourRack.exe`。普通使用无需安装本仓库的驱动或 APO。先看[接线与恢复](LISTENING.md#中文接线指南)。
