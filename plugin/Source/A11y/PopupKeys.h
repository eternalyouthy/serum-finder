#pragma once
#include "A11yKeys.h"

namespace a11y
{
class PopupKeys final : private juce::KeyListener
{
public:
    static void prepare(juce::Component& menu, const juce::String& title)
    {
        static PopupKeys keys;
        menu.setTitle(title);
        menu.addKeyListener(&keys);
        juce::MessageManager::callAsync([safe = juce::Component::SafePointer<juce::Component>(&menu)] {
            if (safe == nullptr || !safe->isShowing() || !safe->isCurrentlyModal())
                return;
            if (auto* box = dynamic_cast<juce::ComboBox*>(juce::Component::getCurrentlyFocusedComponent());
                box != nullptr && box->isPopupActive())
                restoreComboAfterPopup(*safe, *box);
            focusItem(*safe, false, true);
        });
    }

    static bool comboKey(juce::ComboBox& box, const juce::KeyPress& key)
    {
        using K = juce::KeyPress;
        if (is(key, K::spaceKey) || is(key, K::downKey, false, true))
            return box.keyPressed(K(K::returnKey));

        const bool last = is(key, K::endKey);
        if (!last && !is(key, K::homeKey))
            return false;
        const int count = box.getNumItems();
        for (int i = 0; i < count; ++i)
        {
            const int index = last ? count - 1 - i : i;
            if (box.isItemEnabled(box.getItemId(index)))
            {
                box.setSelectedItemIndex(index, juce::sendNotificationSync);
                break;
            }
        }
        return true;
    }

private:
    static void restoreComboAfterPopup(juce::Component& menu, juce::ComboBox& box)
    {
        juce::ModalComponentManager::getInstance()->attachCallback(&menu, juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<juce::ComboBox>(&box)](int) {
                // Wait for the popup provider to close and JUCE to apply the selected value.
                juce::Timer::callAfterDelay(30, [safe] {
                    if (safe == nullptr || !safe->hasKeyboardFocus(false) || !safe->isShowing()
                        || !safe->isEnabled() || safe->isCurrentlyBlockedByAnotherModalComponent())
                        return;
                    if (auto* handler = safe->getAccessibilityHandler(); handler != nullptr && !handler->hasFocus(false))
                        handler->grabFocus();
                });
            }));
    }

    static void focusItem(juce::Component& menu, bool last, bool opening)
    {
        using Action = juce::AccessibilityActionType;
        juce::AccessibilityHandler* target = nullptr;
        for (auto* child : menu.getChildren())
        {
            auto* item = child->getAccessibilityHandler();
            if (item == nullptr || item->getRole() != juce::AccessibilityRole::menuItem
                || !item->getActions().contains(Action::press))
                continue;
            if (opening && item->hasFocus(false))
                return;
            if (target == nullptr || last || (opening && item->getCurrentState().isChecked()))
                target = item;
        }
        // JUCE's focus action scrolls, highlights and suspends hover until the mouse moves.
        if (target != nullptr && !target->hasFocus(false))
            target->getActions().invoke(Action::focus);
    }

    bool keyPressed(const juce::KeyPress& key, juce::Component* menu) override
    {
        const bool last = is(key, juce::KeyPress::endKey);
        if (!last && !is(key, juce::KeyPress::homeKey))
            return false;
        focusItem(*menu, last, false);
        return true;
    }
};
}
