#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

constexpr int TSR_STARTUP_PREROLL_DEFAULT_MS = 0;

// TvtPlayは約500msを先行送信し、PAT/PMTと先頭キーフレームが同時に届くと、
// TVTestの非同期初期化中にキーフレームが失われる。既定値は先行送信500msと、
// 実測750msの初期化時間に余裕を加えた1600msとする。
// 時計付きのPSI準備区間を追加し、映像・音声のPTS/DTSは変更しない。
// programNumberを指定すると、PMTのPIDを複数のサービスが共有していても、そのprogramのPMTを使う。
inline std::vector<uint8_t> tsrMakeStartupPreroll(
    const std::vector<uint8_t>& input, uint16_t pmtPID, uint16_t pcrPID,
    int durationMs = TSR_STARTUP_PREROLL_DEFAULT_MS, int programNumber = -1) {
    if (durationMs <= 0 || durationMs > 60000) return {};
    const int repetitions = (durationMs + 19) / 20;
    struct Table {
        int program = -1; // 負の値なら、最初に始まるセクションを使う
        int firstCC = -1; // 元の出力で、このPIDの最初のパケットのCC
        std::vector<uint8_t> packets;
        size_t remaining = 0;
        bool complete = false;
        void append(const uint8_t *p, size_t payload) {
            if (firstCC < 0) firstCC = p[3] & 0x0f;
            if (complete || payload >= 188) return;
            if (!(p[1] & 0x40)) {
                if (remaining == 0) return;
                packets.insert(packets.end(), p, p + 188);
                remaining -= std::min(remaining, 188 - payload);
                complete = remaining == 0;
                return;
            }
            const size_t pointer = p[payload];
            size_t pos = payload + 1 + pointer;
            if (remaining > 0) {
                // 組み立て中のセクションの残りが、pointer_fieldの前で終わる
                if (pos <= 188 && pointer >= remaining) {
                    packets.insert(packets.end(), p, p + 188);
                    remaining = 0;
                    complete = true;
                    return;
                }
                packets.clear();
                remaining = 0;
            }
            // このパケットで始まるセクションから、対象のものを探す
            while (pos + 3 <= 188 && p[pos] != 0xff) {
                const size_t length = 3 + ((p[pos + 1] & 0x0f) << 8) + p[pos + 2];
                if (program < 0 || (pos + 5 <= 188 && p[pos] == 0x02 && ((p[pos + 3] << 8) | p[pos + 4]) == program)) {
                    packets.assign(p, p + 188);
                    remaining = length - std::min(length, 188 - pos);
                    complete = remaining == 0;
                    return;
                }
                pos += length;
            }
        }
    } pat, pmt;
    pmt.program = programNumber;
    int64_t firstPCR = -1;
    std::array<uint8_t, 188> clock{};
    bool haveClockCounter = false;
    uint8_t clockCounter = 0;
    for (size_t i = 0; i + 188 <= input.size(); i += 188) {
        const auto *p = input.data() + i;
        if (p[0] != 0x47 || (p[1] & 0x80) || (p[3] & 0xc0)) continue;
        const auto pid = ((p[1] & 0x1f) << 8) | p[2];
        const auto afc = (p[3] >> 4) & 3;
        if (pid == pcrPID && !haveClockCounter) {
            clockCounter = (p[3] - ((afc & 1) ? 1 : 0)) & 0x0f;
            haveClockCounter = true;
        }
        if (pid == pcrPID && firstPCR < 0 && (afc & 2) && p[4] >= 7 && p[4] <= 183 && (p[5] & 0x10)) {
            firstPCR = (int64_t(p[6]) << 25) | (int64_t(p[7]) << 17)
                | (int64_t(p[8]) << 9) | (int64_t(p[9]) << 1) | (p[10] >> 7);
            clock.fill(0xff);
            clock[0] = 0x47;
            clock[1] = uint8_t(pcrPID >> 8);
            clock[2] = uint8_t(pcrPID);
            clock[3] = 0x20 | clockCounter;
            clock[4] = 183;
            clock[5] = 0x10;
            // 先頭PCRの拡張部を維持する。増分は90kHzの整数刻みとする。
            clock[10] = p[10] & 0x7f;
            clock[11] = p[11];
        }
        size_t payload = 4;
        if (afc & 2) payload += 1 + p[4];
        if (afc & 1) {
            if (pid == 0) pat.append(p, payload);
            else if (pid == pmtPID) pmt.append(p, payload);
        }
        if (pat.complete && pmt.complete && firstPCR >= 0) break;
    }
    if (!pat.complete || !pmt.complete || firstPCR < 0) return {};
    std::vector<uint8_t> result;
    const size_t tableBytes = pat.packets.size() + pmt.packets.size();
    result.reserve(repetitions * (tableBytes + 188) + 256 * 188);
    for (int repetition = 0; repetition < repetitions; repetition++) {
        const auto pcr = (firstPCR - (repetitions - repetition) * int64_t(1800)) & ((int64_t(1) << 33) - 1);
        uint8_t lastPmtCC = clockCounter;
        for (const auto *table : {&pat, &pmt}) {
            const auto start = result.size();
            result.insert(result.end(), table->packets.begin(), table->packets.end());
            const int packetCount = int(table->packets.size() / 188);
            for (int i = 0; i < packetCount; i++) {
                auto *pkt = result.data() + start + i * 188;
                auto& cc = pkt[3];
                // 繰り返し数によらず、元の出力の最初のパケットへCCを連続させる。
                // 共有PIDでは、使うPMTより前に他のprogramのPMTが出力されていることがある。
                const uint8_t nextCC = uint8_t((table->firstCC + i + (repetition - repetitions) * packetCount) & 0x0f);
                cc = (cc & 0xf0) | nextCC;
                if (table == &pmt) {
                    lastPmtCC = nextCC;
                    // PMT PID == PCR PID で元PMTパケットにPCRが含まれる場合は、プリロール時刻へ更新して逆行を防ぐ。
                    if (pcrPID == pmtPID && ((pkt[3] >> 4) & 2) && pkt[4] >= 7 && pkt[4] <= 182 && (pkt[5] & 0x10)) {
                        pkt[6] = uint8_t(pcr >> 25);
                        pkt[7] = uint8_t(pcr >> 17);
                        pkt[8] = uint8_t(pcr >> 9);
                        pkt[9] = uint8_t(pcr >> 1);
                        pkt[10] = (pkt[10] & 0x7f) | uint8_t(pcr << 7);
                    }
                }
            }
        }
        if (pcrPID == pmtPID) {
            // adaptation-onlyパケットは直前のPMTパケットと同じCCにして不連続を防ぐ。
            clock[3] = 0x20 | lastPmtCC;
        }
        clock[6] = uint8_t(pcr >> 25);
        clock[7] = uint8_t(pcr >> 17);
        clock[8] = uint8_t(pcr >> 9);
        clock[9] = uint8_t(pcr >> 1);
        clock[10] = (clock[10] & 0x7f) | uint8_t(pcr << 7);
        result.insert(result.end(), clock.begin(), clock.end());
        if (repetition == 3) {
            // TvtPlayはPCRの検出やシーク時に先頭のパケットを読み捨てる。
            // 4組目の後に送信単位を超えるNULLを置き、残ったPAT/PMTを
            // 映像とは別のバッファで早期送信させる。PCRだけの疎なTSで
            // 最大400msの送信待ちが起こることも防ぐ。
            std::array<uint8_t, 188> padding;
            padding.fill(0xff);
            padding[0] = 0x47; padding[1] = 0x1f; padding[2] = 0xff; padding[3] = 0x10;
            for (int i = 0; i < 256; i++) result.insert(result.end(), padding.begin(), padding.end());
        }
    }
    return result;
}
