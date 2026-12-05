// -----------------------------------------------------------------------------------------
// tsreplace by rigaya
// -----------------------------------------------------------------------------------------
// The MIT License
//
// Copyright (c) 2023 rigaya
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
// ------------------------------------------------------------------------------------------

#ifndef __TSREPLACE_H__
#define __TSREPLACE_H__

#include <memory>
#include <deque>
#include <thread>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include "rgy_tsdemux.h"
#include "rgy_tscut.h"
#include "rgy_avutil.h"
#include "rgy_pipe.h"
#include "rgy_queue.h"

enum class TSRReplaceStartPoint {
    KeyframPts,
    FirstFrame,
    FirstPacket,
};

static const CX_DESC list_startpoint[] = {
    { _T("keyframe"),    (int)TSRReplaceStartPoint::KeyframPts },
    { _T("firstframe"),  (int)TSRReplaceStartPoint::FirstFrame },
    { _T("firstpacket"), (int)TSRReplaceStartPoint::FirstPacket },
    { nullptr, 0 }
};


enum RGYPktFlags : uint32_t {
    RGY_FLAG_PICT_TYPE_I     = 0x0001000,
    RGY_FLAG_PICT_TYPE_P     = 0x0002000,
    RGY_FLAG_PICT_TYPE_B     = 0x0003000,
    RGY_FLAG_PICT_TYPES      = 0x0003000,

    RGY_FLAG_PICSTRUCT_FIELD = 0x0010000,
    RGY_FLAG_PICSTRUCT_TFF   = 0x0020000,
    RGY_FLAG_PICSTRUCT_BFF   = 0x0040000,
    RGY_FLAG_PICSTRUCT_RFF   = 0x0080000,
    RGY_FLAG_PICSTRUCTS      = RGY_FLAG_PICSTRUCT_TFF | RGY_FLAG_PICSTRUCT_BFF | RGY_FLAG_PICSTRUCT_RFF,
};

enum class RGYHEVCBsf {
    INTERNAL,
    LIBAVCODEC
};

struct AVDemuxFormat {
    std::unique_ptr<AVFormatContext, RGYAVDeleter<AVFormatContext>> formatCtx; // 開いた入力
    double                    analyzeSec;            //動画ファイルを先頭から分析する時間
    bool                      isPipe;                //入力がパイプ
    bool                      lowLatency;            //低遅延モード
    AVDictionary             *formatOptions;         //avformat_open_inputに渡すオプション

    AVIOContext              *inputIO;               // キュー入力専用。AVFormatContextは所有しない

    AVDemuxFormat();
    ~AVDemuxFormat();
    void close();
};

struct AVDemuxVideo {
    //動画は音声のみ抽出する場合でも同期のため参照することがあり、
    //pCodecCtxのチェックだけでは読み込むかどうか判定できないので、
    //実際に使用するかどうかはこのフラグをチェックする
    bool                      readVideo;
    const AVStream           *stream;                //動画のStream, 動画を読み込むかどうかの判定には使用しないこと (readVideoを使用)
    int                       index;                 //動画のストリームID
    int64_t                   streamFirstKeyPts;     //動画ファイルの最初のpts
    AVPacket                 *firstPkt;              //動画の最初のpacket
    uint32_t                  streamPtsInvalid;      //動画ファイルのptsが無効 (H.264/ES, 等)
    bool                      gotFirstKeyframe;      //動画の最初のキーフレームを取得済み
    int                       keyFrameOffset;
    std::unique_ptr<AVBSFContext, RGYAVDeleter<AVBSFContext>> bsfcCtx;
    uint8_t                  *extradata;             //動画のヘッダ情報
    int                       extradataSize;         //動画のヘッダサイズ

    const AVCodec            *codecDecode;                                        //動画のデコーダ (使用しない場合はnullptr)
    std::unique_ptr<AVCodecContext, RGYAVDeleter<AVCodecContext>> codecCtxDecode; //動画のデコーダ (使用しない場合はnullptr)


    std::unique_ptr<AVCodecParserContext, decltype(&av_parser_close)> parserCtx;            //動画ストリームのParser
    std::unique_ptr<AVCodecContext, RGYAVDeleter<AVCodecContext>> codecCtxParser;       //動画ストリームのParser用

    RGYHEVCBsf                hevcbsf;               //HEVCのbsfの選択
    bool                      bUseHEVCmp42AnnexB;
    int                       hevcNaluLengthSize;

    AVDemuxVideo();
    ~AVDemuxVideo();
    void close();
};

struct AVDemuxer {
    AVDemuxFormat format;
    AVDemuxVideo  video;

    AVDemuxer();
    ~AVDemuxer();
    void close();
};

class TSReplaceVideo {
public:
    TSReplaceVideo(std::shared_ptr<RGYLog> log);
    virtual ~TSReplaceVideo();
    std::vector<int> getAVReaderStreamIndex(AVMediaType type);
    RGY_ERR initAVReader(const tstring& videofile, RGYQueueBuffer *inputQueue, const tstring& inputFormat,
        const RGYService *service = nullptr);
    std::tuple<int, std::unique_ptr<AVPacket, RGYAVDeleter<AVPacket>>> getSample();
    RGYTSStreamType getVideoStreamType() const;

    const uint8_t *getExtraData(int& size) const;
    const AVCodecParameters *getVidCodecPar() const;
    AVCodecID getVidCodecID() const;
    AVRational getVidTimebase() const;
    int64_t getFirstKeyPts() const;
    RGY_ERR readPackets();
    RGY_ERR fillPackets();
    RGY_ERR fixPacketTimestamps(AVPacket *pkt);
    std::tuple<RGY_ERR, int64_t, int64_t> getFrontPktPtsDts();
    std::tuple<RGY_ERR, std::unique_ptr<AVPacket, RGYAVDeleter<AVPacket>>> getFrontPktAndPop();

    RGY_ERR initDecoder();
    RGY_ERR getFirstPts(int64_t& firstPTSVideoAudioStreams, int64_t& firstPTSFrame, int64_t& firstPTSKeyFrame);

    // custom io
    int readPacket(uint8_t *buf, int buf_size);
    int writePacket(uint8_t *buf, int buf_size);
    int64_t seek(int64_t offset, int whence);
protected:
    void SetExtraData(AVCodecParameters *codecParam, const uint8_t *data, uint32_t size);
    RGY_ERR GetHeader();
    RGY_ERR hevcMp42Annexb(AVPacket *pkt);
    RGY_ERR initVideoBsfs();
    RGY_ERR initVideoParser();

    void AddMessage(RGYLogLevel log_level, const tstring &str) {
        if (m_log == nullptr || log_level < m_log->getLogLevel(RGY_LOGT_APP)) {
            return;
        }
        auto lines = split(str, _T("\n"));
        for (const auto &line : lines) {
            if (line[0] != _T('\0')) {
                m_log->write_log(log_level, RGY_LOGT_APP, (_T("replace: ") + line + _T("\n")).c_str());
            }
        }
    }
    void AddMessage(RGYLogLevel log_level, const TCHAR *format, ...) {
        if (m_log == nullptr || log_level < m_log->getLogLevel(RGY_LOGT_APP)) {
            return;
        }

        va_list args;
        va_start(args, format);
        int len = _vsctprintf(format, args) + 1; // _vscprintf doesn't count terminating '\0'
        tstring buffer;
        buffer.resize(len, _T('\0'));
        _vstprintf_s(&buffer[0], len, format, args);
        va_end(args);
        AddMessage(log_level, buffer);
    }

    tstring m_filename;
    AVDemuxer m_Demux;
    std::shared_ptr<RGYLog> m_log;
    std::unique_ptr<RGYPoolAVPacket> m_poolPkt;
    std::vector<uint8_t> m_hevcMp42AnnexbBuffer;       //HEVCのmp4->AnnexB簡易変換用バッファ;
    std::deque<std::unique_ptr<AVPacket, RGYAVDeleter<AVPacket>>> m_packets;
    int64_t m_firstPTSFrame;              //最初のフレームのpts
    int64_t m_lastDTS; // 直前の映像パケットのDTS
    int64_t m_firstPTSVideoAudioStreams;  // 対象サービスの映像・音声の最初のPTS
    std::vector<int> m_timestampPids;     // 元TSの事前解析時だけ使用
    RGYQueueBuffer *m_inputQueue;
};

struct TSRReplaceParams {
    // Optional streams; ownership transfers to TSReplace::init, including on failure.
    FILE* inputStream = nullptr;
    FILE* outputStream = nullptr;
    tstring input;
    tstring replacefile;
    tstring replacefileformat;
    tstring output;
    tstring logfile;
    tstring cutList;
    TSRReplaceStartPoint startpoint;
    int64_t replaceDelay;
    bool endAtReplaceEOF;
    bool drainReplaceEOF;
    int eofCutDelayMs;
    tstring encoderPath;
    std::vector<tstring> encoderArgs;
    bool addAud;
    bool addHeaders;
    int startupPrerollMs;
    bool removeTypeD;
    bool removeTypeDExplicitlyDisabled;
    bool removeNonTargetService;
    int selectService;
    bool copyFileTs;
    bool passthroughVideo; // 映像を置換せず、入力の映像をそのまま出力する (置換映像・カット・置換遅延とは併用しない)

    TSRReplaceParams();
};

struct TSRPidCutState {
    bool keepPES = false;
    bool seenPUSI = false;
    // PESヘッダーが複数のTSパケットにまたがる場合、時刻が揃うまで保留する。
    std::vector<RGYTSPacket> pesHeaderPackets;
    std::vector<uint8_t> pesHeaderPrefix;
    bool tailTrimPESFound = false; // 末尾トリム位置以降のPTSをもつPESを確認したか。
    bool tailTrimReached = false;  // このPIDの出力を、末尾トリム位置まで終えたか。
    // 音声はフレーム単位でカットするため、PES全体が揃うまで出力を保留する。
    std::vector<std::vector<uint8_t>> heldPackets;
    std::vector<uint8_t> heldPESData;
    int64_t heldPTS = TIMESTAMP_INVALID_VALUE;
    int64_t heldSourceClock = TIMESTAMP_INVALID_VALUE;
    TSRADTSParser adtsParser;
    bool keepFrame = false; // 最後に始まったフレームを出力するか。
    bool lastPESWithoutPTS = false; // 直前のPESにPTSがなかったか。PTSのない文字スーパーは末尾トリム後に待たない。
};

class TSReplace {
protected:
    static const int TS_TIMEBASE = 90000;
    enum class EncoderType {
        Unknwon,
        HWEncC,
        ffmpeg,
    };
    enum class TSROutputState {
        Cutting,
        Output,
    };
public:
    TSReplace();
    virtual ~TSReplace();

    RGY_ERR init(std::shared_ptr<RGYLog> log, const TSRReplaceParams& prms);
    RGY_ERR restruct();
    RGY_ERR close();
protected:
    RGY_ERR initDemuxer(std::vector<uniqueRGYTSPacket>& tsPackets);
    EncoderType getEncoderType();
    RGY_ERR initEncoder();
    int64_t readInput(uint8_t *buffer, size_t size);
    RGY_ERR readTS(std::vector<uniqueRGYTSPacket>& packetBuffer);
    RGY_ERR truncateOutput();       // 出力先の既存のファイルの内容を破棄する
    RGY_ERR initOutputThread();     // ファイル出力用の非同期書き込みスレッドを初期化する
    RGY_ERR flushOutputBuffer();    // 蓄積した出力バッファを書き込みキューへ送る
    RGY_ERR writePacket(RGYTSPacket *pkt);
    bool isCutPES(uint16_t pid) const;
    bool isCutADTSAudio(uint16_t pid) const;
    bool keepADTSFrame(int64_t pts, int64_t sourceClock) const;
    RGY_ERR holdADTSPacket(const RGYTSPacket *pkt, int64_t pts, int64_t sourceClock);
    RGY_ERR finalizeHeldADTSPES(uint16_t pid, TSRPidCutState& state, bool dropIncompleteFrame);
    RGY_ERR writeCutPESPacket(RGYTSPacket *pkt);
    bool isAudioPID(uint16_t pid) const;
    void discardPESHeader(uint16_t pid, TSRPidCutState& state, const TCHAR *reason);
    void discardPendingPESHeaders();
    RGY_ERR writeCutPES(RGYTSPacket *pkt, const RGYTSDemuxResult& result, bool validPTS);
    RGY_ERR flushHeldADTSPES(bool dropIncompleteFrame = false);
    void updatePcrPID();
    RGY_ERR writeReplacedPCR(const uint64_t pcr);
    RGY_ERR writeReplacedPAT(const RGYTS_PAT *pat);
    RGY_ERR writePAT(RGYTSPacket *packet, const RGYTS_PAT *pat);
    RGY_ERR writePMTSection(const uint8_t *section, size_t length, int pid);
    RGY_ERR writeReplacedPMT(const RGYTS_PSI& psi, int pid);
    RGY_ERR writePMTs(RGYTSPacket *packet, const RGYTSDemuxResult& result, bool pcrPidChanged);
    RGY_ERR writeReplacedVideo();
    RGY_ERR writeReplacedVideo(AVPacket *pkt);
    int64_t getOrigPtsOffset();
    bool acceptVideoDTS(const int64_t dts);
    void pushPESPTS(std::vector<uint8_t>& buf, const int64_t pts, const uint8_t top4bit);
    int getFirstAudLength(const bool isHEVC, const uint8_t *ptr, const int size);
    uint8_t getvideoDecCtrlEncodeFormat(const int height);
    uint8_t getAudValue(const AVPacket *pkt) const;
    std::tuple<RGY_ERR, bool, bool> checkPacket(const AVPacket *pkt);
    int64_t getStartPointPTS() const;
    bool cutMode() const { return m_cut.enabled(); }
    // カットリストの先頭/末尾トリム。未指定時とcut mode以外では TIMESTAMP_INVALID_VALUE。
    int64_t headTrimPTS() const { return cutMode() ? m_cut.headTrimPTS() : TIMESTAMP_INVALID_VALUE; }
    int64_t tailTrimPTS() const { return cutMode() ? m_cut.tailTrimPTS() : TIMESTAMP_INVALID_VALUE; }
    // 出力開始点まで頭を落とすモードか (--replace-delay または カットリストの先頭トリム)
    bool trimHead() const { return m_replaceDelay > 0 || headTrimPTS() != TIMESTAMP_INVALID_VALUE; }
    int64_t srcRel(int64_t ts33) const;
    int64_t mapToOutput(int64_t ts33) const;
    bool isCutTimestamp(int64_t ts33) const;

    void AddMessage(RGYLogLevel log_level, const tstring &str) {
        if (m_log == nullptr || log_level < m_log->getLogLevel(RGY_LOGT_APP)) {
            return;
        }
        auto lines = split(str, _T("\n"));
        for (const auto &line : lines) {
            if (line[0] != _T('\0')) {
                m_log->write_log(log_level, RGY_LOGT_APP, (_T("replace: ") + line + _T("\n")).c_str());
            }
        }
    }
    void AddMessage(RGYLogLevel log_level, const TCHAR *format, ...) {
        if (m_log == nullptr || log_level < m_log->getLogLevel(RGY_LOGT_APP)) {
            return;
        }

        va_list args;
        va_start(args, format);
        int len = _vsctprintf(format, args) + 1; // _vscprintf doesn't count terminating '\0'
        tstring buffer;
        buffer.resize(len, _T('\0'));
        _vstprintf_s(&buffer[0], len, format, args);
        va_end(args);
        AddMessage(log_level, buffer);
    }

    std::shared_ptr<RGYLog> m_log;
    std::unique_ptr<RGYTSDemuxer> m_demuxer;
    std::chrono::system_clock::time_point m_tsReadUpdate; // 読み込みの進捗表示用
    int m_fileTSBufSize; // 読み込みtsのファイルバッファサイズ
    tstring m_fileTS;    // 入力tsファイル名
    tstring m_fileOut;   // 出力tsファイル名
    tstring m_replaceFileFormat; // 置き換え用ファイルのフォーマット
    tstring m_encoderPath; // エンコーダのパス
    std::vector<tstring> m_encoderArgs; // エンコーダの引数
    std::unique_ptr<RGYTSPacketSplitter> m_tsPktSplitter; // ts読み込み時ののpacket分割用
    std::unique_ptr<FILE, fp_deleter> m_fpTSIn;  // 入力tsファイル
    std::unique_ptr<FILE, fp_deleter> m_fpTSOut; // 出力tsファイル
    bool m_truncateOutput; // 出力先に既存のファイルの内容がまだ残っている
    std::vector<char> m_fpTSOutStdioBuf; // 出力ファイルのstdioバッファ (setvbuf用)
    std::atomic<bool> m_inputAbort; // 入力スレッドの終了要求
    std::atomic<bool> m_inputError; // 入力の読み込みエラーが発生した
    std::unique_ptr<std::thread> m_threadInputTS; // オリジナルts読み込みスレッド
    std::unique_ptr<std::thread> m_threadOutputTS; // ファイル出力用の書き込みスレッド
    std::unique_ptr<RGYQueueBuffer> m_queueOutput; // ファイル出力用の書き込みキュー
    std::vector<uint8_t> m_bufferOutput; // 出力TSをブロック単位にまとめるバッファ
    std::vector<uint8_t> m_startupOutput; // PSI/PCRが揃うまでの先頭出力(最大1MiB)
    bool m_startupPrerollPending;
    int m_startupPrerollMs;
    uint16_t m_startupPmtPID;
    int m_startupProgramNumber; // プリロールに使うPMTのprogram_number
    uint16_t m_startupPcrPID;
    size_t m_outputBlockSize; // ファイル出力をまとめる単位
    bool m_outputIsPipe; // 出力先が標準出力かどうか
    std::atomic<RGY_ERR> m_outputError; // 出力スレッドで発生したエラー
    std::unique_ptr<std::thread> m_threadSendEncoder; // tsからエンコーダへの送信スレッド
    std::unique_ptr<RGYQueueBuffer> m_queueInputReplace; // tsreplaceの読み込み用
    std::unique_ptr<RGYQueueBuffer> m_queueInputEncoder; // エンコーダの読み込み用
    std::unique_ptr<RGYQueueBuffer> m_queueInputPreAnalysis; // 事前解析読み込み用
    std::vector<uint8_t> m_bufferTS; // 読み込みtsのファイルバッファ
    std::atomic<bool> m_preAnalysisFin; // 事前解析の終了
    uint16_t m_vidPIDReplace;   // 出力tsの動画のPID上書き用
    uint16_t m_pcrPIDReplace;   // 出力tsのPCRのPID上書き用
    // [timestampメンバの時間軸の命名規則]
    // 途中区間カット時は「元TSの時間軸(source)」と「カット後の時間軸(出力)」の2つが存在し、
    // 変換は mapToOutput() による source → 出力 の一方向のみ (--cut-list なしなら両者は一致する)。
    // 出力時間軸で保持するメンバは名前を "Out" で終える。
    // "Out" が付かないtimestampメンバは全てsource時間軸 (紛らわしい箇所には "Src" を付す)。
    // 比較・演算は必ず同じ時間軸同士で行うこと。
    int64_t m_vidDTSOutMax;     // 動画フレームDTS最大値(出力制御用)
    int64_t m_vidDTSOut;        // 直前の動画フレームのDTS
    int64_t m_vidDTSSrcLast;    // 最後に採用した元動画のDTS
    int64_t m_vidDTSSrcPending; // 大きく飛んだため、次のフレームでの確認待ちのDTS
    int64_t m_vidFirstFramePTS; // 最初の動画フレームのPTS
    int64_t m_vidFirstKeyPTS;   // 最初の動画キーフレームのPTS
    TSRReplaceStartPoint m_startPoint; // 起点モード
    int64_t m_vidFirstTimestampOut;    // 起点のtimestamp
    int64_t m_vidFirstPacketPTS;       // 最初のパケットのPTS
    std::vector<uint8_t> m_lastPat; // 直前の出力PATデータ
    std::unordered_map<int, std::vector<uint8_t>> m_lastPmts; // program_number ごとの出力セクション
    std::unique_ptr<TSReplaceVideo> m_videoReplace; // 置き換え対象の動画の読み込み用
    uint8_t m_patCounter; // 出力PATのカウンタ
    int m_patVersionOut; // 直前に出力したPATのversion (未出力なら-1)
    struct PMTOutput {
        uint8_t counter = 0;
        bool repacketize = false;
    };
    std::unordered_map<int, PMTOutput> m_pmtOutputs; // PID ごとに continuity_counter を管理
    uint8_t m_vidCounter; // 出力映像のカウンタ
    int64_t m_ptswrapOffset; // PCR wrapの加算分
    bool m_addAud; // audの挿入
    bool m_addHeaders; // ヘッダの挿入
    bool m_removeTypeD; // データの削除
    bool m_removeNonTargetService; // 非対象serviceの削除
    bool m_passthroughVideo;       // 映像を置換せず、そのまま出力する
    int m_selectService; // 出力するserviceの番号
    bool m_copyFileTs; // ファイルのタイムスタンプをコピー
    TSRCutTimeline m_cut; // CM カット用のタイムライン
    TSRContinuityRewriter m_ccRewriter; // CM カット時の continuity_counter 再構成
    std::unordered_map<uint16_t, TSRPidCutState> m_pidCutState; // PID ごとの PES 出力状態
    bool m_outputStarted; // 出力開始点に達したか
    TSRSourceClock m_sourceClock; // トリムやカットの判定に使う現在の時刻
    std::vector<uint8_t> m_pesBeforeStart; // 出力開始点に達する前に確定したPES
    decltype(parse_nal_unit_h264_c) *m_parseNalH264; // H.264用のnal unit分解関数へのポインタ

    decltype(parse_nal_unit_hevc_c) *m_parseNalHevc; // HEVC用のnal unit分解関数へのポインタ

    std::unique_ptr<RGYPipeProcess> m_encoder; // エンコーダプロセス
    std::thread m_encThreadOut; // エンコーダからの標準出力を読み取り m_videoReplace に転送するスレッド
    std::thread m_encThreadErr; // エンコーダからの標準エラー出力を読み取るスレッド
    std::atomic<bool> m_encoderSendDone{true};
    std::atomic<bool> m_encoderOutDone{true};
    std::atomic<bool> m_encoderErrDone{true};
    std::atomic<uint64_t> m_encoderProgress{0}; // エンコーダへの入力・エンコーダからの出力の進捗。終了待ちで停止を判定する
    std::unique_ptr<RGYQueueBuffer> m_encQueueOut; // エンコーダ → m_videoReplace への転送用

    // 置換遅延関連
    int64_t m_replaceDelay;          // --replace-delay で指定された遅延量(90kHz単位)
    int64_t m_replaceFirstPTS;       // 置換映像の先頭フレームに対応する元TSの絶対PTS (カットリストの先頭トリムから設定)
    int64_t m_startTimestampSrc;     // 出力開始点 = m_vidFirstPacketPTS + m_replaceDelay

    // 置換映像EOF終了関連
    bool    m_endAtReplaceEOF;       // --end-at-replace-eof が有効か
    bool    m_drainReplaceEOF;       // --drain-replace: live replacement shares the input duration
    int     m_eofCutDelayMs;         // EOF からの余裕時間(ms)
    int64_t m_endTimestampOut;       // 出力終了点 (90kHz単位)
    int64_t m_lastReplaceVidPTSOut;  // 最後に出力した置換映像のPTS
};

#endif //__TSREPLACE_H__
