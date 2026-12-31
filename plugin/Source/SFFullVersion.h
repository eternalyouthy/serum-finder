#pragma once

// The notice about the full version (Synth Finder): a card over the dimmed window, in Russian or
// English. Shown by itself at most once in 24 hours per computer, and only after the plugin window
// has been open for 10 minutes and 3 searches found something (both counted since the last time).
// This file is UTF-8 (MSVC builds with /utf-8).

#include <JuceHeader.h>
#include <functional>
#include <vector>
#include "SFTheme.h"

namespace sf
{
inline const char* const kFullVersionPostUrl = "https://t.me/serumfinder/45";

// When to show it. State is in its own file, shared by every plugin instance and the desktop app
// (never in the DAW project). Message thread only.
class FullVersionSchedule
{
public:
    static constexpr juce::int64 kMinGapMs = 24LL * 60 * 60 * 1000;
    static constexpr int kMinOpenSeconds = 10 * 60;
    static constexpr int kMinSearches = 3;

    explicit FullVersionSchedule(juce::File stateFile) : file(std::move(stateFile)) {}

    static FullVersionSchedule& shared()
    {
        static FullVersionSchedule s(appDataDir().getChildFile("full_version_notice.json"));
        return s;
    }

    // Call about once a second from every visible editor. Several open windows do not count twice.
    void windowOpenTick(juce::uint32 nowMs)
    {
        const juce::uint32 delta = nowMs - lastTickMs;
        if (ticking && delta < 3000)
            unsavedMs += delta;
        ticking = true;
        lastTickMs = nowMs;
        if (unsavedMs >= 30000)
        {
            add("open_seconds", unsavedMs / 1000);
            unsavedMs %= 1000;
        }
    }

    void searchSucceeded() { add("searches", 1); }

    // Reads the file at most every 30 s (open_seconds is written no more often): an open, idle window
    // asks every second, on the message thread.
    bool isDue(juce::int64 nowMs)
    {
        const auto tick = juce::Time::getMillisecondCounter();
        if (checked && tick - lastCheckMs < 30000)
            return false;
        checked = true;
        lastCheckMs = tick;
        const auto s = load();
        const auto shown = (juce::int64) s["shown_at_ms"];
        // A time in the future means the clock was set back: do not wait for it.
        const bool gapOver = shown <= 0 || shown > nowMs || nowMs - shown >= kMinGapMs;
        return gapOver && (int) s["open_seconds"] >= kMinOpenSeconds && (int) s["searches"] >= kMinSearches;
    }

    // False when it could not be stored: then do not show, or it would come back all the time.
    bool markShown(juce::int64 nowMs)
    {
        auto s = load();
        auto* o = s.getDynamicObject();
        o->setProperty("shown_at_ms", nowMs);
        o->setProperty("open_seconds", 0);
        o->setProperty("searches", 0);
        unsavedMs = 0;
        return save(s) && (juce::int64) load()["shown_at_ms"] == nowMs;
    }

    // The language picked in the notice, else the one picked in Setup, else by the system language.
    bool useRussian() const
    {
        auto lang = load()["language"].toString();
        if (lang.isEmpty())
            lang = juce::JSON::parse(uiSettingsFile())["language"].toString();
        if (lang.isEmpty())
            lang = juce::SystemStats::getDisplayLanguage().trim().toLowerCase().substring(0, 2);
        return juce::StringArray { "ru", "uk", "be", "kk" }.contains(lang);
    }

    void saveLanguage(bool russian)
    {
        auto s = load();
        s.getDynamicObject()->setProperty("language", russian ? "ru" : "en");
        save(s);
    }

private:
    juce::var load() const
    {
        auto v = juce::JSON::parse(file);
        return v.getDynamicObject() != nullptr ? v : juce::var(new juce::DynamicObject());
    }

    bool save(const juce::var& v) const
    {
        file.getParentDirectory().createDirectory();
        return file.replaceWithText(juce::JSON::toString(v, false));
    }

    void add(const char* key, int amount)
    {
        auto s = load();
        s.getDynamicObject()->setProperty(key, juce::jmin(1000000, (int) s[key]) + amount);
        save(s);
    }

    juce::File file;
    juce::uint32 lastTickMs { 0 };
    juce::uint32 lastCheckMs { 0 };
    bool checked { false };
    int unsavedMs { 0 };
    bool ticking { false };
};

class FullVersionOverlay : public juce::Component
{
public:
    // onLanguage(russian) stores the choice; onClose must remove the overlay asynchronously
    // (it is called from inside the overlay's own handlers).
    FullVersionOverlay(std::function<Palette()> paletteFn, bool startInRussian,
                       std::function<void(bool)> onLanguageFn, std::function<void()> onCloseFn)
        : paletteOf(std::move(paletteFn)), onLanguage(std::move(onLanguageFn)), onClose(std::move(onCloseFn)),
          russian(startInRussian)
    {
        setWantsKeyboardFocus(true);
        ruBtn.setButtonText(juce::String::fromUTF8("Русский"));
        ruBtn.onClick = [this] { pickLanguage(true); };
        enBtn.onClick = [this] { pickLanguage(false); };
        moreBtn.getProperties().set(kRole, kPrimary);
        moreBtn.onClick = [this] {
            juce::URL(kFullVersionPostUrl).launchInDefaultBrowser();
            close();
        };
        closeBtn.getProperties().set(kRole, kGhost);
        closeBtn.onClick = [this] { close(); };
        for (auto* b : { &ruBtn, &enBtn, &moreBtn, &closeBtn })
            addAndMakeVisible(b);
        updateTexts();
    }

    void resized() override
    {
        auto area = cardBounds().reduced(kPad);
        auto top = area.removeFromTop(kLangH);
        ruBtn.setBounds(top.removeFromLeft(84));
        top.removeFromLeft(6);
        enBtn.setBounds(top.removeFromLeft(84));
        auto row = area.removeFromBottom(kButtonH);
        const int w = (row.getWidth() - 10) / 2;
        closeBtn.setBounds(row.removeFromLeft(w));
        moreBtn.setBounds(row.removeFromRight(w));
    }

    void paint(juce::Graphics& g) override
    {
        const auto p = paletteOf();
        g.fillAll(juce::Colours::black.withAlpha(p.dark ? 0.55f : 0.35f));
        const auto card = cardBounds();
        g.setColour(p.surface);
        g.fillRoundedRectangle(card.toFloat(), 12.0f);
        g.setColour(p.border);
        g.drawRoundedRectangle(card.toFloat(), 12.0f, 1.0f);
        layoutContent(card.reduced(kPad).withTrimmedTop(kLangH + 14), &g);
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        if (!cardBounds().contains(e.getPosition()))
            close();
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::escapeKey)
            return false;
        close();
        return true;
    }

private:
    static constexpr int kPad = 22, kLangH = 26, kButtonH = 34;

    juce::String text(const char* ru, const char* en) const { return juce::String::fromUTF8(russian ? ru : en); }

    void pickLanguage(bool ru)
    {
        russian = ru;
        updateTexts();
        resized();
        repaint();
        if (onLanguage)
            onLanguage(ru);
    }

    void updateTexts()
    {
        setTitle(text("Полная версия Synth Finder", "Synth Finder full version"));
        setDescription(text("Поиск по пресетам 17 синтезаторов: ", "Search presets from 17 synths: ")
                       + "Serum 1, Serum 2, Omnisphere, Nexus, Analog Lab, Pigments, Vital, Phase Plant, Sylenth1, "
                         "Spire, Diva, ANA 2, Hive, Bazille, ACE, Surge XT, ElectraX. "
                       + text("Более точный поиск, новый интерфейс, встроенная клавиатура и избранное. Serum Finder остаётся бесплатным.",
                              "More accurate search, new interface, built-in keyboard and favorites. Serum Finder stays free."));
        ruBtn.setTitle(text("Русский язык", "Russian"));
        enBtn.setTitle(text("Английский язык", "English"));
        moreBtn.setTitle(text("Подробнее о Synth Finder в Telegram", "Learn more about Synth Finder on Telegram"));
        closeBtn.setTitle(text("Закрыть и продолжить работу", "Close and keep working"));
        ruBtn.setToggleState(russian, juce::dontSendNotification);
        enBtn.setToggleState(!russian, juce::dontSendNotification);
        moreBtn.setButtonText(text("Подробнее об этом", "Learn more"));
        closeBtn.setButtonText(text("Продолжить работу", "Keep working"));
    }

    // Draws the content, or only measures it (g == nullptr). Returns its height.
    int layoutContent(juce::Rectangle<int> area, juce::Graphics* g) const
    {
        const auto p = paletteOf();
        const int startY = area.getY();
        const juce::Font body(juce::FontOptions(13.5f));
        const juce::Font bold(juce::FontOptions(13.5f, juce::Font::bold));

        auto paragraph = [&](juce::Rectangle<int> r, const juce::AttributedString& s) {
            juce::TextLayout layout;
            layout.createLayout(s, (float) r.getWidth());
            const int h = (int) std::ceil(layout.getHeight());
            if (g != nullptr)
                layout.draw(*g, r.withHeight(h).toFloat());
            return h;
        };
        auto plain = [](const juce::String& t, const juce::Font& f, juce::Colour c) {
            juce::AttributedString s;
            s.setWordWrap(juce::AttributedString::byWord);
            s.append(t, f, c);
            return s;
        };

        area.removeFromTop(paragraph(area, plain(text("Нравится Serum Finder?", "Enjoying Serum Finder?"),
                                                 juce::Font(juce::FontOptions(20.0f, juce::Font::bold)), p.text)));
        area.removeFromTop(6);
        area.removeFromTop(paragraph(area, plain(text("Есть полная версия, Synth Finder. Она ищет по пресетам 17 синтезаторов:",
                                                      "There is a full version, Synth Finder. It searches presets of 17 synths:"),
                                                 body, p.muted)));
        area.removeFromTop(9);

        // Synth names as small pills, always in two rows: smaller ones where the font is wider
        const juce::StringArray synths { "Serum 1-2", "Omnisphere", "Nexus", "Analog Lab", "Pigments", "Vital",
                                         "Phase Plant", "Sylenth1", "Spire", "Diva", "ANA 2", "Hive", "Bazille",
                                         "ACE", "Surge XT", "ElectraX" };
        int y = area.getY();
        auto layoutPills = [&](float fontSize, int padding, juce::Graphics* target) {
            const juce::Font font(juce::FontOptions { fontSize });
            int x = area.getX(), rows = 1;
            y = area.getY();
            for (const auto& name : synths)
            {
                const int w = (int) std::ceil(juce::GlyphArrangement::getStringWidth(font, name)) + padding;
                if (x + w > area.getRight())
                {
                    x = area.getX();
                    y += 26;
                    ++rows;
                }
                if (target != nullptr)
                {
                    const juce::Rectangle<int> pill(x, y, w, 21);
                    target->setColour(p.surfaceAlt);
                    target->fillRoundedRectangle(pill.toFloat(), 6.0f);
                    target->setColour(p.text);
                    target->setFont(font);
                    target->drawText(name, pill, juce::Justification::centred, false);
                }
                x += w + 5;
            }
            return rows;
        };
        float pillFontSize = 12.0f;
        int pillPadding = 16;
        while (layoutPills(pillFontSize, pillPadding, nullptr) > 2 && pillFontSize > 9.0f)
        {
            pillFontSize -= 0.5f;
            pillPadding = juce::jmax(8, pillPadding - 2);
        }
        if (g != nullptr)
            layoutPills(pillFontSize, pillPadding, g);
        area.setTop(y + 21 + 12);

        struct Item { juce::String head, rest; };
        const std::vector<Item> items {
            { text("Новая модель", "New model"),
              text(": ищет точнее, находит более похожие звуки", ": more accurate search, closer-sounding matches") },
            { text("Новый классный интерфейс", "Great new interface"), {} },
            { text("Встроенная клавиатура", "Built-in keyboard"),
              text(": наиграй найденный звук с ПК или по MIDI", ": play the sound you found from your PC keyboard or MIDI") },
            { text("Избранное", "Favorites"),
              text(": отмечай лучшие пресеты звёздочкой", ": star the best presets") },
        };
        for (const auto& item : items)
        {
            if (g != nullptr)
            {
                g->setColour(p.accent);
                g->fillEllipse((float) area.getX() + 2.0f, (float) area.getY() + 6.0f, 5.0f, 5.0f);
            }
            juce::AttributedString s;
            s.setWordWrap(juce::AttributedString::byWord);
            s.append(item.head, bold, p.text);
            if (item.rest.isNotEmpty())
                s.append(item.rest, body, p.text);
            area.removeFromTop(paragraph(area.withTrimmedLeft(16), s));
            area.removeFromTop(5);
        }
        area.removeFromTop(6);
        area.removeFromTop(paragraph(area, plain(text("Все подробности в нашем Telegram. Serum Finder остаётся бесплатным.",
                                                      "All the details are on our Telegram. Serum Finder stays free."),
                                                 body, p.muted)));
        return area.getY() - startY;
    }

    juce::Rectangle<int> cardBounds() const
    {
        const int w = juce::jmin(540, getWidth() - 32);
        const int h = 2 * kPad + kLangH + 14 + layoutContent({ 0, 0, w - 2 * kPad, 10000 }, nullptr) + 16 + kButtonH;
        return getLocalBounds().withSizeKeepingCentre(w, juce::jmin(h, getHeight() - 16));
    }

    void close()
    {
        if (onClose)
            onClose();
    }

    std::function<Palette()> paletteOf;
    std::function<void(bool)> onLanguage;
    std::function<void()> onClose;
    bool russian;
    juce::TextButton ruBtn, enBtn { "English" }, moreBtn, closeBtn;

    JUCE_DECLARE_NON_COPYABLE(FullVersionOverlay)
};
} // namespace sf
