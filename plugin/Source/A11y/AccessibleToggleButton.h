#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <memory>
#include <type_traits>
#include "ScreenReaderAnnouncer.h"

// Check box that NVDA reads cleanly (defect CTL-09). JUCE gives every toggleable button a
// read-only "On"/"Off" value, so NVDA says "read only" on each one. This handler has no
// value at all: the state comes only from the toggle pattern, and the screen reader says
// "checked" or "not checked" in its own language.
//
// Use it instead of the stock class, with no other change:
//   a11y::AccessibleToggleButton loopButton { "Loop" };
//   a11y::AccessibleTextToggle   soloButton { "Solo" };  // TextButton, setClickingTogglesState (true)
//
// If the code already announces this state with a11y::announce, remove that call (SPK-03).
namespace a11y
{
template <class ButtonType>
class AccessibleToggle : public ButtonType
{
public:
    using ButtonType::ButtonType;

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        // A TextButton that does not toggle is a normal button. JUCE rebuilds the handler
        // when setClickingTogglesState or setRadioGroupId changes this.
        if (! this->isToggleable())
            return ButtonType::createAccessibilityHandler();

        class Handler final : public juce::AccessibilityHandler
        {
        public:
            Handler (AccessibleToggle& b, juce::AccessibilityRole role)
                : juce::AccessibilityHandler (b, role,
                      juce::AccessibilityActions()
                          .addAction (juce::AccessibilityActionType::press, [&b] { b.triggerClick(); })
                          .addAction (juce::AccessibilityActionType::toggle, [&b]
                          {
                              if (b.isEnabled()) // same check as JUCE's own handler
                              {
                                  juce::Component::SafePointer<AccessibleToggle> safe (&b);
                                  const bool previous = b.accessibilityToggle;
                                  b.accessibilityToggle = true;
                                  b.setToggleState (! b.getToggleState(), juce::sendNotification);
                                  if (safe != nullptr)
                                      safe->accessibilityToggle = previous;
                              }
                          })),
                  button (b)
            {
            }

            juce::AccessibleState getCurrentState() const override
            {
                auto state = juce::AccessibilityHandler::getCurrentState().withCheckable();
                return button.getToggleState() ? state.withChecked() : state;
            }

            juce::String getTitle() const override
            {
                const auto title = juce::AccessibilityHandler::getTitle();
                return title.isNotEmpty() ? title : button.getButtonText();
            }

            juce::String getHelp() const override { return button.getTooltip(); }

        private:
            AccessibleToggle& button;
        };

        // Keep JUCE's roles: buttons of a radio group must not turn into check boxes.
        const auto role = this->getRadioGroupId() != 0 ? juce::AccessibilityRole::radioButton
                        : std::is_base_of_v<juce::ToggleButton, ButtonType> ? juce::AccessibilityRole::toggleButton
                                                                            : juce::AccessibilityRole::button;
        return std::make_unique<Handler> (*this, role);
    }

protected:
    void clicked() override
    {
        // JUCE flips the toggle before clicked(), but sends the state callback afterwards.
        // UIA already raises the toggle property event for its own action.
        if (accessibilityToggle)
        {
            juce::Component::SafePointer<AccessibleToggle> safeThis (this);
            ButtonType::clicked();
            if (safeThis != nullptr)
                safeThis->lastToggleState = safeThis->getToggleState();
            return;
        }
        const bool before = lastToggleState;
        juce::Component::SafePointer<AccessibleToggle> safeThis (this);
        ButtonType::clicked();
        juce::MessageManager::callAsync ([safeThis, before]
        {
            if (auto* button = safeThis.getComponent(); button != nullptr && button->isToggleable())
            {
                const bool checked = button->getToggleState();
                if (checked != before)
                    notifyToggleChanged (*button, checked);
            }
        });
    }

    void buttonStateChanged() override
    {
        lastToggleState = this->getToggleState();
        ButtonType::buttonStateChanged();
    }

private:
    bool accessibilityToggle = false;
    bool lastToggleState = false;
};

using AccessibleToggleButton = AccessibleToggle<juce::ToggleButton>;
using AccessibleTextToggle   = AccessibleToggle<juce::TextButton>;
} // namespace a11y
