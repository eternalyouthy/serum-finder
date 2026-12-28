#pragma once

#include <JuceHeader.h>
#include "A11yKeys.h"

namespace a11y
{
inline bool isSystemOrScreenReaderKey(juce::ModifierKeys mods, int code = 0)
{
    const auto matches = [code](int k) { return code != 0 ? code == k : juce::KeyPress::isKeyCurrentlyDown(k); };
    if (mods.isAltDown() && (matches(juce::KeyPress::F4Key) || matches(juce::KeyPress::tabKey)))
        return true;
   #if JUCE_MAC
    if (mods.isCommandDown() && (matches('Q') || matches('q')))
        return true;
   #endif
    // JUCE has no CapsLock modifier. Test the physical key, not the lock state.
   #if JUCE_WINDOWS
    constexpr int caps = 0x10014; // extended VK_CAPITAL
    if (code == 0x14 || code == caps || juce::KeyPress::isKeyCurrentlyDown(caps))
        return true;
   #elif JUCE_LINUX
    if (code == 0xffe5 || juce::KeyPress::isKeyCurrentlyDown(0xffe5)) // XK_Caps_Lock
        return true;
   #endif
    const int insert = juce::KeyPress::insertKey;
    if (insert > 0 && (code == insert || juce::KeyPress::isKeyCurrentlyDown(insert)))
        return true;
    // Modifier-only events arrive without a key code in keyStateChanged.
    return mods.isCtrlDown() && !mods.isAltDown() && !mods.isShiftDown()
        && (code == 0 || code == 0x11 || code == 0x10011);
}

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
        if (isSystemOrScreenReaderKey(key.getModifiers(), key.getKeyCode()))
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
        const bool systemShortcut = isSystemOrScreenReaderKey(juce::ModifierKeys::getCurrentModifiers());
        const bool passThrough = systemShortcut || (!isKeyDown && systemShortcutHeld);
        systemShortcutHeld = systemShortcut;
        return !passThrough;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::dialogWindow);
    }

private:
    void globalFocusChanged(juce::Component* focused) override
    {
        auto* editor = getParentComponent();
        if (isShowing() && editor != nullptr && focused != nullptr && focused != this
            && !isParentOf(focused) && (focused == editor || editor->isParentOf(focused)))
        {
            bool aboveThis = false;
            for (auto* child : editor->getChildren())
            {
                if (child == this)
                    aboveThis = true;
                else if (aboveThis && child->isVisible() && dynamic_cast<ModalOverlay*>(child) != nullptr)
                    return;
            }

            if (auto* target = focusTarget.getComponent(); target != nullptr && target->isShowing() && target->isEnabled())
                target->grabKeyboardFocus();
        }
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
