// Loads the plugin the way EDCB does on Linux. No video is needed: an empty recording ends as failed.
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using DWORD = unsigned int;
using Clock = std::chrono::steady_clock;
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
struct Api {
    void* library;
    int (*name)(wchar_t*, DWORD*);
    int (*create)(DWORD*);
    int (*remove)(DWORD);
    int (*start)(DWORD, const wchar_t*, int, unsigned long long);
    int (*stop)(DWORD);
    int (*path)(DWORD, wchar_t*, DWORD*);
    int (*add)(DWORD, unsigned char*, DWORD, DWORD*);
    explicit Api(const fs::path& file) {
        library = dlopen(file.c_str(), RTLD_NOW);
        if (!library) throw std::runtime_error(dlerror());
#define BIND(member, symbol) member = reinterpret_cast<decltype(member)>(dlsym(library, symbol)); check(member != nullptr, symbol)
        BIND(name, "GetPlugInName"); BIND(create, "CreateCtrl"); BIND(remove, "DeleteCtrl");
        BIND(start, "StartSave"); BIND(stop, "StopSave"); BIND(path, "GetSaveFilePath"); BIND(add, "AddTSBuff");
#undef BIND
    }
    ~Api() { dlclose(library); }
    fs::path saved(DWORD id) {
        DWORD n = 0; check(path(id, nullptr, &n) && n > 0, "path length");
        std::wstring b(n, L'\0'); check(path(id, b.data(), &n) != 0, "path");
        return fs::path(b.c_str());
    }
    bool begin(DWORD id, const fs::path& file, bool overwrite = false) { return start(id, file.wstring().c_str(), overwrite, 0) != 0; }
};
struct Control {
    Api& api;
    DWORD id = 0;
    explicit Control(Api& a) : api(a) { check(api.create(&id) && id, "create"); }
    ~Control() { if (id) api.remove(id); }
};
std::string load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
int run(const fs::path& host, std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), host.native());
    std::vector<char*> list;
    for (auto& argument : arguments) list.push_back(argument.data());
    list.push_back(nullptr);
    const pid_t pid = fork();
    if (pid == 0) { execv(list[0], list.data()); _exit(127); }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status), "run Host");
    return WEXITSTATUS(status);
}
int waitFor(const fs::path& host, const fs::path& recording) { return run(host, {"--wait", recording.native(), "--timeout", "10"}); }
bool eventually(const std::function<bool()>& condition) {
    for (const auto end = Clock::now() + std::chrono::seconds(10); Clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds(10)))
        if (condition()) return true;
    return false;
}
pid_t hostPid(const fs::path& recording) {
    const auto text = load(recording.native() + ".state.txt");
    return atoi(text.substr(text.find('\n') + 1).c_str());
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    fs::path root;
    try {
        std::string pattern = (fs::temp_directory_path() / "Write_TSReplac_XXXXXX").native();
        check(mkdtemp(pattern.data()) != nullptr, "temporary directory");
        root = fs::path(pattern) / "空白 日本語";
        fs::create_directories(root);
        const auto plugin = root / "Write_TSReplac.so", host = root / "TSReplacHost", ini = root / "Write_TSReplac.so.ini";
        fs::copy_file(fs::absolute(argv[1]), plugin);
        fs::copy_file(fs::absolute(argv[2]), host);
        setenv("WRITE_TSREPLAC_INI", ini.c_str(), 1);
        std::map<std::string, std::string> values;
        // As written by EDCB or an editor: any case, spaces, quotes, a byte order mark, other sections.
        auto set = [&](const std::string& key, const std::string& value) {
            values[key] = value;
            std::ofstream file(ini, std::ios::binary | std::ios::trunc);
            file << "\xef\xbb\xbf; comment\r\n[OTHER]\nWriteStateFile=0\n[set]\n";
            for (const auto& item : values) file << " " << item.first << " = \"" << item.second << "\" \r\n";
            file << "[OTHER2]\nHostPath=missing\n";
        };
        set("stoptimeoutsec", "2"); set("WRITESTATEFILE", "1");
        std::vector<fs::path> outputs;
        {
            Api api(plugin);
            check(!dlsym(api.library, "Setting"), "no settings dialog");
            DWORD length = 0, count = 99;
            check(api.name(nullptr, &length) && length > 1, "name query");
            wchar_t tiny[1]; DWORD tinyLength = 1;
            check(!api.name(tiny, &tinyLength) && tinyLength == length, "short name buffer");
            std::wstring name(length, L'\0');
            check(api.name(name.data(), &length) && name.find(L"映像圧縮") != std::wstring::npos, "name text");
            check(!api.create(nullptr) && !api.remove(9999), "invalid controls");
            check(!api.add(9999, nullptr, 1, &count) && count == 0, "invalid input count");
            Control first(api), second(api);
            const auto output = root / "録画🎬.ts";
            check(api.begin(first.id, output) && api.begin(second.id, output), "parallel start");
            outputs = {api.saved(first.id), api.saved(second.id)};
            check(outputs[0] == output && outputs[1] == root / "録画🎬-(1).ts", "duplicate filename");
            // A recording in progress is locked like EDCB's own, and never truncated by another one.
            const int reader = open(output.c_str(), O_RDONLY | O_CLOEXEC);
            check(reader >= 0 && flock(reader, LOCK_SH | LOCK_NB) != 0, "recording is locked");
            close(reader);
            {
                Control third(api);
                check(api.begin(third.id, output, true), "overwrite start");
                outputs.push_back(api.saved(third.id));
                check(outputs.back() == root / "録画🎬-(2).ts", "busy recording is not overwritten");
            }
            const auto started = Clock::now();
            check(api.stop(first.id), "seal empty input");
            check(Clock::now() - started < std::chrono::milliseconds(500), "stop waits only for acknowledgement");
            check(api.remove(second.id), "DeleteCtrl seals active input"); second.id = 0;
            const auto previous = fs::current_path();
            fs::current_path(root);
            check(api.begin(first.id, "相対.ts"), "restart with a relative path during finalization");
            fs::current_path(previous);
            outputs.push_back(api.saved(first.id));
            check(outputs.back() == root / "相対.ts" && api.stop(first.id), "relative path uses the client's directory");
            // Names may use all 255 bytes. The derived names must still be valid and different.
            std::string title;
            for (int i = 0; i < 83; ++i) title += "長";
            for (const char* last : {"一", "二"}) {
                check(api.begin(first.id, root / (title + last + ".ts")), "longest file name");
                outputs.push_back(api.saved(first.id));
                check(outputs.back().filename().native().size() == 255 && api.stop(first.id), "stop longest file name");
            }
            for (const auto& bad : {std::make_pair("TsreplaceOptions", "--output forbidden.ts"), std::make_pair("TsreplaceOptions", "--service '101"),
                                    std::make_pair("EncoderPath", "missing"), std::make_pair("HostPath", "missing")}) {
                set(bad.first, bad.second);
                check(!api.begin(first.id, root / "bad.ts"), bad.second);
                set(bad.first, "");
                if (std::string(bad.first) == "HostPath") set("HostPath", "TSReplacHost");
            }
            check(!fs::exists(root / "bad.ts"), "rejected settings leave no file");
            // Options only known to the core are rejected by the Host, which logs the reason.
            for (const char* options : {"--service -12", "--service 101abc", "--service"}) {
                set("TsreplaceOptions", options);
                check(!api.begin(first.id, root / "rejected" / "bad.ts"), options);
            }
            set("TsreplaceOptions", "");
            // A Host must not keep descriptors of this process open, for example a tuner device.
            int leak[2];
            check(pipe(leak) == 0, "pipe");
            const auto kept = root / "fd.ts";
            check(api.begin(first.id, kept), "start with an inheritable descriptor");
            close(leak[1]);
            pollfd item{leak[0], POLLIN, 0};
            check(poll(&item, 1, 0) == 1 && (item.revents & POLLHUP), "Host closed inherited descriptors");
            close(leak[0]);
            // systemd signals every process of the service. The plugin still has to end the recording.
            const pid_t pid = hostPid(kept);
            check(pid > 1 && getsid(pid) != getsid(0) && getpgid(pid) == pid, "Host is detached");
            for (int number : {SIGTERM, SIGINT, SIGHUP}) check(kill(pid, number) == 0, "signal Host");
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            check(load(kept.native() + ".state.txt").rfind("RECORDING\n", 0) == 0 && api.stop(first.id), "Host survives SIGTERM");
            outputs.push_back(kept);
            // A killed Host is noticed by the plugin and by --wait.
            const auto killed = root / "killed.ts";
            check(api.begin(first.id, killed), "start");
            check(kill(hostPid(killed), SIGKILL) == 0, "kill Host");
            unsigned char packet[188]{0x47, 0x1f, 0xff, 0x10};
            check(eventually([&] { return !api.add(first.id, packet, sizeof(packet), &count) && count == 0; }), "lost Host is reported");
            check(!api.stop(first.id) && waitFor(host, killed) == 1, "lost Host fails the recording");
            check(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD, "no child processes are left to the client");
        } // dlclose before the Hosts are done.
        for (const auto& output : outputs) check(waitFor(host, output) == 1, "empty recording fails asynchronously");
        int states = 0, markers = 0, logs = 0;
        for (const auto& entry : fs::directory_iterator(root)) {
            const auto name = entry.path().filename().native();
            states += name.find(".state.txt") != std::string::npos; markers += name.find(".failed.txt") != std::string::npos;
            logs += name.find(".tsreplace.log") != std::string::npos;
            check(name.find(".tmp") == std::string::npos, "temporary file left");
        }
        check(states == static_cast<int>(outputs.size()) + 1 && markers == static_cast<int>(outputs.size()) && logs == states, "one state, marker and log per recording");
        for (const bool unset : {true, false}) {
            values.erase("WRITESTATEFILE");
            set("BuiltinGop", "30");
            if (!unset) set("WriteStateFile", "0");
            const auto output = root / (unset ? "state-default.ts" : "state-off.ts");
            { std::ofstream stale(output.native() + ".state.txt"); stale << "COMPLETED\n0\n"; }
            check(waitFor(host, output) == 5, "disabled wait fails despite a stale state");
            {
                Api api(plugin); Control control(api);
                check(api.begin(control.id, output) && !fs::exists(output.native() + ".state.txt"), "old state cleared");
            }
            check(eventually([&] { return load(output.native() + ".tsreplace.log").find("StopTiming end:") != std::string::npos; }), "Host finishes without a state file");
            check(!fs::exists(output.native() + ".state.txt") && fs::exists(output.native() + ".failed.txt"), "only the failure marker");
        }
        for (const std::vector<std::string>& bad : {std::vector<std::string>{}, {"--wait"}, {"--wait", "x", "--timeout", "0"}, {"--wait", "x", "--timeout", "5x"},
                                                    {"--wait", "x", "--timeout", ""}, {"--wait", "x", "--ini"}})
            check(run(host, bad) == 3, "invalid arguments");
        check(run(host, {"--pipe", "1", "--ini", ini.native()}) == 4, "invalid channel");
        fs::remove_all(pattern);
        std::cout << "PASS: ABI, INI formats, Unicode and longest names, locks, parallel controls, fast stop, restart, dlclose, detached Host, signals, lost Host, state files\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << " (artifacts: " << root.string() << ")\n";
        return 1;
    }
}
