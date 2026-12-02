#include "BuiltinEncoder.h"
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/opt.h>
}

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
    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVIOContext* inputIO = nullptr;
    AVIOContext* outputIO = nullptr;
    AVCodecContext* decoder = nullptr;
    AVCodecContext* encoder = nullptr;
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
    int64_t lastPTS = AV_NOPTS_VALUE;
    bool headerWritten = false;
    ~Pipeline() {
        av_packet_free(&packet); av_packet_free(&encoded);
        av_frame_free(&frame); av_frame_free(&filtered);
        avfilter_graph_free(&graph);
        avcodec_free_context(&decoder); avcodec_free_context(&encoder);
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
    static int writePacket(void* p, const uint8_t* data, int size) noexcept {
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
    void prepareOutput() {
        width = frame->width; height = frame->height;
        AVRational fps = av_guess_frame_rate(input, video, nullptr);
        if (fps.num <= 0 || fps.den <= 0) fps = {30000, 1001};
        const auto* codec = avcodec_find_encoder_by_name("libopenh264");
        if (!codec) throw std::runtime_error("static FFmpeg has no libopenh264 encoder");
        encoder = avcodec_alloc_context3(codec);
        if (!encoder) throw std::bad_alloc();
        encoder->width = width; encoder->height = height;
        encoder->pix_fmt = AV_PIX_FMT_YUV420P;
        encoder->sample_aspect_ratio = frame->sample_aspect_ratio.num ? frame->sample_aspect_ratio : AVRational{1, 1};
        encoder->time_base = {1, 90000};
        encoder->framerate = fps;
        encoder->bit_rate = static_cast<int64_t>(settings.bitrateKbps) * 1000;
        encoder->gop_size = settings.gop;
        encoder->max_b_frames = 0;
        encoder->profile = AV_PROFILE_H264_MAIN;
        encoder->thread_count = threadCount();
        encoder->color_primaries = frame->color_primaries;
        encoder->color_trc = frame->color_trc;
        encoder->colorspace = frame->colorspace;
        encoder->color_range = frame->color_range;
        verify(av_opt_set(encoder->priv_data, "rc_mode", "bitrate", 0), "set bitrate control");
        verify(av_opt_set_int(encoder->priv_data, "allow_skip_frames", 0, 0), "disable frame skipping");
        verify(avcodec_open2(encoder, codec, nullptr), "open built-in H.264 encoder");
        graph = avfilter_graph_alloc();
        if (!graph) throw std::bad_alloc();
        graph->nb_threads = threadCount();
        std::string params = "video_size=" + std::to_string(width) + "x" + std::to_string(height) +
            ":pix_fmt=" + std::to_string(frame->format) + ":time_base=" + std::to_string(video->time_base.num) + "/" + std::to_string(video->time_base.den) +
            ":pixel_aspect=" + std::to_string(encoder->sample_aspect_ratio.num) + "/" + std::to_string(encoder->sample_aspect_ratio.den);
        verify(avfilter_graph_create_filter(&source, avfilter_get_by_name("buffer"), "input", params.c_str(), nullptr, graph), "create filter source");
        auto* sourceParams = av_buffersrc_parameters_alloc();
        if (!sourceParams) throw std::bad_alloc();
        sourceParams->color_space = frame->colorspace;
        sourceParams->color_range = frame->color_range;
        int parameterResult = av_buffersrc_parameters_set(source, sourceParams);
        av_free(sourceParams);
        verify(parameterResult, "set filter color properties");
        verify(avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "output", nullptr, nullptr, graph), "create filter sink");
        AVFilterContext* deinterlace = nullptr;
        AVFilterContext* format = nullptr;
        verify(avfilter_graph_create_filter(&deinterlace, avfilter_get_by_name("yadif"), "deinterlace", "mode=send_frame:parity=auto:deint=interlaced", nullptr, graph), "create deinterlacer");
        verify(avfilter_graph_create_filter(&format, avfilter_get_by_name("format"), "format", "pix_fmts=yuv420p", nullptr, graph), "create format filter");
        verify(avfilter_link(source, 0, deinterlace, 0), "link deinterlacer");
        verify(avfilter_link(deinterlace, 0, format, 0), "link format");
        verify(avfilter_link(format, 0, sink, 0), "link sink");
        verify(avfilter_graph_config(graph, nullptr), "configure filters");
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
        verify(avformat_write_header(output, nullptr), "write TS header");
        headerWritten = true;
    }
    void receiveEncoded() {
        for (;;) {
            int result = avcodec_receive_packet(encoder, encoded);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            verify(result, "receive encoded packet");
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
            verify(avcodec_send_frame(encoder, filtered), "send encoder frame");
            av_frame_unref(filtered);
            receiveEncoded();
        }
    }
    void receiveDecoded() {
        for (;;) {
            if (aborted()) throw std::runtime_error("built-in encoder cancelled");
            int result = avcodec_receive_frame(decoder, frame);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            verify(result, "receive decoded frame");
            if (!encoder) prepareOutput();
            if (frame->width != width || frame->height != height) throw std::runtime_error("video resolution changed during recording");
            frame->pts = frame->best_effort_timestamp;
            if (frame->pts == AV_NOPTS_VALUE) throw std::runtime_error("input video has no presentation timestamp");
            if (lastPTS != AV_NOPTS_VALUE && frame->pts <= lastPTS) throw std::runtime_error("input video timestamps are discontinuous");
            lastPTS = frame->pts;
            verify(av_buffersrc_add_frame_flags(source, frame, AV_BUFFERSRC_FLAG_KEEP_REF), "feed deinterlacer");
            av_frame_unref(frame);
            receiveFiltered();
        }
    }
    void run() {
        init();
        int result;
        while ((result = av_read_frame(input, packet)) >= 0) {
            if (packet->stream_index == videoIndex) {
                verify(avcodec_send_packet(decoder, packet), "send decoder packet");
                receiveDecoded();
            }
            av_packet_unref(packet);
        }
        if (result != AVERROR_EOF) verify(result, "read input video");
        verify(avcodec_send_packet(decoder, nullptr), "flush decoder");
        receiveDecoded();
        if (!headerWritten) throw std::runtime_error("input ended without a complete video frame");
        verify(av_buffersrc_add_frame_flags(source, nullptr, 0), "flush deinterlacer");
        receiveFiltered();
        verify(avcodec_send_frame(encoder, nullptr), "flush encoder");
        receiveEncoded();
        verify(av_write_trailer(output), "finish replacement TS");
        avio_flush(outputIO);
        verify(outputIO->error, "flush replacement pipe");
    }
};
} // namespace

void runBuiltinEncoder(const BuiltinEncoderSettings& settings,
    const std::function<int(uint8_t*, int)>& read,
    const std::function<int(const uint8_t*, int)>& write,
    const std::function<bool()>& aborted) {
    Pipeline pipeline{settings, read, write, aborted};
    pipeline.run();
}
