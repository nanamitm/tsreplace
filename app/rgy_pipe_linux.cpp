// -----------------------------------------------------------------------------------------
// QSVEnc/NVEnc by rigaya
// -----------------------------------------------------------------------------------------
// The MIT License
//
// Copyright (c) 2011-2016 rigaya
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
// --------------------------------------------------------------------------------------------

#if !(defined(_WIN32) || defined(_WIN64))
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <atomic>
#include <mutex>
#include "rgy_pipe.h"
#include "rgy_tchar.h"

namespace {
// シグナルハンドラから参照するため、ロックを使わない固定長の表で管理する。
std::atomic<pid_t> g_encoderGroups[64];
static_assert(std::atomic<pid_t>::is_always_lock_free, "signal handlers need lock-free atomics");
// rgy_pipe_signal_process_groups()の呼び出し後は、プロセスが終了するため新しいエンコーダを起動しない。
std::atomic<bool> g_encoderGroupsClosed(false);
static_assert(std::atomic<bool>::is_always_lock_free, "signal handlers need lock-free atomics");
// 起動確認を待つ子を一度に1つに限り、別の子が確認用ソケットを引き継いでEOFを遅らせることを防ぐ。
std::mutex g_launchMutex;

bool registerEncoderGroup(pid_t group) {
    for (auto& slot : g_encoderGroups) {
        pid_t empty = 0;
        if (slot.compare_exchange_strong(empty, group)) return true;
    }
    return false;
}

void unregisterEncoderGroup(pid_t group) {
    for (auto& slot : g_encoderGroups) {
        pid_t expected = group;
        if (slot.compare_exchange_strong(expected, 0)) return;
    }
}
} // namespace

void rgy_pipe_signal_process_groups(int sig) {
    // 起動中の親は、登録後にこのフラグを確認する。フラグを立ててから表を走査するので、
    // 走査に間に合わなかった登録は、親が起動を取りやめる。
    g_encoderGroupsClosed.store(true);
    for (auto& slot : g_encoderGroups) {
        const pid_t group = slot.load();
        if (group > 0) kill(-group, sig);
    }
}

RGYPipeProcessLinux::RGYPipeProcessLinux() :
    RGYPipeProcess(),
    m_exited(false),
    m_exitStatus(0),
    m_groupRegistered(false) {
}

RGYPipeProcessLinux::~RGYPipeProcessLinux() {
    close();
}

int RGYPipeProcessLinux::startPipes() {
    if (m_pipe.stdOut.mode & PIPE_MODE_ENABLE) {
        if (-1 == (pipe((int *)&m_pipe.stdOut.h_read)))
            return 1;
        if (m_pipe.stdOut.mode & PIPE_MODE_ENABLE_FP) {
            m_pipe.stdOut.fp = fdopen(m_pipe.stdOut.h_read, "r");
        }
        auto bufsize = m_pipe.stdOut.bufferSize ? m_pipe.stdOut.bufferSize : RGY_PIPE_STDOUT_BUFSIZE_DEFAULT;
        m_stdOutBuffer.resize(bufsize);
    }
    if (m_pipe.stdErr.mode & PIPE_MODE_ENABLE) {
        if (-1 == (pipe((int *)&m_pipe.stdErr.h_read)))
            return 1;
        if (m_pipe.stdErr.mode & PIPE_MODE_ENABLE_FP) {
            m_pipe.stdErr.fp = fdopen(m_pipe.stdErr.h_read, "r");
        }
        auto bufsize = m_pipe.stdErr.bufferSize ? m_pipe.stdErr.bufferSize : RGY_PIPE_STDERR_BUFSIZE_DEFAULT;
        m_stdErrBuffer.resize(bufsize);
    }
    if (m_pipe.stdIn.mode & PIPE_MODE_ENABLE) {
        if (-1 == (pipe((int *)&m_pipe.stdIn.h_read)))
            return 1;
        if (m_pipe.stdIn.mode & PIPE_MODE_ENABLE_FP) {
            m_pipe.stdIn.fp = fdopen(m_pipe.stdIn.h_write, "w");
        }
    }
    return 0;
}


int RGYPipeProcessLinux::run(const tstring& cmd_line, const TCHAR *exedir, uint32_t priority, bool hidden, bool minimized) {
    std::vector<tstring> argsList = SplitCommandLine(cmd_line);
    return run(argsList, exedir, priority, hidden, minimized);
}

int RGYPipeProcessLinux::run(const std::vector<tstring>& args, const TCHAR *exedir, uint32_t priority, bool hidden, bool minimized) {
    if (startPipes()) {
        return 1;
    }
    m_exited = false;
    // fork後の子プロセスでは、他スレッドがロックを保持している可能性のあるメモリ確保等を行わない
    std::vector<const TCHAR *> pargs(args.size() + 1, nullptr);
    for (size_t i = 0; i < args.size(); i++) {
        pargs[i] = args[i].c_str();
    }

    if (m_pipe.stdIn.mode) {
        signal(SIGPIPE, SIG_IGN); // 子プロセスが先に終了した場合は、書き込みエラーとして扱う
    }

    // 子は自身のプロセスグループを作った後、親が終了時の回収対象に登録し終えるまでexecしない。
    // 親が先に終了した場合は確認用ソケットがEOFになり、エンコーダを起動せずに終了する。
    // SIGPIPEを避けるため、パイプではなくソケットをMSG_NOSIGNALで使う。
    std::lock_guard<std::mutex> launchLock(g_launchMutex);
    if (g_encoderGroupsClosed.load()) {
        return 1;
    }
    int launch[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, launch) != 0) {
        return 1;
    }
    m_phandle = fork();
    if (m_phandle < 0) {
        m_phandle = 0;
        ::close(launch[0]);
        ::close(launch[1]);
        close();
        return 1;
    }

    if (m_phandle == 0) {
        //子プロセス
        if (setpgid(0, 0) != 0) _exit(127);
        ::close(launch[1]);
        char confirmed = 0;
        ssize_t received = 0;
        while ((received = read(launch[0], &confirmed, 1)) < 0 && errno == EINTR) {}
        ::close(launch[0]);
        if (received != 1) _exit(127);
        signal(SIGPIPE, SIG_DFL); // 無視する設定はexec後も引き継がれるので、元に戻す
        if (m_pipe.stdIn.mode) {
            ::close(m_pipe.stdIn.h_write);
            dup2(m_pipe.stdIn.h_read, STDIN_FILENO);
            if (m_pipe.stdIn.h_read != STDIN_FILENO) ::close(m_pipe.stdIn.h_read);
        }
        if (m_pipe.stdOut.mode) {
            ::close(m_pipe.stdOut.h_read);
            dup2(m_pipe.stdOut.h_write, STDOUT_FILENO);
        }
        if (m_pipe.stdErr.mode) {
            ::close(m_pipe.stdErr.h_read);
            const bool muxed = (m_pipe.stdErr.mode & (PIPE_MODE_ENABLE | PIPE_MODE_MUXED)) == (PIPE_MODE_ENABLE | PIPE_MODE_MUXED);
            dup2((muxed && m_pipe.stdOut.mode) ? m_pipe.stdOut.h_write : m_pipe.stdErr.h_write, STDERR_FILENO);
            if (m_pipe.stdErr.h_write != STDERR_FILENO) ::close(m_pipe.stdErr.h_write);
        }
        if (m_pipe.stdOut.mode && m_pipe.stdOut.h_write != STDOUT_FILENO && m_pipe.stdOut.h_write != STDERR_FILENO) {
            ::close(m_pipe.stdOut.h_write);
        }
        execvp(pargs[0], (char *const *)pargs.data());
        _exit(127); // 親プロセスから複製されたstdioバッファを出力しない
    }
    //親プロセス
    ::close(launch[0]);
    m_groupRegistered = registerEncoderGroup(m_phandle);
    // 子はexec前に確認を待つので、ここでプロセスグループが確実に作られる。
    setpgid(m_phandle, m_phandle);
    // 登録が終了時の走査に間に合わなかった場合は、フラグが立っているので起動を取りやめる。
    bool launched = m_groupRegistered && !g_encoderGroupsClosed.load();
    if (launched) {
        const char confirmed = 1;
        ssize_t sent = 0;
        while ((sent = send(launch[1], &confirmed, 1, MSG_NOSIGNAL)) < 0 && errno == EINTR) {}
        launched = sent == 1;
    }
    ::close(launch[1]);
    if (!launched) {
        // 確認を受け取れなかった子は、execせずに終了する。
        int status = 0;
        while (waitpid(m_phandle, &status, 0) < 0 && errno == EINTR) {}
        m_exited = true;
        m_exitStatus = status;
        if (m_groupRegistered) {
            unregisterEncoderGroup(m_phandle);
            m_groupRegistered = false;
        }
        return 1;
    }
    if (m_pipe.stdIn.mode) {
        ::close(m_pipe.stdIn.h_read);
        m_pipe.stdIn.h_read = 0;
    }
    if (m_pipe.stdOut.mode) {
        ::close(m_pipe.stdOut.h_write);
        m_pipe.stdOut.h_write = 0;
    }
    if (m_pipe.stdErr.mode) {
        ::close(m_pipe.stdErr.h_write);
        m_pipe.stdErr.h_write = 0;
    }
    return 0;
}

void RGYPipeProcessLinux::close() {
    if (m_groupRegistered) {
        unregisterEncoderGroup(m_phandle);
        m_groupRegistered = false;
    }
    if (m_pipe.stdIn.fp) {
        fclose(m_pipe.stdIn.fp);
        m_pipe.stdIn.fp = nullptr;
        m_pipe.stdIn.h_write = 0;
    }
    if (m_pipe.stdIn.h_write) {
        ::close(m_pipe.stdIn.h_write);
        m_pipe.stdIn.h_write = 0;
    }
    if (m_pipe.stdIn.h_read) {
        ::close(m_pipe.stdIn.h_read);
        m_pipe.stdIn.h_read = 0;
    }
    if (m_pipe.stdOut.fp) {
        fclose(m_pipe.stdOut.fp);
        m_pipe.stdOut.fp = nullptr;
        m_pipe.stdOut.h_read = 0;
    }
    if (m_pipe.stdOut.h_read) {
        ::close(m_pipe.stdOut.h_read);
        m_pipe.stdOut.h_read = 0;
    }
    if (m_pipe.stdOut.h_write) {
        ::close(m_pipe.stdOut.h_write);
        m_pipe.stdOut.h_write = 0;
    }
    if (m_pipe.stdErr.fp) {
        fclose(m_pipe.stdErr.fp);
        m_pipe.stdErr.fp = nullptr;
        m_pipe.stdErr.h_read = 0;
    }
    if (m_pipe.stdErr.h_read) {
        ::close(m_pipe.stdErr.h_read);
        m_pipe.stdErr.h_read = 0;
    }
    if (m_pipe.stdErr.h_write) {
        ::close(m_pipe.stdErr.h_write);
        m_pipe.stdErr.h_write = 0;
    }
}

int RGYPipeProcessLinux::stdInClose() {
    int ret = 0;
    if (m_pipe.stdIn.h_write) {
        ret = ::close(m_pipe.stdIn.h_write);
        m_pipe.stdIn.h_write = 0;
        m_pipe.stdIn.fp = nullptr;
    }
    return ret;
}

size_t RGYPipeProcessLinux::stdInFpWrite(const void *data, const size_t dataSize) {
    return fwrite(data, 1, dataSize, m_pipe.stdIn.fp);
}

int RGYPipeProcessLinux::stdInFpFlush() {
    return fflush(m_pipe.stdIn.fp);
}

int RGYPipeProcessLinux::stdInFpClose() {
    int ret = 0;
    if (m_pipe.stdIn.fp) {
        ret = fclose(m_pipe.stdIn.fp);
        m_pipe.stdIn.fp = nullptr;
        m_pipe.stdIn.h_write = 0;
    }
    return ret;
}

int RGYPipeProcessLinux::stdInWrite(const void *data, const size_t dataSize) {
    ssize_t bytes_written = 0;
    while (bytes_written < (ssize_t)dataSize) {
        ssize_t result = write(m_pipe.stdIn.h_write, (const char *)data + bytes_written, dataSize - bytes_written);
        if (result <= 0) {
            if (result < 0 && errno == EINTR) {
                // シグナルによって中断された場合はリトライ
                continue;
            }
            return -1;
        }
        bytes_written += result;
    }
    return (int)bytes_written;
}

int RGYPipeProcessLinux::stdInWrite(const std::vector<uint8_t>& buffer) {
    return stdInWrite(buffer.data(), buffer.size());
}

int RGYPipeProcessLinux::stdOutRead(std::vector<uint8_t>& buffer) {
    auto read_from_pipe = [&]() {
        ssize_t pipe_read = 0;
        while ((pipe_read = read(m_pipe.stdOut.h_read, m_stdOutBuffer.data(), m_stdOutBuffer.size())) < 0 && errno == EINTR) {}
        if (pipe_read <= 0) return -1;
        buffer.insert(buffer.end(), m_stdOutBuffer.data(), m_stdOutBuffer.data() + pipe_read);
        return (int)pipe_read;
    };

    int ret = 0;
    for (;;) {
        ret = read_from_pipe();
        if (ret != 0) {
            break;
        }
    }
    return ret < 0 ? -1 : (int)buffer.size();
}
int RGYPipeProcessLinux::stdErrRead(std::vector<uint8_t>& buffer) {
    auto read_from_pipe = [&]() {
        ssize_t pipe_read = 0;
        while ((pipe_read = read(m_pipe.stdErr.h_read, m_stdErrBuffer.data(), m_stdErrBuffer.size())) < 0 && errno == EINTR) {}
        if (pipe_read <= 0) return -1;
        buffer.insert(buffer.end(), m_stdErrBuffer.data(), m_stdErrBuffer.data() + pipe_read);
        return (int)pipe_read;
    };

    int ret = 0;
    for (;;) {
        ret = read_from_pipe();
        if (ret != 0) {
            break;
        }
    }
    return ret < 0 ? -1 : (int)buffer.size();
}

size_t RGYPipeProcessLinux::stdOutFpRead(void *data, const size_t dataSize) {
    return fread(data, 1, dataSize, m_pipe.stdOut.fp);
}

int RGYPipeProcessLinux::stdOutFpClose() {
    int ret = 0;
    if (m_pipe.stdOut.fp) {
        ret = fclose(m_pipe.stdOut.fp);
        m_pipe.stdOut.fp = nullptr;
        m_pipe.stdOut.h_read = 0;
    }
    return ret;
}

size_t RGYPipeProcessLinux::stdErrFpRead(void *data, const size_t dataSize) {
    return fread(data, 1, dataSize, m_pipe.stdErr.fp);
}

int RGYPipeProcessLinux::stdErrFpClose() {
    int ret = 0;
    if (m_pipe.stdErr.fp) {
        ret = fclose(m_pipe.stdErr.fp);
        m_pipe.stdErr.fp = nullptr;
        m_pipe.stdErr.h_read = 0;
    }
    return ret;
}

tstring RGYPipeProcessLinux::getOutput() {
    // 片方だけを読み続けると、もう片方のパイプが一杯になった子プロセスが止まるので、並行して読み込む
    const bool readStdErr = (m_pipe.stdErr.mode & (PIPE_MODE_ENABLE | PIPE_MODE_MUXED)) == (PIPE_MODE_ENABLE | PIPE_MODE_MUXED);
    struct pollfd fds[2] = {
        { m_pipe.stdOut.h_read, POLLIN, 0 },
        { readStdErr ? m_pipe.stdErr.h_read : -1, POLLIN, 0 } // 負の値は無視される
    };
    std::string output[2];
    while (fds[0].fd >= 0 || fds[1].fd >= 0) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0 || fds[i].revents == 0) {
                continue;
            }
            char buffer[4096];
            const auto bytes_read = read(fds[i].fd, buffer, sizeof(buffer));
            if (bytes_read > 0) {
                output[i].append(buffer, bytes_read);
            } else if (bytes_read == 0 || errno != EINTR) {
                fds[i].fd = -1;
            }
        }
    }
    return char_to_tstring(output[0] + output[1]);
}

bool RGYPipeProcessLinux::processAlive() {
    if (m_exited || m_phandle <= 0) {
        return false;
    }
    int status = 0;
    const auto ret = waitpid(m_phandle, &status, WNOHANG);
    if (ret == m_phandle) { // 終了コードは一度しか取得できないので保存しておく
        m_exited = true;
        m_exitStatus = status;
    }
    return ret == 0;
}

int RGYPipeProcessLinux::waitAndGetExitCode() {
    if (m_phandle <= 0) {
        return 1;
    }
    if (!m_exited) {
        int status = 0;
        pid_t ret = 0;
        while ((ret = waitpid(m_phandle, &status, 0)) == -1 && errno == EINTR) {}
        if (ret == -1) {
            return 1; // waitpid() failed
        }
        m_exited = true;
        m_exitStatus = status;
    }
    // シグナルによる異常終了を正常終了として扱わない
    return WIFEXITED(m_exitStatus) ? WEXITSTATUS(m_exitStatus) : 128 + WTERMSIG(m_exitStatus);
}

int RGYPipeProcessLinux::wait(uint32_t timeout) {
    if (m_exited) {
        return m_exitStatus;
    }
    if (m_phandle <= 0) {
        return 0;
    }
    int status = 0;
    pid_t ret = 0;
    if (timeout == INFINITE) {
        while ((ret = waitpid(m_phandle, &status, 0)) == -1 && errno == EINTR) {}
    } else if (timeout == 0) {
        ret = waitpid(m_phandle, &status, WNOHANG);
    } else {
        struct timespec ts = { 0, 1000000 };
        while (timeout > 0 && (ret = waitpid(m_phandle, &status, WNOHANG)) == 0) {
            nanosleep(&ts, nullptr);
            timeout--;
        }
    }
    if (ret == m_phandle) {
        m_exited = true;
        m_exitStatus = status;
    }
    return status;
}

int RGYPipeProcessLinux::pid() const {
    return (int)m_phandle;
}

void RGYPipeProcessLinux::terminate() {
    if (m_phandle > 0) {
        // 子孫が標準入出力のパイプを引き継いでいても、まとめて終了する。
        if (kill(-m_phandle, SIGKILL) != 0 && !m_exited) kill(m_phandle, SIGKILL);
    }
}

#endif //#if !(defined(_WIN32) || defined(_WIN64))
