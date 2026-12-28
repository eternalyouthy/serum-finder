#include "PluginEditor.h"
#include "SFLogo.h"
#include "SFAbout.h"
#include "SFFullVersion.h"
#include "SFIndexSpeed.h"
#include "A11y/ModalOverlay.h"
#include "A11y/FocusRestore.h"
#include "A11y/PopupKeys.h"
#include <cmath>
#include <utility>

// Set by StandaloneHooks.cpp in the desktop app; stays null inside a DAW (PlaybackDevice.h).
juce::AudioDeviceManager* (*sf::standaloneDeviceManagerHook)() = nullptr;
namespace sf { void (*standaloneSettingsA11yHook)() = nullptr; }

namespace
{
// Active palette, shared by every row component in this file. Switched by the header toggle
// and persisted in %APPDATA%/SerumFinder/ui.json (same setting as SerumFinderSetup.exe).
// Process-wide palette shared by every open editor. The saved preference is read when the
// first editor opens (not at DLL load: no file I/O during static initialisation).
sf::Palette gPal = sf::makeDarkPalette();

namespace
{
juce::Array<SerumFinderAudioProcessorEditor*>& liveEditors()
{
    static juce::Array<SerumFinderAudioProcessorEditor*> editors;  // message thread only
    return editors;
}
} // namespace

#define kBgDark      (gPal.bg)
#define kPanelBg     (gPal.surface)
#define kRowBg       (gPal.surfaceAlt)
#define kRowSelected (gPal.surfaceAlt.overlaidWith(gPal.accent.withAlpha(0.18f)))
#define kAccent      (gPal.accent)
#define kAccentGreen (gPal.success)
#define kTextMain    (gPal.text)
#define kTextMuted   (gPal.muted)

constexpr double kDefaultSelectionSec = 2.0;
constexpr double kMinSelectionSec = 0.5;
constexpr double kMaxSelectionSec = 20.0;
constexpr double kLongAudioHintThresholdSec = 60.0;
constexpr int kRecordBtnWidth = 150;  // "Record PC Audio" / "Record" button, top-left corner of the drop zone
constexpr int kPauseBtnWidth = 96;    // yellow Pause / Resume right of it, only while recording
constexpr int kRecordSourceBtnWidth = 24;  // desktop app: arrow that picks the device to record

bool isSupportedAudioFile(const juce::File& f)
{
    auto ext = f.getFileExtension().toLowerCase();
    return ext == ".wav" || ext == ".mp3" || ext == ".flac" || ext == ".aif" || ext == ".aiff" || ext == ".ogg";
}

// Serum 1 (.fxp) and Serum 2 (.SerumPreset) presets: rendered by the backend, then searched by sound.
bool isSupportedPresetFile(const juce::File& f)
{
    auto ext = f.getFileExtension().toLowerCase();
    return (ext == ".fxp" || ext == ".serumpreset") && !f.getFileName().startsWith("._");
}

juce::String formatTimeSec(double sec, bool useMinutes)
{
    const double clamped = juce::jmax(0.0, sec);
    if (!useMinutes)
        return juce::String(clamped, 2) + "s";

    const int totalTenths = juce::roundToInt(clamped * 10.0);
    const int mins = totalTenths / 600;
    const int remTenths = totalTenths % 600;
    const int secs = remTenths / 10;
    const int tenths = remTenths % 10;
    return juce::String(mins) + ":" + juce::String(secs).paddedLeft('0', 2) + "." + juce::String(tenths);
}

juce::String formatTimeRange(double startSec, double endSec, double totalSec)
{
    const bool useMin = totalSec >= 60.0;
    const double len = juce::jmax(0.0, endSec - startSec);
    return formatTimeSec(startSec, useMin) + " - " + formatTimeSec(endSec, useMin)
           + " (" + juce::String(len, 2) + "s)";
}

juce::Component* getListRowForFocus(juce::ListBox& list, int row)
{
    auto* model = list.getListBoxModel();
    if (model == nullptr || !juce::isPositiveAndBelow(row, model->getNumRows()))
        return nullptr;
    list.selectRow(row);
    list.scrollToEnsureRowIsOnscreen(row);
    return list.getComponentForRowNumber(row);
}

void focusListRow(juce::ListBox& list, int row)
{
    if (auto* component = getListRowForFocus(list, row))
        component->grabKeyboardFocus();
}

juce::String matchTitle(const SearchMatch& match, int row)
{
    auto title = juce::String(match.rank > 0 ? match.rank : row + 1) + ". " + match.presetName
                 + (match.synth == "serum2" ? ", Serum 2, " : ", Serum 1, ")
                 + juce::String(match.scorePct, 1) + " percent match";
    if (match.duplicateCount > 0)
        title += ", " + juce::String(match.duplicateCount) + (match.duplicateCount == 1 ? " duplicate" : " duplicates");
    if (match.alsoInText.isNotEmpty())
        title += ", also in " + match.alsoInText;
    if (match.libraryName.isNotEmpty())
        title += ", " + match.libraryName;
    if (match.presetPath.isNotEmpty())
        title += ", " + match.presetPath;
    return title;
}

void copyPresetPath(juce::Component& editor, const juce::String& path)
{
    if (path.isEmpty())
        return;
    juce::SystemClipboard::copyTextToClipboard(path);
    a11y::announce(editor, "Preset path copied.");
}
} // namespace

template <typename Base>
bool SerumFinderAudioProcessorEditor::KeyboardListBox<Base>::navigate(const juce::KeyPress& key, int current)
{
    using K = juce::KeyPress;
    auto* model = this->getListBoxModel();
    const int count = model != nullptr ? model->getNumRows() : 0;
    if (count == 0)
        return false;
    const auto mods = key.getModifiers();
    const bool endpoint = !mods.isAltDown() && !mods.isShiftDown();
    int target = -1;
    if (endpoint && key.isKeyCode(K::homeKey))
        target = 0;
    else if (endpoint && key.isKeyCode(K::endKey))
        target = count - 1;
    else if (a11y::is(key, K::upKey) || a11y::is(key, K::downKey)
             || a11y::is(key, K::pageUpKey) || a11y::is(key, K::pageDownKey))
    {
        const bool up = key.isKeyCode(K::upKey) || key.isKeyCode(K::pageUpKey);
        const int step = key.isKeyCode(K::pageUpKey) || key.isKeyCode(K::pageDownKey)
                       ? juce::jmax(1, this->getNumRowsOnScreen()) : 1;
        target = current < 0 ? (up ? count - 1 : 0) : juce::jlimit(0, count - 1, current + (up ? -step : step));
    }
    else if (const auto initial = a11y::searchCharacter(key))
    {
        const bool reverse = key.getModifiers().isShiftDown();
        target = a11y::findByInitial(count, reverse && current < 0 ? 0 : current, reverse ? -1 : 1, initial, nameOf);
    }
    else
        return false;
    if (target >= 0)
        focusListRow(*this, target);
    return true;
}

template <typename Base>
bool SerumFinderAudioProcessorEditor::KeyboardListBox<Base>::keyPressed(const juce::KeyPress& key)
{
    if (a11y::isSystemOrScreenReaderKey(key.getModifiers(), key.getKeyCode()))
        return false;
    return navigate(key, this->getSelectedRow()) || Base::keyPressed(key);
}

// Drop-down list of the last searches, right-aligned under the History button and opening to the
// left over the results. It covers the whole editor while open: a click outside the panel or
// Escape closes it. Clicking an entry loads its saved audio and searches again.
class SerumFinderAudioProcessorEditor::HistoryPanel : public a11y::ModalOverlay,
                                                      private juce::ListBoxModel
{
public:
    explicit HistoryPanel(SerumFinderAudioProcessorEditor& ownerRef)
        : ModalOverlay("Search history"), owner(ownerRef)
    {
        list.setTitle("Previous searches");
        list.nameOf = [this](int i) { return entries.getReference(i).title; };
        list.setModel(this);
        list.setRowHeight(kRowHeight);
        addAndMakeVisible(list);
        clearBtn.getProperties().set(sf::kRole, sf::kGhost);
        clearBtn.onClick = [this] {
            auto* dialog = new juce::AlertWindow("Clear search history?",
                "All history entries and saved history recordings will be deleted. Y to delete, N to cancel.",
                juce::MessageBoxIconType::WarningIcon);
            owner.activeAlert = dialog;
            dialog->setDescription({});
            dialog->addButton("Cancel", 0, juce::KeyPress('N'), juce::KeyPress(juce::KeyPress::escapeKey));
            dialog->addButton("Delete", 1, juce::KeyPress('Y'));
            auto* cancel = dialog->getButton("Cancel");
            cancel->setExplicitFocusOrder(1);
            juce::Component::SafePointer<HistoryPanel> safe(this);
            dialog->enterModalState(true, juce::ModalCallbackFunction::create([safe](int result) {
                if (safe == nullptr)
                    return;
                if (result == 1)
                {
                    sf::history::clear();
                    safe->refresh();
                    safe->list.grabKeyboardFocus();
                    safe->owner.announcer.say("Search history cleared.");
                }
                else
                    safe->clearBtn.grabKeyboardFocus();
            }), true);
            cancel->grabKeyboardFocus();
        };
        addAndMakeVisible(clearBtn);
        list.setExplicitFocusOrder(1);
        clearBtn.setExplicitFocusOrder(2);
        clearBtn.setWantsKeyboardFocus(true);
        refresh();
    }

    ~HistoryPanel() override { list.setModel(nullptr); }

    void open()
    {
        ModalOverlay::open(list);
        if (!entries.isEmpty())
            focusListRow(list, 0);
    }

    void refresh()
    {
        entries = sf::history::load();
        list.setDescription(entries.isEmpty() ? "No searches yet." : "Enter to search again. Delete to remove an entry.");
        if (entries.isEmpty() && hasKeyboardFocus(true))
            list.grabKeyboardFocus();
        clearBtn.setEnabled(!entries.isEmpty());
        list.updateContent();
        list.repaint();
        resized();
        repaint();
    }

    void setAnchor(juce::Rectangle<int> buttonBounds)
    {
        anchor = buttonBounds;
        resized();
    }

    void resized() override
    {
        const int w = juce::jmin(540, getWidth() - 28);
        const int top = anchor.getBottom() + 6;
        const int wanted = kHeaderH + juce::jmax(2, entries.size()) * kRowHeight + kFooterH + 16;
        const int maxH = juce::jmax(160, getHeight() - top - 12);
        panel = juce::Rectangle<int>(anchor.getRight() - w, top, w, juce::jmin(wanted, maxH));
        auto inner = panel.reduced(8);
        inner.removeFromTop(kHeaderH);
        auto footer = inner.removeFromBottom(kFooterH);
        clearBtn.setBounds(footer.removeFromRight(116).reduced(0, 5));
        footerText = footer;
        list.setBounds(inner);
    }

    void paint(juce::Graphics& g) override
    {
        juce::DropShadow(juce::Colours::black.withAlpha(gPal.dark ? 0.55f : 0.22f), 18, { 0, 6 })
            .drawForRectangle(g, panel);
        g.setColour(kPanelBg);
        g.fillRoundedRectangle(panel.toFloat(), 8.0f);
        g.setColour(gPal.border);
        g.drawRoundedRectangle(panel.toFloat().reduced(0.5f), 8.0f, 1.0f);

        auto head = panel.reduced(14, 8).removeFromTop(kHeaderH - 6);
        g.setColour(kTextMain);
        g.setFont(juce::Font(juce::FontOptions(14.0f, juce::Font::bold)));
        g.drawText("Search history", head, juce::Justification::centredLeft);
        g.setColour(kTextMuted);
        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(juce::String(entries.size()) + " / " + juce::String(sf::history::kMaxEntries), head,
                   juce::Justification::centredRight);

        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(entries.isEmpty() ? "" : "Click a search to run it again", footerText.withTrimmedLeft(6),
                   juce::Justification::centredLeft, true);

        if (entries.isEmpty())
        {
            g.setColour(kTextMuted);
            g.setFont(juce::Font(juce::FontOptions(13.0f)));
            g.drawFittedText("No searches yet.\nSamples, recordings and dropped presets you search with show up here.",
                             list.getBounds().reduced(16, 0), juce::Justification::centred, 3);
        }
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!panel.contains(e.getPosition()))
            closeAsync();
    }

private:
    void requestClose() override { closeAsync(); }

    static constexpr int kRowHeight = 46;
    static constexpr int kHeaderH = 34;
    static constexpr int kFooterH = 36;
    static constexpr int kDeleteW = 30;

    // One entry. Its own component (not paintListBoxItem) so the wheel goes to the smooth
    // scroller instead of the Viewport, and hover / clicks are handled right here.
    class Row : public juce::Component
    {
    public:
        explicit Row(HistoryPanel& p) : panel(p) { setWantsKeyboardFocus(true); }
        void setRow(int r)
        {
            if (hasKeyboardFocus(true) && row != r)
                panel.list.grabKeyboardFocus();
            row = r;
            setTitle(panel.getNameForRow(r));
            setDescription("Press Enter or Space to search again, or Delete to remove this search.");
            repaint();
        }
        bool keyPressed(const juce::KeyPress& key) override
        {
            if (a11y::isSystemOrScreenReaderKey(key.getModifiers(), key.getKeyCode()))
                return false;
            if (panel.list.navigate(key, row))
                return true;
            if (a11y::is(key, juce::KeyPress::tabKey, false, false, true) && row > 0)
            {
                focusListRow(panel.list, row - 1);
                return true;
            }
            if (!a11y::isPlain(key))
                return false;
            if (key.isKeyCode(juce::KeyPress::tabKey) && row + 1 < panel.getNumRows())
                focusListRow(panel.list, row + 1);
            else if (key.isKeyCode(juce::KeyPress::returnKey) || key.isKeyCode(juce::KeyPress::spaceKey))
                panel.rowClicked(row, false);
            else if (key.isKeyCode(juce::KeyPress::deleteKey) || key.isKeyCode(juce::KeyPress::backspaceKey))
                panel.rowClicked(row, true);
            else
                return false;
            return true;
        }
        std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
        {
            return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::listItem,
                juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press, [this] { panel.rowClicked(row, false); }));
        }
        void paint(juce::Graphics& g) override { panel.paintRow(g, row, getWidth(), getHeight(), hovered); }
        void mouseEnter(const juce::MouseEvent&) override { hovered = true; repaint(); }
        void mouseExit(const juce::MouseEvent&) override { hovered = false; repaint(); }
        void mouseUp(const juce::MouseEvent& e) override
        {
            if (e.mouseWasClicked())
                panel.rowClicked(row, e.x >= getWidth() - kDeleteW - 4);
        }
        void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
        {
            if (!sf::SmoothListBox::routeWheel(*this, wheel))
                juce::Component::mouseWheelMove(e, wheel);
        }

    private:
        HistoryPanel& panel;
        int row { -1 };
        bool hovered { false };
    };

    int getNumRows() override { return entries.size(); }
    juce::String getNameForRow(int row) override
    {
        if (!juce::isPositiveAndBelow(row, entries.size()))
            return {};
        const auto& entry = entries.getReference(row);
        const auto kind = entry.kind == "preset" ? "preset" : entry.kind == "recording" ? "recording" : "sample";
        auto title = entry.title + ", " + kind + ", " + sf::history::formatWhen(entry.timeMs);
        if (entry.endSec > entry.startSec)
            title += ", " + juce::String(entry.startSec, 2) + " to " + juce::String(entry.endSec, 2) + " seconds";
        if (entry.topName.isNotEmpty())
            title += ", top match " + entry.topName + ", " + juce::String(entry.topScore, 1) + " percent";
        if (entry.source.isNotEmpty() && entry.source != entry.title)
            title += ", " + entry.source;
        return title;
    }
    void returnKeyPressed(int row) override { rowClicked(row, false); }
    void deleteKeyPressed(int row) override { rowClicked(row, true); }
    void paintListBoxItem(int, juce::Graphics&, int, int, bool) override {}

    juce::Component* refreshComponentForRow(int row, bool, juce::Component* existing) override
    {
        if (!juce::isPositiveAndBelow(row, entries.size()))
        {
            if (existing != nullptr && existing->hasKeyboardFocus(true))
                list.grabKeyboardFocus();
            delete existing;
            return nullptr;
        }
        auto* r = dynamic_cast<Row*>(existing);
        if (r == nullptr)
        {
            delete existing;
            r = new Row(*this);
        }
        r->setRow(row);
        return r;
    }

    void paintRow(juce::Graphics& g, int row, int width, int height, bool selected)
    {
        if (!juce::isPositiveAndBelow(row, entries.size()))
            return;
        const auto& e = entries.getReference(row);
        auto b = juce::Rectangle<int>(0, 0, width, height).reduced(2, 2);
        g.setColour(selected ? kRowSelected : kRowBg);
        g.fillRoundedRectangle(b.toFloat(), 5.0f);

        juce::Colour kindCol = gPal.accent;
        juce::String kindText = "FILE";
        if (e.kind == "recording")
            kindCol = gPal.danger, kindText = "REC";
        else if (e.kind == "preset")
            kindCol = gPal.success, kindText = "PRESET";
        auto badge = b.removeFromLeft(64).reduced(7, 11);
        g.setColour(kindCol.withAlpha(0.18f));
        g.fillRoundedRectangle(badge.toFloat(), 4.0f);
        g.setColour(kindCol);
        g.setFont(juce::Font(juce::FontOptions(10.5f, juce::Font::bold)));
        g.drawText(kindText, badge, juce::Justification::centred);

        // Remove button (x), drawn brighter on the hovered row
        auto del = b.removeFromRight(kDeleteW).withSizeKeepingCentre(10, 10).toFloat();
        g.setColour(selected ? kTextMain : gPal.faint);
        g.drawLine(del.getX(), del.getY(), del.getRight(), del.getBottom(), 1.6f);
        g.drawLine(del.getRight(), del.getY(), del.getX(), del.getBottom(), 1.6f);

        auto text = b.reduced(4, 4);
        auto titleRow = text.removeFromTop(19);
        g.setColour(kTextMuted);
        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(sf::history::formatWhen(e.timeMs), titleRow.removeFromRight(104), juce::Justification::centredRight);
        g.setColour(kTextMain);
        g.setFont(juce::Font(juce::FontOptions(13.5f, juce::Font::bold)));
        g.drawText(e.title, titleRow, juce::Justification::centredLeft, true);

        juce::String sub = juce::String(e.startSec, 2) + " - " + juce::String(e.endSec, 2) + "s";
        if (e.topName.isNotEmpty())
            sub += "  |  #1 " + e.topName + " (" + juce::String(e.topScore, 1) + "%)";
        g.setColour(kTextMuted);
        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(sub, text, juce::Justification::centredLeft, true);
    }

    void rowClicked(int row, bool onDelete)
    {
        if (!juce::isPositiveAndBelow(row, entries.size()))
            return;
        const auto entry = entries[row];
        if (onDelete)
        {
            // Deferred: refresh() can delete the Row component this click came from
            juce::Component::SafePointer<HistoryPanel> safeThis(this);
            juce::MessageManager::callAsync([safeThis, id = entry.id, row] {
                sf::history::remove(id);
                if (safeThis != nullptr)
                {
                    const bool refocus = safeThis->list.hasKeyboardFocus(true);
                    if (refocus)
                        safeThis->list.grabKeyboardFocus();
                    safeThis->refresh();
                    if (refocus)
                        focusListRow(safeThis->list, juce::jmin(row, safeThis->entries.size() - 1));
                    safeThis->owner.announcer.say("Search removed from history.");
                }
            });
            return;
        }
        // Closing deletes this panel: never inside its own ListBox mouse callback
        juce::Component::SafePointer<HistoryPanel> safeThis(this);
        juce::MessageManager::callAsync([safeThis, entry] {
            if (safeThis != nullptr)
            {
                auto& editor = safeThis->owner;
                editor.showHistory(false);
                editor.loadHistoryEntry(entry);
            }
        });
    }

    void closeAsync()
    {
        juce::Component::SafePointer<HistoryPanel> safeThis(this);
        juce::MessageManager::callAsync([safeThis] {
            if (safeThis != nullptr)
                safeThis->owner.showHistory(false);
        });
    }

    SerumFinderAudioProcessorEditor& owner;
    juce::Array<sf::history::Entry> entries;
    KeyboardListBox<sf::SmoothListBox> list;
    juce::TextButton clearBtn { "Clear history" };
    juce::Rectangle<int> anchor;
    juce::Rectangle<int> panel;
    juce::Rectangle<int> footerText;
};

class SerumFinderAudioProcessorEditor::ResultRowComponent : public juce::Component,
                                                            public juce::SettableTooltipClient
{
public:
    class DragHandleComponent : public juce::Component
    {
    public:
        DragHandleComponent(SerumFinderAudioProcessorEditor& ownerRef, int& rowRef)
            : owner(ownerRef), rowIndexRef(rowRef)
        {
            setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        }

        void paint(juce::Graphics& g) override
        {
            auto b = getLocalBounds().toFloat().reduced(1.0f);
            g.setColour(isHovered ? gPal.accent : gPal.surface.overlaidWith(gPal.border.withAlpha(0.6f)));
            g.fillRoundedRectangle(b, 4.0f);
            g.setColour(isHovered ? gPal.accentText : gPal.text);
            g.setFont(juce::Font(juce::FontOptions(11.5f, juce::Font::bold)));
            g.drawText(":: Drag", getLocalBounds(), juce::Justification::centred);
        }

        void mouseEnter(const juce::MouseEvent&) override { isHovered = true; repaint(); }
        void mouseExit(const juce::MouseEvent&) override { isHovered = false; repaint(); }

        void mouseDrag(const juce::MouseEvent& e) override
        {
            if (e.getDistanceFromDragStart() > 3)
                owner.dragMatchAtRow(rowIndexRef);
        }

    private:
        SerumFinderAudioProcessorEditor& owner;
        int& rowIndexRef;
        bool isHovered { false };
    };

    explicit ResultRowComponent(SerumFinderAudioProcessorEditor& ownerRef)
        : owner(ownerRef), dragHandle(ownerRef, rowIndex)
    {
        addAndMakeVisible(playHighBtn);
        addAndMakeVisible(playLowBtn);
        addAndMakeVisible(folderBtn);
        addAndMakeVisible(dragHandle);
        dragHandle.setAccessible(false);
        setWantsKeyboardFocus(true);
        setMouseClickGrabsKeyboardFocus(false);
        setFocusContainerType(FocusContainerType::focusContainer);
        setDescription(owner.audioProcessor.wrapperType == juce::AudioProcessor::wrapperType_Standalone
            ? "Use Up or Down to move, Enter or Space to preview, and Shift F10 for preset actions."
            : "Use Up or Down to move, Enter to preview, and Shift F10 for preset actions.");

        playHighBtn.setRegisterArrow(+1);
        playLowBtn.setRegisterArrow(-1);
        playHighBtn.onClick = [this] { owner.playMatchRegisterAtRow(rowIndex, false); };
        playLowBtn.onClick = [this] { owner.playMatchRegisterAtRow(rowIndex, true); };
        folderBtn.onClick = [this] { owner.revealMatchAtRow(rowIndex); };
    }

    void update(int row, const SearchMatch& match, bool selected)
    {
        if (hasKeyboardFocus(true) && (rowIndex != row || currentMatch.presetPath != match.presetPath))
            owner.resultsListBox.grabKeyboardFocus();
        rowIndex = row;
        currentMatch = match;
        isSelected = selected;
        setTitle(matchTitle(match, row));
        folderBtn.setTitle("Reveal " + match.presetName + " in its folder");
        const bool hasHigh = match.previewMidPath.isNotEmpty();
        const bool hasLow = match.previewLowPath.isNotEmpty() && juce::File(match.previewLowPath).existsAsFile();
        playHighBtn.setPreviewName("high preview of " + match.presetName
                                   + (hasHigh && hasLow && !match.recommendedLow ? ", recommended" : ""));
        playLowBtn.setPreviewName("low preview of " + match.presetName
                                  + (hasHigh && hasLow && match.recommendedLow ? ", recommended" : ""));
        if ((!hasHigh && playHighBtn.hasKeyboardFocus(true)) || (!hasLow && playLowBtn.hasKeyboardFocus(true)))
            grabKeyboardFocus();
        playHighBtn.setEnabled(hasHigh);
        playLowBtn.setEnabled(hasLow);
        playHighBtn.setPlaying(owner.isPathCurrentlyPlaying(match.previewMidPath));
        playLowBtn.setPlaying(hasLow && owner.isPathCurrentlyPlaying(match.previewLowPath));
        // Outline the register the search matched, but only when there is a real choice.
        playHighBtn.setRecommended(hasLow && !match.recommendedLow);
        playLowBtn.setRecommended(hasLow && match.recommendedLow);
        // No tooltips on the play buttons: the arrows say enough and the popups got in the way.
        juce::String tip = match.presetName + "\n" + match.presetPath;
        if (match.alsoInText.isNotEmpty())
            tip += "\nAlso in: " + match.alsoInText;
        setTooltip(tip);
        repaint();
    }

    void paint(juce::Graphics& g) override
    {
        auto bounds = getLocalBounds().reduced(2, 1);
        g.setColour(isSelected ? kRowSelected : kRowBg);
        g.fillRoundedRectangle(bounds.toFloat(), 5.0f);

        // Rank badge (#1 .. #7 gradation)
        auto rankArea = bounds.removeFromLeft(34).reduced(4, 10);
        const int rankNum = currentMatch.rank > 0 ? currentMatch.rank : (rowIndex + 1);
        juce::Colour rankCol = gPal.faint;
        if (rankNum == 1)
            rankCol = gPal.success;
        else if (rankNum == 2)
            rankCol = juce::Colour(0xff06b6d4);
        else if (rankNum == 3)
            rankCol = juce::Colour(0xff3b82f6);
        g.setColour(rankCol);
        g.fillRoundedRectangle(rankArea.toFloat(), 4.0f);
        g.setColour(juce::Colours::white);
        g.setFont(juce::Font(juce::FontOptions(12.0f, juce::Font::bold)));
        g.drawText("#" + juce::String(rankNum), rankArea, juce::Justification::centred);

        auto badgeArea = bounds.removeFromLeft(36).reduced(3, 10);
        bool isS2 = currentMatch.synth == "serum2";
        g.setColour(isS2 ? gPal.serum2 : gPal.serum1);
        g.fillRoundedRectangle(badgeArea.toFloat(), 4.0f);
        g.setColour(juce::Colours::white);
        g.setFont(11.5f);
        g.drawText(isS2 ? "S2" : "S1", badgeArea, juce::Justification::centred);

        auto scoreArea = bounds.removeFromRight(68).reduced(4, 6);
        auto btnReserve = bounds.removeFromRight(224);  // play high / low, Folder, Drag (see resized)
        juce::ignoreUnused(btnReserve);

        const float pctFrac = juce::jlimit(0.0f, 1.0f, static_cast<float>(currentMatch.scorePct / 100.0));
        g.setColour(rankNum == 1 ? kAccentGreen : (rankNum <= 3 ? kAccent : kTextMain));
        g.setFont(juce::Font(juce::FontOptions(13.0f, juce::Font::bold)));
        g.drawText(juce::String(currentMatch.scorePct, 1) + "%",
                   scoreArea.removeFromTop(20), juce::Justification::centredRight);

        auto barBg = scoreArea.removeFromBottom(6).toFloat();
        g.setColour(gPal.bg.overlaidWith(gPal.border.withAlpha(0.5f)));
        g.fillRoundedRectangle(barBg, 3.0f);
        g.setColour(rankNum == 1 ? kAccentGreen : kAccent);
        g.fillRoundedRectangle(barBg.withWidth(barBg.getWidth() * pctFrac), 3.0f);

        auto textArea = bounds.reduced(6, 4);
        auto titleRow = textArea.removeFromTop(19);
        if (currentMatch.duplicateCount > 0)
        {
            const juce::String dupText = "+" + juce::String(currentMatch.duplicateCount);
            auto dupPill = titleRow.removeFromRight(30).reduced(0, 2);
            g.setColour(gPal.accent.withAlpha(0.18f));
            g.fillRoundedRectangle(dupPill.toFloat(), 4.0f);
            g.setColour(gPal.accent);
            g.setFont(juce::Font(juce::FontOptions(10.5f, juce::Font::bold)));
            g.drawText(dupText, dupPill, juce::Justification::centred);
            titleRow.removeFromRight(4);
        }
        g.setColour(kTextMain);
        g.setFont(juce::Font(juce::FontOptions(13.5f, juce::Font::bold)));
        g.drawText(currentMatch.presetName, titleRow, juce::Justification::centredLeft, true);

        g.setColour(kTextMuted);
        g.setFont(11.5f);
        const juce::String subText = currentMatch.alsoInText.isNotEmpty()
                                         ? ("also in: " + currentMatch.alsoInText + "  |  " + currentMatch.libraryName + "  |  " + currentMatch.presetPath)
                                         : (currentMatch.libraryName + "  |  " + currentMatch.presetPath);
        g.drawText(subText, textArea, juce::Justification::centredLeft, true);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(6, 8);
        area.removeFromRight(72); // space for score text + bar
        dragHandle.setBounds(area.removeFromRight(60).reduced(2, 0));
        folderBtn.setBounds(area.removeFromRight(56).reduced(2, 0));
        playLowBtn.setBounds(area.removeFromRight(46).reduced(2, 0));
        playHighBtn.setBounds(area.removeFromRight(46).reduced(2, 0));
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (a11y::isSystemOrScreenReaderKey(key.getModifiers(), key.getKeyCode()))
            return false;
        if (a11y::is(key, juce::KeyPress::spaceKey)
            && owner.audioProcessor.wrapperType != juce::AudioProcessor::wrapperType_Standalone)
            return false;
        if (a11y::is(key, juce::KeyPress::tabKey) && folderBtn.hasKeyboardFocus(false) && rowIndex + 1 < owner.getNumRows())
            focusListRow(owner.resultsListBox, rowIndex + 1);
        else if (a11y::is(key, juce::KeyPress::tabKey, false, false, true) && hasKeyboardFocus(false) && rowIndex > 0)
        {
            if (auto* previous = dynamic_cast<ResultRowComponent*>(getListRowForFocus(owner.resultsListBox, rowIndex - 1)))
                previous->folderBtn.grabKeyboardFocus();
        }
        else if (a11y::isContextMenuKey(key))
            showContextMenu();
        else if (a11y::is(key, 'c', true))
            copyPresetPath(owner, currentMatch.presetPath);
        else if (owner.resultsListBox.navigate(key, rowIndex))
            return true;
        else if (hasKeyboardFocus(false) && hasPreview()
                 && (a11y::is(key, juce::KeyPress::returnKey) || a11y::is(key, juce::KeyPress::spaceKey)))
            owner.playMatchAtRow(rowIndex);
        else
            return false;
        return true;
    }

#if JUCE_WINDOWS
    bool keyStateChanged(bool isKeyDown) override
    {
        // JUCE 8 forwards VK_APPS only as a key-state change on Windows.
        const bool down = juce::KeyPress::isKeyCurrentlyDown(0x1005d);
        if (isKeyDown && down && a11y::modsAre(juce::ModifierKeys::getCurrentModifiers(), false, false, false))
        {
            appsKeyDown = true;
            return true;
        }
        if (!isKeyDown && !down && std::exchange(appsKeyDown, false))
        {
            showContextMenu();
            return true;
        }
        return false;
    }
#endif

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::listItem,
            juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press, [this] {
                if (hasPreview())
                    owner.playMatchAtRow(rowIndex);
            }).addAction(juce::AccessibilityActionType::showMenu, [this] { showContextMenu(); }));
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu() && e.mouseWasClicked())
            showContextMenu(true, false);
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (e.getDistanceFromDragStart() > 6 && !e.mods.isPopupMenu())
            owner.dragMatchAtRow(rowIndex);
    }

    // Smooth scrolling: hand the wheel to the list, not to its Viewport (which jumps rows).
    // The buttons in the row pass their wheel events up to here.
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        if (!sf::SmoothListBox::routeWheel(*this, wheel))
            juce::Component::mouseWheelMove(e, wheel);
    }

private:
    bool hasPreview() const
    {
        return playHighBtn.isEnabled() || playLowBtn.isEnabled() || currentMatch.previewWavPath.isNotEmpty();
    }

    void showContextMenu(bool canDefer = true, bool requiresFocus = true)
    {
        const auto path = currentMatch.presetPath;
        auto* peer = owner.getPeer();
        if (!isShowing() || peer == nullptr || isCurrentlyBlockedByAnotherModalComponent())
            return;
        if (requiresFocus && peer->isFocused() && !hasKeyboardFocus(true))
            grabKeyboardFocus();
        if (requiresFocus && (!peer->isFocused() || !hasKeyboardFocus(true)))
        {
            if (canDefer)
                juce::MessageManager::callAsync([safe = juce::Component::SafePointer<ResultRowComponent>(this), path] {
                    if (safe != nullptr && safe->currentMatch.presetPath == path)
                        safe->showContextMenu(false);
                });
            return;
        }
        const juce::File file(path);
        const bool exists = file.existsAsFile();
        juce::PopupMenu menu;
        menu.addItem(1, "Copy preset path", path.isNotEmpty());
        menu.addItem(2, "Reveal preset in folder", exists);
        menu.addItem(3, "Search using this preset", exists && isSupportedPresetFile(file));
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeOwner(&owner);
        owner.lookAndFeel.showMenu(menu, juce::PopupMenu::Options().withTargetComponent(this),
                                  "Preset actions: " + currentMatch.presetName, [safeOwner, path, file](int result) {
            if (safeOwner == nullptr)
                return;
            if (result == 1)
            {
                juce::SystemClipboard::copyTextToClipboard(path);
                safeOwner->announcer.say("Preset path copied.");
            }
            else if (result == 2)
                file.revealToUser();
            else if (result == 3)
                safeOwner->loadPresetFile(file);
        });
    }

    SerumFinderAudioProcessorEditor& owner;
    int rowIndex { -1 };
    bool isSelected { false };
    SearchMatch currentMatch;
#if JUCE_WINDOWS
    bool appsKeyDown { false };
#endif

    PlayPauseButton playHighBtn;
    PlayPauseButton playLowBtn;
    juce::TextButton folderBtn { "Folder" };
    DragHandleComponent dragHandle;
};

class SerumFinderAudioProcessorEditor::LibraryRowComponent : public juce::Component
{
public:
    explicit LibraryRowComponent(SerumFinderAudioProcessorEditor& ownerRef)
        : owner(ownerRef)
    {
        addAndMakeVisible(enabledToggle);
        addAndMakeVisible(synthBtn);
        addAndMakeVisible(removeBtn);
        setWantsKeyboardFocus(true);
        setMouseClickGrabsKeyboardFocus(false);
        setFocusContainerType(FocusContainerType::focusContainer);
        for (auto* button : std::initializer_list<juce::Button*> { &enabledToggle, &synthBtn, &removeBtn })
            button->setWantsKeyboardFocus(true);

        enabledToggle.onClick = [this] { owner.toggleLibraryEnabled(rowIndex, enabledToggle.getToggleState()); };
        synthBtn.onClick = [this] { owner.toggleLibrarySynth(rowIndex); };
        removeBtn.onClick = [this] { owner.removeLibraryAtRow(rowIndex); };
        removeBtn.getProperties().set(sf::kRole, sf::kDanger);
    }

    void update(int row, const LibraryEntry& entry)
    {
        if (hasKeyboardFocus(true) && (rowIndex != row || current.path != entry.path))
            owner.librariesListBox.grabKeyboardFocus();
        rowIndex = row;
        current = entry;
        setTitle(entry.accessibleTitle());
        enabledToggle.setTitle("Enable " + entry.name);
        removeBtn.setTitle("Remove folder " + entry.name);
        enabledToggle.setToggleState(entry.enabled, juce::dontSendNotification);
        const bool isS2 = (entry.synth == "serum2");
        synthBtn.setButtonText(isS2 ? "S2" : "S1");
        synthBtn.setTitle("Change synth for " + entry.name + (isS2 ? ", currently Serum 2" : ", currently Serum 1"));
        synthBtn.setColour(juce::TextButton::buttonColourId, isS2 ? gPal.serum2 : gPal.serum1);
        synthBtn.setColour(juce::TextButton::textColourOffId, juce::Colours::white);
        repaint();
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (a11y::isSystemOrScreenReaderKey(key.getModifiers(), key.getKeyCode()))
            return false;
        if (owner.librariesListBox.navigate(key, rowIndex))
            return true;
        else if (a11y::is(key, juce::KeyPress::tabKey) && removeBtn.hasKeyboardFocus(false) && rowIndex + 1 < owner.libraries.size())
            focusListRow(owner.librariesListBox, rowIndex + 1);
        else if (a11y::is(key, juce::KeyPress::tabKey, false, false, true) && hasKeyboardFocus(false) && rowIndex > 0)
        {
            if (auto* previous = dynamic_cast<LibraryRowComponent*>(getListRowForFocus(owner.librariesListBox, rowIndex - 1)))
                previous->removeBtn.grabKeyboardFocus();
        }
        else
            return false;
        return true;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::listItem);
    }

    void paint(juce::Graphics& g) override
    {
        auto b = getLocalBounds().reduced(2, 1);
        g.setColour(kRowBg);
        g.fillRoundedRectangle(b.toFloat(), 4.0f);

        auto textArea = b.withTrimmedLeft(72).withTrimmedRight(36).reduced(6, 2);
        g.setColour(current.enabled ? kTextMain : kTextMuted);
        g.setFont(juce::Font(juce::FontOptions(12.5f, juce::Font::bold)));
        g.drawText(current.name + "  |  " + current.path, textArea, juce::Justification::centredLeft, true);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(6, 4);
        enabledToggle.setBounds(area.removeFromLeft(26));
        synthBtn.setBounds(area.removeFromLeft(36).reduced(2, 1));
        removeBtn.setBounds(area.removeFromRight(28).reduced(1, 1));
    }

private:
    SerumFinderAudioProcessorEditor& owner;
    int rowIndex { -1 };
    LibraryEntry current;
    a11y::AccessibleToggleButton enabledToggle;
    juce::TextButton synthBtn { "S1" };
    juce::TextButton removeBtn { "X" };
};

class SerumFinderAudioProcessorEditor::LibrariesListModel : public juce::ListBoxModel
{
public:
    explicit LibrariesListModel(SerumFinderAudioProcessorEditor& ownerRef)
        : owner(ownerRef)
    {
    }

    int getNumRows() override { return owner.libraries.size(); }
    juce::String getNameForRow(int row) override
    {
        return juce::isPositiveAndBelow(row, owner.libraries.size()) ? owner.libraries.getReference(row).accessibleTitle() : juce::String();
    }
    void paintListBoxItem(int, juce::Graphics&, int, int, bool) override {}

    juce::Component* refreshComponentForRow(int rowNumber, bool, juce::Component* existingComponentToUpdate) override
    {
        if (rowNumber < 0 || rowNumber >= owner.libraries.size())
        {
            if (existingComponentToUpdate != nullptr && existingComponentToUpdate->hasKeyboardFocus(true))
                owner.librariesListBox.grabKeyboardFocus();
            delete existingComponentToUpdate;
            return nullptr;
        }
        auto* rowComp = dynamic_cast<LibraryRowComponent*>(existingComponentToUpdate);
        if (rowComp == nullptr)
        {
            delete existingComponentToUpdate;
            rowComp = new LibraryRowComponent(owner);
        }
        rowComp->update(rowNumber, owner.libraries.getReference(rowNumber));
        return rowComp;
    }

private:
    SerumFinderAudioProcessorEditor& owner;
};

// Compact logo (icon + SERUM FINDER) in the header; clicking it opens the About panel
// (version, credits, Telegram channel and GitHub links).
class SerumFinderAudioProcessorEditor::BrandButton : public juce::Button
{
public:
    BrandButton() : juce::Button("About Serum Finder")
    {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        setTooltip("About Serum Finder");
    }

    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        auto b = getLocalBounds().toFloat();
        if (highlighted || down)
        {
            g.setColour(gPal.surfaceAlt.withAlpha(down ? 1.0f : 0.8f));
            g.fillRoundedRectangle(b, 7.0f);
        }
        logo->drawInline(g, b.reduced(kPad).withSizeKeepingCentre(b.getWidth() - kPad * 2.0f, kLogoH), gPal.dark);
    }

    // Width that fits the logo at the header's height (used by the editor's resized()).
    int preferredWidth() const { return (int) std::ceil(logo->inlineWidthForHeight(kLogoH) + kPad * 2.0f + 4.0f); }

private:
    static constexpr float kLogoH = 28.0f, kPad = 3.0f;
    juce::SharedResourcePointer<sf::Logo> logo;
};

class SerumFinderAudioProcessorEditor::WaveformSelectorComponent : public juce::Component,
                                                                   public juce::SettableTooltipClient
{
public:
    explicit WaveformSelectorComponent(SerumFinderAudioProcessorEditor& ownerRef)
        : owner(ownerRef)
    {
        setOpaque(true);
        setWantsKeyboardFocus(true);
        setTitle("Sample selection");
        setDescription("Left and Right move the selection. Hold Shift to move its end, or Control on Windows or Command on macOS to move its start.");
        setTooltip("Click/drag inside selection to seek & listen. Drag top slider to move frame, side handles to resize (0.5s - 20s), or right-drag anywhere to select a new region.");
    }

    void updateAccessibleTitle()
    {
        const auto& state = *owner.uiState;
        setTitle("Sample selection: " + juce::String(state.selectionStartSec, 2) + " to "
                 + juce::String(state.selectionEndSec, 2) + " seconds");
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        const auto mods = key.getModifiers();
        if ((!key.isKeyCode(juce::KeyPress::leftKey) && !key.isKeyCode(juce::KeyPress::rightKey))
            || !a11y::modsAre(mods, mods.isCommandDown(), false, mods.isShiftDown())
            || (mods.isCommandDown() && mods.isShiftDown()))
            return false;

        auto& state = *owner.uiState;
        const double duration = state.loadedSampleDurationSec;
        const double start = state.selectionStartSec, end = state.selectionEndSec;
        const double length = end - start;
        if (duration <= 0.0 || length <= 0.0)
            return false;

        const double step = key.isKeyCode(juce::KeyPress::leftKey) ? -0.1 : 0.1;
        const double minimum = juce::jmin(duration, kMinSelectionSec);
        if (mods.isShiftDown())
            state.selectionEndSec = juce::jlimit(juce::jmin(duration, start + minimum),
                                                  juce::jmin(duration, start + kMaxSelectionSec), end + step);
        else if (mods.isCommandDown())
            state.selectionStartSec = juce::jlimit(juce::jmax(0.0, end - kMaxSelectionSec),
                                                    juce::jmax(0.0, end - minimum), start + step);
        else
        {
            state.selectionStartSec = juce::jlimit(0.0, juce::jmax(0.0, duration - length), start + step);
            state.selectionEndSec = state.selectionStartSec + length;
        }
        if (state.selectionStartSec != start || state.selectionEndSec != end)
        {
            owner.onSelectionChanged(true);
            owner.announcer.sayLatest(getTitle());
            repaint();
        }
        return true;
    }

    bool isDrawingNewSelection(double& outStart, double& outEnd, bool& outHasSpan, bool& outValid) const
    {
        if (dragMode != DragMode::RightSelect)
            return false;
        auto state = owner.uiState;
        const double dur = (state != nullptr) ? state->loadedSampleDurationSec : 0.0;
        const double minLen = juce::jmin(dur, kMinSelectionSec);
        const double len = juce::jmax(0.0, draftEndSec - draftStartSec);
        outStart = draftStartSec;
        outEnd = draftEndSec;
        outHasSpan = dragMovedEnough && (len > 1e-4);
        outValid = outHasSpan && (len >= minLen - 1e-4);
        return true;
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(owner.isDragOver ? kRowSelected : kPanelBg);
        const auto waveBox = waveBoxBounds();
        g.setColour(gPal.surfaceAlt);
        g.fillRoundedRectangle(waveBox, 6.0f);
        g.setColour(gPal.border);
        g.drawRoundedRectangle(waveBox.reduced(0.5f), 6.0f, 1.0f);

        auto state = owner.uiState;
        if (state == nullptr || state->loadedSampleDurationSec <= 0.0)
            return;

        const double dur = state->loadedSampleDurationSec;
        const auto track = trackBounds();
        if (track.getWidth() <= 4.0f)
            return;

        // Top rail background bar (always visible even while drawing a new selection)
        const float railCy = 1.0f + (kTopRailH - 1.0f) * 0.5f;
        g.setColour(gPal.border.withAlpha(0.45f));
        g.fillRoundedRectangle(track.getX(), railCy - 1.5f, track.getWidth(), 3.0f, 1.5f);

        auto drawWaveformBars = [&](float hlX1, float hlX2, bool highlightRange, juce::Colour hlColour) {
            const auto& peaks = state->loadedWaveformPeaks;
            if (peaks.empty())
                return;

            const int nBars = static_cast<int>(peaks.size());
            const float barW = track.getWidth() / static_cast<float>(nBars);
            const float rectW = juce::jmax(1.2f, barW - 1.2f);
            const float midY = track.getCentreY();
            const float halfH = juce::jmax(4.0f, track.getHeight() * 0.43f);

            juce::RectangleList<float> mutedBars;
            juce::RectangleList<float> selectedBars;
            for (int i = 0; i < nBars; ++i)
            {
                const float x = track.getX() + static_cast<float>(i) * barW;
                const float barMid = x + barW * 0.5f;
                const bool inSel = highlightRange && (barMid >= hlX1 && barMid <= hlX2);
                const float h = juce::jmax(2.0f, peaks[static_cast<size_t>(i)] * halfH * 2.0f);
                const juce::Rectangle<float> r(x, midY - h * 0.5f, rectW, h);
                if (inSel)
                    selectedBars.addWithoutMerging(r);
                else
                    mutedBars.addWithoutMerging(r);
            }

            if (!mutedBars.isEmpty())
            {
                g.setColour(gPal.muted.withAlpha(0.32f));
                g.fillRectList(mutedBars);
            }
            if (!selectedBars.isEmpty())
            {
                g.setColour(hlColour);
                g.fillRectList(selectedBars);
            }
        };

        const bool isRightSelecting = (dragMode == DragMode::RightSelect);
        if (isRightSelecting)
        {
            const double minLen = juce::jmin(dur, kMinSelectionSec);
            const double draftLen = juce::jmax(0.0, draftEndSec - draftStartSec);
            const bool hasDraftSpan = dragMovedEnough && (draftLen > 1e-4);
            const bool draftValid = hasDraftSpan && (draftLen >= minLen - 1e-4);
            const float draftX1 = xForTime(draftStartSec, dur, track);
            const float draftX2 = xForTime(draftEndSec, dur, track);
            const juce::Colour draftCol = draftValid ? gPal.accent : gPal.warning;
            const auto draftRect = juce::Rectangle<float>(draftX1, track.getY(),
                                                          juce::jmax(1.5f, draftX2 - draftX1), track.getHeight());

            if (hasDraftSpan)
            {
                g.setColour(draftCol.withAlpha(0.18f));
                g.fillRoundedRectangle(draftRect, 3.0f);
            }

            drawWaveformBars(draftX1, draftX2, hasDraftSpan, draftCol);

            if (hasDraftSpan)
            {
                g.setColour(draftCol.withAlpha(0.95f));
                g.drawRect(draftRect, 1.5f);

                const juce::String badge = draftValid
                    ? formatTimeRange(draftStartSec, draftEndSec, dur)
                    : (formatTimeRange(draftStartSec, draftEndSec, dur) + "  (min " + juce::String(minLen, 1) + "s)");
                const auto font = juce::Font(juce::FontOptions(11.0f, juce::Font::bold));
                const float tw = juce::GlyphArrangement::getStringWidth(font, badge) + 12.0f;
                const float targetCx = (draftX1 + draftX2) * 0.5f;
                const float cx = juce::jlimit(track.getX() + tw * 0.5f, track.getRight() - tw * 0.5f, targetCx);
                auto pill = juce::Rectangle<float>(cx - tw * 0.5f, track.getY() + 2.0f, tw, 17.0f);
                g.setColour(gPal.bg.withAlpha(0.88f));
                g.fillRoundedRectangle(pill, 4.0f);
                g.setColour(draftValid ? gPal.border : gPal.warning.withAlpha(0.8f));
                g.drawRoundedRectangle(pill, 4.0f, 1.0f);
                g.setColour(gPal.text);
                g.setFont(font);
                g.drawText(badge, pill.toNearestInt(), juce::Justification::centred);
            }
            else
            {
                const float ax = xForTime(dragAnchorTime, dur, track);
                g.setColour(gPal.accent.withAlpha(0.9f));
                g.fillRect(ax - 0.75f, track.getY(), 1.5f, track.getHeight());
            }
            return;
        }

        const double selStart = juce::jlimit(0.0, dur, state->selectionStartSec);
        const double selEnd = juce::jlimit(selStart, dur, state->selectionEndSec);
        const float selX1 = xForTime(selStart, dur, track);
        const float selX2 = juce::jmax(selX1 + 2.0f, xForTime(selEnd, dur, track));

        // Selected region background highlight
        auto selRect = juce::Rectangle<float>(selX1, track.getY(), selX2 - selX1, track.getHeight());
        g.setColour(gPal.accent.withAlpha(0.16f));
        g.fillRoundedRectangle(selRect, 3.0f);

        // Waveform bars batched into two RectangleLists (brighter inside selected fragment)
        drawWaveformBars(selX1, selX2, true, gPal.accent);

        // Selection frame + external grip handles (outer tabs stay distinct even on narrow fragments)
        const bool isSelectingNew = (dragMode == DragMode::ClickOrSelect && dragMovedEnough);
        const float lineAlpha = (dragMode == DragMode::ScrubPlayhead
                                 || dragMode == DragMode::MoveWindow
                                 || isSelectingNew
                                 || hoverZone == HitZone::Body
                                 || hoverZone == HitZone::TopHandle)
                                    ? 0.95f
                                    : 0.78f;
        g.setColour(gPal.accent.withAlpha(lineAlpha));
        g.drawRect(selRect, 1.4f);

        constexpr float handleW = 7.0f;
        auto leftHandle = juce::Rectangle<float>(selX1 - handleW, track.getY(), handleW, track.getHeight());
        auto rightHandle = juce::Rectangle<float>(selX2, track.getY(), handleW, track.getHeight());

        auto drawHandle = [&](juce::Rectangle<float> hr, bool active, bool leftSide) {
            g.setColour(active ? gPal.accent.brighter(0.18f) : gPal.accent);
            g.fillRoundedRectangle(hr, 2.5f);
            g.setColour(gPal.accentText);
            const float gx = hr.getCentreX() + (leftSide ? -0.3f : 0.3f);
            g.fillRect(gx - 0.6f, hr.getCentreY() - 6.0f, 1.2f, 12.0f);
        };

        drawHandle(leftHandle, dragMode == DragMode::ResizeLeft || hoverZone == HitZone::LeftHandle, true);
        drawHandle(rightHandle, dragMode == DragMode::ResizeRight || hoverZone == HitZone::RightHandle, false);

        // Top centered move handle (slides the whole window without resizing)
        const auto topHandle = topHandleBounds(selX1, selX2, track);
        const bool topActive = (dragMode == DragMode::MoveWindow || hoverZone == HitZone::TopHandle);
        const float stemX = juce::jlimit(selX1, selX2, topHandle.getCentreX());
        g.setColour(gPal.accent.withAlpha(0.85f));
        g.fillRect(stemX - 1.0f, topHandle.getBottom(), 2.0f, juce::jmax(0.0f, track.getY() - topHandle.getBottom()));

        g.setColour(topActive ? gPal.accent.brighter(0.18f) : gPal.accent);
        g.fillRoundedRectangle(topHandle, 4.0f);

        g.setColour(gPal.accentText);
        const float thCx = topHandle.getCentreX();
        const float thCy = topHandle.getCentreY();
        for (int dx : { -3, 0, 3 })
            g.fillRect(thCx + static_cast<float>(dx) - 0.5f, thCy - 2.5f, 1.0f, 5.0f);
        if (topHandle.getWidth() >= 30.0f)
        {
            const float axL = topHandle.getX() + 5.5f;
            const float axR = topHandle.getRight() - 5.5f;
            juce::Path arrows;
            arrows.startNewSubPath(axL + 2.5f, thCy - 2.2f);
            arrows.lineTo(axL, thCy);
            arrows.lineTo(axL + 2.5f, thCy + 2.2f);
            arrows.startNewSubPath(axR - 2.5f, thCy - 2.2f);
            arrows.lineTo(axR, thCy);
            arrows.lineTo(axR - 2.5f, thCy + 2.2f);
            g.strokePath(arrows, juce::PathStrokeType(1.3f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
        }

        // Subtle seek guide while hovering inside the selected fragment
        if (dragMode == DragMode::None && hoverZone == HitZone::Body
            && hoverX > selX1 + 1.0f && hoverX < selX2 - 1.0f)
        {
            g.setColour(gPal.text.withAlpha(0.28f));
            g.fillRect(hoverX - 0.5f, track.getY(), 1.0f, track.getHeight());
        }

        // Playhead inside selected fragment while auditioning or scrubbing
        const bool isPlayingLoaded = owner.isPathCurrentlyPlaying(state->loadedSampleFile.getFullPathName());
        if (dragMode == DragMode::ScrubPlayhead || isPlayingLoaded)
        {
            const double playTime = (dragMode == DragMode::ScrubPlayhead)
                                        ? juce::jlimit(selStart, selEnd, scrubTimeSec)
                                        : juce::jlimit(selStart, selEnd, owner.audioProcessor.getPreviewAbsolutePositionSec());
            const float px = xForTime(playTime, dur, track);
            g.setColour(gPal.success);
            g.fillRect(px - 1.0f, track.getY(), 2.0f, track.getHeight());
            juce::Path cap;
            cap.addTriangle(px - 4.0f, track.getY(), px + 4.0f, track.getY(), px, track.getY() + 5.0f);
            g.fillPath(cap);
        }

        // Live timestamp pill while dragging or scrubbing
        const bool showDragPill = (dragMode != DragMode::None)
                                  && (dragMode != DragMode::ClickOrSelect || dragMovedEnough);
        if (showDragPill)
        {
            const bool isScrub = (dragMode == DragMode::ScrubPlayhead);
            const juce::String badge = isScrub
                                           ? formatTimeSec(scrubTimeSec, dur >= 60.0)
                                           : formatTimeRange(selStart, selEnd, dur);
            const auto font = juce::Font(juce::FontOptions(11.0f, juce::Font::bold));
            const float tw = juce::GlyphArrangement::getStringWidth(font, badge) + 12.0f;
            const float targetCx = isScrub ? xForTime(scrubTimeSec, dur, track) : (selX1 + selX2) * 0.5f;
            const float cx = juce::jlimit(track.getX() + tw * 0.5f, track.getRight() - tw * 0.5f, targetCx);
            auto pill = juce::Rectangle<float>(cx - tw * 0.5f, track.getY() + 2.0f, tw, 17.0f);
            g.setColour(gPal.bg.withAlpha(0.88f));
            g.fillRoundedRectangle(pill, 4.0f);
            g.setColour(gPal.border);
            g.drawRoundedRectangle(pill, 4.0f, 1.0f);
            g.setColour(gPal.text);
            g.setFont(font);
            g.drawText(badge, pill.toNearestInt(), juce::Justification::centred);
        }
    }

    void mouseMove(const juce::MouseEvent& e) override
    {
        const auto next = hitTestZone(e.position);
        const bool zoneChanged = (next != hoverZone);
        const bool xMovedInBody = (next == HitZone::Body && std::abs(e.position.x - hoverX) >= 1.0f);
        hoverZone = next;
        hoverX = e.position.x;
        if (zoneChanged)
            updateCursorForZone(hoverZone);
        if (zoneChanged || xMovedInBody)
            repaint();
    }

    void mouseExit(const juce::MouseEvent&) override
    {
        hoverX = -1.0f;
        if (dragMode == DragMode::None && hoverZone != HitZone::None)
        {
            hoverZone = HitZone::None;
            setMouseCursor(juce::MouseCursor::NormalCursor);
            repaint();
        }
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        auto state = owner.uiState;
        if (state == nullptr || state->loadedSampleDurationSec <= 0.0 || dragMode != DragMode::None)
            return;

        const bool isLeft = e.mods.isLeftButtonDown();
        const bool isRight = e.mods.isRightButtonDown();
        if (!isLeft && !isRight)
            return;

        const double dur = state->loadedSampleDurationSec;
        const auto track = trackBounds();
        dragOrigStart = juce::jlimit(0.0, dur, state->selectionStartSec);
        dragOrigEnd = juce::jlimit(dragOrigStart, dur, state->selectionEndSec);
        dragAnchorX = e.position.x;
        dragAnchorTime = timeForX(e.position.x, dur, track);
        dragMovedEnough = false;
        hoverX = e.position.x;

        if (isRight)
        {
            dragMode = DragMode::RightSelect;
            draftStartSec = dragAnchorTime;
            draftEndSec = dragAnchorTime;
            setMouseCursor(juce::MouseCursor::CrosshairCursor);
            repaint();
            owner.repaint(owner.getDropZoneTitleBounds());
            return;
        }

        switch (hitTestZone(e.position))
        {
            case HitZone::TopHandle:   dragMode = DragMode::MoveWindow; break;
            case HitZone::LeftHandle:  dragMode = DragMode::ResizeLeft; break;
            case HitZone::RightHandle: dragMode = DragMode::ResizeRight; break;
            case HitZone::Body:
                dragMode = DragMode::ScrubPlayhead;
                scrubTimeSec = juce::jlimit(dragOrigStart, dragOrigEnd, dragAnchorTime);
                lastScrubSeekMs = juce::Time::getMillisecondCounter();
                owner.seekAndPlayLoadedSample(scrubTimeSec);
                repaint();
                return;
            default:
                dragMode = DragMode::ClickOrSelect;
                break;
        }

        if (owner.isPathCurrentlyPlaying(state->loadedSampleFile.getFullPathName()))
        {
            owner.audioProcessor.stopPreview(false);
            state->currentlyPlayingPath.clear();
            owner.updatePlaybackIcons();
        }
        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        auto state = owner.uiState;
        if (state == nullptr || state->loadedSampleDurationSec <= 0.0 || dragMode == DragMode::None)
            return;

        const double dur = state->loadedSampleDurationSec;
        const auto track = trackBounds();
        const double t = timeForX(e.position.x, dur, track);

        if (dragMode == DragMode::ScrubPlayhead)
        {
            scrubTimeSec = juce::jlimit(dragOrigStart, dragOrigEnd, t);
            const juce::uint32 nowMs = juce::Time::getMillisecondCounter();
            if (nowMs - lastScrubSeekMs >= 70)
            {
                lastScrubSeekMs = nowMs;
                owner.seekAndPlayLoadedSample(scrubTimeSec);
            }
            repaint();
            return;
        }

        if (dragMode == DragMode::RightSelect)
        {
            if (!dragMovedEnough && (e.getDistanceFromDragStart() >= 2 || std::abs(e.position.x - dragAnchorX) >= 2.0f))
            {
                dragMovedEnough = true;
                if (owner.isPathCurrentlyPlaying(state->loadedSampleFile.getFullPathName()))
                {
                    owner.audioProcessor.stopPreview(false);
                    state->currentlyPlayingPath.clear();
                    owner.updatePlaybackIcons();
                }
            }
            if (dragMovedEnough)
                updateRightSelectDraft(e.position.x, dur, track);
            repaint();
            owner.repaint(owner.getDropZoneTitleBounds());
            return;
        }

        const double minLen = juce::jmin(dur, kMinSelectionSec);
        const double maxLen = juce::jmin(dur, kMaxSelectionSec);

        double newStart = state->selectionStartSec;
        double newEnd = state->selectionEndSec;

        if (dragMode == DragMode::MoveWindow)
        {
            const double winLen = juce::jlimit(minLen, maxLen, dragOrigEnd - dragOrigStart);
            const double dt = (track.getWidth() > 0.0f)
                                  ? (static_cast<double>(e.position.x - dragAnchorX) / static_cast<double>(track.getWidth())) * dur
                                  : 0.0;
            newStart = juce::jlimit(0.0, juce::jmax(0.0, dur - winLen), dragOrigStart + dt);
            newEnd = newStart + winLen;
        }
        else if (dragMode == DragMode::ResizeLeft)
        {
            newEnd = dragOrigEnd;
            const double lo = juce::jmax(0.0, dragOrigEnd - maxLen);
            const double hi = juce::jmax(0.0, dragOrigEnd - minLen);
            newStart = juce::jlimit(lo, hi, t);
        }
        else if (dragMode == DragMode::ResizeRight)
        {
            newStart = dragOrigStart;
            const double lo = juce::jmin(dur, dragOrigStart + minLen);
            const double hi = juce::jmin(dur, dragOrigStart + maxLen);
            newEnd = juce::jlimit(lo, hi, t);
        }
        else if (dragMode == DragMode::ClickOrSelect)
        {
            if (!dragMovedEnough && e.getDistanceFromDragStart() >= 4)
                dragMovedEnough = true;
            if (!dragMovedEnough)
                return;

            if (t >= dragAnchorTime)
            {
                newStart = dragAnchorTime;
                newEnd = juce::jlimit(juce::jmin(dur, newStart + minLen),
                                      juce::jmin(dur, newStart + maxLen),
                                      t);
                if (newEnd - newStart < minLen)
                    newStart = juce::jmax(0.0, newEnd - minLen);
            }
            else
            {
                newEnd = dragAnchorTime;
                newStart = juce::jlimit(juce::jmax(0.0, newEnd - maxLen),
                                      juce::jmax(0.0, newEnd - minLen),
                                      t);
                if (newEnd - newStart < minLen)
                    newEnd = juce::jmin(dur, newStart + minLen);
            }
        }

        state->selectionStartSec = newStart;
        state->selectionEndSec = newEnd;
        repaint();
        owner.onSelectionChanged(false);
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        if (dragMode == DragMode::None)
            return;

        auto state = owner.uiState;
        if (dragMode == DragMode::RightSelect)
        {
            bool committed = false;
            if (state != nullptr && state->loadedSampleDurationSec > 0.0)
            {
                const double dur = state->loadedSampleDurationSec;
                const auto track = trackBounds();
                if (!dragMovedEnough && (e.getDistanceFromDragStart() >= 2 || std::abs(e.position.x - dragAnchorX) >= 2.0f))
                    dragMovedEnough = true;
                if (dragMovedEnough)
                    updateRightSelectDraft(e.position.x, dur, track);

                const double minLen = juce::jmin(dur, kMinSelectionSec);
                const double draftLen = juce::jmax(0.0, draftEndSec - draftStartSec);
                if (dragMovedEnough && draftLen >= (minLen - 1e-4))
                {
                    state->selectionStartSec = draftStartSec;
                    state->selectionEndSec = draftEndSec;
                    committed = (std::abs(state->selectionStartSec - dragOrigStart) > 1e-4
                                 || std::abs(state->selectionEndSec - dragOrigEnd) > 1e-4);
                }
                else
                {
                    // Accidental right-click or drag shorter than minLen -> restore previous selection
                    state->selectionStartSec = dragOrigStart;
                    state->selectionEndSec = dragOrigEnd;
                }
            }

            dragMode = DragMode::None;
            dragMovedEnough = false;
            hoverX = e.position.x;
            hoverZone = hitTestZone(e.position);
            updateCursorForZone(hoverZone);
            repaint();
            if (committed)
                owner.onSelectionChanged(true);
            else
                owner.repaint(owner.getDropZoneTitleBounds());
            return;
        }

        if (dragMode == DragMode::ScrubPlayhead)
        {
            if (state != nullptr && state->loadedSampleDurationSec > 0.0 && e.getDistanceFromDragStart() >= 3)
            {
                const double dur = state->loadedSampleDurationSec;
                const double t = timeForX(e.position.x, dur, trackBounds());
                scrubTimeSec = juce::jlimit(dragOrigStart, dragOrigEnd, t);
                owner.seekAndPlayLoadedSample(scrubTimeSec);
            }
            dragMode = DragMode::None;
            dragMovedEnough = false;
            hoverX = e.position.x;
            hoverZone = hitTestZone(e.position);
            updateCursorForZone(hoverZone);
            repaint();
            return;
        }

        if (state != nullptr && state->loadedSampleDurationSec > 0.0
            && dragMode == DragMode::ClickOrSelect && !dragMovedEnough)
        {
            const double dur = state->loadedSampleDurationSec;
            const double minLen = juce::jmin(dur, kMinSelectionSec);
            const double maxLen = juce::jmin(dur, kMaxSelectionSec);
            const double winLen = juce::jlimit(minLen, maxLen,
                                               (dragOrigEnd > dragOrigStart) ? (dragOrigEnd - dragOrigStart)
                                                                             : juce::jmin(dur, kDefaultSelectionSec));
            const double newStart = juce::jlimit(0.0, juce::jmax(0.0, dur - winLen), dragAnchorTime - winLen * 0.5);
            state->selectionStartSec = newStart;
            state->selectionEndSec = newStart + winLen;
        }

        const bool changed = state != nullptr
                             && (std::abs(state->selectionStartSec - dragOrigStart) > 1e-4
                                 || std::abs(state->selectionEndSec - dragOrigEnd) > 1e-4);
        dragMode = DragMode::None;
        dragMovedEnough = false;
        hoverX = e.position.x;
        hoverZone = hitTestZone(e.position);
        updateCursorForZone(hoverZone);
        repaint();
        if (changed)
            owner.onSelectionChanged(true);
    }

private:
    static constexpr float kTopRailH = 13.0f;

    enum class HitZone { None, TopHandle, LeftHandle, RightHandle, Body, Track };
    enum class DragMode { None, MoveWindow, ResizeLeft, ResizeRight, ScrubPlayhead, ClickOrSelect, RightSelect };

    juce::Rectangle<float> waveBoxBounds() const
    {
        return getLocalBounds().toFloat().withTrimmedTop(kTopRailH);
    }

    juce::Rectangle<float> trackBounds() const
    {
        return waveBoxBounds().reduced(9.0f, 3.0f);
    }

    static juce::Rectangle<float> topHandleBounds(float selX1, float selX2, const juce::Rectangle<float>& track)
    {
        const float maxW = juce::jmax(16.0f, track.getWidth());
        const float w = juce::jmin(maxW, juce::jlimit(34.0f, 54.0f, (selX2 - selX1) * 0.48f));
        const float cx = (selX1 + selX2) * 0.5f;
        const float x = juce::jlimit(track.getX(), juce::jmax(track.getX(), track.getRight() - w), cx - w * 0.5f);
        return { x, 1.0f, w, kTopRailH - 1.0f };
    }

    static float xForTime(double t, double dur, const juce::Rectangle<float>& track)
    {
        if (dur <= 0.0)
            return track.getX();
        return track.getX() + static_cast<float>(juce::jlimit(0.0, 1.0, t / dur)) * track.getWidth();
    }

    static double timeForX(float x, double dur, const juce::Rectangle<float>& track)
    {
        if (track.getWidth() <= 0.0f || dur <= 0.0)
            return 0.0;
        return juce::jlimit(0.0, dur, static_cast<double>((x - track.getX()) / track.getWidth()) * dur);
    }

    HitZone hitTestZone(juce::Point<float> pos) const
    {
        auto state = owner.uiState;
        if (state == nullptr || state->loadedSampleDurationSec <= 0.0)
            return HitZone::None;

        const double dur = state->loadedSampleDurationSec;
        const auto waveBox = waveBoxBounds();
        const auto track = trackBounds();
        const float x1 = xForTime(state->selectionStartSec, dur, track);
        const float x2 = xForTime(state->selectionEndSec, dur, track);

        if (topHandleBounds(x1, x2, track).expanded(4.0f, 2.0f).contains(pos))
            return HitZone::TopHandle;

        if (pos.y < waveBox.getY())
            return HitZone::None;

        const float x = pos.x;
        const float span = x2 - x1;

        if (span >= 16.0f)
        {
            if (x >= x1 - 11.0f && x <= x1 + 2.0f) return HitZone::LeftHandle;
            if (x >= x2 - 2.0f && x <= x2 + 11.0f)  return HitZone::RightHandle;
            if (x > x1 + 2.0f && x < x2 - 2.0f)     return HitZone::Body;
        }
        else
        {
            if (x >= x1 - 11.0f && x <= x1)         return HitZone::LeftHandle;
            if (x >= x2 && x <= x2 + 11.0f)         return HitZone::RightHandle;
            if (span >= 4.0f && x > x1 && x < x2)   return HitZone::Body;
        }

        if (waveBox.contains(pos))
            return HitZone::Track;
        return HitZone::None;
    }

    void updateCursorForZone(HitZone z)
    {
        switch (z)
        {
            case HitZone::TopHandle:   setMouseCursor(juce::MouseCursor::DraggingHandCursor); break;
            case HitZone::LeftHandle:
            case HitZone::RightHandle: setMouseCursor(juce::MouseCursor::LeftRightResizeCursor); break;
            case HitZone::Body:        setMouseCursor(juce::MouseCursor::PointingHandCursor); break;
            case HitZone::Track:       setMouseCursor(juce::MouseCursor::CrosshairCursor); break;
            default:                   setMouseCursor(juce::MouseCursor::NormalCursor); break;
        }
    }

    void updateRightSelectDraft(float x, double dur, const juce::Rectangle<float>& track)
    {
        const double t = timeForX(x, dur, track);
        const double maxLen = juce::jmin(dur, kMaxSelectionSec);
        if (t >= dragAnchorTime)
        {
            draftStartSec = dragAnchorTime;
            draftEndSec = juce::jmin(dur, juce::jmin(dragAnchorTime + maxLen, t));
        }
        else
        {
            draftEndSec = dragAnchorTime;
            draftStartSec = juce::jmax(0.0, juce::jmax(dragAnchorTime - maxLen, t));
        }
    }

    SerumFinderAudioProcessorEditor& owner;
    HitZone hoverZone { HitZone::None };
    DragMode dragMode { DragMode::None };
    float hoverX { -1.0f };
    double dragOrigStart { 0.0 };
    double dragOrigEnd { 0.0 };
    double draftStartSec { 0.0 };
    double draftEndSec { 0.0 };
    float dragAnchorX { 0.0f };
    double dragAnchorTime { 0.0 };
    double scrubTimeSec { 0.0 };
    juce::uint32 lastScrubSeekMs { 0 };
    bool dragMovedEnough { false };
};

namespace
{
juce::String speedLabel(const juce::String& speed)
{
    return speed == "max" ? "Maximum" : speed == "half" ? "Half" : "Almost max";
}

juce::String speedEffect(const juce::String& speed)
{
    return speed == "max"    ? "Fastest. The computer is hard to use meanwhile: best overnight."
           : speed == "half" ? "Slower, but you can keep working: the DAW stays responsive."
                             : "Fast. Video, browser and chats still work, nothing heavier.";
}

// What each mode does, with this computer's numbers (the same text as in Setup's "i" dialog).
juce::String speedExplanation()
{
    namespace is = sf::indexspeed;
    const int t = is::threads();
    const double ram = is::ramGb();
    auto gb = [](double v) { return juce::String(v, 1); };
    const auto bullet = juce::String::fromUTF8("\xe2\x80\xa2 ");
    juce::String s;
    s << "Indexing plays every preset in its own copy of Serum (a \"worker\"). More workers at once = faster, "
         "but more CPU and RAM. Before every batch of presets Serum Finder checks the free RAM and starts as many "
         "workers as the chosen mode allows: the smaller of the CPU and the RAM limit.\n\n"
      << "This PC: " << t << " threads, " << juce::roundToInt(ram) << " GB RAM. One worker needs about 0.9 GB with "
         "Serum 1 and up to 2.5 GB with Serum 2 (measured while indexing).\n\n"
      << bullet << "Half: half the threads = " << is::cpuWorkers("half", t) << " workers, and at most half of the free RAM "
         "(at least " << gb(is::keepFreeGb("half", ram)) << " GB stays free). Slower, but you can keep working; the DAW "
         "stays responsive.\n"
      << bullet << "Almost max (default): " << is::cpuWorkers("high", t) << " workers (threads - " << is::highDrop(t)
      << "), keeps " << gb(is::keepFreeGb("high", ram)) << " GB RAM free. Video, browser and chats still work, nothing "
         "heavier.\n"
      << bullet << "Maximum: threads - 1 = " << is::cpuWorkers("max", t) << " workers, keeps "
      << gb(is::keepFreeGb("max", ram)) << " GB RAM free. Fastest; the computer is hard to use meanwhile. Good for "
         "overnight.\n\n"
      << "You can switch the speed at any time, also while indexing runs: it applies from the next batch (a few "
         "seconds). Stop whenever you like; Start / Resume Indexing later continues where it stopped.";
    return s;
}
} // namespace

// Under the speed choice, short enough for one line next to it
static juce::String speedShort(const juce::String& speed)
{
    return speed == "max" ? "PC is hard to use, best overnight"
           : speed == "half" ? "You can keep working"
                             : "Video and browser still work";
}

// Round "i" next to "Indexing speed" (same look as in Setup)
class SerumFinderAudioProcessorEditor::SpeedInfoButton : public juce::Button
{
public:
    SpeedInfoButton() : juce::Button("Indexing speed info") { setMouseCursor(juce::MouseCursor::PointingHandCursor); }

    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        auto r = getLocalBounds().toFloat().reduced(1.5f);
        g.setColour(highlighted || down ? gPal.accent.withAlpha(0.16f) : gPal.surfaceAlt);
        g.fillEllipse(r);
        g.setColour(highlighted ? gPal.accent : gPal.border);
        g.drawEllipse(r.reduced(0.5f), 1.0f);
        g.setColour(highlighted ? gPal.accent : gPal.text);
        g.setFont(juce::Font(juce::FontOptions(r.getHeight() * 0.62f, juce::Font::bold)));
        g.drawText("i", r.translated(0.0f, 0.5f), juce::Justification::centred);
    }
};

// Half | Almost max | Maximum as one segmented control: a track with the chosen option filled in
// the accent colour, like the Search / Libraries tabs in the header.
class SerumFinderAudioProcessorEditor::SpeedSelector : public juce::Component,
                                                       public juce::SettableTooltipClient
{
public:
    std::function<void(const juce::String&)> onChange;

    SpeedSelector()
    {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        setWantsKeyboardFocus(true);
        setTitle("Indexing speed: " + speedLabel(selected));
        setDescription("Use Left or Right to change speed, or press to cycle through speeds.");
    }

    void setSelected(const juce::String& id)
    {
        if (id != selected)
        {
            selected = id;
            setTitle("Indexing speed: " + speedLabel(selected));
            repaint();
        }
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (a11y::is(key, juce::KeyPress::leftKey) || a11y::is(key, juce::KeyPress::rightKey))
            changeBy(key.isKeyCode(juce::KeyPress::leftKey) ? -1 : 1, false);
        else if (a11y::is(key, juce::KeyPress::returnKey) || a11y::is(key, juce::KeyPress::spaceKey))
            changeBy(1, true);
        else
            return false;
        return true;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::button,
            juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press, [this] { changeBy(1, true); }));
    }

    void paint(juce::Graphics& g) override
    {
        const auto& ids = sf::indexspeed::ids();
        auto track = getLocalBounds().toFloat().reduced(0.5f);
        constexpr float radius = 8.0f;
        g.setColour(gPal.surfaceAlt);
        g.fillRoundedRectangle(track, radius);
        g.setColour(gPal.border);
        g.drawRoundedRectangle(track, radius, 1.0f);

        for (int i = 0; i < ids.size(); ++i)
        {
            const auto seg = segment(i).toFloat();
            const bool sel = ids[i] == selected;
            const bool hov = i == hovered && !sel;
            if (sel || hov)
            {
                g.setColour(sel ? gPal.accent : gPal.text.withAlpha(gPal.dark ? 0.07f : 0.06f));
                g.fillRoundedRectangle(seg.reduced(3.0f), radius - 3.0f);
            }
            else if (i > 0 && ids[i - 1] != selected)
            {
                // thin divider between two options that are not chosen
                g.setColour(gPal.border);
                g.fillRect(seg.getX() - 0.5f, seg.getY() + 8.0f, 1.0f, seg.getHeight() - 16.0f);
            }
            g.setColour(sel ? gPal.accentText : (hov ? gPal.text : gPal.text.withAlpha(0.78f)));
            g.setFont(juce::Font(juce::FontOptions(13.5f, sel ? juce::Font::bold : juce::Font::plain)));
            g.drawText(speedLabel(ids[i]), seg.toNearestInt(), juce::Justification::centred, false);
        }
    }

    void mouseMove(const juce::MouseEvent& e) override { setHovered(indexAt(e.x)); }
    void mouseExit(const juce::MouseEvent&) override { setHovered(-1); }

    void mouseUp(const juce::MouseEvent& e) override
    {
        const int i = indexAt(e.x);
        if (e.mouseWasClicked() && getLocalBounds().contains(e.getPosition()) && i >= 0 && onChange)
            onChange(sf::indexspeed::ids()[i]);
    }

private:
    void changeBy(int delta, bool wrap)
    {
        const auto& ids = sf::indexspeed::ids();
        const int next = ids.indexOf(selected) + delta;
        const auto id = ids[wrap ? next % ids.size() : juce::jlimit(0, ids.size() - 1, next)];
        if (onChange != nullptr && id != selected)
        {
            onChange(id);
            a11y::announce(*this, getTitle());
        }
    }

    juce::Rectangle<int> segment(int i) const
    {
        const int n = sf::indexspeed::ids().size();
        const int x0 = getWidth() * i / n, x1 = getWidth() * (i + 1) / n;
        return { x0, 0, x1 - x0, getHeight() };
    }

    int indexAt(int x) const
    {
        const int n = sf::indexspeed::ids().size();
        return getWidth() > 0 ? juce::jlimit(0, n - 1, x * n / getWidth()) : -1;
    }

    void setHovered(int i)
    {
        if (i == hovered)
            return;
        hovered = i;
        setTooltip(i >= 0 ? speedEffect(sf::indexspeed::ids()[i]) + " You can change it while indexing runs."
                          : juce::String());
        repaint();
    }

    juce::String selected { "high" };
    int hovered { -1 };
};

// Card over the dimmed window explaining the speed modes. Got it, Esc or a click outside closes it.
class SerumFinderAudioProcessorEditor::SpeedInfoOverlay : public a11y::ModalOverlay
{
public:
    explicit SpeedInfoOverlay(SerumFinderAudioProcessorEditor& ownerRef)
        : ModalOverlay("Indexing speed information"), owner(ownerRef)
    {
        setDescription(speedExplanation());
        okBtn.getProperties().set(sf::kRole, sf::kPrimary);
        okBtn.onClick = [this] { requestClose(); };
        okBtn.setWantsKeyboardFocus(true);
        addAndMakeVisible(okBtn);
    }

    void open() { ModalOverlay::open(okBtn); }

    void resized() override
    {
        auto card = cardBounds();
        okBtn.setBounds(card.reduced(kPad).removeFromBottom(kButtonH).removeFromRight(110));
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colours::black.withAlpha(gPal.dark ? 0.55f : 0.35f));
        auto card = cardBounds();
        g.setColour(gPal.surface);
        g.fillRoundedRectangle(card.toFloat(), 12.0f);
        g.setColour(gPal.border);
        g.drawRoundedRectangle(card.toFloat().reduced(0.5f), 12.0f, 1.0f);

        auto r = card.reduced(kPad);
        g.setColour(gPal.text);
        g.setFont(juce::Font(juce::FontOptions(17.0f, juce::Font::bold)));
        g.drawText("Indexing speed", r.removeFromTop(kTitleH), juce::Justification::centredLeft);
        r.removeFromTop(kGap);
        layoutBody(r.getWidth()).draw(g, r.removeFromTop(bodyHeight(r.getWidth())).toFloat());
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!cardBounds().contains(e.getPosition()))
            requestClose();
    }

private:
    void requestClose() override { owner.showSpeedInfo(false); }

    static constexpr int kPad = 22, kTitleH = 26, kGap = 12, kButtonH = 32;

    juce::TextLayout layoutBody(int width) const
    {
        juce::AttributedString text;
        text.append(speedExplanation(), juce::Font(juce::FontOptions(13.5f)), gPal.text);
        text.setLineSpacing(2.0f);
        juce::TextLayout layout;
        layout.createLayout(text, (float) juce::jmax(100, width));
        return layout;
    }

    int bodyHeight(int width) const { return (int) std::ceil(layoutBody(width).getHeight()); }

    juce::Rectangle<int> cardBounds() const
    {
        const int w = juce::jmin(600, getWidth() - 40);
        const int h = kPad + kTitleH + kGap + bodyHeight(w - 2 * kPad) + 18 + kButtonH + kPad;
        return getLocalBounds().withSizeKeepingCentre(w, juce::jmin(h, getHeight() - 24));
    }

    SerumFinderAudioProcessorEditor& owner;
    juce::TextButton okBtn { "Got it" };
};

SerumFinderAudioProcessorEditor::SerumFinderAudioProcessorEditor(SerumFinderAudioProcessor& p)
    : AudioProcessorEditor(&p), audioProcessor(p), uiState(p.getUiState())
{
    if (sf::standaloneSettingsA11yHook != nullptr)
        sf::standaloneSettingsA11yHook();

    queryFormatManager.registerBasicFormats();
    static bool themePreferenceLoaded = false;
    if (!themePreferenceLoaded)
    {
        themePreferenceLoaded = true;
        gPal = sf::loadDarkPreference() ? sf::makeDarkPalette() : sf::makeLightPalette();
    }
    liveEditors().add(this);
    lookAndFeel.setDark(gPal.dark);
    setLookAndFeel(&lookAndFeel);
    themeToggle.onClick = [this] { setDarkTheme(!gPal.dark); };
    addAndMakeVisible(themeToggle);
    brandButton = std::make_unique<BrandButton>();
    brandButton->onClick = [this] { showAbout(true); };
    addAndMakeVisible(*brandButton);
    infoButton.onClick = [this] { showAbout(true); };
    addAndMakeVisible(infoButton);

    // Header

    statusLabel.setText(uiState->statusText, juce::dontSendNotification);
    statusLabel.setColour(juce::Label::textColourId, colourForTone(uiState->statusTone));
    statusLabel.setJustificationType(juce::Justification::centredLeft);
    statusLabel.setMinimumHorizontalScale(1.0f);  // truncate with "..." rather than squash
    addAndMakeVisible(statusLabel);
    statusClickListener.onClick = [this] {
        if (!backendFailed)
            return;
        auto log = BackendClient::getLogFile();
        if (log.existsAsFile())
            log.revealToUser();
        else
            BackendClient::getRuntimeDir().revealToUser();
    };
    statusLabel.addMouseListener(&statusClickListener, false);

    restartBackendBtn.getProperties().set(sf::kRole, sf::kDanger);
    restartBackendBtn.setTooltip("Force-restart the Serum Finder backend");
    restartBackendBtn.onClick = [this] { restartBackendAsync(); };
    addChildComponent(restartBackendBtn);

    searchTabBtn.setRadioGroupId(1, juce::dontSendNotification);
    settingsTabBtn.setRadioGroupId(1, juce::dontSendNotification);
    searchTabBtn.onClick = [this] { switchTab(ActiveTab::Search); };
    settingsTabBtn.onClick = [this] { switchTab(ActiveTab::Settings); };
    addAndMakeVisible(searchTabBtn);
    addAndMakeVisible(settingsTabBtn);

    // Search Controls
    browseAudioBtn.onClick = [this] {
        fileChooser = std::make_unique<juce::FileChooser>(
            "Select a Sample or a Serum Preset",
            juce::File::getSpecialLocation(juce::File::userDocumentsDirectory),
            "*.wav;*.mp3;*.flac;*.aif;*.aiff;*.ogg;*.fxp;*.SerumPreset");
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
        juce::Component::SafePointer<juce::Component> opener(&browseAudioBtn);
        fileChooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                 [safeThis, opener](const juce::FileChooser& fc) {
                                     a11y::restoreFocusAfterDismissal(opener);
                                     auto f = fc.getResult();
                                     if (safeThis == nullptr || !f.existsAsFile())
                                         return;
                                     if (isSupportedPresetFile(f))
                                         safeThis->loadPresetFile(f);
                                     else
                                         safeThis->loadSampleFile(f, true);
                                 });
    };
    addAndMakeVisible(browseAudioBtn);

    inputPlayPauseBtn.onClick = [this] {
        if (uiState->loadedSampleFile.existsAsFile())
        {
            const double startSec = uiState->loadedSampleDurationSec > 0.0 ? uiState->selectionStartSec : 0.0;
            const double endSec = uiState->loadedSampleDurationSec > 0.0 ? uiState->selectionEndSec : -1.0;
            juce::String label = uiState->loadedSampleFile.getFileName();
            if (endSec > startSec && uiState->loadedSampleDurationSec > 0.0)
                label += " [" + formatTimeRange(startSec, endSec, uiState->loadedSampleDurationSec) + "]";
            togglePlayFile(uiState->loadedSampleFile, label, startSec, endSec);
        }
    };
    inputPlayPauseBtn.setEnabled(false);
    addChildComponent(inputPlayPauseBtn);

    waveformSelector = std::make_unique<WaveformSelectorComponent>(*this);
    addChildComponent(*waveformSelector);

    longAudioHintLabel.setText(
        "Tip: Audio is over 1 min - stretch the plugin window wider to select your fragment more easily.",
        juce::dontSendNotification);
    longAudioHintLabel.setFont(juce::Font(juce::FontOptions(11.5f)));
    longAudioHintLabel.setJustificationType(juce::Justification::centredLeft);
    longAudioHintLabel.setMinimumHorizontalScale(0.75f);
    addChildComponent(longAudioHintLabel);

    clearInputBtn.onClick = [this] { clearLoadedSample(); };
    clearInputBtn.setEnabled(false);
    addAndMakeVisible(clearInputBtn);

    if (SerumFinderAudioProcessor::isCapturePlugin)
    {
        recordBtn.setButtonText("Record");
        recordBtn.setTooltip("Record what plays through this track or bus, then press Stop to search with it.");
        recordBtn.onClick = [this] {
            if (liveRecording)
                finishCaptureRecording(true);
            else
                startCaptureRecording();
        };
    }
    else
    {
        recordBtn.setTooltip("Record what your computer is playing (any app, browser, DAW), then press Stop to search "
                             "with it. The arrow on the right picks the output device.");
        recordBtn.onClick = [this] {
            if (recorder != nullptr && recorder->isRecording())
                finishSystemRecording(true);
            else
                startSystemRecordingFromSavedSource();  // starts at once; the arrow picks the device
        };
        recordSourceBtn.setTooltip("Choose what to record: the system output (recommended) or a specific output "
                                   "device. Remembered for next time.");
        recordSourceBtn.onClick = [this] { showRecordSourceMenu(); };
    }
    addChildComponent(recordBtn);  // shown by switchTab() only where hasRecordButton()
    pauseRecordBtn.setTooltip("Pause the recording; Resume continues it in the same take.");
    pauseRecordBtn.onClick = [this] { toggleRecordingPause(); };
    addChildComponent(pauseRecordBtn);  // shown only while recording
    addChildComponent(recordSourceBtn);  // desktop app only, shown by switchTab()

    if (audioProcessor.wrapperType == juce::AudioProcessor::wrapperType_Standalone)
        if (auto* dm = sf::standaloneDeviceManager())
        {
            playbackFollower = std::make_unique<sf::PlaybackDeviceFollower>(*dm);
            juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safePlayback(this);
            playbackFollower->onDeviceChanged = [safePlayback] {
                if (safePlayback != nullptr)
                    safePlayback->updatePlaybackDeviceButton();
            };
            playbackDeviceBtn.setTooltip("Where previews play. System default follows Windows / macOS when you "
                                         "switch headphones or speakers; or pick a device. Remembered for next time.");
            playbackDeviceBtn.onClick = [this] { showPlaybackDeviceMenu(); };
            addChildComponent(playbackDeviceBtn);  // shown by switchTab()
            updatePlaybackDeviceButton();
        }

    volumeLabel.setColour(juce::Label::textColourId, kTextMuted);
    addAndMakeVisible(volumeLabel);

    volumeSlider.setRange(0.0, 100.0, 1.0);
    volumeSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    volumeSlider.setTextBoxStyle(juce::Slider::TextBoxRight, true, 44, 22);
    volumeSlider.setTextValueSuffix("%");
    const float initialPct = std::pow(juce::jlimit(0.0f, 1.0f, audioProcessor.getPreviewGain()), 1.0f / 1.5f) * 100.0f;
    volumeSlider.setValue(juce::roundToInt(initialPct), juce::dontSendNotification);
    volumeSlider.onValueChange = [this] {
        const float pct = static_cast<float>(volumeSlider.getValue());
        const float gain = std::pow(juce::jlimit(0.0f, 1.0f, pct / 100.0f), 1.5f);
        audioProcessor.setPreviewGain(gain);
    };
    addAndMakeVisible(volumeSlider);

    synthFilterBox.addItem("All Synths", 1);
    synthFilterBox.addItem("Serum 1", 2);
    synthFilterBox.addItem("Serum 2", 3);
    synthFilterBox.setSelectedId(juce::jlimit(1, 3, uiState->synthFilterId), juce::dontSendNotification);
    synthFilterBox.onChange = [this] { uiState->synthFilterId = synthFilterBox.getSelectedId(); };
    addAndMakeVisible(synthFilterBox);

    excludeDrumsToggle.setTooltip("Leave kicks, snares, hats and other percussion out of the results. "
                                  "Turn it off to look for a drum sound.");
    excludeDrumsToggle.setToggleState(uiState->excludeDrums, juce::dontSendNotification);
    excludeDrumsToggle.onClick = [this] {
        uiState->excludeDrums = excludeDrumsToggle.getToggleState();
        sf::saveHideDrumsPreference(uiState->excludeDrums);
        if (!uiState->loadedSampleFile.existsAsFile() || !uiState->loadedSampleValid)
            return;
        if (uiState->isSearching)
            scheduleSelectionSearch();  // runs after the current one, which still has the old choice
        else
            runSearchForFile(uiState->loadedSampleFile);
    };
    addAndMakeVisible(excludeDrumsToggle);

    excludeArpsToggle.setToggleState(uiState->excludeArps, juce::dontSendNotification);
    excludeArpsToggle.onClick = [this] {
        uiState->excludeArps = excludeArpsToggle.getToggleState();
        if (uiState->loadedSampleFile.existsAsFile() && uiState->loadedSampleValid && !uiState->isSearching)
            runSearchForFile(uiState->loadedSampleFile);
    };
    addAndMakeVisible(excludeArpsToggle);

    topKLabel.setColour(juce::Label::textColourId, kTextMuted);
    addAndMakeVisible(topKLabel);

    topKSlider.setRange(1, 20, 1);
    topKSlider.setValue(juce::jlimit(1, 20, uiState->topK), juce::dontSendNotification);
    topKSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    topKSlider.setTextBoxStyle(juce::Slider::TextBoxRight, true, 36, 22);
    topKSlider.onValueChange = [this] { uiState->topK = juce::roundToInt(topKSlider.getValue()); };
    addAndMakeVisible(topKSlider);

    searchNowBtn.getProperties().set(sf::kRole, sf::kPrimary);
    searchNowBtn.setEnabled(false);
    searchNowBtn.onClick = [this] {
        if (uiState->loadedSampleFile.existsAsFile() && uiState->loadedSampleValid)
            runSearchForFile(uiState->loadedSampleFile);
    };
    addAndMakeVisible(searchNowBtn);

    historyBtn.setTooltip("Your last " + juce::String(sf::history::kMaxEntries)
                          + " searches (samples, recordings, presets). Click one to search with it again.");
    historyBtn.onClick = [this] { showHistory(historyPanel == nullptr); };
    addAndMakeVisible(historyBtn);

    queryInfoLabel.setText(uiState->queryInfoText, juce::dontSendNotification);
    queryInfoLabel.setColour(juce::Label::textColourId, colourForTone(uiState->queryInfoTone));
    addAndMakeVisible(queryInfoLabel);

    resultsListBox.nameOf = [this](int i) { return uiState->matches.getReference(i).presetName; };
    resultsListBox.setModel(this);
    resultsListBox.setRowHeight(48);
    addAndMakeVisible(resultsListBox);

    // Settings & Indexer Controls
    for (auto* lbl : { &s1PluginLbl, &s2PluginLbl, &libsHeaderLbl })
    {
        lbl->setColour(juce::Label::textColourId, kTextMain);
        addChildComponent(*lbl);
    }
    for (auto* ed : { &s1PluginEdit, &s2PluginEdit })
    {
        ed->onEscapeKey = [this] {
            if (settingsTabBtn.isShowing())
                settingsTabBtn.grabKeyboardFocus();
            else
                searchTabBtn.grabKeyboardFocus();
        };
        addChildComponent(*ed);
    }

#if JUCE_MAC
    s1PluginBrowse.onClick = [this] { browseForPath(s1PluginBrowse, s1PluginEdit, "Select Serum 1 Plugin", "*.vst;*.vst3", false); };
    s2PluginBrowse.onClick = [this] { browseForPath(s2PluginBrowse, s2PluginEdit, "Select Serum2.vst3 Bundle", "*.vst3", false); };
#else
    s1PluginBrowse.onClick = [this] { browseForPath(s1PluginBrowse, s1PluginEdit, "Select Serum 1 Plugin", "*.dll;*.vst3", false); };
    s2PluginBrowse.onClick = [this] { browseForPath(s2PluginBrowse, s2PluginEdit, "Select Serum2.vst3 Bundle", "*", true); };
#endif
    addChildComponent(s1PluginBrowse);
    addChildComponent(s2PluginBrowse);

    addLibBtn.onClick = [this] { addExistingFolderInteractive(); };
    createLibBtn.onClick = [this] { createNewFolderInteractive(); };
    detectPathsBtn.onClick = [this] { autoDetectPathsAsync(); };
    saveConfigBtn.onClick = [this] { saveConfigAsync(); };
    startIndexBtn.onClick = [this] {
        if (!isIndexing)
        {
            startIndexingAsync();
            return;
        }
        // Pause = stop after the presets already rendering; Resume continues from there
        pauseRequested = true;
        updateIndexButtons();
        stopIndexingAsync();
    };

    for (auto* btn : { &addLibBtn, &createLibBtn, &detectPathsBtn, &saveConfigBtn, &startIndexBtn })
        addChildComponent(*btn);
    retryFailedToggle.setTooltip("Re-render presets that failed during previous indexing runs.");
    addChildComponent(retryFailedToggle);

    speedTitleLbl.setTooltip("Affects whether you can use your PC while indexing runs");
    speedTitleLbl.setBorderSize(juce::BorderSize<int>(0));
    addChildComponent(speedTitleLbl);
    speedInfoBtn = std::make_unique<SpeedInfoButton>();
    speedInfoBtn->setTooltip("What the speeds mean and how the number of workers is calculated");
    speedInfoBtn->onClick = [this] { showSpeedInfo(true); };
    addChildComponent(*speedInfoBtn);
    speedSelector = std::make_unique<SpeedSelector>();
    speedSelector->onChange = [this](const juce::String& id) { setIndexSpeedAsync(id); };
    addChildComponent(*speedSelector);
    speedCaptionLbl.setFont(juce::Font(juce::FontOptions(13.0f)));
    speedCaptionLbl.setJustificationType(juce::Justification::centredLeft);
    speedCaptionLbl.setBorderSize(juce::BorderSize<int>(0));
    addChildComponent(speedCaptionLbl);

    librariesModel = std::make_unique<LibrariesListModel>(*this);
    librariesListBox.nameOf = [this](int i) { return libraries.getReference(i).name; };
    librariesListBox.setModel(librariesModel.get());
    librariesListBox.setRowHeight(32);
    addChildComponent(librariesListBox);

    addChildComponent(indexProgressBar);
    indexStatsLabel.setColour(juce::Label::textColourId, kTextMuted);
    indexStatsLabel.setText("Index idle.", juce::dontSendNotification);
    indexStatsLabel.setBorderSize(juce::BorderSize<int>(0));
    addChildComponent(indexStatsLabel);

    indexLogBox.setMultiLine(true);
    // a11y-ignore: CTL-05 JUCE 8 hides read-only carets; IndexLog handles logical caret navigation.
    indexLogBox.setReadOnly(true);
    indexLogBox.setTabKeyUsedAsCharacter(false);
    indexLogBox.setScrollbarsShown(true);
    addChildComponent(indexLogBox);

    for (auto* b : { &browseAudioBtn, &clearInputBtn, static_cast<juce::TextButton*>(&recordBtn), static_cast<juce::TextButton*>(&pauseRecordBtn), static_cast<juce::TextButton*>(&recordSourceBtn), &playbackDeviceBtn, &addLibBtn, &createLibBtn, &detectPathsBtn, &saveConfigBtn })
        b->getProperties().set(sf::kRole, sf::kGhost);
    updateIndexButtons();
    applyThemeColours(gPal);
    sendLookAndFeelChange();  // slider text boxes were created before they had a parent with our look
    updateSpeedUi();

    populateLocalDefaults();
    if (uiState->loadedSampleFile.existsAsFile()
        && uiState->loadedWaveformPeaks.empty()
        && uiState->loadedSampleError.isEmpty())
    {
        analyzeLoadedSampleFile(uiState->loadedSampleFile, false);
    }
    configureKeyboardFocus();
    syncSearchControlsFromState();
    switchTab(uiState->activeTab == 1 ? ActiveTab::Settings : ActiveTab::Search);
    updateBackendHealthAsync();
    loadConfigAsync();
    startTimerHz(30);
    // Capture plugin: a recording keeps running while the editor is closed; show it again.
    if (SerumFinderAudioProcessor::isCapturePlugin && audioProcessor.isCaptureRecording())
    {
        setRecordButtonRecording(true);
        beginLiveRecordingView("this track", SerumFinderAudioProcessor::kCapturePeaksPerSecond,
                               SerumFinderAudioProcessor::kCaptureMaxSeconds);
        pauseRecordBtn.setPaused(audioProcessor.isCapturePaused());
        updateRecordingUi();
    }

    setSize(juce::jlimit(680, 2200, uiState->editorWidth), juce::jlimit(480, 1200, uiState->editorHeight));
    setResizable(true, true);
    setResizeLimits(680, 480, 2200, 1200);
}

juce::Component* SerumFinderAudioProcessorEditor::initialFocusTarget()
{
    auto& target = uiState->activeTab == 0 ? static_cast<juce::Component&>(browseAudioBtn)
                                          : static_cast<juce::Component&>(s1PluginEdit);
    return target.isShowing() && target.isEnabled() && !target.isCurrentlyBlockedByAnotherModalComponent()
        ? &target : nullptr;
}

#if JUCE_WINDOWS
namespace sf
{
juce::Component* standaloneInitialFocusTarget(juce::AudioProcessorEditor* editor)
{
    if (auto* serumEditor = dynamic_cast<SerumFinderAudioProcessorEditor*>(editor))
        return serumEditor->initialFocusTarget();
    return nullptr;
}
} // namespace sf
#endif

void SerumFinderAudioProcessorEditor::configureKeyboardFocus()
{
    setFocusContainerType(audioProcessor.wrapperType == juce::AudioProcessor::wrapperType_Standalone
                              ? FocusContainerType::focusContainer
                              : FocusContainerType::keyboardFocusContainer);
    if (brandButton != nullptr)
    {
        // The logo duplicates infoButton (both open About); keep it mouse-only to avoid a duplicate Tab stop.
        brandButton->setWantsKeyboardFocus(false);
        brandButton->setAccessible(false);
    }
    int order = 0;
    for (auto* control : std::initializer_list<juce::Component*> {
             &statusLabel, &restartBackendBtn, &searchTabBtn, &settingsTabBtn, &infoButton, &themeToggle,
             &recordBtn, &recordSourceBtn, &pauseRecordBtn, &inputPlayPauseBtn, waveformSelector.get(),
             &browseAudioBtn, &clearInputBtn, &playbackDeviceBtn, &volumeSlider, &synthFilterBox,
             &excludeDrumsToggle, &excludeArpsToggle, &topKSlider, &searchNowBtn, &historyBtn, &resultsListBox,
             &s1PluginEdit, &s1PluginBrowse, &s2PluginEdit, &s2PluginBrowse, &addLibBtn, &createLibBtn,
             &detectPathsBtn, &saveConfigBtn, &librariesListBox, speedSelector.get(), speedInfoBtn.get(),
             &startIndexBtn, &retryFailedToggle, &indexLogBox })
    {
        control->setWantsKeyboardFocus(true);
        control->setExplicitFocusOrder(++order);
    }
    themeToggle.setTitle("Toggle light or dark theme");
    infoButton.setTitle("About Serum Finder");
    browseAudioBtn.setTitle("Browse for a sample or Serum preset");
    clearInputBtn.setTitle("Clear the loaded sample");
    recordSourceBtn.setTitle("Choose recording source");
    volumeSlider.setTitle("Preview volume");
    synthFilterBox.setTitle("Filter by synth");
    topKSlider.setTitle("Maximum number of matches");
    searchNowBtn.setTitle("Search using the loaded sample");
    historyBtn.setTitle("Search history");
    resultsListBox.setTitle("Preset search results");
    s1PluginEdit.setTitle("Serum 1 plugin path");
    s2PluginEdit.setTitle("Serum 2 plugin path");
    s1PluginBrowse.setTitle("Browse for the Serum 1 plugin");
    s2PluginBrowse.setTitle("Browse for the Serum 2 plugin");
    librariesListBox.setTitle("Preset folders");
    indexLogBox.setTitle("Indexing log");
    indexLogBox.setDescription("Read-only log. Use the arrow keys to read or select text.");
}

bool SerumFinderAudioProcessorEditor::keyPressed(const juce::KeyPress& key)
{
    const auto mods = key.getModifiers();
    if (a11y::isSystemOrScreenReaderKey(mods, key.getKeyCode()))
        return false;
    auto* focused = getCurrentlyFocusedComponent();
    const bool ctrlTab = key.isKeyCode(juce::KeyPress::tabKey) && mods.isCtrlDown() && !mods.isAltDown();
    const bool tabArrow = (focused == &searchTabBtn || focused == &settingsTabBtn)
        && (a11y::is(key, juce::KeyPress::leftKey) || a11y::is(key, juce::KeyPress::rightKey));
    if (ctrlTab || tabArrow)
    {
        const bool search = ctrlTab ? uiState->activeTab != 0 : focused == &settingsTabBtn;
        auto& target = search ? searchTabBtn : settingsTabBtn;
        target.grabKeyboardFocus();
        switchTab(search ? ActiveTab::Search : ActiveTab::Settings);
        return true;
    }
    if (focused == &statusLabel && backendFailed
        && (a11y::is(key, juce::KeyPress::returnKey) || a11y::is(key, juce::KeyPress::spaceKey)))
    {
        statusClickListener.onClick();
        return true;
    }
    if (a11y::is(key, juce::KeyPress::spaceKey))
        if (auto* button = dynamic_cast<juce::Button*>(focused); button != nullptr && isParentOf(button) && button->isEnabled())
        {
            button->triggerClick();
            return true;
        }
    if (a11y::is(key, juce::KeyPress::escapeKey))
    {
        for (auto* overlay : std::initializer_list<a11y::ModalOverlay*> {
                 aboutOverlay.get(), fullVersionOverlay.get(), speedInfoOverlay.get(), historyPanel.get() })
            if (overlay != nullptr && overlay->isShowing())
                return overlay->keyPressed(key);

        // Leave a focused TextEditor before letting Escape close the host window (RT-04).
        if (dynamic_cast<juce::TextEditor*>(focused) != nullptr && isParentOf(focused))
        {
            if (settingsTabBtn.isShowing())
                settingsTabBtn.grabKeyboardFocus();
            else
                searchTabBtn.grabKeyboardFocus();
            return true;
        }

        return false;
    }

    const auto code = key.getKeyCode();
    if (a11y::isPlain(key) && (focused == &volumeSlider || focused == &topKSlider)
        && (code == juce::KeyPress::homeKey || code == juce::KeyPress::endKey
            || code == juce::KeyPress::pageUpKey || code == juce::KeyPress::pageDownKey
            || code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey))
    {
        const bool isVolume = focused == &volumeSlider;
        auto& slider = isVolume ? volumeSlider : topKSlider;
        const double pageStep = isVolume ? 10.0 : 5.0;
        double value = slider.getValue();
        if (code == juce::KeyPress::homeKey || code == juce::KeyPress::endKey)
            value = code == juce::KeyPress::homeKey ? slider.getMinimum() : slider.getMaximum();
        else if (code == juce::KeyPress::pageUpKey || code == juce::KeyPress::pageDownKey)
            value += code == juce::KeyPress::pageUpKey ? pageStep : -pageStep;
        else
            value = isVolume ? 86.0 : 7.0;  // 86% is the rounded UI value for previewGain = 0.80.

        slider.setValue(juce::jlimit(slider.getMinimum(), slider.getMaximum(), value), juce::sendNotificationSync);
        return true;
    }

    if (a11y::isPlain(key) && dynamic_cast<juce::Button*>(focused) != nullptr && isParentOf(focused)
        && (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey
            || code == juce::KeyPress::upKey || code == juce::KeyPress::downKey))
        return true;

    if (a11y::is(key, juce::KeyPress::tabKey, false, false, mods.isShiftDown())
        || (a11y::is(key, juce::KeyPress::spaceKey) && dynamic_cast<juce::TextEditor*>(focused) == nullptr))
        return false;
    return audioProcessor.wrapperType != juce::AudioProcessor::wrapperType_Standalone;
}

bool SerumFinderAudioProcessorEditor::IndexLog::keyPressed(const juce::KeyPress& key)
{
    if (a11y::is(key, juce::KeyPress::escapeKey))
        if (auto* editor = findParentComponentOfClass<SerumFinderAudioProcessorEditor>();
            editor != nullptr && editor->keyPressed(key))
            return true;

    const auto code = key.getKeyCode();
    if (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey
        || code == juce::KeyPress::upKey || code == juce::KeyPress::downKey
        || code == juce::KeyPress::homeKey || code == juce::KeyPress::endKey
        || code == juce::KeyPress::pageUpKey || code == juce::KeyPress::pageDownKey)
        return juce::TextEditorKeyMapper<juce::TextEditor>::invokeKeyFunction(*this, key);
    return juce::TextEditor::keyPressed(key);
}

SerumFinderAudioProcessorEditor::~SerumFinderAudioProcessorEditor()
{
    alive->store(false, std::memory_order_release);
    stopTimer();
    audioProcessor.stopPreview();
    uiState->currentlyPlayingPath.clear();
    if (activeAlert != nullptr)
    {
        if (auto* box = activeAlert->getComboBoxComponent("synthType"))
        {
            box->hidePopup();
            box->removeKeyListener(&folderKeys);
            box->setLookAndFeel(nullptr);
        }
        activeAlert->exitModalState(0);
        activeAlert->setVisible(false);
    }
    playbackFollower.reset();
    historyPanel.reset();
    speedInfoOverlay.reset();
    liveEditors().removeAllInstancesOf(this);
    resultsListBox.setModel(nullptr);
    librariesListBox.setModel(nullptr);
    statusLabel.removeMouseListener(&statusClickListener);
    juce::PopupMenu::dismissAllActiveMenus();
    setLookAndFeel(nullptr);
}

void SerumFinderAudioProcessorEditor::showAbout(bool shouldShow)
{
    if (!shouldShow)
    {
        // Deferred: this is usually called from inside the overlay's own click handler.
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
        juce::Component::SafePointer<sf::AboutOverlay> safeOverlay(aboutOverlay.get());
        juce::MessageManager::callAsync([safeThis, safeOverlay] {
            if (safeThis != nullptr && safeOverlay != nullptr)
            {
                safeOverlay->restoreFocus(safeThis->infoButton);
                safeThis->aboutOverlay.reset();
            }
        });
        return;
    }
    showHistory(false);
    if (aboutOverlay == nullptr)
    {
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
        aboutOverlay = std::make_unique<sf::AboutOverlay>([] { return gPal; }, [safeThis] {
            if (safeThis != nullptr)
                safeThis->showAbout(false);
        });
        addAndMakeVisible(*aboutOverlay);
    }
    aboutOverlay->setBounds(getLocalBounds());
    aboutOverlay->open();
}

void SerumFinderAudioProcessorEditor::updateFullVersionNotice()
{
    if (!isShowing())
    {
        quietSeconds = 0;
        return;
    }
    auto& schedule = sf::FullVersionSchedule::shared();
    schedule.windowOpenTick(juce::Time::getMillisecondCounter());

    const bool busy = fullVersionOverlay != nullptr || aboutOverlay != nullptr || speedInfoOverlay != nullptr
                      || historyPanel != nullptr || uiState->activeTab != 0 || isIndexing || uiState->isSearching
                      || uiState->isRenderingPreset || selectionSearchDueMs != 0 || liveRecording || isDragOver
                      || isDraggingOut || audioProcessor.isPreviewPlaying()
                      || juce::ModifierKeys::currentModifiers.isAnyMouseButtonDown()
                      || juce::Component::getNumCurrentlyModalComponents() > 0;
    quietSeconds = busy ? 0 : quietSeconds + 1;
    if (quietSeconds < 5 || !hasKeyboardFocus(true))
        return;
    const auto now = juce::Time::currentTimeMillis();
    if (schedule.isDue(now) && schedule.markShown(now))
        showFullVersionNotice(true);
}

void SerumFinderAudioProcessorEditor::showFullVersionNotice(bool shouldShow)
{
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    if (!shouldShow)
    {
        // Deferred: called from inside the overlay's own click handler.
        juce::Component::SafePointer<sf::FullVersionOverlay> safeOverlay(fullVersionOverlay.get());
        juce::MessageManager::callAsync([safeThis, safeOverlay] {
            if (safeThis != nullptr && safeOverlay != nullptr)
            {
                safeOverlay->restoreFocus(safeThis->browseAudioBtn);
                safeThis->fullVersionOverlay.reset();
            }
        });
        return;
    }
    fullVersionOverlay = std::make_unique<sf::FullVersionOverlay>(
        [] { return gPal; }, sf::FullVersionSchedule::shared().useRussian(),
        [](bool russian) { sf::FullVersionSchedule::shared().saveLanguage(russian); },
        [safeThis] {
            if (safeThis != nullptr)
                safeThis->showFullVersionNotice(false);
        });
    addAndMakeVisible(*fullVersionOverlay);
    fullVersionOverlay->setBounds(getLocalBounds());
    fullVersionOverlay->open();
}

void SerumFinderAudioProcessorEditor::setDarkTheme(bool dark)
{
    const sf::Palette oldPal = gPal;
    gPal = dark ? sf::makeDarkPalette() : sf::makeLightPalette();
    sf::saveDarkPreference(dark);
    // gPal is shared, so every open Serum Finder window must switch together
    for (auto* ed : liveEditors())
        ed->refreshTheme(oldPal);
}

void SerumFinderAudioProcessorEditor::refreshTheme(const sf::Palette& oldPal)
{
    lookAndFeel.setDark(gPal.dark);
    applyThemeColours(oldPal);
    sendLookAndFeelChange();
    resultsListBox.updateContent();
    librariesListBox.updateContent();
    repaintAll(*this);
}

void SerumFinderAudioProcessorEditor::repaintAll(juce::Component& c)
{
    c.repaint();
    for (auto* child : c.getChildren())
        repaintAll(*child);
}

void SerumFinderAudioProcessorEditor::applyThemeColours(const sf::Palette& oldPal)
{
    // Keep the meaning of status colours (online / error / warning) across a theme switch
    for (auto* l : { &statusLabel, &volumeLabel, &topKLabel, &queryInfoLabel, &indexStatsLabel })
    {
        const auto cur = l->findColour(juce::Label::textColourId);
        juce::Colour next = kTextMuted;
        if (cur == oldPal.success)      next = gPal.success;
        else if (cur == oldPal.danger)  next = gPal.danger;
        else if (cur == oldPal.warning) next = gPal.warning;
        l->setColour(juce::Label::textColourId, next);
    }
    for (auto* l : { &s1PluginLbl, &s2PluginLbl, &libsHeaderLbl })
        l->setColour(juce::Label::textColourId, kTextMain);
    longAudioHintLabel.setColour(juce::Label::textColourId, gPal.accent);
    updateSpeedUi();
}

bool SerumFinderAudioProcessorEditor::shouldShowLongAudioHint() const
{
    return uiState != nullptr
           && uiState->activeTab == 0
           && uiState->loadedSampleFile.existsAsFile()
           && uiState->loadedSampleValid
           && uiState->loadedSampleDurationSec > kLongAudioHintThresholdSec;
}

int SerumFinderAudioProcessorEditor::getDropZoneHeight() const
{
    return shouldShowLongAudioHint() ? 162 : 142;
}

juce::Rectangle<int> SerumFinderAudioProcessorEditor::getDropZoneTitleBounds() const
{
    return juce::Rectangle<int>(26, 64, juce::jmax(0, getWidth() - 52), 26);
}

void SerumFinderAudioProcessorEditor::onSelectionChanged(bool isFinal)
{
    if (uiState == nullptr)
        return;

    if (isFinal && waveformSelector != nullptr)
        waveformSelector->updateAccessibleTitle();

    if (isFinal && uiState->loadedSampleDurationSec > 0.0 && uiState->loadedSampleValid)
    {
        // The backend analyzes only the selected fragment, so a moved fragment needs a new search.
        setQueryInfo("Selected "
                         + formatTimeRange(uiState->selectionStartSec, uiState->selectionEndSec, uiState->loadedSampleDurationSec)
                         + " - searching this fragment...",
                     SerumFinderAudioProcessor::UiState::InfoTone::Muted);
        scheduleSelectionSearch();
    }
    else if (!isFinal)
    {
        selectionSearchDueMs = 0;  // still dragging: wait for the mouse to be released
    }
    repaint(getDropZoneTitleBounds());
}

void SerumFinderAudioProcessorEditor::scheduleSelectionSearch()
{
    // Short pause so a few quick clicks on the waveform end in one search, not one per click.
    // A search that is still running finishes first; timerCallback starts this one after it.
    selectionSearchDueMs = juce::jmax<juce::uint32>(1, juce::Time::getMillisecondCounter() + 300);
}

void SerumFinderAudioProcessorEditor::paint(juce::Graphics& g)
{
    g.fillAll(kBgDark);

    // Indexer card (Libraries & Indexer tab)
    if (!indexPanelBounds.isEmpty())
    {
        const auto card = indexPanelBounds.toFloat();
        g.setColour(kPanelBg);
        g.fillRoundedRectangle(card, 10.0f);
        g.setColour(gPal.border);
        g.drawRoundedRectangle(card.reduced(0.5f), 10.0f, 1.0f);
    }

    // Header bar
    g.setColour(kPanelBg);
    g.fillRect(0, 0, getWidth(), 48);
    g.setColour(gPal.border);
    g.fillRect(0, 48, getWidth(), 1);

    if (backendFailed && statusArrowArea.getWidth() >= 12)
    {
        // "Error (reason) ---->" pointing at the Restart button
        const auto a = statusArrowArea.toFloat();
        const float y = a.getCentreY();
        const float x0 = a.getX() + 2.0f;
        const float x1 = a.getRight() - 3.0f;
        g.setColour(gPal.danger);
        g.drawLine(x0, y, x1 - 1.0f, y, 1.6f);
        juce::Path head;
        head.startNewSubPath(x1 - 5.0f, y - 4.5f);
        head.lineTo(x1, y);
        head.lineTo(x1 - 5.0f, y + 4.5f);
        g.strokePath(head, juce::PathStrokeType(1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }

    if (uiState != nullptr && uiState->activeTab == 0)
    {
        auto dropZone = juce::Rectangle<float>(14.0f, 58.0f, static_cast<float>(getWidth() - 28),
                                               static_cast<float>(getDropZoneHeight()));
        g.setColour(isDragOver ? kRowSelected : kPanelBg);
        g.fillRoundedRectangle(dropZone, 8.0f);

        const auto& sampleFile = uiState->loadedSampleFile;
        const bool sampleValid = uiState->loadedSampleValid;
        const double sampleDur = uiState->loadedSampleDurationSec;
        const auto& sampleErr = uiState->loadedSampleError;

        juce::Colour borderCol = gPal.border;
        if (isDragOver)
            borderCol = kAccent;
        else if (sampleFile.existsAsFile())
            borderCol = sampleValid ? kAccentGreen : gPal.warning;

        g.setColour(borderCol);
        g.drawRoundedRectangle(dropZone, 8.0f, (isDragOver || sampleFile.existsAsFile()) ? 1.8f : 1.0f);

        auto topInfo = dropZone.reduced(14.0f, 8.0f);
        if (liveRecording)
        {
            auto titleRect = topInfo.removeFromTop(22.0f).toNearestInt();
            titleRect.setLeft(juce::jmax(titleRect.getX(), recordControlsRight() + 10));
            paintLiveRecording(g, titleRect);
        }
        else if (sampleFile.existsAsFile())
        {
            auto titleRect = topInfo.removeFromTop(22.0f).toNearestInt();
            if (hasRecordButton())  // Record (+ source arrow) sits in this corner
                titleRect.setLeft(juce::jmax(titleRect.getX(), recordControlsRight() + 10));
            g.setColour(sampleValid ? kAccentGreen : gPal.warning);
            g.setFont(juce::Font(juce::FontOptions(13.5f, juce::Font::bold)));
            juce::String durText = sampleDur > 0.0
                                       ? (" (" + formatTimeSec(sampleDur, sampleDur >= 60.0) + ")")
                                       : "";
            double dStart = 0.0;
            double dEnd = 0.0;
            bool dHasSpan = false;
            bool dValid = false;
            juce::String selInfo;
            if (sampleDur > 0.0 && waveformSelector != nullptr
                && waveformSelector->isDrawingNewSelection(dStart, dEnd, dHasSpan, dValid))
            {
                if (dHasSpan)
                {
                    selInfo = "  |  New fragment: " + formatTimeRange(dStart, dEnd, sampleDur);
                    if (!dValid)
                        selInfo += " (min " + juce::String(juce::jmin(sampleDur, kMinSelectionSec), 1) + "s)";
                }
                else
                {
                    selInfo = "  |  Drag to select new fragment...";
                }
            }
            else
            {
                selInfo = (sampleDur > 0.0 && uiState->selectionEndSec > uiState->selectionStartSec)
                              ? ("  |  Fragment: " + formatTimeRange(uiState->selectionStartSec,
                                                                     uiState->selectionEndSec,
                                                                     sampleDur))
                              : "  |  Drop another file to replace";
            }
            const juce::String shownName = uiState->queryTitle.isNotEmpty() ? uiState->queryTitle : sampleFile.getFileName();
            const juce::String loadedPrefix = uiState->queryKind == "preset" ? "Preset: " : "Loaded: ";
            juce::String headerLine = sampleValid
                                          ? (loadedPrefix + shownName + durText + selInfo)
                                          : (sampleErr.isNotEmpty()
                                                 ? sampleErr
                                                 : ("Unreadable audio: " + sampleFile.getFileName()));
            g.drawText(headerLine, titleRect, juce::Justification::centredLeft, true);
        }
        else
        {
            g.setColour(kTextMain);
            g.setFont(juce::Font(juce::FontOptions(14.5f, juce::Font::bold)));
            g.drawText(SerumFinderAudioProcessor::isCapturePlugin
                           ? "Press Record and play your track - or drop a sample or Serum preset here"
                           : "Drop an Audio Sample or a Serum Preset Here (.wav / .mp3 / .fxp / .SerumPreset)",
                       topInfo.withTrimmedBottom(34.0f).toNearestInt(), juce::Justification::centred);
        }
    }
}

void SerumFinderAudioProcessorEditor::layoutHeader()
{
    auto header = getLocalBounds().removeFromTop(48).reduced(12, 8);
    if (brandButton != nullptr)
        brandButton->setBounds(header.removeFromLeft(brandButton->preferredWidth()));
    themeToggle.setBounds(header.removeFromRight(32).withSizeKeepingCentre(30, 30));
    header.removeFromRight(6);
    infoButton.setBounds(header.removeFromRight(32).withSizeKeepingCentre(30, 30));
    header.removeFromRight(8);
    settingsTabBtn.setBounds(header.removeFromRight(145).reduced(2, 0));
    searchTabBtn.setBounds(header.removeFromRight(88).reduced(2, 0));

    const auto oldArrow = statusArrowArea;
    statusArrowArea = {};
    setControlVisible(restartBackendBtn, backendFailed, searchTabBtn);
    if (!backendFailed && statusLabel.hasKeyboardFocus(false))
        searchTabBtn.grabKeyboardFocus();
    statusLabel.setWantsKeyboardFocus(backendFailed);
    statusLabel.setDescription(backendFailed ? "Press Enter to reveal the backend log." : "");
    if (backendFailed)
    {
        restartBackendBtn.setBounds(header.removeFromRight(80).reduced(2, 0));
        // "Error (reason)" hugs its text; the rest of the gap becomes an arrow to the button.
        auto statusArea = header.reduced(6, 0);
        constexpr int minArrow = 22;
        const auto border = statusLabel.getBorderSize();
        const int textW = static_cast<int>(std::ceil(juce::GlyphArrangement::getStringWidth(
                              getLookAndFeel().getLabelFont(statusLabel), statusLabel.getText())))
                          + border.getLeftAndRight() + 2;
        const int labelW = juce::jlimit(0, juce::jmax(0, statusArea.getWidth() - minArrow), textW);
        statusLabel.setBounds(statusArea.removeFromLeft(labelW));
        statusArrowArea = statusArea;
    }
    else
    {
        statusLabel.setBounds(header.reduced(6, 0));
    }
    if (oldArrow != statusArrowArea)
        repaint(0, 0, getWidth(), 48);
}

void SerumFinderAudioProcessorEditor::resized()
{
    if (uiState != nullptr && getWidth() >= 680 && getHeight() >= 480)
    {
        uiState->editorWidth = getWidth();
        uiState->editorHeight = getHeight();
    }

    auto area = getLocalBounds();
    area.removeFromTop(48);
    layoutHeader();
    if (aboutOverlay != nullptr)
        aboutOverlay->setBounds(getLocalBounds());
    if (fullVersionOverlay != nullptr)
        fullVersionOverlay->setBounds(getLocalBounds());
    if (speedInfoOverlay != nullptr)
        speedInfoOverlay->setBounds(getLocalBounds());

    auto content = area.reduced(14, 10);

    if (uiState == nullptr || uiState->activeTab == 0)
    {
        auto dropBox = content.removeFromTop(getDropZoneHeight());
        auto inner = dropBox.reduced(14, 8);
        auto titleRow = inner.removeFromTop(22);  // title painted in paint(), after the Record button
        if (hasRecordButton())
        {
            recordBtn.setBounds(titleRow.removeFromLeft(kRecordBtnWidth));
            if (canRecordSystemAudio())
            {
                titleRow.removeFromLeft(2);
                recordSourceBtn.setBounds(titleRow.removeFromLeft(kRecordSourceBtnWidth));
            }
            titleRow.removeFromLeft(8);
            pauseRecordBtn.setBounds(titleRow.removeFromLeft(kPauseBtnWidth));
        }
        auto waveRow = inner.removeFromTop(64);
        liveWaveArea = waveRow;
        auto playCol = waveRow.removeFromLeft(38);
        playCol.removeFromTop(13);
        inputPlayPauseBtn.setBounds(playCol.withSizeKeepingCentre(36, 36));
        waveRow.removeFromLeft(8);
        if (waveformSelector != nullptr)
            waveformSelector->setBounds(waveRow);

        if (shouldShowLongAudioHint())
        {
            inner.removeFromTop(2);
            longAudioHintLabel.setBounds(inner.removeFromTop(18));
        }

        auto dropButtons = dropBox.removeFromBottom(36).reduced(14, 4);
        browseAudioBtn.setBounds(dropButtons.removeFromLeft(140).reduced(2, 0));
        clearInputBtn.setBounds(dropButtons.removeFromLeft(66).reduced(2, 0));
        volumeSlider.setBounds(dropButtons.removeFromRight(165).reduced(2, 0));
        volumeLabel.setBounds(dropButtons.removeFromRight(32));
        if (playbackFollower != nullptr)
        {
            dropButtons.removeFromRight(6);
            playbackDeviceBtn.setBounds(dropButtons.removeFromRight(juce::jmin(220, dropButtons.getWidth() - 8)).reduced(2, 0));
        }

        content.removeFromTop(8);
        auto filterRow = content.removeFromTop(28);
        // The status text gets its own line unless about 260 px are left for it (the default window is
        // narrower); near the 680 px minimum the Top-K slider is shorter too
        const bool statusBelow = filterRow.getWidth() < 940;
        const bool narrow = filterRow.getWidth() < 680;
        synthFilterBox.setBounds(filterRow.removeFromLeft(108));
        filterRow.removeFromLeft(8);
        excludeDrumsToggle.setBounds(filterRow.removeFromLeft(102));
        filterRow.removeFromLeft(6);
        excludeArpsToggle.setBounds(filterRow.removeFromLeft(90));
        filterRow.removeFromLeft(6);
        topKLabel.setBounds(filterRow.removeFromLeft(44));
        topKSlider.setBounds(filterRow.removeFromLeft(narrow ? 90 : 112));
        filterRow.removeFromLeft(8);
        searchNowBtn.setBounds(filterRow.removeFromLeft(84));
        // Pinned to the right edge like All Synths on the left; the status text takes what is between
        historyBtn.setBounds(filterRow.removeFromRight(96));
        if (statusBelow)
        {
            content.removeFromTop(4);
            queryInfoLabel.setBounds(content.removeFromTop(20));
        }
        else
        {
            queryInfoLabel.setBounds(filterRow.reduced(8, 0));
        }

        content.removeFromTop(8);
        resultsListBox.setBounds(content);
        indexPanelBounds = {};

        if (historyPanel != nullptr)
        {
            historyPanel->setBounds(getLocalBounds());
            historyPanel->setAnchor(historyBtn.getBounds());
        }
    }
    else
    {
        auto placePathRow = [&](juce::Label& lbl, juce::TextEditor& ed, juce::TextButton& btn) {
            auto row = content.removeFromTop(28);
            lbl.setBounds(row.removeFromLeft(205));
            btn.setBounds(row.removeFromRight(36).reduced(2, 0));
            ed.setBounds(row.reduced(2, 1));
            content.removeFromTop(8);
        };

        placePathRow(s1PluginLbl, s1PluginEdit, s1PluginBrowse);
        placePathRow(s2PluginLbl, s2PluginEdit, s2PluginBrowse);

        auto libsBar = content.removeFromTop(28);
        libsHeaderLbl.setBounds(libsBar.removeFromLeft(112));
        addLibBtn.setBounds(libsBar.removeFromLeft(116).reduced(2, 0));
        createLibBtn.setBounds(libsBar.removeFromLeft(126).reduced(2, 0));
        detectPathsBtn.setBounds(libsBar.removeFromLeft(100).reduced(2, 0));
        saveConfigBtn.setBounds(libsBar.removeFromRight(94).reduced(2, 0));

        content.removeFromTop(6);
        // Indexer card: a two-column grid. Left column: "Indexing speed" over the Start / Pause
        // button; right column: the speed choice over Retry failed + progress; status underneath.
        constexpr int cardPadX = 16, cardPadY = 14, rowH = 30, rowGap = 12, statusH = 18;
        constexpr int cardH = cardPadY + rowH + rowGap + rowH + 10 + statusH + cardPadY;
        constexpr int colW = 172, colGap = 14;

        // The folder list is as tall as its rows (no empty block under two folders), at most 4
        // rows; on a small window it gives up height first so the log keeps ~90 px.
        const int rowsH = juce::jmax(2, libraries.size()) * librariesListBox.getRowHeight() + 4;
        const int listH = juce::jlimit(64, juce::jmin(rowsH, 4 * librariesListBox.getRowHeight() + 4),
                                       content.getHeight() - 12 - cardH - 12 - 90);
        librariesListBox.setBounds(content.removeFromTop(listH));
        content.removeFromTop(12);

        indexPanelBounds = content.removeFromTop(cardH);
        auto card = indexPanelBounds.reduced(cardPadX, cardPadY);

        auto row1 = card.removeFromTop(rowH);
        speedTitleLbl.setBounds(row1.removeFromLeft(colW));
        row1.removeFromLeft(colGap);
        const auto selectorBounds = row1.removeFromLeft(juce::jmin(318, row1.getWidth() - 60));
        if (speedSelector != nullptr)
            speedSelector->setBounds(selectorBounds);
        row1.removeFromLeft(10);
        const auto infoBounds = row1.removeFromLeft(22).withSizeKeepingCentre(22, 22);
        if (speedInfoBtn != nullptr)
            speedInfoBtn->setBounds(infoBounds);
        row1.removeFromLeft(12);
        speedCaptionLbl.setBounds(row1);

        card.removeFromTop(rowGap);
        auto row2 = card.removeFromTop(rowH);
        startIndexBtn.setBounds(row2.removeFromLeft(colW));
        row2.removeFromLeft(colGap);
        retryFailedToggle.setBounds(row2.removeFromLeft(118));
        row2.removeFromLeft(14);
        indexProgressBar.setBounds(row2.withSizeKeepingCentre(row2.getWidth(), 18));

        card.removeFromTop(10);
        indexStatsLabel.setBounds(card.removeFromTop(statusH));

        content.removeFromTop(12);
        indexLogBox.setBounds(content);
    }
}

void SerumFinderAudioProcessorEditor::setControlVisible(juce::Component& control, bool visible,
                                                         juce::Component& fallback)
{
    if (!visible && control.hasKeyboardFocus(true) && fallback.isShowing() && fallback.isEnabled())
        fallback.grabKeyboardFocus();
    control.setVisible(visible);
}

static void moveFocusBeforeDisabling(juce::Component& control,
                                     std::initializer_list<juce::Component*> neighbours)
{
    if (!control.hasKeyboardFocus(true))
        return;

    for (auto* neighbour : neighbours)
        if (neighbour != nullptr && neighbour->isShowing() && neighbour->isEnabled())
        {
            neighbour->grabKeyboardFocus();
            if (neighbour->hasKeyboardFocus(true))
                return;
        }
}

void SerumFinderAudioProcessorEditor::switchTab(ActiveTab tab)
{
    uiState->activeTab = static_cast<int>(tab);
    const bool isSearch = (tab == ActiveTab::Search);

    juce::Component* searchComps[] = {
        &browseAudioBtn, &clearInputBtn, &volumeLabel, &volumeSlider,
        &synthFilterBox, &excludeDrumsToggle, &excludeArpsToggle, &topKLabel, &topKSlider, &searchNowBtn, &historyBtn, &queryInfoLabel,
        &resultsListBox
    };
    if (!isSearch)
        showHistory(false);
    auto& activeTabButton = isSearch ? searchTabBtn : settingsTabBtn;
    for (auto* c : searchComps)
        setControlVisible(*c, isSearch, activeTabButton);
    setControlVisible(recordBtn, isSearch && hasRecordButton(), activeTabButton);
    setControlVisible(pauseRecordBtn, isSearch && liveRecording, activeTabButton);
    setControlVisible(recordSourceBtn, isSearch && canRecordSystemAudio(), activeTabButton);
    setControlVisible(playbackDeviceBtn, isSearch && playbackFollower != nullptr, activeTabButton);
    setControlVisible(inputPlayPauseBtn, isSearch && !liveRecording && uiState->loadedSampleFile.existsAsFile(), activeTabButton);
    if (waveformSelector != nullptr)
        setControlVisible(*waveformSelector, isSearch && !liveRecording && uiState->loadedSampleFile.existsAsFile()
                                           && uiState->loadedSampleDurationSec > 0.0, activeTabButton);
    longAudioHintLabel.setVisible(shouldShowLongAudioHint());

    juce::Component* settingsComps[] = {
        &s1PluginLbl, &s1PluginEdit, &s1PluginBrowse,
        &s2PluginLbl, &s2PluginEdit, &s2PluginBrowse,
        &libsHeaderLbl, &addLibBtn, &createLibBtn, &detectPathsBtn, &saveConfigBtn, &librariesListBox,
        &startIndexBtn, &retryFailedToggle,
        &indexProgressBar, &indexStatsLabel, &indexLogBox,
        &speedTitleLbl, speedInfoBtn.get(), speedSelector.get(), &speedCaptionLbl
    };
    for (auto* c : settingsComps)
        setControlVisible(*c, !isSearch, activeTabButton);
    if (isSearch)
        showSpeedInfo(false);

    if (!isSearch)
    {
        if (!configLoaded)
            loadConfigAsync();
        pollIndexStatusAsync();
    }

    searchTabBtn.setToggleState(isSearch, juce::dontSendNotification);
    settingsTabBtn.setToggleState(!isSearch, juce::dontSendNotification);
    resized();
    repaint();
    if (auto* handler = getAccessibilityHandler())
        handler->notifyAccessibilityEvent(juce::AccessibilityEvent::structureChanged);
}

bool SerumFinderAudioProcessorEditor::isInterestedInFileDrag(const juce::StringArray& files)
{
    for (const auto& path : files)
        if (isSupportedAudioFile(juce::File(path)) || isSupportedPresetFile(juce::File(path)))
            return true;
    return false;
}

void SerumFinderAudioProcessorEditor::fileDragEnter(const juce::StringArray&, int, int)
{
    isDragOver = true;
    repaint();
}

void SerumFinderAudioProcessorEditor::fileDragExit(const juce::StringArray&)
{
    isDragOver = false;
    repaint();
}

void SerumFinderAudioProcessorEditor::filesDropped(const juce::StringArray& files, int, int)
{
    isDragOver = false;
    repaint();
    for (const auto& path : files)
    {
        juce::File f(path);
        if (isSupportedAudioFile(f))
        {
            switchTab(ActiveTab::Search);
            showHistory(false);
            loadSampleFile(f, true);
            break;
        }
        if (isSupportedPresetFile(f))
        {
            loadPresetFile(f);
            break;
        }
    }
}

int SerumFinderAudioProcessorEditor::getNumRows()
{
    return uiState->matches.size();
}

juce::String SerumFinderAudioProcessorEditor::getNameForRow(int row)
{
    return juce::isPositiveAndBelow(row, getNumRows()) ? matchTitle(uiState->matches.getReference(row), row) : juce::String();
}

void SerumFinderAudioProcessorEditor::returnKeyPressed(int row) { playMatchAtRow(row); }

void SerumFinderAudioProcessorEditor::paintListBoxItem(int, juce::Graphics&, int, int, bool)
{
}

juce::Component* SerumFinderAudioProcessorEditor::refreshComponentForRow(
    int rowNumber, bool isRowSelected, juce::Component* existingComponentToUpdate)
{
    if (rowNumber < 0 || rowNumber >= uiState->matches.size())
    {
        if (existingComponentToUpdate != nullptr && existingComponentToUpdate->hasKeyboardFocus(true))
            resultsListBox.grabKeyboardFocus();
        delete existingComponentToUpdate;  // ListBox contract: no component for rows past the end
        return nullptr;
    }
    auto* rowComp = dynamic_cast<ResultRowComponent*>(existingComponentToUpdate);
    if (rowComp == nullptr)
    {
        delete existingComponentToUpdate;
        rowComp = new ResultRowComponent(*this);
    }
    rowComp->update(rowNumber, uiState->matches.getReference(rowNumber), isRowSelected);
    return rowComp;
}

void SerumFinderAudioProcessorEditor::listBoxItemDoubleClicked(int row, const juce::MouseEvent&)
{
    playMatchAtRow(row);
}

bool SerumFinderAudioProcessorEditor::isPathCurrentlyPlaying(const juce::String& path) const
{
    return path.isNotEmpty() && audioProcessor.isPreviewPlaying() && uiState->currentlyPlayingPath == path;
}

void SerumFinderAudioProcessorEditor::updatePlaybackIcons()
{
    inputPlayPauseBtn.setPlaying(isPathCurrentlyPlaying(uiState->loadedSampleFile.getFullPathName()));
    resultsListBox.updateContent();
    resultsListBox.repaint();
}

void SerumFinderAudioProcessorEditor::togglePlayFile(
    const juce::File& file, const juce::String& displayLabel, double startSec, double endSec)
{
    auto full = file.getFullPathName();
    if (isPathCurrentlyPlaying(full))
    {
        audioProcessor.stopPreview();
        uiState->currentlyPlayingPath.clear();
        setQueryInfo("Paused: " + displayLabel, SerumFinderAudioProcessor::UiState::InfoTone::Muted);
        updatePlaybackIcons();
        return;
    }

    if (!audioProcessor.playPreviewFile(file, startSec, endSec))
    {
        uiState->currentlyPlayingPath.clear();
        setQueryInfo("Audio file missing or unreadable: " + full, SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        updatePlaybackIcons();
        return;
    }

    uiState->currentlyPlayingPath = full;
    setQueryInfo("Playing " + displayLabel, SerumFinderAudioProcessor::UiState::InfoTone::Muted);
    updatePlaybackIcons();
}

void SerumFinderAudioProcessorEditor::seekAndPlayLoadedSample(double seekSec)
{
    if (uiState == nullptr || !uiState->loadedSampleFile.existsAsFile()
        || !uiState->loadedSamplePlayable || uiState->loadedSampleDurationSec <= 0.0)
        return;

    const double dur = uiState->loadedSampleDurationSec;
    const double selStart = (uiState->selectionEndSec > uiState->selectionStartSec)
                                ? juce::jlimit(0.0, dur, uiState->selectionStartSec)
                                : 0.0;
    const double selEnd = (uiState->selectionEndSec > uiState->selectionStartSec)
                              ? juce::jlimit(selStart, dur, uiState->selectionEndSec)
                              : dur;
    const double clampedSeek = juce::jlimit(selStart, selEnd, seekSec);
    const juce::String full = uiState->loadedSampleFile.getFullPathName();
    const bool wasPlayingLoaded = isPathCurrentlyPlaying(full);

    if (!audioProcessor.playPreviewFile(uiState->loadedSampleFile, selStart, selEnd, clampedSeek))
    {
        uiState->currentlyPlayingPath.clear();
        setQueryInfo("Audio file missing or unreadable: " + full, SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        updatePlaybackIcons();
        return;
    }

    uiState->currentlyPlayingPath = full;
    if (!wasPlayingLoaded)
    {
        juce::String label = uiState->loadedSampleFile.getFileName();
        if (selEnd > selStart)
            label += " [" + formatTimeRange(selStart, selEnd, dur) + "]";
        setQueryInfo("Playing " + label, SerumFinderAudioProcessor::UiState::InfoTone::Muted);
        updatePlaybackIcons();
    }
}

void SerumFinderAudioProcessorEditor::playMatchAtRow(int row)
{
    if (row < 0 || row >= uiState->matches.size())
        return;
    const auto& m = uiState->matches.getReference(row);
    const bool low = (m.recommendedLow || m.previewMidPath.isEmpty())
                     && m.previewLowPath.isNotEmpty() && juce::File(m.previewLowPath).existsAsFile();
    if (low || m.previewMidPath.isNotEmpty())
        playMatchRegisterAtRow(row, low);
    else
        togglePlayFile(juce::File(m.previewWavPath), m.presetName + " (" + juce::String(m.scorePct, 1) + "%)");
}

void SerumFinderAudioProcessorEditor::playMatchRegisterAtRow(int row, bool lowRegister)
{
    if (row < 0 || row >= uiState->matches.size())
        return;
    const auto& m = uiState->matches.getReference(row);
    const juce::String& path = lowRegister ? m.previewLowPath : m.previewMidPath;
    if (path.isEmpty())
        return;
    togglePlayFile(juce::File(path),
                   m.presetName + (lowRegister ? " - low C2" : " - high C4") + " (" + juce::String(m.scorePct, 1) + "%)");
}

void SerumFinderAudioProcessorEditor::revealMatchAtRow(int row)
{
    if (row < 0 || row >= uiState->matches.size())
        return;
    auto path = uiState->matches.getReference(row).presetPath;
    juce::Thread::launch([aliveFlag = alive, client = backend, path] {
        if (aliveFlag->load(std::memory_order_acquire))
            client->revealFile(path);
    });
}

void SerumFinderAudioProcessorEditor::dragMatchAtRow(int row)
{
    if (isDraggingOut || row < 0 || row >= uiState->matches.size())
        return;
    auto path = uiState->matches.getReference(row).presetPath;
    auto name = uiState->matches.getReference(row).presetName;
    if (!juce::File(path).existsAsFile())
    {
        setQueryInfo("Preset file missing: " + path, SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        return;
    }

    isDraggingOut = true;
    setQueryInfo("Dragging preset into Serum: " + name, SerumFinderAudioProcessor::UiState::InfoTone::Muted);
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    performExternalDragDropOfFiles({ path }, false, this, [safeThis] {
        if (safeThis != nullptr)
            safeThis->isDraggingOut = false;
    });
}

void SerumFinderAudioProcessorEditor::timerCallback()
{
    // The host can attach the native peer after constructing or showing the editor.
    auto* peer = getPeer();
    const bool peerFocused = peer != nullptr && peer->isFocused();
    if (isShowing() && peerFocused && !peerWasFocused
#if JUCE_WINDOWS
        && audioProcessor.wrapperType != juce::AudioProcessor::wrapperType_Standalone
#endif
    )
    {
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safe(this);
        juce::Timer::callAfterDelay(80, [safe] {
            if (safe == nullptr || !safe->isShowing() || !juce::Process::isForegroundProcess())
                return;
            auto* currentPeer = safe->getPeer();
            if (currentPeer == nullptr || !currentPeer->isFocused())
                return;
            auto* focused = getCurrentlyFocusedComponent();
            if (focused == nullptr || focused == safe.getComponent() || focused == safe->getTopLevelComponent())
                if (auto* target = safe->initialFocusTarget())
                    target->grabKeyboardFocus();
        });
    }
    const bool editorFocused = hasKeyboardFocus(true);
    // JUCE menus and native choosers temporarily take focus in a separate peer.
    if (!isCurrentlyBlockedByAnotherModalComponent() && !synthFilterBox.isPopupActive() && activeAlert == nullptr)
    {
        const bool overlayOpen = historyPanel != nullptr || speedInfoOverlay != nullptr
                              || aboutOverlay != nullptr || fullVersionOverlay != nullptr;
        if ((peerWasFocused && !peerFocused) || (editorWasFocused && !editorFocused && !overlayOpen))
        {
            audioProcessor.stopPreview();
            uiState->currentlyPlayingPath.clear();
            updatePlaybackIcons();
        }
        editorWasFocused = editorFocused;
        peerWasFocused = peerFocused;
    }

    tickCounter++;
    if (tickCounter % 30 == 0)
        updateFullVersionNotice();

    if (selectionSearchDueMs != 0 && !uiState->isSearching
        && juce::Time::getMillisecondCounter() >= selectionSearchDueMs)
    {
        selectionSearchDueMs = 0;
        if (uiState->loadedSampleFile.existsAsFile() && uiState->loadedSampleValid)
            runSearchForFile(uiState->loadedSampleFile);
    }

    if (recorder != nullptr)
    {
        if (recorder->hasStoppedByItself() && !recorder->isRecording())
        {
            finishSystemRecording(true);  // max length reached or the device went away
        }
        else if (recorder->isRecording())
        {
            // One peak per tick (30 Hz) for the live waveform; nothing while paused.
            const float peak = recorder->getAndResetPeak();
            if (!recorder->isPaused())
                livePeaks.push_back(peak);
            repaint(liveWaveArea);
            if (tickCounter % 6 == 0)
                updateRecordingUi();
        }
    }
    if (SerumFinderAudioProcessor::isCapturePlugin)
    {
        if (audioProcessor.takeCaptureStoppedByItself())
        {
            finishCaptureRecording(true);  // max length reached (also while the editor was closed)
        }
        else if (liveRecording)
        {
            if (!audioProcessor.isCaptureRecording())
            {
                finishCaptureRecording(true);  // the host changed the sample rate / layout
            }
            else
            {
                audioProcessor.appendCapturePeaks(livePeaks);
                repaint(liveWaveArea);
                if (tickCounter % 6 == 0)
                    updateRecordingUi();
            }
        }
    }

    if (uiState->currentlyPlayingPath.isNotEmpty())
    {
        const bool wasPlayingLoaded = (uiState->currentlyPlayingPath == uiState->loadedSampleFile.getFullPathName());
        bool stoppedNow = false;
        if (!audioProcessor.isPreviewPlaying())
        {
            uiState->currentlyPlayingPath.clear();
            updatePlaybackIcons();
            stoppedNow = true;
        }
        if ((wasPlayingLoaded || stoppedNow) && waveformSelector != nullptr && waveformSelector->isVisible())
            waveformSelector->repaint();
    }

    if ((isIndexing || indexRunAnnounced) && (tickCounter % 18 == 0))
        pollIndexStatusAsync();
    // Every 5 s while online; every second otherwise, so the startup timer ticks and a crash
    // is noticed (and auto-restarted) quickly.
    if (tickCounter % (backendOnline ? 150 : 30) == 0)
        updateBackendHealthAsync();
}

void SerumFinderAudioProcessorEditor::updateBackendHealthAsync()
{
    if (healthBusy->exchange(true))
        return;
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, client = backend, busy = healthBusy, restarting = restartBusy] {
        const auto st = client->pollStatus();
        busy->store(false);
        juce::MessageManager::callAsync([safeThis, st, restarting] {
            // A poll that raced with a manual restart must not flash the old error back up.
            if (safeThis != nullptr && !restarting->load())
                safeThis->applyBackendStatus(st);
        });
    });
}

void SerumFinderAudioProcessorEditor::applyBackendStatus(const BackendStatus& st)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    using State = BackendStatus::State;

    const bool wasFailed = backendFailed;
    backendOnline = st.state == State::Online;
    backendFailed = st.state == State::Error;

    if (st.state == State::Online)
    {
        statusLabel.setTooltip({});
        statusLabel.setMouseCursor(juce::MouseCursor::NormalCursor);
        if (auto* obj = st.health.getDynamicObject())
        {
            int total = static_cast<int>(obj->getProperty("indexed_count"));
            int s1 = static_cast<int>(obj->getProperty("serum1_count"));
            int s2 = static_cast<int>(obj->getProperty("serum2_count"));
            bool indexing = static_cast<bool>(obj->getProperty("indexing"));
            isIndexing = indexing;
            updateIndexButtons();
            setStatusInfo("Online  |  Indexed: " + juce::String(total)
                              + " (S1: " + juce::String(s1) + ", S2: " + juce::String(s2) + ")",
                          Tone::Success);
        }
        if (!configLoaded)
            loadConfigAsync();
        if (uiState != nullptr && uiState->activeTab == 1 && !indexStatusLoaded)
            pollIndexStatusAsync();
    }
    else if (st.state == State::Starting)
    {
        const int m = st.elapsedSec / 60;
        const int s = st.elapsedSec % 60;
        setStatusInfo(st.retrying ? "Retrying... (" + st.reason + ")"
                                  : "Starting... " + juce::String(m) + ":" + juce::String(s).paddedLeft('0', 2)
                                        + " (" + st.reason + ")",
                      Tone::Warning);
        statusLabel.setTooltip(st.detail);
        statusLabel.setMouseCursor(juce::MouseCursor::NormalCursor);
    }
    else
    {
        // The backend is gone, so nothing is being indexed any more.
        isIndexing = false;
        indexRunAnnounced = false;
        if (!wasFailed)
            ++indexSpeechEpoch;
        updateIndexButtons();
        const auto status = "Error (" + st.reason + ")";
        if ((!wasFailed || statusLabel.getText() != status) && isShowing())
            announcer.say(st.reason.isNotEmpty() ? "Backend error: " + st.reason : juce::String("Backend error."));
        setStatusInfo(status, Tone::Danger);
        statusLabel.setTooltip(st.detail);
        statusLabel.setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    restartBackendBtn.setEnabled(true);
    if (wasFailed != backendFailed || backendFailed)
        layoutHeader();  // the label hugs the error text, so its width follows the message
}

void SerumFinderAudioProcessorEditor::restartBackendAsync()
{
    if (restartBusy->exchange(true))
        return;
    // Hide the button straight away so it cannot be hammered; it only comes back if the
    // fresh backend fails too (after the automatic retries).
    backendFailed = false;
    backendOnline = false;
    auto& activeTabButton = uiState->activeTab == 0 ? searchTabBtn : settingsTabBtn;
    moveFocusBeforeDisabling(restartBackendBtn, { &activeTabButton });
    restartBackendBtn.setEnabled(false);
    statusLabel.setTooltip({});
    statusLabel.setMouseCursor(juce::MouseCursor::NormalCursor);
    setStatusInfo("Restarting backend...", SerumFinderAudioProcessor::UiState::InfoTone::Warning);
    layoutHeader();

    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, client = backend, restarting = restartBusy] {
        client->forceRestart();
        restarting->store(false);
        juce::MessageManager::callAsync([safeThis] {
            if (safeThis != nullptr)
                safeThis->updateBackendHealthAsync();
        });
    });
}

juce::Colour SerumFinderAudioProcessorEditor::colourForTone(SerumFinderAudioProcessor::UiState::InfoTone tone)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    switch (tone)
    {
        case Tone::Success: return gPal.success;
        case Tone::Warning: return gPal.warning;
        case Tone::Danger:  return gPal.danger;
        case Tone::Muted:
        default:            return kTextMuted;
    }
}

void SerumFinderAudioProcessorEditor::setQueryInfo(const juce::String& text, SerumFinderAudioProcessor::UiState::InfoTone tone, bool speak)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    const bool announce = text.isNotEmpty() && (tone == Tone::Warning || tone == Tone::Danger)
                       && (text != uiState->queryInfoText || tone != uiState->queryInfoTone);
    uiState->queryInfoText = text;
    uiState->queryInfoTone = tone;
    queryInfoLabel.setColour(juce::Label::textColourId, colourForTone(tone));
    queryInfoLabel.setText(text, juce::dontSendNotification);
    if (speak && announce)
        announcer.say(text);
}

void SerumFinderAudioProcessorEditor::setStatusInfo(const juce::String& text, SerumFinderAudioProcessor::UiState::InfoTone tone)
{
    uiState->statusText = text;
    uiState->statusTone = tone;
    statusLabel.setColour(juce::Label::textColourId, colourForTone(tone));
    statusLabel.setText(text, juce::dontSendNotification);
}

void SerumFinderAudioProcessorEditor::syncSearchControlsFromState()
{
    const bool hasFile = uiState->loadedSampleFile.existsAsFile();
    const bool hasDuration = hasFile && uiState->loadedSampleDurationSec > 0.0;
    const bool showHint = shouldShowLongAudioHint();
    const bool hintVisibilityChanged = (longAudioHintLabel.isVisible() != showHint);

    auto& fallback = uiState->activeTab == 0 ? browseAudioBtn : settingsTabBtn;
    if (!hasFile && clearInputBtn.hasKeyboardFocus(true))
        fallback.grabKeyboardFocus();
    clearInputBtn.setEnabled(hasFile);
    setControlVisible(inputPlayPauseBtn, uiState->activeTab == 0 && hasFile && !liveRecording, fallback);
    if (!uiState->loadedSamplePlayable && inputPlayPauseBtn.hasKeyboardFocus(true))
        fallback.grabKeyboardFocus();
    inputPlayPauseBtn.setEnabled(hasFile && uiState->loadedSamplePlayable);
    inputPlayPauseBtn.setPreviewName(hasFile ? "sample " + uiState->loadedSampleFile.getFileName() : juce::String("sample"));
    inputPlayPauseBtn.setPlaying(hasFile && isPathCurrentlyPlaying(uiState->loadedSampleFile.getFullPathName()));
    if (waveformSelector != nullptr)
    {
        setControlVisible(*waveformSelector, uiState->activeTab == 0 && hasDuration && !liveRecording, fallback);
        waveformSelector->updateAccessibleTitle();
        waveformSelector->repaint();
    }
    longAudioHintLabel.setVisible(showHint);

    searchNowBtn.setButtonText(uiState->isSearching ? "Searching..." : "Search");
    const bool canSearch = hasFile && uiState->loadedSampleValid && !uiState->isSearching;
    if (!canSearch)
        moveFocusBeforeDisabling(searchNowBtn, { &historyBtn, &fallback });
    searchNowBtn.setEnabled(canSearch);
    queryInfoLabel.setColour(juce::Label::textColourId, colourForTone(uiState->queryInfoTone));
    queryInfoLabel.setText(uiState->queryInfoText, juce::dontSendNotification);
    excludeDrumsToggle.setToggleState(uiState->excludeDrums, juce::dontSendNotification);
    excludeArpsToggle.setToggleState(uiState->excludeArps, juce::dontSendNotification);
    resultsListBox.updateContent();
    resultsListBox.repaint();
    if (hintVisibilityChanged)
        resized();
    repaint();
}

void SerumFinderAudioProcessorEditor::invalidateSearch()
{
    ++uiState->searchGeneration;
    uiState->isSearching = false;
    selectionSearchDueMs = 0;
    searchAnnouncer.clear();
}

void SerumFinderAudioProcessorEditor::clearLoadedSample()
{
    audioProcessor.stopPreview(true);
    uiState->currentlyPlayingPath.clear();
    invalidateSearch();
    uiState->loadedSampleFile = juce::File();
    uiState->queryKind.clear();
    uiState->queryTitle.clear();
    uiState->querySource.clear();
    uiState->historyEntryId.clear();
    uiState->loadedSampleDurationSec = 0.0;
    uiState->selectionStartSec = 0.0;
    uiState->selectionEndSec = 0.0;
    uiState->loadedSampleValid = false;
    uiState->loadedSamplePlayable = false;
    uiState->loadedSampleError.clear();
    uiState->loadedWaveformPeaks.clear();
    if (resultsListBox.hasKeyboardFocus(true) && browseAudioBtn.isShowing())
        browseAudioBtn.grabKeyboardFocus();
    uiState->matches.clear();
    uiState->queryInfoText = SerumFinderAudioProcessor::defaultQueryInfoText();
    uiState->queryInfoTone = SerumFinderAudioProcessor::UiState::InfoTone::Muted;
    syncSearchControlsFromState();
}

void SerumFinderAudioProcessorEditor::analyzeLoadedSampleFile(const juce::File& file, bool resetSelection)
{
    uiState->loadedSampleFile = file;
    uiState->loadedSampleDurationSec = 0.0;
    uiState->loadedSampleValid = true;
    uiState->loadedSamplePlayable = false;
    uiState->loadedSampleError.clear();
    uiState->loadedWaveformPeaks.clear();

    if (file.getSize() == 0)
    {
        uiState->loadedSampleValid = false;
        uiState->loadedSampleError = "Empty file: " + file.getFileName() + " (0 bytes)";
        uiState->selectionStartSec = 0.0;
        uiState->selectionEndSec = 0.0;
        return;
    }

    if (auto reader = std::unique_ptr<juce::AudioFormatReader>(queryFormatManager.createReaderFor(file)))
    {
        if (reader->sampleRate > 0.0 && reader->lengthInSamples > 0)
        {
            const double dur = static_cast<double>(reader->lengthInSamples) / reader->sampleRate;
            uiState->loadedSamplePlayable = true;
            uiState->loadedSampleDurationSec = dur;

            const double minLen = juce::jmin(dur, kMinSelectionSec);
            const double maxLen = juce::jmin(dur, kMaxSelectionSec);
            if (resetSelection || uiState->selectionEndSec <= uiState->selectionStartSec)
            {
                uiState->selectionStartSec = 0.0;
                uiState->selectionEndSec = juce::jmin(dur, kDefaultSelectionSec);
            }
            else
            {
                double s = juce::jlimit(0.0, juce::jmax(0.0, dur - minLen), uiState->selectionStartSec);
                double e = juce::jlimit(juce::jmin(dur, s + minLen), juce::jmin(dur, s + maxLen), uiState->selectionEndSec);
                if (e - s < minLen)
                    s = juce::jmax(0.0, e - minLen);
                uiState->selectionStartSec = s;
                uiState->selectionEndSec = e;
            }

            const int numBars = 192;
            const juce::int64 totalSamples = reader->lengthInSamples;
            const juce::int64 step = juce::jmax<juce::int64>(1, totalSamples / numBars);
            // Peak over the whole bar span (capped for very long files, so loading stays fast);
            // reading only the start of each span missed most transients and drew a squashed wave.
            const juce::int64 maxPerBar = 16384;
            const int chunkSize = static_cast<int>(juce::jmin<juce::int64>(step, 4096));
            juce::AudioBuffer<float> tmpBuf(1, chunkSize);
            uiState->loadedWaveformPeaks.reserve(numBars);
            for (int b = 0; b < numBars; ++b)
            {
                const juce::int64 startSample = static_cast<juce::int64>(b) * step;
                if (startSample >= totalSamples)
                    break;
                const juce::int64 barLen = juce::jmin(juce::jmin(step, maxPerBar), totalSamples - startSample);
                float pk = 0.0f;
                for (juce::int64 off = 0; off < barLen; off += chunkSize)
                {
                    const int toRead = static_cast<int>(juce::jmin<juce::int64>(chunkSize, barLen - off));
                    reader->read(&tmpBuf, 0, toRead, startSample + off, true, false);
                    pk = juce::jmax(pk, tmpBuf.getMagnitude(0, 0, toRead));
                }
                // Same scale as the live recording view (square root of the peak), so a take does
                // not shrink when recording stops and quiet material stays visible.
                uiState->loadedWaveformPeaks.push_back(juce::jlimit(0.0f, 1.0f, std::sqrt(pk)));
            }
        }
        else
        {
            uiState->loadedSampleValid = false;
            uiState->loadedSampleError = "Unreadable audio: " + file.getFileName() + " (0 samples)";
            uiState->selectionStartSec = 0.0;
            uiState->selectionEndSec = 0.0;
        }
    }
    else
    {
        uiState->selectionStartSec = 0.0;
        uiState->selectionEndSec = 0.0;
    }
}

void SerumFinderAudioProcessorEditor::loadSampleFile(const juce::File& file, bool autoSearch, const QueryOrigin& origin)
{
    if (!file.existsAsFile())
        return;

    if (recorder != nullptr && recorder->isRecording())
        finishSystemRecording(false);  // a dropped / browsed file replaces the recording in progress
    if (SerumFinderAudioProcessor::isCapturePlugin && liveRecording)
        finishCaptureRecording(false);
    invalidateSearch();
    if (resultsListBox.hasKeyboardFocus(true) && browseAudioBtn.isShowing())
        browseAudioBtn.grabKeyboardFocus();
    uiState->matches.clear();
    audioProcessor.stopPreview(true);
    uiState->currentlyPlayingPath.clear();
    analyzeLoadedSampleFile(file, true);

    const auto recordingsDir = BackendClient::getAppDataDir().getChildFile("Recordings");
    uiState->queryKind = origin.kind.isNotEmpty() ? origin.kind
                                                  : (file.isAChildOf(recordingsDir) ? "recording" : "file");
    uiState->queryTitle = origin.title.isNotEmpty() ? origin.title : file.getFileName();
    uiState->querySource = origin.source.isNotEmpty() ? origin.source : file.getFullPathName();
    uiState->historyEntryId = origin.historyEntryId;

    // History entry: restore the fragment that was searched last time
    const double dur = uiState->loadedSampleDurationSec;
    if (dur > 0.0 && origin.selEndSec > origin.selStartSec)
    {
        const double s = juce::jlimit(0.0, dur, origin.selStartSec);
        const double e = juce::jlimit(s, juce::jmin(dur, s + kMaxSelectionSec), origin.selEndSec);
        if (e - s >= juce::jmin(dur, kMinSelectionSec) - 1e-6)
        {
            uiState->selectionStartSec = s;
            uiState->selectionEndSec = e;
        }
    }

    if (!uiState->loadedSampleValid)
    {
        if (uiState->loadedSampleError.isNotEmpty())
        {
            setQueryInfo(uiState->loadedSampleError, SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        }
        else
        {
            setQueryInfo("Unreadable audio: " + file.getFileName(),
                         SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        }
        syncSearchControlsFromState();
        return;
    }

    syncSearchControlsFromState();
    if (autoSearch)
        runSearchForFile(file);
}

void SerumFinderAudioProcessorEditor::runSearchForFile(const juce::File& file)
{
    if (!file.existsAsFile() || (uiState->isSearching && uiState->loadedSampleFile == file))
        return;
    selectionSearchDueMs = 0;  // this search already uses the current fragment

    if (uiState->loadedSampleFile != file)
    {
        loadSampleFile(file, false);
        if (!uiState->loadedSampleValid)
            return;
    }

    const int topK = juce::roundToInt(topKSlider.getValue());
    const int filterId = synthFilterBox.getSelectedId();
    const juce::String synthFilter = (filterId == 2) ? "serum1" : (filterId == 3 ? "serum2" : "all");
    const bool excludeArps = excludeArpsToggle.getToggleState();
    const bool excludeDrums = excludeDrumsToggle.getToggleState();

    const double sampleDur = uiState->loadedSampleDurationSec;
    const double startSec = (sampleDur > 0.0 && uiState->selectionEndSec > uiState->selectionStartSec)
                                ? uiState->selectionStartSec
                                : -1.0;
    const double endSec = (sampleDur > 0.0 && uiState->selectionEndSec > uiState->selectionStartSec)
                              ? uiState->selectionEndSec
                              : -1.0;
    const juce::String rangeLabel = (endSec > startSec)
                                        ? (" [" + formatTimeRange(startSec, endSec, sampleDur) + "]")
                                        : "";

    uiState->synthFilterId = filterId;
    uiState->excludeArps = excludeArps;
    uiState->excludeDrums = excludeDrums;
    uiState->topK = topK;
    searchAnnouncer.clear();
    uiState->isSearching = true;
    const juce::uint64 gen = ++uiState->searchGeneration;
    const juce::String shownName = uiState->queryTitle.isNotEmpty() ? uiState->queryTitle : file.getFileName();
    setQueryInfo("Analyzing timbre & searching: " + shownName + rangeLabel + "...",
                 SerumFinderAudioProcessor::UiState::InfoTone::Muted);
    syncSearchControlsFromState();

    // What the search history keeps of this query (stored after a search with results)
    sf::history::Query hq;
    hq.audio = file;
    hq.durationSec = sampleDur;
    hq.startSec = endSec > startSec ? startSec : 0.0;
    hq.endSec = endSec > startSec ? endSec : sampleDur;
    hq.kind = uiState->queryKind.isNotEmpty() ? uiState->queryKind : juce::String("file");
    hq.title = shownName;
    hq.source = uiState->querySource.isNotEmpty() ? uiState->querySource : file.getFullPathName();
    hq.entryId = uiState->historyEntryId;

    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, state = uiState, client = backend, file, topK, synthFilter, excludeArps, excludeDrums, startSec, endSec, rangeLabel, gen, shownName, hq]() mutable {
        // Keep running even if the DAW closes/hides the editor while the user opens Serum.
        client->ensureBackendStarted();
        juce::Array<SearchMatch> results;
        int indexedTotal = 0;
        juce::String err;
        bool ok = client->searchAudioFile(file, topK, synthFilter, excludeArps, excludeDrums, startSec, endSec, results, indexedTotal, err);
        if (ok && !results.isEmpty())
        {
            hq.topName = results.getReference(0).presetName;
            hq.topSynth = results.getReference(0).synth;
            hq.topScore = results.getReference(0).scorePct;
        }

        juce::MessageManager::callAsync([safeThis, state, ok, results, indexedTotal, err, hq, rangeLabel, gen, shownName] {
            if (state->searchGeneration != gen)
                return;
            state->isSearching = false;
            using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
            if (!ok)
            {
                state->queryInfoText = "Search error: " + err;
                state->queryInfoTone = Tone::Danger;
            }
            else
            {
                state->matches = results;
                state->queryInfoTone = Tone::Muted;
                if (!results.isEmpty())
                {
                    sf::FullVersionSchedule::shared().searchSucceeded();
                    // Only persist accepted results; copying audio must stay off the UI thread.
                    juce::Thread::launch([hq, safeThis] {
                        sf::history::record(hq);
                        juce::MessageManager::callAsync([safeThis] {
                            if (safeThis != nullptr && safeThis->historyPanel != nullptr)
                                safeThis->historyPanel->refresh();
                        });
                    });
                }
                if (results.isEmpty() && indexedTotal > 0)
                    state->queryInfoText = "No matches: the filters hide all " + juce::String(indexedTotal) + " indexed presets.";
                else if (results.isEmpty())
                    state->queryInfoText = "No matches (indexed presets: " + juce::String(indexedTotal)
                                           + "). Index libraries in the second tab first.";
                else
                    state->queryInfoText = "Top " + juce::String(results.size())
                                           + " timbre matches for " + shownName + rangeLabel
                                           + " (drag :: Drag into Serum)";
            }
            if (safeThis != nullptr)
            {
                if (ok && results.isEmpty() && safeThis->resultsListBox.hasKeyboardFocus(true) && safeThis->historyBtn.isShowing())
                    safeThis->historyBtn.grabKeyboardFocus();
                safeThis->syncSearchControlsFromState();
                if (safeThis->isShowing())
                {
                    if (!ok || results.isEmpty())
                        safeThis->searchAnnouncer.say(state->queryInfoText);
                    else
                        safeThis->searchAnnouncer.say("Found " + juce::String(results.size())
                                                      + (results.size() == 1 ? " preset" : " presets"));
                }
            }
        });
    });
}

void SerumFinderAudioProcessorEditor::loadPresetFile(const juce::File& presetFile)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    switchTab(ActiveTab::Search);
    showHistory(false);
    if (uiState->isRenderingPreset)
    {
        setQueryInfo("Still rendering the previous preset, drop this one again in a moment.", Tone::Warning);
        return;
    }

    const bool isS2 = presetFile.getFileExtension().equalsIgnoreCase(".SerumPreset");
    const auto name = presetFile.getFileNameWithoutExtension();
    invalidateSearch();
    const auto gen = uiState->searchGeneration;
    uiState->isRenderingPreset = true;
    syncSearchControlsFromState();
    setQueryInfo("Rendering " + name + " in " + (isS2 ? "Serum 2" : "Serum 1") + "...", Tone::Muted);

    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, state = uiState, client = backend, presetFile, name, gen] {
        client->ensureBackendStarted();
        juce::File wav;
        juce::String err;
        const bool ok = client->renderPreset(presetFile, wav, err);
        juce::MessageManager::callAsync([safeThis, state, ok, wav, err, presetFile, name, gen] {
            state->isRenderingPreset = false;
            if (state->searchGeneration != gen)
                return;
            if (!ok)
            {
                state->queryInfoText = "Could not render " + name + ": " + err;
                state->queryInfoTone = Tone::Danger;
                if (safeThis != nullptr)
                {
                    safeThis->syncSearchControlsFromState();
                    if (safeThis->isShowing())
                        safeThis->searchAnnouncer.say(state->queryInfoText);
                }
                return;
            }
            if (safeThis == nullptr)
                return;  // editor closed meanwhile; dropping the preset again is instant-ish
            QueryOrigin origin;
            origin.kind = "preset";
            origin.title = name;
            origin.source = presetFile.getFullPathName();
            safeThis->loadSampleFile(wav, true, origin);
        });
    });
}

void SerumFinderAudioProcessorEditor::showHistory(bool shouldShow)
{
    if (shouldShow == (historyPanel != nullptr))
        return;
    if (shouldShow)
    {
        historyPanel = std::make_unique<HistoryPanel>(*this);
        addAndMakeVisible(*historyPanel);
        historyPanel->setBounds(getLocalBounds());
        historyPanel->setAnchor(historyBtn.getBounds());
        historyPanel->open();
    }
    else
    {
        historyPanel->restoreFocus(uiState->activeTab == 0 ? historyBtn : settingsTabBtn);
        historyPanel.reset();
    }
    historyBtn.setToggleState(shouldShow, juce::dontSendNotification);
}

void SerumFinderAudioProcessorEditor::loadHistoryEntry(const sf::history::Entry& entry)
{
    const auto audio = entry.audioFile();
    if (!audio.existsAsFile())
    {
        setQueryInfo("This search's audio is gone from the History folder.",
                     SerumFinderAudioProcessor::UiState::InfoTone::Warning);
        return;
    }
    switchTab(ActiveTab::Search);
    QueryOrigin origin;
    origin.kind = entry.kind;
    origin.title = entry.title;
    origin.source = entry.source;
    origin.historyEntryId = entry.id;
    origin.selStartSec = entry.startSec;
    origin.selEndSec = entry.endSec;
    loadSampleFile(audio, true, origin);
}

namespace
{
constexpr double kMaxRecordSec = 60.0;
constexpr int kKeepRecordings = 30;  // older "Recording *.wav" files in the Recordings folder are removed

juce::String formatClock(double sec)
{
    const int s = juce::jmax(0, static_cast<int>(sec));
    return juce::String(s / 60) + ":" + juce::String(s % 60).paddedLeft('0', 2);
}

// Desktop app: the output device to record from, chosen with the arrow next to Record and kept
// in ui.json. Empty id = the Windows default output (the default until the user picks one).
juce::String loadUiString(const char* key)
{
    auto v = juce::JSON::parse(sf::uiSettingsFile());
    if (auto* obj = v.getDynamicObject())
        return obj->getProperty(key).toString();
    return {};
}

void saveUiStrings(const juce::StringPairArray& values)
{
    auto f = sf::uiSettingsFile();
    f.getParentDirectory().createDirectory();
    auto v = juce::JSON::parse(f);
    auto* obj = v.getDynamicObject();
    if (obj == nullptr)
        v = juce::var(obj = new juce::DynamicObject());
    for (const auto& k : values.getAllKeys())
        obj->setProperty(k, values[k]);
    f.replaceWithText(juce::JSON::toString(v, false));
}
} // namespace

bool SerumFinderAudioProcessorEditor::canRecordSystemAudio() const
{
    // Desktop app only. Inside a DAW, "Serum Finder Capture" (an effect on a track or the master)
    // records what plays through the mixer instead.
    return audioProcessor.wrapperType == juce::AudioProcessor::wrapperType_Standalone
           && sf::SystemAudioRecorder::isSupported();
}

bool SerumFinderAudioProcessorEditor::hasRecordButton() const
{
    return SerumFinderAudioProcessor::isCapturePlugin || canRecordSystemAudio();
}

int SerumFinderAudioProcessorEditor::recordControlsRight() const
{
    if (liveRecording)
        return pauseRecordBtn.getRight();
    return canRecordSystemAudio() ? recordSourceBtn.getRight() : recordBtn.getRight();
}

void SerumFinderAudioProcessorEditor::EditorLookAndFeel::showMenu(juce::PopupMenu& menu,
    const juce::PopupMenu::Options& options, const juce::String& title, std::function<void(int)> callback)
{
    const juce::ScopedValueSetter<juce::String> namedMenu(popupTitle, title);
    menu.setLookAndFeel(this);
    auto* target = options.getTargetComponent();
    auto* focused = juce::Component::getCurrentlyFocusedComponent();
    juce::Component::SafePointer<juce::Component> opener(target != nullptr && target->isParentOf(focused) ? focused : target);
    juce::Component::SafePointer<juce::Component> anchor(target);
    menu.showMenuAsync(options, [opener, anchor, callback = std::move(callback)](int result) {
        callback(result);
        a11y::restoreFocusAfterDismissal(opener != nullptr ? opener : anchor);
    });
}

void SerumFinderAudioProcessorEditor::EditorLookAndFeel::preparePopupMenuWindow(juce::Component& window)
{
    a11y::PopupKeys::prepare(window, popupTitle.isNotEmpty() ? popupTitle : juce::String("Serum Finder options"));
    popupTitle.clear();
}

juce::PopupMenu::Options SerumFinderAudioProcessorEditor::EditorLookAndFeel::getOptionsForComboBoxPopupMenu(
    juce::ComboBox& box, juce::Label& label)
{
    popupTitle = box.getTitle();
    return sf::LookAndFeel::getOptionsForComboBoxPopupMenu(box, label).withInitiallySelectedItem(0);
}

bool SerumFinderAudioProcessorEditor::SynthFilterBox::keyPressed(const juce::KeyPress& key)
{
    return a11y::PopupKeys::comboKey(*this, key) || juce::ComboBox::keyPressed(key);
}

bool SerumFinderAudioProcessorEditor::FolderKeys::keyPressed(const juce::KeyPress& key, juce::Component* source)
{
    auto* box = dynamic_cast<juce::ComboBox*>(source);
    return box != nullptr && a11y::PopupKeys::comboKey(*box, key);
}

void SerumFinderAudioProcessorEditor::showRecordSourceMenu()
{
    const auto devices = sf::SystemAudioRecorder::listOutputDevices();
    const auto savedId = loadUiString("record_device_id");
    bool savedFound = false;
    juce::String defaultName;
    for (const auto& d : devices)
    {
        if (d.isDefault)
            defaultName = juce::String(d.name.c_str());
        savedFound = savedFound || (savedId.isNotEmpty() && juce::String(d.id.c_str()) == savedId);
    }

    juce::PopupMenu menu;
    menu.addSectionHeader("Record what plays through:");
    menu.addItem(1, "System output (recommended)" + (defaultName.isNotEmpty() ? (" - " + defaultName) : juce::String()),
                 true, !savedFound);
    if (!devices.empty())
    {
        menu.addSeparator();
        for (size_t i = 0; i < devices.size(); ++i)
            menu.addItem(static_cast<int>(i) + 2,
                         juce::String(devices[i].name.c_str()) + (devices[i].isDefault ? "  (default)" : ""), true,
                         savedFound && juce::String(devices[i].id.c_str()) == savedId);
    }
    else
    {
        menu.addItem(100000, "No output devices found", false);
    }

    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    lookAndFeel.showMenu(menu, juce::PopupMenu::Options().withTargetComponent(&recordSourceBtn), "Recording source",
                       [safeThis, devices](int result) {
                           if (safeThis == nullptr || result <= 0)
                               return;
                           juce::StringPairArray values;
                           juce::String name;
                           if (result == 1)
                           {
                               values.set("record_device_id", {});
                               values.set("record_device_name", {});
                               name = "the system output";
                           }
                           else
                           {
                               const auto idx = static_cast<size_t>(result - 2);
                               if (idx >= devices.size())
                                   return;
                               name = juce::String(devices[idx].name.c_str());
                               values.set("record_device_id", juce::String(devices[idx].id.c_str()));
                               values.set("record_device_name", name);
                           }
                           saveUiStrings(values);
                           safeThis->setQueryInfo("Record now captures " + name + ". Press Record to start.",
                                                  SerumFinderAudioProcessor::UiState::InfoTone::Muted);
                       });
}

void SerumFinderAudioProcessorEditor::updatePlaybackDeviceButton()
{
    if (playbackFollower == nullptr)
        return;
    const auto current = playbackFollower->currentName();
    auto label = playbackFollower->followsSystemDefault() ? juce::String("System default")
                                                           : (current.isNotEmpty() ? current : juce::String("No output"));
    playbackDeviceBtn.setButtonText("Output: " + label);
    playbackDeviceBtn.setTooltip("Previews play through: " + (current.isNotEmpty() ? current : juce::String("no output device"))
                                 + (playbackFollower->followsSystemDefault()
                                        ? ". Follows the system default output (switch headphones in Windows / macOS and it follows)."
                                        : ". Click to choose another output or the system default."));
}

void SerumFinderAudioProcessorEditor::showPlaybackDeviceMenu()
{
    if (playbackFollower == nullptr)
        return;
    const auto names = playbackFollower->outputNames();
    const auto saved = sf::PlaybackDeviceFollower::savedChoice();
    const bool followsDefault = playbackFollower->followsSystemDefault();
    const auto defaultName = playbackFollower->systemDefaultName();

    juce::PopupMenu menu;
    menu.addSectionHeader("Play previews through:");
    menu.addItem(1, "System default" + (defaultName.isNotEmpty() ? (" - " + defaultName) : juce::String()), true, followsDefault);
    if (!names.isEmpty())
    {
        menu.addSeparator();
        for (int i = 0; i < names.size(); ++i)
            menu.addItem(i + 2, names[i], true, !followsDefault && names[i] == saved);
    }
    else
    {
        menu.addItem(100000, "No output devices found", false);
    }

    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    lookAndFeel.showMenu(menu, juce::PopupMenu::Options().withTargetComponent(&playbackDeviceBtn), "Preview output device", [safeThis, names](int result) {
        if (safeThis == nullptr || safeThis->playbackFollower == nullptr || result <= 0 || result == 100000)
            return;
        const auto choice = result == 1 ? juce::String() : names[result - 2];
        safeThis->playbackFollower->choose(choice);
        safeThis->updatePlaybackDeviceButton();
        if (const auto err = safeThis->playbackFollower->lastError(); err.isNotEmpty())
            safeThis->setQueryInfo("Could not open " + (choice.isNotEmpty() ? choice : juce::String("the default output")) + ": " + err,
                                   SerumFinderAudioProcessor::UiState::InfoTone::Warning);
    });
}

void SerumFinderAudioProcessorEditor::startSystemRecordingFromSavedSource()
{
    // The device picked with the arrow, if it is still there; otherwise the Windows default output.
    const auto devices = sf::SystemAudioRecorder::listOutputDevices();
    const auto savedId = loadUiString("record_device_id");
    juce::String defaultName;
    for (const auto& d : devices)
    {
        if (savedId.isNotEmpty() && juce::String(d.id.c_str()) == savedId)
        {
            startSystemRecording(d.id, juce::String(d.name.c_str()));
            return;
        }
        if (d.isDefault)
            defaultName = juce::String(d.name.c_str());
    }
    startSystemRecording({}, defaultName.isNotEmpty() ? defaultName : juce::String("the system output"));
}

void SerumFinderAudioProcessorEditor::startSystemRecording(const std::wstring& deviceId, const juce::String& deviceName)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    if (recorder != nullptr && recorder->isRecording())
        return;

    // Our own preview would end up in the recording.
    audioProcessor.stopPreview(true);
    uiState->currentlyPlayingPath.clear();
    updatePlaybackIcons();

    recorder = std::make_unique<sf::SystemAudioRecorder>();
    std::string err;
    if (!recorder->start(deviceId, kMaxRecordSec, err))
    {
        recorder.reset();
        setQueryInfo("Could not record from " + deviceName + ": " + juce::String(err)
                         + ". Pick another device with the arrow next to Record.",
                     Tone::Warning);
        return;
    }

    recordingDeviceName = deviceName;
    setRecordButtonRecording(true);
    beginLiveRecordingView(deviceName, 30.0, kMaxRecordSec);  // one peak per 30 Hz timer tick
    updateRecordingUi();
}

void SerumFinderAudioProcessorEditor::setRecordButtonRecording(bool isRecording)
{
    recordBtn.getProperties().set(sf::kRole, isRecording ? sf::kDanger : sf::kGhost);
    recordBtn.setRecording(isRecording);
    if (isRecording)
    {
        recordBtn.setTooltip("Stop recording and search with what was recorded.");
    }
    else if (SerumFinderAudioProcessor::isCapturePlugin)
    {
        recordBtn.setButtonText("Record");
        recordBtn.setTooltip("Record what plays through this track or bus, then press Stop to search with it.");
    }
    else
    {
        recordBtn.setButtonText("Record PC Audio");
        recordBtn.setTooltip("Record what your computer is playing (any app, browser, DAW), then press Stop to search "
                             "with it. The arrow on the right picks the output device.");
    }
    recordBtn.setTitle(isRecording ? "Stop recording and search" : recordBtn.getButtonText());
    recordBtn.repaint();
    if (isRecording && recordSourceBtn.hasKeyboardFocus(true) && recordBtn.isShowing())
        recordBtn.grabKeyboardFocus();
    recordSourceBtn.setEnabled(!isRecording);
    pauseRecordBtn.setPaused(false);
    setControlVisible(pauseRecordBtn, isRecording && uiState->activeTab == 0, recordBtn);
    if (isShowing())
        announcer.say(isRecording ? "Recording started." : "Recording stopped.");
}

bool SerumFinderAudioProcessorEditor::isRecordingPaused() const
{
    if (SerumFinderAudioProcessor::isCapturePlugin)
        return audioProcessor.isCapturePaused();
    return recorder != nullptr && recorder->isPaused();
}

void SerumFinderAudioProcessorEditor::toggleRecordingPause()
{
    if (!liveRecording)
        return;
    const bool pause = !isRecordingPaused();
    if (SerumFinderAudioProcessor::isCapturePlugin)
        audioProcessor.setCapturePaused(pause);
    else if (recorder != nullptr)
        recorder->setPaused(pause);
    pauseRecordBtn.setPaused(pause);
    a11y::announce(*this, pause ? "Recording paused." : "Recording resumed.");
    updateRecordingUi();
    repaint(liveWaveArea.getUnion(getDropZoneTitleBounds()));
}

void SerumFinderAudioProcessorEditor::beginLiveRecordingView(const juce::String& sourceName, double peaksPerSecond,
                                                             double maxSeconds)
{
    invalidateSearch();
    liveRecording = true;
    syncSearchControlsFromState();
    recordingDeviceName = sourceName;
    livePeaks.clear();
    livePeaks.reserve(static_cast<size_t>(peaksPerSecond * maxSeconds) + 16);
    livePeaksPerSec = peaksPerSecond;
    liveMaxSec = maxSeconds;
    // The recorded waveform replaces the loaded sample's view until Stop.
    setControlVisible(inputPlayPauseBtn, false, recordBtn);
    if (waveformSelector != nullptr)
        setControlVisible(*waveformSelector, false, recordBtn);
    longAudioHintLabel.setVisible(false);
    repaint();
}

void SerumFinderAudioProcessorEditor::endLiveRecordingView()
{
    if (!liveRecording)
        return;
    liveRecording = false;
    livePeaks.clear();
    syncSearchControlsFromState();  // brings back the sample's waveform and play button
    repaint();
}

float SerumFinderAudioProcessorEditor::recentLivePeak() const
{
    // Loudest of the last ~0.3 s
    const size_t n = livePeaks.size();
    const size_t window = static_cast<size_t>(juce::jmax(1.0, livePeaksPerSec * 0.3));
    float peak = 0.0f;
    for (size_t i = (n > window ? n - window : 0); i < n; ++i)
        peak = juce::jmax(peak, livePeaks[i]);
    return peak;
}

double SerumFinderAudioProcessorEditor::liveRecordedSeconds() const
{
    if (SerumFinderAudioProcessor::isCapturePlugin)
        return audioProcessor.getCaptureRecordedSeconds();
    return recorder != nullptr ? recorder->getRecordedSeconds() : 0.0;
}

void SerumFinderAudioProcessorEditor::paintLiveRecording(juce::Graphics& g, juce::Rectangle<int> titleRect)
{
    const bool paused = isRecordingPaused();
    const double secs = liveRecordedSeconds();
    g.setFont(juce::Font(juce::FontOptions(13.5f, juce::Font::bold)));
    g.setColour(paused ? gPal.warning : gPal.danger);
    g.drawText((paused ? "Paused  " : "Recording  ") + formatClock(secs) + " / " + formatClock(liveMaxSec)
                   + "  |  " + recordingDeviceName,
               titleRect, juce::Justification::centredLeft, true);

    if (liveWaveArea.isEmpty())
        return;
    const auto area = liveWaveArea.toFloat();
    g.setColour(kRowBg);
    g.fillRoundedRectangle(area, 6.0f);
    const float cy = area.getCentreY();
    const float halfH = area.getHeight() * 0.5f - 4.0f;
    g.setColour(gPal.border);
    g.fillRect(area.getX() + 4.0f, cy - 0.5f, area.getWidth() - 8.0f, 1.0f);

    // The whole take so far, fitted to the width; the time axis starts at 10 s and grows.
    const int n = static_cast<int>(livePeaks.size());
    const double perSec = juce::jmax(1.0, livePeaksPerSec);
    const double span = juce::jmax(10.0, n / perSec);
    const int cols = juce::jmax(1, static_cast<int>(area.getWidth()) - 8);
    const float x0 = area.getX() + 4.0f;
    bool anySound = false;
    g.setColour(paused ? gPal.warning : gPal.danger);
    float lastX = x0;
    for (int x = 0; x < cols; ++x)
    {
        const int i0 = static_cast<int>(x * span * perSec / cols);
        if (i0 >= n)
            break;
        const int i1 = juce::jlimit(i0 + 1, n, static_cast<int>((x + 1) * span * perSec / cols));
        float m = 0.0f;
        for (int i = i0; i < i1; ++i)
            m = juce::jmax(m, livePeaks[static_cast<size_t>(i)]);
        anySound = anySound || m > 0.001f;
        // Square root of the peak: loud parts keep their shape, and a quiet source (-40 dB = 10 %)
        // still shows up instead of a flat line
        const float norm = juce::jlimit(0.0f, 1.0f, std::sqrt(m));
        const float h = juce::jmax(0.5f, norm * halfH);
        g.fillRect(x0 + static_cast<float>(x), cy - h, 1.0f, h * 2.0f);
        lastX = x0 + static_cast<float>(x) + 1.0f;
    }
    g.setColour(gPal.text.withAlpha(0.5f));  // where the recording is now
    g.fillRect(lastX, area.getY() + 3.0f, 1.0f, area.getHeight() - 6.0f);

    if (!anySound && n / perSec >= 1.0)
    {
        g.setColour(gPal.warning);
        g.setFont(juce::Font(juce::FontOptions(12.5f)));
        g.drawText(SerumFinderAudioProcessor::isCapturePlugin
                       ? "No signal: start playback, or put Serum Finder Capture on the track you hear"
                       : "No signal: play something, or pick the device you hear it on (arrow next to Record)",
                   area.reduced(10.0f, 0.0f).toNearestInt(), juce::Justification::centred, true);
    }
}

void SerumFinderAudioProcessorEditor::updateRecordingUi()
{
    if (!liveRecording)
        return;
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    const double secs = liveRecordedSeconds();
    const float peak = recentLivePeak();
    recordBtn.setButtonText("Stop  " + formatClock(secs));
    recordBtn.repaint();
    repaint(getDropZoneTitleBounds());

    if (isRecordingPaused())
    {
        setQueryInfo("Paused at " + formatClock(secs) + ". Resume to continue the same take, or Stop to search.",
                     Tone::Warning, false);
        return;
    }
    const juce::String level = peak < 0.001f
                                   ? juce::String("no sound yet")
                                   : ("level " + juce::String(juce::Decibels::gainToDecibels(peak), 0) + " dB");
    setQueryInfo("REC " + formatClock(secs) + " / " + formatClock(liveMaxSec) + " from " + recordingDeviceName
                     + " (" + level + "). Play your sound, then press Stop.",
                 peak < 0.001f ? Tone::Warning : Tone::Danger, false);
}

void SerumFinderAudioProcessorEditor::finishSystemRecording(bool keepAudio)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    if (recorder == nullptr)
        return;

    recorder->stop();
    const juce::String asyncError(recorder->getAsyncError());
    const auto samples = recorder->takeSamples();
    const int rate = recorder->getSampleRate();
    const int numCh = recorder->getNumChannels();
    recorder.reset();

    setRecordButtonRecording(false);
    endLiveRecordingView();

    if (!keepAudio)
        return;

    const int frames = (rate > 0 && numCh > 0) ? static_cast<int>(samples.size() / static_cast<size_t>(numCh)) : 0;
    if (frames == 0)
    {
        setQueryInfo(asyncError.isNotEmpty() ? asyncError : juce::String("Nothing was recorded."), Tone::Warning);
        return;
    }

    juce::AudioBuffer<float> audio(numCh, frames);
    for (int c = 0; c < numCh; ++c)
    {
        auto* dst = audio.getWritePointer(c);
        for (int f = 0; f < frames; ++f)
            dst[f] = samples[static_cast<size_t>(f) * static_cast<size_t>(numCh) + static_cast<size_t>(c)];
    }

    const bool loaded = storeAndSearchRecording(
        audio, static_cast<double>(rate),
        "The recording is silent: nothing played through " + recordingDeviceName
            + ". Pick the device you hear the sound on with the arrow next to Record (apps using ASIO or exclusive "
              "mode bypass Windows and cannot be recorded).");
    if (loaded && asyncError.isNotEmpty())
    {
        if (uiState->isSearching)
            announcer.say(asyncError);
        else
            setQueryInfo(asyncError, Tone::Warning);
    }
}

void SerumFinderAudioProcessorEditor::startCaptureRecording()
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    if (liveRecording)
        return;
    // The preview is mixed in after the recording point, but stop it anyway: it is distracting.
    audioProcessor.stopPreview(true);
    uiState->currentlyPlayingPath.clear();
    updatePlaybackIcons();

    if (!audioProcessor.startCaptureRecording())
    {
        setQueryInfo("Your DAW has not started audio for Serum Finder Capture yet. Turn the track on or start "
                     "playback once, then press Record again.",
                     Tone::Warning);
        return;
    }
    setRecordButtonRecording(true);
    beginLiveRecordingView("this track", SerumFinderAudioProcessor::kCapturePeaksPerSecond,
                           SerumFinderAudioProcessor::kCaptureMaxSeconds);
    updateRecordingUi();
}

void SerumFinderAudioProcessorEditor::finishCaptureRecording(bool keepAudio)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    audioProcessor.stopCaptureRecording();
    audioProcessor.takeCaptureStoppedByItself();
    setRecordButtonRecording(false);
    endLiveRecordingView();
    if (!keepAudio)
        return;

    juce::AudioBuffer<float> audio;
    double rate = 0.0;
    if (!audioProcessor.copyCapturedAudio(audio, rate) || audio.getNumSamples() == 0 || rate <= 0.0)
    {
        setQueryInfo("Nothing was recorded: no audio reached Serum Finder Capture. Start playback in your DAW "
                     "while recording.",
                     Tone::Warning);
        return;
    }
    storeAndSearchRecording(audio, rate,
                            "The recording is silent: nothing played through this track while recording. "
                            "Start playback (or put Serum Finder Capture on the track you hear) and record again.");
}

bool SerumFinderAudioProcessorEditor::storeAndSearchRecording(const juce::AudioBuffer<float>& audio, double sampleRate,
                                                              const juce::String& silentMessage)
{
    using Tone = SerumFinderAudioProcessor::UiState::InfoTone;
    const int numCh = audio.getNumChannels();
    const int frames = audio.getNumSamples();
    const int rate = juce::roundToInt(sampleRate);
    if (numCh <= 0 || frames <= 0 || rate <= 0)
    {
        setQueryInfo(silentMessage, Tone::Warning);
        return false;
    }

    // Trim the silence before and after the sound, so the default 2 s fragment starts on it.
    constexpr float kSilence = 0.001f;  // about -60 dBFS
    int first = -1;
    int last = -1;
    for (int f = 0; f < frames; ++f)
    {
        for (int c = 0; c < numCh; ++c)
        {
            if (std::abs(audio.getSample(c, f)) > kSilence)
            {
                if (first < 0)
                    first = f;
                last = f;
                break;
            }
        }
    }
    if (first < 0)
    {
        setQueryInfo(silentMessage, Tone::Warning);
        return false;
    }
    const int startFrame = juce::jmax(0, first - static_cast<int>(0.02 * rate));
    const int endFrame = juce::jmin(frames, last + 1 + static_cast<int>(0.15 * rate));
    const int numFrames = endFrame - startFrame;

    auto dir = BackendClient::getAppDataDir().getChildFile("Recordings");
    dir.createDirectory();
    auto file = dir.getChildFile("Recording " + juce::Time::getCurrentTime().formatted("%Y-%m-%d %H-%M-%S") + ".wav")
                    .getNonexistentSibling();

    bool written = false;
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::FileOutputStream> out(file.createOutputStream());
        if (out != nullptr && out->openedOk())
        {
            std::unique_ptr<juce::AudioFormatWriter> writer(
                wav.createWriterFor(out.get(), static_cast<double>(rate), static_cast<unsigned int>(numCh), 24, {}, 0));
            if (writer != nullptr)
            {
                out.release();  // owned by the writer now
                written = writer->writeFromAudioSampleBuffer(audio, startFrame, numFrames);
            }
        }
    }
    if (!written)
    {
        file.deleteFile();
        setQueryInfo("Could not save the recording to " + dir.getFullPathName(), Tone::Danger);
        return false;
    }

    // Keep the folder small: only the newest recordings stay.
    auto old = dir.findChildFiles(juce::File::findFiles, false, "Recording *.wav");
    if (old.size() > kKeepRecordings)
    {
        std::sort(old.begin(), old.end(), [](const juce::File& a, const juce::File& b) {
            return a.getLastModificationTime() > b.getLastModificationTime();
        });
        for (int i = kKeepRecordings; i < old.size(); ++i)
            if (old[i] != file)
                old[i].deleteFile();
    }

    loadSampleFile(file, true);
    return true;
}

void SerumFinderAudioProcessorEditor::populateLocalDefaults()
{
#if JUCE_MAC
    const juce::File sysPlugs("/Library/Audio/Plug-Ins");
    const juce::File usrPlugs = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                                    .getChildFile("Library/Audio/Plug-Ins");

    if (s1PluginEdit.isEmpty())
    {
        const juce::Array<juce::File> s1Candidates {
            sysPlugs.getChildFile("VST/Serum.vst"),
            sysPlugs.getChildFile("VST3/Serum.vst3"),
            sysPlugs.getChildFile("VST3/Xfer/Serum.vst3"),
            usrPlugs.getChildFile("VST/Serum.vst"),
            usrPlugs.getChildFile("VST3/Serum.vst3"),
            usrPlugs.getChildFile("VST3/Xfer/Serum.vst3")
        };
        for (const auto& c : s1Candidates)
        {
            if (c.exists())
            {
                s1PluginEdit.setText(c.getFullPathName(), false);
                break;
            }
        }
    }

    if (s2PluginEdit.isEmpty())
    {
        const juce::Array<juce::File> s2Candidates {
            sysPlugs.getChildFile("VST3/Serum2.vst3"),
            sysPlugs.getChildFile("VST3/Xfer/Serum2.vst3"),
            usrPlugs.getChildFile("VST3/Serum2.vst3"),
            usrPlugs.getChildFile("VST3/Xfer/Serum2.vst3")
        };
        for (const auto& c : s2Candidates)
        {
            if (c.exists())
            {
                s2PluginEdit.setText(c.getFullPathName(), false);
                break;
            }
        }
    }

    const juce::File sysPresets("/Library/Audio/Presets/Xfer Records");
    const juce::File usrPresets = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                                      .getChildFile("Library/Audio/Presets/Xfer Records");
    const juce::File docs = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);

    auto checkMacLib = [&](const juce::String& name, const juce::String& synth, const juce::String& sub) {
        const juce::Array<juce::File> dirs {
            sysPresets.getChildFile(sub).getChildFile("Presets"),
            usrPresets.getChildFile(sub).getChildFile("Presets"),
            docs.getChildFile("Xfer").getChildFile(sub).getChildFile("Presets")
        };
        for (const auto& d : dirs)
        {
            if (d.isDirectory())
            {
                addOrUpdateLibrary(name, synth, d.getFullPathName(), true);
                return;
            }
        }
    };

    checkMacLib("Serum 1 Presets", "serum1", "Serum Presets");
    checkMacLib("Serum 2 Presets", "serum2", "Serum 2 Presets");
#else
    auto progFiles = juce::File::getSpecialLocation(juce::File::globalApplicationsDirectory);
    auto commonVst3 = progFiles.getChildFile("Common Files").getChildFile("VST3");

    if (s1PluginEdit.isEmpty())
    {
        juce::Array<juce::File> s1Candidates {
            progFiles.getChildFile("VstPlugins").getChildFile("Xfer").getChildFile("Serum_x64.dll"),
            progFiles.getChildFile("VstPlugins").getChildFile("Serum_x64.dll"),
            progFiles.getChildFile("Steinberg").getChildFile("VstPlugins").getChildFile("Xfer").getChildFile("Serum_x64.dll"),
            commonVst3.getChildFile("Xfer").getChildFile("Serum.vst3"),
            commonVst3.getChildFile("Serum.vst3")
        };
        for (const auto& c : s1Candidates)
        {
            if (c.exists())
            {
                s1PluginEdit.setText(c.getFullPathName(), false);
                break;
            }
        }
    }

    if (s2PluginEdit.isEmpty())
    {
        juce::Array<juce::File> s2Candidates {
            commonVst3.getChildFile("Serum2.vst3"),
            commonVst3.getChildFile("Xfer").getChildFile("Serum2.vst3")
        };
        for (const auto& c : s2Candidates)
        {
            if (c.exists())
            {
                s2PluginEdit.setText(c.getFullPathName(), false);
                break;
            }
        }
    }

    auto docs = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    auto oneDriveDocs = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                            .getChildFile("OneDrive")
                            .getChildFile("Documents");

    auto checkDocsLib = [&](const juce::String& name, const juce::String& synth, const juce::String& sub) {
        auto d1 = docs.getChildFile("Xfer").getChildFile(sub).getChildFile("Presets");
        if (d1.isDirectory())
        {
            addOrUpdateLibrary(name, synth, d1.getFullPathName(), true);
            return;
        }
        auto d2 = oneDriveDocs.getChildFile("Xfer").getChildFile(sub).getChildFile("Presets");
        if (d2.isDirectory())
            addOrUpdateLibrary(name, synth, d2.getFullPathName(), true);
    };

    checkDocsLib("Serum 1 Presets", "serum1", "Serum Presets");
    checkDocsLib("Serum 2 Presets", "serum2", "Serum 2 Presets");
#endif
}

juce::String SerumFinderAudioProcessorEditor::LibraryEntry::accessibleTitle() const
{
    auto title = name + (synth == "serum2" ? ", Serum 2, " : ", Serum 1, ");
    if (presetCount >= 0)
        title += juce::String(presetCount) + (presetCount == 1 ? " preset" : " presets");
    else
        title += presetCount == -1 ? "counting presets" : "preset count unavailable";
    return title + (enabled ? ", enabled, " : ", disabled, ") + path;
}

void SerumFinderAudioProcessorEditor::countLibraryPresets(const LibraryEntry& entry)
{
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, path = entry.path, synth = entry.synth] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        const juce::File directory(path);
        int count = directory.isDirectory() ? 0 : -2;
        if (count == 0)
        {
            for (const auto& file : juce::RangedDirectoryIterator(directory, true, "*", juce::File::findFiles,
                                                                  juce::File::FollowSymlinks::no))
            {
                if (!aliveFlag->load(std::memory_order_relaxed))
                    return;
                if (isSupportedPresetFile(file.getFile()))
                    ++count;
            }
        }
        juce::MessageManager::callAsync([safeThis, path, synth, count] {
            if (safeThis == nullptr)
                return;
            for (auto& library : safeThis->libraries)
                if (library.path == path && library.synth == synth)
                {
                    library.presetCount = count;
                    safeThis->librariesListBox.updateContent();
                    break;
                }
        });
    });
}

void SerumFinderAudioProcessorEditor::addOrUpdateLibrary(
    const juce::String& name, const juce::String& synth, const juce::String& path, bool enabled)
{
    auto cleanPath = path.trim();
    if (cleanPath.isEmpty())
        return;

    for (auto& existing : libraries)
    {
        if (existing.path.equalsIgnoreCase(cleanPath))
            return;
    }

    LibraryEntry entry;
    entry.name = name.trim().isNotEmpty() ? name.trim() : juce::File(cleanPath).getFileName();
    entry.synth = (synth == "serum2") ? "serum2" : "serum1";
    entry.path = cleanPath;
    entry.enabled = enabled;
    libraries.add(entry);
    countLibraryPresets(entry);
    librariesListBox.updateContent();
    resized();  // the folder list is as tall as its rows
    librariesListBox.repaint();
}

void SerumFinderAudioProcessorEditor::addExistingFolderInteractive()
{
    auto startDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("Xfer");
    if (!startDir.isDirectory())
        startDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);

    fileChooser = std::make_unique<juce::FileChooser>("Add Existing Preset Folder", startDir, "*");
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Component::SafePointer<juce::Component> opener(&addLibBtn);
    fileChooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                             [safeThis, opener](const juce::FileChooser& fc) {
                                 a11y::restoreFocusAfterDismissal(opener);
                                 if (safeThis == nullptr)
                                     return;
                                 auto folder = fc.getResult();
                                 if (!folder.isDirectory())
                                     return;

                                 const bool hasSerum2Files = !folder.findChildFiles(juce::File::findFiles, true, "*.SerumPreset").isEmpty();
                                 const juce::String synth = (hasSerum2Files || folder.getFullPathName().containsIgnoreCase("Serum 2"))
                                                                ? "serum2"
                                                                : "serum1";
                                 safeThis->addOrUpdateLibrary(folder.getFileName(), synth, folder.getFullPathName(), true);
                                 safeThis->saveConfigAsync();
                             });
}

void SerumFinderAudioProcessorEditor::createNewFolderInteractive()
{
    auto startDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("Xfer");
    if (!startDir.isDirectory())
        startDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);

    fileChooser = std::make_unique<juce::FileChooser>("Choose Parent Folder for New Preset Library", startDir, "*");
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Component::SafePointer<juce::Component> opener(&createLibBtn);
    fileChooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                             [safeThis, opener](const juce::FileChooser& fc) {
                                 if (safeThis == nullptr)
                                     return;
                                 auto parentDir = fc.getResult();
                                 if (!parentDir.isDirectory())
                                 {
                                     a11y::restoreFocusAfterDismissal(opener);
                                     return;
                                 }

                                 auto* aw = new juce::AlertWindow(
                                     "Create New Preset Folder",
                                     "Folder will be created inside:\n" + parentDir.getFullPathName(),
                                     juce::MessageBoxIconType::QuestionIcon);
                                 safeThis->activeAlert = aw;
                                 aw->setDescription({});
                                 aw->addTextEditor("folderName", "Custom Serum Presets", "New folder name:");
                                 auto* nameEdit = aw->getTextEditor("folderName");
                                 nameEdit->setTitle("New folder name");
                                 nameEdit->setExplicitFocusOrder(1);
                                 aw->addComboBox("synthType", { "Serum 1 (.fxp)", "Serum 2 (.SerumPreset)" }, "Synth:");
                                 auto* synthBox = aw->getComboBoxComponent("synthType");
                                 synthBox->setTitle("Synth");
                                 synthBox->setExplicitFocusOrder(2);
                                 synthBox->setLookAndFeel(&safeThis->lookAndFeel);
                                 synthBox->addKeyListener(&safeThis->folderKeys);
                                 aw->addButton("Create", 1, juce::KeyPress(juce::KeyPress::returnKey));
                                 aw->getButton("Create")->setExplicitFocusOrder(3);
                                 aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
                                 aw->getButton("Cancel")->setExplicitFocusOrder(4);

                                 juce::Component::SafePointer<juce::AlertWindow> safeAw(aw);
                                 nameEdit->setEscapeAndReturnKeysConsumed(true);
                                 nameEdit->onReturnKey = [safeAw] { if (safeAw != nullptr) safeAw->triggerButtonClick("Create"); };
                                 nameEdit->onEscapeKey = [safeAw] { if (safeAw != nullptr) safeAw->triggerButtonClick("Cancel"); };
                                 aw->enterModalState(
                                     true,
                                     juce::ModalCallbackFunction::create([safeThis, safeAw, opener, parentDir](int result) {
                                         if (safeAw != nullptr)
                                         {
                                             auto* box = safeAw->getComboBoxComponent("synthType");
                                             if (safeThis != nullptr)
                                                 box->removeKeyListener(&safeThis->folderKeys);
                                             box->setLookAndFeel(nullptr);
                                         }
                                         a11y::restoreFocusAfterDismissal(opener);
                                         if (result != 1 || safeThis == nullptr || safeAw == nullptr)
                                             return;
                                         auto name = safeAw->getTextEditorContents("folderName").trim();
                                         if (name.isEmpty())
                                             return;
                                         auto newDir = parentDir.getChildFile(name);
                                         if (!newDir.createDirectory())
                                         {
                                             safeThis->announcer.say("Failed to create folder: " + newDir.getFullPathName());
                                             safeThis->indexStatsLabel.setText("Failed to create folder: " + newDir.getFullPathName(),
                                                                               juce::dontSendNotification);
                                             return;
                                         }
                                         const int synthIdx = safeAw->getComboBoxComponent("synthType")->getSelectedItemIndex();
                                         const juce::String synth = (synthIdx == 1) ? "serum2" : "serum1";
                                         safeThis->addOrUpdateLibrary(name, synth, newDir.getFullPathName(), true);
                                         safeThis->saveConfigAsync();
                                     }),
                                     true);
                             });
}

void SerumFinderAudioProcessorEditor::toggleLibraryEnabled(int row, bool enabled)
{
    if (row >= 0 && row < libraries.size())
    {
        libraries.getReference(row).enabled = enabled;
        librariesListBox.updateContent();
        librariesListBox.repaintRow(row);
        if (isIndexing)
            saveConfigAsync();  // the running indexer follows it before its next batch
    }
}

void SerumFinderAudioProcessorEditor::toggleLibrarySynth(int row)
{
    if (row >= 0 && row < libraries.size())
    {
        auto& item = libraries.getReference(row);
        item.synth = (item.synth == "serum2") ? "serum1" : "serum2";
        item.presetCount = -1;
        countLibraryPresets(item);
        librariesListBox.updateContent();
        resized();  // the folder list is as tall as its rows
        librariesListBox.repaint();
    }
}

void SerumFinderAudioProcessorEditor::removeLibraryAtRow(int row)
{
    if (row >= 0 && row < libraries.size())
    {
        const auto name = libraries.getReference(row).name;
        if (librariesListBox.hasKeyboardFocus(true))
            addLibBtn.grabKeyboardFocus();
        libraries.remove(row);
        librariesListBox.updateContent();
        announcer.say("Removed preset folder " + name);
        resized();  // the folder list is as tall as its rows
        librariesListBox.repaint();
        if (isIndexing)
            saveConfigAsync();  // the running indexer follows it before its next batch
    }
}

void SerumFinderAudioProcessorEditor::loadConfigAsync()
{
    if (configLoadBusy)
        return;
    configLoadBusy = true;
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        juce::var cfg;
        const bool ok = client->getConfig(cfg) && cfg.getDynamicObject() != nullptr;

        juce::MessageManager::callAsync([safeThis, cfg, ok] {
            if (safeThis == nullptr)
                return;
            safeThis->configLoadBusy = false;
            if (! ok)
                return;  // asked again with the next backend status
            safeThis->configLoaded = true;
            if (auto* obj = cfg.getDynamicObject())
            {
                auto s1p = obj->getProperty("serum1_plugin_path").toString();
                auto s2p = obj->getProperty("serum2_plugin_path").toString();
                if (s1p.isNotEmpty())
                    safeThis->s1PluginEdit.setText(s1p, false);
                if (s2p.isNotEmpty())
                    safeThis->s2PluginEdit.setText(s2p, false);

                if (auto* libs = obj->getProperty("preset_libraries").getArray())
                {
                    // Respect the saved list from config.json (do not re-add deleted defaults).
                    if (safeThis->librariesListBox.hasKeyboardFocus(true))
                        safeThis->addLibBtn.grabKeyboardFocus();
                    safeThis->libraries.clear();
                    for (const auto& item : *libs)
                    {
                        if (auto* lib = item.getDynamicObject())
                        {
                            safeThis->addOrUpdateLibrary(
                                lib->getProperty("name").toString(),
                                lib->getProperty("synth").toString(),
                                lib->getProperty("path").toString(),
                                lib->hasProperty("enabled") ? static_cast<bool>(lib->getProperty("enabled")) : true);
                        }
                    }
                    safeThis->librariesListBox.updateContent();
                    safeThis->resized();  // the folder list is as tall as its rows
                    safeThis->librariesListBox.repaint();
                }
            }
        });
    });
}

void SerumFinderAudioProcessorEditor::autoDetectPathsAsync()
{
    populateLocalDefaults();
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        juce::var detected;
        const bool ok = client->detectPaths(detected);
        juce::MessageManager::callAsync([safeThis, detected, ok] {
            if (safeThis == nullptr)
                return;
            if (auto* obj = detected.getDynamicObject(); ok && obj != nullptr)
            {
                auto s1p = obj->getProperty("serum1_plugin_path").toString();
                auto s2p = obj->getProperty("serum2_plugin_path").toString();
                if (s1p.isNotEmpty()) safeThis->s1PluginEdit.setText(s1p, false);
                if (s2p.isNotEmpty()) safeThis->s2PluginEdit.setText(s2p, false);
                if (auto* libs = obj->getProperty("preset_libraries").getArray())
                {
                    for (const auto& item : *libs)
                    {
                        if (auto* lib = item.getDynamicObject())
                        {
                            safeThis->addOrUpdateLibrary(
                                lib->getProperty("name").toString(),
                                lib->getProperty("synth").toString(),
                                lib->getProperty("path").toString(),
                                true);
                        }
                    }
                }
                safeThis->indexStatsLabel.setText("Auto-detected paths. Click Save Paths.", juce::dontSendNotification);
                safeThis->announcer.say(safeThis->indexStatsLabel.getText());
            }
            else
                safeThis->announcer.say("Auto-detect failed. Could not read paths from the backend.");
        });
    });
}

void SerumFinderAudioProcessorEditor::saveConfigAsync()
{
    if (! configLoaded)
    {
        announcer.say("Cannot save paths yet. Settings are still loading. Try again in a moment.");
        // The lists here are still defaults: saving them would overwrite the user's folders
        indexStatsLabel.setText("Still reading the settings from the backend. Try again in a moment.",
                                juce::dontSendNotification);
        loadConfigAsync();
        return;
    }

    auto* root = new juce::DynamicObject();
    root->setProperty("serum1_plugin_path", s1PluginEdit.getText().trim());
    root->setProperty("serum2_plugin_path", s2PluginEdit.getText().trim());

    juce::Array<juce::var> libs;
    for (const auto& entry : libraries)
    {
        if (entry.path.trim().isEmpty())
            continue;
        auto* l = new juce::DynamicObject();
        l->setProperty("name", entry.name);
        l->setProperty("synth", entry.synth);
        l->setProperty("path", entry.path.trim());
        l->setProperty("enabled", entry.enabled);
        libs.add(juce::var(l));
    }
    root->setProperty("preset_libraries", libs);

    juce::var payload(root);
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend, payload, saves = configSaves,
                          seq = ++configSaves->newest] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        client->ensureBackendStarted();
        juce::String err;
        const std::lock_guard<std::mutex> oneAtATime(saves->sending);
        if (seq != saves->newest.load())
            return;  // a newer save has the whole list
        const bool ok = client->saveConfig(payload, err);
        juce::MessageManager::callAsync([safeThis, ok, err, saves, seq] {
            if (safeThis == nullptr || seq != saves->newest.load())
                return;
            const juce::String message = ok ? "Saved config.json." : ("Save failed: " + err);
            safeThis->indexStatsLabel.setText(message, juce::dontSendNotification);
            safeThis->announcer.say(message);
        });
    });
}

void SerumFinderAudioProcessorEditor::startIndexingAsync()
{
    if (isIndexing)
        return;

    if (! configLoaded)
    {
        announcer.say("Cannot start indexing yet. Settings are still loading. Try again in a moment.");
        // The lists here are still defaults: saving them would overwrite the user's folders
        indexStatsLabel.setText("Still reading the settings from the backend. Try again in a moment.",
                                juce::dontSendNotification);
        loadConfigAsync();
        return;
    }

    auto* root = new juce::DynamicObject();
    root->setProperty("serum1_plugin_path", s1PluginEdit.getText().trim());
    root->setProperty("serum2_plugin_path", s2PluginEdit.getText().trim());

    juce::Array<juce::var> libs;
    for (const auto& entry : libraries)
    {
        if (entry.path.trim().isEmpty())
            continue;
        auto* l = new juce::DynamicObject();
        l->setProperty("name", entry.name);
        l->setProperty("synth", entry.synth);
        l->setProperty("path", entry.path.trim());
        l->setProperty("enabled", entry.enabled);
        libs.add(juce::var(l));
    }
    root->setProperty("preset_libraries", libs);
    juce::var payload(root);

    const bool retryFailed = retryFailedToggle.getToggleState();

    isIndexing = true;
    updateIndexButtons();
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend, payload, retryFailed, saves = configSaves,
                          seq = ++configSaves->newest] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        client->ensureBackendStarted();
        juce::String err;
        bool ok = true;
        {
            const std::lock_guard<std::mutex> oneAtATime(saves->sending);
            if (seq == saves->newest.load())  // else a newer save follows; the running indexer takes it over
                ok = client->saveConfig(payload, err);
        }
        ok = ok && client->startIndexing(retryFailed, err);
        juce::MessageManager::callAsync([safeThis, ok, err] {
            if (safeThis == nullptr)
                return;
            if (!ok)
            {
                safeThis->isIndexing = false;
                safeThis->updateIndexButtons();
                safeThis->indexStatsLabel.setText("Could not start indexing: " + err, juce::dontSendNotification);
                safeThis->announcer.say(safeThis->indexStatsLabel.getText());
                return;
            }
            ++safeThis->indexSpeechEpoch;
            if (!std::exchange(safeThis->indexRunAnnounced, true))
                safeThis->announcer.say("Indexing started.");
            safeThis->pollIndexStatusAsync();
        });
    });
}

void SerumFinderAudioProcessorEditor::stopIndexingAsync()
{
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        juce::String err;
        if (!client->stopIndexing(err))
            juce::MessageManager::callAsync([safeThis, err] {
                if (safeThis != nullptr)
                {
                    safeThis->pauseRequested = false;
                    safeThis->updateIndexButtons();
                    safeThis->announcer.say(err);
                }
            });
    });
}

void SerumFinderAudioProcessorEditor::setIndexSpeedAsync(const juce::String& speed)
{
    if (speed == indexSpeed && speedError.isEmpty())
        return;
    if (confirmedSpeed.isEmpty())
        confirmedSpeed = indexSpeed;
    indexSpeed = speed;
    speedError.clear();
    speedChangedAtMs = juce::Time::getMillisecondCounter();
    ++speedRequestSeq;
    updateSpeedUi();
    // One save at a time: parallel ones could reach the backend in the wrong order
    if (speedRequestsInFlight == 0)
        sendIndexSpeed();
}

void SerumFinderAudioProcessorEditor::sendIndexSpeed()
{
    speedRequestsInFlight = 1;
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, aliveFlag = alive, client = backend, speed = indexSpeed, seq = speedRequestSeq] {
        if (!aliveFlag->load(std::memory_order_acquire))
            return;
        client->ensureBackendStarted();
        juce::String err;
        const bool ok = client->setIndexingSpeed(speed, err);
        juce::MessageManager::callAsync([safeThis, ok, err, speed, seq] {
            if (safeThis == nullptr)
                return;
            safeThis->speedRequestsInFlight = 0;
            ++safeThis->statusSeq;  // a status asked for before this save shows the old speed
            if (ok)
                safeThis->confirmedSpeed = speed;
            if (seq != safeThis->speedRequestSeq)
            {
                safeThis->sendIndexSpeed();  // clicked again meanwhile
                return;
            }
            if (! ok)
            {
                safeThis->indexSpeed = safeThis->confirmedSpeed;
                safeThis->speedError = err;
                safeThis->announcer.say((err.isNotEmpty() ? err : juce::String("Speed change rejected"))
                                        + ". Restored indexing speed: " + speedLabel(safeThis->indexSpeed));
            }
            safeThis->updateSpeedUi();
            if (ok && safeThis->isIndexing)
                safeThis->pollIndexStatusAsync();
        });
    });
}

void SerumFinderAudioProcessorEditor::updateSpeedUi()
{
    if (speedSelector != nullptr)
        speedSelector->setSelected(indexSpeed);

    speedTitleLbl.setColour(juce::Label::textColourId, kTextMain);
    if (speedError.isNotEmpty())
    {
        speedCaptionLbl.setColour(juce::Label::textColourId, gPal.danger);
        speedCaptionLbl.setText(speedError, juce::dontSendNotification);
        return;
    }

    const auto dot = juce::String::fromUTF8("  \xc2\xb7  ");
    juce::String caption = speedShort(indexSpeed);
    const bool justChanged = juce::Time::getMillisecondCounter() - speedChangedAtMs < 8000;
    if (isIndexing && (speedRequestsInFlight > 0 || justChanged))
        caption << dot << "from the next batch";
    else if (isIndexing && indexWorkers > 0)
        caption << dot << "now " << indexWorkers << (indexWorkers == 1 ? " worker" : " workers");
    else
        caption << dot << "~" << sf::indexspeed::estimatedWorkers(indexSpeed) << " workers";
    speedCaptionLbl.setColour(juce::Label::textColourId, kTextMuted);
    speedCaptionLbl.setText(caption, juce::dontSendNotification);
    speedCaptionLbl.setTooltip(speedEffect(indexSpeed));
}

void SerumFinderAudioProcessorEditor::updateIndexButtons()
{
    if (isIndexing)
    {
        startIndexBtn.setButtonText(pauseRequested ? "Pausing..." : "Pause indexing");
        startIndexBtn.getProperties().set(sf::kRole, sf::kGhost);
        if (pauseRequested)
            moveFocusBeforeDisabling(startIndexBtn, { speedInfoBtn.get(), &settingsTabBtn });
        startIndexBtn.setEnabled(!pauseRequested);
        startIndexBtn.setTooltip("Stops after the presets that are rendering now. Resume continues from there.");
    }
    else
    {
        pauseRequested = false;
        const bool resume = indexedCount > 0 && pendingCount > 0;
        startIndexBtn.setButtonText(resume ? "Resume indexing" : "Start indexing");
        startIndexBtn.getProperties().set(sf::kRole, sf::kPrimary);
        startIndexBtn.setEnabled(true);
        startIndexBtn.setTooltip(resume ? "Continue with the " + juce::String(pendingCount) + " presets not indexed yet."
                                        : "Render and index the presets in the folders above.");
    }
    if (isIndexing)
        moveFocusBeforeDisabling(retryFailedToggle, { &startIndexBtn, speedInfoBtn.get(), &settingsTabBtn });
    retryFailedToggle.setEnabled(!isIndexing);
    startIndexBtn.repaint();
}

void SerumFinderAudioProcessorEditor::showSpeedInfo(bool shouldShow)
{
    if (!shouldShow)
    {
        // Deferred: usually called from inside the overlay's own click / key handler
        if (speedInfoOverlay == nullptr)
            return;
        juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
        juce::Component::SafePointer<SpeedInfoOverlay> safeOverlay(speedInfoOverlay.get());
        juce::MessageManager::callAsync([safeThis, safeOverlay] {
            if (safeThis != nullptr && safeOverlay != nullptr)
            {
                auto& fallback = safeThis->uiState->activeTab == 0 ? static_cast<juce::Component&>(safeThis->searchTabBtn)
                                                                  : static_cast<juce::Component&>(*safeThis->speedInfoBtn);
                safeOverlay->restoreFocus(fallback);
                safeThis->speedInfoOverlay.reset();
            }
        });
        return;
    }
    if (speedInfoOverlay == nullptr)
    {
        speedInfoOverlay = std::make_unique<SpeedInfoOverlay>(*this);
        addAndMakeVisible(*speedInfoOverlay);
    }
    speedInfoOverlay->setBounds(getLocalBounds());
    speedInfoOverlay->open();
}

// "about 12 min left" from the backend's eta_seconds (void / missing: still measuring, 0: saving)
static juce::String formatIndexEta(const juce::var& etaSeconds)
{
    if (etaSeconds.isVoid() || etaSeconds.isUndefined())
        return "estimating time left...";
    const int sec = static_cast<int>(etaSeconds);
    if (sec <= 0)
        return "almost done, saving the index...";
    if (sec < 60)
        return "less than a minute left";
    const int minutes = (sec + 59) / 60;
    if (minutes < 60)
        return "about " + juce::String(minutes) + " min left";
    const int h = minutes / 60, m = minutes % 60;
    return "about " + juce::String(h) + " h" + (m > 0 ? " " + juce::String(m) + " min" : juce::String()) + " left";
}

static juce::String indexEndMessage(const juce::Array<juce::var>* logs, int failed)
{
    bool saved = false, stopped = false;
    if (logs != nullptr)
        for (const auto& item : *logs)
        {
            const auto line = item.toString();
            if (line.startsWith("Indexer error:") || line.startsWith("Indexer stopped (exit code "))
                return line;
            saved |= line.startsWith("Index saved (");
            stopped |= line == "Stop requested by user..." || line == "Indexing stopped.";
        }
    if (!saved || stopped)
        return "Indexing stopped.";
    if (failed > 0)
        return "Indexing completed. " + juce::String(failed) + (failed == 1 ? " preset failed." : " presets failed.");
    return "Indexing completed.";
}

void SerumFinderAudioProcessorEditor::pollIndexStatusAsync()
{
    if (pollBusy->exchange(true))
        return;
    juce::Component::SafePointer<SerumFinderAudioProcessorEditor> safeThis(this);
    juce::Thread::launch([safeThis, client = backend, busy = pollBusy, seq = statusSeq, speechEpoch = indexSpeechEpoch] {
        juce::var status;
        const bool ok = client->getIndexStatus(status);
        busy->store(false);
        if (!ok)
            return;

        juce::MessageManager::callAsync([safeThis, status, seq, speechEpoch] {
            if (safeThis == nullptr)
                return;
            if (auto* obj = status.getDynamicObject())
            {
                safeThis->indexStatusLoaded = true;
                const bool wasIndexing = safeThis->isIndexing;
                bool running = static_cast<bool>(obj->getProperty("running"));
                int total = static_cast<int>(obj->getProperty("total"));
                int indexed = static_cast<int>(obj->getProperty("indexed"));
                int rendered = static_cast<int>(obj->getProperty("rendered"));
                int failed = static_cast<int>(obj->getProperty("failed"));
                int pending = static_cast<int>(obj->getProperty("pending"));
                auto cur = obj->getProperty("current_preset").toString();
                const auto* logs = obj->getProperty("logs").getArray();
                if (speechEpoch == safeThis->indexSpeechEpoch)
                {
                    const bool wasAnnounced = std::exchange(safeThis->indexRunAnnounced, running);
                    if (running && !wasAnnounced)
                        safeThis->announcer.say("Indexing started.");
                    else if (!running && wasAnnounced)
                        safeThis->announcer.say(indexEndMessage(logs, failed));
                }

                // The speed may also be changed in Setup; a click still being saved wins
                if (obj->hasProperty("speed") && safeThis->speedRequestsInFlight == 0 && seq == safeThis->statusSeq)
                {
                    safeThis->indexSpeed = sf::indexspeed::normalize(obj->getProperty("speed").toString());
                    safeThis->confirmedSpeed = safeThis->indexSpeed;
                }
                safeThis->indexWorkers = running ? static_cast<int>(obj->getProperty("workers")) : 0;
                safeThis->indexedCount = indexed;
                safeThis->pendingCount = pending;

                safeThis->isIndexing = running;
                safeThis->updateIndexButtons();
                safeThis->indexProgressValue = total > 0
                    ? juce::jlimit(0.0, 1.0, static_cast<double>(indexed + failed) / static_cast<double>(total))
                    : 0.0;

                if (running)
                {
                    // time left first: the preset name at the end may get cut off
                    safeThis->indexStatsLabel.setText(
                        "Indexing: " + formatIndexEta(obj->getProperty("eta_seconds"))
                            + "  |  Indexed: " + juce::String(indexed)
                            + " / " + juce::String(total)
                            + "  (Pending: " + juce::String(pending)
                            + ", Rendered: " + juce::String(rendered)
                            + ", Failed: " + juce::String(failed) + ")"
                            + "  |  " + cur,
                        juce::dontSendNotification);
                }
                else if (total > 0)
                {
                    juce::String details = "Pending: " + juce::String(pending);
                    if (rendered > 0)
                        details += ", Rendered: " + juce::String(rendered);
                    details += ", Failed: " + juce::String(failed);
                    safeThis->indexStatsLabel.setText(
                        "Idle  |  Indexed: " + juce::String(indexed)
                            + " / " + juce::String(total)
                            + "  (" + details + ")",
                        juce::dontSendNotification);
                }
                else
                {
                    safeThis->indexStatsLabel.setText("Idle  |  No presets indexed yet.", juce::dontSendNotification);
                }

                // Laying out 200 lines on every poll is wasted while the tab is closed
                if (logs != nullptr && safeThis->indexLogBox.isShowing())
                {
                    juce::String joined;
                    for (const auto& l : *logs)
                        joined += l.toString() + "\n";
                    if (joined != safeThis->indexLogBox.getText())
                    {
                        auto& log = safeThis->indexLogBox;
                        const auto selection = log.getHighlightedRegion();
                        const bool reading = log.hasKeyboardFocus(true);
                        log.setText(joined, false);
                        if (reading && !selection.isEmpty())
                            log.setHighlightedRegion(selection.getIntersectionWith({ 0, log.getTotalNumChars() }));
                        else if (!reading)
                            log.moveCaretToEnd();
                    }
                }

                safeThis->updateSpeedUi();
                if (wasIndexing && !running)
                    safeThis->updateBackendHealthAsync();
            }
        });
    });
}

void SerumFinderAudioProcessorEditor::browseForPath(juce::Component& opener, juce::TextEditor& target,
                                                    const juce::String& title, const juce::String& patterns, bool directory)
{
    fileChooser = std::make_unique<juce::FileChooser>(title, juce::File(target.getText()), patterns);
    juce::Component::SafePointer<juce::Component> trigger(&opener);
    juce::Component::SafePointer<juce::TextEditor> field(&target);
    const int flags = juce::FileBrowserComponent::openMode
                    | (directory ? juce::FileBrowserComponent::canSelectDirectories : juce::FileBrowserComponent::canSelectFiles);
    fileChooser->launchAsync(flags, [trigger, field](const juce::FileChooser& fc) {
        a11y::restoreFocusAfterDismissal(trigger);
        const auto res = fc.getResult();
        if (field != nullptr && res.exists())
            field->setText(res.getFullPathName(), false);
    });
}
