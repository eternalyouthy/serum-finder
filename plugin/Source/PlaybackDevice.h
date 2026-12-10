#pragma once

// Desktop app (Standalone) only: which output the previews play through.
//
// JUCE's standalone wrapper owns the AudioDeviceManager. StandaloneHooks.cpp, compiled into the
// Standalone target only, points standaloneDeviceManagerHook at it; inside a DAW the hook stays
// null and the plugin plays through the DAW as before.
//
// "System default" (the default, ui.json "playback_device" empty) follows the Windows / macOS
// default output: when it changes while the app runs (headphones plugged in or switched), the
// app reopens the new default. JUCE's WASAPI type re-lists its devices on IMMNotificationClient
// OnDefaultDeviceChanged and sends a change message; a 2 s check also covers CoreAudio. An
// explicit pick switches at once and is remembered; if that device is gone, the default is used.

#include <JuceHeader.h>
#include "SFTheme.h"

namespace sf
{
// Defined in PluginEditor.cpp (shared code), set by StandaloneHooks.cpp in the desktop app.
extern juce::AudioDeviceManager* (*standaloneDeviceManagerHook)();

inline juce::AudioDeviceManager* standaloneDeviceManager()
{
    return standaloneDeviceManagerHook != nullptr ? standaloneDeviceManagerHook() : nullptr;
}

class PlaybackDeviceFollower : private juce::ChangeListener, private juce::Timer
{
public:
    std::function<void()> onDeviceChanged;  // the output in use changed (update the button text)

    explicit PlaybackDeviceFollower(juce::AudioDeviceManager& manager) : dm(manager)
    {
        dm.addChangeListener(this);
        apply();
        startTimer(2000);
    }

    ~PlaybackDeviceFollower() override
    {
        stopTimer();
        dm.removeChangeListener(this);
    }

    // Empty = follow the system default output.
    static juce::String savedChoice()
    {
        auto v = juce::JSON::parse(uiSettingsFile());
        if (auto* obj = v.getDynamicObject())
            return obj->getProperty("playback_device").toString();
        return {};
    }

    void choose(const juce::String& deviceName)
    {
        auto f = uiSettingsFile();
        f.getParentDirectory().createDirectory();
        auto v = juce::JSON::parse(f);
        auto* obj = v.getDynamicObject();
        if (obj == nullptr)
            v = juce::var(obj = new juce::DynamicObject());
        obj->setProperty("playback_device", deviceName);
        f.replaceWithText(juce::JSON::toString(v, false));
        apply();
    }

    juce::StringArray outputNames() const
    {
        if (auto* type = dm.getCurrentDeviceTypeObject())
            return type->getDeviceNames(false);
        return {};
    }

    juce::String systemDefaultName() const
    {
        if (auto* type = dm.getCurrentDeviceTypeObject())
        {
            const auto names = type->getDeviceNames(false);
            const int i = type->getDefaultDeviceIndex(false);
            if (juce::isPositiveAndBelow(i, names.size()))
                return names[i];
        }
        return {};
    }

    juce::String currentName() const
    {
        juce::AudioDeviceManager::AudioDeviceSetup setup;
        dm.getAudioDeviceSetup(setup);
        return setup.outputDeviceName;
    }

    bool followsSystemDefault() const { return savedChoice().isEmpty() || !outputNames().contains(savedChoice()); }

    juce::String lastError() const { return error; }

    // Opens the chosen output (or the current system default) if another one is open.
    void apply()
    {
        if (applying)
            return;
        const juce::ScopedValueSetter<bool> guard(applying, true);
        const auto names = outputNames();
        auto target = savedChoice();
        if (target.isEmpty() || !names.contains(target))
        {
            // Only device types with a real "system default" (WASAPI shared / CoreAudio) follow it;
            // with ASIO or exclusive mode the user set the device up deliberately.
            if (!typeHasSystemDefault())
                return;
            target = systemDefaultName();
        }
        if (target.isEmpty() || target == currentName())
            return;

        juce::AudioDeviceManager::AudioDeviceSetup setup;
        dm.getAudioDeviceSetup(setup);
        setup.outputDeviceName = target;
        setup.useDefaultOutputChannels = true;
        error = dm.setAudioDeviceSetup(setup, true);
        if (onDeviceChanged)
            onDeviceChanged();
    }

private:
    bool typeHasSystemDefault() const
    {
        const auto type = dm.getCurrentAudioDeviceType();
        return type == "Windows Audio" || type == "CoreAudio";
    }

    void changeListenerCallback(juce::ChangeBroadcaster*) override
    {
        apply();
        if (onDeviceChanged)
            onDeviceChanged();
    }

    void timerCallback() override { apply(); }

    juce::AudioDeviceManager& dm;
    juce::String error;
    bool applying = false;
};
} // namespace sf
