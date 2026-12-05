#pragma once
#include "Common.h"
#include "rgy_bitstream.h"
#include "tsreplace.h"
extern int ParseOneOption(const TCHAR*, const TCHAR**, int&, const int, TSRReplaceParams&);
namespace tsr {
class Writer {
public:
    // Public calls are serialized per control. Workers never acquire this mutex.
    std::mutex apiMutex;
    ~Writer() { stop(); }
    bool start(const NativeChar* name, bool overwrite) {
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
        abortEvent = std::make_unique<Event>();
        savePath.clear();
        fs::path requested(name);
        if (!requested.parent_path().empty()) fs::create_directories(requested.parent_path());
        for (int i = 0; i < 1000; ++i) {
            fs::path path = requested;
            if (i) path = requested.parent_path() / (requested.stem().native() + TSR_T("-(") + fs::path(std::to_string(i)).native() + TSR_T(")") + requested.extension().native());
            bool taken = false;
            output.reset(createRecording(path, overwrite, taken).release());
            if (output) { savePath = path.native(); break; }
            if (!taken) return false;
        }
        if (!output) return false;
        log.reset(createFile(sidecar(savePath, TSR_T(".tsreplace.log"))).release());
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
        if (launched && coreDone->wait(0)) {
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
        const ULONGLONG stopStarted = tickMs();
        size_t pendingInput = 0, pendingEncoder = 0;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stopping = true;
            pendingInput = queued;
            pendingEncoder = encoderQueued;
        }
        queueChanged.notify_all();
        const ULONGLONG deadline = tickMs() + config->timeout;
        note("StopTiming begin: pending_input_bytes=" + std::to_string(pendingInput) +
            " pending_encoder_bytes=" + std::to_string(pendingEncoder) +
            " accepted_bytes=" + std::to_string(accepted.load()) +
            " sent_bytes=" + std::to_string(sent.load()) +
            " output_bytes=" + std::to_string(produced.load()) + "\r\n");
        ULONGLONG phaseStarted = tickMs();
        const ULONGLONG prepareMs = phaseStarted - stopStarted;
        auto finishPhase = [&phaseStarted]() {
            const ULONGLONG now = tickMs();
            const ULONGLONG elapsed = now - phaseStarted;
            phaseStarted = now;
            return elapsed;
        };
        if (failed) abortWorkers();
        // The sender closes stdin only after all accepted input has been delivered.
        if (!sender.wait(timeLeft(deadline))) { fail("Timeout draining input", 0); abortWorkers(); }
        if (sender.joinable()) sender.join();
        input.reset(); // Also needed if sender creation failed.
        const ULONGLONG inputMs = finishPhase();
        if (!encoderThread.wait(timeLeft(deadline))) { fail("Timeout draining built-in encoder", 0); abortWorkers(); }
        if (encoderThread.joinable()) encoderThread.join();
        const ULONGLONG encoderMs = finishPhase();
        if (coreThread.joinable()) { // Not running if starting it failed.
            if (!coreDone->wait(timeLeft(deadline))) {
                fail("Timeout waiting for tsreplace", 0);
                abortWorkers();
            }
            const DWORD exitCode = coreExit.load();
            if (exitCode != 0) fail("tsreplace returned nonzero exit code", exitCode);
            coreThread.join();
        }
        const ULONGLONG processMs = finishPhase();
        const bool outputDone = receiver.wait(timeLeft(deadline));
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
        if (!flushFile(output)) fail("Flush output failed", lastError());
        const ULONGLONG flushMs = finishPhase();
        note("Summary: accepted=" + std::to_string(accepted.load()) + " sent=" + std::to_string(sent.load()) + " output=" + std::to_string(produced.load()) + " status=" + status());
        if (failed || incomplete) {
            Handle marker = createFile(sidecar(savePath, TSR_T(".failed.txt")));
            const auto message = logText("Incomplete recording. See the .tsreplace.log file. Accepted asynchronous input cannot be replayed.\r\n");
            if (marker) writeAll(marker.value, reinterpret_cast<const BYTE*>(message.data()), message.size());
        } else {
            removeFile(sidecar(savePath, TSR_T(".failed.txt")));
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
            " total_ms=" + std::to_string(tickMs() - stopStarted) +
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
    const NativeString& path() const { return savePath; }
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
    Handle input, stream, output, log;
    ReplacementPipe replacement;
    std::unique_ptr<Event> coreDone, abortEvent;
    Worker sender, receiver, encoderThread, coreThread;
    std::atomic<DWORD> coreExit{1};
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
    NativeString savePath;
    void note(const std::string& message) {
        std::lock_guard<std::mutex> lock(logMutex);
        const auto text = logText(message);
        if (log && !writeAll(log.value, reinterpret_cast<const BYTE*>(text.data()), text.size())) failed = true;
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
        auto now = tickMs();
        return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
    }
    void abortWorkers() {
        encoderAbort = true;
        if (abortEvent) abortEvent->set();
        for (auto* worker : {&coreThread, &sender, &receiver, &encoderThread}) worker->cancelIo();
        queueChanged.notify_all();
    }
    void finishResources(bool closeLog = true) {
        input.reset(); stream.reset(); output.reset();
        if (closeLog) log.reset();
        replacement.close(); coreDone.reset(); abortEvent.reset(); probe.reset();
        std::lock_guard<std::mutex> lock(queueMutex);
        queue.clear(); queued = 0;
        encoderQueue.clear(); encoderBlock.reset(); encoderQueued = encoderOffset = 0;
    }
    bool parseOptions() {
        params.input = TSR_T("-"); params.output = TSR_T("-");
        params.removeTypeD = !config->dataBroadcast;
        const auto options = splitArguments(config->options);
        std::vector<const NativeChar*> args{TSR_T("core")};
        for (const auto& option : options) args.push_back(option.c_str());
        const int argc = static_cast<int>(args.size());
        args.push_back(TSR_T(""));
        for (int i = 1; i < argc; ++i) {
            NativeString option(args[i]);
            if (option == TSR_T("-s")) option = TSR_T("--service");
            if (option.rfind(TSR_T("--"), 0) != 0 || ParseOneOption(option.c_str() + 2, args.data(), i, argc, params)) return false;
        }
        return true;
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
#ifdef _WIN32
                const char* automatic = "NVENC, AMF or QSV if available, otherwise CPU";
#else
                const char* automatic = "NVENC, AMF or VAAPI if available, otherwise CPU";
#endif
                note(std::string("Encoder: built-in, ") + (config->builtin.backend == BuiltinBackend::Auto ? automatic :
                    config->builtin.backend == BuiltinBackend::Nvenc ? "NVENC" :
                    config->builtin.backend == BuiltinBackend::Amf ? "AMF" :
                    config->builtin.backend == BuiltinBackend::Qsv ? "QSV" :
                    config->builtin.backend == BuiltinBackend::Vaapi ? "VAAPI" : "CPU") + "\r\n");
                if (!replacement.create()) { fail("Create replacement pipe failed", lastError()); return false; }
            }
            if (!launch(passthrough)) { fail("Failed to start embedded tsreplace core/pipes", lastError()); return false; }
            launched = true;
            sender.start([this] { guarded([this] { sendLoop(); }); });
            receiver.start([this] { guarded([this] { receiveLoop(); }); });
            if (encoding) encoderThread.start([this] { encodeLoop(); });
            return true;
        } catch (...) {
            guarded([this] { fail("Failed to start recording workers", 0); });
            return false;
        }
    }
    bool launch(bool passthrough) {
        Handle coreIn, coreOut;
        if (!createPipe(coreIn, input) || !createPipe(stream, coreOut)) return false;
        coreDone = std::make_unique<Event>();
        if (passthrough) {
            // No replacement video and no encoder.
        } else if (config->useBuiltin) {
            params.replacefile = replacement.name();
            params.replacefileformat = TSR_T("mpegts");
            params.drainReplaceEOF = true;
        } else {
            params.encoderPath = config->encoder.native();
            for (const auto& argument : splitArguments(config->encoderOptions)) params.encoderArgs.emplace_back(argument);
        }
        // The core owns these FILE streams. No process-wide stdin/stdout mutation.
        params.inputStream = openStream(coreIn, false);
        if (!params.inputStream) return false;
        params.outputStream = openStream(coreOut, true);
        if (!params.outputStream) { fclose(params.inputStream); return false; }
        coreExit = 1;
        try {
            coreThread.start([this, params = params] {
                DWORD result = 1;
                try {
                    TSReplace core;
                    auto log = std::make_shared<RGYLog>(sidecar(savePath, TSR_T(".core.log")).c_str(), RGY_LOG_INFO);
                    auto err = core.init(log, params);
                    if (err == RGY_ERR_NONE) err = core.restruct();
                    auto closeErr = core.close();
                    if ((err == RGY_ERR_NONE || err == RGY_ERR_MORE_DATA) && closeErr == RGY_ERR_NONE) result = 0;
                } catch (...) {}
                coreExit = result;
                coreDone->set();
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
            if (!writePipe(input, block->data(), block->size(), *abortEvent)) { fail("Encoder input pipe failed", lastError()); break; }
            sent += block->size();
            { std::lock_guard<std::mutex> lock(queueMutex); queued -= block->size(); }
        }
        input.reset();
    }
    void receiveLoop() {
        BYTE buffer[188 * 1024];
        int count;
        while ((count = readPipe(stream, buffer, sizeof(buffer), *abortEvent)) > 0) {
            if (!writeAll(output.value, buffer, static_cast<size_t>(count))) { fail("Output write failed", lastError()); return; }
            produced += static_cast<unsigned>(count);
        }
        if (count < 0) fail("Output pipe read failed", lastError());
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
    int writeEncoder(const BYTE* data, int size) {
        return replacement.write(data, static_cast<size_t>(size), *abortEvent, *coreDone) ? size : -1;
    }
    void encodeLoop() noexcept {
        try {
            replacement.connect(*abortEvent, *coreDone);
            const bool complete = runBuiltinEncoder(config->builtin,
                [this](BYTE* data, int size) { return readEncoder(data, size); },
                [this](const BYTE* data, int size) { return writeEncoder(data, size); },
                [this] { return encoderAbort.load() || failed.load(); },
                [this](const std::string& message) { note(message + "\r\n"); });
            if (!complete) {
                incomplete = true;
                note("ERROR: A section of the video was dropped; the rest of the recording is kept\r\n");
            }
            if (!replacement.flush()) throw std::runtime_error("flush replacement pipe failed");
        } catch (const std::exception& error) { fail(error.what(), 0); }
        catch (...) { fail("Built-in encoder failed", 0); }
        replacement.endOfFile(); // EOF for tsreplace's replacement reader.
    }
};

}
