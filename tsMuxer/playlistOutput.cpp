// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "playlistDemux.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include <fs/directory.h>
#include <fs/file.h>
#include <fs/systemlog.h>

#include "aac.h"
#include "ac3Codec.h"
#include "audioRepair.h"
#include "clipHash.h"
#include "dtsStreamReader.h"
#include "lpcmStreamReader.h"
#include "matroskaMuxer.h"
#include "mkvCopyStreamReader.h"
#include "mp3Codec.h"
#include "muxerManager.h"
#include "textstParser.h"
#include "trueHDRepair.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace playlist
{
namespace
{
using Type = StreamType;
constexpr int64_t SCALE = INTERNAL_PTS_FREQ / 90000;
constexpr size_t BLOCK = 256 * 1024;

struct Format
{
    const char* name;
    const char* ext;
};

Format format(const Type type, const Selection& s)
{
    switch (type)
    {
    case Type::VIDEO_H264: return {"V_MPEG4/ISO/AVC", "264"};
    case Type::VIDEO_MVC: return {"V_MPEG4/ISO/MVC", "mvc"};
    case Type::VIDEO_H265: return {"V_MPEGH/ISO/HEVC", "hevc"};
    case Type::VIDEO_MPEG1:
    case Type::VIDEO_MPEG2: return {"V_MPEG-2", "mpv"};
    case Type::VIDEO_VC1: return {"V_MS/VFW/WVC1", "vc1"};
    case Type::AUDIO_AAC: return {"A_AAC", "aac"};
    case Type::AUDIO_MPEG1:
    case Type::AUDIO_MPEG2: return {"A_MP3", "mp3"};
    case Type::AUDIO_LPCM: return {"A_LPCM", s.params.count("w64") ? "w64" : "wav"};
    case Type::AUDIO_AC3: return {"A_AC3", "ac3"};
    case Type::AUDIO_EAC3:
    case Type::AUDIO_EAC3_SECONDARY: return {"A_AC3", "ec3"};
    case Type::AUDIO_TRUE_HD:
        if (s.params.count("down-to-ac3"))
            return {"A_AC3", "ac3"};
        if (s.codec == "A_AC3" && !s.params.count("drop-ac3-core"))
            return {"A_AC3", "ac3+thd"};
        return {"A_MLP", "thd"};
    case Type::AUDIO_DTS:
    case Type::AUDIO_DTS_HD:
    case Type::AUDIO_DTS_HD_MA:
    case Type::AUDIO_DTS_HD_SECONDARY: return {"A_DTS", "dts"};
    case Type::SUB_PGS: return {"S_HDMV/PGS", "sup"};
    case Type::SUB_IGS: return {"S_HDMV/IGS", "igs"};
    case Type::SUB_TGS: return {"S_HDMV/TEXTST", "mks"};
    default: THROW(ERR_SOURCE, "Unsupported Blu-ray stream type " << static_cast<int>(type))
    }
}

void put32(uint8_t* p, int64_t ticks)
{
    const uint32_t value = static_cast<uint32_t>((std::max<int64_t>)(0, ticks));
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
}

int64_t clock33(const uint8_t* p)
{
    return (static_cast<int64_t>(p[0] & 1) << 32) | (static_cast<int64_t>(p[1]) << 24) |
           (p[2] << 16) | (p[3] << 8) | p[4];
}

bool begins(const vector<uint8_t>& bytes, const char* sig, size_t size)
{
    return bytes.size() >= size && memcmp(bytes.data(), sig, size) == 0;
}

// ADTS and MPEG audio may pack multiple frames into a PES or split one across PES.
struct FramedAudio : MpegAudioHeaderParser
{
    AACCodec aac;
    vector<uint8_t> pending;
    int64_t next = -1;

    template <class Emit>
    void push(bool adts, const Packet& packet, Emit emit)
    {
        const size_t carry = pending.size();
        pending.insert(pending.end(), packet.bytes.begin(), packet.bytes.end());
        size_t pos = 0;
        int64_t anchor = packet.pts, samples = 0;
        while (pending.size() - pos >= (adts ? AAC_HEADER_LEN : 4))
        {
            auto* x = pending.data() + pos;
            const int n = adts ? AACCodec::getFrameSize(x) : parseFrame(x, pending.data() + pending.size());
            if (n < (adts ? AAC_HEADER_LEN : 4))
                THROW(ERR_SOURCE, "Invalid audio frame header at byte " << packet.byte)
            if (static_cast<size_t>(n) > pending.size() - pos)
                break;
            if (adts && (!aac.decodeFrame(x, x + n) || aac.m_layer))
                THROW(ERR_SOURCE, "Invalid ADTS frame at byte " << packet.byte)
            const int rate = adts ? aac.m_sample_rate : m_mpaSampleRate;
            const int count = adts ? aac.m_samples : m_mpaFrameSamples;
            if (pos >= carry && anchor >= 0)
            {
                next = anchor;
                anchor = -1;
                samples = 0;
            }
            if (next < 0 || !rate || !count)
                THROW(ERR_SOURCE, "Missing audio clock at byte " << packet.byte)
            emit(x, n, next, count, rate, adts ? aac.m_channels : m_mpaChannels);
            const auto ticks = [rate](int64_t value) { return (value * 90000 + rate / 2) / rate; };
            next += ticks(samples + count) - ticks(samples);
            samples += count;
            pos += n;
        }
        if (pos >= carry && anchor >= 0)
            next = anchor;
        pending.erase(pending.begin(), pending.begin() + pos);
    }
};
}  // namespace

struct Output::State
{
    Piece& part;
    const Selection& choice;
    MuxerManager& owner;
    Type type;
    string path, baseName;
    File file;
    vector<uint8_t> buffer;
    int64_t shift = 0;
    size_t previous = SIZE_MAX;
    int64_t audioEnd = INT64_MIN;
    int64_t lastTime = INT64_MIN;
    int64_t previousCore = INT64_MIN;
    bool keepCore = false;
    bool videoEnd = false;
    // Decode order can put a future reference before the final selected B pictures.
    // Checkpoint only the suffix beyond the cut. A later in-range PTS commits it.
    struct VideoTail
    {
        int64_t bytes = -1, frames = 0, last = 0, packets = 0, end = 0;
    } tail;
    bool started = false;
    vector<bool> seen;
    std::unique_ptr<LPCMStreamReader> pcm;
    std::unique_ptr<FramedAudio> framed;
    std::unique_ptr<TrueHDRepair> repair;
    std::unique_ptr<discAudio::Repair> sound;
    int64_t reportedMissing = 0;
    TrueHdHeader mlp;
    MemoryBlock repaired;
    vector<uint8_t> scratch, style;
    std::unique_ptr<MatroskaCopyStreamReader> copy;
    std::unique_ptr<MatroskaMuxer> mks;
    vector<uint8_t> pgBefore;
    bool pgComplete = false;
    int64_t pgPresentation = -1;
    bool pgVisible = false;

    State(Piece& p, const Selection& sel, const string& dir, const string& ffmpeg, MuxerManager& manager)
        : part(p), choice(sel), owner(manager), type(p.spans.front().type), seen(p.spans.size())
    {
        const Format f = format(type, choice);
        if (sel.codec != f.name && sel.codec != "auto" &&
            !(type == Type::AUDIO_TRUE_HD && sel.codec == "A_AC3") &&
            !(type == Type::SUB_TGS && sel.codec == "S_TEXT/UTF8"))
            THROW(ERR_USAGE, "Requested " << sel.codec << " but the selected stream requires " << f.name)
        if (auto it = sel.params.find("timeshift"); it != sel.params.end())
            shift = parseTimeshiftToMs(it->second) * 90;
        p.codec = f.name;
        p.start = p.spans.front().start;
        p.end = p.spans.back().end;
        baseName = p.name;
        p.name += "." + string(f.ext);
        path = dir + p.name;
        if (type == Type::SUB_TGS)
            return;
        if (type == Type::AUDIO_AAC || type == Type::AUDIO_MPEG1 || type == Type::AUDIO_MPEG2)
            framed = std::make_unique<FramedAudio>();
        if (type == Type::AUDIO_LPCM)
        {
            pcm = std::make_unique<LPCMStreamReader>();
            pcm->setHeadersType(LPCMStreamReader::LPCMHeaderType::htM2TS);
            pcm->setDemuxMode(true);
            pcm->setDemuxToW64(sel.params.count("w64") != 0);
        }
        const bool fix = !sel.params.count("no-audio-repair");
        const bool coreOnly = sel.params.count("down-to-dts") || sel.params.count("down-to-ac3");
        if (fix && discAudio::Repair::supports(type, coreOnly))
        {
            vector<discAudio::Clip> clips;
            for (const auto& s : p.spans)
                clips.push_back({s.file, s.in, s.estimatedEnd ? 0 : s.out, s.start, s.pid});
            sound = std::make_unique<discAudio::Repair>(type, std::move(clips), ffmpeg, coreOnly);
        }
        if (fix && p.codec == "A_MLP" && !sel.params.count("no-truehd-repair"))
        {
            vector<string> files;
            vector<MPLSPlayItem> items;
            for (const auto& span : p.spans)
            {
                files.push_back(span.file);
                if (span.estimatedEnd)
                    continue;  // A raw file's PCR span cannot establish a missing tail.
                auto& item = items.emplace_back();
                item.fileName = extractFileName(span.file);
                item.IN_time = static_cast<uint32_t>(span.in / 2);
                item.OUT_time = static_cast<uint32_t>(span.out / 2);
                item.part.startCut = true;
                item.part.startPts = span.in;
                item.part.endPts = item.part.shownEnd = span.out;
            }
            repair = std::make_unique<TrueHDRepair>(p.spans.front().pid, files, items, ffmpeg);
        }
        if (!file.open(path.c_str(), File::ofWrite))
            THROW(ERR_OUTPUT, "Cannot open " << path)
    }

    void flush()
    {
        if (buffer.empty())
            return;
        // Inspect the first buffered HD audio block before it leaves memory. The
        // core channel count alone cannot describe an extension or object audio.
        if (part.bytes == static_cast<int64_t>(buffer.size()) && (type == Type::AUDIO_DTS_HD_MA ||
                                                                 type == Type::AUDIO_DTS_HD))
        {
            auto probe = buffer;
            DTSStreamReader dts;
            const auto desc = dts.checkStream(probe.data(), static_cast<int>(probe.size()),
                                              AbstractStreamReader::ContainerType::ctM2TS, static_cast<int>(type), 0);
            if (desc.codecInfo.codecID)
            {
                part.channels = dts.getChannels();
                part.profile = desc.streamDescr;
            }
        }
        if (file.write(buffer.data(), static_cast<uint32_t>(buffer.size())) != static_cast<int>(buffer.size()))
            THROW(ERR_OUTPUT, "Cannot write " << path)
        buffer.clear();
    }

    void write(const uint8_t* data, size_t n)
    {
        if (!n)
            return;
        if (buffer.size() + n > BLOCK)
            flush();
        if (n >= BLOCK)
        {
            if (file.write(data, static_cast<uint32_t>(n)) != static_cast<int>(n))
                THROW(ERR_OUTPUT, "Cannot write " << path)
        }
        else
            buffer.insert(buffer.end(), data, data + n);
        part.bytes += static_cast<int64_t>(n);
    }

    void mark(int64_t time, int samples = 0, int rate = 0)
    {
        if (!part.frames)
            part.first = part.last = time + shift;
        part.first = (std::min)(part.first, time + shift);
        part.last = (std::max)(part.last, time + shift);
        ++part.frames;
        part.samples += samples;
        if (rate)
        {
            part.sampleRate = rate;
            audioEnd = time + (samples * 90000LL + rate / 2) / rate;
        }
    }

    // TextST carries its own 33-bit start and end in the presentation segment,
    // even in a private_stream_2 PES without a PTS. Keep the complete segment,
    // including non-UTF-8 text and palette updates, as the Matroska block.
    void text(const Span& span, const Packet& p)
    {
        const auto* data = p.bytes.data();
        const auto tag = textst::segmentType(data, p.bytes.size());
        if (!tag)
            THROW(ERR_SOURCE, "Truncated TextST segment")
        const int n = 3 + (data[1] << 8) + data[2];
        if (tag == textst::SEGMENT_STYLE)
        {
            if (mks && (style.size() != static_cast<size_t>(n) || memcmp(style.data(), data, n)))
                THROW(ERR_SOURCE, "TextST dialog style changes within one output piece")
            style.assign(data, data + n);
            return;
        }
        if (tag != textst::SEGMENT_PRESENTATION || n < 15)
            THROW(ERR_SOURCE, "Invalid TextST presentation")
        const auto from = (std::max)(span.in, clock33(data + 3));
        const auto until = (std::min)(span.out, clock33(data + 8));
        if (from >= until)
            return;
        if (style.empty())
            THROW(ERR_SOURCE, "TextST has no dialog style segment")
        if (!mks)
        {
            copy = std::make_unique<MatroskaCopyStreamReader>("S_HDMV/TEXTST", style, vector<vector<uint8_t>>{}, 0);
            copy->setStreamIndex(1);
            mks = std::make_unique<MatroskaMuxer>(&owner);
            mks->setFileName(path, nullptr);
            Params params = choice.params;
            if (!params.count("lang") && !span.language.empty())
                params["lang"] = span.language;
            mks->intAddStream(span.file, "S_TEXT/UTF8", 1, params, copy.get());
            mks->openDstFile();
        }
        MediaPacket packet;
        packet.trackNo = 1;
        const int64_t local = from + span.offset() - part.spans.front().start + shift;
        if (local + until - from <= 0)
            return;
        packet.presentTime = packet.decodeTime = (std::max<int64_t>)(0, local) * SCALE;
        packet.shownDuration = (until - from + (std::min<int64_t>)(0, local)) * SCALE;
        // MatroskaCopyStreamReader prefixes every block with a big-endian
        // BlockAdditions length. TextST has no additions.
        scratch.resize(4 + n);
        std::fill_n(scratch.data(), 4, 0);
        memcpy(scratch.data() + 4, data, n);
        packet.payload = scratch.data();
        packet.payloadSize = n + 4;
        packet.packetFlags = MediaPacket::IS_IFRAME;
        packet.producer = copy.get();
        packet.codecNumber = copy->getCodecInfo().codecID;
        if (!mks->muxPacket(packet))
            THROW(ERR_OUTPUT, "Cannot write TextST to " << path)
        if (!part.frames)
        {
            bdmv::Sha256 hash;
            hash.add(style.data(), style.size());
            part.styleHash = hash.digest();
            part.cueStart = packet.presentTime / SCALE;
        }
        part.cueEnd = (std::max)(part.cueEnd, (packet.presentTime + packet.shownDuration) / SCALE);
        mark(from + span.offset());
    }

    void pcmFrame(const vector<uint8_t>& bytesIn, int64_t time)
    {
        scratch = bytesIn;
        if (scratch.size() < 4 || scratch.size() != static_cast<size_t>(4 + (scratch[0] << 8) + scratch[1]) ||
            (scratch[2] >> 4) > 11 || !(scratch[3] & 0xc0))
            THROW(ERR_SOURCE, "Invalid Blu-ray LPCM frame")
        const int bytes = (scratch[3] >> 6) == 1 ? 2 : 3;
        static constexpr int slots[] = {2, 2, 2, 2, 4, 4, 4, 4, 6, 6, 8, 8};
        if ((scratch.size() - 4) % (slots[scratch[2] >> 4] * bytes))
            THROW(ERR_SOURCE, "Incomplete LPCM sample")
        int offset = 0;
        const int n = pcm->demuxFrame(scratch.data(), scratch.data() + scratch.size(), offset);
        if (n <= 0 || !pcm->getChannels() || !pcm->getFreq() || n + offset > static_cast<int>(scratch.size()))
            THROW(ERR_SOURCE, "Invalid LPCM format")
        if (!part.frames)
        {
            uint8_t header[128]{};
            MediaPacket pkt;
            const int len = static_cast<BaseAbstractStreamReader*>(pcm.get())->writeAdditionData(
                header, header + sizeof(header), pkt, nullptr);
            write(header, len);
        }
        if (!pcm->isDemuxToW64() && part.bytes + n > UINT32_MAX)
            THROW(ERR_OUTPUT, "LPCM exceeds RIFF size limit. Add w64 to the track line.")
        write(scratch.data() + offset, n);
        part.channels = pcm->getChannels();
        part.bits = bytes * 8;
        mark(time, n / (bytes * part.channels), pcm->getFreq());
    }

    void lossless(const uint8_t* data, size_t size, int64_t time)
    {
        for (size_t off = 0; off < size;)
        {
            if (size - off < 4)
                THROW(ERR_SOURCE, "Short TrueHD access unit")
            const int n = TrueHdHeader::unitLength(data + off);
            if (n < 8 || static_cast<size_t>(n) > size - off)
                THROW(ERR_SOURCE, "Invalid TrueHD access unit length")
            if (n >= TRUEHD_FULL_HEADER_SIZE && !memcmp(data + off + 4, "\xf8\x72\x6f\xba", 4))
            {
                auto* unit = const_cast<uint8_t*>(data + off);
                if (!mlp.checkUnit(unit, unit + n))
                    THROW(ERR_SOURCE, "Invalid TrueHD major sync")
                part.channels = mlp.channels;
                if (mlp.substreamCount == 4 || part.profile.empty())
                    part.profile = mlp.substreamCount == 4 ? "TrueHD Atmos" : "TrueHD";
            }
            if (mlp.sampleRate)
            {
                write(data + off, n);
                mark(time, mlp.samplesPerUnit, mlp.sampleRate);
            }
            else
                part.dropped += n;
            off += n;
            time += 75;
        }
    }

    void thd(size_t i, const Packet& packet, int64_t time)
    {
        if (!repair)
        {
            lossless(packet.bytes.data(), packet.bytes.size(), time);
            return;
        }
        scratch = packet.bytes;
        repaired.clear();
        repair->write(repaired, i, packet.pts, scratch.data(), scratch.size());
        lossless(repaired.data(), repaired.size(), recordTrueHD(i, time));
    }

    void audioEvent(const char* action, size_t span, int64_t time, int64_t step, int64_t count = 1)
    {
        auto& events = part.audioEvents;
        if (!events.empty())
        {
            auto& last = events.back();
            if (last.span == span && last.start + last.duration == time && last.action == action)
            {
                last.duration += step * count;
                last.units += count;
                return;
            }
        }
        // Keep exact totals even on streams with a large number of isolated errors.
        if (events.size() < 4096)
            events.push_back({action, span, time, step * count, count});
        else
            part.eventsTruncated = true;
    }

    int64_t recordTrueHD(size_t i, int64_t time, bool closing = false)
    {
        const auto added = repair->filled() + repair->recovered() - part.padded - part.recovered;
        const auto start = closing ? time : time - added * 75;
        if (added)
        {
            const size_t origin = !closing && i && start < part.spans[i].start ? i - 1 : i;
            audioEvent(repair->filled() > part.padded ? "padded" : "recovered", origin, start, 75, added);
        }
        if (repair->fixed() > part.repaired)
            audioEvent("repaired", i, time, 75);
        part.repaired = repair->fixed();
        part.padded = repair->filled();
        part.recovered = repair->recovered();
        part.unfilled = repair->unfilled();
        return start;
    }

    void emitPreroll(const Span& s)
    {
        if (pgComplete && pgVisible)
        {
            write(pgBefore.data(), pgBefore.size());
            mark(s.start);
        }
        pgBefore.clear();
        pgVisible = pgComplete = false;
    }

    void graphics(const Span& s, const Packet& p, int64_t t)
    {
        const auto& x = p.bytes;
        // Object and palette segments can carry an earlier PTS than the PCS
        // that presents them. Keep the whole display set on one side of the cut.
        if (type == Type::SUB_PGS && x[0] == 0x16)
        {
            if (x.size() < 14)
                THROW(ERR_SOURCE, "Short PGS presentation segment")
            pgPresentation = p.pts;
            if (pgPresentation < s.in)
            {
                pgVisible = x[13] != 0;
                pgComplete = false;
                if (!pgVisible || (x[10] & 0xc0))
                    pgBefore.clear();
            }
            else if (pgPresentation == s.in)
            {
                pgComplete = false;
                pgBefore.clear();
            }
            else
                emitPreroll(s);
        }
        const auto pts = type == Type::SUB_PGS ? pgPresentation : p.pts;
        const bool before = pts < s.in;
        if (pts < 0 || pts >= s.out || (before && s.continuesPrevious))
            return;
        for (size_t i = 0; i < x.size();)
        {
            if (x.size() - i < 3)
                THROW(ERR_SOURCE, "Short graphics segment header")
            const size_t n = 3 + (x[i + 1] << 8) + x[i + 2];
            if (n > x.size() - i)
                THROW(ERR_SOURCE, "Incomplete graphics segment")
            if (type == Type::SUB_IGS)
            {
                if (!before)
                {
                    write(x.data() + i, n);
                    mark(t);
                }
            }
            else
            {
                const int64_t origin = part.spans.front().start;
                uint8_t header[] = {'P', 'G', 0, 0, 0, 0, 0, 0, 0, 0};
                put32(header + 2, (std::max)(s.start, t) + shift - origin);
                if (p.dts >= 0)
                    put32(header + 6, p.dts + s.offset() + shift - origin);
                if (before)
                {
                    if (pgBefore.size() + n > 32 * 1024 * 1024)
                        THROW(ERR_SOURCE, "PGS preroll buffer overflow")
                    pgBefore.insert(pgBefore.end(), header, header + 10);
                    pgBefore.insert(pgBefore.end(), x.begin() + i, x.begin() + i + n);
                    if (x[i] == 0x80)
                        pgComplete = true;
                }
                else
                {
                    write(header, sizeof(header));
                    write(x.data() + i, n);
                    if (x[i] == 0x16)
                        mark(t);
                }
            }
            i += n;
        }
    }

    void finishFile()
    {
        flush();
        if (pcm && !pcm->beforeFileCloseEvent(file))
            THROW(ERR_OUTPUT, "Cannot finalize the LPCM header of " << path)
        if (!file.close())
            THROW(ERR_OUTPUT, "Cannot close " << path)
    }

    // Raw audio cannot carry a gap in timestamps. Close the preceding file
    // and report the absolute position of the next continuous part.
    void audioGap(int64_t time, int64_t tolerance)
    {
        if (!part.frames || audioEnd == INT64_MIN || time <= audioEnd + tolerance ||
            (type == Type::AUDIO_TRUE_HD && !sound))
            return;
        const auto dir = extractFileDir(path);
        finishFile();
        part.end = audioEnd;
        part.success = true;
        part.gaps.push_back({audioEnd, time});
        auto& current = static_cast<FileResult&>(part);
        part.completed.push_back(std::move(current));
        current = FileResult();
        current.start = time;
        current.end = part.spans.back().end;
        current.codec = part.completed.back().codec;
        current.name = baseName + ".segment_" + std::to_string(part.completed.size() + 1) + "." +
                       format(type, choice).ext;
        path = dir + current.name;
        if (!file.open(path.c_str(), File::ofWrite))
            THROW(ERR_OUTPUT, "Cannot open " << path)
        if (pcm)
            pcm->setFirstFrame(true);
    }

    void damaged(const Packet& p, const string& reason)
    {
        const auto& span = part.spans[previous];
        // Keep diagnostics bounded even on a severely damaged track.
        if (part.damage.size() < 64)
            part.damage.push_back({span.item, span.pid, p.byte, p.bytes.size(), reason});
        part.dropped += p.bytes.size();
        ++part.resyncs;
    }

    void audio(const Packet& packet, int64_t time)
    {
        const auto& data = packet.bytes;
        const auto* x = data.data();
        if (pcm)
        {
            audioGap(time, 225);
            pcmFrame(packet.bytes, time);
            return;
        }
        if (part.codec == "A_DTS")
        {
            if (begins(data, "\x64\x58\x20\x25", 4))
            {
                if (!choice.params.count("down-to-dts") && (keepCore || previousCore == INT64_MIN))
                {
                    write(x, data.size());
                    if (previousCore == INT64_MIN)
                        mark(time);
                }
                return;
            }
            if (data.size() < 10 || !begins(data, "\x7f\xfe\x80\x01", 4))
                THROW(ERR_SOURCE, "Invalid DTS core sync")
            const int samples = 32 * (1 + ((x[4] & 1) << 6) + (x[5] >> 2));
            static constexpr int RATES[] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0,
                                            12000, 24000, 48000, 96000, 192000};
            const int rate = RATES[(x[8] >> 2) & 15];
            const size_t n = 1 + ((x[5] & 3) << 12) + (x[6] << 4) + (x[7] >> 4);
            if (!rate)
                THROW(ERR_SOURCE, "Invalid DTS core sample rate")
            if (n > data.size())
            {
                keepCore = false;
                damaged(packet, "Truncated DTS core");
                return;
            }
            audioGap(time, samples * 45000LL / rate);
            previousCore = time;
            keepCore = audioEnd == INT64_MIN || time + samples * 45000LL / rate >= audioEnd;
            if (!keepCore)
            {
                part.dropped += n;
                return;
            }
            write(x, choice.params.count("down-to-dts") ? n : data.size());
            mark(time, samples, rate);
            return;
        }
        if (data.size() < 6 || !begins(data, "\x0b\x77", 2))
            THROW(ERR_SOURCE, "Invalid Dolby Digital sync")
        const bool eac3 = (x[5] >> 3) > 10;
        static constexpr int rates[] = {48000, 44100, 32000, 0};
        static constexpr int blocks[] = {1, 2, 3, 6};
        const int index = x[4] >> 6;
        const int rate = eac3 && index == 3 ? rates[(x[4] >> 4) & 3] / 2 : rates[index];
        const int samples = eac3 && index < 3 ? blocks[(x[4] >> 4) & 3] * 256 : 1536;
        const int n = eac3 ? 2 * (1 + ((x[2] & 7) << 8) + x[3]) : AC3Codec::frameSizeAt(x, x + data.size());
        if (!rate || n < 6)
            THROW(ERR_SOURCE, "Invalid Dolby Digital frame length")
        if (static_cast<size_t>(n) > data.size())
        {
            damaged(packet, "Truncated Dolby Digital frame");
            return;
        }
        audioGap(time, samples * 45000LL / rate);
        if (audioEnd != INT64_MIN && time + samples * 45000LL / rate < audioEnd && !eac3)
        {
            part.dropped += data.size();
            return;
        }
        write(x, data.size());
        if (!eac3 || (x[2] >> 6) != 1)
            mark(time, samples, rate);
    }

    void noteMissing()
    {
        part.unfilled += sound->unfilled - reportedMissing;
        reportedMissing = sound->unfilled;
    }

    const discAudio::Repair::Sink emitAudio = [this](const discAudio::Unit& unit, int64_t time,
                                                    discAudio::Repair::Action action)
    {
        using Action = discAudio::Repair::Action;
        const auto& span = part.spans[unit.clip];
        if (action == Action::DAMAGED || action == Action::OVERLAP)
        {
            if (action == Action::DAMAGED && part.damage.size() < 64)
                part.damage.push_back({span.item, span.pid, unit.byte, unit.data.size(), "Incomplete audio frame"});
            part.dropped += unit.data.size();
            return;
        }
        if (action == Action::UNPARSED)
        {
            Packet packet;
            packet.bytes = unit.data;
            packet.byte = unit.byte;
            audio(packet, unit.pts + span.offset());
            return;
        }
        noteMissing();
        audioGap(time, unit.frame.step() / 2);
        if (action == Action::REPAIR)
        {
            audioEvent("repaired", unit.clip, time, unit.frame.step());
            ++part.repaired;
        }
        if (action == Action::RECOVER)
        {
            audioEvent("recovered", unit.clip, time, unit.frame.step());
            ++part.recovered;
        }
        if (action == Action::PAD)
        {
            audioEvent("padded", unit.clip, time, unit.frame.step());
            ++part.padded;
        }
        if (pcm)
            pcmFrame(unit.data, time);
        else
        {
            write(unit.data.data(), unit.data.size());
            if (type == Type::AUDIO_AC3 || type == Type::AUDIO_DTS || choice.params.count("down-to-ac3"))
                part.channels = unit.frame.channels;
            mark(time, unit.frame.samples, unit.frame.rate);
        }
    };

    void packet(size_t i, const Packet& p)
    {
        auto& s = part.spans[i];
        const bool video = isVideoStreamType(type);
        const auto t = p.pts + s.offset();
        if (p.pts >= 0 && video)
        {
            if (!s.lastInClip && p.pts >= s.videoEnd)
            {
                if (i == previous && !s.continuedByNext)
                    videoEnd = true;
                return;
            }
            if ((i == previous && videoEnd) || (!s.firstInClip && p.pts < s.videoStart))
                return;
            if (s.trimEnd && !s.lastInClip)
            {
                if (p.pts < s.out)
                    tail.bytes = -1;
                // If a future anchor became necessary, finish the earlier B
                // pictures it covers. Dropping just those leaves a visible jump.
                else if (tail.bytes < 0 && p.pts > s.lastPts)
                    tail = {part.bytes, part.frames, part.last, s.packets, p.pts};
                else if (tail.bytes >= 0 && p.pts > tail.last - s.offset() - shift)
                    tail.end = (std::min)(tail.end, p.pts);
            }
        }
        const bool graphicsTrack = type == Type::SUB_PGS || type == Type::SUB_IGS;
        if (p.pts >= 0 && !video && !graphicsTrack && !framed && type != Type::SUB_TGS &&
            ((!s.firstInClip && p.pts < s.in) || (!s.lastInClip && p.pts >= s.out)))
            return;
        if (i != previous)
        {
            if (previous != SIZE_MAX && type == Type::SUB_PGS)
                emitPreroll(part.spans[previous]);
            previous = i;
            videoEnd = false;
            pgPresentation = -1;
        }
        const bool core = p.substream == 0x76 || (p.substream < 0 && begins(p.bytes, "\x0b\x77", 2));
        if (type == Type::AUDIO_TRUE_HD &&
            ((part.codec == "A_MLP" && core) || (choice.params.count("down-to-ac3") && !core)))
            return;
        if (!p.error.empty() && !(sound && p.expected > 0 && p.pts >= 0 && !p.bytes.empty()))
        {
            if (part.codec == "A_MLP" && repair && p.expected > 0 && !p.bytes.empty())
            {
                damaged(p, p.error);
                return;
            }
            THROW(ERR_SOURCE, p.error << " at byte " << p.byte << ", PID " << s.pid)
        }
        if (p.bytes.empty())
            return;
        if (s.pmtMissing && !seen[i])
        {
            if (type == Type::AUDIO_AC3 &&
                (!begins(p.bytes, "\x0b\x77", 2) || p.bytes.size() < 6 || (p.bytes[5] >> 3) > 10))
                THROW(ERR_SOURCE, "Expected an AC-3 frame on PID " << s.pid << " absent from PMT")
            if (video && !begins(p.bytes, "\0\0\1", 3) && !begins(p.bytes, "\0\0\0\1", 4))
                THROW(ERR_SOURCE, "Expected a video start code on PID " << s.pid << " absent from PMT")
        }
        seen[i] = true;
        ++s.packets;
        if (p.pts >= 0)
        {
            if (s.firstPts < 0 || p.pts < s.firstPts)
                s.firstPts = p.pts;
            s.lastPts = (std::max)(s.lastPts, p.pts);
        }
        if (type == Type::SUB_TGS)
            text(s, p);
        else if (framed)
            framed->push(type == Type::AUDIO_AAC, p,
                         [&](const uint8_t* x, int n, int64_t pts, int count, int rate, int channels)
                         {
                             if ((!s.firstInClip && pts < s.in) || (!s.lastInClip && pts >= s.out))
                                 return;
                             const auto time = pts + s.offset();
                             audioGap(time, count * 45000LL / rate);
                             if (part.sampleRate && part.sampleRate != rate)
                                 THROW(ERR_SOURCE, "Audio sample rate changed on PID " << s.pid)
                             part.channels = channels;
                             write(x, n);
                             mark(time, count, rate);
                         });
        else if (p.pts < 0)
        {
            if (video && started && !videoEnd)
                write(p.bytes.data(), p.bytes.size());
            else if (!video)
                THROW(ERR_SOURCE, "Missing PES timestamp at byte " << p.byte)
        }
        else if (video)
        {
            if (!started)
            {
                const auto& x = p.bytes;
                if (x.size() < 4 || x[0] || x[1] || (x[2] != 1 && (x[2] || x[3] != 1)))
                    THROW(ERR_SOURCE, "Missing video start code at byte " << p.byte)
                started = true;
            }
            write(p.bytes.data(), p.bytes.size());
            mark(t);
        }
        else if (graphicsTrack)
            graphics(s, p, t);
        else if (type == Type::AUDIO_TRUE_HD && !choice.params.count("down-to-ac3"))
        {
            if (part.codec == "A_MLP")
                thd(i, p, t);
            else
            {
                write(p.bytes.data(), p.bytes.size());
                if (!core)
                {
                    if (p.bytes.size() >= TRUEHD_FULL_HEADER_SIZE && !memcmp(p.bytes.data() + 4, "\xf8\x72\x6f\xba", 4))
                    {
                        scratch = p.bytes;
                        mlp.checkUnit(scratch.data(), scratch.data() + scratch.size());
                    }
                    mark(t, mlp.samplesPerUnit, mlp.sampleRate);
                }
            }
        }
        else if (sound)
            sound->push(i, p.pts, p.bytes.data(), p.bytes.size(), emitAudio, p.byte, !p.error.empty());
        else
            audio(p, t);
        lastTime = t;
    }

    void close()
    {
        if (framed && !framed->pending.empty())
            THROW(ERR_SOURCE, "Incomplete audio frame at the end of " << choice.label())
        if (tail.bytes >= 0)
        {
            // Only a suffix is discarded. Never punch holes in the decoding order.
            const auto discard = static_cast<size_t>(part.bytes - tail.bytes);
            if (discard <= buffer.size())
                buffer.resize(buffer.size() - discard);
            else
            {
                buffer.clear();
                if (!file.truncate(tail.bytes))
                    THROW(ERR_OUTPUT, "Cannot trim the video tail of " << path)
            }
            part.bytes = tail.bytes;
            part.frames = tail.frames;
            part.last = tail.last;
            auto& s = part.spans.back();
            s.packets = tail.packets;
            s.lastPts = part.last - s.offset() - shift;
            if (tail.end > s.lastPts)
                s.videoEnd = tail.end;
        }
        for (size_t i = 0; i < seen.size(); ++i)
        {
            const auto& s = part.spans[i];
            if (s.pmtMissing && !seen[i])
            {
                part.fail(s, "PID " + std::to_string(s.pid) + " absent from PMT and no usable PES in " + s.file);
                THROW(ERR_SOURCE, part.error)
            }
        }
        if (sound)
        {
            sound->finish(emitAudio);
            noteMissing();
        }
        if (repair)
        {
            repaired.clear();
            repair->finish(repaired);
            const auto start = audioEnd == INT64_MIN ? lastTime + 75 : audioEnd;
            recordTrueHD(part.spans.size() - 1, start, true);
            lossless(repaired.data(), repaired.size(), start);
        }
        if (type == Type::SUB_PGS)
            emitPreroll(part.spans.back());
        if (!part.frames && (type == Type::SUB_PGS || type == Type::SUB_TGS || type == Type::SUB_IGS))
        {
            if (type != Type::SUB_TGS)
            {
                file.close();
                deleteFile(path);
            }
            part.empty = true;
            return;
        }
        if (!part.frames)
            THROW(ERR_SOURCE, "No complete frames for " << choice.label() << " in the selected interval")
        if (isVideoStreamType(type) || isAudioStreamType(type))
            for (size_t i = 0; i < seen.size(); ++i)
                if (!seen[i])
                {
                    part.fail(part.spans[i], "No packets for the selected PID in this PlayItem");
                    THROW(ERR_SOURCE, part.error)
                }
        if (mks)
        {
            if (!mks->doFlush() || !mks->close())
                THROW(ERR_OUTPUT, "Cannot finish " << path)
            File result;
            if (!result.open(path.c_str(), File::ofRead | File::ofDryRead) || !result.size(&part.bytes))
                THROW(ERR_OUTPUT, "Cannot verify " << path)
            return;
        }
        // Allow one 32 ms AC-3 frame of boundary rounding. A PCR estimate
        // cannot establish the length of an absent tail.
        if (audioEnd != INT64_MIN && !part.spans.back().estimatedEnd && audioEnd < part.end - 2880)
        {
            part.earlyEndTicks = part.end - audioEnd;
            const auto& last = part.spans.back();
            LTRACE(LT_WARN, 2, "Audio PID " << last.pid << " ended " << part.earlyEndTicks / 90.0
                                            << " ms early in " << last.file << ". No trailing silence added.");
            part.gaps.push_back({audioEnd, part.end});
            part.end = audioEnd;
        }
        finishFile();
    }
};

Output::Output(Piece& piece, const Selection& choice, const string& dir, const string& ffmpeg, MuxerManager& owner)
    : state(std::make_unique<State>(piece, choice, dir, ffmpeg, owner))
{
}

Output::~Output() = default;

void Output::packet(const size_t span, const Packet& packet) { state->packet(span, packet); }
void Output::close() { state->close(); }
}  // namespace playlist
