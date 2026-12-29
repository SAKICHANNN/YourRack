#pragma once
#include <juce_core/juce_core.h>

namespace aura::hifi
{
enum class Skin { analog, titanium, modern };
// UI material only; no audio settings, session state or processing parameters.
Skin currentSkin();
const char* skinToken(Skin) noexcept;
bool setSkin(Skin); // Current process environment only; inherited by new UI children.
inline bool titanium() { return currentSkin() == Skin::titanium; }
inline bool modern() { return currentSkin() == Skin::modern; }
}
