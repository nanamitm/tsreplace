#pragma once
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define TSR_T(text) text
#ifndef EDCB_INI_ROOT
#define EDCB_INI_ROOT "/var/local/edcb"
#endif
extern char** environ;
// The same types as EDCB and the tsreplace core use on Linux.
typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned int DWORD;
typedef unsigned long long ULONGLONG;
#ifndef FALSE
#define FALSE 0
#define TRUE 1
#endif
#ifndef WINAPI
#define WINAPI
#endif

// Defined by the tsreplace core (rgy_pipe_linux.cpp): signals the process group of every running external encoder.
void rgy_pipe_signal_process_groups(int sig);

namespace tsr {
namespace fs = std::filesystem;
using NativeChar = char;
using NativeString = std::string;
inline fs::path configOverride;
struct Handle { // A file descriptor. All of them are closed on exec, so an encoder never holds one open.
    int value = -1;
    Handle() = default;
    explicit Handle(int fd) : value(fd) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(int fd = -1) { if (value >= 0) { const int error = errno; ::close(value); errno = error; } value = fd; }
    int release() { int fd = value; value = -1; return fd; }
    explicit operator bool() const { return value >= 0; }
};

// ---- Module, settings and strings ----
inline bool hostProgram = false; // Set by the Host, which is an executable and not a plugin.
inline fs::path modulePath() {
    if (hostProgram) return fs::read_symlink("/proc/self/exe");
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(&modulePath), &info) || !info.dli_fname) throw std::runtime_error("module path");
    return fs::absolute(info.dli_fname);
}
// EDCB keeps settings apart from the plugins and names them after the whole file name, as "Write_TSReplac.so.ini".
inline fs::path iniPath() {
    if (!configOverride.empty()) return configOverride;
    const char* fixed = getenv("WRITE_TSREPLAC_INI");
    if (fixed && *fixed) return fs::absolute(fixed);
    return fs::path(EDCB_INI_ROOT) / (modulePath().filename().native() + ".ini");
}
inline fs::path pluginIniPath() {
    const char* fixed = getenv("WRITE_TSREPLAC_INI");
    return fixed && *fixed ? fs::absolute(fixed) : fs::path(EDCB_INI_ROOT) / "Write_TSReplac.so.ini";
}
// Relative HostPath and EncoderPath values start here. The Host is installed next to the plugin.
inline fs::path baseDirectory() { return modulePath().parent_path(); }
// Reads the INI like EDCB does: UTF-8, names in any case, one pair of surrounding quotes removed.
inline std::string readSetting(const char* key, const char* fallback) {
    std::string text;
    for (int retry = 0;; ++retry) {
        Handle file(open(iniPath().c_str(), O_RDONLY | O_CLOEXEC));
        if (!file) {
            if (errno == ENOENT || errno == ENOTDIR) return fallback;
            throw std::runtime_error("open INI");
        }
        // EDCB rewrites the file in place while it holds an exclusive lock.
        if (flock(file.value, LOCK_SH | LOCK_NB) != 0) {
            if (retry >= 200) throw std::runtime_error("lock INI");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        char buffer[4096];
        ssize_t count;
        while ((count = read(file.value, buffer, sizeof(buffer))) > 0 || (count < 0 && errno == EINTR))
            if (count > 0) text.append(buffer, static_cast<size_t>(count));
        if (count < 0) throw std::runtime_error("read INI");
        break;
    }
    if (text.compare(0, 3, "\xef\xbb\xbf") == 0) text.erase(0, 3);
    auto trim = [](std::string value) {
        const auto first = value.find_first_not_of("\t\r ");
        if (first == std::string::npos) return std::string();
        return value.substr(first, value.find_last_not_of("\t\r ") - first + 1);
    };
    bool section = false;
    for (size_t start = 0; start < text.size();) {
        const size_t end = std::min(text.find('\n', start), text.size());
        const auto line = trim(text.substr(start, end - start));
        start = end + 1;
        if (line.empty() || line[0] == ';') continue;
        if (line[0] == '[') { section = strcasecmp(line.c_str(), "[SET]") == 0; continue; }
        const auto equal = line.find('=');
        if (!section || equal == std::string::npos || strcasecmp(trim(line.substr(0, equal)).c_str(), key) != 0) continue;
        auto value = trim(line.substr(equal + 1));
        if (value.size() > 1 && (value[0] == '"' || value[0] == '\'') && value.front() == value.back())
            value = value.substr(1, value.size() - 2);
        return value;
    }
    return fallback;
}
inline unsigned readNumber(const char* key, int fallback) {
    const auto text = readSetting(key, "");
    char* end = nullptr;
    const long long value = strtoll(text.c_str(), &end, 10);
    return static_cast<unsigned>(end == text.c_str() ? fallback : std::clamp<long long>(value, 0, INT_MAX));
}
inline bool sameText(const std::string& a, const char* b) { return strcasecmp(a.c_str(), b) == 0; }
// Splits like a shell does, without expanding anything.
inline std::vector<std::string> splitArguments(const std::string& line) {
    std::vector<std::string> result;
    std::string current;
    bool active = false;
    char quoted = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted == '\'') {
            if (c == '\'') quoted = 0; else current += c;
        } else if (c == '\\' && i + 1 < line.size() && (!quoted || line[i + 1] == '"' || line[i + 1] == '\\')) {
            current += line[++i]; active = true;
        } else if (quoted) {
            if (c == '"') quoted = 0; else current += c;
        } else if (c == '"' || c == '\'') {
            quoted = c; active = true;
        } else if (c == ' ' || c == '\t') {
            if (active) result.push_back(std::move(current));
            current.clear(); active = false;
        } else { current += c; active = true; }
    }
    if (quoted) throw std::runtime_error("unterminated quote in options");
    if (active) result.push_back(std::move(current));
    return result;
}
// EDCB passes names as UTF-32 in wchar_t.
inline std::string toNative(const wchar_t* text) {
    std::string result;
    for (; *text; ++text) {
        const auto c = static_cast<uint32_t>(*text);
        if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) throw std::runtime_error("invalid character in file name");
        if (c < 0x80) result += static_cast<char>(c);
        else if (c < 0x800) { result += static_cast<char>(0xc0 | c >> 6); result += static_cast<char>(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            result += static_cast<char>(0xe0 | c >> 12); result += static_cast<char>(0x80 | (c >> 6 & 63));
            result += static_cast<char>(0x80 | (c & 63));
        } else {
            result += static_cast<char>(0xf0 | c >> 18); result += static_cast<char>(0x80 | (c >> 12 & 63));
            result += static_cast<char>(0x80 | (c >> 6 & 63)); result += static_cast<char>(0x80 | (c & 63));
        }
    }
    return result;
}
// Only used for names made by toNative(), which are valid UTF-8.
inline std::wstring toWide(const std::string& text) {
    std::wstring result;
    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        int more = first < 0x80 ? 0 : first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        uint32_t c = more == 0 ? first : first & (0x3f >> more);
        for (; more && i < text.size(); --more) c = c << 6 | (static_cast<unsigned char>(text[i++]) & 63);
        result += static_cast<wchar_t>(c);
    }
    return result;
}
inline void debugMessage(const std::string& text) { fputs(text.c_str(), stderr); }
inline void printError(const std::string& text) { fputs(text.c_str(), stderr); }

// ---- Time, events and threads ----
inline ULONGLONG tickMs() {
    return static_cast<ULONGLONG>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline void sleepMs(DWORD ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline DWORD lastError() { return static_cast<DWORD>(errno); }
inline DWORD processId() { return static_cast<DWORD>(getpid()); }
// Like poll(), but a signal does not end the wait early.
inline int pollUntil(pollfd* items, nfds_t count, ULONGLONG deadline) {
    for (;;) {
        const auto now = tickMs();
        const int left = deadline == ULLONG_MAX ? -1 : now >= deadline ? 0 : static_cast<int>(std::min<ULONGLONG>(deadline - now, INT_MAX));
        const int result = poll(items, count, left);
        if (result >= 0 || errno != EINTR) return result;
    }
}
struct Event { // Stays set.
    Handle handle{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    Event() { if (!handle) throw std::runtime_error("create event"); }
    void set() {
        const uint64_t one = 1;
        while (::write(handle.value, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    bool wait(DWORD ms) {
        pollfd item{handle.value, POLLIN, 0};
        return pollUntil(&item, 1, tickMs() + ms) > 0;
    }
};
struct Worker {
    std::thread thread;
    std::unique_ptr<Event> done;
    template<class F> void start(F operation) {
        done = std::make_unique<Event>();
        thread = std::thread([operation = std::move(operation), event = done.get()]() mutable { operation(); event->set(); });
    }
    bool joinable() const { return thread.joinable(); }
    void join() { thread.join(); }
    bool wait(DWORD ms) { return !thread.joinable() || done->wait(ms); }
    void cancelIo() {} // Pipe calls also wait for the abort event.
};

// ---- Files ----
inline bool writeAll(int fd, const BYTE* data, size_t size) {
    while (size) {
        const ssize_t written = ::write(fd, data, std::min<size_t>(size, 1024 * 1024));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}
inline Handle createFile(const fs::path& path) { return Handle(open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666)); }
// Sets taken when another name has to be tried. The lock is the one EDCB takes on recordings:
// another recording that is still being written is never truncated.
inline Handle createRecording(const fs::path& path, bool overwrite, bool& taken) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (overwrite ? 0 : O_EXCL), 0666);
    taken = fd < 0 && errno == EEXIST;
    if (fd < 0) return Handle();
    if (flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
        taken = true;
        ::close(fd);
        return Handle();
    } // Some network file systems have no locks.
    if (ftruncate(fd, 0) != 0) {
        const int error = errno;
        ::close(fd);
        errno = error;
        return Handle();
    }
    return Handle(fd);
}
inline bool flushFile(const Handle& file) { return fsync(file.value) == 0; }
// Also succeeds if there is no such file.
inline bool removeFile(const fs::path& path) { return unlink(path.c_str()) == 0 || errno == ENOENT || errno == ENOTDIR; }
// A name is limited to 255 bytes, which is only 85 Japanese characters. EDCB can use all of them for
// the recording, so shorten the names derived from it and tell them apart with a hash.
inline fs::path sidecar(const std::string& recording, const char* suffix) {
    const fs::path path(recording);
    auto name = path.filename().native();
    if (name.size() + strlen(suffix) <= NAME_MAX) return recording + suffix;
    uint32_t hash = 2166136261u;
    for (const unsigned char c : name) hash = (hash ^ c) * 16777619u;
    char tag[16];
    snprintf(tag, sizeof(tag), "~%08x", hash);
    size_t length = NAME_MAX - strlen(suffix) - strlen(tag);
    while (length && (static_cast<unsigned char>(name[length]) & 0xc0) == 0x80) --length; // Keep whole characters.
    return path.parent_path() / (name.substr(0, length) + tag + suffix);
}
inline std::string logText(std::string text) {
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    return text;
}
inline bool replaceFile(const fs::path& target, const std::string& contents, DWORD) {
    static std::atomic<unsigned long> serial{0};
    const auto temporary = target.parent_path() / (".Write_TSReplac." + std::to_string(getpid()) + "." + std::to_string(++serial) + ".tmp");
    bool written;
    {
        Handle file = createFile(temporary);
        written = file && writeAll(file.value, reinterpret_cast<const BYTE*>(contents.data()), contents.size());
    }
    if (written && rename(temporary.c_str(), target.c_str()) == 0) return true;
    unlink(temporary.c_str());
    return false;
}
inline std::string readSmallFile(const fs::path& path) {
    Handle file(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    char buffer[128];
    const ssize_t count = file ? read(file.value, buffer, sizeof(buffer)) : 0;
    return std::string(buffer, count > 0 ? static_cast<size_t>(count) : 0);
}

// ---- Pipes inside the Host ----
inline bool setBlocking(int fd, bool blocking) {
    const int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, blocking ? flags & ~O_NONBLOCK : flags | O_NONBLOCK) == 0;
}
inline bool createPipe(Handle& read, Handle& write) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
    read.reset(fds[0]); write.reset(fds[1]);
    return true;
}
// The stream takes the handle over. Returns null on failure.
inline FILE* openStream(Handle& pipe, bool write) {
    FILE* stream = fdopen(pipe.value, write ? "wb" : "rb");
    if (stream) pipe.release();
    return stream;
}
inline bool writePipe(const Handle& pipe, const BYTE* data, size_t size, Event& abort, Event* alsoAbort = nullptr) {
    if (!setBlocking(pipe.value, false)) return false;
    while (size) {
        const ssize_t written = ::write(pipe.value, data, size);
        if (written > 0) { data += written; size -= static_cast<size_t>(written); continue; }
        if (written < 0 && errno == EINTR) continue;
        if (written == 0 || errno != EAGAIN) return false;
        pollfd items[]{{pipe.value, POLLOUT, 0}, {abort.handle.value, POLLIN, 0}, {alsoAbort ? alsoAbort->handle.value : -1, POLLIN, 0}};
        if (pollUntil(items, 3, ULLONG_MAX) < 0) return false;
        if (items[1].revents || items[2].revents) { errno = ECANCELED; return false; }
    }
    return true;
}
// Returns the number of bytes, zero at the end, or a negative value on failure.
inline int readPipe(const Handle& pipe, BYTE* data, size_t size, Event& abort) {
    for (;;) {
        pollfd items[]{{pipe.value, POLLIN, 0}, {abort.handle.value, POLLIN, 0}};
        if (pollUntil(items, 2, ULLONG_MAX) < 0) return -1;
        if (items[1].revents) { errno = ECANCELED; return -1; }
        const ssize_t count = read(pipe.value, data, size);
        if (count >= 0 || errno != EINTR) return static_cast<int>(count);
    }
}
// Carries the output of the built-in encoder to the tsreplace core, which opens it by name.
class ReplacementPipe {
public:
    bool create() {
        if (!createPipe(reader, writer)) return false;
        fcntl(writer.value, F_SETPIPE_SZ, 256 * 1024); // Only an optimization.
        pipeName = "/dev/fd/" + std::to_string(reader.value);
        return true;
    }
    const std::string& name() const { return pipeName; }
    // The core can open the pipe at any time: the read end stays open until close(), so nothing is lost before.
    void connect(Event&, Event&) {}
    bool write(const BYTE* data, size_t size, Event& abort, Event& coreDone) { return writePipe(writer, data, size, abort, &coreDone); }
    bool flush() { return true; }
    void endOfFile() { writer.reset(); }
    void close() { writer.reset(); reader.reset(); }
private:
    Handle reader, writer;
    std::string pipeName;
};

// ---- Host process ----
constexpr DWORD timeoutExitCode = 124;
// The Host and the built-in encoder share a process group, which terminateHost() kills as a whole.
// An external encoder runs in a process group of its own, so that its descendants can be killed with it,
// and terminateHost() kills that group separately.
inline bool ownChildren() {
    if (getpgrp() != getpid() && setpgid(0, 0) != 0) return false;
    // systemd stops a service by signalling all of its processes at once. The recording still has to be
    // finished then, which begins when the plugin ends it or disappears. SIGKILL remains for a timeout.
    for (int number : {SIGTERM, SIGINT, SIGHUP, SIGPIPE}) signal(number, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    return true;
}
inline void terminateHost(DWORD code) {
    ::rgy_pipe_signal_process_groups(SIGKILL);
    if (getpgrp() == getpid()) kill(0, SIGKILL);
    _exit(static_cast<int>(code));
}
// The plugin passes the number of an inherited socket. Descriptors that EDCB or a tuner driver left
// open for new processes are closed, so that a finishing Host never keeps a tuner busy.
inline Handle openChannel(const char* name) {
    char* end = nullptr;
    const long fd = strtol(name, &end, 10);
    int type = 0;
    socklen_t length = sizeof(type);
    if (end == name || *end || fd <= STDERR_FILENO || fd > INT_MAX ||
        getsockopt(static_cast<int>(fd), SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_STREAM) return Handle();
    std::vector<int> inherited;
    for (const auto& entry : fs::directory_iterator("/proc/self/fd")) {
        const int other = atoi(entry.path().filename().c_str());
        if (other > STDERR_FILENO && other != fd) inherited.push_back(other);
    }
    for (const int other : inherited) ::close(other); // Including the directory, which is closed already.
    fcntl(static_cast<int>(fd), F_SETFD, FD_CLOEXEC);
    return Handle(static_cast<int>(fd));
}
inline bool blockingTransfer(const Handle& channel, void* buffer, DWORD size, bool write) {
    auto ptr = static_cast<BYTE*>(buffer);
    while (size) {
        const ssize_t count = write ? send(channel.value, ptr, size, MSG_NOSIGNAL) : recv(channel.value, ptr, size, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        ptr += count; size -= static_cast<DWORD>(count);
    }
    return true;
}
inline bool processGone(DWORD pid) {
    if (kill(static_cast<pid_t>(pid), 0) != 0) return errno == ESRCH;
    // Nobody collects a dead Host in a container without an init process.
    const auto stat = readSmallFile("/proc/" + std::to_string(pid) + "/stat");
    const auto name = stat.rfind(") ");
    return name != std::string::npos && name + 2 < stat.size() && (stat[name + 2] == 'Z' || stat[name + 2] == 'X');
}

// ---- Plugin side of the connection ----
inline bool transfer(const Handle& channel, void* buffer, DWORD size, bool write, DWORD timeout = 10000) {
    auto ptr = static_cast<BYTE*>(buffer);
    const ULONGLONG deadline = tickMs() + timeout;
    while (size) {
        const ssize_t count = write ? send(channel.value, ptr, size, MSG_NOSIGNAL | MSG_DONTWAIT) : recv(channel.value, ptr, size, MSG_DONTWAIT);
        if (count > 0) { ptr += count; size -= static_cast<DWORD>(count); continue; }
        if (count < 0 && errno == EINTR) continue;
        if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return false;
        pollfd item{channel.value, static_cast<short>(write ? POLLOUT : POLLIN), 0};
        if (pollUntil(&item, 1, deadline) <= 0) return false;
    }
    return true;
}
// Starts a Host connected to the channel. The Host keeps running when this process ends.
inline bool launchHost(const fs::path& host, Handle& channel) {
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) return false;
    Handle own(sockets[0]), theirs(sockets[1]), null(open("/dev/null", O_RDWR | O_CLOEXEC));
    // dup2() below must neither hit the socket nor keep the close-on-exec flag.
    while (theirs && theirs.value <= STDERR_FILENO) theirs.reset(fcntl(theirs.value, F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
    while (null && null.value <= STDERR_FILENO) null.reset(fcntl(null.value, F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
    if (!theirs || !null) return false;
    // This process has other threads, so the child may only use async-signal-safe functions.
    std::string program = host.native(), pipeOption = "--pipe", number = std::to_string(theirs.value), iniOption = "--ini", ini = iniPath().native();
    const std::string directory = baseDirectory().native();
    char* arguments[]{program.data(), pipeOption.data(), number.data(), iniOption.data(), ini.data(), nullptr};
    const pid_t child = fork();
    if (child == 0) {
        // A new session and a second fork detach the Host from this process and its terminal.
        // The first child ends at once, so this process never has to collect a finished Host.
        if (setsid() < 0) _exit(1);
        const pid_t grandchild = fork();
        if (grandchild != 0) _exit(grandchild < 0);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) if (dup2(null.value, fd) < 0) _exit(1);
        if (fcntl(theirs.value, F_SETFD, 0) != 0) _exit(1);
        if (chdir(directory.c_str()) != 0 && chdir("/") != 0) _exit(1);
        execve(program.c_str(), arguments, environ);
        _exit(127);
    }
    if (child < 0) return false;
    int status = 0;
    pid_t waited;
    while ((waited = waitpid(child, &status, 0)) < 0 && errno == EINTR) {}
    if (waited == child && (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) return false;
    // If the program cannot be started, its end of the connection closes and the first request fails.
    channel.reset(own.release());
    return true;
}
} // namespace tsr
