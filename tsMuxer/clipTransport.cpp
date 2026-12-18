// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "clipTransport.h"

#include <algorithm>
#include <cstring>
#include <charconv>
#include <iostream>
#include <set>

#include "ac3Codec.h"
#include "crc32.h"
#include "pesPacket.h"
#include "tsPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace bdmv
{
Input::Input(const string& name, uint32_t count) : buffer(4096)
{
    int64_t size = 0;
    if (!file.open(name.c_str(), File::ofRead) || !file.size(&size))
        THROW(ERR_SOURCE, "Cannot open " << name)
    if (!size || size % 6144)
        THROW(ERR_SOURCE, "M2TS size is not aligned to 6144 bytes in " << name)
    if (size != count * 192LL)
        THROW(ERR_SOURCE, "CLPI source packet count does not match " << name)
}

const Packet& Input::read()
{
    if (pos == valid)
    {
        if (stopSignal())
            THROW(ERR_COMMON, "Clip processing stopped")
        const int bytes = file.read(reinterpret_cast<uint8_t*>(buffer.data()), static_cast<uint32_t>(buffer.size() * 192));
        if (bytes <= 0 || bytes % 192)
            THROW(ERR_SOURCE, "Incomplete M2TS source packet")
        pos = 0;
        valid = bytes / 192;
    }
    return buffer[pos++];
}

Header::Header(const Packet& p)
{
    pid = get(p.data() + 5, 2) & 8191;
    cc = p[7] & 15;
    start = (p[5] & 64) != 0;
    if (p[4] != 0x47 || (p[5] & 128) || (p[7] & 0xc0) || !(p[7] & 48))
        THROW(ERR_SOURCE, "Damaged or scrambled transport packet on PID " << pid)
    size_t off = 8;
    if (p[7] & 32)
    {
        off += 1 + p[8];
        if (p[8] && (p[9] & 16))
        {
            const auto ext = get(p.data() + 14, 2) & 511;
            if (p[8] < 7 || ext > 299)
                THROW(ERR_SOURCE, "Invalid PCR on PID " << pid)
            pcr = (get(p.data() + 10) * 2LL + (p[14] >> 7)) * 300 + ext;
        }
    }
    if (off > 192 || ((p[7] & 16) && off == 192))
        THROW(ERR_SOURCE, "Invalid adaptation field on PID " << pid)
    payload = p.data() + off;
    length = p[7] & 16 ? 192 - off : 0;
}

Pes::Pes(const Header& h)
{
    const auto* x = h.payload;
    if (!h.start || h.length < 9 || get(x, 3) != 1)
        THROW(ERR_SOURCE, "Missing PES header on PID " << h.pid)
    header = 9 + x[8];
    size = get(x + 4, 2);
    if (header > static_cast<int>(h.length) || (size && size + 6 < header) ||
        ((x[7] & 128) && header < 14) || ((x[7] & 64) && header < 19))
        THROW(ERR_SOURCE, "Invalid PES length on PID " << h.pid)
    size = size ? size + 6 - header : -1;
    if ((x[7] & 0xc0) == 0x40 ||
        ((x[7] & 128) && !(x[9] & x[11] & x[13] & 1)) ||
        ((x[7] & 64) && !(x[14] & x[16] & x[18] & 1)))
        THROW(ERR_SOURCE, "Invalid PES timestamp markers on PID " << h.pid)
    if (x[7] & 128)
    {
        auto* pes = reinterpret_cast<PESPacket*>(const_cast<uint8_t*>(x));
        pts = pes->getPts();
        dts = (x[7] & 64) ? pes->getDts() : pts;
    }
    int end = header;
    while (end > 14 && x[end - 1] == 255)
        --end;
    if (x[3] == 0xfd && (x[7] & 1) && end >= 17 && x[end - 2] == 0x81)
        id = x[end - 1];
}

bool Psi::feed(const Header& h)
{
    if (!h.length)
        return false;
    const auto* x = h.payload;
    size_t len = h.length;
    if (h.start)
    {
        if (need || 4u + *x > len)
            THROW(ERR_SOURCE, "Invalid PSI pointer or truncated section on PID " << h.pid)
        len -= 1 + *x;
        x += 1 + *x;
        data.clear();
        need = 3 + (get(x + 1, 2) & 4095);
        if (need < 12 || need > 1024)
            THROW(ERR_SOURCE, "Invalid PSI section on PID " << h.pid)
    }
    else if (!need)
        THROW(ERR_SOURCE, "Orphan PSI continuation on PID " << h.pid)
    const auto n = (std::min)(len, need);
    data.insert(data.end(), x, x + n);
    need -= n;
    if (need)
        return false;
    if (calculateCRC32(data.data(), data.size()) || data[6] || data[7] || !(data[5] & 1))
        THROW(ERR_SOURCE, "Invalid PSI CRC or unsupported multi-section table on PID " << h.pid)
    return true;
}

void Psi::checkPmtEnd(const Bytes& complete, Value& report) const
{
    if (!need)
        return;
    // At a clip cut the last repetition can lack its continuation packets.
    // Require the fixed PMT header and an exact prefix of the CRC-checked map.
    if (data.size() < 12 || data.size() + need != complete.size() ||
        !std::equal(data.begin(), data.end(), complete.begin()))
        THROW(ERR_SOURCE, "Incomplete or changed PMT at end of clip")
    report.object("incompletePmtRepeat").number("receivedBytes", data.size()).number("sectionBytes", complete.size());
    report.list("warnings").addText("Incomplete final PMT repeat");
}

Probe::Probe(const string& path, const Info& info)
{
    Input source(path, info.count);
    Psi pa, pm;
    int64_t ticks = 0;
    uint32_t previous = 0;
    origin = -1;
    for (uint32_t i = 0; i < (std::min)(info.count, 65536u); ++i)
    {
        const auto& packet = source.read();
        Header h(packet);
        const auto ats = get(packet.data()) & ATS_MASK;
        if (i)
            ticks += (ats - previous) & ATS_MASK;
        previous = ats;
        if (h.pid == info.pcr && h.pcr >= 0 && origin == -1)
            origin = h.pcr - ticks;
        if (h.pid == 0 && pa.feed(h))
            pat = pa.data;
        if (h.pid == info.pmt && pm.feed(h))
            pmt = pm.data;
        if (!pat.empty() && !pmt.empty() && origin != -1)
            break;
    }
    if (pat.empty() || pat[0] || pmt.size() < 16 || pmt[0] != 2 || origin == -1)
        THROW(ERR_SOURCE, "Missing PAT, PMT or PCR for the CLPI program")
    bool found = false;
    for (size_t i = 8; i + 8 <= pat.size(); i += 4)
        if (get(pat.data() + i, 2) == get(pmt.data() + 3, 2) &&
            (get(pat.data() + i + 2, 2) & 8191) == static_cast<unsigned>(info.pmt))
            found = true;
    if (!found || (get(pmt.data() + 8, 2) & 8191) != static_cast<unsigned>(info.pcr))
        THROW(ERR_SOURCE, "PAT, PMT or CLPI clock PID mismatch")
    const size_t end = pmt.size() - 4;
    size_t pos = 12 + (get(pmt.data() + 10, 2) & 4095);
    if (pos > end)
        THROW(ERR_SOURCE, "Invalid PMT descriptor length")
    while (pos < end)
    {
        if (end - pos < 5)
            THROW(ERR_SOURCE, "Incomplete PMT stream entry")
        const auto* x = pmt.data() + pos;
        const int pid = get(x + 1, 2) & 8191;
        const auto n = 5 + (get(x + 3, 2) & 4095);
        if (pos + n > end || entries.count(pid) || !info.streams.count(pid) || info.streams.at(pid)[0] != x[0])
            THROW(ERR_SOURCE, "PMT and CLPI stream mismatch on PID " << pid)
        for (size_t j = 5; j < n; )
        {
            if (j + 2 > n || j + 2 + x[j + 1] > n)
                THROW(ERR_SOURCE, "Truncated PMT descriptor on PID " << pid)
            j += 2 + x[j + 1];
        }
        entries[pid] = Bytes(x, x + n);
        pos += n;
    }
    if (entries.size() != info.streams.size())
        THROW(ERR_SOURCE, "Missing CLPI stream in PMT")
}

void Digest::add(const Header& h)
{
    const auto* p = h.payload;
    size_t n = h.length;
    if (h.start)
    {
        if (remaining > 0)
            THROW(ERR_SOURCE, "Truncated PES on PID " << h.pid)
        const Pes pes(h);
        headers.add(p, pes.header);
        p += pes.header;
        n -= pes.header;
        remaining = pes.size;
        if (pes.pts >= 0)
        {
            if (first < 0)
                first = pes.pts;
            last = pes.pts;
        }
        ++units;
        core |= pes.id == 0x76 && n >= 2 && get(p, 2) == 0x0b77;
        lossless |= pes.id == 0x72;
    }
    if (remaining >= 0)
    {
        n = (std::min)(n, static_cast<size_t>(remaining));
        remaining -= static_cast<int>(n);
    }
    if (n)
        es.add(p, n);
    bytes += n;
}

namespace
{
struct TrackCheck
{
    Digest digest;
    int64_t deadline = -1, outstanding = 0, peak = 0, late = 0, worst = 0;
    uint32_t packets = 0;
    std::map<int64_t, int64_t> queue;
    int64_t fragments = 0;

    // Estimate elementary bytes waiting for removal at the PES decoding time.
    // A stream with no DTS uses PTS. This is a scheduling check, not an HRD decoder.
    void account(const Header& h, int64_t clock, uint8_t type)
    {
        const auto before = digest.bytes;
        digest.add(h);
        if (h.start)
        {
            const Pes pes(h);
            deadline = pes.dts < 0 ? -1 : pes.dts * 300;
            // A shortened PES may still be structurally complete. Preserve it,
            // but report a known frame length that exceeds its declared payload.
            const auto* x = h.payload + pes.header;
            const auto n = h.length - pes.header;
            if (pes.size > 0 && (type == 0x81 || type == 0x84 || (type == 0x83 && pes.id == 0x76)))
                fragments += AC3Codec::frameSizeAt(x, x + n) > pes.size;
            if (pes.size > 0 && (type == 0x82 || type == 0x85 || type == 0x86) && n >= 8 && get(x) == 0x7ffe8001)
                fragments += 1 + ((x[5] & 3) << 12) + (x[6] << 4) + (x[7] >> 4) > pes.size;
        }
        if (deadline < 0)
            return;
        while (!queue.empty() && queue.begin()->first <= clock)
        {
            outstanding -= queue.begin()->second;
            queue.erase(queue.begin());
        }
        if (clock > deadline)
        {
            ++late;
            worst = (std::max)(worst, clock - deadline);
            return;
        }
        if (queue.size() > 65536)
            THROW(ERR_SOURCE, "Unbounded decoder queue on PID " << h.pid)
        const auto n = digest.bytes - before;
        queue[deadline] += n;
        outstanding += n;
        peak = (std::max)(peak, outstanding);
    }
};
}  // namespace

void verify(const string& path, const Info& info, const string& profile, bool deep, Value& report,
            const string& buffers, const Digests* expected)
{
    int64_t limits[3]{};
    if (!buffers.empty())
    {
        const auto values = splitStr(buffers.c_str(), ',');
        if (!deep || values.size() != 3)
            THROW(ERR_USAGE, "--clip-buffers requires a deep check and three byte limits for video,audio,graphics")
        for (int i = 0; i < 3; ++i)
        {
            const auto& text = values[i];
            const auto end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, limits[i]);
            if (result.ec != std::errc() || result.ptr != end || limits[i] < 0)
                THROW(ERR_USAGE, "Invalid clip buffer limit " << text)
        }
    }
    Probe probe(path, info);
    Input source(path, info.count);
    const int limit = info.rateLimit(profile);
    const auto gap = LINK / limit;  // ATS quantization permits the floor of one ideal interval
    if (info.rate * 8LL > limit)
        THROW(ERR_SOURCE, "CLPI recording rate exceeds the selected profile")
    report.number("packetCount", info.count).number("startPts", info.start).number("endPts", info.end)
        .number("rateLimit", limit).number("recordingRate", info.rate * 8LL).flag("deep", deep)
        .number("pmtPid", info.pmt).number("pcrPid", info.pcr);
    std::map<int, TrackCheck> checks;
    std::map<int, size_t> next;
    for (const auto& [pid, coding] : info.streams)
        checks.try_emplace(pid);
    std::array<int, 8192> counters;
    counters.fill(-1);
    Psi pat, pmt;
    uint32_t previous = 0;
    int64_t lastPcr = -1, lastClock = -1, maxInterval = 0, minGap = INT64_MAX;
    int64_t clock = probe.origin;
    size_t points = 0;
    for (uint32_t i = 0; i < info.count; ++i)
    {
        const auto& packet = source.read();
        const Header h(packet);
        const auto ats = get(packet.data()) & ATS_MASK;
        if (i)
        {
            const auto delta = (ats - previous) & ATS_MASK;
            if (delta < gap || delta > CLOCK / 10)
                THROW(ERR_SOURCE, "ATS order or mux rate violation at SPN " << i << ", gap " << delta)
            minGap = (std::min<int64_t>)(minGap, delta);
            clock += delta;
        }
        previous = ats;
        if (h.pcr >= 0)
        {
            const auto interval = h.pcr - lastPcr;
            if (h.pid != info.pcr || (lastPcr >= 0 && (interval <= 0 || interval > CLOCK / 10 ||
                                                       std::abs(interval - (clock - lastClock)) > 2700)))
                THROW(ERR_SOURCE, "PCR PID, interval or ATS drift violation at SPN " << i)
            if (lastPcr >= 0)
                maxInterval = (std::max)(maxInterval, interval);
            lastPcr = h.pcr;
            lastClock = clock;
        }
        if (clock - (lastClock < 0 ? probe.origin : lastClock) > CLOCK / 10)
            THROW(ERR_SOURCE, "PCR missing for more than 100 ms at SPN " << i)
        if (!h.length || h.pid == NUL_PID)
            continue;
        int& counter = counters[h.pid];
        if (counter >= 0 && ((counter + 1) & 15) != h.cc && !((packet[7] & 32) && packet[8] && (packet[9] & 128)))
            THROW(ERR_SOURCE, "Continuity error on PID " << h.pid << " at SPN " << i)
        counter = h.cc;
        if (!h.pid || h.pid == info.pmt)
        {
            auto& section = h.pid ? pmt : pat;
            if (section.feed(h) && section.data != (h.pid ? probe.pmt : probe.pat))
                THROW(ERR_SOURCE, "Program table changed at SPN " << i)
            continue;
        }
        if (h.pid == 31)
            continue;
        const auto it = checks.find(h.pid);
        if (it == checks.end())
            THROW(ERR_SOURCE, "Undeclared stream PID " << h.pid << " at SPN " << i)
        auto& stat = it->second;
        ++stat.packets;
        if (const auto entry = info.indexes.find(h.pid); entry != info.indexes.end())
        {
            const auto& index = entry->second;
            auto& n = next[h.pid];
            if (n < index.points.size() && index.points[n].spn == i)
            {
                if (!h.start || (Pes(h).pts & ~int64_t(511)) != index.points[n].pts)
                    THROW(ERR_SOURCE, "EP_map PES or PTS mismatch at SPN " << i << " on PID " << h.pid)
                ++n;
                ++points;
            }
        }
        if (deep)
            stat.account(h, clock, info.streams.at(h.pid).front());
    }
    if (pat.need)
        THROW(ERR_SOURCE, "Incomplete PAT at end of clip")
    pmt.checkPmtEnd(probe.pmt, report);
    for (const auto& [pid, index] : info.indexes)
        if (next[pid] != index.points.size())
            THROW(ERR_SOURCE, "EP_map entry points to the wrong packet on PID " << pid)
    report.number("entryPoints", points).number("minAtsGap27MHz", minGap)
        .number("maxPcrInterval27MHz", maxInterval).number("peakTransportBps", LINK / minGap);
    for (auto& [pid, stat] : checks)
    {
        const auto type = info.streams.at(pid).front();
        auto& t = report.list("tracks").addObject();
        t.number("pid", pid).number("codingType", type).number("packets", stat.packets);
        if (!stat.packets)
        {
            if (type != 0x90 && type != 0x91 && type != 0x92)
                THROW(ERR_SOURCE, "No payload for declared PID " << pid)
            report.list("warnings").addText("Empty graphics PID " + std::to_string(pid));
        }
        if (!deep)
            continue;
        const auto& d = stat.digest;
        if (d.remaining > 0)
            THROW(ERR_SOURCE, "Incomplete final PES on PID " << pid)
        const auto hash = d.es.digest(), headers = d.headers.digest();
        t.number("firstPts", d.first).number("lastPts", d.last).number("pesCount", d.units)
            .number("esBytes", d.bytes).text("sha256", hash).text("pesHeadersSha256", headers)
            .number("peakQueuedBytes", stat.peak)
            .number("latePackets", stat.late).number("maxLateness27MHz", stat.worst);
        if (expected)
        {
            const auto& ref = expected->at(pid);
            if (ref.es.digest() != hash || ref.headers.digest() != headers || ref.units != d.units || ref.bytes != d.bytes ||
                ref.first != d.first || ref.last != d.last)
                THROW(ERR_SOURCE, "Elementary stream or timestamp mismatch on PID " << pid)
            t.flag("verified", true);
        }
        if (type == 0x83)
        {
            t.flag("hasAc3Core", d.core);
            if (!d.core || !d.lossless)
                THROW(ERR_SOURCE, "Missing TrueHD or AC-3 companion on PID " << pid)
        }
        if (stat.late)
            report.list("warnings").addText("Late payload on PID " + std::to_string(pid));
        if (stat.fragments)
        {
            t.number("shortAudioFrames", stat.fragments);
            report.list("warnings").addText("Short audio frame on PID " + std::to_string(pid));
        }
        const auto cap = limits[isVideoStreamType(static_cast<StreamType>(type)) ? 0 :
                                isAudioStreamType(static_cast<StreamType>(type)) ? 1 : 2];
        if (cap)
        {
            t.number("bufferLimit", cap);
            if (stat.peak > cap)
                THROW(ERR_SOURCE, "Decoder buffer limit exceeded on PID " << pid << ": " << stat.peak << " > " << cap)
        }
        if (stat.peak * 8 > limit)
            report.list("warnings").addText("Queued payload exceeds one second of link capacity on PID " +
                                             std::to_string(pid));
    }
}

int check(const string& file, bool deep, const string& profile, const string& buffers)
{
    Value result;
    result.number("format", 1).text("source", file);
    int code = 0;
    try
    {
        verify(file, Info(infoPath(file)), profile, deep, result, buffers);
        result.text("status", result.has("warnings") ? "warning" : "success");
    }
    catch (const VodCoreException& e)
    {
        result.text("status", "failed").text("error", e.m_errStr);
        code = ExitCode::of(e.m_errCode);
    }
    catch (const std::exception& e)
    {
        result.text("status", "failed").text("error", e.what());
        code = ExitCode::Internal;
    }
    string json;
    result.write(json, 0);
    std::cout << json << std::endl;
    return code;
}
}  // namespace bdmv
