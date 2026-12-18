// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "bdmvClip.h"

#include <algorithm>
#include <cstring>

#include <fs/directory.h>
#include <fs/file.h>

#include "metaDemuxer.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace bdmv
{
namespace
{
void require(bool ok, const char* field)
{
    if (!ok)
        THROW(ERR_SOURCE, "Invalid or unsupported CLPI " << field)
}

void append(Bytes& bytes, uint32_t n, int len = 4)
{
    const auto pos = bytes.size();
    bytes.resize(pos + len);
    put(bytes.data() + pos, n, len);
}

void finish(Bytes& block)
{
    if (block.size() & 1)
        block.push_back(0);
    put(block.data(), static_cast<uint32_t>(block.size() - 4));
}

void readIndex(const uint8_t* base, size_t length, Info& info)
{
    require(length >= 2 && length >= 2u + 12u * base[1], "EP_map directory");
    for (int i = 0; i < base[1]; ++i)
    {
        const auto* entry = base + 2 + i * 12;
        const int pid = get(entry, 2);
        const auto fields = get(entry + 2);
        const auto nc = (fields >> 2) & 65535;
        const auto nf = get(entry + 5, 3) & 0x3ffff;
        const size_t start = get(entry + 8);
        require(start >= 2u + 12u * base[1] && start + 4 + 8 * nc <= length &&
                    info.streams.count(pid) && !info.indexes.count(pid) && (nf == 0) == (nc == 0),
                "EP_map stream");
        const auto* map = base + start;
        const size_t fine = get(map);
        require(fine >= 4 + 8 * nc && fine + 4 * nf <= length - start, "fine entry offsets");
        auto& index = info.indexes[pid];
        index.type = (fields >> 18) & 15;
        for (uint32_t j = 0; j < nc; ++j)
        {
            const auto* coarse = map + 4 + 8 * j;
            const auto v = get(coarse);
            const auto next = j + 1 == nc ? nf : get(coarse + 8) >> 14;
            const auto first = v >> 14;
            require(first == index.points.size() && first < next && next <= nf, "coarse references");
            for (auto k = first; k < next; ++k)
            {
                const auto f = get(map + fine + 4 * k);
                const uint32_t spn = (get(coarse + 4) & ~0x1ffffu) | (f & 0x1ffff);
                const int64_t pts = (static_cast<int64_t>(v & 0x3ffe) << 19) | (((f >> 17) & 2047) << 9);
                require(spn < info.count && (index.points.empty() || spn > index.points.back().spn), "EP_map SPN");
                index.points.push_back({spn, f & 0xf0000000u, pts});
            }
        }
    }
}

Bytes makeCpi(const std::map<int, Index>& indexes, const std::map<int, int>& pids, uint16_t kind)
{
    size_t n = 0;
    for (const auto& [pid, index] : indexes)
        n += pids.count(pid);
    Bytes result(8 + 12 * n);
    put(result.data() + 4, kind, 2);
    result[7] = static_cast<uint8_t>(n);
    size_t entry = 8;
    for (const auto& [pid, index] : indexes)
    {
        if (!pids.count(pid))
            continue;
        const auto start = result.size();
        append(result, 0);
        size_t coarse = 0;
        const auto& points = index.points;
        for (size_t i = 0; i < points.size(); ++i)
        {
            const auto& p = points[i];
            if (!i || (p.pts >> 19) != (points[i - 1].pts >> 19) || (p.spn >> 17) != (points[i - 1].spn >> 17))
            {
                append(result, static_cast<uint32_t>((i << 14) | (p.pts >> 19)));
                append(result, p.spn);
                ++coarse;
            }
        }
        require(coarse <= 65535 && points.size() <= 0x3ffff, "EP_map capacity");
        put(result.data() + start, static_cast<uint32_t>(result.size() - start));
        for (const auto& p : points)
            append(result, p.flags | ((static_cast<uint32_t>(p.pts >> 9) & 2047) << 17) | (p.spn & 0x1ffff));
        put(result.data() + entry, pids.at(pid), 2);
        put(result.data() + entry + 2, (index.type << 18) | static_cast<uint32_t>(coarse << 2) |
                                      static_cast<uint32_t>(points.size() >> 16));
        put(result.data() + entry + 6, static_cast<uint32_t>(points.size()), 2);
        put(result.data() + entry + 8, static_cast<uint32_t>(start - 6));
        entry += 12;
    }
    finish(result);
    return result;
}
}  // namespace

string infoPath(const string& source)
{
    const auto name = extractFileName(source) + ".clpi";
    const auto dir = extractFileDir(source);
    for (auto ext : {".clpi", ".CLPI"})
    {
        const auto path = dir + extractFileName(source) + ext;
        if (fileExists(path))
            return path;
    }
    const auto file = METADemuxer::findBluRayFile(dir, "CLIPINF", name);
    if (file.empty())
        THROW(ERR_SOURCE, "No CLPI found for " << source)
    return file;
}

Info::Info(const string& name)
{
    File file;
    int64_t size = 0;
    if (!file.open(name.c_str(), File::ofRead) || !file.size(&size) || size < 64 || size > 64 * 1024 * 1024)
        THROW(ERR_SOURCE, "Cannot read CLPI " << name)
    raw.resize(static_cast<size_t>(size));
    auto* b = raw.data();
    require(file.read(b, static_cast<uint32_t>(size)) == size && !memcmp(b, "HDMV", 4), "header");
    uhd = !memcmp(b + 4, "0300", 4);
    seq = get(b + 8);
    program = get(b + 12);
    cpi = get(b + 16);
    mark = get(b + 20);
    ext = get(b + 24);
    require(seq >= 60 && seq <= size && program <= size && cpi <= size && mark <= size - 4 &&
                program >= seq + 26 && cpi >= program + 14 && mark >= cpi + 4 &&
                (!ext || (ext >= mark + 4 && ext <= size - 4)), "section addresses");
    require(get(b + 40) <= seq - 44 && get(b + seq) == 22 && b[seq + 5] == 1 && b[seq + 10] == 1 &&
                !get(b + seq + 6) && !get(b + seq + 14), "single ATC/STC sequence");
    require(get(b + program) >= 10 && get(b + program) <= cpi - program - 4 &&
                b[program + 5] == 1 && !get(b + program + 6) && b[program + 13] == 0, "program sequence");
    require(get(b + mark) <= (ext ? ext : size) - mark - 4 && (!ext || get(b + ext) <= size - ext - 4),
            "marks or extension length");
    rate = get(b + 52);
    count = get(b + 56);
    pcr = get(b + seq + 12, 2);
    pmt = get(b + program + 10, 2);
    start = 2LL * get(b + seq + 18);
    end = 2LL * get(b + seq + 22);
    require(count && rate && end > start && pmt >= 32 && pmt < 8191 && pcr >= 32 && pcr < 8191, "clip timing or PID");
    size_t off = program + 14;
    const auto limit = program + 4 + get(b + program);
    for (int i = 0; i < b[program + 12]; ++i)
    {
        require(off + 4 <= limit, "stream entry");
        const int pid = get(b + off, 2);
        const size_t next = off + 3 + b[off + 2];
        require(pid >= 32 && pid < 8191 && pid != pmt && b[off + 2] && next <= limit && !streams.count(pid),
                "stream coding info");
        streams[pid] = Bytes(b + off + 3, b + next);
        off = next;
    }
    const size_t len = get(b + cpi);
    require(len <= mark - cpi - 4 && (!len || len >= 4), "CPI length");
    if (len)
        readIndex(b + cpi + 6, len - 2, *this);
    if (streams.count(0x1011) && isVideoStreamType(static_cast<StreamType>(streams.at(0x1011).front())))
        require(indexes.count(0x1011) && indexes.at(0x1011).type == 1 && !indexes.at(0x1011).points.empty(),
                "main video EP_map");
}

int Info::rateLimit(const string& profile) const
{
    // A file player has no optical link. Retain a finite packet spacing for ATS and CLPI.
    if (profile == "software") return 256000000;
    if (profile.empty())
        return !uhd ? 48000000 : rate > 13625000 ? 127900000 : 109000000;
    if ((uhd && profile == "bd") || (!uhd && (profile == "uhd" || profile == "uhd-high")))
        THROW(ERR_USAGE, "Selected profile does not match the CLPI version")
    if (profile == "bd") return 48000000;
    if (profile == "uhd") return 109000000;
    if (profile == "uhd-high") return 127900000;
    THROW(ERR_USAGE, "Unknown clip profile " << profile)
}

Bytes Info::encode(const std::map<int, int>& pids, const Streams& out, uint32_t packets, int limit) const
{
    bool identical = streams == out;
    for (const auto& [src, dst] : pids)
        identical &= src == dst;
    if (identical && packets == count)
        return raw;

    // Extension blocks use offsets relative to their own section. SS maps,
    // extent addresses and unknown dependencies cannot safely follow packet edits.
    if (ext && get(raw.data() + ext))
    {
        const auto* x = raw.data() + ext;
        require(get(x) >= 8 && get(x) >= 8u + 12u * x[11], "extension directory");
        for (int i = 0; i < x[11]; ++i)
        {
            const auto* entry = x + 12 + i * 12;
            const auto offset = get(entry + 4), size = get(entry + 8);
            require(offset <= get(x) + 4 && size <= get(x) + 4 - offset, "extension block");
            // The downmix table can follow a layout change only if every
            // LPCM stream it could refer to is retained under its original PID.
            const bool pcmChanged = std::any_of(streams.begin(), streams.end(), [&](const auto& pair)
            {
                return pair.second.front() == 0x80 && (!pids.count(pair.first) || pids.at(pair.first) != pair.first);
            });
            if (get(entry) != 0x00010002 || pcmChanged)
                THROW(ERR_SOURCE, "Cannot safely relocate this CLPI extension. Keep the clip unchanged.")
        }
    }
    require(!out.empty() && out.size() <= 255, "stream count");
    Bytes table(raw.begin() + program, raw.begin() + program + 14);
    table[12] = static_cast<uint8_t>(out.size());
    for (const auto& [pid, coding] : out)
    {
        append(table, pid, 2);
        table.push_back(static_cast<uint8_t>(coding.size()));
        table.insert(table.end(), coding.begin(), coding.end());
    }
    finish(table);
    Bytes result(raw.begin(), raw.begin() + program);
    put(result.data() + 56, packets);
    if (packets > count)
        put(result.data() + 52, static_cast<uint32_t>(limit / 8));
    if (pids.count(pcr))
        put(result.data() + seq + 12, pids.at(pcr), 2);
    result.insert(result.end(), table.begin(), table.end());
    put(result.data() + 16, static_cast<uint32_t>(result.size()));
    if (indexes.empty())
        result.insert(result.end(), raw.begin() + cpi, raw.begin() + mark);
    else
    {
        auto block = makeCpi(indexes, pids, get(raw.data() + cpi + 4, 2));
        result.insert(result.end(), block.begin(), block.end());
    }
    put(result.data() + 20, static_cast<uint32_t>(result.size()));
    if (ext)
        put(result.data() + 24, static_cast<uint32_t>(result.size() + ext - mark));
    result.insert(result.end(), raw.begin() + mark, raw.end());
    return result;
}
}  // namespace bdmv
