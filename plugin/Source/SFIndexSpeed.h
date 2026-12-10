#pragma once

// Indexing speed modes ("half", "high", "max"), shared by SerumFinderSetup and the plugin /
// desktop app. The same formulas live in config.py (cpu_workers_for_speed,
// keep_free_bytes_for_speed): change both together, or the numbers shown here stop matching
// what the backend really does.

#include <JuceHeader.h>

namespace sf::indexspeed
{
inline const juce::StringArray& ids()
{
    static const juce::StringArray kIds { "half", "high", "max" };  // left to right: slowest to fastest
    return kIds;
}

inline juce::String normalize(const juce::String& s) { return ids().contains(s) ? s : juce::String("high"); }

inline int threads() { return juce::jmax(1, juce::SystemStats::getNumCpus()); }
inline double ramGb() { return juce::jmax(1, juce::SystemStats::getMemorySizeInMegabytes()) / 1024.0; }
inline int highDrop(int t) { return juce::jmax(2, (t + 4) / 8); }

inline int cpuWorkers(const juce::String& speed, int t)
{
    if (speed == "max")
        return juce::jmax(1, t - 1);
    if (speed == "half")
        return juce::jmax(1, t / 2);
    return juce::jmax(1, t - highDrop(t));
}

inline double keepFreeGb(const juce::String& speed, double ram)
{
    if (speed == "max")
        return juce::jmax(1.5, ram * 0.05);
    return juce::jlimit(3.0, 6.0, ram * 0.15);
}

// Rough worker count before indexing starts (assumes ~75% of RAM is free and ~1.6 GB per
// worker, a mix of Serum 1 and Serum 2 presets). While indexing, the backend reports the real one.
inline int estimatedWorkers(const juce::String& speed)
{
    const int t = threads();
    const double ram = ramGb(), freeGb = ram * 0.75;
    double budget = freeGb - keepFreeGb(speed, ram);
    if (speed == "half")
        budget = juce::jmin(budget, freeGb * 0.5);
    return juce::jmax(1, juce::jmin(cpuWorkers(speed, t), (int) (budget / 1.6)));
}
} // namespace sf::indexspeed
