// Compiled into the Standalone (desktop app) target only, never into the VST3 / AU: gives the
// shared plugin code access to JUCE's standalone audio device manager and sets initial
// keyboard focus in the Windows standalone window.

#include <juce_core/system/juce_TargetPlatform.h>

#if JucePlugin_Build_Standalone

 #include <juce_audio_plugin_client/detail/juce_CheckSettingMacros.h>
 #include <juce_audio_plugin_client/detail/juce_IncludeSystemHeaders.h>
 #include <juce_audio_plugin_client/detail/juce_IncludeModuleHeaders.h>
 #include <juce_audio_devices/juce_audio_devices.h>
 #include <juce_gui_extra/juce_gui_extra.h>
 #include <juce_audio_utils/juce_audio_utils.h>
 #include <juce_audio_plugin_client/Standalone/juce_StandaloneFilterWindow.h>
 // JUCE's standalone headers may define Component as a macro on Windows; keep juce::Component unambiguous.
 #ifdef Component
  #undef Component
 #endif

namespace sf
{
extern juce::AudioDeviceManager* (*standaloneDeviceManagerHook)();  // PlaybackDevice.h
#if JUCE_WINDOWS && JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP
juce::Component* standaloneInitialFocusTarget(juce::AudioProcessorEditor*);
#endif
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

#if JUCE_WINDOWS && JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP
namespace
{
class StandaloneWindow final : public juce::StandaloneFilterWindow
{
public:
    StandaloneWindow(const juce::String& name, std::unique_ptr<juce::StandalonePluginHolder> holder)
        : StandaloneFilterWindow(name, juce::LookAndFeel::getDefaultLookAndFeel().findColour(backgroundColourId),
                                 std::move(holder))
    {
        setWantsKeyboardFocus(false);
        setVisible(true);
        SafePointer<StandaloneWindow> safe(this);
        juce::Timer::callAfterDelay(80, [safe] {
            if (safe != nullptr)
                safe->focusInitialControl();
        });
    }

    void activeWindowStatusChanged() override
    {
        juce::DocumentWindow::activeWindowStatusChanged();
        focusInitialControl();
    }

    std::unique_ptr<juce::ComponentTraverser> createKeyboardFocusTraverser() override
    {
        class InitialTraversal final : public juce::KeyboardFocusTraverser
        {
        public:
            explicit InitialTraversal(StandaloneWindow& owner) : window(owner) {}
            juce::Component* getDefaultComponent(juce::Component* parent) override
            {
                if (parent == &window)
                    if (auto* target = window.initialFocusTarget())
                        return target;
                return juce::KeyboardFocusTraverser::getDefaultComponent(parent);
            }
        private:
            StandaloneWindow& window;
        };
        return std::make_unique<InitialTraversal>(*this);
    }

private:
    juce::Component* initialFocusTarget() const
    {
        auto* processor = getAudioProcessor();
        return processor != nullptr ? sf::standaloneInitialFocusTarget(processor->getActiveEditor()) : nullptr;
    }

    void focusInitialControl()
    {
        if (isShowing() && isActiveWindow() && (!hasKeyboardFocus(true) || hasKeyboardFocus(false)))
            if (auto* target = initialFocusTarget())
                target->grabKeyboardFocus();
    }
};

// Keep JUCE's Windows standalone settings and lifecycle; only the window subclass differs.
class StandaloneApp final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return juce::CharPointer_UTF8(JucePlugin_Name); }
    const juce::String getApplicationVersion() override { return JucePlugin_VersionString; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override
    {
        juce::PropertiesFile::Options options;
        options.applicationName = getApplicationName();
        options.filenameSuffix = ".settings";
        properties.setStorageParameters(options);

        auto holder = std::make_unique<juce::StandalonePluginHolder>(properties.getUserSettings(), false);
        if (juce::Desktop::getInstance().getDisplays().displays.isEmpty())
            headlessHolder = std::move(holder);
        else
            window = std::make_unique<StandaloneWindow>(getApplicationName(), std::move(holder));
    }

    void shutdown() override
    {
        headlessHolder.reset();
        window.reset();
        properties.saveIfNeeded();
    }

    void systemRequestedQuit() override
    {
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            holder->savePluginState();
        if (juce::ModalComponentManager::getInstance()->cancelAllModalComponents())
            juce::Timer::callAfterDelay(100, [] {
                if (auto* app = juce::JUCEApplicationBase::getInstance())
                    app->systemRequestedQuit();
            });
        else
            quit();
    }

private:
    juce::ApplicationProperties properties;
    std::unique_ptr<StandaloneWindow> window;
    std::unique_ptr<juce::StandalonePluginHolder> headlessHolder;
};
} // namespace

START_JUCE_APPLICATION(StandaloneApp)
#endif

#endif
