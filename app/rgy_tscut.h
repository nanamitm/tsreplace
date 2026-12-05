// -----------------------------------------------------------------------------------------
// QSVEnc/NVEnc by rigaya
// -----------------------------------------------------------------------------------------

#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "rgy_err.h"
#include "rgy_tchar.h"
#include "rgy_tsutil.h"
#include "rgy_tsstruct.h"

struct TSRCutRange {
    int64_t start;
    int64_t end;
};

// カットリスト中で先頭/末尾トリムを表す sentinel。
// 33bit PTS の値域外なので、通常の cut 範囲と取り違えることはない。
//   cut -1 <pts>  先頭トリム: <pts> から出力を開始する (置換映像の先頭フレームの元TS上のPTS)
//   cut <pts> -1  末尾トリム: <pts> で出力を終了する
static const int64_t TSR_CUT_TRIM_MARK = -1;

int64_t tsPacketReadPCRBase(const uint8_t *pkt188);
bool tsPacketWritePCRBase(uint8_t *pkt188, int64_t pcrBase);
int64_t tsPacketReadOPCRBase(const uint8_t *pkt188);
bool tsPacketWriteOPCRBase(uint8_t *pkt188, int64_t opcrBase);
bool tsPacketRewritePESTimestamps(uint8_t *pkt188, size_t size, int64_t pts, int64_t dts);
bool tsrRewritePESHeaderTimestamps(uint8_t *pesHeader, size_t size, int64_t pts, int64_t dts);
// 対象サービス内で PES 単位のカットを行う PID かを判定する。
bool tsrIsPESCutTargetPID(uint16_t packetPid, const RGYService& service);
// PESと同じPIDで送られてきたPCR/OPCRを、PCRだけのパケットとして取り出す。
// 取り出した後のpkt188には、PCR/OPCRは残らない。PCRがなければfalseを返す。
bool tsrExtractPCRPacket(uint8_t *pkt188, std::vector<uint8_t>& pcrPacket);
// PES に PTS がなければ、直近の source clock をカット判定に使う。
int64_t tsrPESCutReferenceTimestamp(int64_t pts, int64_t sourceClock);

// ADTSストリームを分割した、カットの判定単位。次の単位の開始位置までを一つのまとまりとして扱う。
struct TSRADTSUnit {
    size_t offset;   // payload内の開始位置
    bool frameStart; // ここからフレームが始まる。falseなら直前のPESから続くフレームの残り
    int64_t pts;     // フレームのPTS (不明ならTIMESTAMP_INVALID_VALUE)
};

// PESをまたぐADTSフレームの並びを追跡し、フレームごとの開始位置とPTSを求める。
// カットする区間も含めて、すべてのPESを順に渡すこと。
class TSRADTSParser {
public:
    // ptsはPESのPTSで、そのPES内で最初に始まるフレームに対応する。
    std::vector<TSRADTSUnit> parse(const uint8_t *payload, size_t size, int64_t pts);
    // 最後の単位のフレームが途中で終わっているか
    bool frameIncomplete() const { return m_frameRemaining > 0 || !m_headerPrefix.empty(); }
    void reset();

private:
    bool findSync(const uint8_t *payload, size_t size, size_t& pos);
    void startFrame(const uint8_t *header, bool continuous);

    bool m_synced = false;
    size_t m_frameRemaining = 0;         // 直前のフレームの、まだ受け取っていないサイズ
    std::vector<uint8_t> m_headerPrefix; // PESの終わりで分断されたヘッダ
    int64_t m_framePTS = TIMESTAMP_INVALID_VALUE;
    int64_t m_nextPTS = TIMESTAMP_INVALID_VALUE;
    std::vector<uint8_t> m_fixedHeader;  // フレーム間で変わらないヘッダの先頭28bit。同期の復帰に使う
    int m_syncFailures = 0;
};

// PES header と ES payload を 188 byte TS packet へ再パケット化する。
bool tsrPacketizePES(uint16_t pid, const std::vector<uint8_t>& pesHeader,
    const std::vector<uint8_t>& esPayload, std::vector<std::vector<uint8_t>>& packets);

class TSRCutTimeline {
public:
    TSRCutTimeline();

    RGY_ERR load(const tstring& filename); // 絶対PTSのcutをロードする
    RGY_ERR resolve(int64_t refPTS);       // 入力TSの基準PTSから相対化して内部テーブルを構築する
    const tstring& loadError() const;
    bool enabled() const;
    size_t rangeCount() const;
    const std::vector<TSRCutRange>& absoluteRanges() const;
    const std::vector<TSRCutRange>& ranges() const;
    int64_t totalRemoved() const;
    // 先頭/末尾トリム位置 (元TSの絶対PTS)。未指定なら TIMESTAMP_INVALID_VALUE。
    // 中間カットと違い timeline は詰めず、出力の開始点/終了点を決めるだけなので
    // ranges() には含めない。
    int64_t headTrimPTS() const;
    int64_t tailTrimPTS() const;

    bool isCut(int64_t t) const;
    int64_t removedBefore(int64_t t) const;

private:
    // 単一スレッドからの呼び出しを前提とした線形探索キャッシュ。複数スレッドから呼ぶ場合は要保護。
    size_t findRange(int64_t t) const;
    void clear();

    std::vector<TSRCutRange> m_ranges;
    std::vector<int64_t> m_removedBeforeRange;
    std::vector<TSRCutRange> m_absoluteRanges;
    std::vector<size_t> m_absoluteRangeLines;
    tstring m_loadError;
    bool m_loaded;
    bool m_resolved;
    int64_t m_totalRemoved;
    int64_t m_headTrimPTS;
    int64_t m_tailTrimPTS;
    mutable size_t m_cachedRange;
};

// 対象サービスのPCRとPTSから、現在の時刻を求める。
// 壊れた時刻が1つあるだけでトリムの位置に達したと判断しないよう、離れた時刻は次の値で確認してから採用する。
class TSRSourceClock {
public:
    // ptsを採用できる場合にtrueを返す
    bool update(uint16_t pid, int64_t pts, int64_t pcr);
    int64_t timestamp() const { return m_timestamp; }
    // 採用したPCR (PTSは含まない)
    int64_t pcr() const { return m_pcr; }

private:
    int64_t m_timestamp = TIMESTAMP_INVALID_VALUE;
    int64_t m_pcr = TIMESTAMP_INVALID_VALUE;
    int64_t m_pendingPCR = TIMESTAMP_INVALID_VALUE;
    std::unordered_map<uint16_t, int64_t> m_pendingPTS;
};

class TSRContinuityRewriter {
public:
    void process(uint8_t *pkt188);
    void reset();

private:
    std::unordered_map<uint16_t, uint8_t> m_cc;
};
