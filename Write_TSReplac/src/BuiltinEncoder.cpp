#include "BuiltinEncoder.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef __linux__
#include <unistd.h>
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}
// Linux distributions provide various FFmpeg versions. The Windows build brings its own.
#ifndef AV_PROFILE_H264_MAIN
#define AV_PROFILE_H264_MAIN FF_PROFILE_H264_MAIN
#endif

namespace {
void verify(int result, const char* operation) {
    if (result >= 0) return;
    char error[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(result, error, sizeof(error));
    throw std::runtime_error(std::string(operation) + ": " + error);
}
struct Pipeline {
    const BuiltinEncoderSettings& settings;
    const std::function<int(uint8_t*, int)>& read;
    const std::function<int(const uint8_t*, int)>& write;
    const std::function<bool()>& aborted;
    const std::function<void(const std::string&)>& log;
    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVIOContext* inputIO = nullptr;
    AVIOContext* outputIO = nullptr;
    AVCodecContext* decoder = nullptr;
    AVCodecContext* encoder = nullptr;
    AVBSFContext* colorTags = nullptr; // Only used with AMF.
    AVBufferRef* surfaces = nullptr; // Only used with VAAPI: frames in the memory of the GPU.
    AVFilterGraph* graph = nullptr;
    AVFilterContext* source = nullptr;
    AVFilterContext* sink = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVPacket* encoded = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* filtered = av_frame_alloc();
    AVStream* video = nullptr;
    int videoIndex = -1;
    int width = 0, height = 0;
    int inputWidth = 0, inputHeight = 0, inputFormat = -1;
    AVRational inputAspect{1, 1};
    AVColorRange inputColorRange = AVCOL_RANGE_UNSPECIFIED;
    int64_t lastPTS = AV_NOPTS_VALUE, skippedPTS = AV_NOPTS_VALUE;
    uint64_t damagedCount = 0, skippedCount = 0;
    bool headerWritten = false;
    ~Pipeline() {
        av_packet_free(&packet); av_packet_free(&encoded);
        av_frame_free(&frame); av_frame_free(&filtered);
        avfilter_graph_free(&graph);
        avcodec_free_context(&decoder); avcodec_free_context(&encoder);
        av_buffer_unref(&surfaces);
        av_bsf_free(&colorTags);
        avformat_close_input(&input);
        if (output) { output->pb = nullptr; avformat_free_context(output); }
        if (inputIO) av_freep(&inputIO->buffer);
        avio_context_free(&inputIO);
        if (outputIO) av_freep(&outputIO->buffer);
        avio_context_free(&outputIO);
    }
    static int readPacket(void* p, uint8_t* data, int size) noexcept {
        try {
            auto& self = *static_cast<Pipeline*>(p);
            if (self.aborted()) return AVERROR_EXIT;
            int count = self.read(data, size);
            return count > 0 ? count : count == 0 ? AVERROR_EOF : AVERROR_EXIT;
        } catch (...) { return AVERROR_EXTERNAL; }
    }
#if LIBAVFORMAT_VERSION_MAJOR >= 61
    using WriteData = const uint8_t*;
#else
    using WriteData = uint8_t*;
#endif
    static int writePacket(void* p, WriteData data, int size) noexcept {
        try {
            auto& self = *static_cast<Pipeline*>(p);
            return self.aborted() ? AVERROR_EXIT : self.write(data, size);
        } catch (...) { return AVERROR_EXTERNAL; }
    }
    static int interrupted(void* p) noexcept {
        try { return static_cast<Pipeline*>(p)->aborted() ? 1 : 0; } catch (...) { return 1; }
    }
    void init() {
        if (!packet || !encoded || !frame || !filtered) throw std::bad_alloc();
        auto* buffer = static_cast<uint8_t*>(av_malloc(65536));
        if (!buffer) throw std::bad_alloc();
        inputIO = avio_alloc_context(buffer, 65536, 0, this, readPacket, nullptr, nullptr);
        if (!inputIO) { av_free(buffer); throw std::bad_alloc(); }
        input = avformat_alloc_context();
        if (!input) throw std::bad_alloc();
        input->pb = inputIO;
        input->flags |= AVFMT_FLAG_CUSTOM_IO;
        input->interrupt_callback = {interrupted, this};
        // Limit initial analysis latency while still allowing a full GOP to arrive.
        input->probesize = 2 * 1024 * 1024;
        input->max_analyze_duration = 2000000;
        verify(avformat_open_input(&input, nullptr, av_find_input_format("mpegts"), nullptr), "open input TS");
        verify(avformat_find_stream_info(input, nullptr), "analyze input TS");
        AVProgram* program = nullptr;
        int ordinal = 0;
        for (unsigned i = 0; i < input->nb_programs; ++i) {
            auto* candidate = input->programs[i];
            if (!candidate->program_num) continue;
            ++ordinal;
            if (!program) program = candidate;
            if ((settings.service > 0 && candidate->program_num == settings.service) ||
                (settings.service < 0 && ordinal == -settings.service)) { program = candidate; break; }
        }
        if (program) {
            for (unsigned i = 0; i < program->nb_stream_indexes; ++i) {
                auto index = program->stream_index[i];
                if (input->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { videoIndex = static_cast<int>(index); break; }
            }
        } else if (settings.service == 0) {
            videoIndex = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        }
        if (videoIndex < 0) throw std::runtime_error("selected service has no video stream");
        video = input->streams[videoIndex];
        const auto* codec = avcodec_find_decoder(video->codecpar->codec_id);
        if (!codec) throw std::runtime_error("input video decoder is unavailable");
        decoder = avcodec_alloc_context3(codec);
        if (!decoder) throw std::bad_alloc();
        verify(avcodec_parameters_to_context(decoder, video->codecpar), "set decoder parameters");
        decoder->pkt_timebase = video->time_base;
        decoder->thread_count = threadCount();
        verify(avcodec_open2(decoder, codec, nullptr), "open decoder");
    }
    int threadCount() const {
        return settings.threads ? settings.threads : static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
    }
    static AVRational pixelAspect(const AVFrame* f) {
        return f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 ? f->sample_aspect_ratio : AVRational{1, 1};
    }
    // The encoder keeps the size of the first frame. Later sizes are scaled and padded into it.
    std::string fitFilter() const {
        const auto sar = pixelAspect(frame);
        const auto target = encoder->sample_aspect_ratio;
        if (frame->width == width && frame->height == height && av_cmp_q(sar, target) == 0) return "null";
        const double inputRatio = static_cast<double>(frame->width) * sar.num / sar.den / frame->height;
        const double outputRatio = static_cast<double>(width) * target.num / target.den / height;
        int w = width, h = height;
        if (inputRatio < outputRatio * 0.99) w = std::clamp(static_cast<int>(width * inputRatio / outputRatio / 2 + 0.5) * 2, 2, width);
        else if (inputRatio > outputRatio * 1.01) h = std::clamp(static_cast<int>(height * outputRatio / inputRatio / 2 + 0.5) * 2, 2, height);
        return "scale=" + std::to_string(w) + ":" + std::to_string(h) +
            ",pad=" + std::to_string(width) + ":" + std::to_string(height) + ":(ow-iw)/2:(oh-ih)/2";
    }
    void prepareFilters() {
        avfilter_graph_free(&graph);
        source = sink = nullptr;
        inputWidth = frame->width; inputHeight = frame->height; inputFormat = frame->format; inputAspect = pixelAspect(frame);
        inputColorRange = frame->color_range;
        graph = avfilter_graph_alloc();
        if (!graph) throw std::bad_alloc();
        graph->nb_threads = threadCount();
        std::string params = "video_size=" + std::to_string(inputWidth) + "x" + std::to_string(inputHeight) +
            ":pix_fmt=" + std::to_string(frame->format) + ":time_base=" + std::to_string(video->time_base.num) + "/" + std::to_string(video->time_base.den) +
            ":pixel_aspect=" + std::to_string(inputAspect.num) + "/" + std::to_string(inputAspect.den);
        verify(avfilter_graph_create_filter(&source, avfilter_get_by_name("buffer"), "input", params.c_str(), nullptr, graph), "create filter source");
#if LIBAVFILTER_VERSION_MAJOR >= 10 // Earlier versions only take the colors from each frame.
        auto* sourceParams = av_buffersrc_parameters_alloc();
        if (!sourceParams) throw std::bad_alloc();
        sourceParams->color_space = AVCOL_SPC_UNSPECIFIED; // See receiveDecoded().
        sourceParams->color_range = frame->color_range;
        int parameterResult = av_buffersrc_parameters_set(source, sourceParams);
        av_free(sourceParams);
        verify(parameterResult, "set filter color properties");
#endif
        verify(avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "output", nullptr, nullptr, graph), "create filter sink");
        // Deinterlace before scaling so that fields are never mixed.
        const auto chain = "yadif=mode=send_frame:parity=auto:deint=interlaced," + fitFilter() + ",format=pix_fmts=" +
            av_get_pix_fmt_name(softwareFormat());
        AVFilterInOut* chainOutputs = avfilter_inout_alloc();
        AVFilterInOut* chainInputs = avfilter_inout_alloc();
        int parseResult = AVERROR(ENOMEM);
        if (chainOutputs && chainInputs) {
            chainOutputs->name = av_strdup("in"); chainOutputs->filter_ctx = source;
            chainInputs->name = av_strdup("out"); chainInputs->filter_ctx = sink;
            if (chainOutputs->name && chainInputs->name)
                parseResult = avfilter_graph_parse_ptr(graph, chain.c_str(), &chainInputs, &chainOutputs, nullptr);
        }
        avfilter_inout_free(&chainInputs);
        avfilter_inout_free(&chainOutputs);
        verify(parseResult, "create video filters");
        verify(avfilter_graph_config(graph, nullptr), "configure filters");
    }
    void finishFilters() {
        verify(av_buffersrc_add_frame_flags(source, nullptr, 0), "flush deinterlacer");
        receiveFiltered();
    }
    void prepareOutput() {
        width = frame->width; height = frame->height;
        AVRational fps = av_guess_frame_rate(input, video, nullptr);
        if (fps.num <= 0 || fps.den <= 0) fps = {30000, 1001};
        // The input waits in the queue while the encoder is chosen, so a fallback here loses no video.
        if (settings.backend == BuiltinBackend::Auto) {
            constexpr BuiltinBackend candidates[] = {BuiltinBackend::Nvenc, BuiltinBackend::Amf,
#ifdef _WIN32
                BuiltinBackend::Qsv,
#endif
#ifdef __linux__
                BuiltinBackend::Vaapi,
#endif
            };
            for (auto backend : candidates) {
                const int result = openEncoder(backend, fps);
                if (result >= 0) break;
                char text[AV_ERROR_MAX_STRING_SIZE]{};
                av_strerror(result, text, sizeof(text));
                log(std::string(backendName(backend)) + " is not available: " + text + " (details in .core.log)");
            }
            if (!encoder) log("WARNING: no GPU encoder is available, using the CPU instead");
        } else if (settings.backend != BuiltinBackend::Cpu) {
            const auto operation = std::string("open ") + backendName(settings.backend) + " (details in .core.log)";
            verify(openEncoder(settings.backend, fps), operation.c_str());
        }
        if (!encoder) verify(openEncoder(BuiltinBackend::Cpu, fps), "open CPU encoder");
        log(std::string("Encoder: ") + encoder->codec->name + ", " + std::to_string(width) + "x" + std::to_string(height) +
            ", " + std::to_string(settings.bitrateKbps) + " kbit/s");
        prepareFilters();
        verify(avformat_alloc_output_context2(&output, nullptr, "mpegts", nullptr), "allocate output TS");
        auto* buffer = static_cast<uint8_t*>(av_malloc(65536));
        if (!buffer) throw std::bad_alloc();
        outputIO = avio_alloc_context(buffer, 65536, 1, this, nullptr, writePacket, nullptr);
        if (!outputIO) { av_free(buffer); throw std::bad_alloc(); }
        output->pb = outputIO;
        output->flags |= AVFMT_FLAG_CUSTOM_IO;
        output->max_delay = 0;
        auto* stream = avformat_new_stream(output, nullptr);
        if (!stream) throw std::bad_alloc();
        stream->time_base = encoder->time_base;
        verify(avcodec_parameters_from_context(stream->codecpar, encoder), "copy encoder parameters");
        if (!strcmp(encoder->codec->name, "h264_amf")) prepareColorTags(stream->codecpar);
        verify(avformat_write_header(output, nullptr), "write TS header");
        headerWritten = true;
    }
    // AMF describes colors with its own profiles: it drops the primaries and the BT.601 matrix, and
    // writes BT.709 when the input says nothing. Put the values of the input back into the SPS.
    void prepareColorTags(AVCodecParameters* parameters) {
        const auto* filter = av_bsf_get_by_name("h264_metadata");
        if (!filter) throw std::runtime_error("h264_metadata filter is missing");
        verify(av_bsf_alloc(filter, &colorTags), "allocate color tag filter");
        verify(avcodec_parameters_copy(colorTags->par_in, parameters), "copy color tag parameters");
        colorTags->time_base_in = encoder->time_base;
        verify(av_opt_set_int(colorTags->priv_data, "colour_primaries", encoder->color_primaries, 0), "set color primaries");
        verify(av_opt_set_int(colorTags->priv_data, "transfer_characteristics", encoder->color_trc, 0), "set color transfer");
        verify(av_opt_set_int(colorTags->priv_data, "matrix_coefficients", encoder->colorspace, 0), "set color matrix");
        verify(av_bsf_init(colorTags), "open color tag filter");
        verify(avcodec_parameters_copy(parameters, colorTags->par_out), "copy color tag output parameters");
    }
    static const char* backendName(BuiltinBackend backend) {
        return backend == BuiltinBackend::Nvenc ? "NVENC" : backend == BuiltinBackend::Amf ? "AMF" :
            backend == BuiltinBackend::Qsv ? "QSV" : "VAAPI";
    }
    // Leaves encoder null on failure.
    int openEncoder(BuiltinBackend backend, AVRational fps) {
        return backend == BuiltinBackend::Vaapi ? openVaapi(fps) : openAndTry(backend, fps);
    }
    // A PC can have several GPUs, and a virtual one may offer no encoder at all.
    int openVaapi(AVRational fps) {
        std::vector<std::string> devices{settings.vaapiDevice};
#ifdef __linux__
        if (settings.vaapiDevice.empty()) {
            devices.clear();
            for (int i = 128; i < 136; ++i) {
                const auto device = "/dev/dri/renderD" + std::to_string(i);
                if (access(device.c_str(), F_OK) == 0) devices.push_back(device);
            }
            if (devices.empty()) log("VAAPI: there is no /dev/dri/renderD* device");
        }
#endif
        int result = AVERROR(ENODEV);
        for (const auto& device : devices) {
            result = openSurfaces(device);
            if (result >= 0) result = openAndTry(BuiltinBackend::Vaapi, fps);
            if (result >= 0) {
                log("VAAPI device: " + device);
                return result;
            }
            av_buffer_unref(&surfaces);
            char text[AV_ERROR_MAX_STRING_SIZE]{};
            av_strerror(result, text, sizeof(text));
            log("VAAPI device " + device + ": " + text +
                (result == AVERROR(EACCES) ? "; the user running EDCB needs access to it, usually through the group render" : ""));
        }
        return result;
    }
    int openSurfaces(const std::string& device) {
#ifdef __linux__
        // FFmpeg reports every failure to open the device as the same unspecific error.
        if (access(device.c_str(), R_OK | W_OK) != 0) return AVERROR(errno);
#endif
        AVBufferRef* gpu = nullptr;
        int result = av_hwdevice_ctx_create(&gpu, AV_HWDEVICE_TYPE_VAAPI, device.c_str(), nullptr, 0);
        if (result < 0) return result;
        surfaces = av_hwframe_ctx_alloc(gpu);
        av_buffer_unref(&gpu);
        if (!surfaces) throw std::bad_alloc();
        auto* context = reinterpret_cast<AVHWFramesContext*>(surfaces->data);
        context->format = AV_PIX_FMT_VAAPI;
        context->sw_format = AV_PIX_FMT_NV12;
        context->width = width; context->height = height;
        return av_hwframe_ctx_init(surfaces);
    }
    AVPixelFormat softwareFormat() const { return surfaces ? AV_PIX_FMT_NV12 : encoder->pix_fmt; }
    // Takes a frame in softwareFormat(), or null to flush.
    int sendFrame(const AVFrame* picture) {
        if (!surfaces || !picture) return avcodec_send_frame(encoder, picture);
        std::unique_ptr<AVFrame, void (*)(AVFrame*)> surface(av_frame_alloc(), [](AVFrame* f) { av_frame_free(&f); });
        if (!surface) throw std::bad_alloc();
        int result = av_hwframe_get_buffer(surfaces, surface.get(), 0);
        if (result >= 0) result = av_hwframe_transfer_data(surface.get(), picture, 0);
        if (result >= 0) result = av_frame_copy_props(surface.get(), picture);
        return result < 0 ? result : avcodec_send_frame(encoder, surface.get());
    }
    int openAndTry(BuiltinBackend backend, AVRational fps) {
        int result = openContext(backend, fps);
        if (result < 0 || backend == BuiltinBackend::Cpu) return result;
        // A GPU encoder can open and still reject every frame. Find out while a fallback is possible.
        result = tryEncoder();
        avcodec_free_context(&encoder); // It cannot be used again after the flush.
        return result < 0 ? result : openContext(backend, fps);
    }
    // Encodes a few gray frames and checks that all of them come back, starting with a key frame.
    int tryEncoder() {
        constexpr int frameCount = 4;
        std::unique_ptr<AVFrame, void (*)(AVFrame*)> gray(av_frame_alloc(), [](AVFrame* f) { av_frame_free(&f); });
        std::unique_ptr<AVPacket, void (*)(AVPacket*)> trial(av_packet_alloc(), [](AVPacket* p) { av_packet_free(&p); });
        if (!gray || !trial) throw std::bad_alloc();
        gray->width = width; gray->height = height; gray->format = softwareFormat();
        int result = av_frame_get_buffer(gray.get(), 0);
        if (result < 0) return result;
        for (int plane = 0; plane < 3 && gray->data[plane]; ++plane)
            memset(gray->data[plane], 128, static_cast<size_t>(gray->linesize[plane]) * (plane ? (height + 1) / 2 : height));
        int packets = 0;
        for (int i = 0; i <= frameCount; ++i) {
            gray->pts = av_rescale_q(i, av_inv_q(encoder->framerate), encoder->time_base);
            result = sendFrame(i < frameCount ? gray.get() : nullptr);
            if (result < 0) return result;
            while ((result = avcodec_receive_packet(encoder, trial.get())) >= 0) {
                const bool usable = trial->size > 0 && (packets > 0 || (trial->flags & AV_PKT_FLAG_KEY));
                av_packet_unref(trial.get());
                if (!usable) return AVERROR_EXTERNAL;
                ++packets;
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) return result;
        }
        return packets == frameCount ? 0 : AVERROR_EXTERNAL;
    }
    int openContext(BuiltinBackend backend, AVRational fps) {
        const auto* codec = avcodec_find_encoder_by_name(backend == BuiltinBackend::Nvenc ? "h264_nvenc" :
            backend == BuiltinBackend::Amf ? "h264_amf" : backend == BuiltinBackend::Qsv ? "h264_qsv" :
            backend == BuiltinBackend::Vaapi ? "h264_vaapi" : "libopenh264");
        // Debian and Ubuntu build FFmpeg with x264 instead.
        const bool x264 = !codec && backend == BuiltinBackend::Cpu && (codec = avcodec_find_encoder_by_name("libx264"));
        if (!codec) return AVERROR_ENCODER_NOT_FOUND;
        encoder = avcodec_alloc_context3(codec);
        if (!encoder) throw std::bad_alloc();
        encoder->width = width; encoder->height = height;
        encoder->pix_fmt = AV_PIX_FMT_YUV420P;
        encoder->sample_aspect_ratio = pixelAspect(frame);
        encoder->time_base = {1, 90000};
        encoder->framerate = fps;
        encoder->bit_rate = static_cast<int64_t>(settings.bitrateKbps) * 1000;
        encoder->gop_size = settings.gop;
        encoder->max_b_frames = 0;
        if (av_color_primaries_name(frame->color_primaries)) encoder->color_primaries = frame->color_primaries;
        if (av_color_transfer_name(frame->color_trc)) encoder->color_trc = frame->color_trc;
        if (av_color_space_name(frame->colorspace)) encoder->colorspace = frame->colorspace;
        encoder->color_range = frame->color_range;
        if (backend != BuiltinBackend::Cpu) {
            encoder->rc_max_rate = encoder->bit_rate * 2;
            encoder->rc_buffer_size = static_cast<int>(std::min<int64_t>(encoder->bit_rate * 2, INT_MAX));
        }
        auto setOpt = [&](const char* key, const char* val) {
            return av_opt_set(encoder->priv_data, key, val, 0);
        };
        auto setOptInt = [&](const char* key, int64_t val) {
            return av_opt_set_int(encoder->priv_data, key, val, 0);
        };
        int optResult = 0;
        if (backend == BuiltinBackend::Nvenc) {
            if ((optResult = setOpt("preset", "p5")) < 0 ||
                (optResult = setOpt("tune", "hq")) < 0 ||
                (optResult = setOpt("profile", "high")) < 0 ||
                (optResult = setOpt("rc", "vbr")) < 0 ||
                (optResult = setOptInt("spatial-aq", 1)) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        } else if (backend == BuiltinBackend::Amf) {
            // The driver picks its own value for everything that is not set, depending on the GPU generation.
            if ((optResult = setOpt("usage", "transcoding")) < 0 ||
                (optResult = setOpt("quality", "quality")) < 0 ||
                (optResult = setOpt("profile", "high")) < 0 ||
                (optResult = setOpt("rc", "vbr_peak")) < 0 ||
                (optResult = setOptInt("vbaq", 1)) < 0 ||
                (optResult = setOptInt("frame_skipping", 0)) < 0 ||
                (optResult = setOptInt("filler_data", 0)) < 0 ||
                // FFmpeg ignores AVCodecContext::max_b_frames for AMF.
                (optResult = setOptInt("bf", 0)) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        } else if (backend == BuiltinBackend::Qsv) {
            // Frames in system memory: FFmpeg opens its own session on the Intel GPU and uploads them.
            // A bit rate with a higher maximum selects VBR.
            encoder->pix_fmt = AV_PIX_FMT_NV12;
            if ((optResult = setOpt("preset", "medium")) < 0 ||
                (optResult = setOpt("profile", "high")) < 0 ||
                // Key frames at fixed distances, as the other encoders make them.
                (optResult = setOptInt("adaptive_i", 0)) < 0 ||
                (optResult = setOptInt("adaptive_b", 0)) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        } else if (backend == BuiltinBackend::Vaapi) {
            encoder->pix_fmt = AV_PIX_FMT_VAAPI;
            encoder->hw_frames_ctx = av_buffer_ref(surfaces);
            if (!encoder->hw_frames_ctx) {
                avcodec_free_context(&encoder);
                throw std::bad_alloc();
            }
            if ((optResult = setOpt("profile", "high")) < 0 ||
                // Without this, FFmpeg may choose a constant quality that ignores the bit rate.
                (optResult = setOpt("rc_mode", "VBR")) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        } else if (x264) {
            encoder->thread_count = threadCount();
            encoder->rc_max_rate = encoder->bit_rate * 2;
            encoder->rc_buffer_size = static_cast<int>(std::min<int64_t>(encoder->bit_rate * 2, INT_MAX));
            if ((optResult = setOpt("preset", "veryfast")) < 0 ||
                (optResult = setOpt("profile", "high")) < 0 ||
                // Key frames at fixed distances, as the other encoders make them.
                (optResult = setOptInt("sc_threshold", 0)) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        } else {
            encoder->profile = AV_PROFILE_H264_MAIN;
            encoder->thread_count = threadCount();
            // OpenH264 only runs in parallel across slices, on at most four threads. A single slice
            // uses one core, which is too slow to encode 1440x1080 broadcasts in real time.
            encoder->slices = std::min({threadCount(), 4, std::max(1, height / 16)});
            if ((optResult = setOpt("rc_mode", "bitrate")) < 0 ||
                (optResult = setOptInt("allow_skip_frames", 0)) < 0) {
                avcodec_free_context(&encoder);
                return optResult;
            }
        }
        const int result = avcodec_open2(encoder, codec, nullptr);
        if (result < 0) avcodec_free_context(&encoder);
        return result;
    }
    void receiveEncoded() {
        for (;;) {
            int result = avcodec_receive_packet(encoder, encoded);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            verify(result, "receive encoded packet");
            if (colorTags) {
                // This filter returns exactly one packet for each one sent, so it never needs a flush.
                verify(av_bsf_send_packet(colorTags, encoded), "send packet to color tag filter");
                verify(av_bsf_receive_packet(colorTags, encoded), "receive packet from color tag filter");
            }
            av_packet_rescale_ts(encoded, encoder->time_base, output->streams[0]->time_base);
            encoded->stream_index = 0;
            verify(av_interleaved_write_frame(output, encoded), "mux video");
            avio_flush(outputIO);
            verify(outputIO->error, "write replacement pipe");
        }
    }
    void receiveFiltered() {
        for (;;) {
            int result = av_buffersink_get_frame(sink, filtered);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            verify(result, "receive filtered frame");
            filtered->pts = av_rescale_q(filtered->pts, av_buffersink_get_time_base(sink), encoder->time_base);
            filtered->pict_type = AV_PICTURE_TYPE_NONE;
            verify(sendFrame(filtered), "send encoder frame");
            av_frame_unref(filtered);
            receiveEncoded();
        }
    }
    // Reception errors are normal in broadcasts. Keep the log bounded and the recording alive.
    void damaged(const char* operation, int error) {
        if (++damagedCount > 20) return;
        char text[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(error, text, sizeof(text));
        log(std::string("WARNING: ") + operation + ": " + text + (damagedCount == 20 ? " (further messages suppressed)" : ""));
    }
    // Encoder and muxer need increasing timestamps, and the tsreplace core withholds video
    // until the source clock passes its previous maximum. Drop frames that go back in time.
    bool acceptTimestamp() {
        const auto previousSkipped = skippedPTS;
        skippedPTS = AV_NOPTS_VALUE;
        if (frame->pts == AV_NOPTS_VALUE) return skip("missing");
        if (lastPTS == AV_NOPTS_VALUE) return true;
        const auto second = std::max<int64_t>(1, av_rescale_q(1, {1, 1}, video->time_base));
        if (frame->pts <= lastPTS) return skip("not increasing");
        // A single damaged timestamp must not hide everything up to that time.
        // Accept a large forward jump only once the following frame confirms it.
        if (frame->pts - lastPTS > second &&
            (previousSkipped == AV_NOPTS_VALUE || frame->pts <= previousSkipped || frame->pts - previousSkipped > 10 * second)) {
            skippedPTS = frame->pts;
            return skip("jumping forward");
        }
        return true;
    }
    bool skip(const char* reason) {
        if (++skippedCount <= 20)
            log(std::string("WARNING: video frame dropped, timestamp ") + reason + ": pts=" +
                (frame->pts == AV_NOPTS_VALUE ? std::string("none") : std::to_string(frame->pts)) +
                " last=" + std::to_string(lastPTS) + (skippedCount == 20 ? " (further messages suppressed)" : ""));
        return false;
    }
    void receiveDecoded() {
        for (;;) {
            if (aborted()) throw std::runtime_error("built-in encoder cancelled");
            int result = avcodec_receive_frame(decoder, frame);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            if (result == AVERROR_INVALIDDATA) { damaged("receive decoded frame", result); continue; }
            verify(result, "receive decoded frame");
            frame->pts = frame->best_effort_timestamp;
            if (!acceptTimestamp()) { av_frame_unref(frame); continue; }
            lastPTS = frame->pts;
            if (!encoder) prepareOutput();
            else if (frame->width != inputWidth || frame->height != inputHeight || frame->format != inputFormat ||
                av_cmp_q(pixelAspect(frame), inputAspect) != 0 || frame->color_range != inputColorRange) {
                log("Input video changed: " + std::to_string(inputWidth) + "x" + std::to_string(inputHeight) + " -> " +
                    std::to_string(frame->width) + "x" + std::to_string(frame->height) + "; output stays " +
                    std::to_string(width) + "x" + std::to_string(height));
                finishFilters();
                prepareFilters();
            }
            // The encoder has the colors of the first frame, and no filter converts them. Do not let the
            // filters refuse the undefined values that damaged headers can contain.
            frame->colorspace = AVCOL_SPC_UNSPECIFIED;
            verify(av_buffersrc_add_frame_flags(source, frame, AV_BUFFERSRC_FLAG_KEEP_REF), "feed deinterlacer");
            av_frame_unref(frame);
            receiveFiltered();
        }
    }
    bool run() {
        init();
        int result;
        while ((result = av_read_frame(input, packet)) >= 0 || result == AVERROR_INVALIDDATA) {
            if (result < 0) {
                if (aborted()) throw std::runtime_error("built-in encoder cancelled");
                damaged("read input video", result);
                continue;
            }
            if (packet->stream_index == videoIndex) {
                result = avcodec_send_packet(decoder, packet);
                if (result == AVERROR_INVALIDDATA) damaged("send decoder packet", result);
                else verify(result, "send decoder packet");
                receiveDecoded();
            }
            av_packet_unref(packet);
        }
        if (result != AVERROR_EOF) verify(result, "read input video");
        result = avcodec_send_packet(decoder, nullptr);
        if (result == AVERROR_INVALIDDATA) damaged("flush decoder", result);
        else verify(result, "flush decoder");
        receiveDecoded();
        if (!headerWritten) throw std::runtime_error("input ended without a complete video frame");
        finishFilters();
        verify(avcodec_send_frame(encoder, nullptr), "flush encoder");
        receiveEncoded();
        verify(av_write_trailer(output), "finish replacement TS");
        avio_flush(outputIO);
        verify(outputIO->error, "flush replacement pipe");
        if (damagedCount || skippedCount)
            log("Damaged input summary: errors=" + std::to_string(damagedCount) + " dropped_frames=" + std::to_string(skippedCount));
        // More than five seconds without usable timestamps is a lost section, not a glitch.
        return skippedCount <= 5 * av_q2d(encoder->framerate);
    }
};
} // namespace

bool runBuiltinEncoder(const BuiltinEncoderSettings& settings,
    const std::function<int(uint8_t*, int)>& read,
    const std::function<int(const uint8_t*, int)>& write,
    const std::function<bool()>& aborted,
    const std::function<void(const std::string&)>& log) {
    Pipeline pipeline{settings, read, write, aborted, log};
    return pipeline.run();
}
