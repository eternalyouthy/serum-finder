#include "BackendClient.h"

#include <mutex>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#else
 #include <cerrno>
 #include <fcntl.h>
 #include <signal.h>
 #include <spawn.h>
 #include <sys/types.h>
 #include <sys/wait.h>
 #include <unistd.h>
 #include <string>
 #include <vector>
 #if JUCE_MAC
  #include <crt_externs.h>
  #include <libproc.h>
  #include <sys/sysctl.h>
 #else
extern char** environ;
 #endif
#endif

namespace
{
constexpr int kMaxAutoStarts = 3;                // automatic launches before we ask the user
constexpr int kAutoStartBackoffMs[] = { 0, 3000, 10000 };
constexpr double kStartupTimeoutSec = 300.0;     // a cold first start on macOS can take minutes
constexpr juce::int64 kNotRespondingMs = 30000;  // process up but /health silent this long

// Launches the backend so that it inherits none of the DAW's open handles / file descriptors.
// juce::ChildProcess cannot do this: on Windows it calls CreateProcess with bInheritHandles=TRUE,
// on macOS it fork()s without closing descriptors. The backend deliberately outlives the DAW, so an
// inherited handle stays open after the DAW quits; Ableton then cannot reopen its own Undo history
// file on the next start ("Failed to access the Undo history file" / "Undo history is broken").
class BackendProcess
{
public:
    BackendProcess() = default;
    BackendProcess(const BackendProcess&) = delete;
    BackendProcess& operator=(const BackendProcess&) = delete;

    ~BackendProcess()
    {
        // Leaves the process running, like juce::ChildProcess: the backend is shared and outlives us.
#if JUCE_WINDOWS
        if (process != nullptr)
            CloseHandle(process);
#endif
    }

    bool start(const juce::StringArray& args, const juce::File& workingDir)
    {
        if (args.isEmpty())
            return false;
#if JUCE_WINDOWS
        juce::String cmd;
        for (const auto& a : args)
            cmd << quoteWindowsArg(a) << " ";
        std::wstring cmdLine(cmd.trimEnd().toWideCharPointer());  // CreateProcessW may write to it
        const juce::String dir = workingDir.isDirectory() ? workingDir.getFullPathName() : juce::String();

        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr,
                            FALSE,  // bInheritHandles: the whole point of this class
                            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP,
                            nullptr, dir.isNotEmpty() ? dir.toWideCharPointer() : nullptr, &si, &pi))
            return false;
        CloseHandle(pi.hThread);
        process = pi.hProcess;
        return true;
#else
        std::vector<std::string> storage;
        for (const auto& a : args)
            storage.push_back(a.toStdString());
        std::vector<char*> argv;
        for (auto& a : storage)
            argv.push_back(a.data());
        argv.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        for (int fd = 0; fd < 3; ++fd)
            posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", fd == 0 ? O_RDONLY : O_WRONLY, 0);
       #if JUCE_MAC
        if (workingDir.isDirectory())
            posix_spawn_file_actions_addchdir_np(&actions, workingDir.getFullPathName().toRawUTF8());
       #endif

        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
       #ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;  // close every descriptor not set up in `actions`
       #endif
        posix_spawnattr_setflags(&attr, flags);
        posix_spawnattr_setpgroup(&attr, 0);
        sigset_t noSignals, allSignals;
        sigemptyset(&noSignals);
        sigfillset(&allSignals);
        posix_spawnattr_setsigmask(&attr, &noSignals);     // the calling DAW thread may block signals
        posix_spawnattr_setsigdefault(&attr, &allSignals); // and the DAW may ignore some

       #if JUCE_MAC
        char** envp = *_NSGetEnviron();
       #else
        char** envp = environ;
       #endif
        pid_t child = 0;
        const int rc = posix_spawn(&child, argv[0], &actions, &attr, argv.data(), envp);
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        if (rc != 0 || child <= 0)
            return false;
        pid = child;
        return true;
#endif
    }

    bool isRunning()
    {
#if JUCE_WINDOWS
        return process != nullptr && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
#else
        if (pid <= 0 || exited)
            return false;
        int status = 0;
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == 0)
            return true;
        if (r == pid)
        {
            exited = true;
            exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            return false;
        }
        // Already reaped elsewhere (e.g. the host ignores SIGCHLD): fall back to a liveness probe.
        if (::kill(pid, 0) == 0)
            return true;
        exited = true;
        return false;
#endif
    }

    int getExitCode()
    {
#if JUCE_WINDOWS
        DWORD code = 0;
        if (process != nullptr && GetExitCodeProcess(process, &code))
            return static_cast<int>(code);
        return 0;
#else
        isRunning();
        return exitCode;
#endif
    }

    void kill()
    {
#if JUCE_WINDOWS
        if (process != nullptr)
        {
            TerminateProcess(process, 1);
            WaitForSingleObject(process, 3000);
        }
#else
        if (!isRunning())
            return;
        ::kill(pid, SIGKILL);
        for (int i = 0; i < 30 && isRunning(); ++i)
            juce::Thread::sleep(100);
#endif
    }

private:
#if JUCE_WINDOWS
    // MSVC CRT command-line quoting (what Python's argv parser expects).
    static juce::String quoteWindowsArg(const juce::String& arg)
    {
        if (arg.isNotEmpty() && !arg.containsAnyOf(" \t\n\v\""))
            return arg;
        juce::String out("\"");
        int backslashes = 0;
        for (int i = 0; i < arg.length(); ++i)
        {
            const auto c = arg[i];
            if (c == '\\')
            {
                ++backslashes;
                continue;
            }
            if (c == '"')
                out << juce::String::repeatedString("\\", backslashes * 2 + 1) << "\"";
            else
                out << juce::String::repeatedString("\\", backslashes) << juce::String::charToString(c);
            backslashes = 0;
        }
        out << juce::String::repeatedString("\\", backslashes * 2) << "\"";
        return out;
    }

    HANDLE process { nullptr };
#else
    pid_t pid { 0 };
    bool exited { false };
    int exitCode { 0 };
#endif
};

// The backend server is one per machine, so its process handle and the supervision state are
// shared by every plugin instance and every background thread in this DAW process.
struct Supervisor
{
    std::mutex mutex;  // guards everything below
    std::unique_ptr<BackendProcess> proc;
    int autoStarts { 0 };
    juce::int64 lastSpawnMs { 0 };
    juce::String spawnError;        // short cause when we could not even launch the process
    juce::String spawnErrorDetail;
    bool spawnErrorFatal { false };  // retrying cannot help (not installed): skip auto-restarts
    juce::int64 notRespondingSinceMs { 0 };
};

Supervisor& supervisor()
{
    static Supervisor s;
    return s;
}

juce::int64 nowMs() { return juce::Time::currentTimeMillis(); }

// Written by server.py while it starts (see _write_startup_status) and by us right before launch.
struct StartupInfo
{
    bool exists { false };
    int pid { 0 };
    juce::String stage;
    juce::String error;
    double startedSec { 0.0 };
    double updatedSec { 0.0 };
};

juce::File startupFile() { return BackendClient::getRuntimeDir().getChildFile("startup.json"); }

StartupInfo readStartupInfo()
{
    StartupInfo info;
    auto f = startupFile();
    if (!f.existsAsFile())
        return info;
    auto parsed = juce::JSON::parse(f.loadFileAsString());
    if (auto* obj = parsed.getDynamicObject())
    {
        info.exists = true;
        info.pid = static_cast<int>(obj->getProperty("pid"));
        info.stage = obj->getProperty("stage").toString();
        info.error = obj->getProperty("error").toString();
        info.startedSec = static_cast<double>(obj->getProperty("started"));
        info.updatedSec = static_cast<double>(obj->getProperty("updated"));
    }
    return info;
}

void writeLaunchMarker()
{
    // Lets other DAW processes see a launch in progress before Python has written anything.
    const double now = static_cast<double>(nowMs()) / 1000.0;
    auto* obj = new juce::DynamicObject();
    obj->setProperty("pid", 0);
    obj->setProperty("stage", "launching");
    obj->setProperty("error", "");
    obj->setProperty("started", now);
    obj->setProperty("updated", now);
    auto f = startupFile();
    f.getParentDirectory().createDirectory();
    f.replaceWithText(juce::JSON::toString(juce::var(obj), true));
}

juce::String stageLabel(const juce::String& stage)
{
    if (stage == "launching") return "launching Python";
    if (stage == "importing") return "loading libraries";
    if (stage == "loading")   return "loading index";
    if (stage == "binding")   return "opening port";
    if (stage == "ready")     return "connecting";
    return stage.isNotEmpty() ? stage : "launching Python";
}

// True only for a live process that looks like our Python backend, so a recycled PID that
// now belongs to some other program is never reported alive (and never killed).
bool isBackendPidAlive(int pid, bool requirePythonImage = false)
{
    if (pid <= 0)
        return false;
#if JUCE_WINDOWS
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr)
        return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    if (alive)
    {
        wchar_t buf[1024] = {};
        DWORD len = static_cast<DWORD>(std::size(buf));
        if (QueryFullProcessImageNameW(h, 0, buf, &len))
            alive = juce::String(buf).toLowerCase().contains("python");
        else
            alive = !requirePythonImage;
    }
    CloseHandle(h);
    return alive;
#else
    if (::kill(static_cast<pid_t>(pid), 0) != 0)
        return false;  // gone, or not ours (EPERM)
   #if JUCE_MAC
    char path[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_pidpath(pid, path, sizeof(path)) <= 0)
        return !requirePythonImage;  // exists but unreadable (sandboxed host, e.g. AU in Logic)
    return juce::String(path).toLowerCase().contains("python");
   #else
    return !requirePythonImage;
   #endif
#endif
}

// startup.json outlives a reboot, and its PID may by now belong to some other Python program.
// Ours was started before it wrote the file, so a process younger than the file is not ours.
// "Unknown" counts as ours: it still has to be a Python process.
bool isYoungerThanFile(int pid, double updatedSec)
{
    if (pid <= 0 || updatedSec <= 0.0)
        return false;
    double startedSec = 0.0;
#if JUCE_WINDOWS
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)))
    {
        FILETIME created {}, exited {}, kernel {}, user {};
        if (GetProcessTimes(h, &created, &exited, &kernel, &user))
        {
            ULARGE_INTEGER t;
            t.LowPart = created.dwLowDateTime;
            t.HighPart = created.dwHighDateTime;
            startedSec = static_cast<double>(t.QuadPart) / 1.0e7 - 11644473600.0;
        }
        CloseHandle(h);
    }
#elif JUCE_MAC
    proc_bsdinfo info {};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == static_cast<int>(sizeof(info)))
        startedSec = static_cast<double>(info.pbi_start_tvsec);
#else
    // Boot time + field 22 of /proc/<pid>/stat (counted after the ")" that ends the program name)
    const auto stat = juce::File("/proc/" + juce::String(pid) + "/stat").loadFileAsString();
    const auto fields = juce::StringArray::fromTokens(stat.fromLastOccurrenceOf(")", false, false).trim(), " ", "");
    const auto boot = juce::File("/proc/stat").loadFileAsString().fromFirstOccurrenceOf("btime ", false, false).getDoubleValue();
    const auto ticks = static_cast<double>(sysconf(_SC_CLK_TCK));
    if (fields.size() > 19 && boot > 0.0 && ticks > 0.0)
        startedSec = boot + fields[19].getDoubleValue() / ticks;
#endif
    return startedSec > 0.0 && startedSec > updatedSec + 5.0;
}

bool isRecordedBackendAlive(const StartupInfo& info)
{
    return isBackendPidAlive(info.pid) && ! isYoungerThanFile(info.pid, info.updatedSec);
}

void killBackendPid(int pid)
{
    // Only ever kill a process we can positively identify as Python.
    if (!isBackendPidAlive(pid, true))
        return;
#if JUCE_WINDOWS
    if (HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid)))
    {
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
    }
#else
    ::kill(static_cast<pid_t>(pid), SIGTERM);
    for (int i = 0; i < 20 && isBackendPidAlive(pid); ++i)
        juce::Thread::sleep(100);
    if (isBackendPidAlive(pid))
        ::kill(static_cast<pid_t>(pid), SIGKILL);
#endif
}

#if JUCE_MAC
bool sysctlFlag(const char* name)
{
    int value = 0;
    size_t size = sizeof(value);
    return sysctlbyname(name, &value, &size, nullptr, 0) == 0 && value == 1;
}

// A universal python3 started by a DAW that runs under Rosetta also runs as x86_64, and then
// cannot load the arm64 wheels the installer put in the venv ("incompatible architecture").
// Returns the arch to force with /usr/bin/arch, or empty to launch as-is.
juce::String pythonLaunchArch(const BackendDiscovery& disc)
{
    const bool appleSilicon = sysctlFlag("hw.optional.arm64");
    if (disc.pythonArch == "arm64")
        return appleSilicon ? "arm64" : juce::String();
    if (disc.pythonArch == "x86_64")
        return "x86_64";  // Intel Mac, or a venv that was built under Rosetta
    // Older installs did not record the arch; their venv was created natively.
    if (appleSilicon && sysctlFlag("sysctl.proc_translated"))
        return "arm64";
    return {};
}
#endif

juce::String formatLogHint()
{
    return "Log: " + BackendClient::getLogFile().getFullPathName() + "\nClick the message to show the log file.";
}

juce::String detailFrom(const juce::var& resp, const juce::String& fallback)
{
    if (auto* obj = resp.getDynamicObject())
    {
        auto d = obj->getProperty("detail").toString();
        if (d.isEmpty())
            d = obj->getProperty("message").toString();
        if (d.isNotEmpty())
            return d;
    }
    return fallback;
}
} // namespace

namespace
{
constexpr int kInstalledPort = 8765;
constexpr int kDevPort = 8766;  // config.py DEV_BACKEND_PORT

bool isSourceCheckout(const juce::File& dir)
{
    return dir.getChildFile("server.py").existsAsFile()
           && dir.getChildFile("plugin").getChildFile("CMakeLists.txt").existsAsFile();
}

// The source checkout this binary was built in (.../plugin/build/..., or the local test bundle in
// the checkout root), else an empty File. currentExecutableFile is the plugin module itself.
juce::File sourceCheckoutRoot()
{
    static const juce::File root = [] {
        auto dir = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        for (int i = 0; i < 12; ++i)
        {
            const auto parent = dir.getParentDirectory();
            if (parent == dir)
                break;
            dir = parent;
            if (isSourceCheckout(dir))
                return dir;
        }
        return juce::File();
    }();
    return root;
}

// Where SerumFinderSetup puts the backend (same as getStandaloneRoot() in Installer/Main.cpp)
juce::File defaultInstallRoot()
{
#if JUCE_WINDOWS
    const auto local = juce::SystemStats::getEnvironmentVariable("LOCALAPPDATA", {});
    if (juce::File::isAbsolutePath(local))
        return juce::File(local).getChildFile("SerumFinder");
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getSiblingFile("Local")
        .getChildFile("SerumFinder");
#elif JUCE_MAC
    return BackendClient::getAppDataDir();
#else
    const auto xdgData = juce::SystemStats::getEnvironmentVariable("XDG_DATA_HOME", {});
    const auto base = juce::File::isAbsolutePath(xdgData)
        ? juce::File(xdgData)
        : juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".local/share");
    return base.getChildFile("SerumFinder");
#endif
}

juce::File venvPython(const juce::File& root, bool windowless)
{
#if JUCE_WINDOWS
    auto scripts = root.getChildFile(".venv").getChildFile("Scripts");
    if (windowless && scripts.getChildFile("pythonw.exe").existsAsFile())
        return scripts.getChildFile("pythonw.exe");
    return scripts.getChildFile("python.exe");
#else
    juce::ignoreUnused(windowless);
    auto py3 = root.getChildFile(".venv/bin/python3");
    return py3.existsAsFile() ? py3 : root.getChildFile(".venv/bin/python");
#endif
}

// What backend.json would say for this root, for when it is missing or names another copy
BackendDiscovery discoveryFor(const juce::File& root, bool dev)
{
    BackendDiscovery info;
    info.baseUrl = "http://127.0.0.1:" + juce::String(dev ? kDevPort : kInstalledPort);
    info.projectRoot = root.getFullPathName();
    info.pythonExe = venvPython(root, false).getFullPathName();
    info.pythonwExe = venvPython(root, true).getFullPathName();
    info.serverScript = root.getChildFile("server.py").getFullPathName();
    return info;
}

// Same Serum Finder folder? The backend reports Python's Path.resolve(), which follows junctions
// and symlinks (AppData moved to another drive, a symlinked home, /private on macOS), so the
// strings can differ for the very same install. Then compare the server.py file itself: file index
// / inode (unique per volume) + size + modification time. Never reject our own backend for that.
bool sameDir(const juce::String& a, const juce::File& b)
{
    if (!juce::File::isAbsolutePath(a))
        return false;
    const juce::File dirA(a);
    if (dirA == b)
        return true;
    const auto sa = dirA.getChildFile("server.py");
    const auto sb = b.getChildFile("server.py");
    if (!sa.existsAsFile() || !sb.existsAsFile())
        return false;
    const auto idA = sa.getFileIdentifier();
    return idA != 0 && idA == sb.getFileIdentifier() && sa.getSize() == sb.getSize()
           && sa.getLastModificationTime() == sb.getLastModificationTime();
}
} // namespace

BackendClient::BackendClient() = default;

juce::File BackendClient::getRuntimeDir()
{
    return sourceCheckoutRoot() != juce::File() ? getAppDataDir().getChildFile("dev") : getAppDataDir();
}

juce::File BackendClient::getOwnProjectRoot()
{
    if (const auto dev = sourceCheckoutRoot(); dev != juce::File())
        return dev;
    // Written by SerumFinderSetup on every install: the one folder this install's backend lives in
    const auto rec = juce::JSON::parse(getAppDataDir().getChildFile("install.json"));
    const auto recorded = rec.getProperty("project_root", juce::var()).toString();
    if (juce::File::isAbsolutePath(recorded) && juce::File(recorded).getChildFile("server.py").existsAsFile()
        && !isSourceCheckout(juce::File(recorded)))
        return juce::File(recorded);
    const auto standard = defaultInstallRoot();
    if (standard.getChildFile("server.py").existsAsFile())
        return standard;
    return {};
}

juce::File BackendClient::getAppDataDir()
{
    auto appData = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
#if JUCE_MAC
    appData = appData.getChildFile("Application Support");
#endif
    return appData.getChildFile("SerumFinder");
}

juce::File BackendClient::getLogFile()
{
    return getRuntimeDir().getChildFile("server.log");
}

BackendDiscovery BackendClient::loadDiscovery() const
{
    BackendDiscovery info;
    auto discoveryFile = getRuntimeDir().getChildFile("backend.json");

    if (discoveryFile.existsAsFile())
    {
        auto parsed = juce::JSON::parse(discoveryFile);
        if (auto* obj = parsed.getDynamicObject())
        {
            auto host = obj->getProperty("host").toString();
            int port = static_cast<int>(obj->getProperty("port"));
            if (host.isNotEmpty() && port > 0)
                info.baseUrl = "http://" + host + ":" + juce::String(port);
            info.projectRoot = obj->getProperty("project_root").toString();
            info.pythonExe = obj->getProperty("python_exe").toString();
            info.pythonwExe = obj->getProperty("pythonw_exe").toString();
            info.serverScript = obj->getProperty("server_script").toString();
            info.pythonArch = obj->getProperty("python_arch").toString();
        }
    }

    // Only ever our own copy's backend. backend.json is shared by every copy that ran on this
    // machine: an older source checkout or an old installer pointed it at a checkout, and the
    // installed plugin then used that checkout's index without a word.
    const bool dev = sourceCheckoutRoot() != juce::File();
    const auto own = getOwnProjectRoot();
    if (own != juce::File())
    {
        if (!sameDir(info.projectRoot, own))
            info = discoveryFor(own, dev);
    }
    else if (!dev && juce::File::isAbsolutePath(info.projectRoot) && isSourceCheckout(juce::File(info.projectRoot)))
    {
        info = BackendDiscovery {};  // installed, but backend.json names a checkout: never use it
    }
    return info;
}

juce::String BackendClient::getBaseUrl() const
{
    return loadDiscovery().baseUrl;
}

bool BackendClient::httpGetJson(const juce::String& endpoint, juce::var& outJson, int timeoutMs) const
{
    juce::URL url(getBaseUrl() + endpoint);
    int statusCode = 0;
    auto options = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                       .withHttpRequestCmd("GET")
                       .withConnectionTimeoutMs(timeoutMs)
                       .withStatusCode(&statusCode);

    if (auto stream = url.createInputStream(options))
    {
        auto text = stream->readEntireStreamAsString();
        outJson = juce::JSON::parse(text);
        return statusCode < 400 && !outJson.isVoid();
    }
    return false;
}

bool BackendClient::httpPostJson(const juce::String& endpoint, const juce::var& body, juce::var& outJson, int timeoutMs) const
{
    auto jsonText = juce::JSON::toString(body, true);
    juce::URL url = juce::URL(getBaseUrl() + endpoint).withPOSTData(jsonText);
    int statusCode = 0;
    auto options = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inPostData)
                       .withExtraHeaders("Content-Type: application/json; charset=utf-8\r\n")
                       .withHttpRequestCmd("POST")
                       .withConnectionTimeoutMs(timeoutMs)
                       .withStatusCode(&statusCode);

    if (auto stream = url.createInputStream(options))
    {
        auto text = stream->readEntireStreamAsString();
        outJson = juce::JSON::parse(text);
        return statusCode < 400 && !outJson.isVoid();
    }
    return false;
}

bool BackendClient::checkHealth(juce::var& outJson) const
{
    if (!httpGetJson("/health", outJson, 1500))
        return false;
    // Another copy's backend on our port (it reports its folder; older backends do not): not ours,
    // so not online. Launching ours then fails with "port in use" instead of silently using the
    // other copy's index.
    const auto root = outJson.getProperty("project_root", juce::var()).toString();
    const auto own = getOwnProjectRoot();
    return root.isEmpty() || own == juce::File() || sameDir(root, own);
}

BackendStatus BackendClient::pollStatus()
{
    BackendStatus st;
    auto& sv = supervisor();
    if (checkHealth(st.health))
    {
        std::lock_guard<std::mutex> lock(sv.mutex);
        sv.autoStarts = 0;
        sv.spawnError.clear();
        sv.spawnErrorFatal = false;
        sv.notRespondingSinceMs = 0;
        st.state = BackendStatus::State::Online;
        return st;
    }
    std::lock_guard<std::mutex> lock(sv.mutex);
    return evaluateOfflineLocked(true);
}

BackendStatus BackendClient::evaluateOfflineLocked(bool allowAutoStart)
{
    using State = BackendStatus::State;
    auto& sv = supervisor();
    BackendStatus st;
    const auto now = nowMs();
    const double nowSec = static_cast<double>(now) / 1000.0;
    const auto info = readStartupInfo();
    const bool ourAlive = sv.proc != nullptr && sv.proc->isRunning();
    const bool pidAlive = isRecordedBackendAlive(info);
    // A fresh launch marker means some plugin is launching Python right now, unless the marker
    // is our own and our process is already dead (Python failed before writing anything).
    const bool ourMarker = sv.lastSpawnMs > 0
                           && std::abs(info.updatedSec * 1000.0 - static_cast<double>(sv.lastSpawnMs)) < 5000.0;
    const bool launchInProgress = info.stage == "launching" && nowSec - info.updatedSec < 60.0
                                  && (ourAlive || !ourMarker);

    if ((ourAlive || pidAlive || launchInProgress) && info.stage != "error")
    {
        // A backend process exists: wait for it, never start a second one.
        if (info.stage == "ready" && pidAlive)
        {
            // Loaded and listening, but /health timed out: busy (e.g. heavy indexing) or hung.
            if (sv.notRespondingSinceMs == 0)
                sv.notRespondingSinceMs = now;
            if (now - sv.notRespondingSinceMs > kNotRespondingMs)
            {
                st.state = State::Error;
                st.reason = "not responding";
                st.detail = "The backend process is running but has not answered for over 30 s.\n"
                            "Press Restart to kill it and start a fresh one.\n" + formatLogHint();
                return st;
            }
        }
        else
        {
            sv.notRespondingSinceMs = 0;
        }

        double startedSec = info.startedSec > 0.0 ? info.startedSec : nowSec;
        if (ourAlive && sv.lastSpawnMs > 0)
            startedSec = static_cast<double>(sv.lastSpawnMs) / 1000.0;
        st.elapsedSec = juce::jmax(0, static_cast<int>(nowSec - startedSec));

        if (info.stage != "ready" && st.elapsedSec > kStartupTimeoutSec)
        {
            st.state = State::Error;
            st.reason = "startup timed out";
            st.detail = "The backend has been starting for over " + juce::String(static_cast<int>(kStartupTimeoutSec / 60))
                        + " minutes (stuck while " + stageLabel(info.stage) + ").\n"
                        + "Press Restart to try again.\n" + formatLogHint();
            return st;
        }
        st.state = State::Starting;
        st.reason = stageLabel(info.stage);
        st.detail = "The backend is starting (" + st.reason + "). The first start after installing can take a few minutes.";
        return st;
    }

    // Nothing is running. Work out why, for the message.
    sv.notRespondingSinceMs = 0;
    juce::String reason, detail;
    if (sv.spawnError.isNotEmpty())
    {
        reason = sv.spawnError;
        detail = sv.spawnErrorDetail;
    }
    else if (info.stage == "error" && info.error.isNotEmpty())
    {
        reason = info.error;
        detail = "The backend stopped during startup: " + info.error + "\n" + formatLogHint();
    }
    else if (sv.proc != nullptr)
    {
        const int code = sv.proc->getExitCode();
        const bool duringStartup = info.stage.isNotEmpty() && info.stage != "ready";
        reason = duringStartup ? "crashed while " + stageLabel(info.stage)
                               : "backend exited (code " + juce::String(code) + ")";
        detail = "The backend process exited with code " + juce::String(code) + ".\n" + formatLogHint();
    }
    else
    {
        reason = "backend not running";
        detail = "The backend is not running.\n" + formatLogHint();
    }

    if (allowAutoStart && !sv.spawnErrorFatal && sv.autoStarts < kMaxAutoStarts)
    {
        if (now - sv.lastSpawnMs >= kAutoStartBackoffMs[sv.autoStarts])
        {
            ++sv.autoStarts;
            if (launchServerLocked())
            {
                st.state = State::Starting;
                st.reason = stageLabel("launching");
                st.detail = "Starting the backend.";
                return st;
            }
            if (!sv.spawnErrorFatal && sv.autoStarts < kMaxAutoStarts)
            {
                st.state = State::Starting;
                st.retrying = true;
                st.reason = sv.spawnError;
                st.detail = sv.spawnErrorDetail;
                return st;
            }
            st.state = State::Error;
            st.reason = sv.spawnError;
            st.detail = sv.spawnErrorDetail;
            return st;
        }
        // Waiting out the back-off before the next automatic attempt
        st.state = State::Starting;
        st.retrying = true;
        st.reason = reason;
        st.detail = "Last attempt failed (" + reason + "). Retrying automatically.\n" + detail;
        return st;
    }

    st.state = State::Error;
    st.reason = reason;
    st.detail = detail;
    return st;
}

bool BackendClient::launchServerLocked()
{
    auto& sv = supervisor();
    sv.spawnError.clear();
    sv.spawnErrorDetail.clear();
    sv.spawnErrorFatal = false;

    auto fail = [&sv](const juce::String& reason, const juce::String& detail, bool fatal) {
        sv.spawnError = reason;
        sv.spawnErrorDetail = detail;
        sv.spawnErrorFatal = fatal;
        return false;
    };

    auto disc = loadDiscovery();
    if (disc.serverScript.isEmpty())
        return fail("backend not installed",
                    "No Serum Finder backend found for this plugin (" + getRuntimeDir().getChildFile("backend.json").getFullPathName()
                        + ").\nRun the Serum Finder installer again.",
                    true);
    const juce::String exe = disc.pythonwExe.isNotEmpty() ? disc.pythonwExe : disc.pythonExe;
    if (exe.isEmpty() || !juce::File(exe).existsAsFile())
        return fail("Python not found",
                    "Python was not found at \"" + exe + "\".\nRun the Serum Finder installer again.", true);
    if (disc.serverScript.isEmpty() || !juce::File(disc.serverScript).existsAsFile())
        return fail("server.py not found",
                    "The backend script was not found at \"" + disc.serverScript + "\".\nRun the Serum Finder installer again.", true);

    // Serialise launches across bridged/separate DAW processes too.
    juce::InterProcessLock ipcLock("SerumFinderServerSpawn");
    struct ScopedIpcUnlock
    {
        juce::InterProcessLock& l;
        bool locked;
        ~ScopedIpcUnlock() { if (locked) l.exit(); }
    } ipcGuard { ipcLock, ipcLock.enter(5000) };

    // Another DAW process may have launched one while we waited for the lock.
    juce::var health;
    const auto info = readStartupInfo();
    if (checkHealth(health) || (isRecordedBackendAlive(info) && info.stage != "error"))
        return true;

    startupFile().deleteFile();  // never show a previous run's error for this launch
    writeLaunchMarker();
    sv.lastSpawnMs = nowMs();

    juce::StringArray args { exe, "-X", "utf8", disc.serverScript, "--log-to-file" };
#if JUCE_MAC
    // /usr/bin/arch execs Python in place (same PID), so process tracking is unchanged.
    const auto arch = pythonLaunchArch(disc);
    if (arch.isNotEmpty() && juce::File("/usr/bin/arch").existsAsFile())
    {
        args.insert(0, "-" + arch);
        args.insert(0, "/usr/bin/arch");
    }
#endif
    sv.proc = std::make_unique<BackendProcess>();
    if (!sv.proc->start(args, juce::File(disc.serverScript).getParentDirectory()))
    {
        sv.proc.reset();
        startupFile().deleteFile();
        return fail("could not launch Python",
                    "Starting \"" + exe + "\" failed.\nCheck that your antivirus / Gatekeeper is not blocking it.", false);
    }
    return true;
}

bool BackendClient::ensureBackendStarted()
{
    // Bounded by wall-clock time; each pollStatus() costs at most one /health timeout.
    const auto deadline = nowMs() + static_cast<juce::int64>(kStartupTimeoutSec * 1000.0) + 10000;
    for (;;)
    {
        const auto st = pollStatus();
        if (st.state == BackendStatus::State::Online)
            return true;
        if (st.state == BackendStatus::State::Error || nowMs() > deadline)
            return false;
        juce::Thread::sleep(500);
    }
}

void BackendClient::forceRestart()
{
    auto& sv = supervisor();
    std::lock_guard<std::mutex> lock(sv.mutex);

    const auto info = readStartupInfo();
    if (sv.proc != nullptr && sv.proc->isRunning())
        sv.proc->kill();
    if (isRecordedBackendAlive(info))
        killBackendPid(info.pid);  // started by another plugin instance / DAW, or the real interpreter behind a venv launcher
    sv.proc.reset();
    juce::Thread::sleep(300);  // let the OS release the listening port

    startupFile().deleteFile();
    sv.autoStarts = 1;
    sv.notRespondingSinceMs = 0;
    launchServerLocked();
}

bool BackendClient::getConfig(juce::var& outJson) const
{
    return httpGetJson("/config", outJson, 3000);
}

bool BackendClient::detectPaths(juce::var& outJson) const
{
    return httpGetJson("/detect-paths", outJson, 3000);
}

bool BackendClient::saveConfig(const juce::var& configJson, juce::String& outError) const
{
    juce::var resp;
    if (!httpPostJson("/config", configJson, resp, 15000))
    {
        outError = detailFrom(resp, "Failed to reach backend /config endpoint.");
        return false;
    }
    return true;
}

bool BackendClient::searchAudioFile(const juce::File& audioFile,
                                    int topK,
                                    const juce::String& synthFilter,
                                    bool excludeArps,
                                    bool excludeDrums,
                                    double startSec,
                                    double endSec,
                                    juce::Array<SearchMatch>& outMatches,
                                    int& outIndexedTotal,
                                    juce::String& outError) const
{
    outMatches.clear();
    outIndexedTotal = 0;

    if (!audioFile.existsAsFile())
    {
        outError = "Audio file does not exist.";
        return false;
    }

    auto* reqObj = new juce::DynamicObject();
    reqObj->setProperty("path", audioFile.getFullPathName());
    reqObj->setProperty("top_k", topK);
    reqObj->setProperty("synth", synthFilter);
    reqObj->setProperty("exclude_arps", excludeArps);
    reqObj->setProperty("exclude_drums", excludeDrums);
    if (endSec > startSec && startSec >= 0.0)
    {
        reqObj->setProperty("start_sec", startSec);
        reqObj->setProperty("end_sec", endSec);
    }

    auto jsonText = juce::JSON::toString(juce::var(reqObj), true);
    juce::URL url = juce::URL(getBaseUrl() + "/search-path").withPOSTData(jsonText);

    int statusCode = 0;
    auto options = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inPostData)
                       .withExtraHeaders("Content-Type: application/json; charset=utf-8\r\n")
                       .withHttpRequestCmd("POST")
                       .withConnectionTimeoutMs(60000)
                       .withStatusCode(&statusCode);

    auto stream = url.createInputStream(options);
    if (stream == nullptr)
    {
        outError = "Backend search request failed (check if server is running).";
        return false;
    }

    auto text = stream->readEntireStreamAsString();
    auto parsed = juce::JSON::parse(text);
    auto* root = parsed.getDynamicObject();
    if (root == nullptr)
    {
        outError = "Invalid JSON response from backend /search (HTTP " + juce::String(statusCode) + ").";
        return false;
    }

    if (statusCode >= 400 || root->hasProperty("detail"))
    {
        outError = root->getProperty("detail").toString();
        if (outError.isEmpty())
            outError = "Search failed with HTTP " + juce::String(statusCode);
        return false;
    }

    outIndexedTotal = static_cast<int>(root->getProperty("indexed_total"));
    auto resultsVar = root->getProperty("results");
    if (auto* arr = resultsVar.getArray())
    {
        for (const auto& item : *arr)
        {
            if (auto* obj = item.getDynamicObject())
            {
                SearchMatch m;
                m.rank = static_cast<int>(obj->getProperty("rank"));
                m.presetName = obj->getProperty("preset_name").toString();
                m.synth = obj->getProperty("synth").toString();
                m.libraryName = obj->getProperty("library_name").toString();
                m.extension = obj->getProperty("extension").toString();
                m.scorePct = static_cast<double>(obj->getProperty("score_pct"));
                m.cosine = static_cast<double>(obj->getProperty("cosine"));
                m.presetPath = obj->getProperty("preset_path").toString();
                m.previewWavPath = obj->getProperty("preview_wav_path").toString();
                m.previewMidPath = obj->getProperty("preview_mid_path").toString();
                m.previewLowPath = obj->getProperty("preview_low_path").toString();
                m.recommendedLow = obj->getProperty("preview_register").toString() == "low";
                if (m.previewMidPath.isEmpty() && !m.recommendedLow)
                    m.previewMidPath = m.previewWavPath;  // older backend: only the chosen preview
                m.alsoInText = obj->getProperty("also_in_text").toString();
                if (auto* alsoArr = obj->getProperty("also_in").getArray())
                    m.duplicateCount = alsoArr->size();
                outMatches.add(m);
            }
        }
    }
    return true;
}

bool BackendClient::startIndexing(bool retryFailed, juce::String& outError) const
{
    auto* obj = new juce::DynamicObject();
    obj->setProperty("retry_failed", retryFailed);
    juce::var resp;
    if (!httpPostJson("/index/start", juce::var(obj), resp, 5000))
    {
        outError = detailFrom(resp, "Failed to start indexing on backend.");
        return false;
    }
    if (auto* r = resp.getDynamicObject())
    {
        if (r->hasProperty("started") && !static_cast<bool>(r->getProperty("started")))
        {
            outError = detailFrom(resp, "Indexing did not start.");
            return false;
        }
    }
    return true;
}

bool BackendClient::stopIndexing(juce::String& outError) const
{
    juce::var resp;
    if (!httpPostJson("/index/stop", juce::var(new juce::DynamicObject()), resp, 5000))
    {
        outError = "Failed to stop indexing on backend.";
        return false;
    }
    return true;
}

bool BackendClient::getIndexStatus(juce::var& outJson) const
{
    return httpGetJson("/index/status", outJson, 3000);
}

bool BackendClient::setIndexingSpeed(const juce::String& speed, juce::String& outError) const
{
    auto* obj = new juce::DynamicObject();
    obj->setProperty("speed", speed);
    juce::var resp;
    if (!httpPostJson("/index/speed", juce::var(obj), resp, 5000))
    {
        outError = detailFrom(resp, "Could not change the indexing speed.");
        return false;
    }
    return true;
}

bool BackendClient::renderPreset(const juce::File& presetFile, juce::File& outWav, juce::String& outError) const
{
    auto* obj = new juce::DynamicObject();
    obj->setProperty("path", presetFile.getFullPathName());
    juce::var resp;
    // Starting Serum (cold Serum 2, multisample loading) can take a while; the server stops at 120 s.
    const bool ok = httpPostJson("/render-preset", juce::var(obj), resp, 150000);
    if (ok)
    {
        outWav = juce::File(resp["wav_path"].toString());
        if (outWav.existsAsFile())
            return true;
        outError = "Rendered file is missing: " + outWav.getFullPathName();
        return false;
    }
    outError = resp["detail"].toString();
    if (outError.isEmpty())
        outError = "Backend did not answer (is it running?)";
    return false;
}

bool BackendClient::revealFile(const juce::String& path) const
{
    auto* obj = new juce::DynamicObject();
    obj->setProperty("path", path);
    juce::var resp;
    return httpPostJson("/reveal", juce::var(obj), resp, 3000);
}
