// Compiled into the Standalone (desktop app) target only, never into the VST3 / AU: gives the
// shared plugin code access to the AudioDeviceManager of JUCE's standalone wrapper, so the editor
// can pick the output device the previews play through (PlaybackDevice.h).

#include <juce_core/system/juce_TargetPlatform.h>

#if JucePlugin_Build_Standalone

 #include <juce_audio_plugin_client/detail/juce_CheckSettingMacros.h>
 #include <juce_audio_plugin_client/detail/juce_IncludeSystemHeaders.h>
 #include <juce_audio_plugin_client/detail/juce_IncludeModuleHeaders.h>
 #include <juce_audio_devices/juce_audio_devices.h>
 #include <juce_gui_extra/juce_gui_extra.h>
 #include <juce_audio_utils/juce_audio_utils.h>
 #include <juce_audio_plugin_client/Standalone/juce_StandaloneFilterWindow.h>

namespace sf
{
extern juce::AudioDeviceManager* (*standaloneDeviceManagerHook)();  // PlaybackDevice.h
}

namespace
{
const bool registered = [] {
    sf::standaloneDeviceManagerHook = []() -> juce::AudioDeviceManager* {
        auto* holder = juce::StandalonePluginHolder::getInstance();
        return holder != nullptr ? &holder->deviceManager : nullptr;
    };
    return true;
}();
} // namespace

#endif
