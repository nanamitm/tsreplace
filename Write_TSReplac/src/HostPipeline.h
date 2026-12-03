#pragma once
#include "Common.h"
#include "rgy_bitstream.h"
#include "tsreplace.h"
#include <io.h>
#include <fcntl.h>
extern int ParseOneOption(const TCHAR*, const TCHAR**, int&, const int, TSRReplaceParams&);
namespace tsr {
class Writer {
public:
    // Public calls are serialized per control. Workers never acquire this mutex.
    std::mutex apiMutex;
    ~Writer() { stop(); }
    bool start(const wchar_t* name, bool overwrite) {
        if (!name || !*name) return false;
        stop();
        config = std::make_unique<Config>();
        if (!config->useBuiltin && !fs::is_regular_file(config->encoder)) return false;
        failed = false;
        incomplete = false;
        stopping = false;
        accepted = sent = produced = 0;
        encoderAbort = false;
        launched = false;
        encoding = config->useBuiltin;
        abortEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!abortEvent) return false;
        savePath.clear();
        fs::path requested(name);
        if (!requested.parent_path().empty()) fs::create_directories(requested.parent_path());
        for (int i = 0; i < 1000; ++i) {
            fs::path path = requested;
            if (i) path = requested.parent_path() / (requested.stem().native() + L"-(" + std::to_wstring(i) + L")" + requested.extension().native());
            output.reset(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, overwrite ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (output) { savePath = path.native(); break; }
            if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
        if (!output) return false;
        log.reset(CreateFileW((savePath + L".tsreplace.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!log) { output.reset(); return false; }
        note("Starting embedded tsreplace core; input accounting uses original TS bytes.\r\n");
        params = TSRReplaceParams();
        if (!parseOptions()) {
            fail("Invalid tsreplace options", 0);
            finishResources();
            return false;
        }
        active = true;
        if (config->passthrough) {
            // The codec is only known once a PMT arrives, so add() starts the workers.
            probe = std::make_unique<Probe>(params.selectService);
            return true;
        }
        if (!begin(false)) {
            stop();
            return false;
        }
        return true;
    }
    bool add(const BYTE* data, DWORD size, DWORD* consumed) {
        if (!consumed) return false;
        *consumed = 0;
        if (!active || !data || !size || failed) return false;
        if (launched && WaitForSingleObject(coreDone.value, 0) != WAIT_TIMEOUT) {
            fail("Embedded tsreplace core exited before input EOF", 0);
            return false;
        }
        std::unique_lock<std::mutex> lock(queueMutex);
        if (stopping || failed) return false;
        if (size > config->capacity - queued || (encoding && size > config->capacity - encoderQueued)) {
            lock.unlock();
            fail("Input queue full; recording cannot keep up", 0);
            return false;
        }
        auto block = std::make_shared<std::vector<BYTE>>(data, data + size);
        queue.emplace_back(block);
        if (encoding) {
            try { encoderQueue.emplace_back(block); }
            catch (...) { queue.pop_back(); throw; }
            encoderQueued += size;
        }
        queued += size;
        accepted += size;
        *consumed = size;
        const size_t waiting = queued;
        lock.unlock();
        if (probe) {
            // The block is already accepted. A failure here is reported by the next call and by stop().
            if (probe->feed(*block)) begin(!probe->mpeg2(), probe->describe());
            else if (waiting >= config->capacity / 2) begin(true, "no PMT found in the first " + std::to_string(waiting) + " bytes");
        }
        queueChanged.notify_all();
        return true;
    }
    bool stop() {
        if (!active) return !failed;
        if (probe && !failed) begin(true, "no PMT found before the recording ended");
        const ULONGLONG stopStarted = GetTickCount64();
        size_t pendingInput = 0, pendingEncoder = 0;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stopping = true;
            pendingInput = queued;
            pendingEncoder = encoderQueued;
        }
        queueChanged.notify_all();
        const ULONGLONG deadline = GetTickCount64() + config->timeout;
        note("StopTiming begin: pending_input_bytes=" + std::to_string(pendingInput) +
            " pending_encoder_bytes=" + std::to_string(pendingEncoder) +
            " accepted_bytes=" + std::to_string(accepted.load()) +
            " sent_bytes=" + std::to_string(sent.load()) +
            " output_bytes=" + std::to_string(produced.load()) + "\r\n");
        ULONGLONG phaseStarted = GetTickCount64();
        const ULONGLONG prepareMs = phaseStarted - stopStarted;
        auto finishPhase = [&phaseStarted]() {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG elapsed = now - phaseStarted;
            phaseStarted = now;
            return elapsed;
        };
        if (failed) abortWorkers();
        // The sender closes stdin only after all accepted input has been delivered.
        if (!waitThread(sender, deadline)) { fail("Timeout draining input", 0); abortWorkers(); }
        if (sender.joinable()) sender.join();
        input.reset(); // Also needed if sender creation failed.
        const ULONGLONG inputMs = finishPhase();
        if (!waitThread(encoderThread, deadline)) { fail("Timeout draining built-in encoder", 0); abortWorkers(); }
        if (encoderThread.joinable()) encoderThread.join();
        const ULONGLONG encoderMs = finishPhase();
        if (coreThread.joinable()) { // Not running if starting it failed.
            if (WaitForSingleObject(coreDone.value, timeLeft(deadline)) != WAIT_OBJECT_0) {
                fail("Timeout waiting for tsreplace", 0);
                abortWorkers();
            }
            const DWORD exitCode = coreExit.load();
            if (exitCode != 0) fail("tsreplace returned nonzero exit code", exitCode);
            coreThread.join();
        }
        const ULONGLONG processMs = finishPhase();
        const bool outputDone = waitThread(receiver, deadline);
        const ULONGLONG outputMs = finishPhase();
        const bool logDone = true;
        const ULONGLONG logMs = finishPhase();
        if (!outputDone || !logDone) {
            fail("Timeout draining output/log pipes", 0);
            abortWorkers();
        }
        if (receiver.joinable()) receiver.join();
        const ULONGLONG joinMs = finishPhase();
        if (sent != accepted) fail("Accepted input was not completely sent", 0);
        if (produced == 0 || produced % 188 != 0) fail("Output is empty or not a whole number of TS packets", 0);
        const ULONGLONG validateMs = finishPhase();
        if (!FlushFileBuffers(output.value)) fail("Flush output failed", GetLastError());
        const ULONGLONG flushMs = finishPhase();
        note("Summary: accepted=" + std::to_string(accepted.load()) + " sent=" + std::to_string(sent.load()) + " output=" + std::to_string(produced.load()) + " status=" + status());
        if (failed || incomplete) {
            Handle marker(CreateFileW((savePath + L".failed.txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
            const std::string message = "Incomplete recording. See the .tsreplace.log file. Accepted asynchronous input cannot be replayed.\r\n";
            if (marker) writeAll(marker.value, reinterpret_cast<const BYTE*>(message.data()), message.size());
        } else {
            DeleteFileW((savePath + L".failed.txt").c_str());
        }
        const ULONGLONG finalizeMs = finishPhase();
        active = false;
        // Keep the log open long enough to include output close/handle cleanup.
        finishResources(false);
        const ULONGLONG cleanupMs = finishPhase();
        note("StopTiming end: prepare_ms=" + std::to_string(prepareMs) +
            " input_ms=" + std::to_string(inputMs) +
            " builtin_encoder_ms=" + std::to_string(encoderMs) +
            " tsreplace_ms=" + std::to_string(processMs) +
            " stdout_wait_ms=" + std::to_string(outputMs) +
            " stderr_wait_ms=" + std::to_string(logMs) +
            " join_ms=" + std::to_string(joinMs) +
            " validate_ms=" + std::to_string(validateMs) +
            " file_flush_ms=" + std::to_string(flushMs) +
            " finalize_ms=" + std::to_string(finalizeMs) +
            " cleanup_ms=" + std::to_string(cleanupMs) +
            " total_ms=" + std::to_string(GetTickCount64() - stopStarted) +
            " status=" + status());
        log.reset();
        return !failed && !incomplete;
    }
    bool seal() {
        std::lock_guard<std::mutex> lock(queueMutex);
        stopping = true;
        queueChanged.notify_all();
        return !failed;
    }
    bool healthy() const { return !failed; }
    bool writesStateFile() const { return config->writeStateFile; }
    DWORD stopTimeout() const { return config->timeout; }
    const std::wstring& path() const { return savePath; }
private:
    // Finds the video codec of the recorded service with the same parser as the core.
    class Probe {
    public:
        explicit Probe(int selectService) {
            splitter.init(nullptr);
            demuxer.init(nullptr, selectService);
        }
        bool feed(std::vector<BYTE> data) { // By value: the splitter takes a mutable buffer.
            auto [error, packets] = splitter.split(data.data(), data.size());
            for (const auto& packet : packets) {
                demuxer.parse(packet.get());
                if (demuxer.service()) return true;
            }
            return false;
        }
        bool mpeg2() const {
            const auto& video = demuxer.service()->vid.stream;
            return video.pid != 0 && video.type == RGYTSStreamType::H262_VIDEO;
        }
        std::string describe() const {
            const auto& video = demuxer.service()->vid.stream;
            if (!video.pid) return "no MPEG-2/H.264/HEVC video in the PMT";
            const char* codec = video.type == RGYTSStreamType::H262_VIDEO ? "MPEG-2" : video.type == RGYTSStreamType::H264_VIDEO ? "H.264" : "HEVC";
            return std::string(codec) + " video, PID " + std::to_string(video.pid);
        }
    private:
        RGYTSPacketSplitter splitter;
        RGYTSDemuxer demuxer;
    };
    std::unique_ptr<Config> config;
    TSRReplaceParams params;
    std::unique_ptr<Probe> probe; // Set until the codec is known; the workers are not running yet.
    bool launched = false;
    bool encoding = false; // Input is also queued for the built-in encoder. Changed under queueMutex.
    Handle coreDone, input, stream, output, log, replacement, abortEvent;
    std::thread sender, receiver, encoderThread, coreThread;
    std::atomic<DWORD> coreExit{STILL_ACTIVE};
    std::mutex queueMutex, logMutex;
    std::condition_variable queueChanged;
    using Block = std::shared_ptr<std::vector<BYTE>>;
    std::deque<Block> queue, encoderQueue;
    Block encoderBlock;
    size_t encoderQueued = 0, encoderOffset = 0;
    size_t queued = 0; // Includes the block currently being sent.
    bool active = false, stopping = false;
    std::atomic<bool> failed{false};
    std::atomic<bool> incomplete{false}; // Saved normally, but reported as a failed recording.
    std::atomic<bool> encoderAbort{false};
    std::atomic<unsigned long long> accepted{0}, sent{0}, produced{0};
    std::wstring savePath;
    std::wstring replacementName;
    void note(const std::string& message) {
        std::lock_guard<std::mutex> lock(logMutex);
        if (log && !writeAll(log.value, reinterpret_cast<const BYTE*>(message.data()), message.size())) failed = true;
    }
    void fail(const char* message, DWORD error) {
        failed = true;
        note(std::string("ERROR: ") + message + " (code=" + std::to_string(error) + ")\r\n");
        queueChanged.notify_all();
    }
    template<class F> void guarded(F operation) noexcept {
        try { operation(); } catch (...) { failed = true; queueChanged.notify_all(); }
    }
    const char* status() const { return failed ? "FAILED\r\n" : incomplete ? "INCOMPLETE\r\n" : "OK\r\n"; }
    static DWORD timeLeft(ULONGLONG deadline) {
        auto now = GetTickCount64();
        return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
    }
    static bool waitThread(std::thread& thread, ULONGLONG deadline) {
        return !thread.joinable() || WaitForSingleObject(thread.native_handle(), timeLeft(deadline)) == WAIT_OBJECT_0;
    }
    void abortWorkers() {
        encoderAbort = true;
        if (abortEvent) SetEvent(abortEvent.value);
        if (coreThread.joinable()) CancelSynchronousIo(coreThread.native_handle());
        if (sender.joinable()) CancelSynchronousIo(sender.native_handle());
        if (receiver.joinable()) CancelSynchronousIo(receiver.native_handle());
        if (encoderThread.joinable()) CancelSynchronousIo(encoderThread.native_handle());
        queueChanged.notify_all();
    }
    void finishResources(bool closeLog = true) {
        coreDone.reset(); input.reset(); stream.reset(); output.reset();
        if (closeLog) log.reset();
        replacement.reset(); abortEvent.reset(); probe.reset();
        std::lock_guard<std::mutex> lock(queueMutex);
        queue.clear(); queued = 0;
        encoderQueue.clear(); encoderBlock.reset(); encoderQueued = encoderOffset = 0;
    }
    bool parseOptions() {
        params.input = L"-"; params.output = L"-";
        params.removeTypeD = !config->dataBroadcast;
        int argc = 0;
        auto text = L"core " + config->options;
        auto argv = CommandLineToArgvW(text.c_str(), &argc);
        if (!argv) return false;
        std::vector<const wchar_t*> args(argv, argv + argc);
        args.push_back(L"");
        bool valid = true;
        for (int i = 1; i < argc; ++i) {
            std::wstring option(args[i]);
            if (option == L"-s") option = L"--service";
            if (option.rfind(L"--", 0) != 0 || ParseOneOption(option.c_str() + 2, args.data(), i, argc, params)) { valid = false; break; }
        }
        LocalFree(argv);
        return valid;
    }
    // Starts the workers once it is known whether the video is stored as it is.
    bool begin(bool passthrough, const std::string& reason = "") noexcept {
        try {
            if (!reason.empty()) note("Input: " + reason + "\r\n");
            probe.reset();
            if (params.removeTypeD) note("Data broadcasting: not stored\r\n");
            if (passthrough) {
                note("Video: passthrough, stored without re-encoding\r\n");
                if (!params.cutList.empty() || params.replaceDelay != 0 || params.endAtReplaceEOF)
                    note("WARNING: --cut-list, --replace-delay and --end-at-replace-eof are ignored without re-encoding\r\n");
                params.cutList.clear();
                params.replaceDelay = 0;
                params.endAtReplaceEOF = false;
                params.passthroughVideo = true;
                std::lock_guard<std::mutex> lock(queueMutex);
                encoding = false;
                encoderQueue.clear();
                encoderQueued = 0;
            } else if (encoding) {
                note(std::string("Encoder: built-in, ") + (config->builtin.backend == BuiltinBackend::Auto ? "NVENC or AMF if available, otherwise CPU" :
                    config->builtin.backend == BuiltinBackend::Nvenc ? "NVENC" :
                    config->builtin.backend == BuiltinBackend::Amf ? "AMF" : "CPU") + "\r\n");
                static std::atomic<unsigned long> pipeId{0};
                replacementName = L"\\\\.\\pipe\\Write_TSReplac_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++pipeId);
                replacement.reset(CreateNamedPipeW(replacementName.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                    PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 262144, 0, 0, nullptr));
                if (!replacement) { fail("Create replacement pipe failed", GetLastError()); return false; }
            }
            if (!launch(passthrough)) { fail("Failed to start embedded tsreplace core/pipes", GetLastError()); return false; }
            launched = true;
            sender = std::thread([this] { guarded([this] { sendLoop(); }); });
            receiver = std::thread([this] { guarded([this] { receiveLoop(); }); });
            if (encoding) encoderThread = std::thread([this] { encodeLoop(); });
            return true;
        } catch (...) {
            guarded([this] { fail("Failed to start recording workers", 0); });
            return false;
        }
    }
    bool launch(bool passthrough) {
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, nullptr, 65536)) return false;
        Handle coreIn(rd); input.reset(wr);
        if (!CreatePipe(&rd, &wr, nullptr, 65536)) return false;
        stream.reset(rd); Handle coreOut(wr);
        coreDone.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!coreDone) return false;
        if (passthrough) {
            // No replacement video and no encoder.
        } else if (config->useBuiltin) {
            params.replacefile = replacementName;
            params.replacefileformat = L"mpegts";
            params.drainReplaceEOF = true;
        } else {
            params.encoderPath = config->encoder.native();
            auto line = L"encoder " + config->encoderOptions;
            int argc = 0;
            auto encArgs = CommandLineToArgvW(line.c_str(), &argc);
            if (!encArgs) return false;
            for (int i = 1; i < argc; ++i) params.encoderArgs.emplace_back(encArgs[i]);
            LocalFree(encArgs);
        }
        // The core owns these FILE streams. No process-wide stdin/stdout mutation.
        int inFd = _open_osfhandle(reinterpret_cast<intptr_t>(coreIn.release()), _O_RDONLY | _O_BINARY);
        if (inFd < 0) return false;
        params.inputStream = _fdopen(inFd, "rb");
        if (!params.inputStream) { _close(inFd); return false; }
        int outFd = _open_osfhandle(reinterpret_cast<intptr_t>(coreOut.release()), _O_WRONLY | _O_BINARY);
        if (outFd < 0) { fclose(params.inputStream); return false; }
        params.outputStream = _fdopen(outFd, "wb");
        if (!params.outputStream) { _close(outFd); fclose(params.inputStream); return false; }
        coreExit = STILL_ACTIVE;
        try {
            coreThread = std::thread([this, params = params] {
                DWORD result = 1;
                try {
                    TSReplace core;
                    auto log = std::make_shared<RGYLog>((savePath + L".core.log").c_str(), RGY_LOG_INFO);
                    auto err = core.init(log, params);
                    if (err == RGY_ERR_NONE) err = core.restruct();
                    auto closeErr = core.close();
                    if ((err == RGY_ERR_NONE || err == RGY_ERR_MORE_DATA) && closeErr == RGY_ERR_NONE) result = 0;
                } catch (...) {}
                coreExit = result;
                SetEvent(coreDone.value);
            });
        } catch (...) { fclose(params.inputStream); fclose(params.outputStream); throw; }
        return true;
    }
    void sendLoop() {
        for (;;) {
            Block block;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueChanged.wait(lock, [this] { return failed || stopping || !queue.empty(); });
                if (failed || queue.empty()) break;
                block = std::move(queue.front()); queue.pop_front();
            }
            if (!writeAll(input.value, block->data(), block->size())) { fail("Encoder input pipe failed", GetLastError()); break; }
            sent += block->size();
            { std::lock_guard<std::mutex> lock(queueMutex); queued -= block->size(); }
        }
        input.reset();
    }
    void receiveLoop() {
        BYTE buffer[188 * 1024];
        DWORD count = 0;
        while (ReadFile(stream.value, buffer, sizeof(buffer), &count, nullptr) && count) {
            if (!writeAll(output.value, buffer, count)) { fail("Output write failed", GetLastError()); return; }
            produced += count;
        }
        DWORD error = GetLastError();
        if (error != ERROR_BROKEN_PIPE && error != ERROR_SUCCESS) fail("Output pipe read failed", error);
    }
    int readEncoder(BYTE* data, int size) {
        std::unique_lock<std::mutex> lock(queueMutex);
        queueChanged.wait(lock, [this] { return failed || encoderAbort || encoderBlock || stopping || !encoderQueue.empty(); });
        if (failed || encoderAbort) return -1;
        if (!encoderBlock && !encoderQueue.empty()) {
            encoderBlock = std::move(encoderQueue.front()); encoderQueue.pop_front(); encoderOffset = 0;
        }
        if (!encoderBlock) return 0;
        size_t count = std::min<size_t>(size, encoderBlock->size() - encoderOffset);
        std::copy_n(encoderBlock->data() + encoderOffset, count, data);
        encoderOffset += count; encoderQueued -= count;
        if (encoderOffset == encoderBlock->size()) encoderBlock.reset();
        return static_cast<int>(count);
    }
    bool completePipeIO(OVERLAPPED& ol) {
        HANDLE events[]{abortEvent.value, ol.hEvent, coreDone.value};
        if (WaitForMultipleObjects(3, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
            CancelIoEx(replacement.value, &ol);
            WaitForSingleObject(ol.hEvent, INFINITE);
            return false;
        }
        return true;
    }
    int writeEncoder(const BYTE* data, int size) {
        Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event) return -1;
        OVERLAPPED ol{}; ol.hEvent = event.value;
        DWORD written = 0;
        if (!WriteFile(replacement.value, data, static_cast<DWORD>(size), &written, &ol)) {
            if (GetLastError() != ERROR_IO_PENDING || !completePipeIO(ol) ||
                !GetOverlappedResult(replacement.value, &ol, &written, FALSE)) return -1;
        }
        return written == static_cast<DWORD>(size) ? size : -1;
    }
    void encodeLoop() noexcept {
        try {
            Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event) throw std::runtime_error("create encoder pipe event");
            OVERLAPPED ol{}; ol.hEvent = event.value;
            if (!ConnectNamedPipe(replacement.value, &ol)) {
                DWORD error = GetLastError();
                if (error != ERROR_PIPE_CONNECTED) {
                    if (error != ERROR_IO_PENDING || !completePipeIO(ol)) throw std::runtime_error("connect replacement pipe cancelled");
                    DWORD ignored = 0;
                    if (!GetOverlappedResult(replacement.value, &ol, &ignored, FALSE)) throw std::runtime_error("connect replacement pipe failed");
                }
            }
            const bool complete = runBuiltinEncoder(config->builtin,
                [this](BYTE* data, int size) { return readEncoder(data, size); },
                [this](const BYTE* data, int size) { return writeEncoder(data, size); },
                [this] { return encoderAbort.load() || failed.load(); },
                [this](const std::string& message) { note(message + "\r\n"); });
            if (!complete) {
                incomplete = true;
                note("ERROR: A section of the video was dropped; the rest of the recording is kept\r\n");
            }
            if (!FlushFileBuffers(replacement.value)) throw std::runtime_error("flush replacement pipe failed");
        } catch (const std::exception& error) { fail(error.what(), 0); }
        catch (...) { fail("Built-in encoder failed", 0); }
        replacement.reset(); // EOF for tsreplace's replacement reader.
    }
};

}
