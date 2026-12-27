#pragma once

#include <JuceHeader.h>
#include "A11yKeys.h"

namespace a11y
{
class ModalOverlay : public juce::Component, private juce::FocusChangeListener
{
public:
    explicit ModalOverlay(const juce::String& title)
    {
        setTitle(title);
        setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        setInterceptsMouseClicks(true, true);
        setAlwaysOnTop(true);
    }

    ~ModalOverlay() override { stopFocusGuard(); }

    void open(juce::Component& initialFocus)
    {
        focusTarget = &initialFocus;
        if (!guardingFocus)
        {
            previousFocus = getCurrentlyFocusedComponent();
            juce::Desktop::getInstance().addFocusChangeListener(this);
            guardingFocus = true;
        }
        toFront(false);
        initialFocus.grabKeyboardFocus();
    }

    void restoreFocus(juce::Component& fallback)
    {
        const bool hadFocus = hasKeyboardFocus(true);
        stopFocusGuard();
        if (hadFocus)
        {
            auto* previous = previousFocus.getComponent();
            if (previous != nullptr && previous->isShowing() && previous->isEnabled())
                previous->grabKeyboardFocus();
            else if (fallback.isShowing() && fallback.isEnabled())
                fallback.grabKeyboardFocus();
        }
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (isSystemShortcut(key.getModifiers(), [&key](int code) { return key.getKeyCode() == code; }))
            return false;

        if (is(key, juce::KeyPress::escapeKey))
            requestClose();
        else if (auto* focused = getCurrentlyFocusedComponent(); focused != nullptr && isParentOf(focused))
        {
            if (is(key, juce::KeyPress::tabKey, false, false, key.getModifiers().isShiftDown()))
                focused->moveKeyboardFocusToSibling(!key.getModifiers().isShiftDown());
            else if (is(key, juce::KeyPress::spaceKey))
                if (auto* button = dynamic_cast<juce::Button*>(focused); button != nullptr && button->isEnabled())
                    button->triggerClick();
        }
        return true;
    }

    bool keyStateChanged(bool isKeyDown) override
    {
        // Unlike keyPressed, this callback only exposes the currently held keys.
        const bool systemShortcut = isSystemShortcut(juce::ModifierKeys::getCurrentModifiers(),
                                                     juce::KeyPress::isKeyCurrentlyDown);
        const bool passThrough = systemShortcut || (!isKeyDown && systemShortcutHeld);
        systemShortcutHeld = systemShortcut;
        return !passThrough;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::dialogWindow);
    }

private:
    template <typename KeyMatches>
    static bool isSystemShortcut(juce::ModifierKeys mods, KeyMatches matches)
    {
        if (mods.isAltDown() && (matches(juce::KeyPress::F4Key) || matches(juce::KeyPress::tabKey)))
            return true;
       #if JUCE_MAC
        if (mods.isCommandDown() && (matches('Q') || matches('q')))
            return true;
       #endif
        return false;
    }

    void globalFocusChanged(juce::Component* focused) override
    {
        auto* editor = getParentComponent();
        if (isShowing() && editor != nullptr && focused != nullptr && focused != this
            && !isParentOf(focused) && (focused == editor || editor->isParentOf(focused)))
            if (auto* target = focusTarget.getComponent(); target != nullptr && target->isShowing() && target->isEnabled())
                target->grabKeyboardFocus();
    }

    void stopFocusGuard()
    {
        if (guardingFocus)
        {
            juce::Desktop::getInstance().removeFocusChangeListener(this);
            guardingFocus = false;
            systemShortcutHeld = false;
        }
    }

    virtual void requestClose() = 0;
    SafePointer<Component> previousFocus, focusTarget;
    bool guardingFocus = false;
    bool systemShortcutHeld = false;
};
} // namespace a11y
