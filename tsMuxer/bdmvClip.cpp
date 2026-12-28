// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "clipTransport.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <set>

#include <fs/directory.h>
#include <fs/textfile.h>
#include <fs/systemlog.h>

#include "ac3Codec.h"
#include "crc32.h"
#include "muxerManager.h"
#include "outputPid.h"
#include "pesPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace bdmv
{
namespace
{
using Mapping = std::map<int, int>;
using Type = StreamType;

std::pair<string, string> option(const string& token)
{
    const auto pos = token.find('=');
    return {trimStr(token.substr(0, pos)), pos == string::npos ? "" : unquoteStr(trimStr(token.substr(pos + 1)))};
}

bool matches(const string& codec, uint8_t type)
{
    if (codec == "auto")
        return true;
    switch (type)
    {
    case 0x02: return codec == "V_MPEG-2";
    case 0x1b: return codec == "V_MPEG4/ISO/AVC";
    case 0x20: return codec == "V_MPEG4/ISO/MVC";
    case 0x24: return codec == "V_MPEGH/ISO/HEVC";
    case 0xea: return codec == "V_MS/VFW/WVC1";
    case 0x80: return codec == "A_LPCM";
    case 0x83: return codec == "A_AC3" || codec == "A_MLP";
    case 0x81: case 0x84: case 0xa1: return codec == "A_AC3";
    case 0x82: case 0x85: case 0x86: case 0xa2: return codec == "A_DTS";
    case 0x90: return codec == "S_HDMV/PGS";
    case 0x91: return codec == "S_HDMV/IGS";
    case 0x92: return codec == "S_HDMV/TEXTST";
    default: return false;
    }
}

void language(Bytes& coding, Bytes& entry, const string& lang)
{
    if (lang.empty())
        return;
    const size_t offset = coding[0] == 0x90 || coding[0] == 0x91 ? 1 : 2;
    if (coding.size() < offset + 3 || isVideoStreamType(static_cast<Type>(coding[0])) ||
        lang.size() != 3 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyz") != string::npos)
        THROW(ERR_USAGE, "Invalid language for this clip track: " << lang)
    std::copy(lang.begin(), lang.end(), coding.begin() + offset);
    for (size_t i = 5; i + 2 <= entry.size(); i += 2 + entry[i + 1])
        if (entry[i] == 10 && entry[i + 1] >= 4)
            std::copy(lang.begin(), lang.end(), entry.begin() + i + 2);
}

Packet packetize(int pid, int& cc, const Bytes& data, size_t& pos, bool psi = false)
{
    Packet p;
    p.fill(255);
    p[4] = 0x47;
    p[5] = static_cast<uint8_t>((pid >> 8) | (pos ? 0 : 64));
    p[6] = static_cast<uint8_t>(pid);
    p[7] = static_cast<uint8_t>(16 | cc);
    cc = (cc + 1) & 15;
    const auto n = (std::min<size_t>)(184, data.size() - pos);
    size_t off = 8;
    if (!psi && n < 184)
    {
        off = 192 - n;
        p[7] |= 32;
        p[8] = static_cast<uint8_t>(183 - n);
        if (p[8])
            p[9] = 0;
    }
    std::copy_n(data.data() + pos, n, p.data() + off);
    pos += n;
    return p;
}

Bytes newPmt(const Probe& src, const Mapping& pids, const Streams& entries, int pcr)
{
    const size_t start = 12 + (get(src.pmt.data() + 10, 2) & 4095);
    Bytes section(src.pmt.begin(), src.pmt.begin() + start);
    if (pids.count(pcr))
        put(section.data() + 8, 0xe000 | pids.at(pcr), 2);
    for (const auto& [pid, bytes] : entries)
        section.insert(section.end(), bytes.begin(), bytes.end());
    if (section.size() + 4 > 1024)
        THROW(ERR_USAGE, "Selected streams exceed the PMT section size")
    put(section.data() + 1, 0xb000 | static_cast<uint32_t>(section.size() + 1), 2);
    section[5] = static_cast<uint8_t>((section[5] & 0xc1) | ((section[5] + 2) & 62));
    const auto crc = calculateCRC32(section.data(), section.size());
    section.resize(section.size() + 4);
    put(section.data() + section.size() - 4, crc);
    section.insert(section.begin(), 0);  // payload_unit_start pointer
    return section;
}

// Only one PES per added stream is queued. Existing streams never go through
// codec readers, so an access unit can span packets without any rewriting.
class Addition
{
   public:
    Track track;
    Bytes coding, entry;
    int64_t deadline = 0;
    Digest expected;

    Addition(const Track& t, const Info& info) : track(t), start(info.start + t.shift), end(info.end)
    {
        if (!file.open(t.file.c_str(), File::ofRead))
            THROW(ERR_SOURCE, "Cannot open " << t.file)
        coding.resize(21, 0);
        if (t.codec == "S_HDMV/PGS")
            coding[0] = 0x90;
        else if (t.codec == "S_HDMV/IGS")
            coding[0] = 0x91;
        else if (t.codec == "A_AC3")
            coding[0] = 0x81;
        else if (t.codec == "A_DTS")
            coding[0] = 0x82;
        else
            THROW(ERR_USAGE, "Unsupported addition " << t.codec << ". Use SUP, IG PES, AC-3 or DTS core.")
        entry = {coding[0], static_cast<uint8_t>(0xe0 | (t.pid >> 8)), static_cast<uint8_t>(t.pid), 0xf0, 0};
        load();
        if (empty())
            THROW(ERR_SOURCE, "Empty supplemental stream " << t.file)
        language(coding, entry, t.language.empty() ? "und" : t.language);
    }

    bool empty() const { return data.empty(); }
    int64_t earliest() const { return deadline - CLOCK; }

    Packet take(int64_t clock)
    {
        if (clock > deadline)
            THROW(ERR_SOURCE, "Insufficient bandwidth before decode time on added PID " << track.pid)
        auto result = packetize(track.pid, counter, data, pos);
        if (pos == data.size())
            load();
        return result;
    }

   private:
    File file;
    int64_t start, end, time = 0;
    int counter = 0;
    size_t pos = 0;
    Bytes data;
    int layout = -1;

    void read(uint8_t* dst, int count)
    {
        if (count && file.read(dst, count) != count)
            THROW(ERR_SOURCE, "Truncated supplemental stream " << track.file)
    }

    void load()
    {
        data.clear();
        pos = 0;
        uint8_t h[14]{};
        const int n = coding[0] == 0x90 ? 13 : coding[0] == 0x91 ? 9 : 12;
        const int got = file.read(h, n);
        if (!got)
            return;
        if (got != n)
            THROW(ERR_SOURCE, "Short frame header in " << track.file)
        int64_t pts = start + time, dts = pts;
        if (coding[0] == 0x91)
        {
            const int len = get(h + 4, 2) + 6;
            if (get(h) != 0x1bd || !(h[7] & 128) || h[8] < 5 || (h[7] & 64 && h[8] < 10) ||
                len <= 9 + h[8] || h[8] > 175)
                THROW(ERR_SOURCE, "Expected a complete timed IG PES in " << track.file)
            data.resize(len);
            std::copy_n(h, 9, data.begin());
            read(data.data() + 9, len - 9);
            auto* pes = reinterpret_cast<PESPacket*>(data.data());
            pts = pes->getPts();
            dts = h[7] & 64 ? pes->getDts() : pts;
        }
        else if (coding[0] == 0x90)
        {
            if (h[0] != 'P' || h[1] != 'G')
                THROW(ERR_SOURCE, "Expected a SUP segment in " << track.file)
            pts = start + get(h + 2);
            dts = get(h + 6) ? start + get(h + 6) : pts;
            const auto len = get(h + 11, 2);
            const int header = pts == dts ? 14 : 19;
            data.resize(header + 3 + len);
            std::copy_n(h + 10, 3, data.data() + header);
            read(data.data() + header + 3, len);
            data[3] = 0xbd;
            data[8] = static_cast<uint8_t>(header - 9);
        }
        else
        {
            int len = 0, mode = 0, format = 0;
            if (coding[0] == 0x81)
            {
                len = AC3Codec::frameSizeAt(h, h + n);
                if (len < n || h[4] >> 6 || (h[5] >> 3) > 8)
                    THROW(ERR_SOURCE, "Expected 48 kHz AC-3 frames in " << track.file)
                mode = h[6] >> 5;
                format = mode == 1 ? 1 : mode == 2 || !mode ? 3 : 6;
                if (!expected.units)
                {
                    const auto surround = mode == 2 ? (h[6] >> 3) & 3 : 0;
                    entry.insert(entry.end(), {5,4,'A','C','-','3',0x81,4,static_cast<uint8_t>(h[5] >> 3),
                        static_cast<uint8_t>(((h[4] >> 1) << 2) | surround),
                        static_cast<uint8_t>(((h[5] & 7) << 5) | (mode << 1)),0});
                    entry[4] = 12;
                }
                time += 2880;
            }
            else
            {
                if (get(h) != 0x7ffe8001 || ((h[8] >> 2) & 15) != 13)
                    THROW(ERR_SOURCE, "Expected 48 kHz big-endian DTS core frames in " << track.file)
                len = 1 + ((h[5] & 3) << 12) + (h[6] << 4) + (h[7] >> 4);
                const int samples = 32 * (1 + ((h[4] & 1) << 6) + (h[5] >> 2));
                if (len < n || (samples != 512 && samples != 1024 && samples != 2048))
                    THROW(ERR_SOURCE, "Invalid DTS frame in " << track.file)
                mode = ((h[7] & 15) << 2) | (h[8] >> 6);
                format = mode == 0 ? 1 : mode <= 4 ? 3 : 6;
                time += samples * 15 / 8;
            }
            if (layout >= 0 && mode != layout)
                THROW(ERR_SOURCE, "Audio layout changed in " << track.file)
            layout = mode;
            coding[1] = static_cast<uint8_t>(format * 16 + 1);
            data.resize(17 + len);
            data[3] = 0xfd;
            data[7] = 1;
            data[8] = 8;
            data[14] = 1;
            data[15] = 0x81;
            data[16] = 0x71;
            std::copy_n(h, n, data.data() + 17);
            read(data.data() + 17 + n, len - n);
        }
        if (pts < 0 || dts < 0 || dts > pts || pts > end || data.size() > 65541)
            THROW(ERR_USAGE, "Frame outside clip timing or PES capacity in " << track.file << " at PTS " << pts)
        if (coding[0] != 0x91)
        {
            data[2] = 1;
            data[6] = 0x84;
            put(data.data() + 4, static_cast<uint32_t>(data.size() - 6), 2);
            auto* pes = reinterpret_cast<PESPacket*>(data.data());
            if (pts == dts)
                pes->setPts(pts);
            else
                pes->setPtsAndDts(pts, dts);
        }
        deadline = dts * 300;
        const auto header = 9u + data[8];
        expected.headers.add(data.data(), header);
        expected.es.add(data.data() + header, data.size() - header);
        expected.bytes += static_cast<int64_t>(data.size() - header);
        if (!expected.units++)
            expected.first = pts;
        expected.last = pts;
    }
};

class Output
{
   public:
    Output(const string& name, int64_t gap) : minGap(gap)
    {
        if (!file.open(name.c_str(), File::ofWrite))
            THROW(ERR_OUTPUT, "Cannot create " << name)
        buffer.reserve(4096);
    }

    void add(const Packet& p)
    {
        if (count == UINT32_MAX)
            THROW(ERR_OUTPUT, "Too many M2TS packets for CLPI")
        buffer.push_back(p);
        ++count;
        if (buffer.size() == 4096)
            flush();
    }

    void finish(uint32_t ats)
    {
        Packet pad;
        pad.fill(255);
        pad[4] = 0x47;
        pad[5] = 0x1f;
        pad[7] = 0x10;
        while (count % 32)
        {
            ats = (ats & ~ATS_MASK) | ((ats + static_cast<uint32_t>(minGap)) & ATS_MASK);
            put(pad.data(), ats);
            add(pad);
        }
        flush();
        if (!file.close())
            THROW(ERR_OUTPUT, "Cannot close output clip")
    }

    uint32_t count = 0;
    int64_t minGap;

   private:
    File file;
    vector<Packet> buffer;
    void flush()
    {
        const auto n = static_cast<uint32_t>(buffer.size() * 192);
        if (n && file.write(reinterpret_cast<const uint8_t*>(buffer.data()), n) != static_cast<int>(n))
            THROW(ERR_OUTPUT, "Cannot write output clip")
        buffer.clear();
    }
};

void save(const string& path, const uint8_t* data, size_t n)
{
    File file;
    if (!file.open(path.c_str(), File::ofWrite) || file.write(data, static_cast<uint32_t>(n)) != static_cast<int>(n) ||
        !file.close())
        THROW(ERR_OUTPUT, "Cannot write " << path)
}

struct Plan
{
    Mapping mapping;
    Streams streams, entries;
    vector<std::unique_ptr<Addition>> additions;
    Digests reference;
    Bytes pmt;
    std::deque<Packet> tables;
    int cc = 0;

    Plan(const Job& job, const Info& info, const Probe& probe)
    {
        OutputPids ids;
        std::map<int, Track> selected;
        if (job.all)
            for (const auto& [pid, bytes] : info.streams)
                selected[pid] = {"auto", job.source, "", pid, pid, 0};
        std::set<int> specified;
        for (const auto& t : job.tracks)
        {
            if (t.source)
            {
                if (t.file != job.source || !specified.insert(t.source).second)
                    THROW(ERR_USAGE, "Specify each source PID once from a single M2TS")
                if (!info.streams.count(t.source) || !matches(t.codec, info.streams.at(t.source).front()))
                    THROW(ERR_USAGE, "Requested codec or source PID is absent from CLPI: " << t.source)
                selected[t.source] = t;
            }
        }
        for (const auto& [pid, t] : selected)
        {
            const int dest = t.pid ? t.pid : pid;
            ids.reserve(pid, dest);
            if ((dest != pid && !OutputPids::validGroup(pid, dest, info.uhd)) || dest == info.pmt)
                THROW(ERR_USAGE, "Invalid Blu-ray PID mapping " << pid << " -> " << dest)
            mapping[pid] = dest;
            reference[dest];
            auto& entry = entries[dest] = probe.entries.at(pid);
            put(entry.data() + 1, 0xe000 | dest, 2);
            auto& coding = streams[dest] = info.streams.at(pid);
            language(coding, entry, t.language);
        }
        if (info.streams.count(info.pcr) && !mapping.count(info.pcr))
            THROW(ERR_USAGE, "Cannot remove the PCR carrier")
        for (const auto& [pid, index] : info.indexes)
            if (index.type == 1 && pid == 0x1011 && !mapping.count(pid))
                THROW(ERR_USAGE, "Cannot remove the indexed main video")
        int id = 8192;
        for (const auto& t : job.tracks)
            if (!t.source && t.pid)
                ids.reserve(++id, t.pid);
        int reserved = 8192;
        for (auto t : job.tracks)
        {
            if (t.source)
                continue;
            const int first = t.codec == "S_HDMV/PGS" ? (info.uhd ? 0x12a0 : 0x1200)
                            : t.codec == "S_HDMV/IGS" ? 0x1400 : 0x1100;
            t.pid = ids.assign(t.pid ? ++reserved : ++id, first, true, info.uhd);
            if (t.pid == info.pmt || t.pid == info.pcr)
                THROW(ERR_USAGE, "Added stream conflicts with the program clock or map")
            auto& extra = additions.emplace_back(std::make_unique<Addition>(t, info));
            entries[t.pid] = extra->entry;
            streams[t.pid] = extra->coding;
        }
        if (job.exportIg && std::none_of(mapping.begin(), mapping.end(), [&](const auto& pair)
            { return info.streams.at(pair.first).front() == 0x91; }))
            THROW(ERR_USAGE, "--export-ig requires a selected IG stream in the input clip")
        if (streams.empty())
            THROW(ERR_USAGE, "An output clip needs at least one stream")
        if (entries != probe.entries || (mapping.count(info.pcr) && mapping.at(info.pcr) != info.pcr))
            pmt = newPmt(probe, mapping, entries, info.pcr);
    }

    bool take(int64_t clock, Packet& out, bool ready)
    {
        if (!tables.empty())
        {
            out = tables.front();
            tables.pop_front();
            return true;
        }
        if (!ready)
            return false;
        Addition* best = nullptr;
        for (auto& a : additions)
            if (!a->empty() && a->earliest() <= clock && (!best || a->deadline < best->deadline))
                best = a.get();
        if (!best)
            return false;
        out = best->take(clock);
        return true;
    }
};

void rewrite(const Job& job, Info& info, const Probe& probe, Plan& plan, const string& base, Value& report)
{
    Input source(job.source, info.count);
    const int rate = info.rateLimit(job.profile);
    if (info.rate * 8LL > rate)
        THROW(ERR_SOURCE, "Input CLPI recording rate exceeds the selected profile")
    Output output(base + ".m2ts", (LINK + rate - 1) / rate);
    std::map<uint32_t, vector<Point*>> positions;
    for (auto& [pid, index] : info.indexes)
        if (plan.mapping.count(pid))
            for (auto& p : index.points)
                positions[p.spn].push_back(&p);
    auto key = positions.begin();
    std::map<int, std::unique_ptr<File>> menus;
    if (job.exportIg)
        for (const auto& [pid, dest] : plan.mapping)
            if (info.streams.at(pid).front() == 0x91)
            {
                const auto path = base + "." + std::to_string(dest) + ".ig.pes";
                auto& file = menus[pid] = std::make_unique<File>();
                if (!file->open(path.c_str(), File::ofWrite))
                    THROW(ERR_OUTPUT, "Cannot write " << path)
            }
    Psi original;
    uint32_t previous = 0;
    int64_t clock = probe.origin;
    int64_t lastPcr = -1, lastPcrClock = 0;
    int pcrCounter = 0;
    int64_t reused = 0, inserted = 0;
    for (uint32_t i = 0; i < info.count; ++i)
    {
        const auto& packet = source.read();
        const auto ats = get(packet.data());
        const auto next = clock + (i ? (ats - previous) & ATS_MASK : 0);
        const auto prefix = ats & ~ATS_MASK;
        if (i && (next - clock > CLOCK / 10 || next - clock < LINK / rate))
            THROW(ERR_SOURCE, "Source ATS or rate violation at SPN " << i)
        // Use only real holes in the arrival schedule. Never move a source
        // packet's ATS, PCR or PES timestamp to make room for new data.
        for (int64_t at = clock + output.minGap; at + output.minGap <= next; at += output.minGap)
        {
            Packet added;
            if (!plan.take(at, added, lastPcr >= 0))
                break;
            put(added.data(), prefix | ((previous + static_cast<uint32_t>(at - clock)) & ATS_MASK));
            output.add(added);
            ++inserted;
        }
        previous = ats;
        clock = next;
        if (key != positions.end() && key->first == i)
        {
            for (auto* point : key->second)
                point->spn = output.count;
            ++key;
        }
        Header h(packet);
        if (h.pid == info.pcr)
        {
            pcrCounter = h.cc;
            if (h.pcr >= 0)
            {
                lastPcr = h.pcr;
                lastPcrClock = clock;
            }
        }
        if (h.pid == info.pmt)
        {
            if (original.feed(h) && original.data != probe.pmt)
                THROW(ERR_SOURCE, "Source program map changed at SPN " << i)
            if (!plan.pmt.empty() && h.start)
            {
                if (!plan.tables.empty())
                    THROW(ERR_SOURCE, "Insufficient capacity for the program map")
                for (size_t pos = 0; pos < plan.pmt.size();)
                    plan.tables.push_back(packetize(info.pmt, plan.cc, plan.pmt, pos, true));
            }
        }
        auto route = plan.mapping.find(h.pid);
        if (route != plan.mapping.end())
        {
            auto& digest = plan.reference.at(route->second);
            if (h.length)
            {
                if (auto menu = menus.find(h.pid); menu != menus.end())
                {
                    size_t n = h.length;
                    if (h.start)
                    {
                        const auto len = Pes(h).size;
                        if (len < 0)
                            THROW(ERR_SOURCE, "Cannot export unbounded IG PES")
                        n = (std::min)(n, static_cast<size_t>(len + 9 + h.payload[8]));
                    }
                    else
                        n = (std::min)(n, static_cast<size_t>(digest.remaining));
                    if (n && menu->second->write(h.payload, static_cast<uint32_t>(n)) != static_cast<int>(n))
                        THROW(ERR_OUTPUT, "Cannot export IG PES")
                }
                digest.add(h);
            }
            auto out = packet;
            put(out.data() + 5, (get(out.data() + 5, 2) & 0xe000) | route->second, 2);
            output.add(out);
        }
        else if (h.pid == NUL_PID || info.streams.count(h.pid) || (h.pid == info.pmt && !plan.pmt.empty()))
        {
            Packet out;
            if (!plan.take(clock, out, lastPcr >= 0))
            {
                if (h.pid == NUL_PID)
                {
                    output.add(packet);
                    continue;
                }
                out.fill(255);
                out[4] = 0x47;
                out[5] = 31;
                out[7] = 16;
            }
            else if (h.pid != info.pmt)
                ++reused;
            put(out.data(), ats);
            output.add(out);
        }
        else
            output.add(packet);
    }
    for (auto& [pid, menu] : menus)
        if (!menu->close())
            THROW(ERR_OUTPUT, "Cannot close IG PES output")
    if (!plan.tables.empty())
        THROW(ERR_SOURCE, "Insufficient capacity for the final output PMT")
    // A replacement table must be complete. An unchanged PMT is checked
    // once during read-back, including any partial final repeat.
    if (!plan.pmt.empty())
        original.checkPmtEnd(probe.pmt, report);
    // The last source packet can arrive more than one second before OUT.
    // Continue the arrival clock for pending PES, keeping the one-second
    // queue window and the same decode deadlines as in the source loop.
    const int pcrPid = plan.mapping.count(info.pcr) ? plan.mapping.at(info.pcr) : info.pcr;
    for (;;)
    {
        int64_t earliest = INT64_MAX;
        for (const auto& a : plan.additions)
            if (!a->empty())
                earliest = (std::min)(earliest, a->earliest());
        if (earliest == INT64_MAX)
            break;
        if (lastPcr < 0)
            THROW(ERR_SOURCE, "Missing PCR for supplemental data")
        auto at = (std::max)(clock + output.minGap, earliest);
        Packet packet;
        if (at - lastPcrClock >= CLOCK / 20)
        {
            // Adaptation-only packets retain the last continuity counter.
            at = (std::max)(clock + output.minGap, lastPcrClock + CLOCK / 20);
            lastPcr += at - lastPcrClock;
            lastPcrClock = at;
            packet.fill(255);
            packet[4] = 0x47;
            put(packet.data() + 5, pcrPid, 2);
            packet[7] = static_cast<uint8_t>(0x20 | pcrCounter);
            packet[8] = 183;
            packet[9] = 0x10;
            put(packet.data() + 10, static_cast<uint32_t>(lastPcr / 600));
            put(packet.data() + 14, static_cast<uint32_t>(((lastPcr / 300 & 1) << 15) | 0x7e00 | (lastPcr % 300)), 2);
        }
        else if (!plan.take(at, packet, true))
            THROW(ERR_SOURCE, "Cannot schedule supplemental data")
        previous = (previous & ~ATS_MASK) | ((previous + static_cast<uint32_t>(at - clock)) & ATS_MASK);
        put(packet.data(), previous);
        output.add(packet);
        ++inserted;
        clock = at;
    }
    for (const auto& a : plan.additions)
        plan.reference[a->track.pid] = a->expected;
    output.finish(previous);
    auto data = info.encode(plan.mapping, plan.streams, output.count, rate);
    save(base + ".clpi", data.data(), data.size());
    report.number("insertedPackets", inserted).number("reusedSlots", reused)
        .number("alignmentPackets", output.count - info.count - inserted);
}
}  // namespace

bool parse(const string& meta, Job& job)
{
    TextFile file(meta.c_str(), File::ofRead);
    string line;
    vector<std::pair<string, string>> opts;
    vector<vector<string>> tracks;
    bool enabled = false;
    for (file.readLine(line); !line.empty(); file.readLine(line))
    {
        line = trimStr(line);
        if (line.empty() || line[0] == '#')
            continue;
        if (strStartWith(line, "MUXOPT"))
        {
            for (const auto& token : splitQuotedStr(MuxerManager::muxOptLine(line).c_str(), ' '))
            {
                auto [key, value] = option(token);
                if (key.empty() || key == "MUXOPT")
                    continue;
                enabled |= key == "--bdmv-clip";
                opts.emplace_back(key, value);
            }
        }
        else
            tracks.emplace_back(splitQuotedStr(line.c_str(), ','));
    }
    if (!enabled)
    {
        for (const auto& [k, v] : opts)
            if (k == "--preserve-es" || k == "--clip-info" || k == "--source-clip" || k == "--export-ig" ||
                k == "--clip-profile" || k == "--clip-buffers")
                THROW(ERR_USAGE, k << " requires --bdmv-clip")
        return false;
    }
    std::set<string> seen;
    for (const auto& [k, v] : opts)
    {
        if (!seen.insert(k).second)
            THROW(ERR_USAGE, "Duplicate clip option " << k)
        if (k == "--source-clip" && !v.empty())
        {
            job.source = v;
            job.all = true;
        }
        else if (k == "--clip-info" && !v.empty())
            job.info = v;
        else if (k == "--clip-profile" && !v.empty())
            job.profile = v;
        else if (k == "--clip-buffers" && !v.empty())
            job.buffers = v;
        else if (k == "--export-ig" && v.empty())
            job.exportIg = true;
        else if (!v.empty() || (k != "--bdmv-clip" && k != "--keep-source-pids" && k != "--preserve-es"))
            THROW(ERR_USAGE, "Incompatible or invalid option for preserved BDMV clip: " << k)
    }
    for (const auto& fields : tracks)
    {
        if (fields.size() < 2)
            THROW(ERR_USAGE, "A clip track needs a codec and file")
        auto& track = job.tracks.emplace_back();
        track.codec = trimStr(fields[0]);
        track.file = unquoteStr(trimStr(fields[1]));
        seen.clear();
        for (size_t i = 2; i < fields.size(); ++i)
        {
            auto [key, value] = option(fields[i]);
            if (!seen.insert(key).second || value.empty())
                THROW(ERR_USAGE, "Duplicate or empty clip track option " << key)
            if (key == "track")
                track.source = OutputPids::parse(value);
            else if (key == "output-pid")
                track.pid = OutputPids::parse(value);
            else if (key == "lang")
                track.language = strToLowerCase(value);
            else if (key == "timeshift")
            {
                const auto shift = parseTimeshiftToMs(value);
                if (shift < -86400000 || shift > 86400000)
                    THROW(ERR_USAGE, "Clip timeshift outside one day")
                track.shift = shift * 90;
            }
            else
                THROW(ERR_USAGE, "Cannot preserve a clip with track option " << key)
        }
        if (track.source && job.source.empty())
            job.source = track.file;
        if (track.shift && (track.source || track.codec == "S_HDMV/IGS"))
            THROW(ERR_USAGE, "Cannot retime preserved PES")
        if (!track.source && strToLowerCase(extractFileExt(track.file)) == "m2ts")
            THROW(ERR_USAGE, "An M2TS track requires track=PID")
    }
    if (strToLowerCase(extractFileExt(job.source)) != "m2ts")
        THROW(ERR_USAGE, "Use one numbered M2TS with track= or --source-clip=<file.m2ts>")
    const auto stem = extractFileName(job.source);
    if (stem.size() != 5 || stem.find_first_not_of("0123456789") != string::npos)
        THROW(ERR_USAGE, "A Blu-ray clip needs a five-digit file name")
    if (job.info.empty())
        job.info = infoPath(job.source);
    return true;
}

void write(const Job& job, const string& directory)
{
    Info info(job.info);
    Probe probe(job.source, info);
    Plan plan(job, info, probe);
    const auto name = extractFileName(job.source);
    const auto base = closeDirPath(directory) + name;
    Value report;
    report.number("format", 1).text("source", job.source).text("sourceInfo", job.info)
        .text("media", name + ".m2ts").text("clipInfo", name + ".clpi")
        .number("sourcePackets", info.count).number("sourceStartPts", info.start).number("sourceEndPts", info.end);
    for (const auto& [pid, coding] : info.streams)
    {
        auto& route = report.list("mapping").addObject();
        route.number("sourcePid", pid);
        if (plan.mapping.count(pid))
        {
            const int output = plan.mapping.at(pid);
            route.number("outputPid", output);
            if (job.exportIg && coding.front() == 0x91)
                route.text("igPes", name + "." + std::to_string(output) + ".ig.pes");
        }
        else
            route.nullValue("outputPid");
    }
    for (const auto& a : plan.additions)
        report.list("mapping").addObject().nullValue("sourcePid").number("outputPid", a->track.pid)
            .text("file", a->track.file).number("shift", a->track.shift);
    rewrite(job, info, probe, plan, base, report);
    // A scan keeps lengths, not the output packets needed for the verification report.
    if (dryRun::enabled())
        return;
    Info written(base + ".clpi");
    if (written.start != info.start || written.end != info.end || written.streams != plan.streams)
        THROW(ERR_OUTPUT, "CLPI timing or program information changed during write")
    verify(base + ".m2ts", written, job.profile, true, report, job.buffers, &plan.reference);
    if (report.has("warnings"))
        LTRACE(LT_WARN, 2, "Warning: clip verification reported warnings. See " << name << ".json.");
    report.text("status", report.has("warnings") ? "warning" : "success");
    string json;
    report.write(json, 0);
    save(base + ".json", reinterpret_cast<const uint8_t*>(json.data()), json.size());
}
}  // namespace bdmv
