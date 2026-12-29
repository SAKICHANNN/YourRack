#include "SharedTransport.h"
#include <cmath>

// Deliberately limited deterministic worker for transport qualification.
// No device opening, plugin loading, registration or service installation.
int wmain(int argc, wchar_t **argv)
{
    using namespace aura::transport;
    if (argc != 2)
        return 2;
    Mapping mapping;
    if (!mapping.open(argv[1], false))
        return 3;
    auto &s = *mapping.data;
    const uint32_t selectedRate = s.sampleRate;
    auto failRate = [&]
    {
        constexpr char text[] = "Invalid probe sample-rate contract.";
        std::memcpy(s.initializationError, text, sizeof(text));
        InterlockedExchange(&s.ready, 2); return 11;
    };
    if (!unpreparedDeclaration(s))
        return failRate();
    s.preparedSampleRate = selectedRate;
    s.historyKind = HistoryKind::finite;
    const auto contract = preparedContract(s);
    InterlockedExchange(&s.ready, 1);
    uint64_t previous = 0;
    Packet packet;
    while (!acquire(s.stop))
    {
        if (preparedContract(s) != contract)
            return failRate();
        if (!pop(s.input, packet))
        {
            Sleep(1);
            continue;
        }
        if (packet.count == 0 || packet.count > frames || packet.sequence == 0
            || (previous && (previous == UINT64_MAX || packet.sequence != previous + 1)))
            return 7;
        previous = packet.sequence;
        InterlockedExchange(&s.active, 1);
        // Fault injection is exclusive to this internal probe binary.
        if (packet.flags == 2)
            ExitProcess(86);
        if (packet.flags == 1)
            Sleep(200);
        for (auto &channel : packet.audio)
            for (uint32_t i = 0; i < packet.count; ++i)
                channel[i] = std::isfinite(channel[i]) ? channel[i] * 0.5f : 0.0f;
        packet.flags = 0;
        if (!push(s.output, packet))
            return 8;
        InterlockedExchange(&s.active, 0);
    }
    InterlockedExchange(&s.ready, 0);
    return 0;
}
