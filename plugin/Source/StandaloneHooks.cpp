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
 #if JUCE_WINDOWS && JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP
  #include "A11y/FocusRestore.h"
 #endif

namespace sf
{
extern juce::AudioDeviceManager* (*standaloneDeviceManagerHook)();  // PlaybackDevice.h
extern void (*standaloneSettingsA11yHook)();  // PluginEditor.cpp
#if JUCE_WINDOWS && JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP
juce::Component* standaloneInitialFocusTarget(juce::AudioProcessorEditor*);
#endif
}

namespace
{
using Component = juce::Component;
using KeyPress = juce::KeyPress;
using SafeComponent = Component::SafePointer<Component>;

bool containsDeviceSelector(Component& component)
{
    if (dynamic_cast<juce::AudioDeviceSelectorComponent*>(&component) != nullptr)
        return true;
    for (auto* child : component.getChildren())
        if (containsDeviceSelector(*child))
            return true;
    return false;
}

class SettingsDialogA11y final : private juce::DeletedAtShutdown, private juce::FocusChangeListener,
                                 private juce::ComponentListener, private juce::KeyListener,
                                 private juce::AsyncUpdater
{
public:
    explicit SettingsDialogA11y(juce::Desktop& desktopIn) : desktop(desktopIn)
    {
        desktop.addFocusChangeListener(this);
    }

    ~SettingsDialogA11y() override
    {
        desktop.removeFocusChangeListener(this);
        detach();
    }

private:
    void globalFocusChanged(Component* focused) override
    {
        if (dialog != nullptr)
        {
            if (focused == dialog.getComponent())
                triggerAsyncUpdate();
            return;
        }

        for (int i = 0; i < desktop.getNumComponents(); ++i)
            if (auto* window = dynamic_cast<juce::DialogWindow*>(desktop.getComponent(i));
                window != nullptr && window->isShowing())
                if (auto* content = window->getContentComponent();
                    content != nullptr && containsDeviceSelector(*content))
                {
                    dialog = window;
                    opener = findOpener();
                    window->addComponentListener(this);
                    window->addKeyListener(this);
                    triggerAsyncUpdate();
                    return;
                }
    }

    Component* findOpener() const
    {
        for (int i = 0; i < desktop.getNumComponents(); ++i)
            if (auto* window = dynamic_cast<juce::StandaloneFilterWindow*>(desktop.getComponent(i)))
            {
                for (auto* child : window->getChildren())
                    if (dynamic_cast<juce::Button*>(child) != nullptr && child->getName() == "Options"
                        && child->isShowing() && child->isEnabled())
                        return child;
                if (auto* processor = window->getAudioProcessor())
                    return processor->getActiveEditor();
            }
        return nullptr;
    }

    void configure(Component& component)
    {
        watched.emplace_back(&component);
        component.addComponentListener(this);

        const bool takesLabel = dynamic_cast<juce::ComboBox*>(&component) != nullptr
                             || dynamic_cast<juce::ListBox*>(&component) != nullptr
                             || dynamic_cast<juce::Button*>(&component) != nullptr;
        auto* editor = dynamic_cast<juce::TextEditor*>(&component);
        if (takesLabel || editor != nullptr || dynamic_cast<juce::Slider*>(&component) != nullptr)
            component.setWantsKeyboardFocus(true);
        if (editor != nullptr)
            editor->addKeyListener(this);

        if (takesLabel && component.getTitle().isEmpty())
            if (auto* parent = component.getParentComponent())
                for (auto* sibling : parent->getChildren())
                    if (auto* label = dynamic_cast<juce::Label*>(sibling);
                        label != nullptr && label->getAttachedComponent() == &component)
                    {
                        component.setTitle(label->getText().trim().trimCharactersAtEnd(":").trimEnd());
                        break;
                    }

        if (auto* viewport = dynamic_cast<juce::Viewport*>(&component))
        {
            auto* list = viewport->findParentComponentOfClass<juce::ListBox>();
            if (list == nullptr || list->getViewport() != viewport)
            {
                viewport->setWantsKeyboardFocus(false);
                for (auto* bar : { &viewport->getVerticalScrollBar(), &viewport->getHorizontalScrollBar() })
                {
                    bar->setWantsKeyboardFocus(false);
                    bar->setAccessible(false);
                }
            }
        }

        for (auto* child : component.getChildren())
            configure(*child);
    }

    void handleAsyncUpdate() override
    {
        clearWatched();
        auto* window = dynamic_cast<juce::DialogWindow*>(dialog.getComponent());
        if (window == nullptr || !window->isShowing())
            return;
        if (auto* content = window->getContentComponent())
        {
            // JUCE's settings content wraps the selector and an optional mute button.
            content->setFocusContainerType(Component::FocusContainerType::keyboardFocusContainer);
            configure(*content);
        }

        juce::MessageManager::callAsync([safe = Component::SafePointer<juce::DialogWindow>(window)] {
            if (safe == nullptr || !safe->isShowing() || safe->isCurrentlyBlockedByAnotherModalComponent())
                return;
            auto* peer = safe->getPeer();
            auto* focused = Component::getCurrentlyFocusedComponent();
            auto* content = safe->getContentComponent();
            if (peer == nullptr || !peer->isFocused() || content == nullptr)
                return;
            if (focused != nullptr && safe->isParentOf(focused) && focused->getWantsKeyboardFocus()
                && focused->isShowing() && focused->isEnabled())
                return;
            if (auto* first = content->createKeyboardFocusTraverser()->getDefaultComponent(content))
                first->grabKeyboardFocus();
        });
    }

    bool keyPressed(const KeyPress& key, Component*) override
    {
        if (key == KeyPress::escapeKey)
        {
            for (const auto& component : watched)
                if (auto* combo = dynamic_cast<juce::ComboBox*>(component.getComponent());
                    combo != nullptr && combo->isPopupActive())
                {
                    combo->hidePopup();
                    return true;
                }
            if (dialog != nullptr && !dialog->isCurrentlyBlockedByAnotherModalComponent())
            {
                dialog->setVisible(false);
                return true;
            }
        }
        if (key == KeyPress::spaceKey)
            for (auto* focused = Component::getCurrentlyFocusedComponent();
                 focused != nullptr && focused != dialog.getComponent(); focused = focused->getParentComponent())
                if (auto* list = dynamic_cast<juce::ListBox*>(focused))
                    return list->keyPressed(KeyPress(KeyPress::returnKey));
        return false;
    }

    void componentChildrenChanged(Component&) override { triggerAsyncUpdate(); }

    void componentVisibilityChanged(Component& component) override
    {
        if (&component == dialog.getComponent() && !component.isShowing())
            dismiss();
    }

    void componentBeingDeleted(Component& component) override
    {
        if (&component == dialog.getComponent())
            dismiss();
    }

    void dismiss()
    {
        const auto target = opener;
        detach();
        juce::MessageManager::callAsync([target] {
            if (target == nullptr || !target->isShowing() || !target->isEnabled()
                || target->isCurrentlyBlockedByAnotherModalComponent() || !juce::Process::isForegroundProcess())
                return;
            auto* focused = Component::getCurrentlyFocusedComponent();
            if (focused == nullptr || !focused->isShowing()
                || focused->getTopLevelComponent() == target->getTopLevelComponent())
                target->grabKeyboardFocus();
        });
    }

    void clearWatched()
    {
        for (const auto& component : watched)
            if (auto* live = component.getComponent())
            {
                live->removeComponentListener(this);
                live->removeKeyListener(this);
            }
        watched.clear();
    }

    void detach()
    {
        cancelPendingUpdate();
        clearWatched();
        if (dialog != nullptr)
        {
            dialog->removeKeyListener(this);
            dialog->removeComponentListener(this);
            dialog = nullptr;
        }
        opener = nullptr;
    }

    juce::Desktop& desktop;
    SafeComponent dialog;
    SafeComponent opener;
    std::vector<SafeComponent> watched;
};

const bool registered = [] {
    sf::standaloneSettingsA11yHook = [] {
        // Install after Desktop so the listener is removed before Desktop shuts down.
        static const auto* listener = new SettingsDialogA11y(juce::Desktop::getInstance());
        juce::ignoreUnused(listener);
    };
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
class StandaloneWindow final : public juce::StandaloneFilterWindow, private juce::FocusChangeListener
{
public:
    StandaloneWindow(const juce::String& name, std::unique_ptr<juce::StandalonePluginHolder> holder)
        : StandaloneFilterWindow(name, juce::LookAndFeel::getDefaultLookAndFeel().findColour(backgroundColourId),
                                 std::move(holder))
    {
        setWantsKeyboardFocus(false);
        if (auto* content = getContentComponent())
            content->setExplicitFocusOrder(2);
        for (auto* child : getChildren())
            if (auto* options = dynamic_cast<juce::Button*>(child);
                options != nullptr && options->getName() == "Options")
            {
                options->setWantsKeyboardFocus(true);
                options->setExplicitFocusOrder(1);
                SafePointer<juce::Component> opener(options);
                options->onClick = [opener] {
                    // JUCE's button listener opens the menu before onClick runs.
                    if (auto* menu = getCurrentlyModalComponent())
                        juce::ModalComponentManager::getInstance()->attachCallback(
                            menu, juce::ModalCallbackFunction::create([opener](int) {
                                a11y::restoreFocusAfterDismissal(opener);
                            }));
                };
                break;
            }
        juce::Desktop::getInstance().addFocusChangeListener(this);
        setVisible(true);
        SafePointer<StandaloneWindow> safe(this);
        juce::Timer::callAfterDelay(80, [safe] {
            if (safe != nullptr)
                safe->focusInitialControl();
        });
    }

    ~StandaloneWindow() override { juce::Desktop::getInstance().removeFocusChangeListener(this); }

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
                {
                    if (auto* target = window.lastFocused.getComponent(); target != nullptr
                        && window.isParentOf(target) && target->isShowing() && target->isEnabled()
                        && target->getWantsKeyboardFocus() && !target->isCurrentlyBlockedByAnotherModalComponent())
                        return target;
                    if (!window.initialFocusApplied)
                        if (auto* target = window.initialFocusTarget())
                            return target;
                }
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
        auto* peer = getPeer();
        if (initialFocusApplied || !isShowing() || !isActiveWindow() || peer == nullptr || !peer->isFocused())
            return;

        initialFocusApplied = true;
        if (!hasKeyboardFocus(true))
            if (auto* target = initialFocusTarget())
                target->grabKeyboardFocus();
    }

    void globalFocusChanged(juce::Component* focused) override
    {
        if (focused != nullptr && isParentOf(focused))
        {
            lastFocused = focused;
            initialFocusApplied = true;
        }
    }

    SafePointer<juce::Component> lastFocused;
    bool initialFocusApplied = false;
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
