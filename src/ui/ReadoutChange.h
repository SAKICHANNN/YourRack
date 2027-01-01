#pragma once
#include <optional>

namespace aura
{
// The message thread polls only values that change a particular readout.
// A partial exposure (for example, a transparent knob) can see A -> B -> A
// between polls. If it painted B, the next poll must repair the whole readout.
template<class Value>
class ReadoutChange final
{
public:
    bool changed(const Value& current)
    {
        if (last && *last == current) return false;
        last = current;
        return true;
    }

    void painted(const Value& current)
    {
        if (last && !(*last == current)) last.reset();
    }

private:
    std::optional<Value> last;
};
}
