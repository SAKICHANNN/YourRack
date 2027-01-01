#include "SettingsHardware.h"
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
void SettingsSwitch::setDetail(const juce::String& line)
{
    if (detailLine == line) return;
    detailLine = line;
    setDescription(line);
    repaint();
}

void SettingsSwitch::paintButton(juce::Graphics& g, bool over, bool down)
{
    const auto bounds = getLocalBounds();
    if (bounds.getWidth() < 72 || bounds.getHeight() < 20) return;
    const auto enabled = isEnabled();
    const auto key = bounds.withSizeKeepingCentre(62, juce::jmin(36, getHeight())).withX(2);
    if (g.clipRegionIntersects(key))
    {
        const auto pose = controlPose(*this, enabled && over, enabled && down, getToggleState() ? 1.f : 0.f, key);
        const auto box = key.toFloat().reduced(5.f, 5.f);
        const auto lamp = modern() || titanium() ? juce::Colour(0xff94dcd5) : copper.brighter(.35f);
        g.setColour(juce::Colours::black);
        g.fillRoundedRectangle(box.expanded(2.f), 5.f);
        g.setColour(juce::Colour(0xff464844).interpolatedWith(lamp, .7f * pose.light));
        g.drawRoundedRectangle(box.expanded(.8f), 4.f, 1.f);
        g.setColour(juce::Colour(0xff1c211f).interpolatedWith(lamp.darker(2.2f), pose.position));
        g.fillRoundedRectangle(box, 3.f);

        const auto led = box.withSizeKeepingCentre(4.f, box.getHeight() * .5f).withX(box.getX() + 8.f);
        const float lit = enabled ? pose.position : .38f * pose.position;
        g.setColour(lamp.withAlpha(lit * .24f));
        g.fillRoundedRectangle(led.expanded(2.f), 3.f);
        g.setColour(lamp.withAlpha(lit));
        g.fillRoundedRectangle(led, 1.5f);
        g.setColour(juce::Colour(0xffdbe5e2).withAlpha((enabled ? .62f : .32f) * (1.f - pose.position)));
        g.drawEllipse(box.withSizeKeepingCentre(9.f, 9.f).withRightX(box.getRight() - 6.f), 1.45f);
        const auto cap = box.reduced(2.f).withWidth(24.f)
            .translated((box.getWidth() - 28.f) * pose.position, pose.press);
        g.setColour(juce::Colours::black.withAlpha(.74f));
        g.fillRoundedRectangle(cap.expanded(1.f).translated(0, 1.f), 3.f);
        const auto white = juce::Colour(enabled ? 0xfff4f2e7 : 0xff969993);
        auto metal = juce::ColourGradient(white, 0, cap.getY(), juce::Colour(0xff737979), 0, cap.getBottom(), false);
        metal.addColour(.12, white.darker(.22f));
        metal.addColour(.78, white.darker(.6f));
        g.setGradientFill(metal);
        g.fillRoundedRectangle(cap, 2.5f);
        g.setColour(juce::Colour(0xff3e4646));
        for (int i = -1; i <= 1; ++i)
            g.fillRect(cap.getCentreX() + i * 3.f - .5f, cap.getY() + cap.getHeight() * .27f, 1.f, cap.getHeight() * .46f);
    }
    const auto label = bounds.withTrimmedLeft(72).withTrimmedRight(5);
    if (!g.clipRegionIntersects(label.expanded(4))) return;
    const bool twoLines = detailLine.isNotEmpty() && label.getHeight() >= 38;
    const int centre = label.getCentreY();
    const auto main = twoLines ? label.withY(centre - 22).withHeight(23) : label;
    screenText(g, getButtonText(), main, 16.f, enabled ? ink : muted, juce::Justification::centredLeft, 1);
    if (twoLines)
        screenText(g, detailLine, label.withY(centre + 1).withHeight(21), 13.f,
                   enabled ? accent : muted, juce::Justification::centredLeft, 1);
}

FinishSelector::FinishSelector()
{
    setTitle(juce::String::fromUTF8("机柜外观"));
    const auto setup = [this](Key& key, Skin skin, const char* name, const char* material)
    {
        key.skin = skin;
        key.material = juce::String::fromUTF8(material);
        key.setComponentID(juce::String("finish-") + skinToken(skin));
        key.setButtonText(juce::String::fromUTF8(name));
        key.setTitle(getTitle() + " " + key.getButtonText());
        key.setDescription(key.material);
        key.setWantsKeyboardFocus(true);
        key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        key.onClick = [this, &key]
        {
            // The owner confirms the choice before it lights up.
            if (key.isShowing() && key.isEnabled() && !key.getToggleState() && onChoose) onChoose(key.skin);
        };
        addAndMakeVisible(key);
    };
    setup(choices[0], Skin::analog,   "模拟", "木饰与金属");
    setup(choices[1], Skin::titanium, "钛银", "拉丝金属");
    setup(choices[2], Skin::modern,   "现代", "陶瓷与午夜玻璃");
    reflect(currentSkin(), true);
}

void FinishSelector::reflect(Skin selected, bool ready)
{
    setEnabled(ready);
    for (auto& key : choices)
        key.setToggleState(key.skin == selected, juce::dontSendNotification);
}

void FinishSelector::resized()
{
    const int gap = juce::jlimit(8, 18, getWidth() / 64);
    const auto span = getWidth() + gap;
    for (int i = 0; i < 3; ++i)
        choices[size_t(i)].setBounds(i * span / 3, 0, (i + 1) * span / 3 - i * span / 3 - gap, getHeight());
}

bool FinishSelector::keyPressed(const juce::KeyPress& key)
{
    if (!isEnabled() || key.getModifiers().isAnyModifierKeyDown()) return false;
    const int step = key == juce::KeyPress::leftKey ? -1 : key == juce::KeyPress::rightKey ? 1 : 0;
    if (step != 0)
        for (int i = 0; i < 3; ++i)
            if (choices[size_t(i)].hasKeyboardFocus(true))
            {
                choices[size_t((i + 3 + step) % 3)].grabKeyboardFocus();
                return true;
            }
    return false;
}

void FinishSelector::Key::paintButton(juce::Graphics& g, bool over, bool down)
{
    auto box = getLocalBounds().reduced(3);
    if (box.getWidth() < 92 || box.getHeight() < 44) return;
    const auto pose = controlPose(*this, over && isEnabled(), down && isEnabled(), getToggleState() ? 1.f : 0.f);
    box.translate(0, juce::roundToInt(2.f * pose.press));
    const auto outside = box.toFloat();
    const auto warm = skin == Skin::analog;
    const auto dark = skin == Skin::modern;
    const auto phosphor = juce::Colour(warm ? 0xffffbf79 : dark ? 0xff88e6da : 0xffa0d7f3);
    g.setColour(juce::Colours::black.withAlpha(.42f));
    g.fillRoundedRectangle(outside.expanded(1.f).translated(0.f, 1.5f), 5.f);
    g.setColour(juce::Colour(0xff101314));
    g.fillRoundedRectangle(outside, 4.f);
    const auto face = box.reduced(3);
    const auto cheek = juce::jlimit(9, 24, face.getWidth() / 14);
    // Draw the real cabinet materials without changing the installed skin.
    cabinetSideForFinish(g, face.withWidth(cheek), skin);
    cabinetSideForFinish(g, face.withWidth(cheek).withRightX(face.getRight()), skin);
    auto plate = face.reduced(cheek + 2, 0);
    const auto metal = plate.toFloat();
    const auto top = juce::Colour(warm ? 0xfff0e7d6 : dark ? 0xff303f4c : 0xffe2ecf3);
    const auto bottom = juce::Colour(warm ? 0xff918975 : dark ? 0xff0d1621 : 0xff697987);
    auto finish = juce::ColourGradient(top, metal.getX(), metal.getY(), bottom, metal.getRight(), metal.getBottom(), false);
    finish.addColour(.31, bottom.interpolatedWith(top, .55f));
    finish.addColour(.68, top);
    g.setGradientFill(finish);
    g.fillRect(metal);
    detail::textureFill(g, dark ? detail::beadTile() : detail::brushTile(), metal, dark ? .58f : .82f);
    g.setColour(juce::Colours::white.withAlpha(.25f + .28f * pose.light));
    g.fillRect(metal.withHeight(1.f));

    const auto pane = plate.withSizeKeepingCentre(plate.getWidth() - 14, juce::jmin(60, plate.getHeight() - 12));
    g.setColour(juce::Colour(0xff040607));
    g.fillRoundedRectangle(pane.toFloat(), dark ? 3.f : 2.f);
    const auto lamp = pane.withSizeKeepingCentre(5, juce::jmin(28, pane.getHeight() - 8)).withX(pane.getX() + 12).toFloat();
    g.setColour(phosphor.withAlpha(.21f * pose.position));
    g.fillRoundedRectangle(lamp.expanded(3.f), 4.f);
    g.setColour(juce::Colour(0xff474848).interpolatedWith(phosphor, pose.position));
    g.fillRoundedRectangle(lamp, 1.5f);
    const auto caption = pane.withTrimmedLeft(27).withTrimmedRight(28);
    const bool stacked = caption.getHeight() >= 42;
    screenText(g, getButtonText(), stacked ? caption.withY(caption.getCentreY() - 21).withHeight(23) : caption,
        17.f, ink.interpolatedWith(phosphor, pose.position).withMultipliedAlpha(isEnabled() ? 1.f : .68f),
        juce::Justification::centredLeft, 1);
    if (stacked)
        screenText(g, material, caption.withY(caption.getCentreY() + 1).withHeight(20), 13.f, accent,
                   juce::Justification::centredLeft, 1);
    if (getToggleState())
    {
        const auto tick = juce::Point<float>(float(pane.getRight() - 17), float(pane.getCentreY()));
        g.setColour(phosphor);
        g.drawLine(tick.x - 6.f, tick.y, tick.x - 2.f, tick.y + 4.f, 2.f);
        g.drawLine(tick.x - 2.f, tick.y + 4.f, tick.x + 5.f, tick.y - 5.f, 2.f);
    }
    g.setColour(juce::Colours::white.withAlpha(.08f + .44f * pose.light));
    g.drawRoundedRectangle(outside.reduced(.6f), 3.f, 1.f);
}
}
