#pragma once

#include <JuceHeader.h>
#include <mutex>
#include "BackendClient.h"

// Search history: the last kMaxEntries queries, each with its own copy of the query audio in
// <app data>/SerumFinder/History, so a recording, a dropped sample that was moved or deleted
// later, or a rendered preset can be searched again. Only the query is kept, not the results:
// opening an entry runs the search again. Shared by every plugin instance and the desktop app
// (history.json, guarded by an in-process mutex and an inter-process lock).
namespace sf::history
{
constexpr int kMaxEntries = 30;
// Longer sources (a whole track) keep only the searched fragment, so 30 entries stay small.
constexpr double kCopyWholeMaxSec = 30.0;

inline juce::File dir() { return BackendClient::getAppDataDir().getChildFile("History"); }
inline juce::File indexFile() { return dir().getChildFile("history.json"); }

struct Entry
{
    juce::String id;
    juce::String kind;    // "file", "recording" or "preset"
    juce::String title;   // shown in the list: sample file name / preset name
    juce::String source;  // original path (sample, recording, preset); may no longer exist
    juce::String file;    // audio file name inside dir()
    double startSec { 0.0 };  // searched fragment within the stored audio
    double endSec { 0.0 };
    juce::int64 timeMs { 0 };
    juce::String topName;  // best match of the last search, only to recognise the entry
    juce::String topSynth;
    double topScore { 0.0 };

    juce::File audioFile() const { return dir().getChildFile(file); }
};

// What a finished search reports to record().
struct Query
{
    juce::File audio;        // the file that was searched
    double durationSec { 0.0 };
    double startSec { 0.0 };
    double endSec { 0.0 };
    juce::String kind;
    juce::String title;
    juce::String source;
    juce::String entryId;    // set when `audio` is a history entry's own file
    juce::String topName;
    juce::String topSynth;
    double topScore { 0.0 };
};

namespace detail
{
inline std::mutex& mutex()
{
    static std::mutex m;
    return m;
}

inline juce::InterProcessLock& ipLock()
{
    static juce::InterProcessLock lock("SerumFinderSearchHistory");
    return lock;
}

// In-process mutex plus a cross-process lock (desktop app and DAW plugins at the same time).
// The inter-process wait is bounded: a stuck process must never freeze a search.
struct Lock
{
    std::lock_guard<std::mutex> guard { mutex() };
    bool entered { ipLock().enter(2000) };
    ~Lock()
    {
        if (entered)
            ipLock().exit();
    }
};

inline juce::var toVar(const Entry& e)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("id", e.id);
    o->setProperty("kind", e.kind);
    o->setProperty("title", e.title);
    o->setProperty("source", e.source);
    o->setProperty("file", e.file);
    o->setProperty("start_sec", e.startSec);
    o->setProperty("end_sec", e.endSec);
    o->setProperty("time_ms", e.timeMs);
    o->setProperty("top_name", e.topName);
    o->setProperty("top_synth", e.topSynth);
    o->setProperty("top_score", e.topScore);
    return juce::var(o);
}

inline Entry fromVar(const juce::var& v)
{
    Entry e;
    e.id = v["id"].toString();
    e.kind = v["kind"].toString();
    e.title = v["title"].toString();
    e.source = v["source"].toString();
    e.file = v["file"].toString();
    e.startSec = static_cast<double>(v["start_sec"]);
    e.endSec = static_cast<double>(v["end_sec"]);
    e.timeMs = static_cast<juce::int64>(v["time_ms"]);
    e.topName = v["top_name"].toString();
    e.topSynth = v["top_synth"].toString();
    e.topScore = static_cast<double>(v["top_score"]);
    return e;
}

inline juce::Array<Entry> loadUnlocked()
{
    juce::Array<Entry> out;
    auto parsed = juce::JSON::parse(indexFile());
    if (auto* arr = parsed["entries"].getArray())
    {
        for (const auto& v : *arr)
        {
            auto e = fromVar(v);
            // A plain file name only: never follow a path out of the History folder
            if (e.id.isNotEmpty() && e.file.isNotEmpty() && !e.file.containsAnyOf("/\\:")
                && e.audioFile().existsAsFile())
                out.add(e);
        }
    }
    return out;
}

inline bool saveUnlocked(const juce::Array<Entry>& entries)
{
    if (!dir().createDirectory())
        return false;
    juce::Array<juce::var> arr;
    for (const auto& e : entries)
        arr.add(toVar(e));
    auto* root = new juce::DynamicObject();
    root->setProperty("version", 1);
    root->setProperty("entries", arr);
    juce::TemporaryFile tmp(indexFile());
    if (!tmp.getFile().replaceWithText(juce::JSON::toString(juce::var(root), false)))
        return false;
    return tmp.overwriteTargetFileWithTemporary();
}

// Deletes audio files in dir() that no entry references (trimmed / removed entries, crashes).
inline void removeOrphansUnlocked(const juce::Array<Entry>& entries)
{
    juce::StringArray keep;
    for (const auto& e : entries)
        keep.add(e.file);
    for (const auto& f : dir().findChildFiles(juce::File::findFiles, false))
    {
        const auto name = f.getFileName();
        if (name == indexFile().getFileName() || name.startsWith(indexFile().getFileName()))
            continue;
        if (!keep.contains(name, true) && f.getFileExtension().isNotEmpty() && !name.startsWithChar('.'))
            f.deleteFile();
    }
}

inline bool writeFragment(const juce::File& src, const juce::File& dst, double startSec, double endSec)
{
    juce::AudioFormatManager fm;
    fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader(fm.createReaderFor(src));
    if (reader == nullptr || reader->sampleRate <= 0.0)
        return false;
    const auto start = static_cast<juce::int64>(juce::jmax(0.0, startSec) * reader->sampleRate);
    const auto end = juce::jmin(reader->lengthInSamples, static_cast<juce::int64>(endSec * reader->sampleRate));
    if (end <= start)
        return false;
    dst.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::FileOutputStream> out(dst.createOutputStream());
    if (out == nullptr || !out->openedOk())
        return false;
    std::unique_ptr<juce::AudioFormatWriter> writer(
        wav.createWriterFor(out.get(), reader->sampleRate, juce::jlimit(1u, 2u, reader->numChannels), 24, {}, 0));
    if (writer == nullptr)
        return false;
    out.release();  // owned by the writer now
    return writer->writeFromAudioReader(*reader, start, end - start);
}

inline juce::String newId()
{
    return juce::String::toHexString(juce::Time::currentTimeMillis())
           + juce::String::toHexString(juce::Random::getSystemRandom().nextInt()).paddedLeft('0', 8).substring(0, 4);
}
} // namespace detail

inline juce::Array<Entry> load()
{
    detail::Lock lock;
    return detail::loadUnlocked();
}

// Adds a finished search to the top of the history, or moves its existing entry there: the same
// history entry, or the same source file (moving the fragment or changing filters updates the
// entry instead of filling the list with copies). Call off the message thread: copies audio.
// Returns the entry id, or an empty string when nothing could be stored.
inline juce::String record(const Query& q)
{
    if (!q.audio.existsAsFile())
        return {};
    detail::Lock lock;
    auto entries = detail::loadUnlocked();

    int idx = -1;
    for (int i = 0; i < entries.size() && idx < 0; ++i)
    {
        const auto& e = entries.getReference(i);
        if (q.entryId.isNotEmpty() ? (e.id == q.entryId) : (e.audioFile() == q.audio))
            idx = i;
    }
    for (int i = 0; i < entries.size() && idx < 0; ++i)
    {
        const auto& e = entries.getReference(i);
        if (q.source.isNotEmpty() && e.kind == q.kind && juce::File(e.source) == juce::File(q.source))
            idx = i;
    }

    const bool isOwnFile = idx >= 0 && entries.getReference(idx).audioFile() == q.audio;
    Entry e = idx >= 0 ? entries.getReference(idx) : Entry {};
    if (idx < 0)
    {
        e.id = detail::newId();
        e.kind = q.kind;
        e.title = q.title;
        e.source = q.source;
    }

    if (isOwnFile)
    {
        e.startSec = q.startSec;
        e.endSec = q.endSec;
    }
    else
    {
        // Copy the audio now: the original may be moved or deleted later (or re-rendered).
        if (!dir().createDirectory())
            return {};
        const bool fragmentOnly = q.durationSec > kCopyWholeMaxSec && q.endSec > q.startSec;
        const auto ext = fragmentOnly ? juce::String(".wav") : q.audio.getFileExtension().toLowerCase();
        const auto target = dir().getChildFile(e.id + ext);
        const bool ok = fragmentOnly ? detail::writeFragment(q.audio, target, q.startSec, q.endSec)
                                     : q.audio.copyFileTo(target);
        if (!ok)
        {
            if (idx < 0)
                target.deleteFile();
            return {};
        }
        if (e.file.isNotEmpty() && e.file != target.getFileName())
            e.audioFile().deleteFile();
        e.file = target.getFileName();
        e.startSec = fragmentOnly ? 0.0 : q.startSec;
        e.endSec = fragmentOnly ? (q.endSec - q.startSec) : q.endSec;
        e.title = q.title.isNotEmpty() ? q.title : e.title;
    }

    e.timeMs = juce::Time::currentTimeMillis();
    e.topName = q.topName;
    e.topSynth = q.topSynth;
    e.topScore = q.topScore;

    if (idx >= 0)
        entries.remove(idx);
    entries.insert(0, e);
    while (entries.size() > kMaxEntries)
        entries.removeLast();
    detail::saveUnlocked(entries);
    detail::removeOrphansUnlocked(entries);
    return e.id;
}

inline void remove(const juce::String& id)
{
    detail::Lock lock;
    auto entries = detail::loadUnlocked();
    for (int i = entries.size(); --i >= 0;)
        if (entries.getReference(i).id == id)
            entries.remove(i);
    detail::saveUnlocked(entries);
    detail::removeOrphansUnlocked(entries);
}

inline void clear()
{
    detail::Lock lock;
    juce::Array<Entry> none;
    detail::saveUnlocked(none);
    detail::removeOrphansUnlocked(none);
}

// "Today 11:58", "Yesterday 09:12", "9 Dec 11:58"
inline juce::String formatWhen(juce::int64 timeMs)
{
    const juce::Time t(timeMs);
    const auto now = juce::Time::getCurrentTime();
    const juce::Time today(now.getYear(), now.getMonth(), now.getDayOfMonth(), 0, 0);
    const auto hm = t.formatted("%H:%M");
    if (t >= today)
        return "Today " + hm;
    if (t >= today - juce::RelativeTime::days(1))
        return "Yesterday " + hm;
    return juce::String(t.getDayOfMonth()) + " " + t.getMonthName(true) + " " + hm;
}
} // namespace sf::history
