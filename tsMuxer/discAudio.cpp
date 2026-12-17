// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "discAudio.h"

#include <algorithm>
#include <cstring>
#include <iterator>

#include <fs/directory.h>
#include <fs/file.h>

#include "metaDemuxer.h"
#include "pesPacket.h"
#include "tsDemuxer.h"
#include "vod_common.h"

namespace discAudio
{
std::vector<Clip> clips(const int pid, const std::vector<std::string>& files,
                        const std::vector<MPLSPlayItem>& items, const StreamType type)
{
    std::vector<Clip> result;
    // A raw M2TS still supplies individual PTS. Only its own clip information,
    // if available, can establish that sound is missing at the very end.
    if (items.empty() && files.size() == 1)
    {
        const std::string file = unquoteStr(files.front());
        const auto path = METADemuxer::findBluRayFile(extractFileDir(file), "CLIPINF", extractFileName(file) + ".clpi");
        CLPIParser clpi;
        if (!path.empty() && clpi.parse(path.c_str()) && clpi.presentation_end_time > clpi.presentation_start_time &&
            clpi.m_streamInfo.count(pid) && clpi.m_streamInfo.at(pid).stream_coding_type == type)
            result.push_back({file, 2LL * clpi.presentation_start_time, 2LL * clpi.presentation_end_time, 0, pid});
        else
            result.push_back({file, 0, 0, 0, pid});
        return result;
    }
    int64_t at = 0;
    for (size_t i = 0; i < items.size(); ++i)
    {
        const auto& item = items[i];
        const int64_t start = item.part.startCut ? item.part.firstShown() : 2LL * item.IN_time;
        const int64_t end = item.part.endPts >= 0 ? item.part.shownEnd : 2LL * item.OUT_time;
        if (end <= start || i >= files.size())
            return {};
        result.push_back({unquoteStr(files[i]), start, end, at, pid});
        at += end - start;
    }
    return result;
}

// Index the clip information files once per STREAM directory, only after a gap.
const std::vector<Clip>& Copies::find(const Clip& clip, const StreamType type)
{
    const std::string dir = extractFileDir(clip.file);
    if (m_dir == dir && m_pid == clip.pid && m_type == type)
        return m_entries;
    m_dir = dir;
    m_pid = clip.pid;
    m_type = type;
    m_entries.clear();
    const std::string info = METADemuxer::findBluRayFile(dir, "CLIPINF", extractFileName(clip.file) + ".clpi");
    if (info.empty())
        return m_entries;
    std::vector<std::string> entries;
    findFiles(extractFileDir(info), "*.clpi", &entries, true);
    std::sort(entries.begin(), entries.end());
    for (const auto& name : entries)
    {
        CLPIParser clpi;
        if (!clpi.parse(name.c_str()))
            continue;
        const auto track = clpi.m_streamInfo.find(m_pid);
        if (track == clpi.m_streamInfo.end() || track->second.stream_coding_type != type)
            continue;
        const auto other = METADemuxer::findBluRayFile(dir, "STREAM", extractFileName(name) + ".m2ts");
        if (!other.empty())
            m_entries.push_back({other, 2LL * clpi.presentation_start_time, 2LL * clpi.presentation_end_time, 0, m_pid});
    }
    return m_entries;
}

// Only read a bounded head or tail of a potential source. Reject damaged TS payloads.
bool readPes(const std::string& name, const int pid, const bool opening, const Take& take, int64_t nearPts)
{
    int id = -1, counter = -1;
    File file;
    int64_t size = 0;
    if (!file.open(name.c_str(), File::ofRead) || !file.size(&size) || size <= 0)
        return false;
    const int stride = transportPacketSize(file, 192);
    if (size % stride)
        return false;
    const auto len = static_cast<uint32_t>((std::min<int64_t>)(size, stride * (opening ? 16384 : 131072)));
    int64_t start = opening ? 0 : size - len;
    if (nearPts >= 0 && size > len)
    {
        // A hole inside a long PlayItem needs an interior window. Use the EP map only
        // as a seek hint. The audio frames themselves must establish an exact match.
        const auto index = METADemuxer::findBluRayFile(extractFileDir(name), "CLIPINF", extractFileName(name) + ".clpi");
        int videoPid = -1;
        std::vector<ClipEntryPoint> keys;
        if (!index.empty() && readClipEntryPoints(index, videoPid, keys) && !keys.empty())
        {
            const auto it = std::lower_bound(keys.begin(), keys.end(), nearPts,
                                             [](const auto& k, int64_t pts) { return k.pts < pts; });
            const auto& key = it == keys.begin() ? keys.front() : *std::prev(it);
            start = std::clamp<int64_t>(stride * (static_cast<int64_t>(key.spn) - 32768), 0, size - len);
        }
    }
    std::vector<uint8_t> data(len);
    if (file.seek(start) < 0 || file.read(data.data(), len) != static_cast<int>(len))
        return false;
    int left = 0;
    int64_t pts = -1;
    std::vector<uint8_t> unit;
    for (uint32_t i = 0; i < len; i += stride)
    {
        uint8_t* pkt = data.data() + i + stride - 188;
        if (pkt[0] != 0x47)
            return false;
        if (((pkt[1] & 31) << 8 | pkt[2]) != pid || !(pkt[3] & 16))
            continue;
        const int offset = 4 + ((pkt[3] & 32) ? 1 + pkt[4] : 0);
        if ((pkt[1] & 0x80) || (pkt[3] & 0xc0) || offset >= 188)
        {
            left = 0;
            continue;
        }
        uint8_t* p = pkt + offset;
        if (pkt[1] & 0x40)
        {
            left = 0;
            unit.clear();
            if (188 - offset < 14 || memcmp(p, "\0\0\1", 3) || (p[3] != 0xfd && p[3] != 0xbd) || !(p[7] & 0x80))
                continue;
            const int header = PESPacket::HEADER_SIZE + p[8];
            if (header < 14 || header > 188 - offset)
                continue;
            int end = header;
            while (end > 14 && p[end - 1] == 0xff)
                --end;
            id = p[3] == 0xfd && (p[7] & 1) && end >= 17 && p[end - 2] == 0x81 ? p[end - 1] : -1;
            pts = reinterpret_cast<PESPacket*>(p)->getPts();
            left = (p[4] << 8 | p[5]) + 6 - header;
            p += header;
        }
        else if ((pkt[3] & 15) != ((counter + 1) & 15))
            left = 0;
        counter = pkt[3] & 15;
        if (left <= 0)
            continue;
        const int n = (std::min)(left, static_cast<int>(pkt + 188 - p));
        unit.insert(unit.end(), p, p + n);
        left -= n;
        if (!left && !take(pts, id, unit))
            return false;
    }
    return true;
}
}  // namespace discAudio
