// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "playlistDemux.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <set>
#include <sstream>
#include <stdexcept>

#include <fs/directory.h>
#include <fs/systemlog.h>
#include <fs/textfile.h>

#include "clipTransport.h"
#include "encryptedInput.h"
#include "tsDemuxer.h"
#include "metaDemuxer.h"
#include "muxerManager.h"
#include "pesPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace playlist
{
namespace
{
using Type = StreamType;
using Slot = std::pair<string, int>;
using Entry = const MPLSStreamInfo*;
using Table = std::map<Slot, Entry>;
using Tables = vector<Table>;
using std::to_string;
constexpr int64_t CLOCK = 90000;
constexpr int64_t UNSET = -1;

// The PiP PG entries follow the primary PG entries on disk, before IG.
constexpr const char* CATEGORIES[] = {"video", "audio", "pg", "ig", "secondary-audio", "secondary-video", "pip-pg",
                                      "dv"};
constexpr int ORDER[] = {0, 1, 2, 6, 3, 4, 5, 7};

Tables tables(const MPLSParser& parser)
{
    Tables all(parser.m_playItems.size());
    for (size_t i = 0; i < all.size(); ++i)
    {
        const auto& streams = parser.streamsForItem(i);
        const auto& counts = parser.stnTable(i).counts;
        size_t index = 0;
        for (int category : ORDER)
            for (int n = 1; n <= counts[category] && index < streams.size(); ++n)
                all[i].emplace(Slot{CATEGORIES[category], n}, &streams[index++]);
    }
    return all;
}

string codecName(const Type type)
{
    switch (type)
    {
    case Type::VIDEO_MPEG1: return "mpeg1video";
    case Type::VIDEO_MPEG2: return "mpeg2video";
    case Type::VIDEO_H264: return "h264";
    case Type::VIDEO_MVC: return "mvc";
    case Type::VIDEO_H265: return "hevc";
    case Type::VIDEO_VC1: return "vc1";
    case Type::AUDIO_MPEG1: return "mpeg1audio";
    case Type::AUDIO_MPEG2: return "mpeg2audio";
    case Type::AUDIO_AAC: return "aac";
    case Type::AUDIO_AC3: return "ac3";
    case Type::AUDIO_EAC3:
    case Type::AUDIO_EAC3_SECONDARY: return "eac3";
    case Type::AUDIO_TRUE_HD: return "truehd";
    case Type::AUDIO_DTS: return "dts";
    case Type::AUDIO_DTS_HD: return "dts_hd";
    case Type::AUDIO_DTS_HD_MA: return "dts_hd_ma";
    case Type::AUDIO_DTS_HD_SECONDARY: return "dts_express";
    case Type::AUDIO_LPCM: return "pcm_bluray";
    case Type::SUB_PGS: return "pgs";
    case Type::SUB_IGS: return "igs";
    case Type::SUB_TGS: return "textst";
    default: return "unknown";
    }
}

vector<int64_t> positions(const MPLSParser& parser)
{
    vector<int64_t> pos{0};
    for (const auto& item : parser.m_playItems)
    {
        if (item.OUT_time < item.IN_time)
            THROW(ERR_SOURCE, "Invalid IN/OUT of PlayItem " << pos.size())
        pos.push_back(pos.back() + 2LL * (item.OUT_time - item.IN_time));
    }
    return pos;
}

string pathOf(const string& playlist, const string& clip)
{
    if (clip.size() != 5 || clip.find_first_not_of("0123456789") != string::npos)
        THROW(ERR_SOURCE, "Invalid Blu-ray clip name in " << playlist)
    return METADemuxer::mplsTrackToFullName(playlist, clip);
}

int64_t subStart(const MPLSParser& parser, const vector<int64_t>& pos, const MPLSSubPlayItem& sub)
{
    if (sub.syncPlayItem < 0 || static_cast<size_t>(sub.syncPlayItem) >= parser.m_playItems.size() ||
        sub.OUT_time <= sub.IN_time)
        THROW(ERR_SOURCE, "Invalid SubPlayItem timing or sync_PlayItem_id")
    return pos[sub.syncPlayItem] +
           2LL * (static_cast<int64_t>(sub.syncStart) - parser.m_playItems[sub.syncPlayItem].IN_time);
}

string conflict(const M2TSStreamInfo& a, const M2TSStreamInfo& b)
{
    const auto changed = [](int x, int y) { return x && y && x != y; };
    if (a.stream_coding_type != b.stream_coding_type)
        return "stream type changes from " + codecName(a.stream_coding_type) + " to " + codecName(b.stream_coding_type);
    if (changed(a.video_format, b.video_format) || changed(a.frame_rate_index, b.frame_rate_index))
        return "video format or frame rate changes";
    if (changed(a.audio_presentation_type, b.audio_presentation_type) ||
        changed(a.sampling_frequency_index, b.sampling_frequency_index))
        return "channel format or sample rate changes";
    if (changed(a.character_code, b.character_code))
        return "text character set changes";
    return {};
}

void describeStream(Value& v, const M2TSStreamInfo& stream)
{
    v.number("pid", stream.streamPID).number("streamType", static_cast<int>(stream.stream_coding_type))
        .text("codec", codecName(stream.stream_coding_type)).text("language", stream.language_code);
    if (isVideoStreamType(stream.stream_coding_type))
        v.number("videoFormat", stream.video_format).number("frameRateIndex", stream.frame_rate_index);
    if (isAudioStreamType(stream.stream_coding_type))
        v.number("audioPresentationType", stream.audio_presentation_type)
            .number("sampleRateIndex", stream.sampling_frequency_index);
    if (stream.stream_coding_type == Type::SUB_TGS)
        v.number("characterCode", stream.character_code);
}

// A single small probe covers all TrueHD PIDs in this clip. No decision is
// reported for a PID with too few packets in the probe.
std::map<int, int> coreProbe(const string& name)
{
    File file;
    std::map<int, int> cores;
    if (!file.open(name.c_str(), File::ofRead))
        return cores;
    vector<uint8_t> bytes(192 * 4096);
    const int n = file.read(bytes.data(), static_cast<uint32_t>(bytes.size()));
    for (int i = 0; i + 192 <= n; i += 192)
    {
        auto* ts = reinterpret_cast<TSPacket*>(bytes.data() + i + 4);
        if (ts->syncByte != 0x47 || !ts->payloadStart || !ts->dataExists || ts->getHeaderSize() > 171)
            continue;
        const auto* p = bytes.data() + i + 4 + ts->getHeaderSize();
        const int header = 9 + p[8];
        if (header > 188 - ts->getHeaderSize() || memcmp(p, "\0\0\1", 3))
            continue;
        if (p[3] == 0xbd && header + 8 <= 188 - ts->getHeaderSize() &&
            !memcmp(p + header + 4, "\xf8\x72\x6f\xba", 4))
            cores[ts->getPID()] = 41;
        if (p[3] != 0xfd || !(p[7] & 1) || header < 12 || p[header - 2] != 0x81)
            continue;
        int& count = cores[ts->getPID()];
        if (p[header - 1] == 0x76)
            count = -1;
        else if (p[header - 1] == 0x72 && count >= 0)
            ++count;
    }
    return cores;
}

int64_t integer(const string& value, const string& key)
{
    int64_t n = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), n);
    if (result.ec != std::errc() || result.ptr != value.data() + value.size() || n < 0)
        THROW(ERR_USAGE, "Invalid " << key << " value '" << value << "'. Expected a nonnegative integer.")
    return n;
}

int indexOf(const string& s, const string& key, int max)
{
    const int64_t n = integer(s, key);
    if (!n || n > max)
        THROW(ERR_USAGE, key << " must be in 1.." << max)
    return static_cast<int>(n);
}

std::pair<string, string> option(const string& token)
{
    const auto eq = token.find('=');
    return {trimStr(token.substr(0, eq)), eq == string::npos ? "" : unquoteStr(trimStr(token.substr(eq + 1)))};
}

void ranges(const string& text, Request& req)
{
    size_t at = 0;
    for (;;)
    {
        const auto sep = text.find_first_of(",;", at);
        const string value = trimStr(text.substr(at, sep - at));
        const auto mid = value.find_first_of(":-");
        if (mid == string::npos)
            THROW(ERR_USAGE, "Expected --playlist-ranges=start:end[,start:end...] in 90 kHz ticks")
        req.ranges.push_back({integer(trimStr(value.substr(0, mid)), "range start"),
                              integer(trimStr(value.substr(mid + 1)), "range end")});
        if (sep == string::npos)
            break;
        at = sep + 1;
    }
}

Selection select(const vector<string>& fields, Request& req)
{
    if (fields.size() < 3)
        THROW(ERR_USAGE, "A playlist demux line needs a codec, a playlist and track= or stn=")
    Selection sel;
    sel.codec = trimStr(fields[0]);
    const string path = unquoteStr(trimStr(fields[1]));
    const auto ext = strToLowerCase(extractFileExt(path));
    req.standalone = ext == "m2ts" || ext == "mts";
    if (!req.standalone && ext != "mpls" && ext != "mpl")
        THROW(ERR_USAGE, "Expected an MPLS or M2TS source, got " << path)
    if (!req.source.empty() && path != req.source)
        THROW(ERR_USAGE, "All tracks of a structured demux must name the same source.")
    req.source = path;
    for (size_t i = 2; i < fields.size(); ++i)
    {
        const auto [key, value] = option(fields[i]);
        if (key.empty())
            continue;
        if (!sel.params.emplace(key, value).second)
            THROW(ERR_USAGE, "Duplicate playlist track option " << key)
        if (key == "track")
            sel.pid = indexOf(value, key, 8190);
        else if (key == "stn")
        {
            const auto colon = value.find(':');
            sel.category = strToLowerCase(value.substr(0, colon));
            if (colon == string::npos || (std::find(std::begin(CATEGORIES), std::end(CATEGORIES), sel.category) ==
                                         std::end(CATEGORIES) && sel.category != "textst"))
                THROW(ERR_USAGE, "Unknown STN selector '" << value << "'. Use stn=audio:1, for example.")
            sel.number = indexOf(value.substr(colon + 1), key, 255);
        }
        else if (key == "angle")
        {
            const int angle = indexOf(value, key, 255);
            if (req.angle != 1 && req.angle != angle)
                THROW(ERR_USAGE, "The tracks must use one playlist angle.")
            req.angle = angle;
        }
        else if (key != "lang" && key != "timeshift" && key != "fps" && key != "keep-text" && key != "keep-textst" &&
                 key != "drop-ac3-core" && key != "down-to-ac3" && key != "down-to-dts" && key != "w64" &&
                 key != "no-truehd-repair" && key != "no-audio-repair" && key != "secondary" &&
                 key != "no-forced-track")
            THROW(ERR_USAGE, "Unsupported playlist demux track option " << key)
    }
    if ((sel.pid != 0) == (sel.number != 0))
        THROW(ERR_USAGE, "Select exactly one of track=PID and stn=category:number on each line.")
    if (req.standalone && (!sel.pid || sel.params.count("angle")))
        THROW(ERR_USAGE, "Standalone M2TS demux requires track=PID and has no STN or angles.")
    return sel;
}
}  // namespace

string Selection::label() const
{
    return pid ? "track_" + to_string(pid) : category + "_" + to_string(number);
}

bool parseRequest(const string& meta, Request& req)
{
    TextFile file(meta.c_str(), File::ofRead);
    string line;
    vector<vector<string>> tracks;
    vector<std::pair<string, string>> opts;
    bool selected = false;
    for (file.readLine(line); !line.empty(); file.readLine(line))
    {
        line = trimStr(line);
        if (line.empty() || line.front() == '#')
            continue;
        if (strStartWith(line, "MUXOPT"))
        {
            for (const auto& token : splitQuotedStr(MuxerManager::muxOptLine(line).c_str(), ' '))
            {
                const auto [key, value] = option(token);
                if (key.empty() || key == "MUXOPT")
                    continue;
                if (key == "--playlist-start" || key == "--playlist-end" || key == "--playlist-range" ||
                    key == "--playlist-ranges" || key == "--demux-result" || key == "--check-pmt" ||
                    key == "--subpath-clock")
                    selected = true;
                opts.emplace_back(key, value);
            }
        }
        else
        {
            auto& fields = tracks.emplace_back(splitQuotedStr(line.c_str(), ','));
            for (size_t i = 2; i < fields.size(); ++i)
                selected |= option(fields[i]).first == "stn";
        }
    }
    if (!selected)
        return false;
    int64_t start = UNSET, end = UNSET;
    for (const auto& [key, value] : opts)
    {
        if (key == "--playlist-start" || key == "--playlist-end")
        {
            auto& t = key == "--playlist-start" ? start : end;
            if (t != UNSET)
                THROW(ERR_USAGE, "Duplicate " << key << ". Use --playlist-ranges for multiple intervals.")
            t = integer(value, key);
        }
        else if (key == "--playlist-range" || key == "--playlist-ranges")
            ranges(value, req);
        else if (key == "--subpath-clock")
        {
            const auto id = integer(value, key);
            if (req.subPathClock >= 0 || id > 255)
                THROW(ERR_USAGE, "Specify one --subpath-clock index from 0 to 255.")
            req.subPathClock = static_cast<int>(id);
        }
        else if (key == "--demux-result")
            req.report = value;
        else if (key == "--ffmpeg")
            req.ffmpeg = value;
        else if (key == "--check-pmt")
            req.checkPmt = true;
        else if (key == "--no-chapters")
            req.chapters = false;
        else if (key == "--cut-pictures" && (value == "cover" || value == "inside" || value == "trim"))
            req.cut = value == "inside" ? Request::Cut::INSIDE :
                      value == "cover" ? Request::Cut::COVER : Request::Cut::TRIM;
        else if (key != "--demux" && !(key == "--playlist-clips" && value == "played"))
            THROW(ERR_USAGE, "Unsupported playlist demux option " << key)
    }
    if (!req.ranges.empty() && (start >= 0 || end >= 0))
        THROW(ERR_USAGE, "Do not mix --playlist-start/--playlist-end with --playlist-ranges.")
    if (req.report.empty())
        req.report = "result.json";
    std::set<string> labels;
    for (const auto& fields : tracks)
    {
        const auto& sel = req.tracks.emplace_back(select(fields, req));
        if (req.subPathClock >= 0 && (req.standalone || sel.pid))
            THROW(ERR_USAGE, "--subpath-clock requires an MPLS source and STN selectors.")
        if (!labels.insert(sel.label()).second)
            THROW(ERR_USAGE, "Duplicate selection " << sel.label())
    }
    if (req.standalone && (!req.ranges.empty() || start != UNSET || end != UNSET || req.cut == Request::Cut::INSIDE))
        THROW(ERR_USAGE, "Playlist ranges require an MPLS source.")
    if (req.ranges.empty())
        req.ranges.push_back({start < 0 ? 0 : start, end});
    if (req.tracks.empty())
        THROW(ERR_USAGE, "No playlist tracks selected.")
    return true;
}

void describe(Value& doc, const MPLSParser& parser, const string& path)
{
    const auto entries = tables(parser);
    const auto pos = positions(parser);
    std::map<Slot, Entry> slots;
    std::map<string, std::map<int, int>> cores;
    doc.number("timeBase", CLOCK).number("playlistDuration", pos.back());
    auto& clips = doc.list("playItems");
    std::map<string, std::map<int, CLPIStreamInfo>> physical;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const auto& item = parser.m_playItems[i];
        const string file = pathOf(path, item.fileName);
        auto& clip = clips.addObject();
        clip.number("playItem", i).text("clip", item.fileName).number("start", pos[i]).number("end", pos[i + 1])
            .number("in", 2LL * item.IN_time).number("out", 2LL * item.OUT_time)
            .number("connectionCondition", item.connection_condition).flag("missingFile", !fileExists(file));
        std::set<int> named;
        for (const auto& [key, s] : entries[i])
        {
            slots.emplace(key, s);
            if (!parser.isInMainClip(*s))
                continue;
            named.insert(s->streamPID);
            if (s->stream_coding_type == Type::AUDIO_TRUE_HD && !cores.count(file))
                cores[file] = coreProbe(file);
        }
        if (!physical.count(file))
        {
            CLPIParser info;
            const string clpi = METADemuxer::findBluRayFile(extractFileDir(file), "CLIPINF", item.fileName + ".clpi");
            if (!clpi.empty() && info.parse(clpi.c_str()))
                physical[file].swap(info.m_streamInfo);
            else
                physical[file] = {};
        }
        for (const auto& [pid, s] : physical.at(file))
            if (!named.count(pid))
                describeStream(clip.list("hiddenStreams").addObject(), s);
    }
    auto& logical = doc.list("logicalTracks");
    for (const auto& [key, base] : slots)
    {
        auto& track = logical.addObject();
        track.text("category", key.first).number("number", key.second)
            .text("codec", codecName(base->stream_coding_type)).text("language", base->language_code);
        auto& list = track.list("occurrences");
        int hasCore = 0;
        for (size_t i = 0; i < entries.size(); ++i)
        {
            auto& o = list.addObject();
            o.number("playItem", i);
            auto it = entries[i].find(key);
            if (it == entries[i].end())
            {
                o.nullValue("pid").text("reason", "not declared in this STN table");
                continue;
            }
            const auto& stream = *it->second;
            describeStream(o, stream);
            const string reason = conflict(*base, stream);
            if (!reason.empty())
                o.text("conflict", reason);
            if (!parser.isInMainClip(stream))
            {
                o.number("subPath", stream.refSubPathId).number("subClip", stream.refSubClipId);
                if (static_cast<size_t>(stream.refSubPathId) >= parser.m_subPaths.size())
                    o.text("reason", "missing SubPath");
            }
            if (stream.stream_coding_type == Type::AUDIO_TRUE_HD)
            {
                const int n = cores[pathOf(path, parser.m_playItems[i].fileName)][stream.streamPID];
                if (n < 0 || n > 40)
                {
                    o.flag("hasAc3Core", n < 0);
                    if (n < 0 || !hasCore)
                        hasCore = n < 0 ? 1 : -1;
                }
                else
                    o.nullValue("hasAc3Core");
            }
            if (isVideoStreamType(stream.stream_coding_type))
                o.number("dynamicRange", stream.dynamicRange);
            if (key.first == "dv")
                if (auto bl = entries[i].find({"video", 1}); bl != entries[i].end())
                    o.number("basePid", bl->second->streamPID);
        }
        if (hasCore)
            track.flag("hasAc3Core", hasCore > 0);
        else if (base->stream_coding_type == Type::AUDIO_TRUE_HD)
            track.nullValue("hasAc3Core");
    }
    auto& paths = doc.list("subPaths");
    for (size_t i = 0; i < parser.m_subPaths.size(); ++i)
    {
        const auto& sp = parser.m_subPaths[i];
        auto& sub = paths.addObject();
        sub.number("subPath", i).number("type", sp.type);
        for (size_t j = 0; j < sp.items.size(); ++j)
        {
            const auto& item = sp.items[j];
            auto& o = sub.list("items").addObject();
            o.number("subPlayItem", j).number("syncPlayItem", item.syncPlayItem)
                .number("syncStart", 2LL * item.syncStart)
                .number("in", 2LL * item.IN_time).number("out", 2LL * item.OUT_time);
            for (const auto& name : sp.subClips.at(j))
                o.list("clips").addText(name);
            if (static_cast<size_t>(item.syncPlayItem) < entries.size() && item.OUT_time > item.IN_time)
                o.number("start", subStart(parser, pos, item));
            else
                o.text("reason", "invalid SubPlayItem timing");
        }
    }
}

namespace
{
struct KeyTime
{
    int64_t key = -1, shown = -1, before = -1;
    bool idr = false;
};

struct Index
{
    int stride = 192;
    int videoPid = -1;
    Type videoType = Type::RESERVED;
    int64_t first = -1, last = -1;
    vector<ClipEntryPoint> keys;
    std::map<size_t, KeyTime> times;
    CLPIParser info;
    bool exists = false;
    string file;
    std::map<int, Type> streams;
    bool inspected = false;
    std::set<size_t> alignedItems;
    bool rebuilt = false;
    int64_t firstPes = -1;

    // Probe the program once per physical file, even across ranges and repeated visits.
    // Standalone clips without CLPI also need a presentation origin independent of the chosen PID.
    void inspect(bool needClock = false, bool standalone = false)
    {
        if (inspected || !exists)
            return;
        File source;
        if (!source.open(file.c_str(), File::ofRead))
            return;
        TS_program_association_section pat;
        std::map<int, bdmv::Psi> tables;
        if (standalone)
            stride = transportPacketSize(source, 192);
        vector<uint8_t> block(256 * stride);
        for (int i = 0; i < 128; ++i)
        {
            if (stopSignal())
                THROW(ERR_COMMON, "Disc extraction stopped")
            const int bytes = source.read(block.data(), static_cast<uint32_t>(block.size()));
            for (int j = 0; j + stride <= bytes; j += stride)
            {
                const auto* ts = block.data() + j + stride - 188;
                const int pid = ((ts[1] & 31) << 8) | ts[2];
                if (pid && !pat.pmtPids.count(pid) && !(needClock && (ts[1] & 64) && streams.count(pid)))
                    continue;
                bdmv::Packet packet{};
                memcpy(packet.data() + 4, ts, 188);
                if (!pid || pat.pmtPids.count(pid))
                {
                    auto& table = tables[pid];
                    const bdmv::Header h(packet);
                    if ((!h.start && !table.need) || !table.feed(h))
                        continue;
                    auto& data = table.data;
                    data.insert(data.begin(), 0);  // reassembled section with zero pointer_field
                    if (!pid)
                        pat.deserialize(data.data(), static_cast<int>(data.size()));
                    else
                    {
                        TS_program_map_section pmt;
                        if (!pmt.deserialize(data.data(), static_cast<int>(data.size())) ||
                            !pat.programsOfPid[pid].count(pmt.program_number))
                            continue;
                        for (const auto& [id, entry] : pmt.pidList)
                            streams[id] = entry.m_streamType;
                        inspected = true;
                        if (!needClock)
                            return;
                    }
                }
                else
                {
                    const bdmv::Header h(packet);
                    if (h.length < 14 || !(h.payload[7] & 128))
                        continue;
                    const bdmv::Pes pes(h);
                    const bool video = isVideoStreamType(streams.at(pid));
                    if (firstPes < 0 || video)
                        firstPes = pes.pts;
                    if (video)
                        return;
                }
            }
            if (bytes < static_cast<int>(block.size()))
                break;
        }
        inspected = true;
    }

    explicit Index(const string& path) : file(path)
    {
        exists = fileExists(file);
        const string name =
            METADemuxer::findBluRayFile(extractFileDir(file), "CLIPINF", extractFileName(file) + ".clpi");
        if (name.empty())
            return;
        if (info.parse(name.c_str()))
        {
            first = 2LL * info.presentation_start_time;
            last = 2LL * info.presentation_end_time;
        }
        if (!readClipEntryPoints(name, videoPid, keys))
            keys.clear();
        else if (const auto video = info.m_streamInfo.find(videoPid); video != info.m_streamInfo.end())
            videoType = video->second.stream_coding_type;
    }

    // A damaged or missing CPI must not turn a short selection into a whole-file copy.
    // Build one sparse map per physical clip, shared by all tracks and ranges.
    void rebuild(const MPLSStreamInfo& video)
    {
        videoPid = video.streamPID;
        videoType = video.stream_coding_type;
        File source;
        if (!source.open(file.c_str(), File::ofRead))
            THROW(ERR_SOURCE, "Cannot index " << file)
        vector<bdmv::Packet> block(4096);
        vector<ClipEntryPoint> points;
        ClipAccessPoint picture{videoType};
        uint32_t spn = 0, start = 0;
        int64_t pts = -1, earliest = INT64_MAX, latest = -1, penultimate = -1, lastKey = -1;
        for (;;)
        {
            if (stopSignal())
                THROW(ERR_COMMON, "Disc extraction stopped")
            const int n = source.read(block.data(), static_cast<uint32_t>(block.size() * 192));
            if (n < 0 || n % 192)
                THROW(ERR_SOURCE, "Incomplete M2TS packet while indexing " << file)
            if (!n)
                break;
            for (int j = 0; j < n / 192; ++j, ++spn)
            {
                const auto& p = block[j];
                if (((p[5] & 31) << 8 | p[6]) != videoPid || !(p[7] & 16))
                    continue;
                const bdmv::Header h(p);
                int skip = 0;
                if (h.start)
                {
                    const bdmv::Pes pes(h);
                    skip = pes.header;
                    pts = pes.pts;
                    start = spn;
                    picture = {videoType};
                    if (pts < 0)
                        continue;
                    earliest = (std::min)(earliest, pts);
                    if (pts > latest)
                    {
                        penultimate = latest;
                        latest = pts;
                    }
                    else if (pts < latest && pts > penultimate)
                        penultimate = pts;
                }
                if (pts < 0 || picture.done || !picture.feed(h.payload + skip, h.length - skip))
                    continue;
                if (pts <= lastKey)
                    THROW(ERR_SOURCE, "Ambiguous video clock while rebuilding the entry points of " << file)
                points.push_back({pts & ~int64_t{511}, start});
                lastKey = pts;
            }
        }
        if (points.empty())
            THROW(ERR_SOURCE, "No verifiable video access points in " << file)
        keys.swap(points);
        if (first < 0)
            first = earliest;
        if (last <= first && penultimate >= 0)
            last = latest + (latest - penultimate);
        LTRACE(LT_WARN, 2, "Playlist demux: rebuilt " << keys.size() << " video entry points from " << file);
    }

    // Resolve the physical clock before planning any PID. Audio-first and
    // audio-only requests need the same clip end for an overlapping last frame.
    void ensureClock(const Span& span, const Table& table)
    {
        if (!keys.empty() || rebuilt ||
            (first >= 0 && last > first && span.in <= first + 2 && span.out >= last - 2))
            return;
        const auto base = table.find({"video", 1});
        if (base == table.end())
            return;
        rebuilt = true;
        try
        {
            rebuild(*base->second);
        }
        catch (const VodCoreException& e)
        {
            if (stopSignal() || isVideoStreamType(span.type))
                throw;
            // Non-video PIDs can still use their own PES timestamps.
            LTRACE(LT_WARN, 2, "Playlist demux: " << e.m_errStr);
        }
    }

    const KeyTime& at(size_t i)
    {
        if (auto it = times.find(i); it != times.end())
            return it->second;
        KeyTime t;
        ClipAccessPoint picture{videoType};
        if (!METADemuxer::keyPictureTimes(file, videoPid, keys[i], t.key, t.shown, t.before, &picture))
            THROW(ERR_SOURCE, "Cannot verify CLPI entry at SPN " << keys[i].spn << " of " << file)
        t.idr = picture.idr;
        return times.emplace(i, t).first->second;
    }

    void alignClock(Span& span, const MPLSPlayItem& item)
    {
        // A reauthored clip may have a new clock while an alternate playlist
        // still names the original one. Match the whole PlayItem, not the cut.
        const int64_t in = 2LL * item.IN_time;
        const int64_t duration = 2LL * (item.OUT_time - item.IN_time);
        if (first < 0 || last <= first || std::abs(first - in) <= 2 ||
            std::abs((last - first) - duration) > 2 || keys.empty() || at(0).key != first)
            return;

        // Only the physical timestamps move. Keep the playlist, ranges and marks intact.
        span.in += first - in;
        span.out += first - in;
        if (alignedItems.insert(span.item).second)
        {
            LTRACE(LT_WARN, 2, "Playlist demux: using the verified clip clock for " << file
                                << " (PlayItem " << span.item << ", " << in << " -> " << first << " at 90 kHz)");
        }
    }

    // EP_map discards nine PTS bits. Resolve only ambiguous edges against PES.
    size_t boundary(int64_t pts, bool ceil)
    {
        const auto it = std::lower_bound(keys.begin(), keys.end(), pts & ~int64_t{511},
                                         [](const auto& k, int64_t t) { return k.pts < t; });
        size_t i = static_cast<size_t>(it - keys.begin());
        while (i < keys.size() && keys[i].pts <= pts && at(i).key < pts)
            ++i;
        if (!ceil && i > 0 && (i == keys.size() || keys[i].pts > pts || at(i).key > pts))
            --i;
        return i;
    }

    // A chapter has a 45 kHz clock. Only a verified IDR can resolve the missing
    // low bit of its 90 kHz PTS. Keep arbitrary cuts and open GOPs exact.
    int64_t chapterPts(int64_t pts)
    {
        const size_t i = boundary(pts - 1, true);
        if (i < keys.size() && keys[i].pts <= pts + 1)
        {
            const auto& t = at(i);
            if (t.idr && std::abs(t.key - pts) == 1)
                return t.key;
        }
        return pts;
    }

    void bounds(Span& span, const bool inside, const Interval& chapterCuts)
    {
        span.firstInClip = first >= 0 && span.in <= first + 2;
        span.lastInClip = last > 0 && span.out >= last - 2;
        span.videoStart = span.in;
        span.videoEnd = span.out;
        if (!exists || span.type == Type::SUB_TGS)
            return;
        const bool video = isVideoStreamType(span.type);
        if (rebuilt && video && (keys.empty() || span.in + 2 < first || (last > first && span.in >= last) ||
                                 (span.in + 2 < at(0).key && first != at(0).shown)))
            THROW(ERR_SOURCE, "Cannot verify a video access interval in " << file)
        if (keys.empty())
        {
            if (video && (!span.firstInClip || !span.lastInClip))
                THROW(ERR_SOURCE, "No CLPI video entry points for a safe cut of " << file)
            return;
        }
        const bool mainVideo = video && span.subPath < 0;
        const bool cutIn = !span.firstInClip && !span.continuesPrevious;
        const bool cutOut = !span.lastInClip && !span.continuedByNext;
        const int64_t in = mainVideo && cutIn && span.start == chapterCuts.start ? chapterPts(span.in) : span.in;
        const int64_t out = mainVideo && cutOut && span.end == chapterCuts.end ? chapterPts(span.out) : span.out;
        span.alignedChapterStart = in != span.in;
        const size_t a = span.firstInClip ? 0 : boundary(in, inside && video && !span.continuesPrevious);
        size_t b = span.lastInClip ? keys.size() : boundary(out, !inside || !video || span.continuedByNext);
        if (video)
        {
            // A CRA may be decoded before leading pictures presented before the requested end.
            // Include their reference in the scan and let the writer retain only the needed prefix.
            if (span.trimEnd && b < keys.size() && at(b).shown < out)
                ++b;
            if (a >= b || a >= keys.size())
                THROW(ERR_SOURCE, "No complete video access interval in this range of " << file)
            if (cutIn)
                span.videoStart = at(a).key;
            if (!span.continuedByNext)
            {
                if (b < keys.size())
                    span.videoEnd = at(b).key;
                else if (last > 0)
                    span.videoEnd = last;
            }
        }
        // Allow pre-roll for audio and graphics multiplexed before the video.
        if (a > 2)
            span.readFirst = static_cast<int64_t>(keys[a - 2].spn) * 192;
        if (b < keys.size())
        {
            size_t stop = b;
            while (stop < keys.size() && keys[stop].pts < keys[b].pts + 2 * CLOCK)
                ++stop;
            if (stop < keys.size())
                span.readEnd = static_cast<int64_t>(keys[stop].spn) * 192;
        }
    }
};

using Indexes = std::map<string, Index>;

// Describe discrepancies in the metadata already read for this request. A
// declaration alone must never select a stream or fail an unrelated output.
void describeIssues(Value& doc, const Request& req, const MPLSParser& parser, const Tables& entries,
                    const vector<int64_t>& pos, const Indexes& indexes)
{
    auto& issues = doc.list("issues");
    std::map<Slot, std::pair<size_t, Entry>> declarations;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (std::none_of(req.ranges.begin(), req.ranges.end(),
                         [&](const Interval& r) { return r.start < pos[i + 1] && pos[i] < r.end; }))
            continue;
        const auto& item = parser.m_playItems[i];
        const auto found = indexes.find(pathOf(req.source, item.fileName));
        if (found == indexes.end() || !found->second.exists)
            continue;
        const auto& index = found->second;
        const auto issue = [&](const char* kind) -> Value&
        {
            return issues.addObject().text("kind", kind).number("playItem", i)
                .text("source", index.file).number("start", pos[i]).number("end", pos[i + 1]);
        };
        if (index.rebuilt)
            issue(index.keys.empty() ? "missingIndex" : "rebuiltIndex");
        const int64_t in = 2LL * item.IN_time, out = 2LL * item.OUT_time;
        const bool aligned = index.alignedItems.count(i) != 0;
        // Authored subranges inside a clip are valid. Only report a corrected
        // clock or bounds that exceed the physical interval by more than one tick.
        if (aligned || (index.first >= 0 && index.last > index.first &&
                        (in < index.first - 2 || out > index.last + 2)))
            issue("clockMismatch").number("playlistIn", in).number("playlistOut", out)
                .number("clipStart", index.first).number("clipEnd", index.last)
                .number("appliedShift", aligned ? index.first - in : 0);
        const bool checked = req.checkPmt && index.inspected;
        if (checked && index.streams.empty())
            issue("missingPmt");
        for (const auto& [slot, stream] : entries[i])
        {
            const auto [base, first] = declarations.try_emplace(slot, i, stream);
            if (!first)
            {
                const auto& [reference, original] = base->second;
                if (const auto reason = conflict(*original, *stream); !reason.empty())
                {
                    auto& changed = issue("declarationConflict");
                    changed.text("selector", slot.first + ":" + to_string(slot.second)).number("pid", stream->streamPID)
                        .number("referencePlayItem", reference).text("reason", reason);
                    describeStream(changed.object("reference"), *original);
                    describeStream(changed.object("declaration"), *stream);
                }
            }
            if (!checked || index.streams.empty() || !parser.isInMainClip(*stream))
                continue;
            const auto it = index.streams.find(stream->streamPID);
            if (it != index.streams.end() && it->second == stream->stream_coding_type)
                continue;
            auto& mismatch = issue(it == index.streams.end() ? "pidNotInPmt" : "streamTypeConflict");
            mismatch.text("selector", slot.first + ":" + to_string(slot.second)).number("pid", stream->streamPID)
                .text("expected", codecName(stream->stream_coding_type)).number("expectedType", static_cast<int>(stream->stream_coding_type));
            if (it != index.streams.end())
                mismatch.text("actual", codecName(it->second)).number("actualType", static_cast<int>(it->second));
        }
    }
}

struct Track
{
    vector<Piece> parts;
    vector<Interval> gaps;
    Value conflict;
    string error;
};

Entry selected(const MPLSParser& parser, const Table& table, const Selection& sel)
{
    if (sel.pid || sel.category == "textst")
    {
        int texts = 0;
        for (const auto& [slot, entry] : table)
        {
            if (sel.pid && entry->streamPID == sel.pid && parser.isInMainClip(*entry))
                return entry;
            if (!sel.pid && entry->stream_coding_type == Type::SUB_TGS && ++texts == sel.number)
                return entry;
        }
        return nullptr;
    }
    auto it = table.find({sel.category, sel.number});
    return it == table.end() ? nullptr : it->second;
}

void attributes(Span& span, const M2TSStreamInfo& entry)
{
    span.pid = entry.streamPID;
    span.type = entry.stream_coding_type;
    span.language = entry.language_code;
    span.charset = entry.character_code;
    const bool video = isVideoStreamType(span.type);
    span.format = video ? entry.video_format : entry.audio_presentation_type;
    span.rate = video ? entry.frame_rate_index : entry.sampling_frequency_index;
}

void plan(Track& track, const Selection& sel, const Request& req, const Interval& range, const MPLSParser& parser,
          const Tables& entries, const vector<int64_t>& pos, const Interval& chapterCuts, Indexes& indexes)
{
    vector<Span> spans;
    std::set<std::pair<int, size_t>> subItems;
    if (req.standalone)
    {
        const auto& clip = indexes.at(req.source);
        auto& span = spans.emplace_back();
        span.file = req.source;
        span.pid = sel.pid;
        if (const auto it = clip.info.m_streamInfo.find(sel.pid); it != clip.info.m_streamInfo.end())
            attributes(span, it->second);
        else if (const auto found = clip.streams.find(sel.pid); found != clip.streams.end())
            span.type = found->second;
        else
            THROW(ERR_SOURCE, "Unknown PID " << sel.pid << " in " << req.source)
        span.estimatedEnd = clip.last <= clip.first;
        span.in = span.estimatedEnd ? clip.firstPes : clip.first;
        span.end = range.end;
        span.out = span.in + range.end;
        span.firstInClip = span.lastInClip = true;
        span.videoStart = span.in;
        span.videoEnd = span.out;
    }
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const auto* stream = selected(parser, entries[i], sel);
        if (req.subPathClock >= 0 && (!stream || stream->refSubPathId != req.subPathClock ||
                                     parser.isInMainClip(*stream)))
            continue;
        if (stream && !parser.isInMainClip(*stream))
        {
            const int ref = stream->refSubPathId;
            if (static_cast<size_t>(ref) >= parser.m_subPaths.size())
                THROW(ERR_SOURCE, "Invalid SubPath " << ref << " in PlayItem " << i)
            const auto& sub = parser.m_subPaths[ref];
            for (size_t j = 0; j < sub.items.size(); ++j)
            {
                const auto& item = sub.items[j];
                const auto origin = req.subPathClock >= 0 ? pos[j] : subStart(parser, pos, item);
                const auto a = (std::max)(range.start, origin);
                const auto b = (std::min<int64_t>)(range.end, origin + 2LL * (item.OUT_time - item.IN_time));
                if (a >= b || !subItems.emplace(ref, j).second)
                    continue;
                const size_t owner = static_cast<size_t>(item.syncPlayItem) < entries.size() ? item.syncPlayItem : i;
                const auto* atSync = selected(parser, entries[owner], sel);
                const auto* mapped = atSync && atSync->refSubPathId == ref ? atSync : stream;
                if (static_cast<size_t>(mapped->refSubClipId) >= sub.subClips.at(j).size())
                    THROW(ERR_SOURCE, "Missing clip entry in SubPath " << ref << ", SubPlayItem " << j)
                Span& span = spans.emplace_back();
                span.item = owner;
                span.subPath = ref;
                span.subItem = static_cast<int>(j);
                span.file = pathOf(req.source, sub.subClips[j][mapped->refSubClipId]);
                attributes(span, *mapped);
                span.start = a;
                span.end = b;
                span.in = 2LL * item.IN_time + a - origin;
                span.out = span.in + b - a;
            }
            continue;
        }
        const auto a = (std::max)(range.start, pos[i]);
        const auto b = (std::min)(range.end, pos[i + 1]);
        if (a >= b || (!stream && !sel.pid))
            continue;
        const auto& item = parser.m_playItems[i];
        const string path = pathOf(req.source, item.fileName);
        const M2TSStreamInfo* info = stream;
        if (!info)
        {
            const auto& physical = indexes.try_emplace(path, path).first->second.info.m_streamInfo;
            if (auto it = physical.find(sel.pid); it != physical.end())
                info = &it->second;
            else
                continue;
        }
        Span& span = spans.emplace_back();
        span.item = i;
        span.file = path;
        attributes(span, *info);
        span.start = a;
        span.end = b;
        span.in = 2LL * item.IN_time + a - pos[i];
        span.out = span.in + b - a;
    }
    if (req.subPathClock >= 0 && subItems.empty())
        THROW(ERR_USAGE, sel.label() << " does not reference SubPath " << req.subPathClock)
    std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.start < b.start; });
    // Two adjacent PlayItems can divide one GOP of the same clip. Only
    // widen the outer edges. A deliberate replay keeps a separate visit.
    for (size_t i = 1; i < spans.size(); ++i)
    {
        auto& before = spans[i - 1];
        auto& after = spans[i];
        if (before.subPath < 0 && after.subPath < 0 && before.file == after.file && before.pid == after.pid &&
            before.end == after.start && before.out == after.in)
            before.continuedByNext = after.continuesPrevious = true;
    }
    int64_t last = range.start;
    for (auto& span : spans)
    {
        if (span.start < last)
            THROW(ERR_SOURCE, "Overlapping SubPlayItems for " << sel.label())
        if (span.start > last)
            track.gaps.push_back({last, span.start});
        auto& index = indexes.try_emplace(span.file, span.file).first->second;
        const bool split = track.parts.empty() || span.start > last || !index.exists ||
                           (!isVideoStreamType(span.type) &&
                            (span.subPath >= 0 || track.parts.back().spans.back().subPath >= 0)) ||
                           !indexes.at(track.parts.back().spans.back().file).exists;
        if (split)
            track.parts.emplace_back();
        auto& part = track.parts.back();
        if (!part.spans.empty())
        {
            const auto& prev = part.spans.front();
            if (span.type != prev.type || (prev.format && span.format && prev.format != span.format) ||
                (prev.rate && span.rate && prev.rate != span.rate))
                part.fail(span, "Incompatible stream type, format or rate at PlayItem " + to_string(span.item) +
                                    ", PID " + to_string(span.pid));
        }
        if (!index.exists)
            part.fail(span, "Source clip is missing: " + span.file);
        else
            try
            {
                if (req.checkPmt)
                {
                    index.inspect();
                    const auto it = index.streams.find(span.pid);
                    // An omitted PID can still have valid PES. Conflicting types must never
                    // become a retryable gap, even if partial extraction was requested.
                    span.pmtMissing = !index.streams.empty() && it == index.streams.end();
                    const auto clpi = index.info.m_streamInfo.find(span.pid);
                    const auto actual = it != index.streams.end() ? it->second :
                                        clpi != index.info.m_streamInfo.end() ? clpi->second.stream_coding_type :
                                                                               span.type;
                    if (actual != span.type)
                    {
                        const string table = it != index.streams.end() ? "PMT" : "CLPI";
                        std::ostringstream message;
                        message << "PlayItem " << span.item << " of " << req.source << ", " << sel.label()
                                << ", " << span.file << " PID 0x" << std::hex << span.pid
                                << " is " << codecName(actual) << " in " << table << ", expected " << codecName(span.type);
                        track.error = message.str();
                        track.conflict.text("source", span.file).number("playItem", span.item).number("pid", span.pid)
                            .text("table", table).text("expected", codecName(span.type)).text("actual", codecName(actual))
                            .number("expectedType", static_cast<int>(span.type)).number("actualType", static_cast<int>(actual));
                        LTRACE(LT_WARN, 2, track.error);
                        track.parts.clear();
                        return;
                    }
                }
                if (!req.standalone)
                {
                    if (span.subPath < 0)
                    {
                        index.ensureClock(span, entries[span.item]);
                        index.alignClock(span, parser.m_playItems[span.item]);
                    }
                    span.trimEnd = req.cut == Request::Cut::TRIM && span.end == range.end;
                    index.bounds(span, req.cut == Request::Cut::INSIDE, chapterCuts);
                }
                span.clipStart = req.standalone ? span.in : index.first;
            }
            catch (const VodCoreException& e)
            {
                if (stopSignal())
                    throw;
                part.fail(span, e.m_errStr);
            }
        last = span.end;
        part.spans.push_back(std::move(span));
    }
    if (last < range.end)
        track.gaps.push_back({last, range.end});
    if (track.parts.empty() &&
        std::none_of(entries.begin(), entries.end(), [&](const Table& t) { return selected(parser, t, sel); }))
        track.error = "Unknown playlist track " + sel.label();
}

struct Route
{
    Piece* piece;
    const Selection* choice;
    size_t index;
    const Span& span() const { return piece->spans[index]; }
};

struct Window
{
    int64_t first, end;
    vector<Route> routes;
};

struct Input
{
    string file;
    int stride = 192;
    int64_t size = 0;
    vector<Route> routes;
    vector<Window> windows;
    string error;
    void prepare()
    {
        File source;
        if (!fileExists(file) || !source.open(file.c_str(), File::ofRead) || !source.size(&size) || size < stride)
        {
            error = "Cannot read source " + file;
            return;
        }
        std::stable_sort(routes.begin(), routes.end(), [](const auto& a, const auto& b)
                         { return a.span().readFirst < b.span().readFirst; });
        for (const auto& route : routes)
        {
            auto& span = route.piece->spans[route.index];
            const auto end = span.readEnd < 0 ? size : (std::min)(size, span.readEnd);
            span.readEnd = end;
            if (span.readFirst >= end)
            {
                route.piece->fail(span, "CLPI byte range is outside " + file);
                continue;
            }
            if (windows.empty() || span.readFirst > windows.back().end)
                windows.push_back({span.readFirst, end, {}});
            auto& w = windows.back();
            w.end = (std::max)(w.end, end);
            w.routes.push_back(route);
        }
    }
};

// One bounded assembler per physical PID, not one buffer per range or per
// logical track. A bad PES is attributed to that PID and its consumers.
struct Assembler
{
    Packet pes;
    vector<const Route*> routes;
    bool active = false;
    int counter = -1;

    void begin(const uint8_t* p, int n, int64_t byte)
    {
        active = true;
        pes.bytes.clear();
        pes.error.clear();
        pes.pts = pes.dts = -1;
        pes.expected = pes.substream = -1;
        pes.byte = byte;
        if (n < 6 || p[0] || p[1] || p[2] != 1)
        {
            pes.error = "Invalid PES start";
            return;
        }
        int len = p[4] << 8 | p[5];
        int h = 6;
        if (p[3] != 0xbf)
        {
            if (n < 9 || (h = 9 + p[8]) > n || ((p[7] & 128) && h < 14) || ((p[7] & 64) && h < 19))
            {
                pes.error = "Invalid PES header length";
                return;
            }
            const auto time = [](const uint8_t* q)
            {
                return (static_cast<int64_t>(q[0] & 14) << 29) | (q[1] << 22) | ((q[2] & 254) << 14) |
                       (q[3] << 7) | (q[4] >> 1);
            };
            if (p[7] & 128)
                pes.pts = time(p + 9);
            if ((p[7] & 192) == 192)
                pes.dts = time(p + 14);
            if (p[3] == 0xfd && (p[7] & 1))
            {
                int k = h;
                while (k > 9 && p[k - 1] == 0xff) --k;
                if (k >= 12 && p[k - 2] == 0x81 && (p[k - 3] & 1))
                    pes.substream = p[k - 1];
            }
        }
        if (len)
        {
            pes.expected = len + 6 - h;
            if (pes.expected < 0)
                pes.error = "Invalid PES payload length";
        }
        append(p + h, n - h);
    }

    void append(const uint8_t* data, int n)
    {
        if (!active || !pes.error.empty())
            return;
        if (pes.expected >= 0)
            n = (std::min)(n, pes.expected - static_cast<int>(pes.bytes.size()));
        if (pes.bytes.size() + n > 256 * 1024 * 1024)
        {
            pes.error = "PES buffer overflow, one access unit exceeds 256 MiB";
            return;
        }
        pes.bytes.insert(pes.bytes.end(), data, data + n);
    }
};

struct Dispatcher
{
    MuxerManager& owner;
    const Request& req;
    string dir;
    std::map<Piece*, std::unique_ptr<Output>> active;
    int64_t read = 0, total = 0;
    int lastTenths = -1;
    std::chrono::steady_clock::time_point lastReport{};

    void reportProgress()
    {
        const auto now = std::chrono::steady_clock::now();
        if (total <= 0 || (lastTenths >= 0 && now - lastReport < std::chrono::milliseconds(250)))
            return;

        // Reserve 100.0% for the successful commit of the tracks and report.
        const int tenths = (std::min)(999, static_cast<int>(1000.0 * read / total));
        if (tenths <= lastTenths)
            return;
        lastTenths = tenths;
        lastReport = now;
        LTRACE(LT_INFO, 2, tenths / 10 << '.' << tenths % 10 << "% complete");
    }

    void discard(Piece& piece)
    {
        if (active.erase(&piece) && !piece.name.empty())
            deleteFile(dir + piece.name);
    }

    template <typename Action>
    void consume(const Route& r, Action action)
    {
        auto& part = *r.piece;
        if (!part.error.empty() || part.success)
            return;
        try
        {
            auto& output = active[&part];
            if (!output)
                output = std::make_unique<Output>(part, *r.choice, dir, req.ffmpeg, owner);
            action(*output);
            return;
        }
        catch (const VodCoreException& e)
        {
            if (stopSignal())
                throw;
            part.fail(r.span(), e.m_errStr);
        }
        catch (const std::exception& e)
        {
            part.fail(r.span(), e.what());
        }
        discard(part);
    }

    void send(Assembler& a)
    {
        if (!a.active)
            return;
        auto& p = a.pes;
        if (p.expected >= 0 && p.bytes.size() != static_cast<size_t>(p.expected) && p.error.empty())
            p.error = "Incomplete PES payload";
        for (const auto* route : a.routes)
        {
            const auto& span = route->span();
            if (p.byte < span.readFirst || (span.readEnd >= 0 && p.byte >= span.readEnd))
                continue;
            consume(*route, [&](Output& out) { out.packet(route->index, p); });
        }
        a.active = false;
    }

    void feed(Assembler& a, const uint8_t* p, int64_t byte)
    {
        const int skip = p[3] & 32 ? 5 + p[4] : 4;
        const bool start = p[1] & 64;
        if (start)
            send(a);
        if (skip >= 188 || (p[1] & 128) || (p[3] & 192))
        {
            a.active = true;
            a.pes.byte = byte;
            a.pes.error = "Invalid or scrambled TS packet";
            return;
        }
        const int count = p[3] & 15;
        if (start)
            a.begin(p + skip, 188 - skip, byte);
        else if (a.active)
        {
            if (a.counter >= 0 && count != (a.counter + 1) % 16)
                a.pes.error = "Continuity counter discontinuity in PES";
            a.append(p + skip, 188 - skip);
        }
        a.counter = count;
        if (a.active && a.pes.expected >= 0 && a.pes.bytes.size() == static_cast<size_t>(a.pes.expected))
            send(a);
    }

    // A PGS display set can remain active for minutes without another packet.
    // Search backwards once for all selected PIDs. Replay only the subtitle
    // packets into the usual PES assemblers, including any PES crossing the seek.
    void preroll(File& source, const Window& w, std::map<int, Assembler>& selected)
    {
        std::array<bool, 8192> wanted{};
        int count = 0;
        for (const auto& r : w.routes)
        {
            auto& s = r.piece->spans[r.index];
            if (s.type != Type::SUB_PGS || s.continuesPrevious || !r.piece->error.empty())
                continue;
            s.readFirst = w.first;
            if (!s.firstInClip && !wanted[s.pid])
            {
                wanted[s.pid] = true;
                ++count;
            }
        }
        if (!count || !w.first)
            return;
        struct Saved
        {
            int64_t byte;
            bdmv::Packet packet;
        };
        vector<Saved> history;
        vector<bdmv::Packet> block(8192);
        for (int64_t end = w.first; count && end > 0;)
        {
            if (stopSignal())
                THROW(ERR_COMMON, "Playlist extraction stopped")
            const int bytes = static_cast<int>((std::min<int64_t>)(end, block.size() * 192));
            end -= bytes;
            if (source.seek(end) < 0 || source.read(block.data(), bytes) != bytes)
                THROW(ERR_SOURCE, "Cannot read PGS state at byte " << end)
            for (int j = bytes / 192 - 1; count && j >= 0; --j)
            {
                const auto& p = block[j];
                const int pid = (p[5] & 31) << 8 | p[6];
                if (!wanted[pid] || !(p[7] & 16))
                    continue;
                const auto at = end + j * 192LL;
                if (history.size() >= 64 * 1024 * 1024 / sizeof(Saved))
                    THROW(ERR_SOURCE, "PGS history exceeds 64 MiB")
                history.push_back({at, p});
                if (!(p[5] & 64))
                    continue;
                const int off = p[7] & 32 ? 9 + p[8] : 8;
                if (off + 9 > 192)
                    continue;
                const int pcs = off + 9 + p[off + 8];
                if (pcs + 14 > 192 || p[pcs] != 0x16)
                    continue;
                // Epoch start or acquisition point supplies its own objects.
                // An empty composition explicitly clears the preceding image.
                if ((p[pcs + 10] & 0xc0) || !p[pcs + 13])
                {
                    wanted[pid] = false;
                    --count;
                }
            }
        }
        for (auto it = history.rbegin(); it != history.rend(); ++it)
        {
            const auto* p = it->packet.data() + 4;
            auto& a = selected.at((p[1] & 31) << 8 | p[2]);
            if (!a.active && a.counter < 0)
                for (const auto* r : a.routes)
                {
                    auto& s = r->piece->spans[r->index];
                    if (!s.continuesPrevious)
                        s.readFirst = it->byte;
                }
            feed(a, p, it->byte);
        }
    }

    void scan(File& source, const Input& input, const Window& w)
    {
        std::array<Assembler*, 8192> byPid{};
        std::map<int, Assembler> selected;
        for (const auto& r : w.routes)
        {
            const int pid = r.span().pid;
            if (pid <= 0 || pid >= 8191)
            {
                r.piece->fail(r.span(), "Invalid TS PID " + to_string(pid));
                continue;
            }
            byPid[pid] = &selected[pid];
            byPid[pid]->routes.push_back(&r);
        }
        preroll(source, w, selected);
        if (source.seek(w.first) < 0)
            THROW(ERR_SOURCE, "Cannot seek to " << w.first << " in " << input.file)
        const int stride = input.stride;
        vector<uint8_t> data(8192 * stride);
        for (int64_t at = w.first; at < w.end;)
        {
            if (stopSignal())
                THROW(ERR_COMMON, "Playlist extraction stopped")
            const auto bytes = static_cast<int>((std::min<int64_t>)(w.end - at, data.size()));
            if (source.read(data.data(), bytes) != bytes || bytes % stride)
                THROW(ERR_SOURCE, "Short M2TS read in " << input.file << " at byte " << at)
            for (int pos = 0; pos < bytes; pos += stride)
            {
                const auto* p = data.data() + pos + stride - 188;
                if (*p != 0x47)
                    THROW(ERR_SOURCE, "Lost M2TS sync in " << input.file << " at byte " << at + pos)
                auto* assembler = byPid[(p[1] & 31) << 8 | p[2]];
                if (!assembler || !(p[3] & 16))
                    continue;
                feed(*assembler, p, at + pos);
            }
            at += bytes;
            read += bytes;
            reportProgress();
        }
        for (auto& [pid, a] : selected)
            if (w.end == input.size || a.pes.expected >= 0)
                send(a);
    }

    void process(Input& input)
    {
        try
        {
            if (input.error.empty() && !input.windows.empty())
            {
                if (input.stride == 192)
                    checkEncryptedInput(input.file, true);
                File source;
                if (!source.open(input.file.c_str(), File::ofRead))
                    THROW(ERR_SOURCE, "Cannot open " << input.file)
                for (const auto& w : input.windows)
                    scan(source, input, w);
            }
        }
        catch (const VodCoreException& e)
        {
            if (stopSignal())
                throw;
            input.error = e.m_errStr;
        }
        for (const auto& r : input.routes)
        {
            auto& piece = *r.piece;
            if (!input.error.empty())
                piece.fail(r.span(), input.error);
            if (!piece.error.empty())
                discard(piece);
            else if (r.index + 1 == piece.spans.size())
            {
                consume(r, [](Output& out) { out.close(); });
                active.erase(&piece);
                piece.success = piece.error.empty();
            }
        }
    }
};

void addPart(Value& v, const FileResult& p, const vector<Span>& spans, const string& dir, int64_t origin)
{
    const auto& first = spans.front();
    const auto start = p.start >= 0 ? p.start : first.start;
    // A missing PlayItem can follow a file closed early by a timestamp
    // discontinuity. Include the whole failed remainder for selective retries.
    const auto end = p.success && p.end >= 0 ? p.end : spans.back().end;
    v.number("start", start).number("end", end).text("codec", p.codec)
        .text("sourceCodec", codecName(first.type)).number("frames", p.frames)
        .number("samples", p.samples).number("sampleRate", p.sampleRate).number("bytes", p.bytes)
        .number("droppedBytes", p.dropped).number("resyncs", p.resyncs).number("recoveredUnits", p.recovered)
        .number("repairedUnits", p.repaired).number("paddedUnits", p.padded).number("unfilledUnits", p.unfilled);
    if (isAudioStreamType(first.type))
        v.number("channels", p.channels).number("bitsPerSample", p.bits).text("profile", p.profile);
    if (p.earlyEndTicks)
        v.number("earlyEndTicks", p.earlyEndTicks);
    if (p.eventsTruncated)
        v.flag("audioEventsTruncated", true);
    for (const auto& event : p.audioEvents)
    {
        const auto& span = spans[event.span];
        v.list("audioEvents").addObject().text("action", event.action).number("playItem", span.item)
            .number("pid", span.pid).text("source", span.file).number("start", event.start)
            .number("duration", event.duration).number("units", event.units);
    }
    if (!p.styleHash.empty())
        v.text("styleHash", p.styleHash).number("cueStart", p.cueStart).number("cueEnd", p.cueEnd);
    for (const auto& problem : p.damage)
        v.list("damage").addObject().number("playItem", problem.item).number("pid", problem.pid)
            .number("byte", problem.byte).number("size", problem.size).text("reason", problem.reason);
    if (p.empty)
        v.text("status", "empty");
    else if (p.success)
    {
        const int64_t delay = p.first - origin;
        v.text("path", dir + p.name).number("firstPts", p.first).number("lastPts", p.last)
            .number("delay", delay).number("delayMs", std::llround(delay / 90.0))
            .number("delayFromPartStart", p.first - start)
            .number("fileOffset", first.type == Type::SUB_TGS || first.type == Type::SUB_PGS ? start - origin : delay)
            .text("status", p.unfilled || p.resyncs ? "partial" : "success");
    }
    else
        v.text("status", "failed").text("error", p.error).number("failedPlayItem", p.failedItem)
            .number("failedPid", p.failedPid);
    for (const auto& s : spans)
    {
        if (s.start >= end || s.end <= start)
            continue;
        auto& o = v.list("occurrences").addObject();
        const int64_t a = (std::max)(s.start, start), b = (std::min)(s.end, end);
        o.number("playItem", s.item).number("pid", s.pid).text("source", s.file)
            .number("start", a).number("end", b).number("in", a - s.offset()).number("out", b - s.offset())
            .number("readFirstByte", s.readFirst).number("readEndByte", s.readEnd)
            .number("pesCount", s.packets).text("language", s.language);
        if (s.firstPts >= 0 && s.start == a && s.end == b)
            o.number("firstSourcePts", s.firstPts).number("lastSourcePts", s.lastPts);
        if (s.pmtMissing)
            o.flag("pmtMissing", true);
        if (isVideoStreamType(s.type))
            o.number("videoStart", s.videoStart + s.offset()).number("videoEnd", s.videoEnd + s.offset())
                .number("frameRateIndex", s.rate).number("clipStart", s.clipStart);
        if (s.subPath >= 0)
            o.number("subPath", s.subPath).number("subPlayItem", s.subItem).number("characterCode", s.charset);
    }
}
}  // namespace

void Piece::fail(const Span& span, const string& reason)
{
    if (!error.empty())
        return;
    error = reason;
    failedItem = span.item;
    failedPid = span.pid;
    // Empty occurrences may precede the next timestamped file. Keep them
    // in the failed range even when an earlier file has already closed.
    if (!span.packets && start > span.start)
        start = span.start;
    LTRACE(LT_WARN, 2, "Playlist demux, PlayItem " << span.item << ", PID " << span.pid << " of " << span.file
                                                    << ": " << reason);
}

int run(Request& req, MuxerManager& owner, const string& work, const string& destination, string& json)
{
    MPLSParser parser;
    Indexes indexes;
    Tables entries;
    bool estimate = false;
    vector<int64_t> pos;
    if (req.standalone)
    {
        auto& clip = indexes.try_emplace(req.source, req.source).first->second;
        if (!clip.exists)
            THROW(ERR_SOURCE, "Cannot open " << req.source)
        estimate = clip.last <= clip.first;
        clip.inspect(estimate, true);
        const auto length = estimate ? getTSDuration(req.source.c_str()) : clip.last - clip.first;
        if (length <= 0 || (estimate && clip.firstPes < 0))
            THROW(ERR_SOURCE, "Cannot establish the M2TS clock of " << req.source)
        pos = {0, length};
    }
    else
    {
        if (!parser.parse(req.source.c_str()))
            THROW(ERR_SOURCE, "Cannot read playlist " << req.source)
        parser.selectAngle(req.angle);
        entries = tables(parser);
        if (req.subPathClock < 0)
            pos = positions(parser);
        else
        {
            // Browsable slideshow audio and asynchronous PiP can outlast a one-frame main clip.
            // On their own clock the SubPlayItems are consecutive and have no main chapter marks.
            if (static_cast<size_t>(req.subPathClock) >= parser.m_subPaths.size())
                THROW(ERR_USAGE, "Missing SubPath " << req.subPathClock)
            pos.push_back(0);
            for (const auto& item : parser.m_subPaths[req.subPathClock].items)
            {
                if (item.OUT_time <= item.IN_time)
                    THROW(ERR_SOURCE, "Invalid SubPlayItem duration")
                pos.push_back(pos.back() + 2LL * (item.OUT_time - item.IN_time));
            }
        }
    }
    // --no-chapters suppresses reporting, not identification of chapter cuts.
    vector<int64_t> chapters;
    if (req.subPathClock < 0)
        for (const auto& mark : parser.m_marks)
        {
            const size_t item = static_cast<size_t>(mark.m_playItemID);
            if (item < entries.size())
                chapters.push_back(pos[item] + 2LL * (static_cast<int64_t>(mark.m_markTime) -
                                                      parser.m_playItems[item].IN_time));
        }
    const auto chapterCut = [&](int64_t tick)
    {
        // A PlayItem boundary already specifies which physical clip supplies the next picture.
        if (std::binary_search(pos.begin(), pos.end(), tick))
            return UNSET;
        return std::find(chapters.begin(), chapters.end(), tick) == chapters.end() ? UNSET : tick;
    };
    const auto duration = pos.back();
    std::map<std::pair<size_t, string>, Input> inputs;
    vector<vector<Track>> results(req.ranges.size());
    for (size_t i = 0; i < req.ranges.size(); ++i)
    {
        auto& range = req.ranges[i];
        if (range.end < 0)
            range.end = duration;
        if (range.end <= range.start || range.end > duration)
            THROW(ERR_USAGE, "Invalid playlist interval " << range.start << ".." << range.end
                            << " for duration " << duration << " ticks")
        const Interval chapterCuts{chapterCut(range.start), chapterCut(range.end)};
        results[i].resize(req.tracks.size());
        for (size_t t = 0; t < req.tracks.size(); ++t)
        {
            auto& result = results[i][t];
            const auto& choice = req.tracks[t];
            try
            {
                plan(result, choice, req, range, parser, entries, pos, chapterCuts, indexes);
            }
            catch (const VodCoreException& e)
            {
                if (stopSignal())
                    throw;
                result.error = e.m_errStr;
                result.parts.clear();
            }
            for (size_t j = 0; j < result.parts.size(); ++j)
            {
                auto& part = result.parts[j];
                part.name = extractFileName(req.source) + "." +
                            (req.ranges.size() > 1 ? "range_" + to_string(i + 1) + "." : "") + choice.label();
                if (result.parts.size() > 1)
                    part.name += ".part_" + to_string(j + 1);
                for (size_t k = 0; k < part.spans.size(); ++k)
                {
                    auto& span = part.spans[k];
                    if (!part.error.empty() && indexes.at(span.file).exists)
                        continue;
                    size_t visit = span.item;
                    // Consecutive non-repeating PlayItems of one file share their byte windows.
                    while (visit > 0 && parser.m_playItems[visit].fileName == parser.m_playItems[visit - 1].fileName &&
                           parser.m_playItems[visit].IN_time >= parser.m_playItems[visit - 1].OUT_time)
                        --visit;
                    auto& input = inputs[{visit, span.file}];
                    input.file = span.file;
                    input.stride = indexes.at(span.file).stride;
                    input.routes.push_back({&part, &choice, k});
                }
            }
        }
    }

    Dispatcher reader{owner, req, closeDirPath(work), {}};
    for (auto& [key, input] : inputs)
    {
        input.prepare();
        for (const auto& w : input.windows) reader.total += w.end - w.first;
    }
    for (auto& [key, input] : inputs)
        reader.process(input);

    Value doc;
    doc.number("format", 1).text("source", req.source).number("timeBase", CLOCK)
        .number("duration", duration).number("readBytes", reader.read)
        .flag("durationEstimated", estimate);
    int64_t windows = 0;
    bool failed = false, partial = false, any = false;
    doc.list("reads");
    for (const auto& [key, input] : inputs)
    {
        if (!input.error.empty())
        {
            doc.list("sourceErrors").addObject().text("path", input.file).text("error", input.error);
            failed = true;
        }
        for (const auto& w : input.windows)
        {
            ++windows;
            doc.list("reads").addObject().text("path", input.file)
                .number("firstByte", w.first).number("endByte", w.end);
        }
    }
    doc.number("readWindows", windows);
    if (req.subPathClock >= 0)
        doc.number("subPathClock", req.subPathClock);
    else
        describeIssues(doc, req, parser, entries, pos, indexes);
    for (size_t i = 0; i < results.size(); ++i)
    {
        const auto& range = req.ranges[i];
        auto& r = doc.list("ranges").addObject();
        int64_t origin = range.start;
        bool alignedChapterStart = false;
        for (const auto& track : results[i])
            if (!track.parts.empty() && track.parts.front().success &&
                isVideoStreamType(track.parts.front().spans.front().type))
            {
                origin = track.parts.front().first;
                alignedChapterStart = track.parts.front().spans.front().alignedChapterStart;
                break;
            }
        r.number("number", i + 1).number("start", range.start).number("end", range.end).number("outputStart", origin);
        if (req.chapters)
            for (const auto at : chapters)
                if (at >= range.start && at < range.end)
                    r.list("chapters").addNumber(alignedChapterStart && at == range.start ? 0 : at - origin);
        bool rangeSuccess = false, rangeErrors = false, rangeFailed = false;
        for (size_t t = 0; t < req.tracks.size(); ++t)
        {
            const auto& result = results[i][t];
            const auto& choice = req.tracks[t];
            auto& row = r.list("tracks").addObject();
            row.text("selector", choice.pid ? to_string(choice.pid) : choice.category + ":" + to_string(choice.number))
                .text("requestedCodec", choice.codec);
            if (choice.pid)
                row.number("pid", choice.pid);
            else
                row.text("category", choice.category).number("number", choice.number);
            if (!result.error.empty())
                row.text("error", result.error);
            if (result.conflict.has("pid"))
                row.object("conflict") = result.conflict;
            auto gapList = result.gaps;
            for (const auto& p : result.parts)
                gapList.insert(gapList.end(), p.gaps.begin(), p.gaps.end());
            std::sort(gapList.begin(), gapList.end(), [](auto a, auto b) { return a.start < b.start; });
            auto& gaps = row.list("gaps");
            for (const auto& g : gapList)
                gaps.addObject().number("start", g.start).number("end", g.end);
            auto& parts = row.list("parts");
            int64_t frames = 0, samples = 0, bytes = 0;
            size_t good = 0;
            bool incomplete = !gapList.empty();
            bool bad = !result.error.empty();
            for (const auto& p : result.parts)
            {
                for (const auto& previous : p.completed)
                {
                    addPart(parts.addObject(), previous, p.spans, closeDirPath(destination), origin);
                    frames += previous.frames;
                    samples += previous.samples;
                    bytes += previous.bytes;
                    ++good;
                }
                addPart(parts.addObject(), p, p.spans, closeDirPath(destination), origin);
                if (p.success && !p.empty)
                {
                    frames += p.frames;
                    samples += p.samples;
                    bytes += p.bytes;
                    ++good;
                }
                incomplete |= !p.success || p.unfilled || p.resyncs;
                bad |= !p.success;
            }
            row.number("frames", frames).number("samples", samples).number("bytes", bytes);
            failed |= bad;
            any |= good > 0;
            rangeSuccess |= good > 0;
            rangeErrors |= bad || incomplete;
            rangeFailed |= bad;
            partial |= incomplete;
            row.text("status", !good ? (bad ? "failed" : "empty") : incomplete ? "partial" : "success");
        }
        r.text("status", !rangeSuccess ? (rangeFailed ? "failed" : "empty") : rangeErrors ? "partial" : "success");
    }
    doc.text("status", !any ? (failed ? "failed" : "empty") : failed || partial ? "partial" : "success");
    doc.write(json, 0);
    json += '\n';
    return failed ? 2 : 0;
}
}  // namespace playlist
