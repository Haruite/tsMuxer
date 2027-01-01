// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "discTitles.h"

#include "jsonListing.h"
#include "metaDemuxer.h"
#include "vodCoreException.h"

#include <fs/directory.h>
#include <fs/discImage.h>
#include <fs/file.h>
#include <fs/nameAlias.h>
#include <fs/systemlog.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include "dvdTitles.h"
#include "hevcStreamReader.h"
#include "tsPacket.h"
#include "vod_common.h"

namespace
{
// A play item as a title plays it: a part of a clip
struct Item
{
    std::string clip;
    uint32_t in = 0;
    uint32_t out = 0;

    bool operator<(const Item& o) const
    {
        return clip != o.clip ? clip < o.clip : in != o.in ? in < o.in : out < o.out;
    }
    bool operator==(const Item& o) const { return clip == o.clip && in == o.in && out == o.out; }
};

struct Playlist
{
    DiscTitle title;
    std::vector<Item> items;
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> parts;  // the footage of each clip, merged
    bool losslessAudio = false;
    // A commentary can break each episode into pieces and switch audio on the inserts.
    std::vector<std::vector<int>> itemAudio;
    bool surround = false;
    bool loopReel = false;
    bool playItemOverrun = false;
    int firstAudioPid = -1;
    std::set<std::tuple<StreamType, int, std::string>> tracks;  // primary audio and PG of a single clip
    size_t unbrokenJoins = 0;  // play items joined to the one before without a pause (connection 5 or 6)
    std::string streams;       // the streams it offers: type, PID and language of each
    std::vector<std::pair<int, uint32_t>> marks;  // play item and time of each chapter mark
    bool sharedEndStop = false;  // a separate start/stop list confirms the chaptered cut
    std::string unread;        // why the system refused to read it
};

bool isFolder(const std::string& path)
{
    if (discImage::split(path, nullptr, nullptr))
        return discImage::isDir(path);
    std::error_code ec;
    return std::filesystem::is_directory(filesystemName(path), ec);
}

std::string withoutEndSeparators(std::string s)
{
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return s;
}

std::string hms(const double seconds)
{
    const auto s = static_cast<long long>(seconds + 0.5);
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    return buf;
}

std::string minutesText(const double seconds)
{
    const auto s = static_cast<long long>(seconds + 0.5);
    if (s % 60 == 0)
        return std::to_string(s / 60) + (s == 60 ? " minute" : " minutes");
    return std::to_string(s) + " seconds";
}

// The footage two playlists share, each part of a clip counted once, in 45 kHz ticks
double sharedFootage(const Playlist& a, const Playlist& b)
{
    double shared = 0;
    for (const auto& [clip, partsA] : a.parts)
    {
        const auto it = b.parts.find(clip);
        if (it == b.parts.end())
            continue;
        for (const auto& [inA, outA] : partsA)
            for (const auto& [inB, outB] : it->second)
            {
                const uint32_t from = (std::max)(inA, inB), to = (std::min)(outA, outB);
                if (to > from)
                    shared += to - from;
            }
    }
    return shared / 45000.0;
}

// A chaptered reel of credit sequences can be almost as long as an
// episode. Require independent, similarly timed episodes and a chapter
// at the start of every short clip. The finale can have extended credits.
bool isCreditReel(const Playlist& reel, const std::vector<Playlist*>& mains)
{
    const size_t count = reel.items.size();
    if (mains.size() < 3 || count < 6 || reel.parts.size() != count || reel.marks.size() < count ||
        reel.title.seconds >= 0.9 * mains.front()->title.footage)
        return false;
    const auto duration = reel.items.front().out - reel.items.front().in;
    if (duration < 85 * 45000 || duration > 95 * 45000)
        return false;
    for (size_t i = 0; i < count; ++i)
    {
        const auto& item = reel.items[i];
        if (reel.marks[i].first != static_cast<int>(i) || reel.marks[i].second != item.in ||
            item.out - item.in > 180 * 45000 || (i + 1 < count && item.out - item.in != duration))
            return false;
    }
    const double longest = mains.front()->title.footage;
    return std::count_if(mains.begin(), mains.end(), [longest](const Playlist* p) {
               return p->items.size() == 1 && p->title.chapters >= 3 && p->title.hasAudio &&
                      p->title.footage >= 0.9 * longest && p->title.footage <= 3600;
           }) >= 3;
}

int playlistNumber(const std::string& name)
{
    const std::string stem = name.substr(0, name.find('.'));
    return stem.size() == 5 && stem.find_first_not_of("0123456789") == std::string::npos ? std::stoi(stem) : -1;
}

// A long documentary or an extended episode can leave the other
// programs below the duration cutoff. Require independent HD clips with
// a chapter table and several dubbed tracks including lossless sound.
void checkProgramOrder(std::vector<Playlist*>& mains, std::vector<Playlist*>& others)
{
    if (mains.size() != 1)
        return;
    Playlist* first = mains.front();
    const auto& longest = first->title;
    if (first->items.size() != 1 || longest.pictureLines < 1080 || longest.footage < 1800)
        return;
    const auto program = [&](const Playlist* p) {
        return p->items.size() == 1 && p->title.angles == 1 && p->title.chapters >= 5 && p->losslessAudio &&
               p->surround && p->title.audio.size() >= 3 && p->title.pictureLines == longest.pictureLines &&
               p->title.dynamicRange == longest.dynamicRange && p->title.footage >= 1800 &&
               p->title.footage >= 0.6 * longest.footage;
    };
    std::vector<Playlist*> choices;
    for (Playlist* p : others)
        if (program(p) && p->items.front().clip != first->items.front().clip)
            choices.push_back(p);
    if (!first->losslessAudio && first->itemAudio.front().size() == 1 && choices.size() == 1 &&
        longest.footage >= 3600 && choices.front()->title.footage < 0.75 * longest.footage)
    {
        // Keep the longer title available as a second choice.
        mains.insert(mains.begin(), choices.front());
    }
    else
    {
        if (!program(first) || choices.size() < 2)
            return;
        choices.push_back(first);
        std::sort(choices.begin(), choices.end(), [](const Playlist* a, const Playlist* b) {
            return a->title.name < b->title.name;
        });
        std::set<std::string> clips;
        int previous = -1;
        for (const Playlist* p : choices)
        {
            const int number = playlistNumber(p->title.name);
            if (number < 0 || (previous >= 0 && number != previous + 1) || p->title.chapters != longest.chapters ||
                p->title.audio != longest.audio || !clips.insert(p->items.front().clip).second)
                return;
            previous = number;
        }
        mains = choices;
    }
    others.erase(std::remove_if(others.begin(), others.end(), [&](const Playlist* p) {
                     return std::find(choices.begin(), choices.end(), p) != choices.end();
                 }),
                 others.end());
}

// Two editions can present the same episode twice in succession. Extra chapter
// marks from an exact replay should not outrank a complete single pass.
bool singlePassOf(const Playlist& program, const Playlist& replay)
{
    if (program.title.footage != replay.title.footage || program.items.size() >= replay.items.size() ||
        program.title.angles != 1 || replay.title.angles != 1 || !program.title.hasAudio ||
        program.streams != replay.streams || std::abs(program.title.seconds - program.title.footage) > 0.5 / 45000)
        return false;
    const auto chapters = [](const Playlist& p) {
        std::vector<std::vector<uint32_t>> marks(p.items.size());
        for (const auto& [index, time] : p.marks)
            marks[index].push_back(time);
        return marks;
    };
    const auto original = chapters(program);
    const auto repeated = chapters(replay);
    size_t index = 0;
    for (size_t i = 0; i < replay.items.size(); ++i)
    {
        const auto& item = replay.items[i];
        if (i && item == replay.items[i - 1] && item.out - item.in >= 600 * 45000 && repeated[i].size() >= 3 &&
            repeated[i] == repeated[i - 1] && replay.itemAudio[i] == replay.itemAudio[i - 1])
            continue;
        if (index >= program.items.size() || !(item == program.items[index]) ||
            replay.itemAudio[i] != program.itemAudio[index] || repeated[i] != original[index])
            return false;
        ++index;
    }
    return index == program.items.size();
}

// Removing the inserts must give back every source interval in order, at the exact cut points.
// The interrupted presentation selects only an alternate audio PID on the shared pictures.
bool interruptedProgram(const Playlist& extended, const Playlist& program)
{
    size_t count = program.items.size();
    if (count && program.items.back().out - program.items.back().in <= 30 * 45000)
        --count;  // short exit card
    if (count < 2 || !program.surround || program.title.footage < extended.title.footage * 0.75 ||
        program.title.pictureLines != extended.title.pictureLines || extended.title.angles != 1 ||
        program.title.angles != 1 || (extended.losslessAudio && !program.losslessAudio))
        return false;
    size_t index = 0, cuts = 0;
    uint32_t position = program.items.front().in;
    for (size_t i = 0; i < extended.items.size(); ++i)
    {
        if (index == count)
            return false;
        const auto& part = program.items[index];
        const auto& segment = extended.items[i];
        if (segment.clip != part.clip)
        {
            if (program.parts.count(segment.clip) || position == part.in)
                return false;
            ++cuts;
            continue;
        }
        const auto& audio = program.itemAudio[index];
        if (part.out - part.in < 600 * 45000 || segment.in != position || segment.out <= position ||
            segment.out > part.out || audio.size() < 2 || extended.itemAudio[i].size() != 1 ||
            std::find(audio.begin() + 1, audio.end(), extended.itemAudio[i].front()) == audio.end())
            return false;
        position = segment.out;
        if (position == part.out)
        {
            if (cuts < 2)
                return false;
            cuts = 0;
            if (++index < count)
                position = program.items[index].in;
        }
    }
    return index == count;
}

// Runs of one play item, three or more in a row, making up 90 percent of the playlist: a menu's background or a
// short clip queued again and again. Empty when the playlist is no such loop; else the reason.
std::string repeatedReason(Playlist& p)
{
    const auto& items = p.items;
    if (items.size() < 3)
        return {};
    std::set<Item> repeated;
    size_t queued = 0;
    for (size_t i = 0; i < items.size();)
    {
        size_t j = i + 1;
        while (j < items.size() && items[j] == items[i]) ++j;
        if (j - i >= 3)
        {
            repeated.insert(items[i]);
            queued += j - i;
        }
        i = j;
    }
    // A reel may mix several independent loops with short, non-looping
    // transitions. This is only a hint until the disc confirms a series.
    p.loopReel = !p.surround && p.title.seconds < 60 * items.size() &&
                 std::count_if(repeated.begin(), repeated.end(), [](const Item& item) {
                     return item.out > item.in && item.out - item.in <= 60 * 45000;
                 }) >= 2;
    if (queued * 10 < items.size() * 9)
        return {};
    if (repeated.size() == 1)
        return "one clip repeated " + std::to_string(queued) + " times";
    return std::to_string(repeated.size()) + " clips repeated over and over, " + std::to_string(queued) +
           " play items in all";
}

Playlist readPlaylist(const std::string& path, const std::string& name)
{
    Playlist p;
    p.title.playlist = path;
    p.title.name = name;
    MPLSParser parser;
    const failedReads::Caught refused;
    if (!parser.parse(path.c_str()))
    {
        p.title.note = "it cannot be read";
        p.unread = refused.reason();
        if (File file; p.unread.empty() && !file.open(path.c_str(), File::ofRead | File::ofOpenExisting))
            p.unread = "cannot open " + path;  // it is in the folder's list
        return p;
    }
    p.playItemOverrun = parser.playItemOverrun;
    for (size_t i = 0; i < parser.m_playItems.size(); ++i)
    {
        const MPLSPlayItem& pi = parser.m_playItems[i];
        const uint32_t out = (std::max)(pi.IN_time, pi.OUT_time);
        p.items.push_back({strToUpperCase(pi.fileName), pi.IN_time, out});
        auto& audio = p.itemAudio.emplace_back();
        for (const auto& s : parser.streamsForItem(i))
            if (!s.isSecondary && !s.isPiP && isAudioStreamType(s.stream_coding_type))
            {
                audio.push_back(s.streamPID);
                if (s.audio_presentation_type == 6 || s.audio_presentation_type == 12)
                    p.surround = true;
            }
        // a part of several angles: where it is in the title, and the clip of each angle
        if (pi.angles > 1)
        {
            const double start = p.title.seconds;
            p.title.angleParts.emplace_back(start, start + (out - pi.IN_time) / 45000.0);
            if (p.title.angleClips.size() < static_cast<size_t>(pi.angles))
                p.title.angleClips.resize(static_cast<size_t>(pi.angles));
            p.title.angleClips[0].push_back(pi.fileName + ".m2ts");
            for (size_t a = 1; a < p.title.angleClips.size(); ++a)
                p.title.angleClips[a].push_back(a - 1 < pi.angleFiles.size() ? pi.angleFiles[a - 1] + ".m2ts"
                                                                             : pi.fileName + ".m2ts");
        }
        p.title.seconds += (out - pi.IN_time) / 45000.0;
        p.title.angles = (std::max)(p.title.angles, pi.angles);
        if (i > 0 && (pi.connection_condition == 5 || pi.connection_condition == 6))
            ++p.unbrokenJoins;
    }
    // The footage of each clip, its parts merged where they overlap
    for (const Item& it : p.items) p.parts[it.clip].emplace_back(it.in, it.out);
    for (auto& [clip, parts] : p.parts)
    {
        std::sort(parts.begin(), parts.end());
        std::vector<std::pair<uint32_t, uint32_t>> merged;
        for (const auto& part : parts)
            if (!merged.empty() && part.first <= merged.back().second)
                merged.back().second = (std::max)(merged.back().second, part.second);
            else
                merged.push_back(part);
        parts = merged;
        for (const auto& [in, out] : parts) p.title.footage += (out - in) / 45000.0;
    }
    // The clip it plays the most footage of
    double most = -1;
    for (const auto& [clip, parts] : p.parts)
    {
        double footage = 0;
        for (const auto& [in, out] : parts) footage += out - in;
        if (footage > most)
        {
            most = footage;
            p.title.mainClip = clip;
        }
    }
    p.title.clips = p.items.size();
    // Only reachable marks can distinguish or rank titles. An end stop at OUT_time is valid.
    for (const auto& m : parser.m_marks)
    {
        if (m.m_playItemID < 0 || static_cast<size_t>(m.m_playItemID) >= parser.m_playItems.size())
            continue;
        const MPLSPlayItem& item = parser.m_playItems[m.m_playItemID];
        if (item.IN_time <= m.m_markTime && m.m_markTime <= item.OUT_time)
            p.marks.emplace_back(m.m_playItemID, m.m_markTime);
    }
    p.title.chapters = p.marks.size();
    for (const auto& s : parser.m_streamInfo)
        p.streams += std::to_string(static_cast<int>(s.stream_coding_type)) + ':' + std::to_string(s.streamPID) + ':' +
                     std::string(s.language_code, strnlen(s.language_code, 3)) + ' ';
    p.title.is3d = parser.isDependStreamExist;
    // its picture, as the playlist gives it: the first video entry is the primary video
    for (const auto& s : parser.m_streamInfo)
        if (isVideoStreamType(s.stream_coding_type) && !s.isSecondary)
        {
            p.title.dynamicRange = s.dynamicRange;
            {
                static const int lines[] = {0, 480, 576, 480, 1080, 720, 1080, 576, 2160};
                p.title.pictureLines = s.video_format < 9 ? lines[s.video_format] : 0;
            }
            p.title.hevc = s.stream_coding_type == StreamType::VIDEO_H265;
            p.title.videoPid = s.streamPID;
            break;
        }
    for (const auto& subPath : parser.m_subPaths)
        if (subPath.type == 10)
            p.title.dolbyVisionLayer = true;
    // A single STN describes the whole title only on a single clip without subpaths.
    const bool simple = p.items.size() == 1 && parser.m_subPaths.empty() && !p.title.is3d && p.title.angles == 1;
    for (const auto& s : parser.m_streamInfo)
    {
        const std::string lang(s.language_code, strnlen(s.language_code, 3));
        if (simple && !s.isSecondary && !s.isPiP &&
            (isAudioStreamType(s.stream_coding_type) || s.stream_coding_type == StreamType::SUB_PGS))
        {
            if (p.firstAudioPid < 0 && isAudioStreamType(s.stream_coding_type))
                p.firstAudioPid = s.streamPID;
            p.tracks.emplace(s.stream_coding_type, s.streamPID, lang);
        }
        p.title.hasAudio = p.title.hasAudio || isAudioStreamType(s.stream_coding_type);
        if (!s.isSecondary && (s.stream_coding_type == StreamType::AUDIO_LPCM ||
                               s.stream_coding_type == StreamType::AUDIO_TRUE_HD ||
                               s.stream_coding_type == StreamType::AUDIO_DTS_HD_MA))
            p.losslessAudio = true;
        if (isAudioStreamType(s.stream_coding_type) && !lang.empty() &&
            std::find(p.title.audio.begin(), p.title.audio.end(), lang) == p.title.audio.end())
            p.title.audio.push_back(lang);
    }
    return p;
}

// Playlist names with their numbers, runs shortened: 00300-00380 for 00300.mpls to 00380.mpls, every one there
std::string namesText(const std::vector<std::string>& names)
{
    std::string out;
    for (size_t i = 0; i < names.size();)
    {
        size_t j = i;
        while (j + 1 < names.size() && playlistNumber(names[j]) >= 0 &&
               playlistNumber(names[j + 1]) == playlistNumber(names[j]) + 1)
            ++j;
        out += out.empty() ? "" : " ";
        if (playlistNumber(names[i]) < 0)
            out += names[i];
        else
            out += j > i ? names[i].substr(0, 5) + "-" + names[j].substr(0, 5) : names[i].substr(0, 5);
        i = j + 1;
    }
    return out;
}

// The file of a clip in STREAM, in the case the disc writes its name; empty when it is not there
std::string clipFile(const std::string& streamDir, const std::string& clip)
{
    for (const std::string& name : {clip + ".m2ts", strToLowerCase(clip) + ".m2ts", clip + ".M2TS"})
        if (fileExists(streamDir + name))
            return streamDir + name;
    return {};
}

// What the start of a clip's video says of its picture
struct ClipPicture
{
    bool hdr10 = false;
    bool hdr10plus = false;
    bool dolbyVision = false;
    std::string profile;  // of a Dolby Vision RPU: "7", "8.1", "5"; empty when not known
};

// Reads the HEVC video of PID pid in the first 4 MiB of a clip (192 byte packets), also inside a disc image. Whatever
// the reader would print is not shown: the listing stays as it is, and a damaged clip only gives no label.
ClipPicture readClipPicture(const std::string& fileName, const int pid)
{
    ClipPicture picture;
    const failedReads::Aside look;  // for a label only
    File file;
    if (fileName.empty() || !file.open(fileName.c_str(), File::ofRead))
        return picture;
    constexpr uint32_t readSize = 4 * 1024 * 1024;
    std::vector<uint8_t> data(readSize);
    const int got = file.read(data.data(), readSize);
    file.close();
    if (got <= 0)
        return picture;
    // the payload of the video's packets, without the PES headers
    std::vector<uint8_t> video;
    for (size_t pos = 0; pos + 192 <= static_cast<size_t>(got); pos += 192)
    {
        const uint8_t* ts = data.data() + pos + 4;
        if (ts[0] != 0x47 || ((ts[1] & 0x1f) << 8 | ts[2]) != pid || !(ts[3] & 0x10))
            continue;
        size_t at = 4;
        if (ts[3] & 0x20)
            at += 1 + ts[4];
        if ((ts[1] & 0x40) && at + 9 <= 188 && ts[at] == 0 && ts[at + 1] == 0 && ts[at + 2] == 1)
            at += 9 + ts[at + 8];
        if (at < 188)
            video.insert(video.end(), ts + at, ts + 188);
    }
    if (video.size() < 1024)
        return picture;
    std::streambuf* const out = std::cout.rdbuf(nullptr);
    std::streambuf* const err = std::cerr.rdbuf(nullptr);
    const bool lastMsg = sLastMsg;
    const bool report = diagReport::active;
    diagReport::active = false;
    try
    {
        HEVCStreamReader reader;
        reader.checkStream(video.data(), static_cast<int>(video.size()));
        picture.hdr10 = reader.hasHdr10();
        picture.hdr10plus = reader.hasHdr10plus();
        picture.dolbyVision = reader.hasDvRpu();
        if (picture.dolbyVision && reader.dvRpuElPresent() == 1)
            picture.profile = "7";  // the RPU of a dual layer picture: on a disc, profile 7
        else if (picture.dolbyVision && reader.dvRpuElPresent() == 0 && reader.hasSps())
        {
            int profile = 0, compatibility = 0;
            reader.doViProfileAndCompatibility(false, profile, compatibility);
            picture.profile = std::to_string(profile);
            if (profile == 8)
                picture.profile += "." + std::to_string(compatibility);
        }
    }
    catch (...)
    {
        picture = ClipPicture();
    }
    diagReport::active = report;
    sLastMsg = lastMsg;
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    std::cout.clear();
    std::cerr.clear();
    return picture;
}

// "SDR", "HDR10", "HDR10+", "Dolby Vision profile 7", or a combination: "HDR10+, Dolby Vision profile 7"
std::string pictureLabel(const DiscTitle& title, const ClipPicture& clip)
{
    std::string base;
    if (title.dynamicRange == 0)
        base = "SDR";
    else if (title.dynamicRange == 1 || (title.dynamicRange == 2 && clip.hdr10))
        base = "HDR10";
    if (clip.hdr10plus)
        base = "HDR10+";  // HDR10 with dynamic metadata
    std::string dolbyVision;
    if (title.dolbyVisionLayer)
        dolbyVision = "Dolby Vision profile 7";  // the enhancement layer in a clip of its own: dual layer, profile 7
    else if (clip.dolbyVision)
        dolbyVision = clip.profile.empty() ? "Dolby Vision" : "Dolby Vision profile " + clip.profile;
    else if (title.dynamicRange == 2)
        dolbyVision = "Dolby Vision";
    return base.empty() ? dolbyVision : dolbyVision.empty() ? base : base + ", " + dolbyVision;
}
}  // namespace

std::string anglePartsText(const std::vector<std::pair<double, double>>& parts,
                           const std::vector<std::vector<std::string>>& clips)
{
    if (parts.empty())
        return {};
    std::ostringstream s;
    s << "    angles differ at ";
    for (size_t i = 0; i < parts.size(); ++i)
        s << (i ? ", " : "") << hms(parts[i].first) << "-" << hms(parts[i].second);
    s << '\n';
    for (size_t a = 0; a < clips.size(); ++a)
    {
        s << "    angle " << a + 1 << ":";
        for (size_t i = 0; i < clips[a].size(); ++i) s << (i ? ", " : " ") << clips[a][i];
        s << '\n';
    }
    return s.str();
}

std::string versionPartsText(const DiscTitle& title)
{
    if (title.versionParts.empty())
        return {};
    std::ostringstream s;
    s << "    differs from title " << title.versionOf << " at ";
    for (size_t i = 0; i < title.versionParts.size(); ++i)
        s << (i ? ", " : "") << hms(title.versionParts[i].first) << "-" << hms(title.versionParts[i].second);
    s << '\n' << "    its own clips:";
    for (size_t i = 0; i < title.versionClips.size(); ++i) s << (i ? ", " : " ") << title.versionClips[i];
    s << '\n';
    return s.str();
}

// ** THE FOLDERS OF A DISC IN ANY LETTERS. ** A disc copied or mounted with its names in small letters (bdmv/playlist,
// as some copies and mounts give them) was looked for at BDMV/PLAYLIST, which a file system that tells capitals apart
// does not have: the folder was no disc, and title= named nothing in it. The folder `name` in `parent` as it is on the
// drive, in any letters; as written where there is none (and always on Windows, which does not tell them apart).
std::string discFolder(const std::string& parent, const char* name)
{
    const std::string asWritten = parent + getDirSeparator() + name;
#ifndef _WIN32
    if (isFolder(asWritten) || discImage::isInside(parent))
        return asWritten;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(std::u8string(parent.begin(), parent.end()), ec))
    {
        const std::u8string u = entry.path().filename().u8string();
        const std::string found(u.begin(), u.end());
        std::error_code typeEc;
        if (strToUpperCase(found) == strToUpperCase(name) && entry.is_directory(typeEc))
            return parent + getDirSeparator() + found;
    }
#endif
    return asWritten;
}

std::string blurayDiscRoot(const std::string& path)
{
    const std::string p = withoutEndSeparators(path);
    if (p.empty())
        return {};
    const size_t sep = p.find_last_of("/\\");
    const std::string last = strToUpperCase(sep == std::string::npos ? p : p.substr(sep + 1));
    const std::string bdmv = last == "BDMV" ? p : discFolder(p, "BDMV");
    if (!isFolder(bdmv))
        return {};
    // The outer directory of a disc copy can itself be named BDMV. Only descend
    // through that wrapper when the inner directory owns the playlist table.
    const auto hasPlaylists = [](const std::string& folder) {
        return isFolder(discFolder(folder, "PLAYLIST")) ||
               isFolder(discFolder(discFolder(folder, "BACKUP"), "PLAYLIST"));
    };
    if (!hasPlaylists(bdmv))
    {
        const std::string inner = discFolder(bdmv, "BDMV");
        if (isFolder(inner) && hasPlaylists(inner))
            return bdmv;
    }
    if (last == "BDMV")
        return sep == std::string::npos ? std::string(".") : sep == 0 ? p.substr(0, 1) : p.substr(0, sep);
    return p;
}

std::vector<std::pair<std::string, std::string>> discsInFolder(const std::string& folder)
{
    std::vector<std::pair<std::string, std::string>> discs;
    const std::string dir = withoutEndSeparators(folder);
    if (dir.empty() || discImage::split(dir, nullptr, nullptr))
        return discs;
    const char sep = dir.find('\\') != std::string::npos && dir.find('/') == std::string::npos ? '\\' : '/';
    std::error_code ec;
    std::filesystem::directory_iterator it(filesystemName(dir),
                                           std::filesystem::directory_options::skip_permission_denied, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
        const std::u8string u = it->path().filename().u8string();
        const std::string path = dir + sep + std::string(u.begin(), u.end());
        std::error_code typeEc;
        const bool image = !it->is_directory(typeEc) && strToLowerCase(extractFileExt(path)) == "iso";
        if (!image && !it->is_directory(typeEc))
            continue;
        if (!blurayDiscRoot(path).empty())
            discs.emplace_back(path, image ? "Blu-ray image" : "Blu-ray folder");
        else if (!dvdVideoTs(path).empty())
            discs.emplace_back(path, image ? "DVD image" : "DVD folder");
    }
    std::sort(discs.begin(), discs.end(),
              [](const auto& a, const auto& b) { return strToUpperCase(a.first) < strToUpperCase(b.first); });
    return discs;
}

DiscTitles listDiscTitles(const std::string& root, const double minSeconds, const bool all)
{
    DiscTitles result;
    result.minSeconds = minSeconds;
    const std::string bdmv = discFolder(root, "BDMV");
    const std::string dir = discFolder(bdmv, "PLAYLIST") + getDirSeparator();
    const std::string backupDir = discFolder(discFolder(bdmv, "BACKUP"), "PLAYLIST") + getDirSeparator();
    // A partial copy can have a complete backup but only some of the primary playlists.
    // Group by disc name while retaining the actual spelling for case-sensitive filesystems.
    struct Copies
    {
        std::string primary;
        std::string backup;
    };
    std::map<std::string, Copies> playlists;
    const auto collect = [&](const std::string& folder, bool backup) {
        std::vector<std::string> names;
        findFiles(folder, "*", &names, false);
        for (const auto& name : names)
        {
            if (strToLowerCase(extractFileExt(name)) != "mpls")
                continue;
            auto& copies = playlists[strToUpperCase(name)];
            auto& file = backup ? copies.backup : copies.primary;
            if (file.empty() || name < file)
                file = name;
        }
    };
    collect(dir, false);
    collect(backupDir, true);

    // ** ONE PLAYLIST THE SYSTEM CANNOT READ DOES NOT FAIL THE DISC. ** It is left out with its reason, the others are
    // listed, and a listing ends well with a warning that names it
    std::vector<Playlist> lists;
    for (const auto& entry : playlists)
    {
        const auto& files = entry.second;
        if (files.primary.empty())
            lists.push_back(readPlaylist(backupDir + files.backup, files.backup));
        else
            lists.push_back(readPlaylist(dir + files.primary, files.primary));
        // A stale PlayItem length can also leave a readable list with the wrong chapters.
        // Keep a readable original unless the mirrored playlist parses within its own bounds.
        Playlist& playlist = lists.back();
        if (!files.primary.empty() && !files.backup.empty() && playlist.unread.empty() &&
            (!playlist.title.note.empty() || playlist.playItemOverrun))
        {
            Playlist copy = readPlaylist(backupDir + files.backup, files.backup);
            if (!copy.items.empty() && !copy.playItemOverrun)
                playlist = std::move(copy);
        }
        if (result.unread.empty())
            result.unread = lists.back().unread;
    }
    failedReads::skip(result.unread);

    // 1. Playlists that are no title, each with the reason: unreadable, one clip repeated, many short pieces
    std::vector<Playlist*> left;
    for (auto& p : lists)
    {
        if (p.title.note.empty())
            p.title.note = repeatedReason(p);
        if (p.title.note.empty() && p.items.size() >= 100 && p.title.seconds / p.items.size() < 60)
            p.title.note = std::to_string(p.items.size()) + " short pieces";
        if (p.title.note.empty())
            left.push_back(&p);
    }
    // 2. The same play items as another playlist, or the same ones in another order, with the same streams: the same
    // clips with other audio, as a version of the film in another language, are titles of their own. Of each group the
    // one kept is the one whose play items join without a pause most often: clips put in another order cannot join so,
    // and on some discs the film has a higher number than its reordered copies. Keep the chaptered copy of that
    // exact clip order when the lower number has only a start and an optional end stop.
    std::map<std::pair<std::vector<Item>, std::string>, std::vector<Playlist*>> bySet;
    for (Playlist* p : left)
    {
        std::vector<Item> key = p->items;
        std::sort(key.begin(), key.end());
        bySet[{key, p->streams}].push_back(p);
    }
    for (auto& [key, group] : bySet)
    {
        if (group.size() < 2)
            continue;
        Playlist* kept = group.front();
        for (Playlist* p : group)
            if (p->unbrokenJoins > kept->unbrokenJoins ||
                (p->unbrokenJoins == kept->unbrokenJoins && kept->title.chapters <= 2 && p->title.chapters > 2 &&
                 p->items == kept->items))
                kept = p;
        for (Playlist* p : group)
        {
            if (p == kept)
                continue;
            // The same single clip can also be authored with only the opening and end stop.
            // Verify both marks and the cut before using this as evidence for a shorter ending.
            if (kept->items.size() == 1 && kept->marks.size() > 2 && p->marks.size() == 2 &&
                p->marks.front() == kept->marks.front() && p->marks.back() == kept->marks.back())
            {
                const auto& item = kept->items.front();
                const auto& [index, stop] = kept->marks.back();
                if (index == 0 && kept->marks.front().first == 0 && kept->marks.front().second == item.in &&
                    stop > item.in && stop <= item.out && item.out - stop <= 2 * 45000)
                    kept->sharedEndStop = true;
            }
            if (p->items != kept->items)
                p->title.note = "the same clips as " + kept->title.name + " in another order";
            else if (p->marks != kept->marks)
                p->title.note = "the same as " + kept->title.name + " with other chapter marks";
            else
                p->title.note = "the same as " + kept->title.name;
        }
    }
    // 3. The minimum length
    std::vector<Playlist*> titles;
    for (Playlist* p : left)
    {
        if (!p->title.note.empty())
            continue;
        if (p->title.seconds < minSeconds)
            result.shortOnes.push_back(p->title.name);
        else
            titles.push_back(p);
    }
    // A disc of short pieces only, as a trailer or a demonstration disc, has its titles all the same
    if (titles.empty() && !result.shortOnes.empty())
    {
        result.minApplied = false;
        result.shortOnes.clear();
        for (Playlist* p : left)
            if (p->title.note.empty())
                titles.push_back(p);
    }
    // 4. The main film plays the most footage, then has the most chapters, then the lowest number. A title that shares
    // most of its footage with the main film and is about as long is a version of it (seamless branching: another
    // cut, or the film with other title cards).
    //
    // ** A TITLE WITHOUT SOUND IS NO MAIN TITLE. ** A disc can hold a long playlist of one clip of video alone, such as
    // a plain picture shown behind the extras: it plays footage of its own as long as the film, and was listed as a
    // second main film. A film has sound, so a title with no audio track comes after those that have
    // one, and is listed as a title, not as a main one, where any title has sound.
    std::stable_sort(titles.begin(), titles.end(),
                     [](const Playlist* a, const Playlist* b)
                     {
                         if (a->title.hasAudio != b->title.hasAudio)
                             return a->title.hasAudio;
                         if (a->title.footage != b->title.footage)
                             return a->title.footage > b->title.footage;
                         return a->title.chapters > b->title.chapters;
                     });
    // A timed or browsable slide show can carry sound and last for hours.
    // Count each source interval once, as for footage. Keep these titles
    // accessible, but prefer a motion program when both are available.
    std::map<std::string, bool> slideClips;
    const auto slideShow = [&](const Playlist* p) {
        // A single picture may accompany an entire audio program.
        if (p->marks.size() < 2)
            return false;
        uint64_t slides = 0;
        for (const auto& [clip, intervals] : p->parts)
        {
            auto [it, inserted] = slideClips.try_emplace(clip, false);
            if (inserted)
            {
                const auto path = METADemuxer::findBluRayFile(dir, "CLIPINF", clip + ".clpi");
                CLPIParser info;
                if (!path.empty() && info.parse(path.c_str()))
                    it->second = info.application_type == 2 || info.application_type == 3;
            }
            if (it->second)
                for (const auto& [start, end] : intervals)
                    slides += end - start;
        }
        return 2 * slides > p->title.footage * 45000;
    };
    bool preferMotion = false;
    if (titles.size() > 1)
    {
        const auto first = std::find_if(titles.begin(), titles.end(), [&](const Playlist* p) {
            return p->title.hasAudio == titles.front()->title.hasAudio && !slideShow(p);
        });
        if (first != titles.end())
        {
            preferMotion = true;
            std::rotate(titles.begin(), first, first + 1);
        }
    }
    if (titles.size() > 1 && titles.front()->title.seconds - titles.front()->title.footage >= 600 - 0.5 / 45000)
    {
        const auto first = std::find_if(titles.begin() + 1, titles.end(),
                                        [&](const Playlist* p) { return singlePassOf(*p, *titles.front()); });
        if (first != titles.end())
            std::rotate(titles.begin(), first, first + 1);
    }
    if (titles.size() > 1 && !titles.front()->surround && titles.front()->items.size() >= 10)
    {
        auto match = titles.end();
        for (auto it = titles.begin() + 1; it != titles.end(); ++it)
            if (interruptedProgram(*titles.front(), **it))
            {
                if (match != titles.end())
                {
                    match = titles.end();
                    break;
                }
                match = it;
            }
        if (match != titles.end())
            std::rotate(titles.begin(), match, match + 1);
    }
    // A commentary or a stripped copy can have the lowest number or a little more
    // black at the end. Compare only the same ordered picture, never different cuts.
    if (!titles.empty())
    {
        const Playlist& first = *titles.front();
        auto best = titles.begin();
        for (auto it = titles.begin() + 1; it != titles.end(); ++it)
        {
            const Playlist& p = **it;
            if (!p.title.hasAudio || p.items.empty() || p.items.size() != first.items.size() ||
                p.title.footage < 0.99 * first.title.footage ||
                p.title.pictureLines != first.title.pictureLines || p.title.dynamicRange != first.title.dynamicRange ||
                p.title.dolbyVisionLayer != first.title.dolbyVisionLayer || p.title.angleClips != first.title.angleClips ||
                p.title.videoPid != first.title.videoPid || p.title.is3d != first.title.is3d)
                continue;
            const auto& last = p.items.back();
            const auto& end = first.items.back();
            if (last.clip != end.clip || last.in != end.in || last.out > end.out ||
                !std::equal(p.items.begin(), p.items.end() - 1, first.items.begin()))
                continue;
            // A full-length clip with only an opening mark can run past the authored ending.
            // Beyond the usual tolerance require the same streams and two matching end stops.
            if (end.out - last.out > 2 * 45000 &&
                !(first.marks.size() == 1 && first.marks.front().second == end.in && p.sharedEndStop &&
                  first.firstAudioPid >= 0 && p.firstAudioPid >= 0 && p.streams == first.streams))
                continue;
            const Playlist& current = **best;
            if (current.title.chapters <= 2 && p.title.chapters > 2 && (!current.losslessAudio || p.losslessAudio))
                best = it;
            else if (p.items == current.items && p.marks == current.marks)
            {
                // A regional playlist may hide tracks. Keep its first audio and every original PID, codec and
                // language when choosing a more complete stream table for the exact same picture and chapters.
                if ((p.losslessAudio && !current.losslessAudio) ||
                    (current.firstAudioPid >= 0 && p.firstAudioPid == current.firstAudioPid &&
                     p.tracks.size() > current.tracks.size() &&
                     std::includes(p.tracks.begin(), p.tracks.end(), current.tracks.begin(), current.tracks.end())))
                    best = it;
            }
        }
        std::rotate(titles.begin(), best, best + 1);
    }
    // A loop reel can outlast each separate episode. Require at least three
    // distinct, chaptered programs of comparable length and a combined
    // running time exceeding the reel. Keep unchaptered extras accessible.
    const auto episode = [](const Playlist* p) {
        return p->items.size() == 1 && p->title.chapters >= 3 && p->surround && p->itemAudio.front().size() >= 2 &&
               p->title.footage >= 600 && p->title.footage <= 3600;
    };
    bool series = false;
    const auto firstEpisode = std::find_if(titles.begin(), titles.end(), episode);
    if (firstEpisode != titles.end() && std::any_of(lists.begin(), lists.end(), [](const Playlist& p) {
            return p.loopReel;
        }))
    {
        const double seconds = (*firstEpisode)->title.footage;
        std::set<std::string> clips;
        double longestReel = 0;
        for (const Playlist& p : lists)
            if (p.loopReel)
                longestReel = (std::max)(longestReel, p.title.footage);
        for (const Playlist* p : titles)
            if (episode(p) && p->title.footage >= 0.9 * seconds &&
                p->title.pictureLines == (*firstEpisode)->title.pictureLines)
                clips.insert(p->items.front().clip);
        if (clips.size() >= 3 && clips.size() * 0.9 * seconds > longestReel &&
            std::none_of(titles.begin(), titles.end(), [seconds](const Playlist* p) {
                return !p->loopReel && p->title.footage > seconds * 1.2;
            }))
        {
            series = true;
            std::rotate(titles.begin(), firstEpisode, firstEpisode + 1);
        }
    }
    // A disc can hold more than one main title: the episodes of a series, or several films. Another title is one too
    // when it plays footage of its own (it is no version of a main title) for at least 75 % of the footage of the main
    // film and at least 15 minutes. Each is listed with its versions after it. The main film comes first and title=main
    // takes it, the other main titles follow in the order of the disc: a documentary or another cut as long as that
    // must not take the film's place. Where the main titles are all of one length (within 3 minutes), as the episodes
    // of a series disc, they are all in the order of the disc, and title=main takes the first: one episode was the
    // main film for being a second longer than the others.
    if (!titles.empty())
    {
        std::vector<Playlist*> mains{titles.front()};
        // A play-all of SD extras can be longer than the feature. Admit the longest
        // chaptered HD presentation with lossless sound to the picture comparison
        // even if the SD compilation pushes it below the normal duration threshold.
        const DiscTitle& longest = titles.front()->title;
        const Playlist* hdFeature = nullptr;
        if (longest.pictureLines > 0 && longest.pictureLines <= 576 && !titles.front()->losslessAudio)
        {
            for (const Playlist* p : titles)
                if (p->title.pictureLines >= 720 && p->losslessAudio && p->title.footage >= 1800 &&
                    p->title.footage >= longest.footage / 2 && p->title.chapters > longest.chapters)
                {
                    hdFeature = p;
                    break;
                }
        }
        std::map<const Playlist*, std::vector<Playlist*>> versionsOf;
        std::vector<Playlist*> others;
        for (size_t i = 1; i < titles.size(); ++i)
        {
            Playlist* p = titles[i];
            if ((preferMotion && p->title.footage >= 0.75 * longest.footage && slideShow(p)) ||
                (series && (p->loopReel || (!p->surround && p->title.chapters <= 2))))
            {
                others.push_back(p);
                continue;
            }
            const auto of = std::find_if(mains.begin(), mains.end(),
                                         [p](const Playlist* m) {
                                             return sharedFootage(*p, *m) >= 0.5 * p->title.footage &&
                                                    p->title.footage >= 0.75 * m->title.footage;
                                         });
            if (of != mains.end())
                versionsOf[*of].push_back(p);
            else if (p == hdFeature || (p->title.footage >= 0.75 * longest.footage && p->title.footage >= 900 &&
                                       (p->title.hasAudio || !longest.hasAudio) && !isCreditReel(*p, mains)))
                mains.push_back(p);
            else
                others.push_back(p);
        }
        // mains is by footage, the longest first
        const bool episodes = mains.front()->title.footage - mains.back()->title.footage <= 180;
        std::stable_sort(mains.begin() + (episodes ? 0 : 1), mains.end(),
                         [](const Playlist* a, const Playlist* b) { return a->title.name < b->title.name; });
        // ** OF SEVERAL MAIN TITLES, THE ONE WITH THE BEST PICTURE COMES FIRST. ** The main film was the title that
        // plays the most footage, whatever its picture: on a concert disc title=main took the documentary in standard
        // definition, 12 minutes longer than the concert in high definition, and on a disc that holds its film in SDR
        // and in HDR it took the SDR one, the first of two of one length. A main title with more lines, or with HDR
        // where the lines are the same, now comes before the others, which keep their order among themselves; main
        // titles of one picture, as the episodes of a series, stay as they were.
        {
            const auto picture = [](const Playlist* p)
            { return p->title.pictureLines * 4 + (p->title.dynamicRange > 0 ? p->title.dynamicRange : 0); };
            std::stable_sort(mains.begin(), mains.end(),
                             [&](const Playlist* a, const Playlist* b) { return picture(a) > picture(b); });
        }
        checkProgramOrder(mains, others);
        // The others by what they play, the longest first, counted in whole seconds as listed, and those of one length
        // in the order of the disc: the episodes of a series disc came in an order the parts of a second gave
        std::stable_sort(others.begin(), others.end(),
                         [](const Playlist* a, const Playlist* b)
                         {
                             const auto sa = llround(a->title.seconds), sb = llround(b->title.seconds);
                             return sa != sb ? sa > sb : a->title.name < b->title.name;
                         });
        // Playlists of the same play items (other audio or subtitles) stay together, the one with the most chapters
        // first: the others are then named as the same clips as it
        {
            std::vector<std::vector<Playlist*>> groups;
            for (Playlist* p : others)
            {
                auto g = std::find_if(groups.begin(), groups.end(), [p](const std::vector<Playlist*>& group)
                                      { return group.front()->items == p->items; });
                if (g == groups.end())
                    groups.push_back({p});
                else
                    g->push_back(p);
            }
            others.clear();
            for (auto& group : groups)
            {
                std::stable_sort(group.begin(), group.end(), [](const Playlist* a, const Playlist* b)
                                 { return a->title.chapters > b->title.chapters; });
                others.insert(others.end(), group.begin(), group.end());
            }
        }
        titles.clear();
        for (Playlist* m : mains)
        {
            m->title.note = "main film";
            m->title.isMain = true;
            titles.push_back(m);
            const std::string number = std::to_string(titles.size());
            const size_t firstVersion = titles.size();
            for (Playlist* p : versionsOf[m])
            {
                std::set<std::string> a, b;
                for (const auto& it : p->items) a.insert(it.clip);
                for (const auto& it : m->items) b.insert(it.clip);
                // The clips of this title that the main film does not play, counted as the clip column counts them,
                // by play item. Those of both sides were counted, so a title of 43 clips was said to have 46 that
                // differ when 23 were swapped for 23 others.
                size_t own = 0;
                for (const auto& it : p->items)
                    if (!b.count(it.clip))
                        ++own;
                // Another version with the same play items differs from it only in its streams, as the other titles
                // below are named after one before them with the same play items
                const auto same = std::find_if(titles.begin() + firstVersion, titles.end(),
                                               [p](const Playlist* v) { return v->items == p->items; });
                // The same play items with other streams (a copy with the same streams is left out above), the same
                // clips played in other parts, or another cut
                if (p->items == m->items)
                    p->title.note = "version of title " + number + ": the same clips, other audio or subtitles";
                else if (same != titles.end())
                    p->title.note = "version of title " + number + ": the same clips as title " +
                                    std::to_string(same - titles.begin() + 1) + ", other audio or subtitles";
                else if (a == b)
                    p->title.note = "version of title " + number + ": the same clips, other parts of them";
                else if (own == 0)
                    p->title.note = "version of title " + number + ": a part of its clips";
                else
                {
                    // ** WHERE A VERSION DIFFERS. ** The stretches of its own time in which it plays clips the main
                    // title does not play, and those clips, as the angles of a title are shown: the listing said only
                    // how many clips differ, not where, so another cut could not be found in it or played there.
                    double at = 0;
                    for (size_t k = 0; k < p->items.size(); ++k)
                    {
                        const Item& it = p->items[k];
                        const double length = (it.out - it.in) / 45000.0;
                        if (!b.count(it.clip))
                        {
                            if (k > 0 && !b.count(p->items[k - 1].clip) && !p->title.versionParts.empty())
                            {
                                p->title.versionParts.back().second = at + length;
                                p->title.versionClips.back() += "+" + it.clip + ".m2ts";
                            }
                            else
                            {
                                p->title.versionParts.emplace_back(at, at + length);
                                p->title.versionClips.push_back(it.clip + ".m2ts");
                            }
                        }
                        at += length;
                    }
                    p->title.versionOf = static_cast<int>(std::stoi(number));
                    p->title.note = "version of title " + number + ", " + std::to_string(own) + " of " +
                                    std::to_string(p->items.size()) + (p->items.size() == 1 ? " clip" : " clips") +
                                    (own == 1 ? " differs" : " differ");
                }
                titles.push_back(p);
            }
        }
        const size_t firstOther = titles.size();
        titles.insert(titles.end(), others.begin(), others.end());
        result.mainTitles = static_cast<int>(mains.size());
        // A title with the play items of one before it differs only in its streams
        for (size_t i = firstOther; i < titles.size(); ++i)
            for (size_t k = 0; k < i; ++k)
                if (titles[k]->items == titles[i]->items)
                {
                    titles[i]->title.note =
                        "the same clips as title " + std::to_string(k + 1) + ", other audio or subtitles";
                    break;
                }
    }
    // A title whose clips are not all there cannot be muxed whole: said in its note
    const std::string streamDir = discFolder(discFolder(root, "BDMV"), "STREAM") + getDirSeparator();
    bool someClipThere = false;  // not a set of the control files only (a listing of those is a use of its own)
    for (Playlist* p : titles)
    {
        std::set<std::string> missing;
        for (const Item& it : p->items)
        {
            if (missing.count(it.clip))
                continue;
            if (!fileExists(streamDir + it.clip + ".m2ts") &&
                !fileExists(streamDir + strToLowerCase(it.clip) + ".m2ts") &&
                !fileExists(streamDir + it.clip + ".M2TS"))
                missing.insert(it.clip);
            else
                someClipThere = true;
        }
        if (!missing.empty())
        {
            std::string list;
            for (const auto& c : missing)
            {
                list += (list.empty() ? "" : " ") + c + ".m2ts";
                p->title.missingClips.push_back(c + ".m2ts");
            }
            p->title.note += (p->title.note.empty() ? "" : "; ") + std::string("missing ") + list;
        }
        result.titles.push_back(p->title);
    }
    // Every playlist with a reason that is no title is left out
    const std::set<const Playlist*> kept(titles.begin(), titles.end());
    for (const auto& p : lists)
        if (!kept.count(&p) && !p.title.note.empty())
            result.leftOut.push_back(p.title);
    if (all)
    {
        // --all-playlists: every playlist as a title, the left out and the short ones after the others
        for (const auto& t : result.leftOut) result.titles.push_back(t);
        for (const auto& p : lists)
            if (std::find(result.shortOnes.begin(), result.shortOnes.end(), p.title.name) != result.shortOnes.end())
            {
                DiscTitle t = p.title;
                t.note = "under " + minutesText(minSeconds);
                result.titles.push_back(t);
            }
        result.leftOut.clear();
        result.shortOnes.clear();
    }
    for (size_t i = 0; i < result.titles.size(); ++i) result.titles[i].number = static_cast<int>(i + 1);
    // ** TITLE=MAIN TAKES A TITLE THAT CAN BE MUXED. ** Where title 1 misses clips, title=main took it, and the mux
    // stopped at the first clip that is not there. It takes the first version of title 1 (the titles right after it)
    // whose clips are all there now, and where there is none it stops at once and says why. It never takes an extra or
    // another main title: on a disc of several films or episodes that would be another film. The titles keep their
    // numbers and notes. A set of the control files only, without any clip, is listed as before.
    if (someClipThere && !result.titles.empty() && !result.titles.front().missingClips.empty())
    {
        result.mainChoice = 0;
        for (size_t k = 1; k < result.titles.size() && !result.titles[k].isMain; ++k)
        {
            const std::string& note = result.titles[k].note;
            const std::string prefix = "version of title 1";
            if (note.compare(0, prefix.size(), prefix) != 0 || note.size() == prefix.size() ||
                (note[prefix.size()] != ':' && note[prefix.size()] != ','))
                break;
            if (result.titles[k].missingClips.empty())
            {
                result.mainChoice = static_cast<int>(k + 1);
                break;
            }
        }
    }
    return result;
}

// "the clip 00800.m2ts is", "the clips 00800.m2ts and 00801.m2ts are"
static std::string missingText(const DiscTitle& title)
{
    const auto& m = title.missingClips;
    std::string names;
    for (size_t i = 0; i < m.size(); ++i) names += (i == 0 ? "" : i + 1 == m.size() ? " and " : ", ") + m[i];
    return (m.size() == 1 ? "the clip " : "the clips ") + names + (m.size() == 1 ? " is" : " are");
}

// What title=main takes where title 1 misses clips; empty where it takes title 1
static std::string mainChoiceText(const DiscTitles& t)
{
    if (t.titles.empty() || t.mainChoice == 1)
        return {};
    const DiscTitle& first = t.titles.front();
    if (t.mainChoice == 0)
        return "title=main is title 1 (" + first.name + "), and " + missingText(first) +
               " not in the folder, so it cannot be muxed. Copy the whole disc folder, or give the number of a title "
               "whose clips are all there.";
    const DiscTitle& chosen = t.titles[t.mainChoice - 1];
    return "title=main takes title " + std::to_string(chosen.number) + " (" + chosen.name +
           "), a version of title 1 whose clips are all there: in title 1 (" + first.name + ") " + missingText(first) +
           " not in the folder.";
}

// "The disc has 4 main titles: 1, 2, 3, 4. title=main takes title 1."
static std::string mainTitlesText(const DiscTitles& t)
{
    std::string numbers;
    for (const auto& title : t.titles)
        if (title.isMain)
            numbers += (numbers.empty() ? "" : ", ") + std::to_string(title.number);
    return "The disc has " + std::to_string(t.mainTitles) + " main titles: " + numbers + "." +
           (t.mainChoice == 1 ? " title=main takes title " + numbers.substr(0, numbers.find(',')) + "." : "");
}

std::string describeDiscTitles(const DiscTitles& t)
{
    std::ostringstream s;
    if (t.titles.empty())
        s << "No playlist of this disc is a title.\n";
    if (!t.minApplied)
        s << "No playlist of this disc is " << minutesText(t.minSeconds) << " long, so the shorter ones are listed.\n";
    const size_t width = t.titles.size() >= 10 ? 2 : 1;
    for (const auto& title : t.titles)
    {
        std::string langs;
        for (size_t i = 0; i < title.audio.size() && i < 8; ++i) langs += (i ? " " : "") + title.audio[i];
        if (title.audio.size() > 8)
            langs += " ...";
        std::string number = std::to_string(title.number);
        number.insert(0, width - (std::min)(width, number.size()), ' ');
        char line[160];
        snprintf(line, sizeof(line), "Title %s  %-11s %9s  %3zu %-8s  %4zu %-5s", number.c_str(), title.name.c_str(),
                 hms(title.seconds).c_str(), title.chapters, title.chapters == 1 ? "chapter" : "chapters", title.clips,
                 title.clips == 1 ? "clip" : "clips");
        s << line;
        if (!langs.empty())
            s << "  " << langs;
        if (title.is3d)
            s << "  3D";
        if (title.angles > 1)
            s << "  " << title.angles << " angles";
        if (!title.picture.empty())
            s << "  " << title.picture;
        if (!title.note.empty())
            s << "  (" << title.note << ")";
        s << '\n';
        s << anglePartsText(title.angleParts, title.angleClips);
        s << versionPartsText(title);
    }
    if (t.mainTitles > 1)
        s << '\n' << mainTitlesText(t) << '\n';
    if (const std::string choice = mainChoiceText(t); !choice.empty())
        s << (t.mainTitles > 1 ? "" : "\n") << choice << '\n';
    if (!t.leftOut.empty() || !t.shortOnes.empty())
    {
        s << "\nLeft out:\n";
        for (const auto& title : t.leftOut) s << "  " << title.name << ": " << title.note << '\n';
        if (!t.shortOnes.empty())
        {
            s << "  " << t.shortOnes.size() << (t.shortOnes.size() == 1 ? " playlist" : " playlists") << " under "
              << minutesText(t.minSeconds) << ": " << namesText(t.shortOnes) << '\n';
        }
        s << "--all-playlists lists them as titles, and --min-title-length=<seconds> sets the length a title needs.\n";
    }
    if (!t.titles.empty())
        s << "\nGive the playlist of a title as the source to list its tracks, or name the disc with title=<number> "
             "or title=main in a meta file.\n";
    return s.str();
}

void discTitlesToJson(const DiscTitles& t, jsonListing::Value& doc)
{
    doc.text("listing", "titles").text("disc", "Blu-ray");
    doc.seconds("minTitleSeconds", t.minSeconds).flag("minTitleApplied", t.minApplied);
    doc.number("mainTitles", t.mainTitles);
    doc.list("titles");  // there also when the disc has no title
    for (const DiscTitle& title : t.titles)
    {
        jsonListing::Value& o = doc.list("titles").addObject();
        o.number("number", title.number).text("playlist", title.name).text("file", title.playlist);
        o.seconds("durationSeconds", title.seconds);
        o.number("chapterCount", static_cast<int64_t>(title.chapters));
        o.number("clipCount", static_cast<int64_t>(title.clips));
        o.list("audioLanguages");
        for (const std::string& lang : title.audio) o.list("audioLanguages").addText(lang);
        o.flag("main", title.isMain);
        if (title.is3d)
            o.flag("is3d", true);
        o.number("angles", title.angles);
        if (!title.picture.empty())
            o.text("picture", title.picture);
        if (title.pictureLines > 0)
            o.number("pictureLines", title.pictureLines);
        if (!title.note.empty())
            o.text("note", title.note);
        // where the angles differ, and the clips of each angle there
        for (const auto& [start, end] : title.angleParts)
            o.list("angleParts").addObject().seconds("startSeconds", start).seconds("endSeconds", end);
        for (const auto& clips : title.angleClips)
        {
            jsonListing::Value& angle = o.list("angleClips").addList();
            for (const std::string& clip : clips) angle.addText(clip);
        }
        // a version of a main title: of which, and where it plays clips of its own
        if (title.versionOf > 0)
            o.number("versionOf", title.versionOf);
        for (size_t i = 0; i < title.versionParts.size(); ++i)
        {
            jsonListing::Value& part = o.list("versionParts").addObject();
            part.seconds("startSeconds", title.versionParts[i].first);
            part.seconds("endSeconds", title.versionParts[i].second);
            if (i < title.versionClips.size())
                part.text("clips", title.versionClips[i]);
        }
    }
    for (const DiscTitle& title : t.leftOut)
        doc.list("leftOut")
            .addObject()
            .text("playlist", title.name)
            .text("file", title.playlist)
            .text("reason", title.note);
    for (const std::string& name : t.shortOnes) doc.list("shortPlaylists").addText(name);
}

void addPictureLabels(DiscTitles& t, const std::string& root)
{
    const std::string streamDir = discFolder(discFolder(root, "BDMV"), "STREAM") + getDirSeparator();
    std::map<std::string, ClipPicture> read;  // the main titles of a disc can share their main clip
    for (auto& title : t.titles)
    {
        if (title.dynamicRange < 0)
            continue;  // no video
        ClipPicture clip;
        if (title.isMain && title.hevc && !title.mainClip.empty())
        {
            auto it = read.find(title.mainClip);
            if (it == read.end())
                it = read.emplace(title.mainClip, readClipPicture(clipFile(streamDir, title.mainClip), title.videoPid))
                         .first;
            clip = it->second;
        }
        title.picture = pictureLabel(title, clip);
    }
}

std::string discTitlePlaylist(const std::string& discPath, const std::string& title, const double minSeconds,
                              const bool all, const bool forListing)
{
    const std::string root = blurayDiscRoot(discPath);
    if (root.empty())
        throw std::runtime_error(discPath + " is no Blu-ray disc folder or image, so title=" + title +
                                 " names nothing in it");
    // Each line of a meta file that names the disc asks again: the titles are worked out once
    static std::map<std::string, DiscTitles> known;
    const std::string key = root + '|' + std::to_string(minSeconds) + (all ? "|all" : "");
    auto it = known.find(key);
    if (it == known.end())
        it = known.emplace(key, listDiscTitles(root, minSeconds, all)).first;
    const DiscTitles& t = it->second;
    const auto noteUnread = [&t]
    {
        if (!t.unread.empty())
            failedReads::note(t.unread);
    };
    if (!forListing || t.titles.empty())
        noteUnread();
    if (t.titles.empty())
        throw std::runtime_error(discPath +
                                 " has no title: every playlist is left out. List the disc to see why, and "
                                 "give a playlist instead");
    if (strToLowerCase(title) == "main")
    {
        if (t.mainChoice == 0)
            throw std::runtime_error(discPath + ": " + mainChoiceText(t).substr(0, mainChoiceText(t).size() - 1));
        if (t.mainTitles > 1)
            LTRACE(LT_INFO, 2, discPath << ": " << mainTitlesText(t));
        if (t.mainChoice != 1)
            LTRACE(LT_INFO, 2, discPath << ": " << mainChoiceText(t));
        return t.titles[t.mainChoice - 1].playlist;
    }
    const std::string digits = title.find_first_not_of("0123456789") == std::string::npos ? title : "";
    const int n = digits.empty() || digits.size() > 4 ? 0 : std::stoi(digits);
    if (n < 1 || n > static_cast<int>(t.titles.size()))
    {
        noteUnread();
        throw UsageError("title=" + title + " is not a title of " + discPath + ", which has " +
                         std::to_string(t.titles.size()) + (t.titles.size() == 1 ? " title" : " titles") +
                         ": give a number from 1 to " + std::to_string(t.titles.size()) + ", or main");
    }
    return t.titles[n - 1].playlist;
}
