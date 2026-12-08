#include "rgy_tsdemux.h"
#include <algorithm>
#include <cstdio>

static std::vector<uint8_t> makePackets(int unitSize, int count) {
    std::vector<uint8_t> data(unitSize * count, 0xff);
    for (int i = 0; i < count; i++) {
        auto *packet = data.data() + unitSize * i;
        packet[0] = 0x47;
        packet[1] = 0x1f;
        packet[2] = 0xff;
        packet[3] = 0x10 | (i & 15);
        packet[4] = static_cast<uint8_t>(i);
    }
    return data;
}

// 入力の分割位置にかかわらず、パケットの内容と消費位置が一致することを確認する。
static bool testSplit(std::vector<uint8_t> input, const std::vector<uint8_t>& expected,
    int unitSize, size_t chunkSize) {
    RGYTSPacketSplitter splitter;
    splitter.init(nullptr);
    std::vector<uint8_t> output;
    size_t packetCount = 0;
    for (size_t pos = 0; pos < input.size();) {
        // 192/204バイトの初回判定には、複数の同期バイトが見える入力を渡す。
        const auto readSize = std::min(input.size() - pos,
            pos == 0 && unitSize != 188 ? std::max(chunkSize, size_t(unitSize * 2 + 7)) : chunkSize);
        auto [err, packets] = splitter.split(input.data() + pos, readSize);
        pos += readSize;
        if (err != RGY_ERR_NONE) {
            std::fprintf(stderr, "パケット分割に失敗しました: %d/%zu\n", unitSize, chunkSize);
            return false;
        }
        for (const auto& packet : packets) {
            if (packet->packet.size() != static_cast<size_t>(unitSize)
                || packet->header.Sync != 0x47 || packet->header.pos < unitSize
                || packet->header.pos > static_cast<int64_t>(input.size())
                || !std::equal(packet->packet.begin(), packet->packet.end(),
                    input.begin() + packet->header.pos - unitSize)) {
                std::fprintf(stderr, "パケットサイズまたは位置が一致しません: %d/%zu\n", unitSize, chunkSize);
                return false;
            }
            output.insert(output.end(), packet->packet.begin(), packet->packet.end());
            packetCount++;
        }
    }
    if (output != expected || packetCount != expected.size() / unitSize
        || splitter.pos() != static_cast<int64_t>(input.size())) {
        std::fprintf(stderr, "分割結果が一致しません: %d/%zu、出力%zu、期待%zu\n",
            unitSize, chunkSize, output.size(), expected.size());
        return false;
    }
    return true;
}

// 先頭付近の破損で最初の同期検索に失敗しても、その先の正常なパケットから復帰する。
static bool testInitialSync() {
    const int unitSize = 188;
    const auto packets = makePackets(unitSize, 200);
    for (const size_t chunkSize : {size_t(unitSize * 8), size_t(16 * 1024), packets.size()}) {
        for (const int broken : {0, 1, 5, 31}) {
            auto input = packets;
            input[unitSize * broken] = 0;
            RGYTSPacketSplitter splitter;
            splitter.init(nullptr);
            size_t count = 0;
            for (size_t pos = 0; pos < input.size(); pos += chunkSize) {
                auto [err, split] = splitter.split(input.data() + pos, std::min(chunkSize, input.size() - pos));
                if (err != RGY_ERR_NONE) return false;
                for (const auto& packet : split) {
                    if (packet->packet.size() != unitSize) return false;
                    count++;
                }
            }
            // 失われてよいのは、壊れたパケットまでの先頭部分だけ。
            if (count < size_t(200 - broken - 1)) {
                std::fprintf(stderr, "先頭の破損から復帰できません: 破損%d/%zu、出力%zu\n", broken, chunkSize, count);
                return false;
            }
        }
        auto junk = packets;
        junk.insert(junk.begin(), unitSize + 12, 0);
        if (!testSplit(junk, packets, unitSize, chunkSize)) return false;
    }
    return true;
}

static std::vector<uint8_t> makeSection(uint8_t tableId, int id, int version, const std::vector<uint8_t>& body,
    uint8_t number = 0, uint8_t last = 0) {
    const int length = static_cast<int>(body.size()) + 9;
    std::vector<uint8_t> section = { tableId, static_cast<uint8_t>(0xb0 | (length >> 8)), static_cast<uint8_t>(length),
        static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), static_cast<uint8_t>(0xc1 | (version << 1)), number, last };
    section.insert(section.end(), body.begin(), body.end());
    const auto crc = calc_crc32(section.data(), static_cast<int>(section.size()));
    for (int shift = 24; shift >= 0; shift -= 8) section.push_back(static_cast<uint8_t>(crc >> shift));
    return section;
}

static RGYTSPacket makePSIPacket(int pid, int counter, const std::vector<uint8_t>& section) {
    RGYTSPacket packet = {};
    packet.packet = { 0x47, static_cast<uint8_t>(0x40 | (pid >> 8)), static_cast<uint8_t>(pid), static_cast<uint8_t>(0x10 | counter), 0 };
    packet.packet.insert(packet.packet.end(), section.begin(), section.end());
    packet.packet.resize(188, 0xff);
    packet.header.Sync = 0x47;
    packet.header.PayloadStartFlag = 1;
    packet.header.PID = static_cast<uint16_t>(pid);
    packet.header.adaptation = 1;
    packet.header.Counter = static_cast<uint8_t>(counter);
    packet.header.payloadSize = 184;
    return packet;
}

static RGYTSPacket makePAT(int version, const std::vector<RGYTS_PMT_PID>& programs) {
    std::vector<uint8_t> body;
    for (const auto& program : programs) {
        body.push_back(static_cast<uint8_t>(program.program_number >> 8));
        body.push_back(static_cast<uint8_t>(program.program_number));
        body.push_back(static_cast<uint8_t>(0xe0 | (program.pmt_pid >> 8)));
        body.push_back(static_cast<uint8_t>(program.pmt_pid));
    }
    return makePSIPacket(0, version & 15, makeSection(0, 1, version, body));
}

static RGYTSPacket makePMT(int pmtPid, int service, int videoPid) {
    return makePSIPacket(pmtPid, 0, makeSection(2, service, 0, { 0xe1, 0x01, 0xf0, 0x00,
        0x02, static_cast<uint8_t>(0xe0 | (videoPid >> 8)), static_cast<uint8_t>(videoPid), 0xf0, 0x00 }));
}

// 対象サービスがPATから消えても、次の対象のPMTが届くまでは以前の情報で処理を続ける。
static bool testTargetServiceChange() {
    for (const auto& next : { RGYTS_PMT_PID{ 0x1f2, 101 }, RGYTS_PMT_PID{ 0x1f2, 102 } }) {
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, 101);
        const auto parse = [&demuxer](const RGYTSPacket& packet) { return std::get<1>(demuxer.parse(&packet)).type; };
        parse(makePAT(0, { { 0x1f0, 101 } }));
        parse(makePMT(0x1f0, 101, 0x111));
        if (!demuxer.service() || demuxer.service()->vid.stream.pid != 0x111) return false;
        parse(makePAT(1, { next }));
        auto video = makePSIPacket(0x111, 0, {});
        if (!demuxer.service() || demuxer.service()->vid.stream.pid != 0x111 || !demuxer.isPIDTargetService(0x111)
            || parse(video) != RGYTSPacketType::VID || parse(makePMT(0x1f0, 101, 0x111)) != RGYTSPacketType::UNKNOWN) {
            std::fprintf(stderr, "PATの変更後に対象サービスが失われました\n");
            return false;
        }
        parse(makePMT(0x1f2, next.program_number, 0x121));
        if (!demuxer.service() || demuxer.service()->vid.stream.pid != 0x121 || demuxer.isPIDTargetService(0x111)) {
            std::fprintf(stderr, "新しい対象サービスに切り替わりません\n");
            return false;
        }
    }
    return true;
}

// 壊れたPATやサービスのないPATでは、直前の正常なPATを維持する。
static bool testUnusablePAT() {
    auto broken = makePAT(1, { { 0x1f2, 102 } });
    broken.packet[20] ^= 0xff; // CRC
    for (const auto& unusable : { makePAT(1, {}), makePAT(1, { { 0x10, 0 } }), broken }) {
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, 0);
        demuxer.parse(&unusable);
        if (demuxer.pat()) return false;
        const auto valid = makePAT(0, { { 0x10, 0 }, { 0x1f0, 101 } });
        const auto pmt = makePMT(0x1f0, 101, 0x111);
        demuxer.parse(&valid);
        demuxer.parse(&pmt);
        demuxer.parse(&unusable);
        const auto selected = demuxer.selectServiceID();
        if (!demuxer.pat() || demuxer.pat()->pmt.size() != 2 || !selected || selected->program_number != 101
            || !demuxer.isPIDTargetService(0x111)) {
            std::fprintf(stderr, "使用できないPATで直前のPATが失われました\n");
            return false;
        }
    }
    return true;
}

static bool testPMTProgramNumber() {
    RGYTSDemuxer d;
    d.init(nullptr, 102);
    auto pat = makePAT(0, {{0x1f0, 102}});
    auto wrong = makePMT(0x1f0, 101, 0x111);
    d.parse(&pat);
    d.parse(&wrong);
    if (d.service()) return false;
    auto correct = makePMT(0x1f0, 102, 0x121);
    correct.header.Counter = 1;
    d.parse(&correct);
    if (!d.service() || d.service()->programNumber != 102) return false;
    wrong.header.Counter = 2;
    auto result = d.parse(&wrong);
    return d.service()->programNumber == 102 && d.service()->vid.stream.pid == 0x121
        && std::get<1>(result).psi && read16(std::get<1>(result).psi->data + 3) == 102;
}

// Services may share a PMT PID. Each PMT must reach the service it describes.
static bool testSharedPMTPid() {
    for (const int target : {101, 102}) {
        RGYTSDemuxer d;
        d.init(nullptr, target);
        auto pat = makePAT(0, {{0x1f0, 101}, {0x1f0, 102}});
        d.parse(&pat);
        for (int i = 0; i < 4; i++) {
            auto first = makePMT(0x1f0, 101, 0x111);
            auto second = makePMT(0x1f0, 102, 0x121);
            first.header.Counter = (2 * i) & 15;
            second.header.Counter = (2 * i + 1) & 15;
            for (auto *pmt : {&first, &second}) {
                const auto result = d.parse(pmt);
                const auto& psi = std::get<1>(result).psi;
                const int number = read16(pmt->packet.data() + 8);
                if (std::get<1>(result).programNumber != number || !psi || read16(psi->data + 3) != number) {
                    std::fprintf(stderr, "Shared PMT PID: PMT for %d reported as %d\n", number, std::get<1>(result).programNumber);
                    return false;
                }
            }
            const auto service = d.service();
            const int expectedVideo = target == 101 ? 0x111 : 0x121;
            if (!service || service->programNumber != target || service->vid.stream.pid != expectedVideo) {
                std::fprintf(stderr, "Shared PMT PID: target %d selected service %d, video 0x%x\n",
                    target, service ? service->programNumber : -1, service ? service->vid.stream.pid : -1);
                return false;
            }
        }
    }
    return true;
}

static bool testPMTSectionCompletion() {
    RGYTSDemuxer demuxer;
    demuxer.init(nullptr, 101);
    const auto pat = makePAT(0, {{0x1f0, 101}, {0x1f0, 102}});
    demuxer.parse(&pat);

    std::vector<uint8_t> body = {0xe1, 0x11, 0xf0, 202, 0x80, 200};
    body.resize(body.size() + 200, 0);
    const std::vector<uint8_t> video = {0x02, 0xe1, 0x11, 0xf0, 0};
    body.insert(body.end(), video.begin(), video.end());
    const auto large = makeSection(2, 101, 1, body);
    const auto second = makePMT(0x1f0, 102, 0x121);
    auto begin = makePSIPacket(0x1f0, 15, {large.begin(), large.begin() + 183});
    if (!std::get<1>(demuxer.parse(&begin)).completedPMTs.empty()) return false;

    // The pointer field ends the first PMT before a second PMT starts in the same payload.
    std::vector<uint8_t> sections(large.begin() + 183, large.end());
    const auto pointer = static_cast<uint8_t>(sections.size());
    const auto secondSize = 3 + second.packet[7];
    sections.insert(sections.end(), second.packet.begin() + 5, second.packet.begin() + 5 + secondSize);
    auto finish = makePSIPacket(0x1f0, 0, sections);
    finish.packet[4] = pointer;
    const auto result = demuxer.parse(&finish);
    const auto& completed = std::get<1>(result).completedPMTs;
    return completed.size() == 2 && read16(completed[0]->data + 3) == 101
        && read16(completed[1]->data + 3) == 102 && demuxer.selectedPMT() == completed[0].get();
}

static bool testMalformedPMT() {
    const std::vector<std::vector<uint8_t>> invalidBodies = {
        {0xe1, 0x22, 0xf4, 0x00}, // program_info_length exceeds the section
        {0xe1, 0x22, 0xf0, 0x00, 0x02, 0xe1, 0x12, 0xf0, 0x02},
        {0xe1, 0x22, 0xf0, 0x00, 0x02, 0xe1, 0x12, 0xf0, 0x02, 0x52, 0x01},
    };
    for (const auto& body : invalidBodies) {
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, 101);
        const auto pat = makePAT(0, {{0x1f0, 101}});
        const auto bad = makePSIPacket(0x1f0, 0, makeSection(2, 101, 1, body));
        demuxer.parse(&pat);
        if (std::get<1>(demuxer.parse(&bad)).psi || demuxer.service()) return false;
        auto good = makePMT(0x1f0, 101, 0x111);
        good.header.Counter = 1;
        demuxer.parse(&good);
        auto update = bad;
        update.header.Counter = 2;
        auto result = demuxer.parse(&update);
        const auto& cached = std::get<1>(result).psi;
        const auto service = demuxer.service();
        if (!service || service->pidPcr != 0x101 || service->vid.stream.pid != 0x111
            || !cached || cached->version_number != 0x20) return false;
    }
    return true;
}

static bool testMultiSectionPAT() {
    for (const int selection : {101, -1}) {
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, selection);
        auto old = makePAT(0, {{0x1f0, 101}});
        auto pmt = makePMT(0x1f0, 101, 0x111);
        demuxer.parse(&old);
        demuxer.parse(&pmt);

        auto first = makeSection(0, 1, 1, {0, 101, 0xe1, 0xf0}, 0, 1);
        auto second = makeSection(0, 1, 1, {0, 102, 0xe1, 0xf1}, 1, 1);
        auto laterSection = makePSIPacket(0, 1, second);
        demuxer.parse(&laterSection);
        if (!demuxer.pat() || demuxer.pat()->version_number != 0x20
            || !demuxer.isSelectedServiceFound()) return false;
        auto earlierSection = makePSIPacket(0, 2, first);
        demuxer.parse(&earlierSection);
        if (demuxer.pat()->version_number != 0x21 || demuxer.pat()->pmt.size() != 2
            || demuxer.selectServiceID()->program_number != 101) return false;
        auto other = makePMT(0x1f1, 102, 0x121);
        demuxer.parse(&other);
        if (!demuxer.service() || demuxer.service()->programNumber != 101) return false;

        RGYTSDemuxer combined;
        combined.init(nullptr, -2);
        first.insert(first.end(), second.begin(), second.end());
        auto onePacket = makePSIPacket(0, 0, first);
        combined.parse(&onePacket);
        if (!combined.isSelectedServiceFound() || combined.selectServiceID()->program_number != 102) return false;
    }
    // A payload-unit start can finish one section before starting the next.
    std::vector<uint8_t> entries;
    for (uint8_t service = 1; service <= 43; ++service) {
        entries.insert(entries.end(), {0, service, 0xe1, service});
    }
    auto longSection = makeSection(0, 1, 0, entries, 0, 1);
    auto shortSection = makeSection(0, 1, 0, {0, 44, 0xe1, 44}, 1, 1);
    auto start = makePSIPacket(0, 0, longSection);
    auto end = makePSIPacket(0, 1, shortSection);
    end.packet.insert(end.packet.begin() + 5, longSection.back());
    end.packet[4] = 1;
    end.packet.resize(188);
    RGYTSDemuxer fragmented;
    fragmented.init(nullptr, -44);
    fragmented.parse(&start);
    if (fragmented.pat()) return false;
    fragmented.parse(&end);
    if (!fragmented.isSelectedServiceFound() || fragmented.selectServiceID()->program_number != 44) return false;
    return true;
}

static bool testPESPayloadStart() {
    RGYTSDemuxer demuxer;
    demuxer.init(nullptr, 101);
    const auto pat = makePAT(0, {{0x1f0, 101}});
    const auto pmt = makePMT(0x1f0, 101, 0x111);
    demuxer.parse(&pat);
    demuxer.parse(&pmt);
    RGYTSPacketSplitter splitter;
    splitter.init(nullptr);
    auto ts = makePackets(188, 1);
    const uint8_t header[] = {0x47, 0x41, 0x11, 0x30, 20, 2, 14};
    const uint8_t pes[] = {0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 5, 0x21, 0, 1, 0, 1};
    std::copy(std::begin(header), std::end(header), ts.begin());
    std::copy(std::begin(pes), std::end(pes), ts.begin() + 7); // private adaptation data
    std::copy(std::begin(pes), std::end(pes), ts.begin() + 25);
    ts[25 + 12] = 1; // the real PTS is 128, the private data encodes zero
    for (const auto expected : {int64_t(128), TIMESTAMP_INVALID_VALUE, TIMESTAMP_INVALID_VALUE}) {
        auto [err, packets] = splitter.split(ts.data(), ts.size());
        if (err != RGY_ERR_NONE || packets.size() != 1) return false;
        const auto result = demuxer.parse(packets[0].get());
        if (std::get<1>(result).pts != expected) return false;
        if (expected == 128) ts[25 + 8] = 4; // PTS does not fit inside the optional header
        else { ts[25 + 8] = 5; ts[25] = 0xff; } // no start code at the payload boundary
    }
    return true;
}

static bool testSyncAfterLongInvalidInput() {
    for (const int unitSize : {188, 192, 204}) {
        RGYTSPacketSplitter splitter;
        splitter.init(nullptr);
        auto packets = makePackets(unitSize, 80);
        std::vector<uint8_t> invalid(64 * 1024, 0);
        size_t received = 0;
        for (int i = 0; i < 128; ++i) {
            auto [err, out] = splitter.split(invalid.data(), invalid.size());
            received += invalid.size();
            if (err != RGY_ERR_NONE || !out.empty() || received - splitter.pos() > 32 * 204) return false;
        }
        // Start the first real packet in the tail of one input block, then finish it in the next.
        constexpr size_t prefix = 70;
        auto [firstErr, first] = splitter.split(packets.data(), prefix);
        if (firstErr != RGY_ERR_NONE || !first.empty()) return false;
        auto [err, rest] = splitter.split(packets.data() + prefix, packets.size() - prefix);
        if (err != RGY_ERR_NONE || rest.size() != 80 || splitter.pos() != int64_t(received + packets.size())) {
            std::fprintf(stderr, "After invalid input: width %d, recovered %zu packets, position %lld\n",
                unitSize, rest.size(), static_cast<long long>(splitter.pos()));
            return false;
        }
        for (size_t i = 0; i < rest.size(); ++i) {
            const auto& bytes = rest[i]->packet;
            if (bytes.size() != size_t(unitSize)
                || !std::equal(bytes.begin(), bytes.end(), packets.begin() + i * unitSize)) return false;
        }
    }
    return true;
}

// 192/204バイトのパケットは、188バイトのTSパケットの後ろに4/16バイトが続く。
// ペイロードは188バイトの位置で終わるため、末尾の追加バイトをペイロードとして読まない。
static bool testExtendedPacketPayload() {
    for (const int unitSize : {192, 204}) {
        const auto extend = [unitSize](RGYTSPacket packet) {
            packet.packet.resize(unitSize, 0x5a);
            return packet;
        };
        const auto pat = extend(makePAT(0, { { 0x1f0, 101 } }));
        const auto pmt = extend(makePMT(0x1f0, 101, 0x111));
        if (pat.payload() != pat.data() + 4) {
            std::fprintf(stderr, "%dバイトのパケットのペイロードの位置が違います\n", unitSize);
            return false;
        }
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, 101);
        demuxer.parse(&pat);
        demuxer.parse(&pmt);
        if (!demuxer.pat() || !demuxer.service() || demuxer.service()->vid.stream.pid != 0x111) {
            std::fprintf(stderr, "%dバイトのパケットのPAT/PMTを読めません\n", unitSize);
            return false;
        }
    }
    RGYTSPacket empty = {};
    empty.packet.resize(188);
    empty.header.payloadSize = 0;
    return empty.payload() == nullptr;
}

static RGYTSPacket makePMTWithPCR(int pmtPid, int service, int pcrPid, int videoPid) {
    return makePSIPacket(pmtPid, 0, makeSection(2, service, 0, {
        static_cast<uint8_t>(0xe0 | (pcrPid >> 8)), static_cast<uint8_t>(pcrPid), 0xf0, 0x00,
        0x02, static_cast<uint8_t>(0xe0 | (videoPid >> 8)), static_cast<uint8_t>(videoPid), 0xf0, 0x00 }));
}

static RGYTSPacket makePCRPacket(int pid, int64_t base) {
    RGYTSPacket packet = {};
    packet.packet.assign(188, 0xff);
    packet.packet[0] = 0x47;
    packet.packet[1] = static_cast<uint8_t>(pid >> 8);
    packet.packet[2] = static_cast<uint8_t>(pid);
    packet.packet[3] = 0x20; // adaptation only
    packet.packet[4] = 183;
    packet.packet[5] = 0x10; // PCR_flag
    packet.packet[6] = static_cast<uint8_t>(base >> 25);
    packet.packet[7] = static_cast<uint8_t>(base >> 17);
    packet.packet[8] = static_cast<uint8_t>(base >> 9);
    packet.packet[9] = static_cast<uint8_t>(base >> 1);
    packet.packet[10] = static_cast<uint8_t>(((base & 1) << 7) | 0x7e);
    packet.packet[11] = 0;
    packet.header.Sync = 0x47;
    packet.header.PID = static_cast<uint16_t>(pid);
    packet.header.adaptation = 2;
    packet.header.adaptionLength = 183;
    return packet;
}

// PCR PIDを複数サービスで共有していても、対象サービスのPCRを追跡する。
// 対象以外のサービスだけが使うPCR PIDでは、対象のPCRを更新しない。
static bool testSharedPCRPid() {
    for (const int target : { 101, 102 }) {
        RGYTSDemuxer demuxer;
        demuxer.init(nullptr, target);
        const auto parse = [&demuxer](const RGYTSPacket& packet) { return demuxer.parse(&packet); };
        parse(makePAT(0, { { 0x1f0, 101 }, { 0x1f1, 102 } }));
        parse(makePMTWithPCR(0x1f0, 101, 0x101, 0x111));
        parse(makePMTWithPCR(0x1f1, 102, 0x101, 0x121));
        const auto expected = demuxer.pcr();
        const auto [err, result] = parse(makePCRPacket(0x101, 900000));
        if (err != RGY_ERR_NONE || result.type != RGYTSPacketType::PCR
            || result.pcr == TIMESTAMP_INVALID_VALUE || demuxer.pcr() != result.pcr || demuxer.pcr() == expected) {
            std::fprintf(stderr, "Shared PCR PID lost the target PCR (service %d): %lld\n", target, (long long)demuxer.pcr());
            return false;
        }
    }
    RGYTSDemuxer demuxer;
    demuxer.init(nullptr, 102);
    const auto parse = [&demuxer](const RGYTSPacket& packet) { return demuxer.parse(&packet); };
    parse(makePAT(0, { { 0x1f0, 101 }, { 0x1f1, 102 } }));
    parse(makePMTWithPCR(0x1f0, 101, 0x101, 0x111));
    parse(makePMTWithPCR(0x1f1, 102, 0x102, 0x121));
    const auto targetPCR = std::get<1>(parse(makePCRPacket(0x102, 900000))).pcr;
    parse(makePCRPacket(0x101, 450000));
    if (targetPCR == TIMESTAMP_INVALID_VALUE || demuxer.pcr() != targetPCR) {
        std::fprintf(stderr, "Non-target PCR overwrote the target PCR: %lld\n", (long long)demuxer.pcr());
        return false;
    }
    return true;
}

int main() {
    if (!testSharedPCRPid()) return 1;
    if (!testExtendedPacketPayload()) return 1;
    if (!testSyncAfterLongInvalidInput()) { std::fprintf(stderr, "Sync buffer grew or failed to recover\n"); return 1; }
    if (!testPESPayloadStart()) { std::fprintf(stderr, "Invalid PES timestamp selection\n"); return 1; }
    if (!testMultiSectionPAT()) { std::fprintf(stderr, "Multi-section PAT selection failed\n"); return 1; }
    if (!testMalformedPMT()) { std::fprintf(stderr, "Malformed PMT replaced valid state\n"); return 1; }
    if (!testPMTProgramNumber()) { std::fprintf(stderr, "PMT service mismatch\n"); return 1; }
    if (!testPMTSectionCompletion()) { std::fprintf(stderr, "PMT section completion was lost\n"); return 1; }
    if (!testSharedPMTPid()) { std::fprintf(stderr, "Shared PMT PID selected the wrong service\n"); return 1; }
    if (!testUnusablePAT()) return 1;
    if (!testTargetServiceChange()) return 1;
    if (!testInitialSync()) return 1;
    for (const int unitSize : {188, 192, 204}) {
        const auto packets = makePackets(unitSize, 80);
        for (const size_t chunkSize : {size_t(1), size_t(187), size_t(1024), packets.size()}) {
            if (!testSplit(packets, packets, unitSize, chunkSize)) return 1;
        }
        // 先頭のごみと、読み込み境界で途切れた再同期先を確認する。
        auto prefixed = packets;
        prefixed.insert(prefixed.begin(), 7, 0);
        for (const size_t chunkSize : {size_t(unitSize), prefixed.size()}) {
            if (!testSplit(prefixed, packets, unitSize, chunkSize)) return 1;
        }
        // 同期確立後の短いごみ、およびパケット幅より長いごみから復帰する。
        for (const int gap : {3, unitSize * 3 + 5}) {
            auto corrupted = packets;
            corrupted.insert(corrupted.begin() + unitSize * 40, gap, 0);
            if (!testSplit(corrupted, packets, unitSize, unitSize * 40)) return 1;
        }
        // 同期バイトが壊れたパケットだけを飛ばし、前後の正常なパケットを保持する。
        auto brokenSync = packets;
        brokenSync[unitSize * 40] = 0;
        auto withoutBroken = packets;
        withoutBroken.erase(withoutBroken.begin() + unitSize * 40, withoutBroken.begin() + unitSize * 41);
        if (!testSplit(brokenSync, withoutBroken, unitSize, unitSize * 40)) return 1;
    }
    return 0;
}
