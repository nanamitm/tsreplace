// Encoder process groups must be reaped by a fatal Host exit however close it comes to the encoder's launch.
#include "rgy_pipe.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
// Set in a Host that is to die after creating the encoder's process group but before confirming the launch.
volatile sig_atomic_t dieAtGroupCreation = 0;
}

// The core library resolves setpgid() to this definition, which lets the test stop the Host at a precise point.
// The encoder side, setpgid(0, 0), is passed through unchanged.
extern "C" int setpgid(pid_t pid, pid_t group) noexcept {
    const int result = static_cast<int>(syscall(SYS_setpgid, pid, group));
    if (pid != 0 && dieAtGroupCreation) _exit(0); // As if killed: nothing signals the encoder group.
    return result;
}

namespace {
bool alive(pid_t pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(stat, line)) return false;
    const auto end = line.rfind(')');
    return end != std::string::npos && end + 2 < line.size() && line[end + 2] != 'Z' && line[end + 2] != 'X';
}

// The encoder records its pid; a recorded process alive after its Host has gone has escaped the cleanup.
std::vector<pid_t> survivors(const std::string& record) {
    std::set<pid_t> pids;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    do {
        std::ifstream input(record);
        for (pid_t pid = 0; input >> pid;) pids.insert(pid);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (std::chrono::steady_clock::now() < end);
    std::vector<pid_t> result;
    for (const auto pid : pids) if (alive(pid)) result.push_back(pid);
    return result;
}

std::vector<tstring> encoder(const std::string& record) {
    return { "/bin/sh", "-c", "echo $$ >> '" + record + "'; exec sleep 30" };
}

// Like terminateHost(): signal the registered encoder groups, then the Host's own group, while a launch is under way.
int hostExitDuringLaunch(const std::string& record, int delayMicroseconds) {
    const pid_t host = fork();
    if (host < 0) return -1;
    if (host == 0) {
        setpgid(0, 0);
        std::thread launch([&] {
            auto process = createRGYPipeProcess();
            process->init(PIPE_MODE_DISABLE, PIPE_MODE_DISABLE, PIPE_MODE_DISABLE);
            process->run(encoder(record), nullptr, 0, false, false);
            pause();
        });
        std::this_thread::sleep_for(std::chrono::microseconds(delayMicroseconds));
        rgy_pipe_signal_process_groups(SIGKILL);
        kill(0, SIGKILL);
        _exit(1);
    }
    int status = 0;
    while (waitpid(host, &status, 0) < 0 && errno == EINTR) {}
    return 0;
}

// A Host that dies after the encoder has its own process group but before the launch is confirmed must not
// leave the encoder running: it would be in no group that the Host's cleanup reaches.
bool noLaunchWithoutConfirmation(const std::string& record) {
    const pid_t host = fork();
    if (host < 0) return false;
    if (host == 0) {
        dieAtGroupCreation = 1;
        auto process = createRGYPipeProcess();
        process->init(PIPE_MODE_DISABLE, PIPE_MODE_DISABLE, PIPE_MODE_DISABLE);
        process->run(encoder(record), nullptr, 0, false, false);
        _exit(1); // setpgid() must have ended the Host already.
    }
    int status = 0;
    while (waitpid(host, &status, 0) < 0 && errno == EINTR) {}
    const auto left = survivors(record);
    for (const auto pid : left) kill(pid, SIGKILL);
    std::ifstream input(record);
    pid_t started = 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && !(input >> started);
}

// Once the process has started to terminate, no encoder may start any more.
bool noLaunchAfterTermination(const std::string& record) {
    const pid_t host = fork();
    if (host < 0) return false;
    if (host == 0) {
        rgy_pipe_signal_process_groups(SIGTERM);
        auto process = createRGYPipeProcess();
        process->init(PIPE_MODE_DISABLE, PIPE_MODE_DISABLE, PIPE_MODE_DISABLE);
        _exit(process->run(encoder(record), nullptr, 0, false, false) != 0 ? 0 : 1);
    }
    int status = 0;
    while (waitpid(host, &status, 0) < 0 && errno == EINTR) {}
    const auto left = survivors(record);
    for (const auto pid : left) kill(pid, SIGKILL);
    std::ifstream input(record);
    pid_t started = 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && !(input >> started);
}
} // namespace

int main(int argc, char** argv) {
    char directory[] = "/tmp/encoder-group-tests-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    const std::string root(directory);
    int failures = 0;

    const auto unconfirmed = root + "/unconfirmed.txt";
    if (!noLaunchWithoutConfirmation(unconfirmed)) {
        std::cerr << "FAIL: an encoder started although its Host died before registering it\n";
        ++failures;
    } else {
        std::cout << "PASS: no encoder starts unless its Host has registered it\n";
    }
    std::remove(unconfirmed.c_str());

    const auto refused = root + "/refused.txt";
    if (!noLaunchAfterTermination(refused)) {
        std::cerr << "FAIL: an encoder started after termination had begun\n";
        ++failures;
    } else {
        std::cout << "PASS: no encoder starts after termination has begun\n";
    }

    // Sweep a terminateHost()-like exit across the whole launch. The window above is too narrow to hit this way;
    // this checks that a launch overlapping the exit, at any point, leaves nothing behind.
    std::mt19937 random(12345);
    std::uniform_int_distribution<int> delay(0, 1500);
    const int rounds = argc > 1 ? std::stoi(argv[1]) : 100;
    int escaped = 0;
    for (int i = 0; i < rounds; ++i) {
        const auto record = root + "/race-" + std::to_string(i) + ".txt";
        if (hostExitDuringLaunch(record, delay(random)) != 0) { ++failures; break; }
        const auto left = survivors(record);
        for (const auto pid : left) kill(pid, SIGKILL);
        escaped += left.empty() ? 0 : 1;
        std::remove(record.c_str());
    }
    if (escaped) {
        std::cerr << "FAIL: an encoder outlived its Host in " << escaped << " of " << rounds << " launches\n";
        ++failures;
    } else {
        std::cout << "PASS: no encoder outlived its Host in " << rounds << " launches\n";
    }
    std::remove(refused.c_str());
    rmdir(directory);
    return failures ? 1 : 0;
}
