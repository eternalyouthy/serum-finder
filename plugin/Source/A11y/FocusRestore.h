#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace a11y
{
inline void restoreFocusAfterDismissal(juce::Component::SafePointer<juce::Component> opener)
{
    // Native popup providers can outlive the dismissal callback on Windows.
    juce::Timer::callAfterDelay(30, [opener] {
        if (opener == nullptr || !opener->isShowing() || !opener->isEnabled()
            || opener->isCurrentlyBlockedByAnotherModalComponent()
            || !juce::Process::isForegroundProcess())
            return;

        auto* peer = opener->getPeer();
        if (peer == nullptr || !peer->isFocused())
            return;

        auto* focused = juce::Component::getCurrentlyFocusedComponent();
        if (focused != nullptr && focused != opener.getComponent()
            && focused != opener->getTopLevelComponent()
            && !(focused->isParentOf(opener.getComponent())
                 && (focused->isKeyboardFocusContainer() || !focused->getWantsKeyboardFocus())))
            return;

        const bool alreadyFocused = focused == opener.getComponent();
        opener->grabKeyboardFocus();
        if (alreadyFocused)
            if (auto* handler = opener->getAccessibilityHandler())
            {
                juce::AccessibilityHandler::clearCurrentlyFocusedHandler();
                handler->grabFocus();
            }
    });
}
} // namespace a11y
