// SerumFinderSetup.exe: three-step installer.
//   1. Setup    - Serum plugin paths, preset folders, VST3 destination
//   2. Install  - copies the VST3 (+ AU) and the desktop app, then indexes every preset (progress, pause/resume)
//   3. Done     - how to open the plugin in your DAW or as a desktop app
// The window refuses to close silently while indexing: the plugin can only find presets
// that are already indexed, so leaving early is a common reason for "it finds nothing".

#include <JuceHeader.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>
#include "../Source/SFTheme.h"
#include "../Source/SFLogo.h"
#include "../Source/SFAbout.h"
#include "../Source/SFIndexSpeed.h"
#include "A11y/A11yKeys.h"
#include "A11y/PopupKeys.h"
#include "A11y/AccessibleToggleButton.h"
#include "A11y/FocusRestore.h"
#include "A11y/ScreenReaderAnnouncer.h"
#include "SetupI18n.h"

#if JUCE_WINDOWS
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <shellapi.h>
 #include <shlobj.h>
 #include <restartmanager.h>
#elif JUCE_MAC
 #include <CoreGraphics/CGEventSource.h>
#elif JUCE_LINUX
 #include <X11/keysym.h>
#endif

namespace
{
juce::String u8(const char* text) { return juce::String(juce::CharPointer_UTF8(text)); }
using sfi18n::tr;
using sfi18n::trf;
using sfi18n::trMessage;

juce::String withThousands(int n)
{
    // 15,454 in English, 15 454 (no-break space) in Russian
    const auto sep = sfi18n::isRussian() ? juce::String::fromUTF8("\xc2\xa0") : juce::String(",");
    auto s = juce::String(n);
    for (int i = s.length() - 3; i > 0; i -= 3)
        s = s.substring(0, i) + sep + s.substring(i);
    return s;
}

// "45 min" / "5 h 36 min" (Russian: "45 мин" / "5 ч 36 мин")
juce::String formatMinutes(int minutes)
{
    minutes = juce::jmax(1, minutes);
    if (minutes < 90)
        return sfi18n::trf("{0} min", { juce::String(minutes) });
    return sfi18n::trf("{0} h {1} min", { juce::String(minutes / 60), juce::String(minutes % 60) });
}

// Instrument + capture effect ("Serum Finder Capture": mixer insert / master bus). Both are
// installed, updated and removed together.
const juce::StringArray kPluginBundleNames { "Serum Finder.vst3", "Serum Finder Capture.vst3" };
const juce::StringArray kAuBundleNames { "Serum Finder.component", "Serum Finder Capture.component" };
// Everything in the payload that is unpacked to a staging folder and swapped in as a whole.
const juce::StringArray kPayloadBundleNames { "Serum Finder.vst3", "Serum Finder Capture.vst3",
                                              "Serum Finder.component", "Serum Finder Capture.component",
                                              "Serum Finder.app" };
const juce::StringArray kLegacyBundleNames { "Serum Finder FX.vst3" };  // removed effect, cleaned up on install

struct PresetFolder
{
    juce::String name;
    juce::String synth { "serum1" };  // "serum1" (.fxp) or "serum2" (.SerumPreset)
    juce::String path;
    int presetCount { -1 };  // all presets
    int serum1Count { 0 }, serum2Count { 0 };
    bool enabled { true };  // kept from an existing config.json
};

// The plugin's Standalone build, installed as a desktop app next to the DAW plugin.
#if JUCE_MAC
const juce::String kDesktopAppName { "Serum Finder.app" };
#elif JUCE_WINDOWS
const juce::String kDesktopAppName { "Serum Finder.exe" };
#else
const juce::String kDesktopAppName { "Serum Finder" };  // plain ELF executable
#endif

struct DetectedEnv
{
    juce::File projectRoot;
    juce::File synthVst3;
    juce::File synthAu;
    juce::File captureVst3;  // "Serum Finder Capture.vst3"; may be missing in old dev builds
    juce::File captureAu;
    juce::File desktopApp;  // Standalone build: "Serum Finder.exe" / "Serum Finder.app"; may be missing
#if JUCE_MAC
    juce::String defaultVst3Dir { "/Library/Audio/Plug-Ins/VST3" };
#elif JUCE_WINDOWS
    juce::String defaultVst3Dir { "C:\\Program Files\\Common Files\\VST3" };
#else
    // Per-user VST3 folder every Linux DAW scans (Bitwig, Reaper, Ardour, Renoise, ...)
    juce::String defaultVst3Dir { juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".vst3").getFullPathName() };
#endif
    juce::String s1Plugin;
    juce::String s2Plugin;
    juce::Array<PresetFolder> folders;
    juce::String extractError;
};

bool isRepoRoot(const juce::File& dir)
{
    return dir.getChildFile("server.py").existsAsFile()
        && dir.getChildFile("src/indexer.py").existsAsFile()
        && dir.getChildFile("models/timbre_encoder_v3.onnx").existsAsFile();
}

juce::File appDataDir()
{
    auto base = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
#if JUCE_MAC
    base = base.getChildFile("Application Support");
#endif
    return base.getChildFile("SerumFinder");
}

juce::File getStandaloneRoot()
{
#if JUCE_WINDOWS
    wchar_t buf[32768];
    const DWORD cap = (DWORD) (sizeof(buf) / sizeof(buf[0]));
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, cap);
    if (n > 0 && n < cap)
        return juce::File(juce::String(buf)).getChildFile("SerumFinder");
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getSiblingFile("Local")
        .getChildFile("SerumFinder");
#elif JUCE_MAC
    return appDataDir();
#else
    // $XDG_DATA_HOME/SerumFinder (~/.local/share/SerumFinder): backend, models, venv, desktop app.
    // backend.json and server.log stay in ~/.config/SerumFinder, where server.py and the plugin look.
    const auto xdgData = juce::SystemStats::getEnvironmentVariable("XDG_DATA_HOME", {});
    const auto base = juce::File::isAbsolutePath(xdgData)
        ? juce::File(xdgData)
        : juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".local/share");
    return base.getChildFile("SerumFinder");
#endif
}

juce::File getVenvPython(const juce::File& projectRoot)
{
#if JUCE_WINDOWS
    return projectRoot.getChildFile(".venv/Scripts/python.exe");
#else
    auto py3 = projectRoot.getChildFile(".venv/bin/python3");
    if (py3.existsAsFile())
        return py3;
    return projectRoot.getChildFile(".venv/bin/python");
#endif
}

#if JUCE_MAC
void fixBundlePermissions(const juce::File& bundleDir)
{
    auto macOsDir = bundleDir.getChildFile("Contents/MacOS");
    if (!macOsDir.isDirectory())
        return;
    for (const auto& f : macOsDir.findChildFiles(juce::File::findFiles, true))
        f.setExecutePermission(true);
}
#elif ! JUCE_WINDOWS
// juce::ZipFile does not restore the executable bit: the .so in a VST3 bundle and the desktop app need it.
void fixBundlePermissions(const juce::File& bundleDir)
{
    if (bundleDir.existsAsFile())
    {
        bundleDir.setExecutePermission(true);
        return;
    }
    auto binDir = bundleDir.getChildFile("Contents/x86_64-linux");
    if (!binDir.isDirectory())
        return;
    for (const auto& f : binDir.findChildFiles(juce::File::findFiles, true))
        f.setExecutePermission(true);
}
#endif

bool extractPayloadFromZip(juce::ZipFile& zip, const juce::File& targetDir, juce::String& outError)
{
    if (zip.getNumEntries() <= 0)
    {
        outError = "Embedded installer payload archive is empty or corrupted.";
        return false;
    }

    juce::String embeddedVersion;
    const int verIdx = zip.getIndexOfFileName("payload_version.txt");
    if (verIdx >= 0)
    {
        if (std::unique_ptr<juce::InputStream> s(zip.createStreamForEntry(verIdx)); s != nullptr)
            embeddedVersion = s->readEntireStreamAsString().trim();
    }

    // Bundle the entry belongs to ("Serum Finder Capture.vst3", ...), empty for loose files.
    auto bundleOfEntry = [](const juce::String& filename) -> juce::String {
        for (const auto& b : kPayloadBundleNames)
            if (filename.startsWith(b + "/") || filename.startsWith(b + "\\"))
                return b;
        return {};
    };

    juce::StringArray zipBundles;
    bool zipHasApp = false;
    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        if (const auto* e = zip.getEntry(i); e != nullptr)
        {
            if (const auto b = bundleOfEntry(e->filename); b.isNotEmpty())
                zipBundles.addIfNotAlreadyThere(b);
            // Exact name or bundle folder: on Linux the app is "Serum Finder", a prefix of every bundle name.
            zipHasApp = zipHasApp || e->filename == kDesktopAppName || e->filename.startsWith(kDesktopAppName + "/");
        }
    }

    const auto installedVersionFile = targetDir.getChildFile("payload_version.txt");
    bool alreadyUpToDate = embeddedVersion.isNotEmpty()
        && installedVersionFile.existsAsFile()
        && installedVersionFile.loadFileAsString().trim() == embeddedVersion
        && isRepoRoot(targetDir)
        && targetDir.getChildFile("Serum Finder.vst3").isDirectory()
        && (!zipHasApp || targetDir.getChildFile(kDesktopAppName).exists());
    for (const auto& b : zipBundles)
        alreadyUpToDate = alreadyUpToDate && targetDir.getChildFile(b).isDirectory();
    if (alreadyUpToDate)
    {
#if ! JUCE_WINDOWS
        for (const auto& b : zipBundles)
            fixBundlePermissions(targetDir.getChildFile(b));
 #if ! JUCE_MAC
        fixBundlePermissions(targetDir.getChildFile(kDesktopAppName));
 #endif
#endif
        return true;
    }

    if (!targetDir.createDirectory())
    {
        outError = "Could not create standalone folder: " + targetDir.getFullPathName();
        return false;
    }

    // Stage plugin bundles separately so an interrupted unpack never deletes an existing one.
    auto stageDir = targetDir.getChildFile(".payload_stage");
    if (stageDir.exists())
        stageDir.deleteRecursively();
    if (!stageDir.createDirectory())
    {
        outError = "Could not create staging folder in " + targetDir.getFullPathName();
        return false;
    }

    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        if (i == verIdx)
            continue;  // written last only after everything else succeeded
        const auto* entry = zip.getEntry(i);
        const bool isBundleEntry = entry != nullptr && bundleOfEntry(entry->filename).isNotEmpty();
#if ! JUCE_WINDOWS
        // Written over in place, a file a running backend has mapped (or a signed macOS binary)
        // breaks that process. Removing the name first leaves the old copy to whoever has it open.
        if (entry != nullptr && ! isBundleEntry)
        {
            const auto old = targetDir.getChildFile(entry->filename);
            if (old.existsAsFile() || old.isSymbolicLink())
                old.deleteFile();
        }
#endif
        const auto resUnpack = zip.uncompressEntry(i, isBundleEntry ? stageDir : targetDir, true);
        if (resUnpack.failed())
        {
            stageDir.deleteRecursively();
            outError = "Failed to extract installer files ("
                + (entry != nullptr ? entry->filename : juce::String(i)) + "): " + resUnpack.getErrorMessage();
            return false;
        }
    }

    // Antivirus and Explorer hold freshly written folders for a moment: try again for ~3 s.
    auto moveWithRetry = [](const juce::File& from, const juce::File& to, juce::String& why) -> bool {
        for (int i = 0; i < 12; ++i)
        {
            if (i > 0)
                juce::Thread::sleep(250);
#if JUCE_WINDOWS
            if (MoveFileExW(from.getFullPathName().toWideCharPointer(), to.getFullPathName().toWideCharPointer(), 0))
                return true;
            why = "Windows error " + juce::String((int) GetLastError());
#else
            if (from.moveFileTo(to))
                return true;
            why = "error " + juce::String(errno);
#endif
        }
        return false;
    };

    auto swapStagedBundle = [&](const juce::String& bundleName) -> bool {
        auto staged = stageDir.getChildFile(bundleName);
        if (!staged.exists())
            return true;
#if ! JUCE_WINDOWS
        fixBundlePermissions(staged);
#endif
        auto live = targetDir.getChildFile(bundleName);
        auto bak = targetDir.getChildFile(bundleName + ".__bak");
        if (bak.exists())
            bak.deleteRecursively();
        const bool hadOld = live.exists();
        juce::String why, ignored;
        if (hadOld && !moveWithRetry(live, bak, why))
        {
            outError = "Could not replace " + live.getFullPathName() + " (" + why + "; the file may be in use).";
            return false;
        }
        if (!moveWithRetry(staged, live, why))
        {
            if (hadOld)
                moveWithRetry(bak, live, ignored);
            outError = "Could not finalize extracted bundle " + bundleName + " in " + targetDir.getFullPathName()
                     + " (" + why + ").";
            return false;
        }
        if (bak.exists())
            bak.deleteRecursively();
        return true;
    };

    for (const auto& b : kPayloadBundleNames)
    {
        if (!swapStagedBundle(b))
        {
            stageDir.deleteRecursively();
            return false;
        }
    }
    stageDir.deleteRecursively();
#if ! JUCE_WINDOWS && ! JUCE_MAC
    fixBundlePermissions(targetDir.getChildFile(kDesktopAppName));
#endif

    if (verIdx >= 0)
    {
        const auto resVer = zip.uncompressEntry(verIdx, targetDir, true);
        if (resVer.failed())
        {
            outError = "Failed to write payload version marker: " + resVer.getErrorMessage();
            return false;
        }
    }
    return true;
}

bool extractEmbeddedPayloadIfNeeded(const juce::File& targetDir, juce::String& outError)
{
#if JUCE_WINDOWS
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(101), MAKEINTRESOURCEW(10));  // RT_RCDATA
    if (res == nullptr)
        return false;
    const DWORD size = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    const void* raw = (loaded != nullptr) ? LockResource(loaded) : nullptr;
    if (raw == nullptr || size == 0)
    {
        outError = "Embedded installer payload resource could not be loaded.";
        return false;
    }

    juce::MemoryInputStream memStream(raw, (size_t) size, false);
    juce::ZipFile zip(memStream);
    return extractPayloadFromZip(zip, targetDir, outError);
#elif JUCE_MAC
    auto resZip = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                      .getParentDirectory()
                      .getSiblingFile("Resources")
                      .getChildFile("payload.zip");
    if (!resZip.existsAsFile())
        return false;
    juce::ZipFile zip(resZip);
    return extractPayloadFromZip(zip, targetDir, outError);
#else
    // Linux: the tarball ships payload.zip next to the SerumFinderSetup executable.
    auto resZip = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                      .getParentDirectory()
                      .getChildFile("payload.zip");
    if (!resZip.existsAsFile())
        return false;
    juce::ZipFile zip(resZip);
    return extractPayloadFromZip(zip, targetDir, outError);
#endif
}

juce::File findProjectRoot(juce::String& outExtractError)
{
    // Always the normal install folder, from the embedded payload, also when this Setup runs from
    // a source checkout (the local test build in the project root, plugin/build). Installing
    // "onto" the checkout made the installed plugin use the checkout's backend and index.
    // Developers who want that ask for it: SerumFinderSetup --dev-root.
    if (juce::JUCEApplicationBase::getCommandLineParameterArray().contains("--dev-root"))
    {
        auto dir = juce::File::getSpecialLocation(juce::File::currentExecutableFile).getParentDirectory();
        for (int i = 0; i < 8; ++i)
        {
            if (isRepoRoot(dir))
                return dir;
            auto parent = dir.getParentDirectory();
            if (parent == dir)
                break;
            dir = parent;
        }
        auto cwd = juce::File::getCurrentWorkingDirectory();
        if (isRepoRoot(cwd))
            return cwd;
    }

    auto standalone = getStandaloneRoot();
    extractEmbeddedPayloadIfNeeded(standalone, outExtractError);
    return standalone;
}

// The indexer picks the synth per file (.fxp -> Serum 1, .SerumPreset -> Serum 2), whatever the folder
void countPresets(PresetFolder& f)
{
    juce::File dir(f.path);
    if (!dir.isDirectory())
    {
        f.presetCount = -1;
        f.serum1Count = f.serum2Count = 0;
        return;
    }
    f.serum1Count = (int) dir.findChildFiles(juce::File::findFiles, true, "*.fxp", juce::File::FollowSymlinks::no).size();
    f.serum2Count = (int) dir.findChildFiles(juce::File::findFiles, true, "*.SerumPreset", juce::File::FollowSymlinks::no).size();
    f.presetCount = f.serum1Count + f.serum2Count;
    f.synth = f.serum2Count > f.serum1Count ? "serum2" : "serum1";
}

juce::File findDocsSubdir(const juce::String& relative)
{
    auto docs = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(relative);
    if (docs.isDirectory())
        return docs;
    auto od = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                  .getChildFile("OneDrive").getChildFile("Documents").getChildFile(relative);
    return od.isDirectory() ? od : juce::File();
}

DetectedEnv detectEnvironment()
{
    DetectedEnv env;
    env.projectRoot = findProjectRoot(env.extractError);

    auto localDir = juce::File::getSpecialLocation(juce::File::currentExecutableFile).getParentDirectory();
#if JUCE_MAC
    for (const auto& c : { env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/Release/VST3/Serum Finder.vst3"),
                           env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/VST3/Serum Finder.vst3"),
                           env.projectRoot.getChildFile("plugin/build/SerumFinder_artefacts/Release/VST3/Serum Finder.vst3"),
                           env.projectRoot.getChildFile("Serum Finder.vst3"),
                           localDir.getChildFile("Serum Finder.vst3") })
        if (c.exists()) { env.synthVst3 = c; break; }

    for (const auto& c : { env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/Release/AU/Serum Finder.component"),
                           env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/AU/Serum Finder.component"),
                           env.projectRoot.getChildFile("plugin/build/SerumFinder_artefacts/Release/AU/Serum Finder.component"),
                           env.projectRoot.getChildFile("Serum Finder.component"),
                           localDir.getChildFile("Serum Finder.component") })
        if (c.exists()) { env.synthAu = c; break; }

    for (const auto& c : { env.projectRoot.getChildFile("plugin/build-macos/SerumFinderCapture_artefacts/Release/VST3/Serum Finder Capture.vst3"),
                           env.projectRoot.getChildFile("plugin/build-macos/SerumFinderCapture_artefacts/VST3/Serum Finder Capture.vst3"),
                           env.projectRoot.getChildFile("plugin/build/SerumFinderCapture_artefacts/Release/VST3/Serum Finder Capture.vst3"),
                           env.projectRoot.getChildFile("Serum Finder Capture.vst3"),
                           localDir.getChildFile("Serum Finder Capture.vst3") })
        if (c.exists()) { env.captureVst3 = c; break; }

    for (const auto& c : { env.projectRoot.getChildFile("plugin/build-macos/SerumFinderCapture_artefacts/Release/AU/Serum Finder Capture.component"),
                           env.projectRoot.getChildFile("plugin/build-macos/SerumFinderCapture_artefacts/AU/Serum Finder Capture.component"),
                           env.projectRoot.getChildFile("plugin/build/SerumFinderCapture_artefacts/Release/AU/Serum Finder Capture.component"),
                           env.projectRoot.getChildFile("Serum Finder Capture.component"),
                           localDir.getChildFile("Serum Finder Capture.component") })
        if (c.exists()) { env.captureAu = c; break; }

    for (const auto& c : { env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/Release/Standalone/Serum Finder.app"),
                           env.projectRoot.getChildFile("plugin/build-macos/SerumFinder_artefacts/Standalone/Serum Finder.app"),
                           env.projectRoot.getChildFile("plugin/build/SerumFinder_artefacts/Release/Standalone/Serum Finder.app"),
                           env.projectRoot.getChildFile("Serum Finder.app") })
        if (c.isDirectory()) { env.desktopApp = c; break; }

    const juce::File sysPlugs("/Library/Audio/Plug-Ins");
    const juce::File usrPlugs = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                                    .getChildFile("Library/Audio/Plug-Ins");
    env.defaultVst3Dir = sysPlugs.getChildFile("VST3").getFullPathName();

    for (const auto& c : { sysPlugs.getChildFile("VST/Serum.vst"),
                           sysPlugs.getChildFile("VST3/Serum.vst3"),
                           sysPlugs.getChildFile("VST3/Xfer/Serum.vst3"),
                           usrPlugs.getChildFile("VST/Serum.vst"),
                           usrPlugs.getChildFile("VST3/Serum.vst3"),
                           usrPlugs.getChildFile("VST3/Xfer/Serum.vst3") })
        if (c.exists()) { env.s1Plugin = c.getFullPathName(); break; }

    for (const auto& c : { sysPlugs.getChildFile("VST3/Serum2.vst3"),
                           sysPlugs.getChildFile("VST3/Xfer/Serum2.vst3"),
                           usrPlugs.getChildFile("VST3/Serum2.vst3"),
                           usrPlugs.getChildFile("VST3/Xfer/Serum2.vst3") })
        if (c.exists()) { env.s2Plugin = c.getFullPathName(); break; }

    const juce::File sysPresets("/Library/Audio/Presets/Xfer Records");
    const juce::File usrPresets = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                                      .getChildFile("Library/Audio/Presets/Xfer Records");
    auto findMacPresets = [&](const juce::String& sub) -> juce::File {
        for (const auto& d : { sysPresets.getChildFile(sub).getChildFile("Presets"),
                               usrPresets.getChildFile(sub).getChildFile("Presets"),
                               findDocsSubdir("Xfer/" + sub + "/Presets") })
            if (d.isDirectory())
                return d;
        return {};
    };
    if (auto d = findMacPresets("Serum Presets"); d.isDirectory())
        env.folders.add({ "Serum 1 Presets", "serum1", d.getFullPathName() });
    if (auto d = findMacPresets("Serum 2 Presets"); d.isDirectory())
        env.folders.add({ "Serum 2 Presets", "serum2", d.getFullPathName() });
#elif ! JUCE_WINDOWS
    // Linux. Serum has no native Linux build: it runs through yabridge (Wine), which puts Linux
    // VST3 wrappers in ~/.vst3/yabridge. Presets live in the Wine prefix's Documents folder.
    auto firstExisting = [](std::initializer_list<juce::File> cands) -> juce::File {
        for (const auto& c : cands)
            if (c.exists())
                return c;
        return {};
    };
    for (const auto* build : { "plugin/build-linux", "plugin/build" })
    {
        auto artefacts = env.projectRoot.getChildFile(build);
        if (! env.synthVst3.exists())
            env.synthVst3 = firstExisting({ artefacts.getChildFile("SerumFinder_artefacts/Release/VST3/Serum Finder.vst3"),
                                            artefacts.getChildFile("SerumFinder_artefacts/VST3/Serum Finder.vst3") });
        if (! env.captureVst3.exists())
            env.captureVst3 = firstExisting({ artefacts.getChildFile("SerumFinderCapture_artefacts/Release/VST3/Serum Finder Capture.vst3"),
                                              artefacts.getChildFile("SerumFinderCapture_artefacts/VST3/Serum Finder Capture.vst3") });
        if (! env.desktopApp.existsAsFile())
            env.desktopApp = firstExisting({ artefacts.getChildFile("SerumFinder_artefacts/Release/Standalone/Serum Finder"),
                                             artefacts.getChildFile("SerumFinder_artefacts/Standalone/Serum Finder") });
    }
    if (! env.synthVst3.exists())
        env.synthVst3 = firstExisting({ env.projectRoot.getChildFile("Serum Finder.vst3"), localDir.getChildFile("Serum Finder.vst3") });
    if (! env.captureVst3.exists())
        env.captureVst3 = firstExisting({ env.projectRoot.getChildFile("Serum Finder Capture.vst3"), localDir.getChildFile("Serum Finder Capture.vst3") });
    if (! env.desktopApp.existsAsFile())
        env.desktopApp = firstExisting({ env.projectRoot.getChildFile(kDesktopAppName) });
    if (! env.synthVst3.exists())  // keep a path for the "Plugin build not found" message
        env.synthVst3 = localDir.getChildFile("Serum Finder.vst3");

    const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);
    const juce::File userVst3 = home.getChildFile(".vst3");
    const juce::File userVst2 = home.getChildFile(".vst");
    juce::Array<juce::File> vst3Roots { userVst3.getChildFile("yabridge"), userVst3,
                                        juce::File("/usr/local/lib/vst3"), juce::File("/usr/lib/vst3") };

    for (const auto& root : vst3Roots)
    {
        if (env.s1Plugin.isEmpty())
            if (auto c = firstExisting({ root.getChildFile("Serum.vst3"), root.getChildFile("Xfer/Serum.vst3"),
                                         root.getChildFile("Xfer Records/Serum.vst3") }); c.exists())
                env.s1Plugin = c.getFullPathName();
        if (env.s2Plugin.isEmpty())
            if (auto c = firstExisting({ root.getChildFile("Serum2.vst3"), root.getChildFile("Xfer/Serum2.vst3"),
                                         root.getChildFile("Xfer Records/Serum2.vst3") }); c.exists())
                env.s2Plugin = c.getFullPathName();
    }
    if (env.s1Plugin.isEmpty())
        if (auto c = firstExisting({ userVst2.getChildFile("yabridge/Serum_x64.so"), userVst2.getChildFile("yabridge/Xfer/Serum_x64.so"),
                                     userVst2.getChildFile("Serum_x64.so") }); c.exists())
            env.s1Plugin = c.getFullPathName();

    // ~/Documents, then the Documents folder of every user in the Wine prefix ($WINEPREFIX or ~/.wine).
    juce::Array<juce::File> docsRoots { juce::File::getSpecialLocation(juce::File::userDocumentsDirectory), home.getChildFile("Documents") };
    const auto winePrefixEnv = juce::SystemStats::getEnvironmentVariable("WINEPREFIX", {});
    for (const auto& prefix : { juce::File::isAbsolutePath(winePrefixEnv) ? juce::File(winePrefixEnv) : juce::File(),
                                home.getChildFile(".wine") })
    {
        auto users = prefix.getChildFile("drive_c/users");
        if (prefix == juce::File() || ! users.isDirectory())
            continue;
        for (const auto& u : users.findChildFiles(juce::File::findDirectories, false))
        {
            docsRoots.add(u.getChildFile("Documents"));
            docsRoots.add(u.getChildFile("My Documents"));
        }
    }
    auto findLinuxPresets = [&](const juce::String& sub) -> juce::File {
        for (const auto& docs : docsRoots)
            if (auto d = docs.getChildFile("Xfer").getChildFile(sub).getChildFile("Presets"); d.isDirectory())
                return d;
        return {};
    };
    if (auto d = findLinuxPresets("Serum Presets"); d.isDirectory())
        env.folders.add({ "Serum 1 Presets", "serum1", d.getFullPathName() });
    if (auto d = findLinuxPresets("Serum 2 Presets"); d.isDirectory())
        env.folders.add({ "Serum 2 Presets", "serum2", d.getFullPathName() });
#else
    auto synthInBuild = env.projectRoot.getChildFile("plugin/build/SerumFinder_artefacts/Release/VST3/Serum Finder.vst3");
    auto synthInRoot = env.projectRoot.getChildFile("Serum Finder.vst3");
    auto synthInLocal = localDir.getChildFile("Serum Finder.vst3");
    env.synthVst3 = synthInBuild.exists() ? synthInBuild
                  : (synthInRoot.exists() ? synthInRoot : synthInLocal);
    for (const auto& c : { env.projectRoot.getChildFile("plugin/build/SerumFinderCapture_artefacts/Release/VST3/Serum Finder Capture.vst3"),
                           env.projectRoot.getChildFile("Serum Finder Capture.vst3"),
                           localDir.getChildFile("Serum Finder Capture.vst3") })
        if (c.exists()) { env.captureVst3 = c; break; }
    // Built app in a dev checkout; "Serum Finder.exe" in the root comes from the unpacked payload.
    for (const auto& c : { env.projectRoot.getChildFile("plugin/build/SerumFinder_artefacts/Release/Standalone/Serum Finder.exe"),
                           env.projectRoot.getChildFile("Serum Finder.exe") })
        if (c.existsAsFile()) { env.desktopApp = c; break; }

    auto progFiles = juce::File::getSpecialLocation(juce::File::globalApplicationsDirectory);
    auto commonVst3 = progFiles.getChildFile("Common Files").getChildFile("VST3");
    if (commonVst3.exists())
        env.defaultVst3Dir = commonVst3.getFullPathName();

    for (const auto& c : { progFiles.getChildFile("VstPlugins/Xfer/Serum_x64.dll"),
                           progFiles.getChildFile("VstPlugins/Serum_x64.dll"),
                           progFiles.getChildFile("Steinberg/VstPlugins/Xfer/Serum_x64.dll"),
                           progFiles.getChildFile("Steinberg/VstPlugins/Serum_x64.dll"),
                           commonVst3.getChildFile("Xfer/Serum.vst3"),
                           commonVst3.getChildFile("Serum.vst3") })
        if (c.exists()) { env.s1Plugin = c.getFullPathName(); break; }

    for (const auto& c : { commonVst3.getChildFile("Serum2.vst3"), commonVst3.getChildFile("Xfer/Serum2.vst3") })
        if (c.exists()) { env.s2Plugin = c.getFullPathName(); break; }

    if (auto d = findDocsSubdir("Xfer/Serum Presets/Presets"); d.isDirectory())
        env.folders.add({ "Serum 1 Presets", "serum1", d.getFullPathName() });
    if (auto d = findDocsSubdir("Xfer/Serum 2 Presets/Presets"); d.isDirectory())
        env.folders.add({ "Serum 2 Presets", "serum2", d.getFullPathName() });
#endif
    return env;
}

// Settings from an earlier install win over auto-detection, so re-running setup keeps the user's folders.
void mergeExistingConfig(DetectedEnv& env)
{
    auto v = juce::JSON::parse(env.projectRoot.getChildFile("config.json"));
    auto* obj = v.getDynamicObject();
    if (obj == nullptr)
        return;
    if (auto s = obj->getProperty("serum1_plugin_path").toString(); s.isNotEmpty() && juce::File(s).exists())
        env.s1Plugin = s;
    if (auto s = obj->getProperty("serum2_plugin_path").toString(); s.isNotEmpty() && juce::File(s).exists())
        env.s2Plugin = s;
    if (auto* libs = obj->getProperty("preset_libraries").getArray(); libs != nullptr && !libs->isEmpty())
    {
        env.folders.clear();
        for (const auto& lib : *libs)
        {
            PresetFolder f;
            f.name = lib["name"].toString();
            f.synth = lib["synth"].toString() == "serum2" ? "serum2" : "serum1";
            f.path = lib["path"].toString();
            f.enabled = lib.hasProperty("enabled") ? (bool) lib["enabled"] : true;
            if (f.path.isNotEmpty())
                env.folders.add(f);
        }
    }
}

// An index built by another FEATURE_VERSION is deleted (index, previews, anchors) and rebuilt
// from scratch by the backend, so it must not count as "already indexed". The version is the one
// this setup ships (SF_FEATURE_VERSION, read from src/features.py at build time), not the one in
// the installed folder: that copy is still the old one until the install runs.
int countIndexedPresets(const juce::File& projectRoot)
{
    auto v = juce::JSON::parse(projectRoot.getChildFile("data/index/metadata.json"));
    if ((int) v.getProperty("feature_version", 0) != SF_FEATURE_VERSION)
        return 0;
    if (auto* arr = v["presets"].getArray())
        return arr->size();
    return 0;
}

bool isDirectoryDirectlyWritable(const juce::File& dir)
{
    if (!dir.isDirectory() && !dir.createDirectory())
        return false;
    auto probe = dir.getChildFile(".serum_finder_write_test_" + juce::String(juce::Time::getMillisecondCounter()));
    if (!probe.create())
        return false;
    probe.deleteFile();
    return true;
}

bool writeBackendDiscovery(const juce::File& projectRoot, juce::String& outError)
{
    auto sfDir = appDataDir();
    if (!sfDir.createDirectory())
    {
        outError = "Failed to create " + sfDir.getFullPathName();
        return false;
    }
    auto pyExe = getVenvPython(projectRoot);
#if JUCE_WINDOWS
    auto pywExe = projectRoot.getChildFile(".venv").getChildFile("Scripts").getChildFile("pythonw.exe");
    if (!pywExe.existsAsFile())
        pywExe = pyExe;
#else
    auto pywExe = pyExe;
#endif

    auto* obj = new juce::DynamicObject();
    obj->setProperty("project_root", projectRoot.getFullPathName());
    obj->setProperty("python_exe", pyExe.getFullPathName());
    obj->setProperty("pythonw_exe", pywExe.getFullPathName());
    obj->setProperty("server_script", projectRoot.getChildFile("server.py").getFullPathName());
    obj->setProperty("host", "127.0.0.1");
    obj->setProperty("port", 8765);
#if JUCE_MAC
    // pip ran as a child of this installer, so the venv's native wheels match the slice we run as.
    // The plugin launches Python with this arch even when the DAW runs under Rosetta.
   #if defined(__arm64__) || defined(__aarch64__)
    obj->setProperty("python_arch", "arm64");
   #else
    obj->setProperty("python_arch", "x86_64");
   #endif
#endif

    auto target = sfDir.getChildFile("backend.json");
    if (!target.replaceWithText(juce::JSON::toString(juce::var(obj), false)))
    {
        outError = "Failed to write " + target.getFullPathName();
        return false;
    }
    return true;
}

bool writeProjectConfig(const juce::File& projectRoot, const juce::String& s1Plugin, const juce::String& s2Plugin,
                        const juce::Array<PresetFolder>& folders, juce::String& outError)
{
    auto cfgFile = projectRoot.getChildFile("config.json");
    juce::var existing = cfgFile.existsAsFile() ? juce::JSON::parse(cfgFile) : juce::var();
    auto* obj = existing.getDynamicObject();
    if (obj == nullptr)
        existing = juce::var(obj = new juce::DynamicObject());

    obj->setProperty("serum1_plugin_path", s1Plugin.trim());
    obj->setProperty("serum2_plugin_path", s2Plugin.trim());
    juce::Array<juce::var> libs;
    for (const auto& f : folders)
    {
        auto* l = new juce::DynamicObject();
        l->setProperty("name", f.name.isNotEmpty() ? f.name : juce::File(f.path).getFileName());
        l->setProperty("synth", f.synth);
        l->setProperty("path", f.path);
        l->setProperty("enabled", f.enabled);
        libs.add(juce::var(l));
    }
    obj->setProperty("preset_libraries", libs);

    if (!cfgFile.replaceWithText(juce::JSON::toString(existing, false)))
    {
        outError = "Failed to write " + cfgFile.getFullPathName();
        return false;
    }
    return true;
}

// Indexing speed: config.json "indexing_speed" (max / high / half). The indexer re-reads it before
// every batch, so a change applies while indexing runs. The numbers here are only for the UI; the
// backend's plan_render_workers (config.py) decides, and the formulas must stay the same.
namespace IndexSpeed
{
// Formulas shared with the plugin / desktop app (SFIndexSpeed.h; config.py has the same).
const juce::StringArray& kIds = sf::indexspeed::ids();
using sf::indexspeed::normalize;
using sf::indexspeed::threads;
using sf::indexspeed::ramGb;
using sf::indexspeed::highDrop;
using sf::indexspeed::cpuWorkers;
using sf::indexspeed::keepFreeGb;
using sf::indexspeed::estimatedWorkers;

juce::String load(const juce::File& projectRoot)
{
    auto v = juce::JSON::parse(projectRoot.getChildFile("config.json"));
    return normalize(v.getProperty("indexing_speed", juce::var()).toString());
}

bool save(const juce::File& projectRoot, const juce::String& speed)
{
    auto cfgFile = projectRoot.getChildFile("config.json");
    juce::var existing = cfgFile.existsAsFile() ? juce::JSON::parse(cfgFile) : juce::var();
    auto* obj = existing.getDynamicObject();
    if (obj == nullptr)
    {
        if (cfgFile.existsAsFile())
            return false;  // unreadable right now: never replace the user's config with a stub
        existing = juce::var(obj = new juce::DynamicObject());
    }
    obj->setProperty("indexing_speed", normalize(speed));
    // A hand-set "render_workers" (the old way to go faster) would override the CPU part of every
    // speed, so the buttons would seem to do nothing: the user's choice here replaces it.
    obj->removeProperty("render_workers");
    return cfgFile.replaceWithText(juce::JSON::toString(existing, false));
}

juce::String gb(double v)
{
    auto s = juce::String(v, 1);
    return sfi18n::isRussian() ? s.replaceCharacter('.', ',') : s;
}

juce::String label(const juce::String& speed)
{
    return speed == "max" ? tr("Maximum") : speed == "half" ? tr("Half") : tr("Almost max");
}

juce::String effect(const juce::String& speed)
{
    return speed == "max"    ? tr("Fastest. The computer is hard to use meanwhile: best overnight.")
           : speed == "half" ? tr("Slower, but you can keep working: the DAW stays responsive.")
                             : tr("Fast. Video, browser and chats still work, nothing heavier.");
}

// The "i" dialog: what each mode does, with this computer's numbers.
juce::String explanation()
{
    const int t = threads();
    const double ram = ramGb();
    juce::String s;
    s << tr("Indexing plays every preset in its own copy of Serum (a \"worker\"). More workers at once = faster, "
            "but more CPU and RAM. Before every batch of presets Serum Finder checks the free RAM and starts as many "
            "workers as the chosen mode allows: the smaller of the CPU and the RAM limit.")
      << "\n\n"
      << trf("This PC: {0} threads, {1} GB RAM. One worker needs about 0.9 GB with Serum 1 and up to 2.5 GB with Serum 2 "
             "(measured while indexing).",
             { juce::String(t), juce::String(juce::roundToInt(ram)) })
      << "\n\n"
      << u8("\xe2\x80\xa2 ")
      << trf("Half: half the threads = {0} workers, and at most half of the free RAM (at least {1} GB stays free). "
             "Slower, but you can keep working; the DAW stays responsive.",
             { juce::String(cpuWorkers("half", t)), gb(keepFreeGb("half", ram)) })
      << "\n"
      << u8("\xe2\x80\xa2 ")
      << trf("Almost max (default): {0} workers (threads - {1}), keeps {2} GB RAM free. Video, browser and chats still "
             "work, nothing heavier.",
             { juce::String(cpuWorkers("high", t)), juce::String(highDrop(t)), gb(keepFreeGb("high", ram)) })
      << "\n"
      << u8("\xe2\x80\xa2 ")
      << trf("Maximum: threads - 1 = {0} workers, keeps {1} GB RAM free. Fastest; the computer is hard to use meanwhile. "
             "Good for overnight.",
             { juce::String(cpuWorkers("max", t)), gb(keepFreeGb("max", ram)) })
      << "\n\n"
      << tr("You can switch the speed at any time; it applies from the next batch (a few seconds). You can also close "
            "Setup now and index the rest later: run Setup again and it continues where it stopped.");
    return s;
}
} // namespace IndexSpeed

#if JUCE_WINDOWS
juce::String escapeBatchPath(const juce::String& path)
{
    return path.replace("%", "%%");
}

bool runElevatedBatchScript(const juce::String& batchBody, juce::String& outError)
{
    auto batFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                       .getChildFile("serum_finder_install_" + juce::String(juce::Time::getMillisecondCounter()) + ".bat");
    // Switch cmd.exe to UTF-8 (65001) so non-ASCII user profiles/paths work on non-English Windows (e.g. CP866).
    if (!batFile.replaceWithText("@echo off\r\nchcp 65001 >nul\r\n" + batchBody + "\r\n"))
    {
        outError = "Failed to write temporary installer batch script.";
        return false;
    }

    SHELLEXECUTEINFOW sei {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    juce::String params = "/c \"" + batFile.getFullPathName() + "\"";
    sei.lpParameters = params.toWideCharPointer();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei))
    {
        const DWORD err = GetLastError();
        batFile.deleteFile();
        outError = (err == ERROR_CANCELLED) ? "The administrator prompt was cancelled." : ("UAC launch failed (code " + juce::String((int) err) + ").");
        return false;
    }

    DWORD exitCode = 1;
    if (sei.hProcess != nullptr)
    {
        WaitForSingleObject(sei.hProcess, 60000);
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);
    }
    batFile.deleteFile();
    if (exitCode == 2)
    {
        outError = "The Serum Finder plugins are in use. Please close your DAW and try again.";
        return false;
    }
    if (exitCode != 0)
    {
        outError = "Elevated operation exited with code " + juce::String((int) exitCode);
        return false;
    }
    return true;
}

juce::StringArray collectPythonExecutables(const juce::File& projectRoot)
{
    juce::StringArray paths;
    auto addIfExists = [&paths](const juce::File& f) {
        if (f.existsAsFile())
            paths.addIfNotAlreadyThere(f.getFullPathName(), true);
    };

    auto venv = projectRoot.getChildFile(".venv");
    addIfExists(venv.getChildFile("Scripts/python.exe"));
    addIfExists(venv.getChildFile("Scripts/pythonw.exe"));

    auto cfg = venv.getChildFile("pyvenv.cfg");
    if (cfg.existsAsFile())
    {
        juce::StringArray lines;
        cfg.readLines(lines);
        for (const auto& line : lines)
        {
            if (line.trimStart().startsWithIgnoreCase("home"))
            {
                auto homeDir = juce::File(line.fromFirstOccurrenceOf("=", false, false).trim());
                if (homeDir.isDirectory())
                {
                    addIfExists(homeDir.getChildFile("python.exe"));
                    addIfExists(homeDir.getChildFile("pythonw.exe"));
                }
                break;
            }
        }
    }
    return paths;
}

juce::String buildDefenderCfaBatchLine(const juce::File& projectRoot)
{
    const auto exes = collectPythonExecutables(projectRoot);
    if (exes.isEmpty())
        return {};
    juce::StringArray quoted;
    for (const auto& exe : exes)
    {
        auto escaped = escapeBatchPath(exe.replace("'", "''"));
        quoted.add("'" + escaped + "'");
    }
    return "powershell -NoProfile -ExecutionPolicy Bypass -Command \""
           "$pref = Get-MpPreference -ErrorAction SilentlyContinue; "
           "if ($pref -and $pref.EnableControlledFolderAccess -gt 0) { "
           "foreach ($p in @(" + quoted.joinIntoString(",") + ")) { "
           "Add-MpPreference -ControlledFolderAccessAllowedApplications $p -ErrorAction SilentlyContinue } }\" >nul 2>&1 || ver >nul\r\n";
}
#endif

#if JUCE_MAC
juce::String shellSingleQuote(const juce::String& s)
{
    return "'" + s.replace("'", "'\\''") + "'";
}

juce::String escapeAppleScript(const juce::String& s)
{
    return s.replace("\\", "\\\\").replace("\"", "\\\"");
}

bool runElevatedShellScript(const juce::String& scriptBody, juce::String& outError)
{
    auto shFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                      .getChildFile("serum_finder_install_" + juce::String(juce::Time::getMillisecondCounter()) + ".sh");
    if (!shFile.replaceWithText("#!/bin/sh\nset -e\n" + scriptBody + "\n", false, false, "\n"))
    {
        outError = "Failed to write temporary installer shell script.";
        return false;
    }

    const juce::String shellCmd = "/bin/sh " + shellSingleQuote(shFile.getFullPathName());
    const juce::String osaScript = "do shell script \"" + escapeAppleScript(shellCmd) + "\" with administrator privileges";

    juce::ChildProcess cp;
    if (!cp.start(juce::StringArray { "/usr/bin/osascript", "-e", osaScript },
                  juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr))
    {
        shFile.deleteFile();
        outError = "Failed to launch macOS administrator prompt.";
        return false;
    }

    const double deadline = juce::Time::getMillisecondCounterHiRes() + 120000.0;
    while (!cp.waitForProcessToFinish(50))
    {
        if (juce::Time::getMillisecondCounterHiRes() > deadline)
        {
            cp.kill();
            shFile.deleteFile();
            outError = "Administrator prompt timed out.";
            return false;
        }
    }

    const auto output = cp.readAllProcessOutput().trim();
    const auto code = cp.getExitCode();
    shFile.deleteFile();
    if (code != 0)
    {
        if (output.containsIgnoreCase("User canceled") || output.contains("-128"))
            outError = "The administrator prompt was cancelled.";
        else
            outError = output.isNotEmpty() ? output : ("Administrator command failed (exit code " + juce::String((int) code) + ").");
        return false;
    }
    return true;
}

juce::File resolveAuDirForVst3Dir(const juce::File& targetVst3Dir)
{
    const auto path = targetVst3Dir.getFullPathName();
    if (path.startsWith("/Library/Audio/Plug-Ins"))
        return juce::File("/Library/Audio/Plug-Ins/Components");
    return juce::File::getSpecialLocation(juce::File::userHomeDirectory)
        .getChildFile("Library/Audio/Plug-Ins/Components");
}
#endif

#if ! JUCE_WINDOWS
bool runToolSync(const juce::StringArray& args, juce::String& outOutput, int timeoutMs = 30000)
{
    juce::ChildProcess cp;
    if (!cp.start(args, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr))
        return false;
    const double deadline = juce::Time::getMillisecondCounterHiRes() + (double) timeoutMs;
    while (!cp.waitForProcessToFinish(25))
    {
        if (juce::Time::getMillisecondCounterHiRes() > deadline)
        {
            cp.kill();
            outOutput = "Command timed out.";
            return false;
        }
    }
    outOutput = cp.readAllProcessOutput().trim();
    return cp.getExitCode() == 0;
}
#endif

struct LockingProcess
{
    juce::uint32 pid = 0;
    juce::String name;
    juce::uint64 started = 0;

    bool operator==(const LockingProcess& other) const { return pid == other.pid && started == other.started; }
};

juce::Array<LockingProcess> findLockingProcesses(const juce::File& targetVst3Dir)
{
    juce::Array<LockingProcess> result;
#if JUCE_WINDOWS
    juce::StringArray filePaths;
    auto collectFiles = [&](const juce::String& name) {
        auto bundle = targetVst3Dir.getChildFile(name);
        if (!bundle.exists())
            return;
        if (bundle.isDirectory())
        {
            for (const auto& f : bundle.findChildFiles(juce::File::findFiles, true))
                filePaths.add(f.getFullPathName());
        }
        else
        {
            filePaths.add(bundle.getFullPathName());
        }
    };
    for (const auto& n : kPluginBundleNames)
        collectFiles(n);
    for (const auto& n : kLegacyBundleNames)
        collectFiles(n);
    if (filePaths.isEmpty())
        return result;

    DWORD session = 0;
    WCHAR sessionKey[CCH_RM_SESSION_KEY + 1] = {};
    if (RmStartSession(&session, 0, sessionKey) != ERROR_SUCCESS)
        return result;

    std::vector<std::wstring> wideStorage;
    std::vector<LPCWSTR> widePtrs;
    wideStorage.reserve((size_t) filePaths.size());
    widePtrs.reserve((size_t) filePaths.size());
    for (const auto& p : filePaths)
    {
        wideStorage.emplace_back(p.toWideCharPointer());
        widePtrs.push_back(wideStorage.back().c_str());
    }

    if (RmRegisterResources(session, (UINT) widePtrs.size(), widePtrs.data(), 0, nullptr, 0, nullptr) == ERROR_SUCCESS)
    {
        UINT needed = 0, count = 0;
        DWORD reasons = RmRebootReasonNone;
        DWORD rc = RmGetList(session, &needed, &count, nullptr, &reasons);
        if (rc == ERROR_MORE_DATA && needed > 0)
        {
            std::vector<RM_PROCESS_INFO> infos(needed);
            count = needed;
            if (RmGetList(session, &needed, &count, infos.data(), &reasons) == ERROR_SUCCESS)
            {
                const DWORD selfPid = GetCurrentProcessId();
                for (UINT i = 0; i < count; ++i)
                {
                    const auto& pi = infos[i];
                    const DWORD pid = pi.Process.dwProcessId;
                    if (pid == 0 || pid == selfPid || pi.ApplicationType == RmCritical)
                        continue;
                    juce::String appName = juce::String(pi.strAppName).trim();
                    if (appName.isEmpty())
                        appName = "PID " + juce::String((int) pid);
                    if (appName.equalsIgnoreCase("Windows Explorer") || appName.equalsIgnoreCase("explorer.exe"))
                        continue;
                    bool seen = false;
                    for (const auto& existing : result)
                        if (existing.pid == (juce::uint32) pid) { seen = true; break; }
                    if (!seen)
                    {
                        const auto start = pi.Process.ProcessStartTime;
                        result.add({ (juce::uint32) pid, appName, (juce::uint64(start.dwHighDateTime) << 32) | start.dwLowDateTime });
                    }
                }
            }
        }
    }
    RmEndSession(session);
#else
    juce::ignoreUnused(targetVst3Dir);
#endif
    return result;
}

juce::String formatInUseMessage(const juce::File& targetVst3Dir)
{
    const auto procs = findLockingProcesses(targetVst3Dir);
    if (!procs.isEmpty())
    {
        juce::StringArray names;
        for (const auto& p : procs)
            names.addIfNotAlreadyThere(p.name, true);
        return "The Serum Finder plugins are in use by " + names.joinIntoString(", ") + ". Close it or click Force close.";
    }
    return "The Serum Finder plugins are in use. Close your DAW or click Force close.";
}

// Stops the Serum Finder backend/indexer Python processes of this install and returns their names.
// A backend started by an older plugin build inherited the DAW's open handles (Ableton's Undo
// history file among them) and outlives the DAW, so an update must not leave it running.
juce::StringArray stopBackendProcesses(const juce::File& projectRoot)
{
    juce::StringArray killed;
#if JUCE_WINDOWS
    const auto rootEsc = projectRoot.getFullPathName().replace("'", "''");
    const juce::String ps =
        "$root = '" + rootEsc + "'; "
        "$killed = @(); "
        "Get-CimInstance Win32_Process -Filter \"Name='python.exe' OR Name='pythonw.exe'\" -ErrorAction SilentlyContinue | "
        "ForEach-Object { "
        "  $cl = $_.CommandLine; "
        "  if ($cl -and ($cl -like '*server.py*' -or $cl -like '*index_library.py*' -or $cl -like '*render_worker*') "
        "      -and ($cl -like ('*' + $root + '*') -or $cl -like '*SerumFinder*' -or $cl -like '*serum-finder*')) { "
        "    try { Stop-Process -Id $_.ProcessId -Force -ErrorAction Stop; $killed += $_.Name } catch {} "
        "  } "
        "}; "
        "if ($killed.Count -gt 0) { ($killed | Select-Object -Unique) -join ',' }";
    juce::ChildProcess cp;
    if (cp.start(juce::StringArray { "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps },
                 juce::ChildProcess::wantStdOut))
    {
        const double deadline = juce::Time::getMillisecondCounterHiRes() + 8000.0;
        while (!cp.waitForProcessToFinish(50))
        {
            if (juce::Time::getMillisecondCounterHiRes() > deadline)
            {
                cp.kill();
                break;
            }
        }
        auto out = cp.readAllProcessOutput().trim();
        if (out.isNotEmpty())
        {
            juce::StringArray pyNames;
            pyNames.addTokens(out, ",", "");
            for (const auto& n : pyNames)
                if (n.trim().isNotEmpty())
                    killed.addIfNotAlreadyThere(n.trim(), true);
        }
    }
#elif JUCE_MAC
    const auto rootPath = projectRoot.getFullPathName();
    juce::String out;
    runToolSync({ "/usr/bin/pkill", "-f", rootPath + "/(server|index_library)\\.py" }, out, 5000);
    runToolSync({ "/usr/bin/pkill", "-f", "src\\.render_worker" }, out, 5000);
#else
    // Linux: same as macOS; pkill is found through PATH (/usr/bin or /bin depending on the distro).
    const auto rootPath = projectRoot.getFullPathName();
    juce::String out;
    runToolSync({ "pkill", "-f", rootPath + "/(server|index_library)\\.py" }, out, 5000);
    runToolSync({ "pkill", "-f", "src\\.render_worker" }, out, 5000);
#endif
    return killed;
}

bool forceCloseLockingProcesses(const juce::File& targetVst3Dir, const juce::File& projectRoot,
                                const juce::Array<LockingProcess>& approved, juce::String& outSummary)
{
#if JUCE_WINDOWS
    juce::StringArray closedNames;
    juce::Array<juce::uint32> needElevatedPids;

    // 1. Terminate processes reported by Windows Restart Manager as holding Serum Finder.vst3
    const auto locking = findLockingProcesses(targetVst3Dir);
    for (const auto& lp : locking)
    {
        if (!approved.contains(lp))
            continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD) lp.pid);
        if (h != nullptr)
        {
            if (TerminateProcess(h, 1))
            {
                WaitForSingleObject(h, 3000);
                closedNames.addIfNotAlreadyThere(lp.name, true);
            }
            CloseHandle(h);
        }
        else if (GetLastError() == ERROR_ACCESS_DENIED)
        {
            needElevatedPids.add(lp.pid);
            closedNames.addIfNotAlreadyThere(lp.name, true);
        }
    }

    // 2. Also stop any lingering Serum Finder backend/indexer Python processes for this install
    for (const auto& n : stopBackendProcesses(projectRoot))
        closedNames.addIfNotAlreadyThere(n, true);

    // 3. If a locking DAW process was elevated, kill it via one elevated taskkill call
    if (!needElevatedPids.isEmpty())
    {
        juce::String bat;
        for (auto pid : needElevatedPids)
            bat << "taskkill /F /PID " << juce::String((int) pid) << " >nul 2>&1\r\n";
        bat << "ver >nul\r\n";
        juce::String elevErr;
        if (!runElevatedBatchScript(bat, elevErr))
        {
            outSummary = "Could not force-close elevated process: " + elevErr;
            return false;
        }
    }

    juce::Thread::sleep(350);
    if (!closedNames.isEmpty())
    {
        outSummary = "Closed " + closedNames.joinIntoString(", ") + ". Click Install to continue.";
        return true;
    }
    outSummary = "No locking process found. Click Install to try again.";
    return true;
#elif JUCE_MAC
    juce::ignoreUnused(targetVst3Dir, approved);
    stopBackendProcesses(projectRoot);
    outSummary = "Stopped background Serum Finder services. Click Install to continue.";
    return true;
#else
    juce::ignoreUnused(targetVst3Dir, approved);
    stopBackendProcesses(projectRoot);
    outSummary = "Stopped background Serum Finder services. Close your DAW if it still uses the plugin, then click Install.";
    return true;
#endif
}

// Removes `names` from targetDir and copies `sources` into it, elevating only when needed.
bool syncBundles(const juce::File& targetDir, const juce::Array<juce::File>& sources, const juce::StringArray& removeNames,
                 juce::String& outError, const juce::String& extraElevatedCommands = {}, bool* outInUse = nullptr)
{
    if (outInUse != nullptr)
        *outInUse = false;

#if JUCE_WINDOWS
    if (isDirectoryDirectlyWritable(targetDir))
    {
        for (const auto& n : removeNames)
        {
            auto f = targetDir.getChildFile(n);
            if (!f.exists())
                continue;
            // Rename first so a DAW-locked DLL fails atomically without half-deleting the bundle.
            auto tmpRm = targetDir.getChildFile(n + ".__sf_rm");
            if (tmpRm.exists())
                tmpRm.deleteRecursively();
            if (!f.moveFileTo(tmpRm))
            {
                if (outInUse != nullptr)
                    *outInUse = true;
                outError = formatInUseMessage(targetDir);
                return false;
            }
            if (!tmpRm.deleteRecursively() || tmpRm.exists())
            {
                if (outInUse != nullptr)
                    *outInUse = true;
                outError = formatInUseMessage(targetDir);
                return false;
            }
        }
        for (const auto& src : sources)
            if (!src.copyDirectoryTo(targetDir.getChildFile(src.getFileName())))
            {
                outError = "Failed to copy " + src.getFileName() + " to " + targetDir.getFullPathName();
                return false;
            }
        if (extraElevatedCommands.isNotEmpty())
        {
            juce::String ignoredErr;
            runElevatedBatchScript(extraElevatedCommands, ignoredErr);
        }
        return true;
    }

    juce::String bat;
    const auto targetEsc = escapeBatchPath(targetDir.getFullPathName());
    bat << "if not exist \"" << targetEsc << "\" mkdir \"" << targetEsc << "\" || exit /b 1\r\n";
    for (const auto& n : removeNames)
    {
        const auto dst = escapeBatchPath(targetDir.getChildFile(n).getFullPathName());
        const auto tmpName = escapeBatchPath(n + ".__sf_rm");
        const auto tmpDst = dst + ".__sf_rm";
        // Clear +S/+H/+R first because cmd.exe's `ren` refuses to see System-attributed VST3 icon folders.
        // Restore +S if `ren` fails (DAW holds DLL open) so nothing is damaged and exit 2 signals "in use".
        bat << "if exist \"" << tmpDst << "\" attrib -s -h -r \"" << tmpDst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << tmpDst << "\" rmdir /s /q \"" << tmpDst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << tmpDst << "\" del /f /q \"" << tmpDst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << dst << "\" attrib -s -h -r \"" << dst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << dst << "\" ren \"" << dst << "\" \"" << tmpName << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << dst << "\" attrib +s \"" << dst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << dst << "\" exit /b 2\r\n";
        bat << "if exist \"" << tmpDst << "\" rmdir /s /q \"" << tmpDst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << tmpDst << "\" del /f /q \"" << tmpDst << "\" >nul 2>&1\r\n";
        bat << "if exist \"" << tmpDst << "\" exit /b 2\r\n";
    }
    for (const auto& src : sources)
        bat << "xcopy \"" << escapeBatchPath(src.getFullPathName()) << "\" \""
            << escapeBatchPath(targetDir.getChildFile(src.getFileName()).getFullPathName())
            << "\\\" /E /I /H /Y >nul || exit /b 1\r\n";
    if (extraElevatedCommands.isNotEmpty())
        bat << extraElevatedCommands;
    const bool ok = runElevatedBatchScript(bat, outError);
    if (!ok && outError.containsIgnoreCase("in use"))
    {
        if (outInUse != nullptr)
            *outInUse = true;
        outError = formatInUseMessage(targetDir);
    }
    return ok;
#elif JUCE_MAC
    juce::ignoreUnused(extraElevatedCommands);
    if (isDirectoryDirectlyWritable(targetDir))
    {
        for (const auto& n : removeNames)
        {
            auto f = targetDir.getChildFile(n);
            if (f.exists() && !f.deleteRecursively())
            {
                outError = "Failed to remove " + f.getFullPathName();
                return false;
            }
        }
        for (const auto& src : sources)
        {
            auto dst = targetDir.getChildFile(src.getFileName());
            juce::String out;
            if (!runToolSync({ "/usr/bin/ditto", src.getFullPathName(), dst.getFullPathName() }, out, 30000))
            {
                outError = "Failed to copy " + src.getFileName() + " to " + targetDir.getFullPathName()
                           + (out.isNotEmpty() ? (": " + out) : juce::String());
                return false;
            }
            juce::String ignored;
            runToolSync({ "/usr/bin/xattr", "-dr", "com.apple.quarantine", dst.getFullPathName() }, ignored, 10000);
        }
        return true;
    }

    juce::String sh;
    const auto targetQ = shellSingleQuote(targetDir.getFullPathName());
    sh << "mkdir -p " << targetQ << "\n";
    for (const auto& n : removeNames)
        sh << "rm -rf " << shellSingleQuote(targetDir.getChildFile(n).getFullPathName()) << "\n";
    for (const auto& src : sources)
    {
        const auto dstQ = shellSingleQuote(targetDir.getChildFile(src.getFileName()).getFullPathName());
        sh << "/usr/bin/ditto " << shellSingleQuote(src.getFullPathName()) << " " << dstQ << "\n";
        sh << "/bin/chmod -R a+rX " << dstQ << "\n";
        sh << "/usr/bin/xattr -dr com.apple.quarantine " << dstQ << " >/dev/null 2>&1 || true\n";
    }
    return runElevatedShellScript(sh, outError);
#else
    // Linux: plugins go to a per-user folder (~/.vst3 by default), so no elevation is needed.
    juce::ignoreUnused(extraElevatedCommands);
    if (!targetDir.createDirectory() || !isDirectoryDirectlyWritable(targetDir))
    {
        outError = "Cannot write to " + targetDir.getFullPathName()
                   + ". Choose a folder you own, e.g. ~/.vst3 (system folders need root).";
        return false;
    }
    for (const auto& n : removeNames)
    {
        auto f = targetDir.getChildFile(n);
        if (f.exists() && !f.deleteRecursively())
        {
            outError = "Failed to remove " + f.getFullPathName();
            return false;
        }
    }
    for (const auto& src : sources)
    {
        auto dst = targetDir.getChildFile(src.getFileName());
        const bool ok = src.isDirectory() ? src.copyDirectoryTo(dst) : src.copyFileTo(dst);
        if (!ok)
        {
            outError = "Failed to copy " + src.getFileName() + " to " + targetDir.getFullPathName();
            return false;
        }
        fixBundlePermissions(dst);
    }
    return true;
#endif
}

// ---------------------------------------------------------------- Desktop app
// The Standalone build of the plugin, for searching without a DAW. Installed per user, next to
// the plugin; it talks to the same backend. A failure here never fails the plugin install.
#if JUCE_WINDOWS
juce::File desktopAppInstallDir()
{
    // %LOCALAPPDATA%\Programs\Serum Finder: per-user programs folder, no admin rights needed
    return getStandaloneRoot().getParentDirectory().getChildFile("Programs").getChildFile("Serum Finder");
}

juce::File knownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    juce::File result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)) && path != nullptr)
        result = juce::File(juce::String(path));
    CoTaskMemFree(path);
    return result;
}

// Desktop and Start menu shortcuts (the ones that exist on this machine)
juce::Array<juce::File> desktopAppShortcuts()
{
    juce::Array<juce::File> out;
    for (const auto& dir : { knownFolder(FOLDERID_Desktop), knownFolder(FOLDERID_Programs) })
        if (dir.isDirectory())
            out.add(dir.getChildFile("Serum Finder.lnk"));
    return out;
}

bool createShortcut(const juce::File& lnk, const juce::File& target)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**) &link);
    if (SUCCEEDED(hr))
    {
        link->SetPath(target.getFullPathName().toWideCharPointer());
        link->SetWorkingDirectory(target.getParentDirectory().getFullPathName().toWideCharPointer());
        link->SetDescription(L"Serum Finder: find Serum presets by sound");
        link->SetIconLocation(target.getFullPathName().toWideCharPointer(), 0);
        IPersistFile* file = nullptr;
        hr = link->QueryInterface(IID_IPersistFile, (void**) &file);
        if (SUCCEEDED(hr))
        {
            hr = file->Save(lnk.getFullPathName().toWideCharPointer(), TRUE);
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return SUCCEEDED(hr) && lnk.existsAsFile();
}
#elif JUCE_MAC
// /Applications when the user can write there (admins can), else ~/Applications
juce::File desktopAppInstallDir()
{
    const juce::File sysApps("/Applications");
    if (isDirectoryDirectlyWritable(sysApps))
        return sysApps;
    return juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Applications");
}
#else
// Linux: the app lives in ~/.local/share/SerumFinder/app; a .desktop entry puts it in the app menu.
juce::File desktopAppInstallDir() { return getStandaloneRoot().getChildFile("app"); }

juce::File xdgDataHome()
{
    return getStandaloneRoot().getParentDirectory();  // $XDG_DATA_HOME or ~/.local/share
}

juce::File desktopEntryFile() { return xdgDataHome().getChildFile("applications/serum-finder.desktop"); }
juce::File desktopIconFile() { return xdgDataHome().getChildFile("icons/hicolor/256x256/apps/serum-finder.png"); }

// Desktop Entry spec: quote the Exec path and escape \ " ` $ inside it.
juce::String desktopExecQuote(const juce::String& path)
{
    return "\"" + path.replace("\\", "\\\\").replace("\"", "\\\"").replace("`", "\\`").replace("$", "\\$") + "\"";
}
#endif

// Copies the desktop app into place (and on Windows adds the shortcuts).
// Returns a short note for the "Plugin installed" line.
juce::String installDesktopApp(const DetectedEnv& env)
{
    if (!env.desktopApp.exists())
        return "desktop app not in this build";
#if JUCE_WINDOWS
    const auto dir = desktopAppInstallDir();
    if (!dir.createDirectory())
        return "desktop app not installed (cannot create " + dir.getFullPathName() + ")";
    const auto dst = dir.getChildFile(kDesktopAppName);
    const auto old = dir.getChildFile(kDesktopAppName + ".__old");
    old.deleteFile();  // left over when the app was open during the previous install
    // A running .exe can be renamed but not overwritten: move it aside, the open window keeps working.
    if (dst.exists() && !dst.moveFileTo(old))
        return "desktop app not updated (close the Serum Finder app and run setup again)";
    if (!env.desktopApp.copyFileTo(dst))
    {
        if (old.existsAsFile())
            old.moveFileTo(dst);
        return "desktop app not installed (copy to " + dir.getFullPathName() + " failed)";
    }
    old.deleteFile();  // fails while the old app is still open; removed next time

    int made = 0;
    const auto shortcuts = desktopAppShortcuts();
    for (const auto& lnk : shortcuts)
        made += createShortcut(lnk, dst) ? 1 : 0;
    if (made == 0)
        return "desktop app in " + dir.getFullPathName() + " (no shortcut could be created)";
    return "desktop app on the Desktop and in the Start menu";
#elif JUCE_MAC
    const auto dir = desktopAppInstallDir();
    if (!dir.createDirectory())
        return "desktop app not installed (cannot create " + dir.getFullPathName() + ")";
    juce::String err;
    if (!syncBundles(dir, { env.desktopApp }, { kDesktopAppName }, err))
        return "desktop app not installed (" + err + ")";
    return "app in " + dir.getFullPathName();
#else
    const auto dir = desktopAppInstallDir();
    if (!dir.createDirectory())
        return "desktop app not installed (cannot create " + dir.getFullPathName() + ")";
    const auto dst = dir.getChildFile(kDesktopAppName);
    if (dst != env.desktopApp)
    {
        // A running executable cannot be overwritten (ETXTBSY) but can be unlinked; an open window keeps working.
        dst.deleteFile();
        if (!env.desktopApp.copyFileTo(dst))
            return "desktop app not installed (copy to " + dir.getFullPathName() + " failed)";
    }
    dst.setExecutePermission(true);

    const auto icon = desktopIconFile();
    icon.getParentDirectory().createDirectory();
    icon.replaceWithData(SFBinaryData::appicon_png, (size_t) SFBinaryData::appicon_pngSize);

    const auto entry = desktopEntryFile();
    entry.getParentDirectory().createDirectory();
    juce::String text;
    text << "[Desktop Entry]\n"
         << "Type=Application\n"
         << "Name=Serum Finder\n"
         << "Comment=Find Serum presets by sound\n"
         << "Exec=" << desktopExecQuote(dst.getFullPathName()) << "\n"
         << "Path=" << dir.getFullPathName() << "\n"
         << "Icon=" << icon.getFullPathName() << "\n"
         << "Terminal=false\n"
         << "Categories=AudioVideo;Audio;\n";
    if (!entry.replaceWithText(text, false, false, "\n"))
        return "desktop app in " + dir.getFullPathName() + " (no menu entry could be created)";
    entry.setExecutePermission(true);
    return "desktop app in your applications menu";
#endif
}

// Removes the desktop app and its shortcuts. Returns a note for the uninstall message, empty when
// there was nothing to remove.
juce::String uninstallDesktopApp()
{
#if JUCE_WINDOWS
    bool removedAny = false;
    for (const auto& lnk : desktopAppShortcuts())
        if (lnk.existsAsFile())
            removedAny = lnk.deleteFile() || removedAny;
    const auto dir = desktopAppInstallDir();
    if (!dir.isDirectory())
        return removedAny ? "Removed the desktop app shortcuts." : juce::String();
    if (!dir.deleteRecursively() || dir.exists())
        return "The desktop app in " + dir.getFullPathName() + " is open; close it and delete that folder.";
    return "Removed the desktop app.";
#elif JUCE_MAC
    for (const auto& dir : { juce::File("/Applications"),
                             juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Applications") })
    {
        const auto app = dir.getChildFile(kDesktopAppName);
        if (!app.isDirectory())
            continue;
        if (!app.deleteRecursively())
            return "Could not remove " + app.getFullPathName() + "; move it to the Trash.";
        return "Removed " + app.getFullPathName() + ".";
    }
    return {};
#else
    const auto dir = desktopAppInstallDir();
    const bool hadAny = dir.exists() || desktopEntryFile().exists();
    desktopEntryFile().deleteFile();
    desktopIconFile().deleteFile();
    if (dir.exists() && !dir.deleteRecursively())
        return "Could not remove " + dir.getFullPathName() + "; delete it by hand.";
    return hadAny ? juce::String("Removed the desktop app.") : juce::String();
#endif
}

// Where "Serum Finder Capture" (the mixer effect) was installed last time; setup offers it again.
// Empty when it has never been installed or went into the instrument's VST3 folder.
juce::File installSettingsFile() { return appDataDir().getChildFile("install.json"); }

juce::String loadSavedCaptureDir()
{
    auto v = juce::JSON::parse(installSettingsFile());
    if (auto* obj = v.getDynamicObject())
        return obj->getProperty("capture_vst3_dir").toString();
    return {};
}

void saveCaptureDir(const juce::File& dir)
{
    auto f = installSettingsFile();
    f.getParentDirectory().createDirectory();
    auto v = juce::JSON::parse(f);
    auto* obj = v.getDynamicObject();
    if (obj == nullptr)
        v = juce::var(obj = new juce::DynamicObject());
    obj->setProperty("capture_vst3_dir", dir.getFullPathName());
    f.replaceWithText(juce::JSON::toString(v, false));
}

// The folder this install's backend lives in. The plugin uses only this one (BackendClient::
// getOwnProjectRoot), whatever another copy (a source checkout) wrote to backend.json.
void saveInstallRoot(const juce::File& projectRoot)
{
    if (isRepoRoot(projectRoot) && projectRoot.getChildFile("plugin/CMakeLists.txt").existsAsFile())
        return;  // --dev-root: a checkout is never recorded as the install
    auto f = installSettingsFile();
    f.getParentDirectory().createDirectory();
    auto v = juce::JSON::parse(f);
    auto* obj = v.getDynamicObject();
    if (obj == nullptr)
        v = juce::var(obj = new juce::DynamicObject());
    obj->setProperty("project_root", projectRoot.getFullPathName());
    f.replaceWithText(juce::JSON::toString(v, false));
}

// One folder: bundles to remove first, then bundles to copy in.
struct BundleJob
{
    juce::File dir;
    juce::Array<juce::File> sources;
    juce::StringArray removeNames;
};

const juce::String kCaptureVst3Name { "Serum Finder Capture.vst3" };
const juce::String kCaptureAuName { "Serum Finder Capture.component" };

// The instrument goes to vst3Dir; the capture effect to captureDir (may be the same folder). A
// capture copy left in the other folder is removed, so a DAW never lists it twice.
juce::Array<BundleJob> makeInstallJobs(const DetectedEnv& env, const juce::File& vst3Dir, const juce::File& captureDir)
{
    juce::Array<BundleJob> jobs;
    const bool sameVst3 = captureDir == juce::File() || captureDir == vst3Dir;
    const bool haveCapture = env.captureVst3.exists();

    BundleJob mainVst3 { vst3Dir, { env.synthVst3 }, kPluginBundleNames };
    mainVst3.removeNames.addArray(kLegacyBundleNames);
    if (haveCapture && sameVst3)
        mainVst3.sources.add(env.captureVst3);
    jobs.add(mainVst3);
    if (haveCapture && !sameVst3)
        jobs.add({ captureDir, { env.captureVst3 }, { kCaptureVst3Name } });
#if JUCE_MAC
    const auto auDir = resolveAuDirForVst3Dir(vst3Dir);
    const auto captureAuDir = resolveAuDirForVst3Dir(sameVst3 ? vst3Dir : captureDir);
    const bool sameAu = auDir == captureAuDir;
    BundleJob mainAu { auDir, {}, kAuBundleNames };
    if (env.synthAu.exists())
        mainAu.sources.add(env.synthAu);
    if (env.captureAu.exists() && sameAu)
        mainAu.sources.add(env.captureAu);
    if (!mainAu.sources.isEmpty())
        jobs.add(mainAu);
    if (env.captureAu.exists() && !sameAu)
        jobs.add({ captureAuDir, { env.captureAu }, { kCaptureAuName } });
#endif
    return jobs;
}

juce::Array<BundleJob> makeUninstallJobs(const juce::File& vst3Dir, const juce::File& captureDir)
{
    juce::Array<BundleJob> jobs;
    BundleJob mainVst3 { vst3Dir, {}, kPluginBundleNames };
    mainVst3.removeNames.addArray(kLegacyBundleNames);
    jobs.add(mainVst3);
    const bool sameVst3 = captureDir == juce::File() || captureDir == vst3Dir;
    if (!sameVst3)
        jobs.add({ captureDir, {}, { kCaptureVst3Name } });
#if JUCE_MAC
    const auto auDir = resolveAuDirForVst3Dir(vst3Dir);
    jobs.add({ auDir, {}, kAuBundleNames });
    if (!sameVst3 && resolveAuDirForVst3Dir(captureDir) != auDir)
        jobs.add({ resolveAuDirForVst3Dir(captureDir), {}, { kCaptureAuName } });
#endif
    return jobs;
}

// Runs every job; on macOS one administrator prompt covers all folders that need it.
bool runBundleJobs(const juce::Array<BundleJob>& jobs, juce::String& outError, const juce::String& firstExtraElevated,
                   bool* outInUse)
{
#if JUCE_MAC
    juce::ignoreUnused(firstExtraElevated);
    bool allWritable = true;
    for (const auto& j : jobs)
        allWritable = allWritable && isDirectoryDirectlyWritable(j.dir);
    if (allWritable)
    {
        for (const auto& j : jobs)
            if (!syncBundles(j.dir, j.sources, j.removeNames, outError, {}, outInUse))
                return false;
        return true;
    }
    juce::String sh;
    for (const auto& j : jobs)
    {
        sh << "mkdir -p " << shellSingleQuote(j.dir.getFullPathName()) << "\n";
        for (const auto& n : j.removeNames)
            sh << "rm -rf " << shellSingleQuote(j.dir.getChildFile(n).getFullPathName()) << "\n";
        for (const auto& src : j.sources)
        {
            const auto dst = j.dir.getChildFile(src.getFileName()).getFullPathName();
            sh << "/usr/bin/ditto " << shellSingleQuote(src.getFullPathName()) << " " << shellSingleQuote(dst) << "\n";
            sh << "/bin/chmod -R a+rX " << shellSingleQuote(dst) << "\n";
            sh << "/usr/bin/xattr -dr com.apple.quarantine " << shellSingleQuote(dst) << " >/dev/null 2>&1 || true\n";
        }
    }
    return runElevatedShellScript(sh, outError);
#else
    for (int i = 0; i < jobs.size(); ++i)
        if (!syncBundles(jobs[i].dir, jobs[i].sources, jobs[i].removeNames, outError,
                         i == 0 ? firstExtraElevated : juce::String(), outInUse))
            return false;
    return true;
#endif
}

bool performInstall(const DetectedEnv& env, const juce::File& targetVst3Dir, const juce::File& captureVst3Dir,
                    const juce::String& s1Plugin, const juce::String& s2Plugin, const juce::Array<PresetFolder>& folders,
                    juce::String& outMessage, bool allowDefenderCfa = true, bool* outInUse = nullptr)
{
    if (outInUse != nullptr)
        *outInUse = false;
    if (env.extractError.isNotEmpty())
    {
        outMessage = env.extractError;
        return false;
    }
    if (!env.synthVst3.exists())
    {
        outMessage = "Plugin build not found: " + env.synthVst3.getFullPathName();
        return false;
    }
    juce::String err;
    if (!writeBackendDiscovery(env.projectRoot, err) ||
        (env.projectRoot.getChildFile("server.py").existsAsFile() &&
         !writeProjectConfig(env.projectRoot, s1Plugin, s2Plugin, folders, err)))
    {
        outMessage = err;
        return false;
    }
    saveInstallRoot(env.projectRoot);
    // The plugin restarts the backend on demand, now from this build's server.py.
    stopBackendProcesses(env.projectRoot);

    const auto jobs = makeInstallJobs(env, targetVst3Dir, captureVst3Dir);
#if JUCE_WINDOWS
    const juce::String cfaCmd = allowDefenderCfa ? buildDefenderCfaBatchLine(env.projectRoot) : juce::String();
#else
    juce::ignoreUnused(allowDefenderCfa);
    const juce::String cfaCmd;
#endif
    if (!runBundleJobs(jobs, err, cfaCmd, outInUse))
    {
        outMessage = err;
        return false;
    }
    juce::StringArray dirs;
    for (const auto& j : jobs)
    {
        for (const auto& src : j.sources)
            if (!j.dir.getChildFile(src.getFileName()).exists())
            {
                outMessage = "Verification failed: " + j.dir.getChildFile(src.getFileName()).getFullPathName()
                             + " not found after install.";
                return false;
            }
        if (!j.sources.isEmpty())
            dirs.addIfNotAlreadyThere(j.dir.getFullPathName());
    }
    if (env.captureVst3.exists())
        saveCaptureDir(captureVst3Dir == juce::File() ? targetVst3Dir : captureVst3Dir);

    outMessage = "Installed to " + dirs.joinIntoString(", ")
                 + (env.captureVst3.exists() ? juce::String() : u8(" \xc2\xb7 Serum Finder Capture not in this build"))
                 + u8(" \xc2\xb7 ") + installDesktopApp(env);
    return true;
}

bool performUninstall(const juce::File& targetVst3Dir, const juce::File& captureVst3Dir, juce::String& outMessage,
                      bool* outInUse = nullptr)
{
    if (outInUse != nullptr)
        *outInUse = false;
    // Only folders that still hold something: no administrator prompt for an empty folder.
    juce::Array<BundleJob> jobs;
    for (const auto& j : makeUninstallJobs(targetVst3Dir, captureVst3Dir))
    {
        bool any = false;
        for (const auto& n : j.removeNames)
            any = any || j.dir.getChildFile(n).exists();
        if (any)
            jobs.add(j);
    }
    if (!runBundleJobs(jobs, outMessage, {}, outInUse))
        return false;
    juce::StringArray dirs;
    for (const auto& j : jobs)
    {
        for (const auto& n : j.removeNames)
            if (j.dir.getChildFile(n).exists())
            {
#if JUCE_WINDOWS
                if (outInUse != nullptr)
                    *outInUse = true;
                outMessage = formatInUseMessage(j.dir);
#else
                outMessage = "Failed to remove " + j.dir.getChildFile(n).getFullPathName() + ".";
#endif
                return false;
            }
        dirs.addIfNotAlreadyThere(j.dir.getFullPathName());
    }
    outMessage = dirs.isEmpty() ? juce::String("Serum Finder plugins were not found in " + targetVst3Dir.getFullPathName() + ".")
                                : ("Serum Finder was removed from " + dirs.joinIntoString(", ") + ".");
    if (const auto appNote = uninstallDesktopApp(); appNote.isNotEmpty())
        outMessage << "\n" << appNote;
    return true;
}

// Runs `python index_library.py --json-progress` and reports parsed progress lines.
// Indexing is resumable, so stopping (or closing the installer) loses at most the presets in flight.
class IndexRunner : public juce::Thread
{
public:
    struct Progress
    {
        int total = 0, indexed = 0, rendered = 0, failed = 0, pending = 0;
        int workers = 0;      // parallel render workers in use (0 = not reported yet)
        juce::String speed;   // indexing speed those workers were sized for
        int etaSeconds = -1;  // time left from the indexer (src/index_eta.py); -1 = still measuring
        juce::String current, log;
        bool done = false;
    };

    // Both are called on the indexer thread; the owner hops to the message thread itself.
    std::function<void(const Progress&)> onProgress;
    std::function<void(bool ok, bool paused, const juce::String& message, const Progress& last)> onFinished;

    explicit IndexRunner(juce::File root) : juce::Thread("SerumFinderIndexer"), projectRoot(std::move(root)) {}
    ~IndexRunner() override
    {
        requestStop();
        stopThread(5000);
    }

    // Non-blocking: safe to call on the message thread. Killing the indexer unblocks the reader
    // (readProcessOutput waits for data or process exit), so run() then reports "paused" through
    // onFinished. On Windows ChildProcess::kill() is just TerminateProcess, so it doesn't race the
    // reader; the lock only covers process.start() vs kill().
    void requestStop()
    {
        signalThreadShouldExit();
        const juce::ScopedLock sl(processLock);
        if (started)
            process.kill();
    }

    void run() override
    {
        Progress last;
        auto pyExe = getVenvPython(projectRoot);
        auto script = projectRoot.getChildFile("index_library.py");
        if (!pyExe.existsAsFile() || !script.existsAsFile())
        {
            finish(false, false, "Python environment not found: " + pyExe.getFullPathName(), last);
            return;
        }
        {
            const juce::ScopedLock sl(processLock);
            if (threadShouldExit())
            {
                finish(false, true, "Paused", last);
                return;
            }
            started = process.start(juce::StringArray { pyExe.getFullPathName(), "-X", "utf8", "-u", script.getFullPathName(), "--json-progress" },
                                    juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr);
        }
        if (!started)
        {
            finish(false, false, "Failed to start the indexer.", last);
            return;
        }

        // Accumulate raw UTF-8 bytes until '\n' so multi-byte characters (e.g. Cyrillic paths) are never split.
        std::string rawPending;
        juce::String lastErrorLine;
        auto handleLine = [&](const juce::String& line) {
            if (line.isEmpty())
                return;
            auto v = juce::JSON::parse(line);
            if (!v.isObject())
            {
                if (!line.contains("%|"))
                    lastErrorLine = line.substring(0, 240);
                return;
            }
            auto pick = [&v](const char* key, int fallback) { return v.hasProperty(key) ? (int) v[key] : fallback; };
            last.total = pick("total", last.total);
            last.indexed = pick("indexed", last.indexed);
            last.rendered = pick("rendered", last.rendered);
            last.failed = pick("failed", last.failed);
            last.pending = pick("pending", last.pending);
            if (v.hasProperty("current_preset"))
                last.current = v["current_preset"].toString();
            if (v.hasProperty("log"))
                last.log = v["log"].toString();
            last.workers = pick("workers", last.workers);
            if (v.hasProperty("eta_seconds"))
                last.etaSeconds = v["eta_seconds"].isVoid() ? -1 : (int) v["eta_seconds"];
            if (v.hasProperty("speed"))
                last.speed = v["speed"].toString();
            last.done = (bool) v.getProperty("done", false);
            if (onProgress)
                onProgress(last);
        };

        // JUCE's Windows readProcessOutput() blocks until the whole buffer is filled (or the process
        // exits), so read a byte at a time on Windows: progress lines then arrive as soon as they're printed.
#if JUCE_WINDOWS
        char buf[1];
#else
        char buf[256];
#endif
        while (!threadShouldExit())
        {
            const int n = process.readProcessOutput(buf, (int) sizeof(buf));
            if (n <= 0)
            {
                if (!process.isRunning())
                    break;
                wait(50);
                continue;
            }
            rawPending.append(buf, (size_t) n);
            size_t nl;
            while ((nl = rawPending.find('\n')) != std::string::npos)
            {
                auto line = juce::String::fromUTF8(rawPending.data(), (int) nl).trim();
                rawPending.erase(0, nl + 1);
                handleLine(line);
            }
        }
        if (!rawPending.empty())
        {
            auto tail = juce::String::fromUTF8(rawPending.data(), (int) rawPending.size()).trim();
            if (tail.isNotEmpty())
                handleLine(tail);
        }

        if (threadShouldExit())
        {
            process.kill();
            finish(false, true, "Paused", last);
            return;
        }
        const auto code = process.getExitCode();
        if (last.done && code == 0)
            finish(true, false, "Done", last);
        else
        {
            const auto detail = last.log.isNotEmpty() ? last.log : lastErrorLine;
            finish(false, false,
                   "The indexer stopped unexpectedly (exit code " + juce::String((int) code) + ")."
                       + (detail.isNotEmpty() ? (" " + detail) : juce::String()),
                   last);
        }
    }

private:
    void finish(bool ok, bool paused, const juce::String& message, const Progress& last)
    {
        if (onFinished)
            onFinished(ok, paused, message, last);
    }

    juce::File projectRoot;
    juce::ChildProcess process;
    juce::CriticalSection processLock;
    bool started = false;
};

const sf::Palette& paletteOf(const juce::Component& c)
{
    static const sf::Palette fallback = sf::makeDarkPalette();
    if (auto* lf = dynamic_cast<sf::LookAndFeel*>(&c.getLookAndFeel()))
        return lf->palette();
    return fallback;
}

void styleButton(juce::Button& b, const juce::String& role) { b.getProperties().set(sf::kRole, role); }

void setTabOrder(std::initializer_list<juce::Component*> controls)
{
    int order = 0;
    for (auto* control : controls)
    {
        control->setExplicitFocusOrder(++order);
        if (dynamic_cast<juce::Button*>(control) != nullptr || dynamic_cast<juce::ListBox*>(control) != nullptr)
            control->setWantsKeyboardFocus(true);
    }
}

void setAccessibleTitle(juce::Component& component, const juce::String& title)
{
    if (component.getTitle() == title)
        return;
    component.setTitle(title);
    if (auto* handler = component.getAccessibilityHandler())
        handler->notifyAccessibilityEvent(juce::AccessibilityEvent::titleChanged);
}

class AccessibleText final : public juce::Component
{
public:
    AccessibleText() { setInterceptsMouseClicks(false, false); }

    void setText(const juce::String& text)
    {
        setTitle(text);
        setVisible(text.isNotEmpty());
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::staticText);
    }
};

bool activateFocusedButton(const juce::KeyPress& key)
{
    if (a11y::is(key, juce::KeyPress::spaceKey))
        if (auto* button = dynamic_cast<juce::Button*>(juce::Component::getCurrentlyFocusedComponent());
            button != nullptr && button->isEnabled() && !button->isCurrentlyBlockedByAnotherModalComponent())
        {
            button->triggerClick();
            return true;
        }
    return false;
}

juce::Font uiFont(float size, bool bold = false) { return juce::Font(juce::FontOptions(size, bold ? juce::Font::bold : juce::Font::plain)); }

// One "label: path  [Change]" line with a found / missing dot.
class PathRow : public juce::Component
{
public:
    std::function<void()> onChange;

    PathRow(const juce::String& title, bool folder) : isFolder(folder)
    {
        caption = title;
        lookAndFeelChanged();
        changeBtn.setWantsKeyboardFocus(true);
        styleButton(changeBtn, sf::kGhost);
        changeBtn.onClick = [this] { if (onChange) onChange(); };
        addAndMakeVisible(changeBtn);
    }

    void setPath(const juce::String& p)
    {
        path = p.trim();
        updateAccessibleTitle();
        repaint();
    }
    const juce::String& getPath() const { return path; }
    juce::Component& firstControl() { return changeBtn; }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        auto r = getLocalBounds().withTrimmedRight(changeBtn.getWidth() + 10);
        const bool ok = path.isNotEmpty() && (isFolder ? juce::File(path).isDirectory() : juce::File(path).exists());
        g.setColour(ok ? p.success : p.warning);
        g.fillEllipse((float) r.getX(), r.getCentreY() - 4.0f, 8.0f, 8.0f);
        r.removeFromLeft(18);
        g.setColour(p.text);
        g.setFont(uiFont(14.0f, true));
        g.drawText(tr(caption.toRawUTF8()), r.removeFromLeft(110), juce::Justification::centredLeft);
        g.setColour(ok ? p.muted : p.warning);
        g.setFont(uiFont(13.0f));
        g.drawText(ok ? path : (path.isEmpty() ? tr("Not found - click Change") : tr("Missing: ") + path), r,
                   juce::Justification::centredLeft, true);
    }

    void resized() override { changeBtn.setBounds(getLocalBounds().removeFromRight(84).reduced(0, 3)); }
    void lookAndFeelChanged() override
    {
        changeBtn.setButtonText(tr("Change"));
        updateAccessibleTitle();
    }

private:
    void updateAccessibleTitle()
    {
        setAccessibleTitle(changeBtn, trf("Change {0}: {1}", { tr(caption.toRawUTF8()),
                           path.isEmpty() ? tr("Path not set") : path }));
        const bool ok = path.isEmpty() || (isFolder ? juce::File(path).isDirectory() : juce::File(path).exists());
        changeBtn.setDescription(ok ? juce::String() : tr("Path not found"));
    }

    juce::String caption, path;
    bool isFolder;
    juce::TextButton changeBtn { "Change" };
};

juce::String folderName(const PresetFolder& folder)
{
    return folder.name.isNotEmpty() ? folder.name : juce::File(folder.path).getFileName();
}

class FolderRow : public juce::Component
{
public:
    std::function<void()> onRemove;

    FolderRow()
    {
        styleButton(removeBtn, sf::kLink);
        // Keyboard users remove the selected item with Delete; the list keeps focus.
        removeBtn.setWantsKeyboardFocus(false);
        removeBtn.setMouseClickGrabsKeyboardFocus(false);
        removeBtn.onClick = [this] { if (auto remove = onRemove) remove(); };
        addAndMakeVisible(removeBtn);
    }

    void setFolder(const PresetFolder& f)
    {
        folder = f;
        lookAndFeelChanged();
        repaint();
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        g.setColour(p.surfaceAlt);
        g.fillRoundedRectangle(getLocalBounds().toFloat().reduced(0, 2), 8.0f);

        // folder glyph
        auto icon = juce::Rectangle<float>(14.0f, getHeight() * 0.5f - 10.0f, 24.0f, 20.0f);
        g.setColour(p.accent.withAlpha(0.85f));
        juce::Path folderPath;
        folderPath.addRoundedRectangle(icon.getX(), icon.getY() + 4.0f, icon.getWidth(), icon.getHeight() - 4.0f, 3.0f);
        folderPath.addRoundedRectangle(icon.getX(), icon.getY(), icon.getWidth() * 0.45f, 8.0f, 2.0f);
        g.fillPath(folderPath);

        auto r = getLocalBounds().reduced(12, 4).withTrimmedLeft(40).withTrimmedRight(40);
        auto countArea = r.removeFromRight(200);
        const bool exists = juce::File(folder.path).isDirectory();
        g.setColour(p.text);
        g.setFont(uiFont(14.0f, true));
        g.drawText(folderName(folder),
                   r.removeFromTop(r.getHeight() / 2), juce::Justification::bottomLeft, true);
        g.setColour(exists ? p.muted : p.warning);
        g.setFont(uiFont(12.0f));
        g.drawText(exists ? folder.path : tr("Folder not found: ") + folder.path, r, juce::Justification::topLeft, true);

        if (folder.presetCount < 0)
            return;
        // "1,779 Serum 1   638 Serum 2" as two coloured chips, right-aligned
        auto chip = [&](int count, const juce::String& label, juce::Colour c) {
            if (count <= 0)
                return;
            auto text = withThousands(count) + " " + label;
            const int w = (int) uiFont(12.0f, true).getStringWidthFloat(text) + 18;
            auto rr = countArea.removeFromRight(w).withSizeKeepingCentre(w, 22).toFloat();
            g.setColour(c.withAlpha(0.16f));
            g.fillRoundedRectangle(rr, 11.0f);
            g.setColour(c);
            g.setFont(uiFont(12.0f, true));
            g.drawText(text, rr, juce::Justification::centred);
            countArea.removeFromRight(6);
        };
        chip(folder.serum2Count, "Serum 2", p.serum2);
        chip(folder.serum1Count, "Serum 1", p.serum1);
        if (folder.presetCount == 0)
        {
            g.setColour(p.warning);
            g.setFont(uiFont(12.0f));
            g.drawText(tr("no presets found"), countArea, juce::Justification::centredRight);
        }
    }

    void resized() override { removeBtn.setBounds(getLocalBounds().reduced(10, 9).removeFromRight(30)); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        // ListBox exposes the named list item; this visual wrapper adds no second item.
        return createIgnoredAccessibilityHandler(*this);
    }

    void lookAndFeelChanged() override
    {
        removeBtn.setTooltip(tr("Remove this folder from the library"));
        setAccessibleTitle(removeBtn, trf("Remove folder {0}: {1}", { folderName(folder), folder.path }));
    }

private:
    PresetFolder folder;
    juce::TextButton removeBtn { u8("\xc3\x97") };
};

class Stepper : public juce::Component
{
public:
    void setStep(int s)
    {
        step = s;
        lookAndFeelChanged();
        repaint();
    }

    void lookAndFeelChanged() override
    {
        setTitle(trf("Step {0} of {1}: {2}", { juce::String(step + 1), "3", stepNames()[step] }));
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::staticText);
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        const auto names = stepNames();
        // The first step starts at the left edge, the last one ends at the right edge, and the
        // lines between them are equally long, whatever the language.
        constexpr float labelX = 30.0f;  // circle (24) + gap
        juce::Array<float> widths;
        float used = 0.0f;
        for (int i = 0; i < names.size(); ++i)
        {
            widths.add(std::ceil(labelX + juce::GlyphArrangement::getStringWidth(uiFont(14.0f, i == step), names[i])) + 1.0f);
            used += widths[i];
        }
        const float gap = juce::jmax(0.0f, ((float) getWidth() - used) / (float) (names.size() - 1));
        float x = 0.0f;
        for (int i = 0; i < names.size(); ++i)
        {
            const float cx = x + 12.0f;
            const float cy = getHeight() * 0.5f;
            const bool done = i < step, active = i == step;
            if (i > 0)
            {
                g.setColour(i <= step ? p.accent : p.border);
                g.fillRoundedRectangle(x - gap + 12.0f, cy - 1.0f, juce::jmax(0.0f, gap - 24.0f), 2.0f, 1.0f);
            }
            g.setColour(done ? p.success : (active ? p.accent : p.surfaceAlt));
            g.fillEllipse(cx - 12.0f, cy - 12.0f, 24.0f, 24.0f);
            if (done)
            {
                juce::Path tick;
                tick.startNewSubPath(cx - 5.0f, cy);
                tick.lineTo(cx - 1.5f, cy + 4.0f);
                tick.lineTo(cx + 5.5f, cy - 4.0f);
                g.setColour(p.dark ? p.bg : juce::Colours::white);
                g.strokePath(tick, juce::PathStrokeType(2.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            else
            {
                g.setColour(active ? p.accentText : p.muted);
                g.setFont(uiFont(13.0f, true));
                g.drawText(juce::String(i + 1), juce::Rectangle<float>(cx - 12.0f, cy - 12.0f, 24.0f, 24.0f), juce::Justification::centred);
            }
            g.setColour(active ? p.text : p.muted);
            g.setFont(uiFont(14.0f, active));
            g.drawText(names[i], juce::Rectangle<float>(x + labelX, 0.0f, widths[i] - labelX, (float) getHeight()), juce::Justification::centredLeft, false);
            x += widths[i] + gap;
        }
    }

private:
    static juce::StringArray stepNames() { return { tr("Setup"), tr("Install & index"), tr("Done") }; }
    int step = 0;
};

void drawSectionTitle(juce::Graphics& g, const sf::Palette& p, juce::Rectangle<int> r, const juce::String& title,
                      const juce::String& hint = {})
{
    g.setColour(p.text);
    g.setFont(uiFont(15.0f, true));
    g.drawText(title, r, juce::Justification::centredLeft);
    if (hint.isNotEmpty())
    {
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        g.drawText(hint, r.withTrimmedLeft((int) uiFont(15.0f, true).getStringWidthFloat(title) + 12), juce::Justification::centredLeft, true);
    }
}

// Checks / prepares the Python side the plugin needs (.venv with requirements.txt).
// Modes: Check (is the venv importable?), Setup (create venv + pip install),
// InstallPython (Windows: winget, per-user Python 3.12; macOS: a private Python 3.12 download;
// no admin needed on either).
class PythonEnvJob : public juce::Thread
{
public:
    enum class Mode { Check, Setup, InstallPython };
    enum class State { Unknown, Ready, NeedsSetup, NoPython, Failed };

    std::function<void(const juce::String& line, bool milestone)> onLine;  // worker thread
    std::function<void(State state, const juce::String& basePython, const juce::String& message)> onDone;  // indexer thread

    PythonEnvJob(juce::File root, Mode m) : juce::Thread("SerumFinderPythonEnv"), projectRoot(std::move(root)), mode(m) {}
    ~PythonEnvJob() override
    {
        // Kill the active child process first so blocking readProcessOutput() unblocks immediately.
        signalThreadShouldExit();
        killActiveProcess();
        stopThread(4000);
    }

    juce::File venvPython() const { return getVenvPython(projectRoot); }

    void run() override
    {
        if (mode == Mode::InstallPython)
        {
#if JUCE_WINDOWS
            emit("Installing Python 3.12 with winget (this can take a few minutes)...");
            int code = runStreaming({ "winget", "install", "-e", "--id", "Python.Python.3.12", "--scope", "user",
                                      "--accept-package-agreements", "--accept-source-agreements", "--disable-interactivity" });
            if (threadShouldExit())
                return;
            if (findBasePython().isEmpty())
            {
                emit("Trying Windows Python launcher (py install 3.12)...");
                const int pyCode = runStreaming({ "py", "install", "3.12" });
                if (threadShouldExit())
                    return;
                if (code != 0)
                    code = pyCode;
            }
            if (code != 0 && findBasePython().isEmpty())
            {
                done(State::NoPython, {}, "Could not auto-install Python 3.12 (exit code " + juce::String(code) +
                                              "). Click Get Python 3.12, then press Check again.");
                return;
            }
            // fall through to Setup with the freshly installed Python
#elif JUCE_MAC
            // A private Python 3.12 just for Serum Finder: no Homebrew, no administrator password, and
            // whatever other Pythons the Mac has (pyenv, uv, conda, ...) do not matter.
            if (!installPrivatePython())
                return;  // installPrivatePython() reported the error
            // fall through to Setup with the freshly installed Python
#else
            done(State::NoPython, {}, "Install Python 3.12 (3.10-3.14 work) and its venv module (python3-venv) with your package manager, then press Check again.");
            return;
#endif
        }

        if (mode == Mode::Check)
        {
            if (venvPython().existsAsFile() && venvIsCompatible() && depsImport())
            {
                done(State::Ready, {}, "Python environment is ready.");
                return;
            }
            juce::String incompatibleNote;
            const auto base = findBasePython(&incompatibleNote);
            if (base.isEmpty())
            {
                done(State::NoPython, {},
                     incompatibleNote.isNotEmpty()
                         ? incompatibleNote
                         : "Python 3.12 (64-bit) is required and was not found.");
                return;
            }
            done(State::NeedsSetup, base, "Python found. Serum Finder's components still need to be installed.");
            return;
        }

        // Setup
        juce::String incompatibleNote;
        auto base = findBasePython(&incompatibleNote);
        const auto venvDir = projectRoot.getChildFile(".venv");
        // Verify compatibility and pip: an interrupted or incompatible venv (e.g. Python 3.15) must be replaced cleanly.
        const bool venvOk = venvPython().existsAsFile() && venvIsCompatible();
        const bool needCreate = !venvOk || !venvHasPip();
        if (threadShouldExit())
            return;
        if (needCreate)
        {
            if (base.isEmpty())
            {
                done(State::NoPython, {},
                     incompatibleNote.isNotEmpty()
                         ? incompatibleNote
                         : "Python 3.12 (64-bit) is required and was not found.");
                return;
            }
            emit("Creating Python environment...");
            if (!venvOk && venvDir.exists())
                venvDir.deleteRecursively();
            juce::StringArray venvCmd { base, "-X", "utf8", "-m", "venv" };
            if (venvDir.exists())
                venvCmd.add("--clear");
            venvCmd.add(venvDir.getFullPathName());
            int venvRc = runStreaming(venvCmd);
            if (venvRc != 0 && !threadShouldExit() && venvDir.exists())
            {
                venvDir.deleteRecursively();
                venvRc = runStreaming({ base, "-X", "utf8", "-m", "venv", venvDir.getFullPathName() });
            }
            if (venvRc != 0 || threadShouldExit())
            {
                done(State::Failed, base, "Could not create the Python environment.");
                return;
            }
        }
        emit("Installing components (numpy, librosa, torch, DawDreamer...). First time can take 5-15 minutes.");
        // --prefer-binary: newest releases of llvmlite / numba / cbor2 ship arm64-only macOS wheels, so on
        // Intel Macs pip would try (and fail) to compile them; take the newest version with a wheel instead.
        juce::StringArray pipCmd { venvPython().getFullPathName(), "-X", "utf8", "-m", "pip", "install", "--disable-pip-version-check",
                                   "--prefer-binary", "--no-compile", "-r", projectRoot.getChildFile("requirements.txt").getFullPathName() };
#if ! JUCE_WINDOWS && ! JUCE_MAC
        // Linux: PyPI's torch wheel pulls ~3 GB of CUDA libraries; the backend runs on the CPU only.
        pipCmd.addArray({ "--extra-index-url", "https://download.pytorch.org/whl/cpu" });
#endif
        const int code = runStreaming(pipCmd);
        if (threadShouldExit())
            return;
        const auto pipLastLine = lastLine;  // depsImport() emits its own status line
        const auto pipErrLine = lastErrorLine;
        if (code != 0)
        {
            const auto errDetail = pipErrLine.isNotEmpty() ? pipErrLine : pipLastLine;
            done(State::Failed, base, "Installing components failed\n" + errDetail);
            return;
        }
        if (!depsImport())
        {
            const auto errDetail = pipErrLine.isNotEmpty() ? pipErrLine : pipLastLine;
            done(State::Failed, base, "Components installed, but Python cannot import them.\n" + errDetail);
            return;
        }
        done(State::Ready, base, "Python environment is ready.");
    }

private:
    void killActiveProcess()
    {
        std::shared_ptr<juce::ChildProcess> p;
        {
            const juce::ScopedLock sl(processLock);
            p = activeProc;
        }
        if (p != nullptr)
            p->kill();
    }

    void emit(const juce::String& line, bool milestone = true)
    {
        lastLine = line;
        if (line.startsWithIgnoreCase("ERROR:")
            || line.containsIgnoreCase("No matching distribution")
            || line.containsIgnoreCase("Could not find a version"))
        {
            lastErrorLine = line;
        }
        if (onLine)
            onLine(line, milestone);
    }

    void done(State s, const juce::String& base, const juce::String& msg)
    {
        if (onDone && !threadShouldExit())
            onDone(s, base, msg);
    }

    int runStreaming(const juce::StringArray& cmd)
    {
        lastErrorLine.clear();
        auto p = std::make_shared<juce::ChildProcess>();
        {
            const juce::ScopedLock sl(processLock);
            if (threadShouldExit())
                return -1;
            if (!p->start(cmd, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr))
                return -1;
            activeProc = p;
        }
        struct ActiveGuard
        {
            juce::CriticalSection& lock;
            std::shared_ptr<juce::ChildProcess>& slot;
            ~ActiveGuard()
            {
                const juce::ScopedLock sl(lock);
                slot.reset();
            }
        } guard { processLock, activeProc };

        // Read 1 byte at a time on Windows into a raw UTF-8 byte buffer so lines appear immediately
        // (JUCE's Windows readProcessOutput blocks until the full buffer fills) without splitting UTF-8.
        std::string rawPending;
#if JUCE_WINDOWS
        char buf[1];
#else
        char buf[256];
#endif
        while (!threadShouldExit())
        {
            const int n = p->readProcessOutput(buf, (int) sizeof(buf));
            if (n <= 0)
            {
                if (!p->isRunning())
                    break;
                wait(50);
                continue;
            }
            rawPending.append(buf, (size_t) n);
            size_t nl;
            while ((nl = rawPending.find_first_of("\r\n")) != std::string::npos)
            {
                auto line = juce::String::fromUTF8(rawPending.data(), (int) nl).trim();
                rawPending.erase(0, nl + 1);
                if (line.length() > 2)
                    emit(line.substring(0, 140), line.startsWith("Installing collected packages:"));
            }
        }
        if (!rawPending.empty() && !threadShouldExit())
        {
            auto tail = juce::String::fromUTF8(rawPending.data(), (int) rawPending.size()).trim();
            if (tail.length() > 2)
                emit(tail.substring(0, 140), tail.startsWith("Installing collected packages:"));
        }
        if (threadShouldExit())
        {
            p->kill();
            return -1;
        }
        return (int) p->getExitCode();
    }

    juce::String captureOutput(const juce::StringArray& cmd, int timeoutMs)
    {
        auto p = std::make_shared<juce::ChildProcess>();
        {
            const juce::ScopedLock sl(processLock);
            if (threadShouldExit())
                return {};
            if (!p->start(cmd, juce::ChildProcess::wantStdOut))
                return {};
            activeProc = p;
        }
        struct ActiveGuard
        {
            juce::CriticalSection& lock;
            std::shared_ptr<juce::ChildProcess>& slot;
            ~ActiveGuard()
            {
                const juce::ScopedLock sl(lock);
                slot.reset();
            }
        } guard { processLock, activeProc };

        // Commands run through captureOutput print only a single short line (<100 bytes), so waiting
        // on process exit enforces timeoutMs and threadShouldExit() reliably even if a child hangs
        // without printing anything (unlike readProcessOutput, which blocks until the buffer fills).
        const double deadlineMs = juce::Time::getMillisecondCounterHiRes() + (double) timeoutMs;
        while (!p->waitForProcessToFinish(50))
        {
            if (threadShouldExit() || juce::Time::getMillisecondCounterHiRes() > deadlineMs)
            {
                p->kill();
                return {};
            }
        }
        if (threadShouldExit())
            return {};
        const auto text = p->readAllProcessOutput().trim();
        return p->getExitCode() == 0 ? text : juce::String();
    }

    bool venvHasPip()
    {
        return captureOutput({ venvPython().getFullPathName(), "-X", "utf8", "-m", "pip", "--version" }, 20000).isNotEmpty();
    }

    bool depsImport()
    {
        emit("Checking Python components...");
        return captureOutput({ venvPython().getFullPathName(), "-X", "utf8", "-c",
                               "import numpy, librosa, soundfile, torch, transformers, onnxruntime, dawdreamer, pedalboard, fastapi, uvicorn, "
                               "serum2_preset_loader, dotenv, multipart; print('ok')" },
                             600000)  // the first import also compiles every module (pip ran with --no-compile)
                   .endsWith("ok");
    }

#if JUCE_MAC
    // Serum Finder's own Python: ~/Library/Application Support/SerumFinder/python. The venv links to it,
    // so it must stay where it is.
    static juce::File privatePythonDir() { return appDataDir().getChildFile("python"); }
    static juce::File privatePythonExe() { return privatePythonDir().getChildFile("bin/python3.12"); }

    // Downloads a relocatable CPython 3.12 build (python-build-standalone, the builds uv installs),
    // checks its SHA-256 and unpacks it into privatePythonDir(). Pinned release; bump all four
    // values together. The slice matches the one this Setup runs as, like python_arch in backend.json.
    bool installPrivatePython()
    {
        static constexpr const char* kRelease = "20261211";
        static constexpr const char* kVersion = "3.12.16";
       #if defined(__arm64__) || defined(__aarch64__)
        static constexpr const char* kTriple = "aarch64-apple-darwin";
        static constexpr const char* kSha256 = "d23c2f686408b109ed02e3ad3aa23cbd7dcc2da2cc98b52a7992f1b368a74d97";
       #else
        static constexpr const char* kTriple = "x86_64-apple-darwin";
        static constexpr const char* kSha256 = "d642d077d284f2cb95c9ddef23f186257f3383ea6a8d249c54cb4129f6f0a88e";
       #endif
        const juce::String fileName = juce::String("cpython-") + kVersion + "+" + kRelease + "-" + kTriple + "-install_only.tar.gz";
        const juce::String url = juce::String("https://github.com/astral-sh/python-build-standalone/releases/download/")
                               + kRelease + "/" + juce::URL::addEscapeChars(fileName, false);

        const auto root = appDataDir();
        const auto archive = root.getChildFile("python-download.tar.gz");
        const auto staging = root.getChildFile("python-staging");
        struct Cleanup
        {
            juce::File a, s;
            ~Cleanup() { a.deleteFile(); s.deleteRecursively(); }
        } cleanup { archive, staging };

        auto fail = [this](const juce::String& msg) {
            if (!threadShouldExit())
                done(State::NoPython, {}, msg);
            return false;
        };

        if (!root.createDirectory())
            return fail("Could not create " + root.getFullPathName() + ".");
        archive.deleteFile();
        staging.deleteRecursively();

        // curl, not juce::URL: no quarantine flag on the archive, and it follows GitHub's redirects.
        emit("Downloading Python 3.12 for Serum Finder (about 22 MB)...");
        const int curlRc = runStreaming({ "/usr/bin/curl", "--location", "--fail", "--silent", "--show-error",
                                          "--retry", "3", "--connect-timeout", "30",
                                          "--output", archive.getFullPathName(), url });
        if (threadShouldExit())
            return false;
        if (curlRc != 0 || !archive.existsAsFile())
            return fail("Could not download Python 3.12. Check the internet connection and press Install Python 3.12 again.");

        const auto shaOut = captureOutput({ "/usr/bin/shasum", "-a", "256", archive.getFullPathName() }, 60000);
        if (threadShouldExit())
            return false;
        if (!shaOut.upToFirstOccurrenceOf(" ", false, false).trim().equalsIgnoreCase(kSha256))
            return fail("The downloaded Python 3.12 is damaged (checksum mismatch). Press Install Python 3.12 again.");

        emit("Unpacking Python 3.12...");
        if (!staging.createDirectory())
            return fail("Could not create " + staging.getFullPathName() + ".");
        const int tarRc = runStreaming({ "/usr/bin/tar", "-xzf", archive.getFullPathName(), "-C", staging.getFullPathName() });
        if (threadShouldExit())
            return false;
        const auto unpacked = staging.getChildFile("python");
        if (tarRc != 0 || !unpacked.getChildFile("bin/python3.12").existsAsFile())
            return fail("Could not unpack Python 3.12.");

        // Replace an older private copy: a venv on it is checked and rebuilt by Setup if needed.
        if (privatePythonDir().exists() && !privatePythonDir().deleteRecursively())
            return fail("Could not replace " + privatePythonDir().getFullPathName() + ". Close Serum Finder and your DAW, then try again.");
        if (!unpacked.moveFileTo(privatePythonDir()))
            return fail("Could not move Python 3.12 into " + privatePythonDir().getFullPathName() + ".");

        if (!probePython({ privatePythonExe().getFullPathName() }).ok)
            return fail("The downloaded Python 3.12 does not start on this Mac.");
        emit("Python 3.12 installed.");
        return true;
    }
#endif

    struct ProbeInfo
    {
        bool ok = false;
        juce::String version;
        int bits = 0;
        bool gil = true;
        juce::String exe;
    };

    static const char* compatProbeScript()
    {
        return "import platform, struct, sys; "
               "v = sys.version_info[:2]; "
               "gil = getattr(sys, '_is_gil_enabled', lambda: True)(); "
               "bits = struct.calcsize('P') * 8; "
               "mac = tuple(int(x) for x in platform.mac_ver()[0].split('.')[:2] if x.isdigit()) if sys.platform == 'darwin' else (); "
               "max_v = ((3, 12) if (platform.machine().lower() in ('x86_64', 'amd64') or (mac and mac < (13, 0))) "
               "else ((3, 13) if (mac and mac < (14, 0)) else (3, 14))) if sys.platform == 'darwin' else (3, 14); "
               "ok = (3, 10) <= v <= max_v and bits == 64 and gil; "
               "print(('%s|%d.%d|%d|%d|%s') % ('OK' if ok else 'BAD', v[0], v[1], bits, int(gil), sys.executable))";
    }

    ProbeInfo probePython(const juce::StringArray& prefixCmd)
    {
        ProbeInfo info;
        if (threadShouldExit())
            return info;
        juce::StringArray cmd(prefixCmd);
        cmd.add("-X");
        cmd.add("utf8");
        cmd.add("-c");
        cmd.add(compatProbeScript());
        const auto out = captureOutput(cmd, 15000);
        if (out.isEmpty())
            return info;

        juce::StringArray lines;
        lines.addLines(out);
        juce::String line;
        for (int i = lines.size() - 1; i >= 0; --i)
        {
            if (lines[i].trim().isNotEmpty())
            {
                line = lines[i].trim();
                break;
            }
        }
        juce::StringArray parts;
        parts.addTokens(line, "|", "");
        if (parts.size() < 5)
            return info;

        const juce::String status = parts[0].trim();
        info.version = parts[1].trim();
        info.bits = parts[2].trim().getIntValue();
        info.gil = parts[3].trim().getIntValue() != 0;
        info.exe = parts[4].trim();
#if JUCE_WINDOWS
        if (info.exe.containsIgnoreCase("WindowsApps"))
            return ProbeInfo {};
#endif
        if (info.exe.isEmpty() || !juce::File(info.exe).existsAsFile())
            return ProbeInfo {};
        info.ok = (status == "OK");
        return info;
    }

    bool venvIsCompatible()
    {
        return probePython({ venvPython().getFullPathName() }).ok;
    }

    static juce::String formatIncompatibleMessage(const ProbeInfo& p)
    {
        if (p.bits > 0 && p.bits != 64)
            return "Found " + juce::String(p.bits) + "-bit Python " + p.version + ". 64-bit Python 3.12 is required.";
        if (!p.gil)
            return "Found free-threaded Python " + p.version + " (not supported). Install standard Python 3.12.";
        return "Found Python " + p.version + ", which is not supported by all components. Install Python 3.12.";
    }

    // A real 64-bit GIL-enabled Python compatible with dawdreamer / torch / onnxruntime, as an absolute path.
    juce::String findBasePython(juce::String* outIncompatibleNote = nullptr)
    {
        auto tryCmd = [&](const juce::StringArray& prefix) -> juce::String {
            const auto info = probePython(prefix);
            if (info.ok)
                return info.exe;
            if (info.exe.isNotEmpty() && outIncompatibleNote != nullptr && outIncompatibleNote->isEmpty())
                *outIncompatibleNote = formatIncompatibleMessage(info);
            return {};
        };
        auto tryFile = [&](const juce::File& exe) -> juce::String {
            if (!exe.existsAsFile())
                return {};
            return tryCmd({ exe.getFullPathName() });
        };

#if JUCE_WINDOWS
        for (const auto* ver : { "3.12", "3.13", "3.11", "3.14", "3.10" })
        {
            if (auto hit = tryCmd({ "py", "-" + juce::String(ver) + "-64" }); hit.isNotEmpty())
                return hit;
            if (auto hit = tryCmd({ "py", "-" + juce::String(ver) }); hit.isNotEmpty())
                return hit;
        }

        const auto localAppData = getStandaloneRoot().getParentDirectory();
        const auto localPrograms = localAppData.getChildFile("Programs/Python");
        const auto localPyMgr = localAppData.getChildFile("Python");
        const auto progFiles = juce::File::getSpecialLocation(juce::File::globalApplicationsDirectory);

        for (const auto* ver : { "3.12", "3.13", "3.11", "3.14", "3.10" })
        {
            const juce::String compact = juce::String(ver).replace(".", "");
            for (const auto& cand : {
                     localPrograms.getChildFile("Python" + compact + "/python.exe"),
                     localPyMgr.getChildFile("pythoncore-" + juce::String(ver) + "-64/python.exe"),
                     progFiles.getChildFile("Python" + compact + "/python.exe"),
                     juce::File("C:\\Python" + compact + "\\python.exe"),
                 })
            {
                if (auto hit = tryFile(cand); hit.isNotEmpty())
                    return hit;
            }
        }

        for (const auto& cmd : { juce::StringArray { "py", "-3" }, juce::StringArray { "python" } })
        {
            if (auto hit = tryCmd(cmd); hit.isNotEmpty())
                return hit;
        }

        auto dirs = localPrograms.findChildFiles(juce::File::findDirectories, false, "Python3*");
        std::sort(dirs.begin(), dirs.end(), [](const juce::File& a, const juce::File& b) {
            return a.getFileName().substring(7).getIntValue() > b.getFileName().substring(7).getIntValue();
        });
        for (const auto& dir : dirs)
        {
            if (dir.getFileName().substring(7).getIntValue() < 10)
                continue;
            if (auto hit = tryFile(dir.getChildFile("python.exe")); hit.isNotEmpty())
                return hit;
        }
        return {};
#elif JUCE_MAC
        // Finder-launched .app bundles have minimal PATH, so check known install locations explicitly.
        juce::StringArray candidates;
        candidates.add(privatePythonExe().getFullPathName());  // Serum Finder's own copy (Install Python 3.12)
        for (const auto* ver : { "3.12", "3.11", "3.13", "3.14", "3.10" })
        {
            candidates.add("/Library/Frameworks/Python.framework/Versions/" + juce::String(ver) + "/bin/python3");
            candidates.add("/opt/homebrew/opt/python@" + juce::String(ver) + "/bin/python" + ver);
            candidates.add("/opt/homebrew/bin/python" + juce::String(ver));
            candidates.add("/usr/local/opt/python@" + juce::String(ver) + "/bin/python" + ver);
            candidates.add("/usr/local/bin/python" + juce::String(ver));
        }
        candidates.add("/opt/homebrew/bin/python3");
        candidates.add("/usr/local/bin/python3");
        candidates.add(juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                           .getChildFile(".pyenv/shims/python3").getFullPathName());
        candidates.add("/Library/Frameworks/Python.framework/Versions/Current/bin/python3");
        if (juce::File("/Library/Developer/CommandLineTools/usr/bin/python3").existsAsFile()
            || juce::File("/Applications/Xcode.app").isDirectory())
            candidates.add("/usr/bin/python3");

        for (const auto& cand : candidates)
        {
            if (auto hit = tryFile(juce::File(cand)); hit.isNotEmpty())
                return hit;
        }
        return {};
#else
        for (const auto* name : { "python3.12", "python3.13", "python3.11", "python3.14", "python3.10", "python3", "python" })
        {
            if (auto hit = tryCmd({ name }); hit.isNotEmpty())
                return hit;
        }
        return {};
#endif
    }

    juce::File projectRoot;
    Mode mode;
    juce::CriticalSection processLock;
    std::shared_ptr<juce::ChildProcess> activeProc;
    juce::String lastLine;
    juce::String lastErrorLine;
};

// Status strip at the top of the setup page.
class PythonBanner : public juce::Component,
                     public juce::SettableTooltipClient
{
public:
    std::function<void()> onSetup, onInstallPython, onDownload, onRecheck, onActionsHidden;

    PythonBanner()
    {
        for (auto* b : { &primaryBtn, &secondaryBtn })
            addChildComponent(b);
        setTabOrder({ &primaryBtn, &secondaryBtn });
        styleButton(primaryBtn, sf::kPrimary);
        styleButton(secondaryBtn, sf::kGhost);
        progress.setPercentageDisplay(false);
        addChildComponent(progress);
    }

    void setState(PythonEnvJob::State s, bool busy, const juce::String& message)
    {
        state = s;
        isBusy = busy;
        rawMessage = message;
        const int nl = message.indexOfChar('\n');
        if (nl >= 0)
        {
            text = message.substring(0, nl).trim();
            detail = message.substring(nl + 1).trim();
        }
        else
        {
            text = message;
            detail.clear();
        }
        setTooltip(detail.isNotEmpty() ? (text + "\n" + detail) : text);
        const bool hasPrimary = !busy && (s == PythonEnvJob::State::NeedsSetup || s == PythonEnvJob::State::NoPython
                                          || s == PythonEnvJob::State::Failed);
        const bool hasSecondary = !busy && (s == PythonEnvJob::State::Failed
#if JUCE_MAC || JUCE_WINDOWS
                                            || s == PythonEnvJob::State::NoPython
#endif
        );
        if (!busy && s == PythonEnvJob::State::NeedsSetup)
            show(primaryBtn, tr("Install components"), onSetup);
        else if (!busy && s == PythonEnvJob::State::NoPython)
        {
#if JUCE_MAC || JUCE_WINDOWS
            show(primaryBtn, tr("Install Python 3.12"), onInstallPython);
            show(secondaryBtn, tr("Check again"), onRecheck);
#else
            // Linux: Python comes from the distro's package manager; setup cannot install it.
            show(primaryBtn, tr("Check again"), onRecheck);
#endif
        }
        else if (!busy && s == PythonEnvJob::State::Failed)
        {
            show(primaryBtn, tr("Try again"), onSetup);
            show(secondaryBtn, tr("Get Python 3.12"), onDownload);
        }
        if (!hasPrimary && hasKeyboardFocus(true) && onActionsHidden)
            onActionsHidden();
        else if (!hasSecondary && secondaryBtn.hasKeyboardFocus(false) && primaryBtn.isShowing())
            primaryBtn.grabKeyboardFocus();
        primaryBtn.setVisible(hasPrimary);
        secondaryBtn.setVisible(hasSecondary);
        progress.setVisible(busy);
        setAccessibleTitle(*this, trMessage(text));
        setDescription(secondaryText());
        progress.setTitle(trMessage(text));
        resized();
        repaint();
    }

    void setDetail(const juce::String& d)
    {
        detail = d;
        setDescription(secondaryText());
        repaint();
    }

    juce::Component* firstAction() { return primaryBtn.isVisible() ? &primaryBtn : nullptr; }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::group);
    }

    bool isReady() const { return state == PythonEnvJob::State::Ready && !isBusy; }

    void lookAndFeelChanged() override
    {
        // the language may have changed: rebuild the button labels (keeps the progress detail)
        const auto keepDetail = detail;
        setState(state, isBusy, rawMessage);
        if (isBusy)
            setDetail(keepDetail);
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        auto col = isBusy ? p.accent
                          : (state == PythonEnvJob::State::Ready ? p.success
                                                                 : (state == PythonEnvJob::State::Unknown ? p.muted : p.warning));
        if (state == PythonEnvJob::State::Failed && !isBusy)
            col = p.danger;
        auto r = getLocalBounds().toFloat();
        g.setColour(col.withAlpha(p.dark ? 0.12f : 0.12f));
        g.fillRoundedRectangle(r, 10.0f);
        g.setColour(col);
        g.fillRoundedRectangle(r.removeFromLeft(4.0f), 2.0f);

        auto t = textArea;
        g.setColour(p.text);
        g.setFont(uiFont(14.0f, true));
        g.drawText(trMessage(text), t.removeFromTop(t.getHeight() / 2 + 2), juce::Justification::bottomLeft, true);
        g.setColour(p.muted);
        g.setFont(uiFont(12.5f));
        g.drawText(secondaryText(), t, juce::Justification::topLeft, true);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(16, 10);
        r.removeFromLeft(4);
        if (secondaryBtn.isVisible())
        {
            secondaryBtn.setBounds(r.removeFromRight(110).withSizeKeepingCentre(110, 32));
            r.removeFromRight(8);
        }
        if (primaryBtn.isVisible())
        {
            primaryBtn.setBounds(r.removeFromRight(170).withSizeKeepingCentre(170, 32));
            r.removeFromRight(12);
        }
        if (progress.isVisible())
        {
            progress.setBounds(r.removeFromRight(140).withSizeKeepingCentre(140, 6));
            r.removeFromRight(12);
        }
        textArea = r;
    }

private:
    juce::String secondaryText() const
    {
        if (detail.isNotEmpty())
            return trMessage(detail);
        if (state == PythonEnvJob::State::NoPython)
        {
#if JUCE_MAC
            return tr("Downloads Python 3.12 just for Serum Finder (about 22 MB). No password needed.");
#elif JUCE_WINDOWS
            return tr("Installs per-user, no admin needed. Or get it from python.org and press Check again.");
#else
            return tr("Install Python 3.12 (3.10-3.14 work) and its venv module (python3-venv) with your package manager, then press Check again.");
#endif
        }
        return state == PythonEnvJob::State::Ready ? tr("Python and all components found.") : juce::String();
    }

    void show(juce::TextButton& b, const juce::String& label, std::function<void()>& action)
    {
        b.setButtonText(label);
        setAccessibleTitle(b, label);
        b.onClick = [&action] { if (action) action(); };
        b.setVisible(true);
    }

    PythonEnvJob::State state = PythonEnvJob::State::Unknown;
    bool isBusy = false;
    juce::String text { "Checking Python environment..." }, detail, rawMessage { "Checking Python environment..." };
    double progressValue = -1.0;
    juce::ProgressBar progress { progressValue };
    juce::TextButton primaryBtn, secondaryBtn;
    juce::Rectangle<int> textArea;
};

// ---------------------------------------------------------------- Step 1
class SetupPage : public juce::Component, private juce::ListBoxModel
{
public:
    std::function<void()> onInstall, onUninstall, onForceClose;
    DetectedEnv env;

    SetupPage()
    {
        env = detectEnvironment();
        mergeExistingConfig(env);

        s1Row.setPath(env.s1Plugin);
        s2Row.setPath(env.s2Plugin);
        vst3Row.setPath(env.defaultVst3Dir);
        // Capture effect: the folder used last time, else the instrument's VST3 folder.
        {
            const auto saved = loadSavedCaptureDir();
            captureRow.setPath(saved.isNotEmpty() ? saved : env.defaultVst3Dir);
        }
#if JUCE_MAC
        s1Row.onChange = [this] { choose(s1Row.firstControl(), false, "Select Serum 1 (Serum.vst or Serum.vst3)", "*.vst;*.vst3", [this](juce::File f) { s1Row.setPath(f.getFullPathName()); }); };
        s2Row.onChange = [this] { choose(s2Row.firstControl(), false, "Select Serum 2 (Serum2.vst3)", "*.vst3", [this](juce::File f) { s2Row.setPath(f.getFullPathName()); }); };
#elif JUCE_WINDOWS
        s1Row.onChange = [this] { choose(s1Row.firstControl(), false, "Select Serum 1 (Serum_x64.dll or Serum.vst3)", "*.dll;*.vst3", [this](juce::File f) { s1Row.setPath(f.getFullPathName()); }); };
        s2Row.onChange = [this] { choose(s2Row.firstControl(), true, "Select the Serum2.vst3 folder", "*.vst3", [this](juce::File f) { s2Row.setPath(f.getFullPathName()); }); };
#else
        // yabridge wrappers: ~/.vst3/yabridge/Serum.vst3 (a folder) or ~/.vst/yabridge/Serum_x64.so
        s1Row.onChange = [this] { choose(s1Row.firstControl(), true, "Select Serum.vst3 (yabridge: ~/.vst3/yabridge)", "*.vst3", [this](juce::File f) { s1Row.setPath(f.getFullPathName()); }); };
        s2Row.onChange = [this] { choose(s2Row.firstControl(), true, "Select Serum2.vst3 (yabridge: ~/.vst3/yabridge)", "*.vst3", [this](juce::File f) { s2Row.setPath(f.getFullPathName()); }); };
#endif
        vst3Row.onChange = [this] {
            choose(vst3Row.firstControl(), true, tr("Select the VST3 folder for Serum Finder (instrument)"), {}, [this](juce::File f) {
                // The capture effect follows the instrument unless it was put somewhere else.
                if (captureRow.getPath() == vst3Row.getPath())
                    captureRow.setPath(f.getFullPathName());
                vst3Row.setPath(f.getFullPathName());
                refreshInUseWarning();
            });
        };
        captureRow.onChange = [this] {
            choose(captureRow.firstControl(), true, tr("Select the VST3 folder for Serum Finder Capture (mixer effect)"), {}, [this](juce::File f) {
                captureRow.setPath(f.getFullPathName());
                refreshInUseWarning();
            });
        };
        for (auto* c : { &s1Row, &s2Row, &vst3Row, &captureRow })
            addAndMakeVisible(c);

        folderList.setModel(this);
        folderList.onFocus = [this] {
            if (env.folders.isEmpty())
                return;
            const int row = folderList.getSelectedRow();
            if (row < 0)
                folderList.selectRow(0);
            else
                selectedRowsChanged(row);
        };
        folderList.setRowHeight(52);
        addAndMakeVisible(folderList);

        styleButton(addFolderBtn, sf::kGhost);
        addFolderBtn.onClick = [this] { addFolder(); };
        addAndMakeVisible(addFolderBtn);

        styleButton(installBtn, sf::kPrimary);
        installBtn.onClick = [this] { if (onInstall) onInstall(); };
        addAndMakeVisible(installBtn);

        styleButton(uninstallBtn, sf::kLink);
        uninstallBtn.onClick = [this] { if (onUninstall) onUninstall(); };
        addAndMakeVisible(uninstallBtn);

        errorLabel.setColour(juce::Label::textColourId, juce::Colours::transparentBlack);
        errorLabel.setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(errorLabel);
        addChildComponent(dawWarning);
        addChildComponent(estimateText);

        styleButton(forceCloseBtn, sf::kDanger);
        forceCloseBtn.onClick = [this] { if (onForceClose) onForceClose(); };
        addChildComponent(forceCloseBtn);

#if JUCE_WINDOWS
        cfaToggle.setToggleState(true, juce::dontSendNotification);
        addAndMakeVisible(cfaToggle);
#else
        cfaToggle.setToggleState(false, juce::dontSendNotification);
        addChildComponent(cfaToggle);
#endif

        pyBanner.onSetup = [this] { runPythonJob(PythonEnvJob::Mode::Setup); };
        pyBanner.onInstallPython = [this] { runPythonJob(PythonEnvJob::Mode::InstallPython); };
        pyBanner.onRecheck = [this] { runPythonJob(PythonEnvJob::Mode::Check); };
        pyBanner.onDownload = [] { juce::URL("https://www.python.org/downloads/release/python-31210/").launchInDefaultBrowser(); };
        pyBanner.onActionsHidden = [this] { s1Row.firstControl().grabKeyboardFocus(); };
        addAndMakeVisible(pyBanner);
        setTabOrder({ &pyBanner, &s1Row, &s2Row, &addFolderBtn, &folderList, &forceCloseBtn,
                      &vst3Row, &captureRow, &cfaToggle, &uninstallBtn, &installBtn });

        relabel();
        recount();
        if (env.extractError.isNotEmpty())
            showError(env.extractError);
        else
            refreshInUseWarning();
        runPythonJob(PythonEnvJob::Mode::Check);
    }

    ~SetupPage() override { folderList.setModel(nullptr); pyJob.reset(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::group);
    }

    bool isPreparingPython() const { return pyJob != nullptr; }

    juce::Component& firstControl()
    {
        if (auto* action = pyBanner.firstAction())
            return *action;
        return s1Row.firstControl();
    }

    juce::String s1Plugin() const { return s1Row.getPath(); }
    juce::String s2Plugin() const { return s2Row.getPath(); }
    juce::File vst3Dir() const { return juce::File(vst3Row.getPath()); }
    juce::File captureDir() const
    {
        return captureRow.getPath().isNotEmpty() ? juce::File(captureRow.getPath()) : vst3Dir();
    }
    juce::Array<juce::File> installDirs() const
    {
        juce::Array<juce::File> dirs { vst3Dir() };
        dirs.addIfNotAlreadyThere(captureDir());
        return dirs;
    }
    const juce::Array<PresetFolder>& folders() const { return env.folders; }
    int totalPresets() const { return total; }
    bool allowDefenderCfa() const
    {
#if JUCE_WINDOWS
        return cfaToggle.getToggleState();
#else
        return false;
#endif
    }

    void showError(const juce::String& message, bool showForceClose = false)
    {
        errorLabel.setText(trMessage(message), juce::dontSendNotification);
        errorLabel.setColour(juce::Label::textColourId, paletteOf(*this).danger);
        setForceCloseVisible(showForceClose);
        forceCloseBtn.setEnabled(true);
        announcer.say(errorLabel.getText());
        resized();
        repaint();
    }

    void showStatus(const juce::String& message, bool success)
    {
        errorLabel.setText(message, juce::dontSendNotification);
        errorLabel.setColour(juce::Label::textColourId, success ? paletteOf(*this).success : paletteOf(*this).danger);
        setForceCloseVisible(false);
        announcer.say(message);
        resized();
        repaint();
    }

    void forceClose(const juce::Array<LockingProcess>& approved)
    {
        if (forceCloseBtn.hasKeyboardFocus(false))
            vst3Row.firstControl().grabKeyboardFocus();
        forceCloseBtn.setEnabled(false);
        juce::String summary;
        bool ok = true;
        for (const auto& dir : installDirs())
        {
            juce::String part;
            ok = forceCloseLockingProcesses(dir, env.projectRoot, approved, part) && ok;
            if (part.isNotEmpty() && !summary.contains(part))
                summary << (summary.isEmpty() ? "" : " ") << part;
        }
        showStatus(summary, ok);
    }

    void clearError()
    {
        errorLabel.setText({}, juce::dontSendNotification);
        setForceCloseVisible(false);
        resized();
    }

    void setBusy(bool busy)
    {
        installBusy = busy;
        updateInstallEnabled();
        installBtn.setButtonText(busy ? tr("Installing...") : tr("Install"));
    }

    void lookAndFeelChanged() override
    {
        relabel();
        folderList.updateContent();
        folderList.repaint();
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        drawSectionTitle(g, p, pluginsTitle, tr("Serum plugins"), tr("presets are rendered through these"));
        drawSectionTitle(g, p, foldersTitle, tr("Preset folders"), tr("every preset in them becomes searchable"));
#if JUCE_MAC
        drawSectionTitle(g, p, destTitle, tr("Install to"), tr("VST3 folders (AU for Logic Pro goes to the matching Components folder)"));
#else
        drawSectionTitle(g, p, destTitle, tr("Install to"), tr("VST3 folders: the instrument, and Capture (effect for a track or the master)"));
#endif
        if (env.folders.isEmpty())
        {
            g.setColour(p.muted);
            g.setFont(uiFont(13.0f));
            g.drawText(tr("No preset folders yet - add the folders that contain your .fxp / .SerumPreset files."),
                       folderList.getBounds(), juce::Justification::centred);
        }

        g.setColour(p.warning);
        g.setFont(uiFont(12.5f));
        g.drawText(dawWarning.getTitle(), dawHintArea, juce::Justification::centredLeft, true);

        g.setColour(p.border);
        g.fillRect(footerLine);
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        g.drawText(estimateText.getTitle(), summaryArea, juce::Justification::centredRight, true);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(28, 18);
        pyBanner.setBounds(r.removeFromTop(58));
        r.removeFromTop(16);
        auto footer = r.removeFromBottom(44);
        footerLine = juce::Rectangle<int>(r.getX(), footer.getY() - 8, r.getWidth(), 1);  // in the gap above the buttons
        installBtn.setBounds(footer.removeFromRight(150).reduced(0, 4));
        uninstallBtn.setBounds(footer.removeFromLeft(80).reduced(0, 8));
        summaryArea = footer.reduced(12, 0);
        r.removeFromBottom(12);

        pluginsTitle = r.removeFromTop(24);
        r.removeFromTop(4);
        s1Row.setBounds(r.removeFromTop(34));
        s2Row.setBounds(r.removeFromTop(34));
        r.removeFromTop(14);

        dawHintArea = r.removeFromBottom(20);
        r.removeFromBottom(4);
#if JUCE_WINDOWS
        cfaToggle.setBounds(r.removeFromBottom(24));
        r.removeFromBottom(6);
#endif
        captureRow.setBounds(r.removeFromBottom(34));
        destTitle = r.removeFromBottom(34);
        vst3Row.setBounds(destTitle);
        destTitle = r.removeFromBottom(24);
        r.removeFromBottom(10);

        auto ftitle = r.removeFromTop(24);
        addFolderBtn.setBounds(ftitle.removeFromRight(120).reduced(0, -2));
        foldersTitle = ftitle;
        r.removeFromTop(6);
        auto errRow = r.removeFromBottom(28);
        if (forceCloseBtn.isVisible())
        {
            forceCloseBtn.setBounds(errRow.removeFromRight(116).reduced(0, 1));
            errRow.removeFromRight(8);
        }
        errorLabel.setBounds(errRow);
        folderList.setBounds(r);
        dawWarning.setBounds(dawHintArea);
        estimateText.setBounds(summaryArea);
    }

private:
    void setForceCloseVisible(bool visible)
    {
        if (!visible && forceCloseBtn.hasKeyboardFocus(false))
            vst3Row.firstControl().grabKeyboardFocus();
        forceCloseBtn.setVisible(visible);
    }

    int getNumRows() override { return env.folders.size(); }
    void paintListBoxItem(int, juce::Graphics&, int, int, bool) override {}

    juce::String getNameForRow(int row) override
    {
        if (!juce::isPositiveAndBelow(row, env.folders.size()))
            return {};
        const auto& folder = env.folders.getReference(row);
        const auto path = juce::File(folder.path).isDirectory() ? folder.path : tr("Folder not found: ") + folder.path;
        juce::StringArray counts;
        if (folder.serum1Count > 0)
            counts.add(withThousands(folder.serum1Count) + " Serum 1");
        if (folder.serum2Count > 0)
            counts.add(withThousands(folder.serum2Count) + " Serum 2");
        if (counts.isEmpty())
            counts.add(folder.presetCount < 0 ? tr("Preset count unavailable")
                                              : trf("{0} presets", { withThousands(folder.presetCount) }));
        return folderName(folder) + ", " + counts.joinIntoString(", ") + ", " + path;
    }

    void selectedRowsChanged(int row) override
    {
        if (folderList.hasKeyboardFocus(false) && row >= 0)
            announcer.sayLatest(getNameForRow(row));
    }

    void deleteKeyPressed(int row) override { removeFolder(row); }

    void removeFolder(int row)
    {
        if (!juce::isPositiveAndBelow(row, env.folders.size()))
            return;
        if (folderList.hasKeyboardFocus(true))
        {
            if (env.folders.size() == 1)
                addFolderBtn.grabKeyboardFocus();
            else
                folderList.grabKeyboardFocus();
        }
        folderList.deselectAllRows();
        env.folders.remove(row);
        recount();
        if (folderList.hasKeyboardFocus(false) && !env.folders.isEmpty())
            folderList.selectRow(juce::jmin(row, env.folders.size() - 1));
    }

    juce::Component* refreshComponentForRow(int row, bool, juce::Component* existing) override
    {
        if (row < 0 || row >= env.folders.size())
        {
            if (existing != nullptr && existing->hasKeyboardFocus(true))
                folderList.grabKeyboardFocus();
            delete existing;
            return nullptr;
        }
        auto* comp = dynamic_cast<FolderRow*>(existing);
        if (comp == nullptr)
        {
            delete existing;
            comp = new FolderRow();
        }
        comp->setFolder(env.folders.getReference(row));
        comp->onRemove = [this, row] { removeFolder(row); };
        return comp;
    }

    void addFolder()
    {
        choose(addFolderBtn, true, tr("Add a preset folder"), {}, [this](juce::File dir) {
            for (const auto& f : env.folders)
                if (juce::File(f.path) == dir)
                    return;
            env.folders.add({ dir.getFileName(), "serum1", dir.getFullPathName() });
            recount();
        });
    }

    // Counting files and reading the index's metadata.json takes seconds for a big library or a
    // network folder: off the message thread. Folders show their last count until it is done.
    void recount()
    {
        showCounts();
        const int seq = ++recountSeq;
        auto folders = env.folders;
        const auto root = env.projectRoot;
        const bool readIndex = ! indexCounted;
        juce::Component::SafePointer<SetupPage> safe(this);
        juce::Thread::launch([safe, seq, folders, root, readIndex]() mutable {
            for (auto& f : folders)
                countPresets(f);
            const int indexed = readIndex ? countIndexedPresets(root) : 0;
            juce::MessageManager::callAsync([safe, seq, folders, readIndex, indexed] {
                if (safe == nullptr)
                    return;
                if (readIndex)
                {
                    safe->alreadyIndexed = indexed;
                    safe->indexCounted = true;
                }
                if (seq == safe->recountSeq)
                    for (auto& mine : safe->env.folders)
                        for (const auto& f : folders)
                            if (f.path == mine.path)
                            {
                                mine.presetCount = f.presetCount;
                                mine.serum1Count = f.serum1Count;
                                mine.serum2Count = f.serum2Count;
                                mine.synth = f.synth;
                            }
                safe->showCounts();
            });
        });
    }

    void showCounts()
    {
        total = 0;
        for (const auto& f : env.folders)
            total += juce::jmax(0, f.presetCount);
        estimateText.setText(summaryText());
        folderList.updateContent();
        folderList.repaint();
        updateFolderListDescription();
        updateInstallEnabled();
        repaint();
    }

    void updateInstallEnabled()
    {
        const bool enabled = !installBusy && !env.folders.isEmpty() && pyBanner.isReady();
        if (!enabled && installBtn.hasKeyboardFocus(false))
            firstControl().grabKeyboardFocus();
        installBtn.setEnabled(enabled);
        const auto pythonRequired = tr("Set up Python first (see the banner above)");
        installBtn.setTooltip(pyBanner.isReady() ? juce::String() : pythonRequired);
        const auto reason = installBusy ? tr("Installing...")
                          : !pyBanner.isReady() ? pythonRequired
                          : env.folders.isEmpty() ? tr("Add a preset folder before installing.") : juce::String();
        juce::StringArray status;
        if (auto summary = estimateText.getTitle(); summary.isNotEmpty())
            status.add(summary);
        if (reason.isNotEmpty())
            status.add(reason);
        installBtn.setDescription(status.joinIntoString(". "));
    }

    void runPythonJob(PythonEnvJob::Mode mode)
    {
        pyJob = std::make_unique<PythonEnvJob>(env.projectRoot, mode);
        juce::Component::SafePointer<SetupPage> safe(this);
        pyJob->onLine = [safe](const juce::String& line, bool milestone) {
            juce::MessageManager::callAsync([safe, line, milestone] {
                if (safe == nullptr)
                    return;
                safe->pyBanner.setDetail(line);
                const auto now = juce::Time::getMillisecondCounterHiRes();
                auto* peer = safe->getPeer();
                if (milestone && now - safe->lastPythonSpeechMs >= 5000.0 && safe->isShowing()
                    && peer != nullptr && peer->isFocused())
                {
                    safe->lastPythonSpeechMs = now;
                    // Do not queue progress after focus changes or the job finishes.
                    a11y::announce(*safe, trMessage(line));
                }
            });
        };
        pyJob->onDone = [safe](PythonEnvJob::State st, const juce::String&, const juce::String& msg) {
            juce::MessageManager::callAsync([safe, st, msg] {
                if (safe == nullptr)
                    return;
                safe->pyJob.reset();
                safe->pyBanner.setState(st, false, msg);
                safe->updateInstallEnabled();
                safe->pythonAnnouncer.clear();
                safe->pythonAnnouncer.say(trMessage(msg));
            });
        };
        const juce::String title = mode == PythonEnvJob::Mode::Check ? "Checking Python environment..."
                                 : mode == PythonEnvJob::Mode::Setup ? "Installing Serum Finder components..."
                                                                     : "Installing Python...";
        pyBanner.setState(PythonEnvJob::State::Unknown, true, title);
        pythonAnnouncer.clear();
        pythonAnnouncer.say(trMessage(title));
        lastPythonSpeechMs = juce::Time::getMillisecondCounterHiRes();
        updateInstallEnabled();
        pyJob->startThread();
    }

    juce::String summaryText() const
    {
        if (total == 0)
            return {};
        const int toRender = juce::jmax(0, total - alreadyIndexed);
        const int workers = IndexSpeed::estimatedWorkers("high");
        const int minutes = juce::jmax(1, (int) std::ceil(toRender * 14.5 / workers / 60.0));
        auto s = trf("{0} presets", { withThousands(total) });
        if (alreadyIndexed > 0 && toRender < 20)  // a handful are presets that render silent
            return s + tr(" \xc2\xb7 already indexed");
        if (alreadyIndexed > 0)
            return s + trf(" \xc2\xb7 {0} new \xc2\xb7 indexing ~{1}", { withThousands(toRender), formatMinutes(minutes) });
        return s + trf(" \xc2\xb7 first indexing ~{0}", { formatMinutes(minutes) });
    }

    void choose(juce::Component& opener, bool folder, const juce::String& title, const juce::String& patterns,
                std::function<void(juce::File)> done)
    {
        chooser = std::make_unique<juce::FileChooser>(title, juce::File(), patterns);
        const int flags = juce::FileBrowserComponent::openMode |
                          // On Windows any canSelectDirectories flag turns the native dialog into a
                          // folder-only picker, so a file picker must ask for files alone.
                          (folder ? juce::FileBrowserComponent::canSelectDirectories
                                  : juce::FileBrowserComponent::canSelectFiles);
        juce::Component::SafePointer<SetupPage> safe(this);
        juce::Component::SafePointer<juce::Component> trigger(&opener);
        chooser->launchAsync(flags, [safe, trigger, done](const juce::FileChooser& fc) {
            a11y::restoreFocusAfterDismissal(trigger);
            if (safe == nullptr)
                return;
            auto f = fc.getResult();
            if (f != juce::File())
                done(f);
        });
    }

    void updateFolderListDescription()
    {
        folderList.setDescription(env.folders.isEmpty()
            ? tr("No preset folders yet - add the folders that contain your .fxp / .SerumPreset files.")
            : tr("Use the arrow keys to select a folder and Delete to remove it."));
    }

    void relabel()
    {
        setTitle(tr("Setup"));
        setAccessibleTitle(folderList, tr("Preset folders"));
        updateFolderListDescription();
        dawWarning.setText(tr("If your DAW or Serum Finder is open, close it before installing - leaving it open can cause bugs."));
        estimateText.setText(summaryText());
        addFolderBtn.setButtonText(tr("+ Add folder"));
        setAccessibleTitle(addFolderBtn, tr("Add a preset folder"));
        installBtn.setButtonText(installBusy ? tr("Installing...") : tr("Install"));
        uninstallBtn.setButtonText(tr("Uninstall"));
        forceCloseBtn.setButtonText(tr("Force close"));
        forceCloseBtn.setTooltip(tr("Force-close any DAW or background Serum Finder process locking the Serum Finder plugins"));
        cfaToggle.setButtonText(tr("Allow Python renderer in Windows Defender Controlled Folder Access"));
        cfaToggle.setTooltip(tr("Prevents Windows Security 'Protected folder access blocked' alerts while Serum indexes presets."));
        updateInstallEnabled();
    }

    void refreshInUseWarning()
    {
        for (const auto& dir : installDirs())
            if (!findLockingProcesses(dir).isEmpty())
            {
                showError(formatInUseMessage(dir), true);
                return;
            }
        if (forceCloseBtn.isVisible())
            clearError();
    }

    PathRow s1Row { "Serum 1", false }, s2Row { "Serum 2", false }, vst3Row { "Instrument", true },
        captureRow { "Capture (FX)", true };
    a11y::AccessibleToggleButton cfaToggle { "Allow Python renderer in Windows Defender Controlled Folder Access" };
    class FolderList : public juce::ListBox
    {
    public:
        std::function<void()> onFocus;

    private:
        void focusGained(FocusChangeType) override { if (onFocus) onFocus(); }
    } folderList;
    juce::TextButton addFolderBtn { "+ Add folder" }, installBtn { "Install" }, uninstallBtn { "Uninstall" };
    juce::TextButton forceCloseBtn { "Force close" };
    juce::Label errorLabel;
    AccessibleText dawWarning, estimateText;
    juce::Rectangle<int> pluginsTitle, foldersTitle, destTitle, dawHintArea, footerLine, summaryArea;
    std::unique_ptr<juce::FileChooser> chooser;
    int total = 0, alreadyIndexed = 0, recountSeq = 0;
    bool indexCounted = false;
    bool installBusy = false;
    a11y::Announcer announcer { *this };
    PythonBanner pyBanner;
    a11y::Announcer pythonAnnouncer { *this };
    double lastPythonSpeechMs = 0.0;
    std::unique_ptr<PythonEnvJob> pyJob;
};

// ---------------------------------------------------------------- Step 2
// Round "i" button that opens an explanation.
class InfoButton : public juce::Button
{
public:
    InfoButton() : juce::Button("info") { setMouseCursor(juce::MouseCursor::PointingHandCursor); }

    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        const auto& p = paletteOf(*this);
        auto r = getLocalBounds().toFloat().reduced(2.0f);
        g.setColour(highlighted || down ? p.accent.withAlpha(0.16f) : p.surfaceAlt);
        g.fillEllipse(r);
        g.setColour(highlighted ? p.accent : p.border);
        g.drawEllipse(r.reduced(0.5f), 1.0f);
        g.setColour(highlighted ? p.accent : p.text);
        g.setFont(uiFont(r.getHeight() * 0.58f, true));
        g.drawText("i", r.translated(0.0f, 0.5f), juce::Justification::centred);
    }
};

class IndexPage : public juce::Component
{
public:
    std::function<void()> onPauseResume, onFinishLater, onContinueAnyway, onSpeedInfo;
    std::function<void(const juce::String&)> onSpeedChanged;

    IndexPage()
    {
        progressBar.setPercentageDisplay(false);
        addAndMakeVisible(progressBar);
        for (auto* text : { &indexHeading, &indexDetails, &indexTiming, &indexCurrent, &indexStatus })
            addChildComponent(text);
        styleButton(pauseBtn, sf::kGhost);
        pauseBtn.onClick = [this] { if (onPauseResume) onPauseResume(); };
        addAndMakeVisible(pauseBtn);
        styleButton(skipBtn, sf::kGhost);
        skipBtn.onClick = [this] { if (onContinueAnyway) onContinueAnyway(); };
        addAndMakeVisible(skipBtn);
        styleButton(laterBtn, sf::kLink);
        laterBtn.onClick = [this] { if (onFinishLater) onFinishLater(); };
        addChildComponent(laterBtn);
        for (int i = 0; i < IndexSpeed::kIds.size(); ++i)
        {
            const auto id = IndexSpeed::kIds[i];
            speedBtns[i].onClick = [this, id] {
                if (id == speed)
                    return;
                setSpeed(id);
                waitingForSpeed = true;  // caption says "applies from the next batch" until a new count arrives
                if (onSpeedChanged)
                    onSpeedChanged(id);
            };
            addAndMakeVisible(speedBtns[i]);
        }
        infoBtn.onClick = [this] { if (onSpeedInfo) onSpeedInfo(); };
        addAndMakeVisible(infoBtn);
        setTabOrder({ &infoBtn, &speedBtns[0], &speedBtns[1], &speedBtns[2], &laterBtn, &skipBtn, &pauseBtn });
        relabel();
    }

    juce::Component& firstControl() { return infoBtn; }

    void setInstalledTo(const juce::String& dir)
    {
        installedTo = dir;
        updateAccessibleStatus();
        repaint();
    }

    void setSpeed(const juce::String& id)
    {
        speed = IndexSpeed::normalize(id);
        for (int i = 0; i < IndexSpeed::kIds.size(); ++i)
        {
            const bool selected = IndexSpeed::kIds[i] == speed;
            setAccessibleTitle(speedBtns[i], trf("Indexing speed: {0}", { speedBtns[i].getButtonText() })
                               + (selected ? ", " + tr("selected") : juce::String()));
            speedBtns[i].setDescription(IndexSpeed::effect(IndexSpeed::kIds[i]));
            styleButton(speedBtns[i], selected ? sf::kPrimary : sf::kGhost);
            speedBtns[i].repaint();
        }
        repaint();
    }

    void setRunning(bool running)
    {
        const bool wasPaused = paused;
        paused = !running;
        pausing = false;
        pauseBtn.setEnabled(true);
        skipBtn.setEnabled(true);
        updatePauseLabel();
        styleButton(pauseBtn, running ? sf::kGhost : sf::kPrimary);
        if (running && laterBtn.hasKeyboardFocus(false))
            pauseBtn.grabKeyboardFocus();
        laterBtn.setVisible(!running);
        if (running && progress < 0.0)
            progress = -1.0;
        if (!running)
            waitingForSpeed = false;
        updateAccessibleStatus();
        if (wasPaused && running)
            announcer.say(indexHeading.getTitle());
        pauseBtn.repaint();
        repaint();
    }

    // Pause was clicked: the indexer is being stopped. Locks the buttons until it reports back.
    void setPausing()
    {
        pausing = true;
        if (pauseBtn.hasKeyboardFocus(false) || skipBtn.hasKeyboardFocus(false))
            firstControl().grabKeyboardFocus();
        pauseBtn.setEnabled(false);
        skipBtn.setEnabled(false);
        updatePauseLabel();
        updateAccessibleStatus();
        repaint();
    }

    bool isPausing() const { return pausing; }

    void setError(const juce::String& message)
    {
        errorText = message;
        updateAccessibleStatus();
        announcer.say(indexStatus.getTitle());
        repaint();
    }

    void showProgress(const IndexRunner::Progress& p, const juce::String& eta)
    {
        if (waitingForSpeed && p.speed == speed && p.workers > 0)
            waitingForSpeed = false;
        last = p;
        errorText.clear();
        // rendered = done rendering, waiting for its CLAP embedding at the end of the round
        progress = p.total > 0 ? juce::jlimit(0.0, 1.0, (double) (p.indexed + p.rendered + p.failed) / p.total) : -1.0;
        etaText = eta;
        updateAccessibleStatus();
        repaint();
    }

    void lookAndFeelChanged() override { relabel(); }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);

        g.setColour(p.text);
        g.setFont(uiFont(22.0f, true));
        g.drawText(indexHeading.getTitle(), titleArea, juce::Justification::centredLeft);
        g.setColour(p.muted);
        g.setFont(uiFont(14.0f));
        g.drawFittedText(tr("Every preset is played once through your Serum and fingerprinted, so the plugin can match "
                            "sounds instantly later. It all runs on this computer."),
                         descArea, juce::Justification::topLeft, 2, 1.0f);

        // Speed: label left of the buttons, effect + live worker count below them
        g.setColour(p.text);
        g.setFont(uiFont(14.0f, true));
        g.drawText(tr("Indexing speed"), speedLabelArea, juce::Justification::centredLeft);
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        g.drawText(u8("\xe2\x80\x94 ") + tr("affects whether you can use your PC meanwhile"), speedHintArea,
                   juce::Justification::centredLeft, true);
        juce::String caption = IndexSpeed::effect(speed);
        const bool halted = paused || pausing;
        if (!halted && waitingForSpeed)
            caption << u8(" \xc2\xb7 ") << tr("applies from the next batch");
        else if (!halted && last.workers > 0)
            caption << u8(" \xc2\xb7 ") << trf("now {0} parallel workers", { juce::String(last.workers) });
        g.setColour(p.muted);
        g.setFont(uiFont(12.5f));
        g.drawText(caption, speedCaptionArea, juce::Justification::centred, true);

        // Banner
        auto banner = bannerArea;
        g.setColour(p.warning.withAlpha(p.dark ? 0.12f : 0.14f));
        g.fillRoundedRectangle(banner.toFloat(), 10.0f);
        g.setColour(p.warning);
        g.fillRoundedRectangle(banner.removeFromLeft(4).toFloat(), 2.0f);
        g.setColour(p.text);
        g.setFont(uiFont(14.0f, true));
        auto bt = banner.reduced(14, 9);
        g.drawText(tr("Keep this window open while indexing runs."), bt.removeFromTop(19), juce::Justification::centredLeft);
        bt.removeFromTop(3);
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        g.drawFittedText(tr("You can change the speed at any time, even now. Or close Setup: the plugin already finds the "
                            "presets indexed so far, and running Setup again indexes the rest."),
                         bt, juce::Justification::topLeft, 2, 1.0f);

        // Checklist
        auto r = checklistArea;
        auto item = [&](int state, const juce::String& title, const juce::String& detail) {
            auto row = r.removeFromTop(kRowH);
            auto dot = juce::Rectangle<float>((float) row.getX(), row.getY() + 2.0f, 22.0f, 22.0f);
            if (state == 2)
            {
                g.setColour(p.success);
                g.fillEllipse(dot);
                juce::Path tick;
                tick.startNewSubPath(dot.getX() + 6.0f, dot.getCentreY());
                tick.lineTo(dot.getX() + 9.5f, dot.getCentreY() + 4.0f);
                tick.lineTo(dot.getRight() - 5.5f, dot.getCentreY() - 4.0f);
                g.setColour(p.dark ? p.bg : juce::Colours::white);
                g.strokePath(tick, juce::PathStrokeType(2.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            else if (state == 1)
            {
                g.setColour(paused ? p.warning : p.accent);
                g.drawEllipse(dot.reduced(1.5f), 2.5f);
                g.fillEllipse(dot.reduced(7.0f));
            }
            else
            {
                g.setColour(p.border);
                g.drawEllipse(dot.reduced(1.5f), 2.0f);
            }
            row.removeFromLeft(36);
            g.setColour(state == 0 ? p.muted : p.text);
            g.setFont(uiFont(15.0f, state == 1));
            g.drawText(title, row.removeFromTop(24), juce::Justification::centredLeft);
            g.setColour(p.muted);
            g.setFont(uiFont(13.0f));
            g.drawText(detail, row.removeFromTop(18), juce::Justification::centredLeft, true);
        };
        const bool finished = last.done;
        item(2, tr("Plugin installed"), trMessage(installedTo));
        item(finished ? 2 : 1, tr("Index presets"), indexedText());
#if JUCE_MAC
        item(finished ? 2 : 0, tr("Ready to use in any VST3 / AU DAW"), "");
#else
        item(finished ? 2 : 0, tr("Ready to use in any VST3 DAW"), "");
#endif

        g.setColour(p.text);
        g.setFont(uiFont(13.0f, true));
        g.drawText(progress >= 0.0 ? juce::String(juce::roundToInt(progress * 100.0)) + "%" : "", infoArea, juce::Justification::centredLeft);
        g.setColour(halted ? p.warning : p.muted);
        g.setFont(uiFont(13.0f, halted));
        g.drawText(timingText(), infoArea, juce::Justification::centredRight);
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        if (errorText.isEmpty() && !halted)
            g.drawText(last.current, currentArea, juce::Justification::centredLeft, true);

        if (errorText.isNotEmpty())
        {
            g.setColour(p.danger);
            g.drawFittedText(indexStatus.getTitle(), statusArea.withHeight(40), juce::Justification::topLeft, 2);
        }
        else if (halted)
        {
            // yellow status strip, same style as the banner above
            auto strip = statusArea;
            g.setColour(p.warning.withAlpha(p.dark ? 0.12f : 0.14f));
            g.fillRoundedRectangle(strip.toFloat(), 8.0f);
            g.setColour(p.warning);
            g.fillRoundedRectangle(strip.removeFromLeft(4).toFloat(), 2.0f);
            g.setColour(p.text);
            g.setFont(uiFont(13.0f, true));
            g.drawText(indexStatus.getTitle(), strip.reduced(12, 0), juce::Justification::centredLeft, true);
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(28, 18);
        auto footer = r.removeFromBottom(44);
        pauseBtn.setBounds(footer.removeFromRight(juce::jmax(130, pauseBtn.getBestWidthForHeight(36) + 28)).reduced(0, 4));
        footer.removeFromRight(10);
        skipBtn.setBounds(footer.removeFromRight(juce::jmax(160, skipBtn.getBestWidthForHeight(36) + 28)).reduced(0, 4));
        laterBtn.setBounds(footer.removeFromLeft(juce::jmax(220, laterBtn.getBestWidthForHeight(28) + 20)).reduced(0, 8));

        titleArea = r.removeFromTop(34);
        descArea = r.removeFromTop(42);
        r.removeFromTop(6);

        // "Indexing speed (i) - hint" on one line, then three equal buttons across the full width
        auto speedTitle = r.removeFromTop(24);
        const int labelW = (int) std::ceil(uiFont(14.0f, true).getStringWidthFloat(tr("Indexing speed"))) + 8;
        speedLabelArea = speedTitle.removeFromLeft(labelW);
        infoBtn.setBounds(speedTitle.removeFromLeft(26).withSizeKeepingCentre(24, 24));
        speedTitle.removeFromLeft(8);
        speedHintArea = speedTitle;
        r.removeFromTop(8);
        auto speedRow = r.removeFromTop(34);
        const int gap = 8;
        const int btnW = (speedRow.getWidth() - gap * 2) / 3;
        for (int i = 0; i < 3; ++i)
        {
            speedBtns[i].setBounds(i < 2 ? speedRow.removeFromLeft(btnW) : speedRow);
            speedRow.removeFromLeft(gap);
        }
        r.removeFromTop(4);
        speedCaptionArea = r.removeFromTop(18);
        r.removeFromTop(10);

        bannerArea = r.removeFromTop(68);
        r.removeFromTop(12);
        checklistArea = r.removeFromTop(kRowH * 3);
        r.removeFromTop(12);
        progressBar.setBounds(r.removeFromTop(10));
        r.removeFromTop(10);
        infoArea = r.removeFromTop(20);
        currentArea = r.removeFromTop(20);
        r.removeFromTop(6);
        statusArea = r.removeFromTop(34);
        indexHeading.setBounds(titleArea);
        indexDetails.setBounds(checklistArea);
        indexTiming.setBounds(infoArea);
        indexCurrent.setBounds(currentArea);
        indexStatus.setBounds(statusArea);
    }

    void announcePaused() { announcer.say(indexStatus.getTitle()); }

    double progress = -1.0;

private:
    juce::String indexedText() const
    {
        if (last.total <= 0)
            return tr("Scanning preset folders...");
        return trf("{0} of {1} indexed", { withThousands(last.indexed), withThousands(last.total) })
             + (last.failed > 0 ? trf(" \xc2\xb7 {0} could not be rendered", { juce::String(last.failed) }) : juce::String());
    }

    juce::String timingText() const
    {
        return pausing ? tr("Pausing\xe2\x80\xa6") : (paused ? tr("Paused") : etaText);
    }

    void updateAccessibleStatus()
    {
        indexHeading.setText(paused ? tr("Indexing paused") : tr("Indexing your presets"));
        indexDetails.setText(tr("Plugin installed") + (installedTo.isEmpty() ? juce::String() : ". " + trMessage(installedTo))
                             + ". " + indexedText());
        indexTiming.setText(paused || pausing ? juce::String() : timingText());
        indexCurrent.setText(errorText.isEmpty() && !paused && !pausing ? last.current : juce::String());
        indexStatus.setText(errorText.isNotEmpty() ? trMessage(errorText)
                           : pausing ? tr("Pausing\xe2\x80\xa6 stopping the presets in progress.")
                           : paused ? tr("Indexing is paused. Progress is saved \xe2\x80\x94 press Resume to continue.") : juce::String());
    }

    void updatePauseLabel()
    {
        pauseBtn.setButtonText(pausing ? tr("Pausing\xe2\x80\xa6") : (paused ? tr("Resume") : tr("Pause")));
        setAccessibleTitle(pauseBtn, pauseBtn.getButtonText());
    }

    void relabel()
    {
        for (int i = 0; i < IndexSpeed::kIds.size(); ++i)
            speedBtns[i].setButtonText(IndexSpeed::label(IndexSpeed::kIds[i]));
        infoBtn.setTooltip(tr("How the speed is chosen"));
        setAccessibleTitle(infoBtn, infoBtn.getTooltip());
        setAccessibleTitle(progressBar, tr("Index presets"));
        updatePauseLabel();
        skipBtn.setButtonText(tr("Continue anyway"));
        skipBtn.setTooltip(tr("Stop indexing and use the plugin with the presets indexed so far"));
        laterBtn.setButtonText(tr("Close and finish later"));
        updateAccessibleStatus();
        setSpeed(speed);
        resized();
    }

    static constexpr int kRowH = 42;
    juce::ProgressBar progressBar { progress };
    AccessibleText indexHeading, indexDetails, indexTiming, indexCurrent, indexStatus;
    juce::TextButton pauseBtn, skipBtn, laterBtn;
    juce::TextButton speedBtns[3];
    InfoButton infoBtn;
    IndexRunner::Progress last;
    juce::String installedTo, etaText, errorText, speed { "high" };
    juce::Rectangle<int> titleArea, descArea, speedLabelArea, speedHintArea, speedCaptionArea, bannerArea, checklistArea, infoArea,
        currentArea, statusArea;
    bool paused = false, pausing = false, waitingForSpeed = false;
    a11y::Announcer announcer { *this };
};

// ---------------------------------------------------------------- Step 3
class DonePage : public juce::Component
{
public:
    std::function<void()> onFinish;

    DonePage()
    {
        finishBtn.setButtonText(tr("Finish"));
        styleButton(finishBtn, sf::kPrimary);
        finishBtn.onClick = [this] { if (onFinish) onFinish(); };
        finishBtn.setWantsKeyboardFocus(true);
        addAndMakeVisible(finishBtn);
        addChildComponent(readyStatus);
        lookAndFeelChanged();
    }

    juce::Component& firstControl() { return finishBtn; }

    // total > 0 means indexing was cut short with "Continue anyway".
    void setSummary(int indexed, int skipped, int total = 0)
    {
        nIndexed = indexed;
        nSkipped = skipped;
        nTotal = total;
        lookAndFeelChanged();
        repaint();
    }

    juce::String summary() const
    {
        if (nTotal > 0)
            return trf("{0} of {1} presets indexed", { withThousands(nIndexed), withThousands(nTotal) }) + u8(" \xc2\xb7 ") +
                   tr("the plugin searches only these for now");
        return trf("{0} presets indexed", { withThousands(nIndexed) }) +
               (nSkipped > 0 ? u8(" \xc2\xb7 ") + trf("{0} skipped (silent or failed to render)", { juce::String(nSkipped) })
                             : juce::String());
    }

    void lookAndFeelChanged() override
    {
        finishBtn.setButtonText(tr("Finish"));
        readyStatus.setText(tr("Serum Finder is ready") + ". " + summary());
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = paletteOf(*this);
        auto r = getLocalBounds().reduced(28, 18);
        r.removeFromTop(16);
        auto badge = r.removeFromTop(64).withSizeKeepingCentre(64, 64).toFloat();
        g.setColour(p.success.withAlpha(0.15f));
        g.fillEllipse(badge);
        g.setColour(p.success);
        g.fillEllipse(badge.reduced(10.0f));
        juce::Path tick;
        tick.startNewSubPath(badge.getCentreX() - 10.0f, badge.getCentreY());
        tick.lineTo(badge.getCentreX() - 3.0f, badge.getCentreY() + 8.0f);
        tick.lineTo(badge.getCentreX() + 11.0f, badge.getCentreY() - 8.0f);
        g.setColour(p.dark ? p.bg : juce::Colours::white);
        g.strokePath(tick, juce::PathStrokeType(3.5f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        r.removeFromTop(16);

        g.setColour(p.text);
        g.setFont(uiFont(24.0f, true));
        g.drawText(tr("Serum Finder is ready"), r.removeFromTop(34), juce::Justification::centred);
        g.setColour(p.muted);
        g.setFont(uiFont(14.0f));
        g.drawText(summary(), r.removeFromTop(22), juce::Justification::centred);
        r.removeFromTop(26);

        const juce::StringArray steps {
#if JUCE_MAC
            tr("Open your DAW (Logic Pro, Ableton, FL Studio, Reaper, Cubase, etc.) and rescan plugins if needed."),
            tr("Load \"Serum Finder\" as an AU or VST3 instrument."),
#elif JUCE_WINDOWS
            tr("Open your DAW (FL Studio, Ableton, Reaper, Cubase, Studio One, etc.) and scan for new VST3 plugins."),
            tr("Load \"Serum Finder\" as a VST3 instrument (e.g. Channel Rack or Instrument track)."),
#else
            tr("Open your DAW (Bitwig, Reaper, Ardour, Renoise, etc.) and rescan VST3 plugins."),
            tr("Load \"Serum Finder\" as a VST3 instrument on an instrument track."),
#endif
            tr("Drop any sample into it and drag a matching preset straight into Serum."),
            tr("Sound in your mix? Put \"Serum Finder Capture\" on it and press Record."),
#if JUCE_MAC
            tr("No DAW open? Start the Serum Finder app from Applications or Launchpad.")
#elif JUCE_WINDOWS
            tr("No DAW open? Start the Serum Finder app from the Desktop or the Start menu.")
#else
            tr("No DAW open? Start Serum Finder from your applications menu.")
#endif
        };
        const int cardH = 36 + 38 * steps.size();
        auto card = r.removeFromTop(cardH).withSizeKeepingCentre(juce::jmin(520, r.getWidth()), cardH);
        g.setColour(p.surface);
        g.fillRoundedRectangle(card.toFloat(), 12.0f);
        g.setColour(p.border);
        g.drawRoundedRectangle(card.toFloat().reduced(0.5f), 12.0f, 1.0f);
        auto c = card.reduced(20, 16);
        for (int i = 0; i < steps.size(); ++i)
        {
            auto row = c.removeFromTop(38);
            auto num = row.removeFromLeft(26).withSizeKeepingCentre(22, 22).toFloat();
            g.setColour(p.accent.withAlpha(0.18f));
            g.fillEllipse(num);
            g.setColour(p.accent);
            g.setFont(uiFont(12.0f, true));
            g.drawText(juce::String(i + 1), num, juce::Justification::centred);
            g.setColour(p.text);
            g.setFont(uiFont(14.0f));
            g.drawFittedText(steps[i], row.withTrimmedLeft(10), juce::Justification::centredLeft, 2, 0.9f);
        }
        g.setColour(p.muted);
        g.setFont(uiFont(13.0f));
        g.drawText(tr("New presets later? Run this setup again - only new ones get indexed."), r.removeFromTop(30),
                   juce::Justification::centred);
        g.drawText(tr("News and updates: click the logo at the top, then Telegram Channel."), r.removeFromTop(20),
                   juce::Justification::centred);
    }

    void resized() override
    {
        auto contentArea = getLocalBounds().reduced(28, 18);
        auto footer = contentArea.removeFromBottom(44);
        finishBtn.setBounds(footer.removeFromRight(130).reduced(0, 4));
        contentArea.removeFromTop(16 + 64 + 16);
        readyStatus.setBounds(contentArea.removeFromTop(34 + 22));
    }

private:
    juce::TextButton finishBtn;
    AccessibleText readyStatus;
    int nIndexed = 0, nSkipped = 0, nTotal = 0;
};
} // namespace

// ---------------------------------------------------------------- Shell
// In-window confirmation card drawn over a dimmed installer (instead of a separate OS-styled
// AlertWindow): follows the light / dark palette, Esc = safe action, Enter = focused button.
class ConfirmOverlay : public juce::Component
{
public:
    enum class Kind { warning, info, error, help };

    struct Spec
    {
        Kind kind = Kind::warning;
        juce::String title, message;
        juce::String primary { "OK" };  // safe / default action
        juce::String secondary;         // optional, drawn as a danger button on the left of primary
        int width = 460;                // card width (wider for long explanations)
    };

    ConfirmOverlay()
    {
        setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        setTabOrder({ &primaryBtn, &secondaryBtn });
        primaryBtn.getProperties().set(sf::kRole, sf::kPrimary);
        secondaryBtn.getProperties().set(sf::kRole, sf::kDanger);
        primaryBtn.onClick = [this] { finish(true); };
        secondaryBtn.onClick = [this] { finish(false); };
        addAndMakeVisible(primaryBtn);
        addChildComponent(secondaryBtn);
    }

    // The safe action is also used for Escape and backdrop clicks.
    void show(const Spec& s, std::function<void(bool primaryChosen)> done, juce::Component& fallback)
    {
        restoreFocus = juce::Component::getCurrentlyFocusedComponent();
        fallbackFocus = &fallback;
        spec = s;
        onDone = std::move(done);
        setTitle(spec.title);
        setDescription(spec.message);
        primaryBtn.setButtonText(tr(spec.primary.toRawUTF8()));
        secondaryBtn.setButtonText(tr(spec.secondary.toRawUTF8()));
        secondaryBtn.setVisible(spec.secondary.isNotEmpty());
        enterModalState(false);
        toFront(false);
        resized();
        repaint();
        if (primaryBtn.isShowing())
            primaryBtn.grabKeyboardFocus();
    }

    bool isShowing() const { return isVisible(); }

    void dismiss()
    {
        if (!isVisible())
            return;
        exitModalState(0);
        auto* target = restoreFocus.getComponent();
        if (target == nullptr || !target->isShowing() || !target->isEnabled() || !target->getWantsKeyboardFocus()
            || target->isCurrentlyBlockedByAnotherModalComponent() || isParentOf(target))
            target = fallbackFocus.getComponent();
        if (target != nullptr && target->isShowing() && target->isEnabled() && !target->isCurrentlyBlockedByAnotherModalComponent())
            target->grabKeyboardFocus();
        setVisible(false);
        onDone = nullptr;
        restoreFocus = nullptr;
        fallbackFocus = nullptr;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::dialogWindow);
    }

    void paint(juce::Graphics& g) override
    {
        const auto& p = palette();
        g.fillAll(juce::Colours::black.withAlpha(p.dark ? 0.55f : 0.32f));

        const auto c = card.toFloat();
        juce::DropShadow(juce::Colours::black.withAlpha(p.dark ? 0.5f : 0.18f), 28, { 0, 10 })
            .drawForRectangle(g, card);
        g.setColour(p.surface);
        g.fillRoundedRectangle(c, 14.0f);
        g.setColour(p.border);
        g.drawRoundedRectangle(c.reduced(0.5f), 14.0f, 1.0f);

        // round badge with the kind's glyph
        const auto tint = spec.kind == Kind::error  ? p.danger
                          : spec.kind == Kind::info ? p.success
                          : spec.kind == Kind::help ? p.accent
                                                    : p.warning;
        const auto badge = juce::Rectangle<float>(c.getX() + kPad, c.getY() + kPad, kBadge, kBadge);
        g.setColour(tint.withAlpha(p.dark ? 0.18f : 0.14f));
        g.fillEllipse(badge);
        g.setColour(tint);
        const auto ctr = badge.getCentre();
        if (spec.kind == Kind::help)
        {
            g.setFont(uiFont(kBadge * 0.55f, true));
            g.drawText("i", badge.translated(0.0f, 0.5f), juce::Justification::centred);
        }
        else if (spec.kind == Kind::info)
        {
            juce::Path tick;
            tick.startNewSubPath(ctr.x - 6.0f, ctr.y + 0.5f);
            tick.lineTo(ctr.x - 1.5f, ctr.y + 5.0f);
            tick.lineTo(ctr.x + 7.0f, ctr.y - 4.5f);
            g.strokePath(tick, juce::PathStrokeType(2.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        else
        {
            g.fillRoundedRectangle(ctr.x - 1.5f, ctr.y - 8.0f, 3.0f, 10.5f, 1.5f);
            g.fillEllipse(ctr.x - 2.0f, ctr.y + 4.5f, 4.0f, 4.0f);
        }

        g.setColour(p.text);
        g.setFont(uiFont(17.0f, true));
        g.drawText(spec.title, titleArea, juce::Justification::centredLeft, true);

        messageLayout().draw(g, messageArea.toFloat());
    }

    void resized() override
    {
        const int w = juce::jmin(spec.width, getWidth() - 48);
        const int textX = kPad + (int) kBadge + 16;
        const int textW = w - textX - kPad;
        const int msgH = (int) std::ceil(messageLayout(textW).getHeight());
        const int h = kPad + 26 + 8 + msgH + 26 + 36 + kPad;

        card = getLocalBounds().withSizeKeepingCentre(w, h);
        titleArea = { card.getX() + textX, card.getY() + kPad + (int) (kBadge - 26) / 2, textW, 26 };
        messageArea = { titleArea.getX(), titleArea.getBottom() + 8, textW, msgH };

        auto row = card.reduced(kPad).removeFromBottom(36);
        const auto fit = [](juce::TextButton& b) { return juce::jmax(110, b.getBestWidthForHeight(36) + 28); };
        primaryBtn.setBounds(row.removeFromRight(fit(primaryBtn)));
        row.removeFromRight(10);
        if (secondaryBtn.isVisible())
            secondaryBtn.setBounds(row.removeFromRight(fit(secondaryBtn)));
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!card.contains(e.getPosition()))
            finish(true);
    }

    bool keyPressed(const juce::KeyPress& k) override
    {
        if (shouldPassThrough(k))
            return false;

        const bool hasConfirmation = secondaryBtn.isVisible();
        const auto shiftDown = k.getModifiers().isShiftDown();
        if (hasConfirmation && a11y::is(k, 'Y', false, false, shiftDown))
        {
            finish(false);
            return true;
        }
        if (a11y::is(k, juce::KeyPress::escapeKey) || a11y::is(k, juce::KeyPress::returnKey)
            || (hasConfirmation && a11y::is(k, 'N', false, false, shiftDown)))
        {
            finish(true);
            return true;
        }
        if (a11y::is(k, juce::KeyPress::tabKey) || a11y::is(k, juce::KeyPress::tabKey, false, false, true))
        {
            if (auto* focused = juce::Component::getCurrentlyFocusedComponent(); isParentOf(focused))
                focused->moveKeyboardFocusToSibling(!k.getModifiers().isShiftDown());
            else
                primaryBtn.grabKeyboardFocus();
            return true;
        }
        return activateFocusedButton(k);
    }

    bool keyStateChanged(bool) override { return false; }

private:
    static bool shouldPassThrough(const juce::KeyPress& key)
    {
        const auto mods = key.getModifiers();
        if (mods.isAltDown() || mods.isCommandDown() || mods.isCtrlDown())
            return true;

        // JUCE does not report screen-reader modifiers in ModifierKeys.
       #if JUCE_WINDOWS
        return (GetKeyState(VK_INSERT) & 0x8000) != 0 || (GetKeyState(VK_CAPITAL) & 0x8000) != 0
            || ((GetKeyState(VK_NUMLOCK) & 1) == 0 && (GetKeyState(VK_NUMPAD0) & 0x8000) != 0);
       #elif JUCE_MAC
        constexpr CGKeyCode capsLockKey = 0x39;
        return CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, capsLockKey);
       #elif JUCE_LINUX
        return juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::insertKey)
            || juce::KeyPress::isKeyCurrentlyDown(XK_Caps_Lock);
       #else
        return false;
       #endif
    }

    class ActionButton : public juce::TextButton
    {
        bool keyPressed(const juce::KeyPress& key) override
        {
            return !shouldPassThrough(key) && juce::TextButton::keyPressed(key);
        }
    };
    static constexpr int kPad = 24;
    static constexpr float kBadge = 40.0f;

    const sf::Palette& palette() const
    {
        static const sf::Palette fallback = sf::makeLightPalette();
        auto* lf = dynamic_cast<sf::LookAndFeel*>(&getLookAndFeel());
        return lf != nullptr ? lf->palette() : fallback;
    }

    juce::TextLayout messageLayout(int width = -1) const
    {
        juce::AttributedString s;
        s.append(spec.message, uiFont(14.0f), palette().muted);
        s.setLineSpacing(3.0f);
        juce::TextLayout layout;
        layout.createLayout(s, (float) (width > 0 ? width : messageArea.getWidth()));
        return layout;
    }

    void finish(bool primaryChosen)
    {
        if (!isVisible())
            return;
        auto cb = std::move(onDone);
        dismiss();
        if (cb)
            cb(primaryChosen);
    }

    juce::Component::SafePointer<juce::Component> restoreFocus, fallbackFocus;
    Spec spec;
    std::function<void(bool)> onDone;
    ActionButton primaryBtn, secondaryBtn;
    juce::Rectangle<int> card, titleArea, messageArea;
};

// Transparent hit area over the header logo: opens the About panel (same one as in the plugin).
class LogoLink : public juce::Button
{
public:
    LogoLink() : juce::Button("About Serum Finder")
    {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        lookAndFeelChanged();
    }

    void lookAndFeelChanged() override
    {
        setTooltip(tr("About Serum Finder"));
        setAccessibleTitle(*this, getTooltip());
    }

    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        if (!highlighted && !down)
            return;
        const auto& p = paletteOf(*this);  // drawn over the logo: an outline only, so it never dims it
        g.setColour(down ? p.accent : p.border);
        g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 10.0f, 1.0f);
    }
};

// "EN" / "RU" pill next to the theme toggle; a click opens English / Russian.
class LanguageButton : public juce::Button
{
public:
    LanguageButton() : juce::Button("Language") { setMouseCursor(juce::MouseCursor::PointingHandCursor); }

    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        const auto& p = paletteOf(*this);
        auto r = getLocalBounds().toFloat().reduced(1.0f);
        g.setColour(highlighted || down ? p.surfaceAlt.contrasting(0.05f) : p.surfaceAlt);
        g.fillRoundedRectangle(r, r.getHeight() * 0.5f);
        g.setColour(p.border);
        g.drawRoundedRectangle(r.reduced(0.5f), r.getHeight() * 0.5f, 1.0f);
        g.setColour(p.text);
        g.setFont(uiFont(13.0f, true));
        g.drawText(sfi18n::isRussian() ? "RU" : "EN", r, juce::Justification::centred);
    }
};

class InstallerContentComponent : public juce::Component
{
public:
    InstallerContentComponent() : lf(false)  // setup always opens in the light theme
    {
        setLookAndFeel(&lf);
        setSize(780, 700 + kHeaderH - 64);  // pages keep the height they had under the old 64 px header

        themeToggle.onClick = [this] {
            lf.setDark(!lf.isDark());
            updateHeaderLabels();
            sendLookAndFeelChange();
            repaint();
        };
        addAndMakeVisible(themeToggle);
        langButton.onClick = [this] { showLanguageMenu(); };
        addAndMakeVisible(langButton);
        logoLink.onClick = [this] { showAbout(true); };
        addAndMakeVisible(logoLink);
        addAndMakeVisible(stepper);
        setTabOrder({ &logoLink, &langButton, &themeToggle, &stepper, &setup, &indexPage, &done });
        updateHeaderLabels();

        setup.onInstall = [this] { install(); };
        setup.onUninstall = [this] { confirmUninstall(); };
        setup.onForceClose = [this] { confirmForceClose(); };
        indexPage.onPauseResume = [this] {
            if (indexPage.isPausing())
                return;
            runner != nullptr ? pauseIndexing() : startIndexing();
        };
        indexPage.onContinueAnyway = [this] { confirmContinueAnyway(); };
        indexPage.setSpeed(IndexSpeed::load(setup.env.projectRoot));
        indexPage.onSpeedChanged = [this](const juce::String& id) {
            if (!IndexSpeed::save(setup.env.projectRoot, id))
                indexPage.setError("Could not save the speed to " + setup.env.projectRoot.getChildFile("config.json").getFullPathName());
        };
        indexPage.onSpeedInfo = [this] { showSpeedInfo(); };
        indexPage.onFinishLater = [] { juce::JUCEApplication::getInstance()->systemRequestedQuit(); };
        done.onFinish = [] { juce::JUCEApplication::getInstance()->systemRequestedQuit(); };
        addAndMakeVisible(setup);
        addChildComponent(indexPage);
        addChildComponent(done);
        addChildComponent(dialog);  // after the pages: drawn on top of them
        showStep(0);
    }

    ~InstallerContentComponent() override
    {
        runner.reset();  // kills the indexer process; progress so far is kept
        setLookAndFeel(nullptr);
    }

    bool isIndexing() const { return runner != nullptr; }

    juce::Component* initialFocusTarget()
    {
        auto& target = activeFirstControl();
        return target.isShowing() && target.isEnabled() && !target.isCurrentlyBlockedByAnotherModalComponent()
            ? &target : nullptr;
    }

    // Design check only (`SerumFinderSetup.exe --preview-page 1|2`): shows a page with sample data.
    void previewPage(int page)
    {
        IndexRunner::Progress p;
        p.total = 4005;
        p.indexed = 1534;
        p.failed = 2;
        p.current = "[serum1] rendered: BASS - DANGEROUSLYFE.fxp";
        p.workers = 14;
        p.speed = "high";
        indexPage.setInstalledTo("Installed to C:/Program Files/Common Files/VST3");
        indexPage.setRunning(true);
        indexPage.showProgress(p, trf("about {0} left", { formatMinutes(27) }));
        done.setSummary(3999, 6);
        showStep(page);
    }
    int indexedSoFar() const { return lastProgress.indexed; }
    int totalPresets() const { return lastProgress.total; }

    bool keyPressed(const juce::KeyPress& key) override { return !dialog.isShowing() && activateFocusedButton(key); }

    void paint(juce::Graphics& g) override
    {
        const auto& p = lf.palette();
        g.fillAll(p.bg);
        auto header = getLocalBounds().removeFromTop(kHeaderH);
        g.setColour(p.surface);
        g.fillRect(header);
        g.setColour(p.border);
        g.fillRect(header.removeFromBottom(1));

        // horizontal logo, left (a link to the Telegram channel); the theme toggle sits on the right
        logo->drawLockup(g, logoArea(), p.dark);

        g.setColour(p.border);
        g.fillRect(0, kHeaderH + 52, getWidth(), 1);
    }

    void resized() override
    {
        auto r = getLocalBounds();
        auto header = r.removeFromTop(kHeaderH);
        themeToggle.setBounds(header.removeFromRight(64).withSizeKeepingCentre(34, 34));
        langButton.setBounds(header.removeFromRight(48).withSizeKeepingCentre(44, 30).translated(10, 0));
        // hit area = the drawn lockup (it is left-aligned at its height), not the whole header
        const auto la = logoArea();
        const float lockupW = juce::jmin(la.getWidth(), logo->lockupWidthForHeight(la.getHeight()));
        logoLink.setBounds(la.withWidth(lockupW).expanded(8.0f, 6.0f).toNearestInt());
        stepper.setBounds(r.removeFromTop(52).reduced(28, 0));
        r.removeFromTop(1);
        for (auto* page : std::initializer_list<juce::Component*> { &setup, &indexPage, &done })
            page->setBounds(r);
        dialog.setBounds(getLocalBounds());
        if (about != nullptr)
            about->setBounds(getLocalBounds());
    }

    // The plugin's About panel (SFAbout.h), in the setup's own palette (light unless toggled).
    void showAbout(bool shouldShow)
    {
        if (!shouldShow)
        {
            // Deferred: called from inside the overlay's own click / key handlers.
            juce::Component::SafePointer<InstallerContentComponent> safe(this);
            juce::MessageManager::callAsync([safe] {
                if (safe != nullptr && safe->about != nullptr)
                {
                    safe->about->exitModalState(0);
                    safe->about->restoreFocus(safe->logoLink);
                    safe->about.reset();
                }
            });
            return;
        }
        if (about == nullptr)
        {
            juce::Component::SafePointer<InstallerContentComponent> safe(this);
            about = std::make_unique<sf::AboutOverlay>([safe] { return safe != nullptr ? safe->lf.palette() : sf::makeLightPalette(); },
                                                       [safe] {
                                                           if (safe != nullptr)
                                                               safe->showAbout(false);
                                                       });
            about->setFocusContainerType(FocusContainerType::keyboardFocusContainer);
            about->setWantsKeyboardFocus(false);
            about->setTitle(tr("About Serum Finder"));
            addChildComponent(*about);
        }
        about->setBounds(getLocalBounds());
        if (!about->isCurrentlyModal(false))
        {
            about->enterModalState(false);
            about->open();
        }
    }

    void requestClose(std::function<void()> closeNow)
    {
        if (dialog.isShowing())
            return;
        if (setup.isPreparingPython())
        {
            ConfirmOverlay::Spec s;
            s.title = tr("Setup is still installing components");
            s.message = tr("Closing now stops the Python setup. You can run it again next time.");
            s.primary = "Keep installing";
            s.secondary = "Close anyway";
            dialog.show(s, [closeNow](bool keep) { if (!keep) closeNow(); }, activeFirstControl());
            return;
        }
        if (!isIndexing())
        {
            closeNow();
            return;
        }
        ConfirmOverlay::Spec s;
        s.title = tr("Indexing isn't finished");
        s.message = trf("Only {0} of {1} presets are indexed so far. The plugin won't find the others until indexing completes.\n\n"
                        "You can resume later by running this setup again.",
                        { withThousands(indexedSoFar()), withThousands(totalPresets()) });
        s.primary = "Keep indexing";
        s.secondary = "Close anyway";
        dialog.show(s, [closeNow](bool keep) { if (!keep) closeNow(); }, activeFirstControl());
    }

    void previewSpeedInfo() { showSpeedInfo(); }
    void setDarkForPreview(bool dark)
    {
        if (dark != lf.isDark())
            themeToggle.onClick();
    }

    // Design check only (`SerumFinderSetup.exe --preview-dialog [--dark]`): shows the close confirmation.
    void previewDialog(bool dark)
    {
        if (dark != lf.isDark())
            themeToggle.onClick();
        ConfirmOverlay::Spec s;
        s.title = "Setup is still installing components";
        s.message = "Closing now stops the Python setup. You can run it again next time.";
        s.primary = "Keep installing";
        s.secondary = "Close anyway";
        dialog.show(s, [](bool) {}, activeFirstControl());
    }

private:
    void updateHeaderLabels()
    {
        themeToggle.setTooltip(tr("Switch light / dark theme"));
        setAccessibleTitle(themeToggle, themeToggle.getTooltip());
        themeToggle.setDescription(lf.isDark() ? tr("Dark theme") : tr("Light theme"));
        langButton.setTooltip(tr("Language"));
        setAccessibleTitle(langButton, langButton.getTooltip());
        langButton.setDescription(sfi18n::isRussian() ? tr("Russian") : tr("English"));
    }

    void showLanguageMenu()
    {
        juce::PopupMenu m;
        m.setLookAndFeel(&lf);  // top-level menus ignore the window's look and feel otherwise
        m.addItem(1, "English", true, !sfi18n::isRussian());
        m.addItem(2, juce::String::fromUTF8("\xd0\xa0\xd1\x83\xd1\x81\xd1\x81\xd0\xba\xd0\xb8\xd0\xb9"), true, sfi18n::isRussian());
        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        juce::Component::SafePointer<juce::Component> opener(&langButton);
        m.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&langButton), [safe, opener](int result) {
            if (safe != nullptr && result != 0)
                safe->setLanguage(result == 2);
            a11y::restoreFocusAfterDismissal(opener);
        });
    }

    void setLanguage(bool russian)
    {
        sfi18n::setRussian(russian);
        sf::saveLanguagePreference(russian ? "ru" : "en");
        updateHeaderLabels();
        sendLookAndFeelChange();  // every page relabels its buttons in lookAndFeelChanged()
        if (lastProgress.total > 0 && runner != nullptr)
            onProgress(lastProgress);  // ETA text in the new language
        resized();
        repaint();
    }

    void showSpeedInfo()
    {
        if (dialog.isShowing())
            return;
        ConfirmOverlay::Spec s;
        s.kind = ConfirmOverlay::Kind::help;
        s.title = tr("How the speed is chosen");
        s.message = IndexSpeed::explanation();
        s.primary = "Got it";
        s.width = 600;
        dialog.show(s, [](bool) {}, activeFirstControl());
    }

    juce::Component& activeFirstControl()
    {
        if (activeStep == 0)
            return setup.firstControl();
        if (activeStep == 1)
            return indexPage.firstControl();
        return done.firstControl();
    }

    void showStep(int s, const juce::String& result = {})
    {
        juce::Component* pages[] { &setup, &indexPage, &done };
        constexpr int pageCount = (int) (sizeof(pages) / sizeof(*pages));
        if (s < 0 || s >= pageCount)
            return;

        const auto previous = activeStep;
        activeStep = s;
        pageAnnouncer.clear();
        stepper.setStep(s);
        pages[s]->setVisible(true);
        if (previous != s && pages[previous]->hasKeyboardFocus(true))
            activeFirstControl().grabKeyboardFocus();
        for (int i = 0; i < pageCount; ++i)
            if (i != s)
                pages[i]->setVisible(false);

        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        juce::MessageManager::callAsync([safe, s, previous, result] {
            if (safe == nullptr || safe->activeStep != s)
                return;
            if (previous != s)
                if (auto* handler = safe->getAccessibilityHandler())
                    handler->notifyAccessibilityEvent(juce::AccessibilityEvent::structureChanged);
            if (safe->dialog.isShowing() || safe->about != nullptr)
                return;
            auto& target = safe->activeFirstControl();
            if (target.isShowing() && target.isEnabled())
            {
                if (previous != s && safe->hasKeyboardFocus(true))
                    target.grabKeyboardFocus();
                auto text = safe->stepper.getTitle();
                if (result.isNotEmpty())
                    text += ". " + result;
                safe->pageAnnouncer.say(text);
            }
        });
    }

    void install()
    {
        setup.setBusy(true);
        juce::String msg;
        bool inUse = false;
        const bool ok = performInstall(setup.env, setup.vst3Dir(), setup.captureDir(), setup.s1Plugin(), setup.s2Plugin(), setup.folders(), msg, setup.allowDefenderCfa(), &inUse);
        setup.setBusy(false);
        if (!ok)
        {
            setup.showError(msg, inUse);
            return;
        }
        setup.clearError();
        indexPage.setInstalledTo(msg);
        showStep(1);
        startIndexing();
    }

    void confirmForceClose()
    {
        if (dialog.isShowing())
            return;

        juce::Array<LockingProcess> approved;
        juce::StringArray names;
        for (const auto& dir : setup.installDirs())
            for (const auto& process : findLockingProcesses(dir))
            {
                approved.addIfNotAlreadyThere(process);
                names.addIfNotAlreadyThere(process.name, true);
            }

        constexpr int maxDisplayedNames = 6;
        auto displayedNames = names.joinIntoString(", ", 0, maxDisplayedNames);
        if (names.size() > maxDisplayedNames)
            displayedNames += " (+ " + juce::String(names.size() - maxDisplayedNames) + " more)";

        ConfirmOverlay::Spec s;
        s.title = tr("Force close running processes?");
        s.message = names.isEmpty() ? tr("No locking applications were detected.")
                                   : trf("Running applications: {0}.\n\nUnsaved projects in these applications will be lost.",
                                         { displayedNames });
        s.message += tr("\n\nSerum Finder background services will also be stopped.");
        s.primary = "Cancel";
        s.secondary = "Force close";
        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        dialog.show(s, [safe, approved = std::move(approved)](bool cancel) {
            if (safe != nullptr && !cancel)
                safe->setup.forceClose(approved);
        }, activeFirstControl());
    }

    void confirmUninstall()
    {
        if (dialog.isShowing())
            return;

        ConfirmOverlay::Spec s;
        s.title = tr("Uninstall Serum Finder?");
        s.message = tr("This removes the installed Serum Finder plugin files, desktop app, and its local components. "
                       "Your preset index will be kept.");
        s.primary = "Cancel";
        s.secondary = "Uninstall";
        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        dialog.show(s, [safe](bool cancel) {
            if (safe != nullptr && !cancel)
                safe->uninstall();
        }, activeFirstControl());
    }

    void uninstall()
    {
        juce::String msg;
        bool inUse = false;
        const bool ok = performUninstall(setup.vst3Dir(), setup.captureDir(), msg, &inUse);
        if (!ok && inUse)
        {
            setup.showError(msg, true);
            return;
        }
        ConfirmOverlay::Spec s;
        s.kind = ok ? ConfirmOverlay::Kind::info : ConfirmOverlay::Kind::error;
        s.title = ok ? tr("Uninstalled") : tr("Uninstall failed");
        s.message = trMessage(msg) + (ok ? tr("\n\nYour preset index in the project folder was kept.") : juce::String());
        dialog.show(s, [](bool) {}, activeFirstControl());
    }

    void startIndexing()
    {
        runner = std::make_unique<IndexRunner>(setup.env.projectRoot);
        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        runner->onProgress = [safe](const IndexRunner::Progress& p) {
            juce::MessageManager::callAsync([safe, p] { if (safe != nullptr) safe->onProgress(p); });
        };
        runner->onFinished = [safe](bool ok, bool paused, const juce::String& message, const IndexRunner::Progress& p) {
            juce::MessageManager::callAsync([safe, ok, paused, message, p] {
                if (safe != nullptr)
                    safe->onFinished(ok, paused, message, p);
            });
        };
        indexPage.progress = -1.0;
        indexPage.setRunning(true);
        runner->startThread();
    }

    void pauseIndexing()
    {
        if (runner == nullptr)
            return;
        indexPage.setPausing();
        runner->requestStop();  // non-blocking; run() then reports "paused" through onFinished
    }

    void confirmContinueAnyway()
    {
        if (dialog.isShowing())
            return;
        const int indexed = lastProgress.indexed, total = lastProgress.total;
        ConfirmOverlay::Spec s;
        s.title = tr("Continue without the rest?");
        s.message = (total > 0 ? trf("Only {0} of {1} presets are indexed. ", { withThousands(indexed), withThousands(total) })
                               : tr("Indexing hasn't finished. "))
                    + tr("The plugin will search only among the presets indexed so far.\n\n"
                         "To add the rest (or new preset folders) later, just run this setup again - it picks up where it left off.");
        s.primary = "Keep indexing";
        s.secondary = "Continue anyway";
        juce::Component::SafePointer<InstallerContentComponent> safe(this);
        dialog.show(s, [safe](bool keep) {
            if (safe == nullptr || keep)
                return;
            safe->finishEarly();
        }, activeFirstControl());
    }

    void finishEarly()
    {
        if (runner == nullptr && lastProgress.done)
            return;
        if (runner != nullptr)
        {
            skipToDone = true;
            indexPage.setPausing();
            runner->requestStop();  // onFinished then shows the Done page
            return;
        }
        showDonePartial();
    }

    void showDonePartial()
    {
        skipToDone = false;
        done.setSummary(lastProgress.indexed, lastProgress.failed, lastProgress.total);
        showStep(2, tr("Installation complete.") + " " + done.summary());
    }

    void onProgress(const IndexRunner::Progress& p)
    {
        if (runner == nullptr || p.total <= 0)
            return;
        lastProgress = p;
        // The indexer works it out, the same one the plugin shows: it knows what a preset of each
        // synth costs on this PC and how many workers each gets.
        const auto eta = p.etaSeconds > 0 ? trf("about {0} left", { formatMinutes((p.etaSeconds + 59) / 60) })
                       : p.etaSeconds == 0 ? tr("almost done, saving the index...")
                                           : tr("estimating time...");
        indexPage.showProgress(p, eta);
    }

    void onFinished(bool ok, bool paused, const juce::String& message, const IndexRunner::Progress& p)
    {
        runner.reset();
        if (p.total > 0)
            lastProgress = p;
        if (ok)
        {
            skipToDone = false;
            dialog.dismiss();
            done.setSummary(lastProgress.indexed, lastProgress.failed);
            showStep(2, tr("Installation complete.") + " " + tr("Indexing complete.") + " " + done.summary());
            return;
        }
        if (skipToDone)
        {
            showDonePartial();
            return;
        }
        indexPage.setRunning(false);
        if (paused)
            indexPage.announcePaused();
        else
            indexPage.setError(message);
    }

    class SetupLookAndFeel : public sf::LookAndFeel
    {
    public:
        using sf::LookAndFeel::LookAndFeel;
        void preparePopupMenuWindow(juce::Component& window) override { a11y::PopupKeys::prepare(window, tr("Language")); }
    } lf;
    static constexpr int kHeaderH = 80;
    juce::SharedResourcePointer<sf::Logo> logo;
    juce::Rectangle<float> logoArea() const { return { 28.0f, (kHeaderH - 54) * 0.5f, (float) getWidth() - 28.0f - 130.0f, 54.0f }; }
    sf::ThemeToggle themeToggle;
    LanguageButton langButton;
    LogoLink logoLink;
    std::unique_ptr<sf::AboutOverlay> about;  // shown over everything when the logo is clicked
    juce::TooltipWindow tooltipWindow { this, 500 };
    Stepper stepper;
    a11y::Announcer pageAnnouncer { stepper };
    SetupPage setup;
    IndexPage indexPage;
    DonePage done;
    ConfirmOverlay dialog;  // declared last-ish so it is created after the pages and sits above them
    std::unique_ptr<IndexRunner> runner;
    IndexRunner::Progress lastProgress;
    int activeStep = 0;
    bool skipToDone = false;
};

class InstallerWindow : public juce::DocumentWindow
{
public:
    InstallerWindow()
        : DocumentWindow("Serum Finder Setup", juce::Colours::black, DocumentWindow::closeButton | DocumentWindow::minimiseButton)
    {
        setUsingNativeTitleBar(true);
        setWantsKeyboardFocus(false);
        content = new InstallerContentComponent();
        setContentOwned(content, true);
        centreWithSize(getWidth(), getHeight());
        setVisible(true);
        juce::Component::SafePointer<InstallerWindow> safe(this);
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
            explicit InitialTraversal(InstallerWindow& owner) : window(owner) {}
            juce::Component* getDefaultComponent(juce::Component* parent) override
            {
                if (parent == &window && window.content != nullptr)
                    if (auto* target = window.content->initialFocusTarget())
                        return target;
                return juce::KeyboardFocusTraverser::getDefaultComponent(parent);
            }
        private:
            InstallerWindow& window;
        };
        return std::make_unique<InitialTraversal>(*this);
    }

    void preview(int page) { content->previewPage(page); }
    void previewDialog(bool dark) { content->previewDialog(dark); }
    void previewSpeedInfo() { content->previewSpeedInfo(); }
    void setDarkForPreview(bool dark) { content->setDarkForPreview(dark); }

    // Design check: `--snapshot out.png` renders the window content to a PNG and quits.
    void snapshotAndQuit(const juce::File& out)
    {
        juce::Component::SafePointer<InstallerWindow> safe(this);
        juce::Timer::callAfterDelay(700, [safe, out] {
            if (safe != nullptr && safe->content != nullptr)
            {
                auto img = safe->content->createComponentSnapshot(safe->content->getLocalBounds(), true, 1.0f);
                out.deleteFile();
                juce::FileOutputStream os(out);
                if (os.openedOk())
                    juce::PNGImageFormat().writeImageToStream(img, os);
            }
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
        });
    }

    void closeButtonPressed() override
    {
        content->requestClose([] { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
    }

private:
    void focusInitialControl()
    {
        if (content != nullptr && isShowing() && isActiveWindow()
            && (!hasKeyboardFocus(true) || hasKeyboardFocus(false)))
            if (auto* target = content->initialFocusTarget())
                target->grabKeyboardFocus();
    }

    InstallerContentComponent* content = nullptr;
};

class SerumFinderInstallerApp : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "Serum Finder Setup"; }
    const juce::String getApplicationVersion() override { return "1.5.1"; }

    void initialise(const juce::String& commandLine) override
    {
        juce::StringArray tokens;
        tokens.addTokens(commandLine, true);
        if (tokens.contains("--silent"))
        {
            auto env = detectEnvironment();
            mergeExistingConfig(env);
            juce::String vst3Dir = env.defaultVst3Dir;
            juce::String captureDir;
            for (int i = 0; i < tokens.size() - 1; ++i)
            {
                if (tokens[i] == "--vst3-dir")
                    vst3Dir = tokens[i + 1].unquoted();
                else if (tokens[i] == "--capture-dir")
                    captureDir = tokens[i + 1].unquoted();
            }
            if (captureDir.isEmpty())
                captureDir = vst3Dir;
            juce::String msg;
            const bool ok = performInstall(env, juce::File(vst3Dir), juce::File(captureDir), env.s1Plugin, env.s2Plugin, env.folders, msg);
            std::printf("%s\n", msg.toRawUTF8());
            setApplicationReturnValue(ok ? 0 : 1);
            quit();
            return;
        }
        // English unless the user picked Russian before (ui.json); --ru / --en override for design checks
        sfi18n::setRussian(tokens.contains("--ru") || (!tokens.contains("--en") && sf::loadLanguagePreference() == "ru"));
       #if JUCE_WINDOWS
        // UIA events are suppressed until JUCE returns from initialise().
        juce::MessageManager::callAsync([this, tokens] {
            if (juce::JUCEApplicationBase::getInstance() == this && mainWindow == nullptr
                && !juce::MessageManager::getInstance()->hasStopMessageBeenSent())
                createMainWindow(tokens);
        });
       #else
        createMainWindow(tokens);
       #endif
    }

    void createMainWindow(const juce::StringArray& tokens)
    {
        mainWindow = std::make_unique<InstallerWindow>();
        if (const int i = tokens.indexOf("--preview-page"); i >= 0 && i + 1 < tokens.size())
        {
            const auto page = tokens[i + 1].unquoted();
            if (page == "0" || page == "1" || page == "2")
                mainWindow->preview(page.getIntValue());
        }
        if (tokens.contains("--dark"))
            mainWindow->setDarkForPreview(true);
        if (tokens.contains("--preview-dialog"))
            mainWindow->previewDialog(tokens.contains("--dark"));
        if (tokens.contains("--preview-speed-info"))
            mainWindow->previewSpeedInfo();
        if (const int i = tokens.indexOf("--snapshot"); i >= 0 && i + 1 < tokens.size())
            mainWindow->snapshotAndQuit(juce::File(tokens[i + 1].unquoted()));
    }

    void systemRequestedQuit() override
    {
        // Close path from buttons and the OS: buttons only call this after confirming
        quit();
    }

    void shutdown() override { mainWindow.reset(); }

private:
    std::unique_ptr<InstallerWindow> mainWindow;
};

START_JUCE_APPLICATION(SerumFinderInstallerApp)
