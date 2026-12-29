#include "DigitalLoopbackPanel.h"
#include "HifiLookAndFeel.h"
#include "measurement/DigitalLoopback.h"
#include "transport/AsioOutput.h"
#include <juce_cryptography/juce_cryptography.h>
#include <cmath>
#include <optional>

namespace aura
{
namespace
{
juce::String cn(const char* value) { return juce::String::fromUTF8(value); }
bool truth(const juce::var& value) { return value.isBool() && bool(value); }
bool integer(const juce::var& value) { return value.isInt() || value.isInt64(); }
using Signal = measurement::DigitalLoopback;
bool equalsInteger(const juce::var& value, int64_t expected)
{ return integer(value) && juce::int64(value) == expected; }
std::optional<Signal::Timing> inspectedTiming(const juce::var& inspection)
{
    const auto rate = inspection["currentRate"], frames = inspection["preferredFrames"];
    if (!truth(inspection["supportedClock"]) || !(integer(rate) || rate.isDouble())
        || !integer(frames) || juce::int64(frames) < 1 || juce::int64(frames) > Signal::maxBlock
        || !Signal::Timing::supports(double(rate), uint32_t(int(frames)))) return {};
    return Signal::Timing{uint32_t(double(rate)), uint32_t(int(frames))};
}
juce::var readJson(const juce::File& file)
{
    juce::var value;
    if (file.existsAsFile() && file.getSize() > 0 && file.getSize() <= 1024 * 1024)
        juce::JSON::parse(file.loadFileAsString(), value);
    return value;
}
bool copyRackSnapshot(const juce::File& source, const juce::File& destination, juce::String& hash, juce::String& error)
{
#if JUCE_WINDOWS
    struct FileHandle
    {
        HANDLE value = INVALID_HANDLE_VALUE;
        ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    } input, output;
    input.value = CreateFileW(source.getFullPathName().toWideCharPointer(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER size{};
    if (input.value == INVALID_HANDLE_VALUE || GetFileType(input.value) != FILE_TYPE_DISK
        || !GetFileSizeEx(input.value, &size) || size.QuadPart <= 0 || size.QuadPart > 32 * 1024 * 1024)
    { error = cn("机架文件正在写入、无法读取或超过 32 MiB。"); return false; }
    juce::MemoryBlock bytes(size_t(size.QuadPart)); DWORD read = 0;
    if (!ReadFile(input.value, bytes.getData(), DWORD(bytes.getSize()), &read, nullptr) || size_t(read) != bytes.getSize())
    { error = cn("未能完整读取机架文件；未开始测量。"); return false; }
    hash = juce::SHA256(bytes).toHexString();
    output.value = CreateFileW(destination.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    if (output.value == INVALID_HANDLE_VALUE || !WriteFile(output.value, bytes.getData(), DWORD(bytes.getSize()), &written, nullptr)
        || size_t(written) != bytes.getSize() || !FlushFileBuffers(output.value))
    { error = cn("无法保存本次机架快照；未开始测量。"); return false; }
    return true;
#else
    juce::ignoreUnused(source, destination, hash); error = "Windows measurement only"; return false;
#endif
}
}
DigitalLoopbackPanel::DigitalLoopbackPanel()
{
    setComponentID("digital-loopback-measurement");
    readChannels.setButtonText(cn("读取通道")); run.setButtonText(cn("测量 4 秒")); records.setButtonText(cn("本次记录"));
    connected.setButtonText(cn("已在声卡面板接好数字回环"));
    mode.addItem(cn("设备直通"), direct);
    mode.addItem(cn("当前已保存机架"), currentRack);
    mode.addItem(cn("其他已保存机架…"), savedFile);
    mode.setSelectedId(direct, juce::dontSendNotification);
    rackFile.setButtonText(cn("选择已保存机架…"));
    addAndMakeVisible(mode); addAndMakeVisible(rackFile); addChildComponent(currentRackName);
    currentRackName.setComponentID("current-saved-rack-name");
    currentRackName.setColour(juce::Label::textColourId, hifi::ink);
    mode.onChange = [this] { invalidate(); refreshAvailability(); };
    rackFile.onClick = [this] { chooseRack(); };
    for (auto* box : {&driver, &inputL, &inputR, &outputL, &outputR})
    {
        addAndMakeVisible(box);
        box->onChange = [this]
        {
            connected.setToggleState(false, juce::dontSendNotification);
            invalidate(); refreshAvailability();
        };
    }
    driver.setComponentID("loopback-driver");
    mode.setTitle(cn("测量路径"));
    const auto identify = [](juce::ComboBox& choice, const char* caption)
    {
        choice.setTitle(cn(caption));
        choice.setTextWhenNothingSelected(cn(caption));
    };
    identify(driver, "选择支持 Loopback 的 ASIO 声卡");
    identify(outputL, "选择左输出"); identify(outputR, "选择右输出");
    identify(inputL, "选择左 Loopback 输入"); identify(inputR, "选择右 Loopback 输入");
    driver.onChange = [this]
    {
        inspection = juce::var(); rateText.clear();
        for (auto* box : {&inputL, &inputR, &outputL, &outputR}) box->clear(juce::dontSendNotification);
        connected.setToggleState(false, juce::dontSendNotification);
        readChannels.setTooltip({});
        invalidate(); refreshAvailability();
    };
    for (auto* button : {&readChannels, &run, &records}) addAndMakeVisible(button);
    addAndMakeVisible(connected);
    connected.onClick = [this] { invalidate(); refreshAvailability(); };
    connected.setTooltip(cn("确认所选左右输出已接到对应的 Loopback 输入。更改任何通道后请重新确认。"));
    readChannels.onClick = [this] { query(); };
    run.onClick = [this] { if (active()) requestStop(); else measure(); };
    records.onClick = [this] { if (!active() && runDirectory.isDirectory()) runDirectory.startAsProcess(); };
    std::string error;
    for (const auto& entry : AsioOutput::enumerate(error))
    {
        driverIds.add(juce::String(entry.id.c_str()));
        driver.addItem(juce::String(entry.name.c_str()), driverIds.size());
    }
    if (driverIds.isEmpty()) driver.setTextWhenNothingSelected(cn("未找到 ASIO 声卡"));
    refreshAvailability();
}
DigitalLoopbackPanel::~DigitalLoopbackPanel()
{
    stopTimer(); onActivityChanged = {}; process.requestStop();
}
void DigitalLoopbackPanel::setRecordRoot(const juce::File& directory) { if (!active()) { root = directory; refreshAvailability(); } }
void DigitalLoopbackPanel::invalidate()
{
    qualified = false; lag = {}; returnLag = {}; preparedPdc = excludedMachines = 0;
    status.clear(); repaint();
}
void DigitalLoopbackPanel::refreshAvailability()
{
    const bool idle = !active();
    const bool locked = idle && canOperate && !canOperate();
    const bool allowed = idle && canOperate && !locked && root != juce::File();
    driver.setEnabled(allowed && !driverIds.isEmpty());
    const bool useCurrent = mode.getSelectedId() == currentRack;
    if (idle && useCurrent)
    {
        const auto freshRack = currentSavedRack ? currentSavedRack() : juce::File();
        if (freshRack != displayedCurrentRack)
        {
            displayedCurrentRack = freshRack;
            invalidate();
        }
        currentRackName.setText(freshRack == juce::File() ? cn("没有可用的已保存机架") : freshRack.getFileName(),
            juce::dontSendNotification);
        currentRackName.setTooltip(freshRack.getFullPathName());
    }
    mode.setEnabled(allowed); rackFile.setVisible(mode.getSelectedId() == savedFile); rackFile.setEnabled(allowed);
    currentRackName.setVisible(useCurrent);
    readChannels.setEnabled(allowed && driver.getSelectedId() > 0);
    const auto timing = inspectedTiming(inspection);
    const bool stereoAvailable = timing && inputL.getNumItems() >= 2 && outputL.getNumItems() >= 2;
    const bool reading = !idle && !measuring;
    const bool layoutChanged = stereoAvailable != outputL.isVisible();
    readChannels.setVisible(!reading);
    run.setVisible(stereoAvailable || !idle);
    connected.setVisible(stereoAvailable);
    for (auto* box : {&inputL, &inputR, &outputL, &outputR})
    {
        box->setVisible(stereoAvailable);
        box->setEnabled(allowed && stereoAvailable);
    }
    if (layoutChanged || (reading && run.getBounds() != readChannels.getBounds())) resized();
    const bool pairsSelected = stereoAvailable && inputL.getSelectedId() > 0 && inputR.getSelectedId() > 0
        && outputL.getSelectedId() > 0 && outputR.getSelectedId() > 0
        && inputL.getSelectedId() != inputR.getSelectedId() && outputL.getSelectedId() != outputR.getSelectedId();
    if (idle && !pairsSelected) connected.setToggleState(false, juce::dontSendNotification);
    connected.setEnabled(allowed && pairsSelected);
    const bool rack = usesRack();
    const bool rackAvailable = !rack || (useCurrent ? displayedCurrentRack : selectedRack).existsAsFile();
    const bool rackBuffer = timing && timing->block % Signal::graphFrames == 0;
    const bool ready = pairsSelected && (!rack || rackBuffer) && connected.getToggleState() && rackAvailable;
    run.setEnabled(active() || (allowed && ready));
    run.setButtonText(cn(reading ? "停止读取" : !idle ? "停止测量" : rack ? "测量机架" : "测量 4 秒"));
    const bool hasRecord = idle && runDirectory.isDirectory();
    records.setVisible(hasRecord);
    records.setEnabled(hasRecord);
    if (idle && status.isEmpty())
    {
        status = cn(driverIds.isEmpty() ? "这项测量需要 ASIO 声卡和数字回环。缓冲短测可从测量概览进入。"
            : driver.getSelectedId() <= 0 ? "先在上方选择 ASIO 声卡。"
            : !inspection.isObject() ? "点击「读取通道」查看可用的输出和 Loopback 输入。"
            : !timing ? "当前 ASIO 采样率或首选缓冲无法用于测量。"
            : rack && !rackBuffer ? "机架测量需要 256 帧的整数倍缓冲。设备直通可使用当前缓冲。"
            : inputL.getNumItems() < 2 ? "未找到一对 Loopback 输入。请核对声卡的回环设置，再读取通道。"
            : outputL.getNumItems() < 2 ? "声卡未提供双通道输出。请选择其他 ASIO 声卡。"
            : inputL.getSelectedId() <= 0 || inputR.getSelectedId() <= 0 || outputL.getSelectedId() <= 0 || outputR.getSelectedId() <= 0 ? "选择左右输出与对应的 Loopback 输入。"
            : inputL.getSelectedId() == inputR.getSelectedId() || outputL.getSelectedId() == outputR.getSelectedId() ? "左右不能选择同一通道。"
            : !connected.getToggleState() ? "确认声卡面板中的数字回环接线。"
            : rack && !rackAvailable ? "先保存当前机架，或选择其他已保存机架。"
            : rack ? "将测量所选机架。效果改变标记时可能无法确定延迟。" : "接线已确认。测量将发送 4 秒低电平标记。");
    }
    if (layoutChanged || blockedByPlayback != locked || lastPanelStatus != status)
    {
        blockedByPlayback = locked;
        lastPanelStatus = status;
        repaint();
    }
}
void DigitalLoopbackPanel::query() { launch(false); }
void DigitalLoopbackPanel::chooseRack()
{
    if (active() || !canOperate || !canOperate()) return;
    chooser = std::make_unique<juce::FileChooser>(cn("选择已保存的声音机架"), selectedRack, "*.aura", true);
    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [safe = juce::Component::SafePointer<DigitalLoopbackPanel>(this)](const juce::FileChooser& dialog)
        {
            if (!safe || safe->active() || !safe->canOperate || !safe->canOperate()) return;
            const auto chosen = dialog.getResult(); if (!chosen.existsAsFile()) return;
            safe->selectedRack = chosen; safe->rackFile.setButtonText(chosen.getFileName());
            safe->rackFile.setTooltip(chosen.getFullPathName()); safe->invalidate(); safe->refreshAvailability();
        });
}
void DigitalLoopbackPanel::measure()
{
    const auto presentedRack = displayedCurrentRack;
    refreshAvailability();
    if (!run.isEnabled()) return;
    if (mode.getSelectedId() == currentRack && presentedRack != displayedCurrentRack)
    {
        status = cn("当前机架已更新，请核对名称后再测量。"); repaint(); return;
    }
    launch(true);
}
void DigitalLoopbackPanel::launch(bool capture)
{
    if (active() || !canOperate || !canOperate() || driver.getSelectedId() <= 0 || root == juce::File()) return;
    const auto timing = inspectedTiming(inspection);
    if (capture && !timing) return;
    if (root.createDirectory().failed()) { status = cn("无法创建测量记录目录。"); repaint(); return; }
    measuring = capture; qualified = false;
    if (!capture)
    {
        readChannels.setTooltip({});
        inspection = juce::var(); rateText.clear();
        for (auto* box : {&inputL, &inputR, &outputL, &outputR}) box->clear(juce::dontSendNotification);
        connected.setToggleState(false,juce::dontSendNotification);
    }
    runDirectory = root.getChildFile(juce::Uuid().toString()); // The helper alone creates this fresh leaf.
    juce::StringArray args{capture ? "--measure" : "--inspect", driverIds[driver.getSelectedId() - 1], runDirectory.getFullPathName()};
    if (capture)
    {
        auto name = [&](const char* key, int index)
        {
            for (const auto& item : *inspection[key].getArray()) if (int(item["index"]) == index) return item["name"].toString();
            return juce::String();
        };
        args.addArray({"--input", juce::String(inputL.getSelectedId() - 1), juce::String(inputR.getSelectedId() - 1),
            "--output", juce::String(outputL.getSelectedId() - 1), juce::String(outputR.getSelectedId() - 1), "--confirmed-digital-loopback"});
        rackSnapshotHash.clear(); rackSnapshot = {};
        if (usesRack())
        {
            rackSnapshot = root.getChildFile(runDirectory.getFileName() + ".rack.aura");
            juce::String error;
            const auto& source = mode.getSelectedId() == currentRack ? displayedCurrentRack : selectedRack;
            if (!copyRackSnapshot(source, rackSnapshot, rackSnapshotHash, error))
            { status = error; refreshAvailability(); return; }
            args.addArray({"--rack-snapshot", rackSnapshot.getFullPathName(), "--rack-sha256", rackSnapshotHash});
        }
        args.addArray({"--clock", juce::String(timing->rate), juce::String(timing->block)});
        args.addArray({"--channel-names", name("inputs",inputL.getSelectedId()-1), name("inputs",inputR.getSelectedId()-1),
            name("outputs",outputL.getSelectedId()-1), name("outputs",outputR.getSelectedId()-1)});
    }
    // Acquire the product interlock before the helper can load a provider.
    announced = true; if (onActivityChanged) onActivityChanged(true);
    const bool launched = process.start(juce::File::getSpecialLocation(juce::File::currentExecutableFile), args);
    status = cn(!capture ? "正在读取所选声卡通道…" : usesRack() ? "正在载入机架并测量数字返回…" : "正在发送低电平标记并测量数字回环…");
    if (process.active()) startTimer(100);
    else
    {
        const auto snapshot = process.poll(); status = cn("无法启动测量：") + snapshot.error;
        announced = false; if (onActivityChanged) onActivityChanged(false);
    }
    juce::ignoreUnused(launched); refreshAvailability();
}
void DigitalLoopbackPanel::requestStop()
{
    if (active()) { process.requestStop(); status = cn("正在停止测量并释放声卡…"); repaint(); }
}
void DigitalLoopbackPanel::loadInspection()
{
    inspection = readJson(runDirectory.getChildFile("inspection.json"));
    if (!inspection.isObject() || !inspection["inputs"].isArray() || !inspection["outputs"].isArray())
    { inspection = juce::var(); status = cn("通道记录无效；未开始测量。"); return; }
    for (auto* box : {&inputL, &inputR, &outputL, &outputR}) box->clear(juce::dontSendNotification);
    auto fill = [&](const char* key, juce::ComboBox& left, juce::ComboBox& right, bool loopback)
    {
        for (const auto& item : *inspection[key].getArray())
        {
            const auto name = item["name"].toString(); const auto index = item["index"];
            if (!integer(index) || int(index) < 0 || int(index) >= 4096 || (loopback && !name.containsIgnoreCase("loopback"))) continue;
            const auto label = juce::String(int(index) + 1) + cn(" · ") + name;
            left.addItem(label, int(index) + 1); right.addItem(label, int(index) + 1);
        }
    };
    fill("inputs", inputL, inputR, true); fill("outputs", outputL, outputR, false);
    connected.setToggleState(false, juce::dontSendNotification);
    rateText = juce::String(double(inspection["currentRate"]) / 1000.0, 1) + " kHz  /  " + inspection["preferredFrames"].toString() + " frames";
    status.clear();
}
bool DigitalLoopbackPanel::loadMeasurement()
{
    const auto result = readJson(runDirectory.getChildFile("measurement.json"));
    const auto selected = readJson(runDirectory.getChildFile("selected.json"));
    const auto values = result["analysis"]["lagFrames"];
    const auto inputs = selected["input"], outputs = selected["output"];
    const bool rack = usesRack();
    const auto timing = inspectedTiming(inspection);
    if (!timing || !Signal::Timing::supports(timing->rate, timing->block, rack)) return false;
    const auto preparedLatency = result["rack"]["preparedLatencyFrames"];
    if (rack && (!integer(preparedLatency) || juce::int64(preparedLatency) < 0 || juce::int64(preparedLatency) > Signal::maxPdc)) return false;
    const int pdc = rack ? int(preparedLatency) : 0;
    const auto frames = timing->measurementFrames(rack, uint32_t(pdc));
    const auto retained = result["retainedFrames"];
    if (rack && (result["mode"].toString() != "saved-rack" || !truth(result["processedOutputWitnessQualified"])
        || !truth(result["outputWitness"]["qualified"]) || result["rackFailure"].toString().isNotEmpty()
        || !equalsInteger(result["rack"]["preparedSampleRate"], timing->rate) || !equalsInteger(result["rack"]["preparedBlockFrames"], Signal::graphFrames)
        || !equalsInteger(result["rack"]["nativeBlockFrames"], timing->block)
        || result["rack"]["snapshotSha256"].toString() != rackSnapshotHash)) return false;
    if (!equalsInteger(result["schema"], 2) || result["mode"].toString() != (rack ? "saved-rack" : "direct")
        || !truth(result["started"]) || !truth(result["qualified"]) || !truth(result["primaryHealthy"]) || !truth(result["analysis"]["qualified"])
        || !result["cancelled"].isBool() || bool(result["cancelled"]) || !equalsInteger(result["rate"], timing->rate)
        || !equalsInteger(result["block"], timing->block) || !equalsInteger(result["primaryFrames"], timing->signalFrames())
        || !equalsInteger(result["measurementFrames"], frames) || !integer(retained)
        || juce::int64(retained) < frames || juce::int64(retained) > timing->captureFrames(frames) || int(retained) % timing->block != 0
        || !values.isArray() || values.size() != 2
        || !inputs.isArray() || inputs.size() != 2 || !outputs.isArray() || outputs.size() != 2) return false;
    for (int c = 0; c < 2; ++c)
    {
        const int expectedIn = (c ? inputR : inputL).getSelectedId() - 1, expectedOut = (c ? outputR : outputL).getSelectedId() - 1;
        const auto value = juce::int64(values[c]);
        if (!integer(values[c]) || value <= 0 || value <= pdc - Signal::search || value >= pdc + Signal::search
            || !equalsInteger(inputs[c], expectedIn) || !equalsInteger(outputs[c], expectedOut)) return false;
        if (rack)
        {
            const auto witness = result["outputWitness"]["lagFrames"];
            if (!witness.isArray() || witness.size() != 2 || !integer(witness[c])
                || juce::int64(witness[c]) <= 0 || juce::int64(witness[c]) >= Signal::search) return false;
            returnLag[size_t(c)] = int(witness[c]);
        }
        lag[size_t(c)] = int(values[c]);
    }
    preparedPdc = pdc; excludedMachines = rack ? int(result["rack"]["intentionallyExcludedMachines"]) : 0;
    return true;
}
void DigitalLoopbackPanel::timerCallback()
{
    const auto snapshot = process.poll(); if (snapshot.active) return;
    stopTimer(); qualified = false;
    if (snapshot.forced) status = cn("测量进程未正常退出，已强制收尾；结果作废，请检查声卡状态。");
    else if (snapshot.cancelled) status = snapshot.error.isNotEmpty() ? cn("测量超时或取消异常；结果作废。 ")+snapshot.error : cn("测量已取消；声卡已释放，未采用部分结果。");
    else if (!snapshot.exitCodeValid || snapshot.exitCode != 0 || snapshot.error.isNotEmpty())
    {
        const auto error = readJson(runDirectory.getChildFile("error.json"))["error"].toString();
        if (!measuring)
        {
            const auto detail = error.isNotEmpty() ? error : snapshot.error;
            status = cn("读取通道失败。确认声卡已连接、驱动已安装且未被占用，再点击读取通道。");
            readChannels.setTooltip(detail.isNotEmpty() ? status + "\n" + detail : status);
        }
        else
        {
            const auto measurement = readJson(runDirectory.getChildFile("measurement.json"));
            const auto reason = measurement["rackFailure"].toString();
            const bool markerOnly = truth(measurement["primaryHealthy"]) && truth(measurement["outputWitness"]["qualified"])
                && !truth(measurement["analysis"]["qualified"]) && int(measurement["afterStopDriverError"]) == 0
                && int(measurement["afterStopClipped"]) == 0 && int(measurement["afterStopConversionFailures"]) == 0;
            status = cn("测量未完成：") + (error.isNotEmpty() ? error : reason.isNotEmpty() ? reason
                : markerOnly ? cn("机架输出已匹配，但原标记受处理影响；延迟未采用。") : snapshot.error.isNotEmpty() ? snapshot.error : cn("未取得有效回环；请检查通道与接线。"));
        }
    }
    else if (measuring)
    {
        qualified = loadMeasurement(); status = cn(!qualified ? "结果未通过核对；请检查通道与接线。"
            : usesRack() ? "机架输出及左右标记均已识别 · 机架＋返回合计" : "左右标记均已识别 · 数字回环延迟");
        if (qualified && excludedMachines > 0) status += cn(" · ") + juce::String(excludedMachines) + cn(" 台已排除机器未参与");
    }
    else loadInspection();
    if (announced) { announced = false; if (onActivityChanged) onActivityChanged(false); }
    refreshAvailability();
}
void DigitalLoopbackPanel::resized()
{
    const int right = getWidth() - 24;
    const int action = right - 208;
    const int split = (right + 108) / 2;
    driver.setBounds(24, 66, action - 38, 32); readChannels.setBounds(action, 66, 208, 32);
    mode.setBounds(24, 108, 248, 28); rackFile.setBounds(284, 108, right - 284, 28);
    currentRackName.setBounds(rackFile.getBounds());
    outputL.setBounds(108, 160, split - 121, 32); outputR.setBounds(split + 13, 160, right - split - 13, 32);
    inputL.setBounds(108, 200, split - 121, 32); inputR.setBounds(split + 13, 200, right - split - 13, 32);
    connected.setBounds(24, 236, action - 38, 32);
    run.setBounds(outputL.isVisible() ? juce::Rectangle<int>(action, 236, 208, 36) : readChannels.getBounds());
    records.setBounds(right - 144, 370, 144, 30);
}
void DigitalLoopbackPanel::paint(juce::Graphics& g)
{
    hifi::rackFace(g, getLocalBounds().reduced(6), hifi::RackRole::lane);
    auto text = [&](const juce::String& s, int x, int y, int w, int h, float size, juce::Colour colour)
    { hifi::screenText(g, s, {x,y,w,h}, size, colour); };
    const int right = getWidth() - 24, mid = getWidth() / 2;
    text(cn("数字回环测量"),24,18,mid - 24,28,21,hifi::ink);
    text(cn("ASIO · 声卡当前设置"),mid+30,22,right-mid-30,22,13,hifi::muted);
    text(rateText,mid+30,44,right-mid-30,18,11,hifi::muted);
    if (!outputL.isVisible())
    {
        // Draw the path only. Never guess a device, a channel pair or wiring consent.
        const auto face = juce::Rectangle<int>(24, 156, right-24, 186);
        hifi::lacquerGlass(g, face.toFloat(), 5.f);
        const bool unsupported = inspection.isObject() || driverIds.isEmpty();
        text(cn(unsupported ? "需要立体声数字回环" : "声卡内的信号路径"),
             44,172,right-64,24,15,unsupported ? hifi::copper : hifi::muted);
        text(cn("输出 L / R"), 44,211,184,42,21,hifi::ink);
        hifi::screenText(g, cn("Loopback 输入 L / R"), {right-262,211,242,42}, 19,hifi::ink,juce::Justification::centredRight);
        const auto start = 204.f, end = float(right - 258);
        if (end > start + 20.f)
        {
            hifi::screenLine(g,start,232.f,end,232.f,hifi::copper,1.4f);
            hifi::screenLine(g,end-6,227.f,end,232.f,hifi::copper,1.4f);
            hifi::screenLine(g,end-6,237.f,end,232.f,hifi::copper,1.4f);
        }
        text(cn("在声卡控制面板中，将左右输出接回对应的 Loopback 输入。"),
             44,268,right-64,23,14,hifi::ink);
        text(cn("读取通道只查看声卡设置。确认接线并点击测量后才会发出测试信号。"),
             44,301,right-64,22,13,hifi::muted);
    }
    else
    {
        text(cn("左通道 L"),outputL.getX(),138,outputL.getWidth(),20,12,hifi::muted);
        text(cn("右通道 R"),outputR.getX(),138,outputR.getWidth(),20,12,hifi::muted);
        text(cn("输出"),24,160,78,32,14,hifi::ink); text("Loopback",24,200,80,32,12,hifi::ink);
        for (int c=0;c<2;++c)
        {
            const int boxWidth = mid - 32;
            const juce::Rectangle<int> box(24+c*(boxWidth+16),286,boxWidth,70);
            g.setColour(juce::Colour(0xff0c100e)); g.fillRoundedRectangle(box.toFloat(),5);
            g.setColour(hifi::copper.withAlpha(.25f)); g.drawRoundedRectangle(box.toFloat(),5,1);
            text(c ? "R" : "L",box.getX()+14,300,30,32,19,hifi::muted);
            const auto value = qualified ? juce::String(lag[size_t(c)] * 1000.0 / double(inspection["currentRate"]),3)+" ms" : cn("— ms");
            text(value,box.getX()+50,294,boxWidth-68,32,24,hifi::ink);
            const auto detail = !qualified ? cn("等待有效测量") : juce::String(lag[size_t(c)]) + " frames"
                + (usesRack() ? cn("  · PDC ") + juce::String(preparedPdc) + cn(" · 返回 ") + juce::String(returnLag[size_t(c)]) : juce::String());
            text(detail,box.getX()+50,328,boxWidth-68,20,12,hifi::muted);
        }
    }
    const auto shownStatus = blockedByPlayback ? cn("先停止播放，等声卡释放后再测量。")
        : root == juce::File() ? cn("未设置测量记录目录。") : status;
    hifi::screenText(g,shownStatus,{24,364,right-180,40},12,qualified?hifi::copper:hifi::ink,juce::Justification::centredLeft,2);
    text(cn(usesRack() ? "所选已保存机架＋数字返回 · 不含 Windows 入口、DAC 或声学路径"
        : "4 秒低电平标记 · 数字路径，不含 DAC、声学或整机总延迟"),24,408,right-24,22,11,hifi::muted);
}
juce::var runLoopbackPanelChecks(const juce::File& directory, const juce::var& settings)
{
    directory.createDirectory(); auto* report = new juce::DynamicObject(); juce::var result(report);
    juce::Array<juce::var> cases; int failed=0;
    auto check = [&](const char* name, bool passed)
    { auto* row=new juce::DynamicObject(); row->setProperty("name",name); row->setProperty("passed",passed); cases.add(juce::var(row)); failed+=!passed; };
    hifi::LookAndFeel look; DigitalLoopbackPanel panel; panel.setLookAndFeel(&look); panel.setSize(860,444);
    bool allowed=false, locked=false; int acquired=0,released=0;
    panel.canOperate=[&] {return allowed&&!locked;};
    panel.onActivityChanged=[&](bool busy) {locked=busy; if(busy)++acquired;else ++released; panel.refreshAvailability();};
    panel.setRecordRoot(directory.getChildFile("measurements")); panel.refreshAvailability();
    check("running product disables driver query and measurement",panel.blockedByPlayback && !panel.driver.isEnabled()&&!panel.readChannels.isEnabled()&&!panel.run.isEnabled());
    auto shot=[&](const char* name)
    { auto stream=directory.getChildFile(name).createOutputStream(); juce::PNGImageFormat png; return stream&&png.writeImageToStream(panel.createComponentSnapshot(panel.getLocalBounds(),true,1.5f),*stream); };
    allowed=true;panel.refreshAvailability();check("idle panel screenshot",shot("idle.png"));
    check("no channel grid or empty measurements before inspection, releasing playback clears stop advice",
          !panel.blockedByPlayback && !panel.inputL.isVisible() && !panel.outputL.isVisible() && !panel.connected.isVisible()
          && !panel.run.isVisible() && !panel.records.isVisible() && !panel.status.contains(cn("先停止"))
          && panel.driver.getTextWhenNothingSelected().contains("ASIO"));
    // An explicitly supplied hardware charter opts into the real UI callbacks.
    // The ordinary checks below never initialize a provider or start audio.
    const bool hardware = truth(settings["hardware"]);
    if (hardware)
    {
        const bool inspectOnly = settings["inspectOnly"] == juce::var(true);
        const auto id=settings["driverId"].toString(); const int selected=panel.driverIds.indexOf(id)+1;
        check("requested registered driver present",selected>0);
        auto await=[&]
        {
            const auto until=juce::Time::getMillisecondCounterHiRes()+26000.0;
            while(panel.active()&&juce::Time::getMillisecondCounterHiRes()<until)
            { panel.timerCallback(); if(panel.active()) juce::Thread::sleep(100); }
            return !panel.active();
        };
        if(selected>0)
        {
            panel.driver.setSelectedId(selected,juce::sendNotificationSync);panel.readChannels.onClick();
            check("query acquires product interlock",panel.active()&&locked&&!panel.driver.isEnabled());
            const bool queryFinished = await();
            check("query terminal releases interlock",queryFinished&&!locked&&(inspectOnly || panel.inspection.isObject()));
            check("queried panel screenshot",shot("channels.png"));
            if (inspectOnly)
            {
                report->setProperty("inspectionAvailable",panel.inspection.isObject());
                report->setProperty("loopbackInputs",panel.inputL.getNumItems());
                report->setProperty("outputs",panel.outputL.getNumItems());
                report->setProperty("status",panel.status);
                report->setProperty("queryDetail",panel.readChannels.getTooltip());
                check("inspect-only runs exactly one query and leaves playback disabled",queryFinished
                    && acquired==1&&released==1&&!panel.run.isEnabled()&&!panel.connected.getToggleState());
            }
            else
            {
                panel.inputL.setSelectedId(int(settings["inputL"])+1,juce::sendNotificationSync);
                panel.inputR.setSelectedId(int(settings["inputR"])+1,juce::sendNotificationSync);
                panel.outputL.setSelectedId(int(settings["outputL"])+1,juce::sendNotificationSync);
                panel.outputR.setSelectedId(int(settings["outputR"])+1,juce::sendNotificationSync);
                panel.connected.setToggleState(true,juce::dontSendNotification); panel.refreshAvailability();
                if (settings["currentRackFile"].isString())
                {
                    const auto file = juce::File(settings["currentRackFile"].toString());
                    panel.currentSavedRack = [file] { return file; };
                    panel.mode.setSelectedId(DigitalLoopbackPanel::currentRack, juce::sendNotificationSync);
                }
                else if (settings["rackFile"].isString())
                {
                    panel.selectedRack = juce::File(settings["rackFile"].toString());
                    panel.mode.setSelectedId(DigitalLoopbackPanel::savedFile, juce::sendNotificationSync);
                    panel.rackFile.setButtonText(panel.selectedRack.getFileName()); panel.refreshAvailability();
                }
                check("explicit supported stereo pairs arm measurement",panel.run.isEnabled());
                if(panel.run.isEnabled())
                {
                    panel.run.onClick();check("measure acquires product interlock",panel.active()&&locked);
                    check("measurement terminal and paired markers qualify",await()&&!locked&&panel.qualified);
                    report->setProperty("lagL",panel.lag[0]);report->setProperty("lagR",panel.lag[1]);
                    report->setProperty("measurementDirectory",panel.runDirectory.getFullPathName());
                    check("measured panel screenshot",shot("measured.png"));
                }
                // Cancel a fresh channel query immediately; it must never proceed to playback.
                panel.readChannels.onClick();panel.requestStop();
                check("query cancellation reaps and releases interlock",await()&&!locked&&!panel.qualified);
                check("cancelled panel screenshot",shot("cancelled.png"));
                check("balanced interlock acquisition",acquired==released);
            }
        }
    }
    else
    {
        panel.driverIds.add("fixture-only");
        panel.driver.addItem(cn("演示声卡 · 模拟通道"), panel.driverIds.size());
        panel.driver.setSelectedId(panel.driverIds.size(), juce::sendNotificationSync);
        check("choosing a driver never queries the hardware automatically", !panel.active() && !acquired
              && panel.readChannels.isEnabled() && !panel.inputL.isVisible() && panel.status.contains(cn("读取通道")));
        panel.runDirectory=directory.getChildFile("fixture");panel.runDirectory.createDirectory();
        const auto channels = panel.runDirectory.getChildFile("inspection.json");
        channels.replaceWithText(R"({"currentRate":44100,"preferredFrames":511,"supportedClock":true,"inputs":[{"index":0,"name":"Mic"}],"outputs":[{"index":2,"name":"Playback 3"},{"index":3,"name":"Playback 4"}]})");
        panel.loadInspection(); panel.refreshAvailability();
        check("a device with only physical inputs cannot offer digital loopback wiring", panel.inputL.getNumItems() == 0
            && !panel.inputL.isVisible() && !panel.outputL.isVisible() && !panel.inputL.isEnabled() && !panel.outputL.isEnabled() && !panel.connected.isEnabled() && !panel.run.isEnabled());
        channels.replaceWithText(R"({"currentRate":44100,"preferredFrames":511,"supportedClock":true,"inputs":[{"index":0,"name":"Mic"},{"index":4,"name":"Loopback 1"},{"index":5,"name":"Loopback 2"}],"outputs":[{"index":2,"name":"Playback 3"},{"index":3,"name":"Playback 4"}]})");
        panel.loadInspection(); panel.refreshAvailability();
        check("microphone excluded and channels require explicit selection",panel.inputL.getNumItems()==2
            && panel.inputL.isVisible() && panel.outputR.isVisible() && panel.inputL.isEnabled() && panel.inputL.getSelectedId()==0 && !panel.connected.isEnabled() && !panel.run.isEnabled());
        check("reading stereo channels restores the full controls without preselecting or arming",
              panel.connected.isVisible() && panel.run.isVisible() && !panel.run.isEnabled()
              && !panel.run.getBounds().intersects(panel.readChannels.getBounds())
              && !panel.outputL.getSelectedId() && !panel.outputR.getSelectedId() && !panel.inputR.getSelectedId()
              && shot("fixture-channels.png"));
        panel.inputL.setSelectedId(5,juce::sendNotificationSync);panel.inputR.setSelectedId(6,juce::sendNotificationSync);
        panel.outputL.setSelectedId(3,juce::sendNotificationSync);panel.outputR.setSelectedId(4,juce::sendNotificationSync);
        panel.connected.setToggleState(true,juce::dontSendNotification);panel.refreshAvailability();
        check("pairs plus wiring confirmation enable measurement",panel.connected.isEnabled() && panel.run.isEnabled());
        panel.mode.setSelectedId(2,juce::sendNotificationSync);
        check("saved-rack mode requires an explicit saved file",!panel.run.isEnabled()&&panel.rackFile.isVisible());
        panel.mode.setSelectedId(1,juce::sendNotificationSync);
        check("direct mode remains independently available",panel.run.isEnabled()&&!panel.rackFile.isVisible());
        panel.outputR.setSelectedId(3,juce::sendNotificationSync);
        panel.outputR.setSelectedId(4,juce::sendNotificationSync);
        check("changing a pair invalidates wiring confirmation even when returning to the original channels",
            !panel.connected.getToggleState()&&!panel.run.isEnabled());
        panel.connected.setToggleState(true,juce::dontSendNotification); panel.refreshAvailability();
        check("explicit wiring reconfirmation re-enables the valid pair",panel.run.isEnabled());
        panel.inputR.setSelectedId(5,juce::sendNotificationSync);
        panel.connected.setToggleState(true,juce::dontSendNotification); panel.refreshAvailability();
        check("duplicate stereo input refused",!panel.connected.isEnabled() && !panel.connected.getToggleState() && !panel.run.isEnabled());
        panel.inputR.setSelectedId(6,juce::sendNotificationSync);
        auto file=panel.runDirectory.getChildFile("measurement.json");
        file.replaceWithText(R"({"schema":2,"mode":"direct","started":true,"qualified":true,"primaryHealthy":true,"cancelled":false,"rate":44100,"block":511,"primaryFrames":176400,"measurementFrames":176806,"retainedFrames":176806,"analysis":{"qualified":true,"lagFrames":[1323,1302]}})");
        panel.runDirectory.getChildFile("selected.json").replaceWithText(R"({"input":[4,5],"output":[2,3]})");
        panel.qualified=panel.loadMeasurement();check("44.1 kHz/511-frame direct result accepted",panel.qualified&&panel.lag[0]==1323&&panel.lag[1]==1302);
        check("fixture result screenshot",shot("fixture-result.png"));
        const auto good=file.loadFileAsString();file.replaceWithText(good.replace("\"cancelled\":false","\"cancelled\":true"));
        check("cancelled receipt never accepted",!panel.loadMeasurement());file.replaceWithText(good.replace("[1323,1302]","[0,1302]"));
        check("zero lag not presented as valid latency",!panel.loadMeasurement());
        file.replaceWithText(good.replace("[1323,1302]","[1323.5,1302]"));check("fractional frame schema rejected",!panel.loadMeasurement());
        file.replaceWithText(good.replace("\"rate\":44100","\"rate\":48000"));check("stale driver rate receipt rejected",!panel.loadMeasurement());
        file.replaceWithText(good.replace("\"retainedFrames\":176806","\"retainedFrames\":176295"));check("short capture receipt rejected",!panel.loadMeasurement());
        panel.inspection.getDynamicObject()->setProperty("currentRate",96000);
        panel.inspection.getDynamicObject()->setProperty("preferredFrames",768);
        panel.mode.setSelectedId(2,juce::sendNotificationSync);
        panel.rackSnapshotHash = juce::String::repeatedString("a",64);
        auto rackResult = juce::JSON::parse(good);
        auto* rackObject = new juce::DynamicObject;
        rackObject->setProperty("snapshotSha256",panel.rackSnapshotHash);
        rackObject->setProperty("preparedLatencyFrames",20000);
        rackObject->setProperty("preparedSampleRate",96000);rackObject->setProperty("preparedBlockFrames",256);rackObject->setProperty("nativeBlockFrames",768);
        rackObject->setProperty("intentionallyExcludedMachines",1);
        rackResult.getDynamicObject()->setProperty("rack",juce::var(rackObject));
        rackResult.getDynamicObject()->setProperty("mode","saved-rack");
        constexpr Signal::Timing rackTiming{96000, 768};
        constexpr auto rackFrames = rackTiming.measurementFrames(true, 20000);
        rackResult.getDynamicObject()->setProperty("rate",96000);
        rackResult.getDynamicObject()->setProperty("block",768);
        rackResult.getDynamicObject()->setProperty("primaryFrames",int(rackTiming.signalFrames()));
        rackResult.getDynamicObject()->setProperty("measurementFrames",int(rackFrames));
        rackResult.getDynamicObject()->setProperty("retainedFrames",int(rackFrames));
        rackResult.getDynamicObject()->setProperty("processedOutputWitnessQualified",true);
        rackResult.getDynamicObject()->setProperty("outputWitness",juce::JSON::parse(R"({"qualified":true,"lagFrames":[1537,1537]})"));
        rackResult["analysis"].getDynamicObject()->setProperty("lagFrames",juce::JSON::parse("[21537,21537]"));
        auto writeRack=[&] {file.replaceWithText(juce::JSON::toString(rackResult));};writeRack();
        check("rack result binds snapshot and independently measured return beyond old direct range",panel.loadMeasurement()&&panel.lag[0]==21537&&panel.returnLag[0]==1537&&panel.preparedPdc==20000&&panel.excludedMachines==1);
        rackObject->setProperty("snapshotSha256",juce::String::repeatedString("b",64));writeRack();
        check("different snapshot cannot qualify saved-rack result",!panel.loadMeasurement());
        rackObject->setProperty("snapshotSha256",panel.rackSnapshotHash);
        rackResult.getDynamicObject()->setProperty("processedOutputWitnessQualified",false);writeRack();
        check("missing processed-output witness cannot qualify rack latency",!panel.loadMeasurement());
        rackResult.getDynamicObject()->setProperty("processedOutputWitnessQualified",true);
        rackResult.getDynamicObject()->setProperty("measurementFrames",192000);writeRack();
        check("wrong predeclared rack coverage rejected",!panel.loadMeasurement());
        const auto firstRack = directory.getChildFile("first.aura");
        const auto nextRack = directory.getChildFile("next.aura");
        firstRack.replaceWithText("{}"); nextRack.replaceWithText("{}");
        auto current = firstRack;
        panel.currentSavedRack = [&] { return current; };
        panel.mode.setSelectedId(DigitalLoopbackPanel::currentRack, juce::sendNotificationSync);
        panel.connected.setToggleState(true, juce::dontSendNotification);
        panel.refreshAvailability();
        check("current saved mode identifies the rack without a picker",
            panel.run.isEnabled() && !panel.rackFile.isVisible()
                && panel.currentRackName.getText() == firstRack.getFileName());
        check("current saved rack measurement screenshot", shot("current-saved-rack.png"));
        panel.qualified = true;
        current = nextRack;
        panel.run.onClick();
        check("a changed current rack clears its result and requires a new measurement click",
            !panel.active() && !panel.qualified && panel.currentRackName.getText() == nextRack.getFileName());
        current = {};
        panel.refreshAvailability();
        check("no current saved rack keeps measurement disabled", !panel.run.isEnabled());
        panel.currentSavedRack = {};
        panel.mode.setSelectedId(1,juce::sendNotificationSync);file.replaceWithText(good);
        panel.qualified=true;panel.outputR.setSelectedId(3,juce::sendNotificationSync);
        check("channel edits clear stale result",!panel.qualified&&!panel.run.isEnabled());
        panel.inspection.getDynamicObject()->setProperty("currentRate",48000.25);
        panel.outputR.setSelectedId(4,juce::sendNotificationSync);
        panel.connected.setToggleState(true,juce::dontSendNotification);panel.refreshAvailability();
        check("unsupported clock never auto reconfigures",!panel.run.isEnabled());
    }
    panel.requestStop(); panel.setLookAndFeel(nullptr);
    report->setProperty("hardware",hardware);report->setProperty("cases",cases);report->setProperty("failed",failed);
    report->setProperty("scope","Native component callbacks and same-EXE lifecycle; not ordinary mouse interaction, acoustics, system total latency or broad device coverage.");
    return result;
}
}
