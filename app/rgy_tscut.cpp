// -----------------------------------------------------------------------------------------
// QSVEnc/NVEnc by rigaya
// -----------------------------------------------------------------------------------------

#include "rgy_tscut.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "rgy_bitstream_aac.h"
#include "rgy_tsstruct.h"
#include "rgy_tsutil.h"

namespace {

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool parseInt64(const std::string& value, int64_t& result) {
    const auto text = trim(value);
    if (text.empty()) {
        return false;
    }
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
}

tstring toTString(const std::string& value) {
    return tstring(value.begin(), value.end());
}

tstring lineError(size_t lineNumber, const tstring& reason) {
    std::basic_ostringstream<TCHAR> stream;
    stream << lineNumber << _T("行目: ") << reason;
    return stream.str();
}

tstring cutRangeError(size_t lineNumber, const TCHAR *reason, const TSRCutRange& range) {
    std::basic_ostringstream<TCHAR> stream;
    stream << reason << _T(" (") << range.start << _T(", ") << range.end << _T(")");
    return lineError(lineNumber, stream.str());
}

tstring resolvedCutRangeError(size_t lineNumber, const TCHAR *reason,
    const TSRCutRange& absolute, const TSRCutRange& relative) {
    std::basic_ostringstream<TCHAR> stream;
    stream << reason
        << _T(" (絶対 PTS: ") << absolute.start << _T(", ") << absolute.end
        << _T(" / 相対値: ") << relative.start << _T(", ") << relative.end << _T(")");
    return lineError(lineNumber, stream.str());
}

int64_t diffTimestamp33AMinusB(int64_t a, int64_t b) {
    constexpr int64_t WRAP = int64_t{ 1 } << 33;
    constexpr int64_t WRAP_THRESHOLD = (int64_t{ 1 } << 32) - 1;
    auto diff = a - b;
    if (diff > WRAP_THRESHOLD) {
        diff -= WRAP;
    } else if (diff < -WRAP_THRESHOLD) {
        diff += WRAP;
    }
    return diff;
}

} // namespace

namespace {

int tsPacketClockOffset(const uint8_t *pkt188, bool opcr) {
    if (pkt188 == nullptr) {
        return -1;
    }
    const auto adaptationFieldControl = (pkt188[3] >> 4) & 0x03;
    if ((adaptationFieldControl & 0x02) == 0) {
        return -1;
    }
    const auto adaptationFieldLength = pkt188[4];
    if (adaptationFieldLength < 1 || adaptationFieldLength > 183) {
        return -1;
    }
    const auto flags = pkt188[5];
    const auto targetFlag = opcr ? 0x08 : 0x10;
    if ((flags & targetFlag) == 0) {
        return -1;
    }
    const auto offset = 6 + ((opcr && (flags & 0x10)) ? 6 : 0);
    const auto requiredLength = offset + 1;
    return (adaptationFieldLength >= requiredLength) ? offset : -1;
}

int64_t tsPacketReadClockBase(const uint8_t *pkt188, bool opcr) {
    const auto offset = tsPacketClockOffset(pkt188, opcr);
    if (offset < 0) {
        return -1;
    }
    const auto *clock = pkt188 + offset;
    return ((int64_t)clock[0] << 25)
        | ((int64_t)clock[1] << 17)
        | ((int64_t)clock[2] << 9)
        | ((int64_t)clock[3] << 1)
        | ((clock[4] >> 7) & 0x01);
}

bool tsPacketWriteClockBase(uint8_t *pkt188, int64_t clockBase, bool opcr) {
    const auto offset = tsPacketClockOffset(pkt188, opcr);
    if (offset < 0) {
        return false;
    }
    const auto base = (uint64_t)clockBase & ((uint64_t{ 1 } << 33) - 1);
    auto *clock = pkt188 + offset;
    clock[0] = (uint8_t)(base >> 25);
    clock[1] = (uint8_t)(base >> 17);
    clock[2] = (uint8_t)(base >> 9);
    clock[3] = (uint8_t)(base >> 1);
    clock[4] = (uint8_t)((clock[4] & 0x7f) | ((base & 0x01) << 7));
    return true;
}

} // namespace

int64_t tsPacketReadPCRBase(const uint8_t *pkt188) {
    return tsPacketReadClockBase(pkt188, false);
}

bool tsPacketWritePCRBase(uint8_t *pkt188, int64_t pcrBase) {
    return tsPacketWriteClockBase(pkt188, pcrBase, false);
}

int64_t tsPacketReadOPCRBase(const uint8_t *pkt188) {
    return tsPacketReadClockBase(pkt188, true);
}

bool tsPacketWriteOPCRBase(uint8_t *pkt188, int64_t opcrBase) {
    return tsPacketWriteClockBase(pkt188, opcrBase, true);
}

namespace {

void tsPacketWritePESTimestamp(uint8_t *field, int64_t timestamp) {
    const auto ts = (uint64_t)timestamp & ((uint64_t{ 1 } << 33) - 1);
    field[0] = (uint8_t)((field[0] & 0xf0) | (((ts >> 30) & 0x07) << 1) | 0x01);
    field[1] = (uint8_t)(ts >> 22);
    field[2] = (uint8_t)((((ts >> 15) & 0x7f) << 1) | 0x01);
    field[3] = (uint8_t)(ts >> 7);
    field[4] = (uint8_t)(((ts & 0x7f) << 1) | 0x01);
}

} // namespace

bool tsPacketRewritePESTimestamps(uint8_t *pkt188, size_t size, int64_t pts, int64_t dts) {
    if (pkt188 == nullptr || size < TS_PACKET_HEADER_LEN) {
        return false;
    }
    const size_t tsSize = std::min<size_t>(size, 188);
    if ((pkt188[1] & 0x40) == 0) { // payload_unit_start_indicator == 0
        return false;
    }
    const uint8_t afc = (pkt188[3] >> 4) & 0x03;
    if ((afc & 0x01) == 0) { // no payload
        return false;
    }
    size_t payloadOffset = TS_PACKET_HEADER_LEN;
    if (afc & 0x02) {
        if (payloadOffset >= tsSize) {
            return false;
        }
        const size_t adaptLen = pkt188[payloadOffset];
        payloadOffset += 1 + adaptLen;
    }
    if (payloadOffset + 3 > tsSize) {
        return false;
    }
    uint8_t *pesHeader = pkt188 + payloadOffset;
    if (pesHeader[0] != 0x00 || pesHeader[1] != 0x00 || pesHeader[2] != 0x01) {
        return false;
    }
    return tsrRewritePESHeaderTimestamps(pesHeader, tsSize - payloadOffset, pts, dts);
}

bool tsrRewritePESHeaderTimestamps(uint8_t *pesHeader, size_t size, int64_t pts, int64_t dts) {
    if (!pesHeader || size < PES_HEADER_SIZE
        || pesHeader[0] != 0x00 || pesHeader[1] != 0x00 || pesHeader[2] != 0x01
        || !rgyPESStreamHasOptionalHeader(pesHeader[3])
        || (pesHeader[6] & 0xc0) != 0x80) {
        return false;
    }

    const auto ptsFlag = (pesHeader[7] & 0x80) != 0;
    const auto dtsFlag = (pesHeader[7] & 0x40) != 0;
    if (!ptsFlag && dtsFlag) {
        return false;
    }
    auto *field = pesHeader + PES_HEADER_SIZE;
    const size_t pesHeaderDataLen = pesHeader[8];
    const auto *const headerEnd = field + std::min<size_t>(pesHeaderDataLen, size - PES_HEADER_SIZE);
    uint8_t *ptsField = nullptr;
    uint8_t *dtsField = nullptr;
    if (ptsFlag) {
        if (headerEnd - field < 5) {
            return false;
        }
        ptsField = field;
        field += 5;
    }
    if (dtsFlag) {
        if (headerEnd - field < 5) {
            return false;
        }
        dtsField = field;
    }

    const auto rewritePTS = ptsField != nullptr && pts != TIMESTAMP_INVALID_VALUE;
    const auto rewriteDTS = dtsField != nullptr && dts != TIMESTAMP_INVALID_VALUE;
    if (!rewritePTS && !rewriteDTS) {
        return false;
    }
    if (rewritePTS) {
        tsPacketWritePESTimestamp(ptsField, pts);
    }
    if (rewriteDTS) {
        tsPacketWritePESTimestamp(dtsField, dts);
    }
    return true;
}

bool tsrIsPESCutTargetPID(uint16_t packetPid, const RGYService& service) {
    if (packetPid == 0 || packetPid >= 0x1fff) return false;
    return packetPid == service.cap.stream.pid || packetPid == service.pidSuperimpose
        || std::any_of(service.pidList.begin(), service.pidList.end(), [packetPid](const auto& stream) {
            return stream.pid == packetPid && stream.isAudio();
        });
}

bool tsrExtractPCRPacket(uint8_t *pkt188, std::vector<uint8_t>& pcrPacket) {
    if (tsPacketReadPCRBase(pkt188) < 0) {
        return false;
    }
    const auto clockSize = size_t{ 6 } + ((tsPacketReadOPCRBase(pkt188) >= 0) ? 6 : 0);
    pcrPacket.assign(188, 0xff);
    pcrPacket[0] = pkt188[0];
    pcrPacket[1] = pkt188[1] & 0x1f;
    pcrPacket[2] = pkt188[2];
    pcrPacket[3] = 0x20 | (pkt188[3] & 0x0f);
    pcrPacket[4] = 183;
    pcrPacket[5] = pkt188[5] & ((clockSize > 6) ? 0x98 : 0x90); // discontinuity_indicatorはPCRに対応する
    std::copy(pkt188 + 6, pkt188 + 6 + clockSize, pcrPacket.begin() + 6);

    pkt188[5] &= 0x60; // random_access_indicatorとes_priority以外は、スタッフィングに置き換える
    std::fill(pkt188 + 6, pkt188 + 5 + pkt188[4], (uint8_t)0xff);
    return true;
}

int64_t tsrPESCutReferenceTimestamp(int64_t pts, int64_t sourceClock) {
    // PTS を持たない PES は、その時点で直近に確定した source clock で判定する。
    return pts != TIMESTAMP_INVALID_VALUE ? pts : sourceClock;
}

namespace {

bool parseADTSHeader(const uint8_t *data, size_t size, size_t& frameLength, int64_t& duration) {
    static const int SAMPLE_RATES[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    if (data == nullptr || size < RGYAACHeader::HEADER_BYTE_SIZE
        || data[0] != 0xff || (data[1] & 0xf6) != 0xf0) {
        return false;
    }
    const auto sampleRateIndex = (data[2] >> 2) & 0x0f;
    if (sampleRateIndex >= 13) {
        return false;
    }
    frameLength = ((size_t)(data[3] & 0x03) << 11) | ((size_t)data[4] << 3) | (data[5] >> 5);
    // channel_configuration=0はPCEで構成を指定する有効なADTSなので、フレーム境界の解析では許可する。
    const auto headerSize = (data[1] & 0x01) ? size_t{ 7 } : size_t{ 9 };
    if (frameLength < headerSize) {
        return false;
    }
    duration = (int64_t)1024 * ((data[6] & 0x03) + 1) * 90000 / SAMPLE_RATES[sampleRateIndex];
    return true;
}

int64_t addTimestamp33(int64_t timestamp, int64_t offset) {
    return (timestamp == TIMESTAMP_INVALID_VALUE) ? timestamp : ((timestamp + offset) & ((int64_t{ 1 } << 33) - 1));
}

} // namespace

void TSRADTSParser::reset() {
    *this = TSRADTSParser();
}

void TSRADTSParser::startFrame(const uint8_t *header, bool continuous) {
    int64_t duration = 0;
    parseADTSHeader(header, RGYAACHeader::HEADER_BYTE_SIZE, m_frameRemaining, duration);
    m_nextPTS = addTimestamp33(m_framePTS, duration);
    if (continuous) { // 直前のフレームの直後にあるヘッダだけを、確かなものとして記憶する
        m_fixedHeader.assign(header, header + 4);
        m_fixedHeader[3] &= 0xf0;
    }
}

// posから先で、ADTSヘッダの位置を探す。音声データの中にも同期語と同じ並びが現れるので、
// 直前までのヘッダと一致するものか、次のフレームのヘッダも確認できるものを採用する。
bool TSRADTSParser::findSync(const uint8_t *payload, size_t size, size_t& pos) {
    enum { KNOWN_HEADER, NEXT_HEADER, ANY_HEADER };
    for (const auto mode : { KNOWN_HEADER, NEXT_HEADER, ANY_HEADER }) {
        if (m_fixedHeader.empty() ? mode == KNOWN_HEADER : mode == ANY_HEADER) {
            continue;
        }
        for (size_t i = pos; i + RGYAACHeader::HEADER_BYTE_SIZE <= size; i++) {
            size_t frameLength = 0, nextLength = 0;
            int64_t duration = 0;
            if (!parseADTSHeader(payload + i, size - i, frameLength, duration)) {
                continue;
            }
            if (mode == KNOWN_HEADER
                && (memcmp(payload + i, m_fixedHeader.data(), 3) != 0 || (payload[i + 3] & 0xf0) != m_fixedHeader[3])) {
                continue;
            }
            const auto remaining = size - i;
            const auto nextAvailable = frameLength + RGYAACHeader::HEADER_BYTE_SIZE <= remaining;
            if (nextAvailable ? !parseADTSHeader(payload + i + frameLength, remaining - frameLength, nextLength, duration)
                              : mode == NEXT_HEADER) {
                continue;
            }
            m_syncFailures = 0;
            pos = i;
            return true;
        }
    }
    if (++m_syncFailures >= 8) { // 音声の形式が変わった可能性がある
        m_fixedHeader.clear();
    }
    return false;
}

std::vector<TSRADTSUnit> TSRADTSParser::parse(const uint8_t *payload, size_t size, int64_t pts) {
    std::vector<TSRADTSUnit> units;
    if (payload == nullptr || size == 0) {
        return units;
    }
    size_t pos = 0;
    if (m_synced && m_frameRemaining > 0) {
        units.push_back({ 0, false, TIMESTAMP_INVALID_VALUE });
        pos = std::min(m_frameRemaining, size);
        m_frameRemaining -= pos;
    } else if (m_synced && !m_headerPrefix.empty()) {
        units.push_back({ 0, false, TIMESTAMP_INVALID_VALUE });
        const auto prefixSize = m_headerPrefix.size();
        const auto consume = std::min(RGYAACHeader::HEADER_BYTE_SIZE - prefixSize, size);
        m_headerPrefix.insert(m_headerPrefix.end(), payload, payload + consume);
        if (m_headerPrefix.size() < RGYAACHeader::HEADER_BYTE_SIZE) {
            return units;
        }
        size_t frameLength = 0;
        int64_t duration = 0;
        m_synced = parseADTSHeader(m_headerPrefix.data(), m_headerPrefix.size(), frameLength, duration);
        if (m_synced) {
            startFrame(m_headerPrefix.data(), true);
            m_frameRemaining -= prefixSize;
            pos = std::min(m_frameRemaining, size);
            m_frameRemaining -= pos;
        }
        m_headerPrefix.clear();
    }

    bool continuous = true;
    while (pos < size) {
        size_t frameLength = 0;
        int64_t duration = 0;
        const auto available = size - pos;
        if (!m_synced || (available >= RGYAACHeader::HEADER_BYTE_SIZE
            && !parseADTSHeader(payload + pos, available, frameLength, duration))) {
            // データが欠けているので、次のヘッダを探す。それまでの部分は直前のフレームの続きとして扱う。
            auto syncPos = pos;
            m_synced = findSync(payload, size, syncPos);
            if (!m_synced) {
                if (units.empty()) { // フレームの位置が分からないので、PES全体をPTSで判定する
                    units.push_back({ 0, pts != TIMESTAMP_INVALID_VALUE, pts });
                }
                return units;
            }
            if (units.empty() && syncPos > 0) {
                units.push_back({ 0, false, TIMESTAMP_INVALID_VALUE });
            }
            pos = syncPos;
            continuous = false;
            continue;
        }
        m_framePTS = (pts != TIMESTAMP_INVALID_VALUE) ? pts : m_nextPTS;
        pts = TIMESTAMP_INVALID_VALUE; // PESのPTSは、最初に始まるフレームにだけ対応する
        units.push_back({ pos, true, m_framePTS });
        if (available < RGYAACHeader::HEADER_BYTE_SIZE) {
            m_headerPrefix.assign(payload + pos, payload + size);
            break;
        }
        startFrame(payload + pos, continuous);
        continuous = true;
        const auto consume = std::min(m_frameRemaining, available);
        m_frameRemaining -= consume;
        pos += consume;
    }
    return units;
}

bool tsrPacketizePES(uint16_t pid, const std::vector<uint8_t>& pesHeader,
    const std::vector<uint8_t>& esPayload, std::vector<std::vector<uint8_t>>& packets) {
    packets.clear();
    if (pid >= 0x1fff || pesHeader.size() < 6
        || pesHeader[0] != 0x00 || pesHeader[1] != 0x00 || pesHeader[2] != 0x01) {
        return false;
    }
    const auto pesPacketLength = pesHeader.size() + esPayload.size() - 6;
    if (pesPacketLength > 0xffff) {
        return false;
    }

    std::vector<uint8_t> pes = pesHeader;
    pes[4] = (uint8_t)(pesPacketLength >> 8);
    pes[5] = (uint8_t)(pesPacketLength & 0xff);
    pes.insert(pes.end(), esPayload.begin(), esPayload.end());

    for (size_t pos = 0; pos < pes.size();) {
        const auto len = std::min<size_t>(184, pes.size() - pos);
        std::vector<uint8_t> packet;
        packet.reserve(188);
        packet.push_back(0x47);
        packet.push_back((uint8_t)(((pos == 0) ? 0x40 : 0x00) | ((pid >> 8) & 0x1f)));
        packet.push_back((uint8_t)(pid & 0xff));
        packet.push_back((uint8_t)((len < 184) ? 0x30 : 0x10));
        if (len < 184) {
            packet.push_back((uint8_t)(183 - len));
            if (len < 183) {
                packet.push_back(0x00);
                packet.insert(packet.end(), 182 - len, 0xff);
            }
        }
        packet.insert(packet.end(), pes.begin() + pos, pes.begin() + pos + len);
        if (packet.size() != 188) {
            packets.clear();
            return false;
        }
        packets.push_back(std::move(packet));
        pos += len;
    }
    return !packets.empty();
}

TSRCutTimeline::TSRCutTimeline() :
    m_ranges(),
    m_removedBeforeRange(),
    m_absoluteRanges(),
    m_absoluteRangeLines(),
    m_loadError(),
    m_loaded(false),
    m_resolved(false),
    m_totalRemoved(0),
    m_headTrimPTS(TIMESTAMP_INVALID_VALUE),
    m_tailTrimPTS(TIMESTAMP_INVALID_VALUE),
    m_cachedRange(0) {
}

void TSRCutTimeline::clear() {
    m_ranges.clear();
    m_removedBeforeRange.clear();
    m_absoluteRanges.clear();
    m_absoluteRangeLines.clear();
    m_loadError.clear();
    m_loaded = false;
    m_resolved = false;
    m_totalRemoved = 0;
    m_headTrimPTS = TIMESTAMP_INVALID_VALUE;
    m_tailTrimPTS = TIMESTAMP_INVALID_VALUE;
    m_cachedRange = 0;
}

RGY_ERR TSRCutTimeline::load(const tstring& filename) {
    clear();

    std::ifstream input{ std::filesystem::path(filename) };
    if (!input) {
        m_loadError = _T("カットリストを開けない: \"") + filename + _T("\"");
        return RGY_ERR_FILE_OPEN;
    }

    bool hasTimebase = false;
    std::vector<TSRCutRange> ranges;
    std::vector<size_t> rangeLines;

    std::string line;
    size_t lineNumber = 0;
    while (std::getline(input, line)) {
        lineNumber++;
        if (lineNumber == 1 && line.size() >= 3
            && (uint8_t)line[0] == 0xef && (uint8_t)line[1] == 0xbb && (uint8_t)line[2] == 0xbf) {
            // Windows などで生成された UTF-8 テキストの BOM は先頭行でのみ読み飛ばす。
            line.erase(0, 3);
        }
        const auto text = trim(line);

        if (lineNumber == 1) {
            if (text == "# tsreplace-cut-v1") {
                m_loadError = _T("v1 形式は廃止されたため、\"# tsreplace-cut-v2\" 形式を使用する");
                return RGY_ERR_INVALID_FORMAT;
            }
            if (text != "# tsreplace-cut-v2") {
                m_loadError = _T("1行目が識別行 \"# tsreplace-cut-v2\" ではない");
                return RGY_ERR_INVALID_FORMAT;
            }
            continue;
        }
        if (text.empty() || text[0] == '#') {
            continue;
        }

        if (text.rfind("cut", 0) == 0 && text.size() > 3 && (text[3] == ' ' || text[3] == '\t')) {
            std::istringstream stream(text.substr(3));
            std::string startText;
            std::string endText;
            std::string extra;
            if (!(stream >> startText >> endText) || (stream >> extra)) {
                m_loadError = lineError(lineNumber, _T("cut は \"cut <start> <end>\" の形式で指定する"));
                return RGY_ERR_INVALID_FORMAT;
            }
            TSRCutRange range = {};
            if (!parseInt64(startText, range.start) || !parseInt64(endText, range.end)) {
                m_loadError = lineError(lineNumber, _T("cut の start / end が整数ではない"));
                return RGY_ERR_INVALID_FORMAT;
            }
            // -1 は先頭/末尾トリムの sentinel。位置が妥当かは全行を読み終えてから判定する。
            const auto outOfRange = [](const int64_t v) {
                return (v < 0 && v != TSR_CUT_TRIM_MARK) || v >= (int64_t{ 1 } << 33);
            };
            if (outOfRange(range.start) || outOfRange(range.end)) {
                m_loadError = cutRangeError(lineNumber, _T("cut の start / end が 33bit の範囲外"), range);
                return RGY_ERR_INVALID_PARAM;
            }
            ranges.push_back(range);
            rangeLines.push_back(lineNumber);
            continue;
        }

        const auto separator = text.find('=');
        if (separator == std::string::npos) {
            m_loadError = lineError(lineNumber, _T("不正な行形式"));
            return RGY_ERR_INVALID_FORMAT;
        }
        const auto key = trim(text.substr(0, separator));
        const auto value = trim(text.substr(separator + 1));
        if (key == "timebase") {
            int64_t timebase = 0;
            if (hasTimebase) {
                m_loadError = lineError(lineNumber, _T("timebase が重複している"));
                return RGY_ERR_INVALID_PARAM;
            }
            if (!parseInt64(value, timebase)) {
                m_loadError = lineError(lineNumber, _T("timebase が整数ではない"));
                return RGY_ERR_INVALID_PARAM;
            }
            if (timebase != 90000) {
                m_loadError = lineError(lineNumber, _T("timebase は 90000 でなければならない"));
                return RGY_ERR_INVALID_PARAM;
            }
            hasTimebase = true;
        } else if (key == "origin" || key == "origin_pts") {
            m_loadError = lineError(lineNumber, _T("v1 形式は廃止されたため、origin / origin_pts は指定できない"));
            return RGY_ERR_INVALID_FORMAT;
        } else {
            m_loadError = lineError(lineNumber, _T("不明なキー \"") + toTString(key) + _T("\""));
            return RGY_ERR_INVALID_FORMAT;
        }
    }
    if (input.bad()) {
        m_loadError = _T("カットリストの読み込み中にエラーが発生した");
        return RGY_ERR_UNKNOWN;
    }
    if (!hasTimebase) {
        m_loadError = _T("timebase が欠落している");
        return RGY_ERR_INVALID_FORMAT;
    }

    // 先頭/末尾トリムを cut 範囲から分離する。
    // これらは中間カットと違い timeline を詰めないので、m_absoluteRanges には残さない。
    int64_t headTrimPTS = TIMESTAMP_INVALID_VALUE;
    int64_t tailTrimPTS = TIMESTAMP_INVALID_VALUE;
    if (!ranges.empty() && ranges.front().start == TSR_CUT_TRIM_MARK) {
        if (ranges.front().end == TSR_CUT_TRIM_MARK) {
            m_loadError = lineError(rangeLines.front(), _T("cut の start と end を同時に -1 にはできない"));
            return RGY_ERR_INVALID_PARAM;
        }
        headTrimPTS = ranges.front().end;
        ranges.erase(ranges.begin());
        rangeLines.erase(rangeLines.begin());
    }
    if (!ranges.empty() && ranges.back().end == TSR_CUT_TRIM_MARK) {
        if (ranges.back().start == TSR_CUT_TRIM_MARK) {
            m_loadError = lineError(rangeLines.back(), _T("cut の start と end を同時に -1 にはできない"));
            return RGY_ERR_INVALID_PARAM;
        }
        tailTrimPTS = ranges.back().start;
        ranges.pop_back();
        rangeLines.pop_back();
    }
    for (size_t i = 0; i < ranges.size(); i++) {
        if (ranges[i].start == TSR_CUT_TRIM_MARK || ranges[i].end == TSR_CUT_TRIM_MARK) {
            m_loadError = lineError(rangeLines[i],
                _T("-1 は先頭トリム(最初の cut の start)と末尾トリム(最後の cut の end)にのみ指定できる"));
            return RGY_ERR_INVALID_PARAM;
        }
    }

    m_headTrimPTS = headTrimPTS;
    m_tailTrimPTS = tailTrimPTS;
    m_absoluteRanges = std::move(ranges);
    m_absoluteRangeLines = std::move(rangeLines);
    m_loaded = true;
    return RGY_ERR_NONE;
}

RGY_ERR TSRCutTimeline::resolve(int64_t refPTS) {
    if (!m_loaded) {
        m_loadError = _T("カットリストがロードされていない");
        return RGY_ERR_INVALID_CALL;
    }
    if (m_resolved) {
        m_loadError = _T("cut 範囲は既に解決済みのため、resolve() を再実行できない");
        return RGY_ERR_INVALID_CALL;
    }
    m_ranges.clear();
    m_removedBeforeRange.clear();
    m_loadError.clear();
    m_resolved = false;
    m_totalRemoved = 0;
    m_cachedRange = 0;

    if (refPTS < 0 || refPTS >= (int64_t{ 1 } << 33)) {
        m_loadError = _T("cut 範囲の解決基準 PTS が 33bit の範囲外");
        return RGY_ERR_INVALID_PARAM;
    }

    std::vector<TSRCutRange> ranges;
    ranges.reserve(m_absoluteRanges.size());
    for (size_t i = 0; i < m_absoluteRanges.size(); i++) {
        const auto& absolute = m_absoluteRanges[i];
        const TSRCutRange relative = {
            diffTimestamp33AMinusB(absolute.start, refPTS),
            diffTimestamp33AMinusB(absolute.end, refPTS)
        };
        if (relative.start >= relative.end) {
            m_loadError = resolvedCutRangeError(m_absoluteRangeLines[i],
                _T("基準 PTS から解決した cut の start >= end"), absolute, relative);
            return RGY_ERR_INVALID_PARAM;
        }
        ranges.push_back(relative);
    }

    std::sort(ranges.begin(), ranges.end(), [](const TSRCutRange& lhs, const TSRCutRange& rhs) {
        return lhs.start < rhs.start || (lhs.start == rhs.start && lhs.end < rhs.end);
    });

    std::vector<TSRCutRange> merged;
    merged.reserve(ranges.size());
    for (const auto& range : ranges) {
        if (!merged.empty() && range.start <= merged.back().end) {
            merged.back().end = std::max(merged.back().end, range.end);
        } else {
            merged.push_back(range);
        }
    }

    std::vector<int64_t> removedBeforeRange;
    removedBeforeRange.reserve(merged.size());
    int64_t totalRemoved = 0;
    for (const auto& range : merged) {
        removedBeforeRange.push_back(totalRemoved);
        totalRemoved += range.end - range.start;
    }

    m_ranges = std::move(merged);
    m_removedBeforeRange = std::move(removedBeforeRange);
    m_resolved = true;
    m_totalRemoved = totalRemoved;
    m_cachedRange = 0;
    return RGY_ERR_NONE;
}

const tstring& TSRCutTimeline::loadError() const {
    return m_loadError;
}

bool TSRCutTimeline::enabled() const {
    return m_loaded;
}

size_t TSRCutTimeline::rangeCount() const {
    assert(m_resolved);
    return m_ranges.size();
}

const std::vector<TSRCutRange>& TSRCutTimeline::absoluteRanges() const {
    assert(m_loaded);
    return m_absoluteRanges;
}

const std::vector<TSRCutRange>& TSRCutTimeline::ranges() const {
    assert(m_resolved);
    return m_ranges;
}

int64_t TSRCutTimeline::totalRemoved() const {
    assert(m_resolved);
    return m_totalRemoved;
}

int64_t TSRCutTimeline::headTrimPTS() const {
    assert(m_loaded);
    return m_headTrimPTS;
}

int64_t TSRCutTimeline::tailTrimPTS() const {
    assert(m_loaded);
    return m_tailTrimPTS;
}

size_t TSRCutTimeline::findRange(int64_t t) const {
    if (m_ranges.empty()) {
        return 0;
    }

    auto index = std::min(m_cachedRange, m_ranges.size() - 1);
    while (index > 0 && t < m_ranges[index].start) {
        index--;
    }
    while (index + 1 < m_ranges.size() && t >= m_ranges[index + 1].start) {
        index++;
    }
    m_cachedRange = index;
    return index;
}

bool TSRCutTimeline::isCut(int64_t t) const {
    assert(m_resolved);
    if (m_ranges.empty()) {
        return false;
    }
    const auto& range = m_ranges[findRange(t)];
    return range.start <= t && t < range.end;
}

int64_t TSRCutTimeline::removedBefore(int64_t t) const {
    assert(m_resolved);
    if (m_ranges.empty() || t <= m_ranges.front().start) {
        return 0;
    }

    const auto index = findRange(t);
    const auto& range = m_ranges[index];
    if (t < range.start) {
        return m_removedBeforeRange[index];
    }
    return m_removedBeforeRange[index] + std::min(t, range.end) - range.start;
}

bool TSRSourceClock::update(uint16_t pid, int64_t pts, int64_t pcr) {
    constexpr int64_t SECOND = 90000;
    if (pcr != TIMESTAMP_INVALID_VALUE) {
        const auto continued = [pcr](int64_t previous, int64_t backward, int64_t forward) {
            const auto diff = diffTimestamp33AMinusB(pcr, previous);
            return -backward <= diff && diff <= forward;
        };
        if (m_pcr == TIMESTAMP_INVALID_VALUE || continued(m_pcr, SECOND, SECOND)
            || (m_pendingPCR != TIMESTAMP_INVALID_VALUE && continued(m_pendingPCR, 0, 10 * SECOND))) {
            m_pcr = pcr;
            m_pendingPCR = TIMESTAMP_INVALID_VALUE;
        } else {
            m_pendingPCR = pcr;
        }
    }
    if (pts == TIMESTAMP_INVALID_VALUE) {
        if (m_pcr != TIMESTAMP_INVALID_VALUE) {
            m_timestamp = m_pcr;
        }
        return false;
    }
    if (m_pcr != TIMESTAMP_INVALID_VALUE && std::abs(diffTimestamp33AMinusB(pts, m_pcr)) > 10 * SECOND) {
        const auto [pending, inserted] = m_pendingPTS.emplace(pid, pts);
        const auto confirmed = !inserted && std::abs(diffTimestamp33AMinusB(pts, pending->second)) <= 10 * SECOND;
        pending->second = pts;
        if (!confirmed) {
            m_timestamp = m_pcr;
            return false;
        }
    } else {
        m_pendingPTS.erase(pid);
    }
    m_timestamp = pts;
    return true;
}

void TSRContinuityRewriter::process(uint8_t *pkt188) {
    if (pkt188 == nullptr) {
        return;
    }

    const auto pid = (uint16_t)(((pkt188[1] & 0x1f) << 8) | pkt188[2]);
    if (pid == 0x1fff) {
        return;
    }

    const auto adaptationFieldControl = (pkt188[3] >> 4) & 0x03;
    if (adaptationFieldControl == 0x00) {
        return;
    }

    const auto originalCC = pkt188[3] & 0x0f;
    const auto [entry, inserted] = m_cc.emplace(pid, originalCC);
    if (inserted) {
        return;
    }

    if (adaptationFieldControl & 0x01) {
        entry->second = (entry->second + 1) & 0x0f;
    }
    pkt188[3] = (pkt188[3] & 0xf0) | entry->second;
}

void TSRContinuityRewriter::reset() {
    m_cc.clear();
}
