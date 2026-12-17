// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "audioRepair.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <fs/systemlog.h>

#include "ac3Codec.h"
#include "audioConvert.h"
#include "bitStream.h"
#include "dtsStreamReader.h"
#include "dvLayerPicture.h"
#include "vod_common.h"

namespace discAudio
{
namespace
{
using Type = StreamType;
using Kind = Frame::Kind;
constexpr int MAX_GAP = 10 * 90000;

bool hd(Type type)
{
    return type == Type::AUDIO_DTS_HD || type == Type::AUDIO_DTS_HD_MA;
}

bool extension(const uint8_t* x, size_t n)
{
    return n >= 4 && !memcmp(x, "\x64\x58\x20\x25", 4);
}

size_t extensionSize(const uint8_t* x, size_t n)
{
    if (n < 10 || !extension(x, n))
        return 0;
    if (x[5] & 0x20)
        return 1 + ((x[6] & 1) << 19) + (x[7] << 11) + (x[8] << 3) + (x[9] >> 5);
    return 1 + ((x[6] & 31) << 11) + (x[7] << 3) + (x[8] >> 5);
}

bool dependent(const uint8_t* x, size_t size)
{
    return size >= 6 && x[0] == 11 && x[1] == 0x77 && (x[5] >> 3) > 10 && (x[2] >> 6) == 1;
}

// Blu-ray Dolby Digital Plus can add a dependent substream to a 5.1 AC-3
// presentation. Compare the complete channel map, even when compression metadata varies.
int dependentMap(Unit& u)
{
    const auto& f = u.frame;
    if (f.kind != Kind::AC3 || f.layout != 15 || f.rate != 48000 || u.data.size() < f.length + 10)
        return 0;
    auto* ext = u.data.data() + f.length;
    const auto size = u.data.size() - f.length;
    if (!dependent(ext, size) || (ext[2] & 0x38) || (ext[4] >> 4) != 3 || !(ext[4] & 14) ||
        AC3Codec::frameSizeAt(ext, ext + size) != static_cast<int>(size))
        return 0;
    BitStreamReader bits{};
    bits.setBuffer(ext + 5, ext + size);
    bits.skipBits(10);  // bsid, dialnorm
    if (bits.getBit())
        bits.skipBits(8);
    return bits.getBit() ? bits.getBits<uint16_t>(16) : 0;
}

// A PES length can describe only a fragment. Establish frame size and duration independently.
Frame inspect(Type type, const uint8_t* x, size_t n)
{
    Frame f;
    if (type == Type::AUDIO_LPCM)
    {
        if (n < 4 || (x[2] >> 4) > 11 || !(x[3] & 0xc0))
            return {};
        const int r = x[2] & 15;
        f.rate = r == 1 ? 48000 : r == 4 ? 96000 : r == 5 ? 192000 : 0;
        static constexpr int slots[] = {0, 2, 0, 2, 4, 4, 4, 4, 6, 6, 8, 8};
        f.channels = slots[x[2] >> 4];
        const int stride = f.channels * ((x[3] >> 6) == 1 ? 2 : 3);
        f.length = 4 + (x[0] << 8) + x[1];
        if (!stride || (f.length - 4) % stride)
            return {};
        f.layout = (x[2] << 8) | (x[3] & 0xc0);
        f.samples = static_cast<int>((f.length - 4) / stride);
        f.kind = Kind::PCM;
    }
    else if (type == Type::AUDIO_DTS || hd(type))
    {
        if (n < 11 || memcmp(x, "\x7f\xfe\x80\x01", 4))
            return {};
        static constexpr int rates[] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0,
                                        12000, 24000, 48000, 96000, 192000};
        static constexpr int channels[] = {1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 6, 6, 6, 7, 8, 8};
        const int mode = ((x[7] & 15) << 2) | (x[8] >> 6);
        const int lfe = (x[10] & 6) != 0;
        f.layout = 2 * mode + lfe;
        f.channels = mode < 16 ? channels[mode] + lfe : 0;
        f.rate = rates[(x[8] >> 2) & 15];
        f.samples = 32 * (1 + ((x[4] & 1) << 6) + (x[5] >> 2));
        f.length = 1 + ((x[5] & 3) << 12) + (x[6] << 4) + (x[7] >> 4);
        if (f.length < 11)
            return {};
        f.kind = Kind::DTS;
    }
    else
    {
        if (n < 8 || dependent(x, n))
            return {};
        const int len = AC3Codec::frameSizeAt(x, x + n);
        if (len < 8)
            return {};
        const bool plus = (x[5] >> 3) > 10;
        const int mode = plus ? (x[4] >> 1) & 7 : x[6] >> 5;
        const int at = 4 - 2 * ((mode & 1) && mode != 1) - 2 * ((mode & 4) != 0) - 2 * (mode == 2);
        const int lfe = plus ? x[4] & 1 : (x[6] >> at) & 1;
        static constexpr int rates[] = {48000, 44100, 32000, 0};
        static constexpr int blocks[] = {1, 2, 3, 6};
        static constexpr int channels[] = {2, 1, 2, 3, 3, 4, 4, 5};
        const int r = x[4] >> 6;
        f.rate = plus && r == 3 ? rates[(x[4] >> 4) & 3] / 2 : rates[r];
        f.samples = plus && r < 3 ? blocks[(x[4] >> 4) & 3] * 256 : 1536;
        f.channels = channels[mode] + lfe;
        f.layout = 2 * mode + lfe;
        f.length = len;
        f.kind = plus ? Kind::EAC3 : Kind::AC3;
    }
    return f;
}

bool attach(Unit& u, size_t clip, int64_t pts, const uint8_t* data, size_t size)
{
    if (pts < 0 || u.pts != pts || u.clip != clip || u.data.size() + size > 256 * 1024)
        return false;
    if ((u.frame.kind == Kind::DTS && extension(data, size)) ||
        ((u.frame.kind == Kind::AC3 || u.frame.kind == Kind::EAC3) && dependent(data, size)))
    {
        u.data.insert(u.data.end(), data, data + size);
        return true;
    }
    return false;
}

enum class Check { VALID, SHORT, UNSUPPORTED };

Check check(const Unit& u, Type type, bool coreOnly)
{
    const Frame& f = u.frame;
    if (u.pts < 0)
        return Check::UNSUPPORTED;
    if (u.broken || u.data.size() < f.length || u.data.size() < 4)
        return Check::SHORT;
    if (!f.step() || (90000LL * f.samples) % f.rate)
        return Check::UNSUPPORTED;
    size_t pos = f.length;
    if (f.kind == Kind::DTS && hd(type) && !coreOnly)
    {
        if (pos == u.data.size())
            return Check::SHORT;
        const size_t len = extensionSize(u.data.data() + pos, u.data.size() - pos);
        if (len < 10 || len > u.data.size() - pos)
            return Check::SHORT;
        pos += len;
    }
    else if (f.kind == Kind::AC3 || f.kind == Kind::EAC3)
    {
        const auto* x = u.data.data();
        while (pos < u.data.size() && dependent(x + pos, u.data.size() - pos))
        {
            const int len = AC3Codec::frameSizeAt(x + pos, x + u.data.size());
            if (len < 6 || static_cast<size_t>(len) > u.data.size() - pos)
                return Check::SHORT;
            pos += len;
        }
    }
    // Multiple independent frames per PES have only one reliable timestamp.
    return pos == u.data.size() ? Check::VALID : Check::UNSUPPORTED;
}

// The same grouping and length checks apply to potential donors and to the selected clip.
template <class Take>
void scan(const Clip& clip, Type type, bool coreOnly, bool opening, Take take, int64_t nearPts = -1)
{
    Unit u;
    auto send = [&] { return u.data.empty() || (check(u, type, coreOnly) == Check::VALID && take(u)); };
    const bool done = readPes(clip.file, clip.pid, opening, [&](int64_t pts, int id, Bytes& data)
    {
        if ((type == Type::AUDIO_TRUE_HD && id != 0x76) ||
            ((type == Type::AUDIO_EAC3 || type == Type::AUDIO_EAC3_SECONDARY) && u.data.empty() &&
             dependent(data.data(), data.size())))
            return true;
        if (hd(type) && extension(data.data(), data.size()) && (coreOnly || u.data.empty()))
            return true;
        if (attach(u, 0, pts, data.data(), data.size()))
            return true;
        if (!send())
            return false;
        u = {};
        u.pts = pts;
        u.frame = inspect(type, data.data(), data.size());
        u.data.swap(data);
        if (coreOnly && hd(type) && u.frame.length && u.frame.length < u.data.size())
            u.data.resize(u.frame.length);
        return true;
    }, nearPts);
    if (done)
        send();
}
}  // namespace

bool Frame::compatible(const Frame& f) const
{
    return kind == f.kind && samples == f.samples && rate == f.rate && layout == f.layout &&
           (kind == Kind::DTS || length == f.length);
}

bool Repair::supports(Type type, bool coreOnly)
{
    return type == Type::AUDIO_LPCM || type == Type::AUDIO_AC3 || type == Type::AUDIO_EAC3 ||
           type == Type::AUDIO_EAC3_SECONDARY || type == Type::AUDIO_DTS || hd(type) ||
           (type == Type::AUDIO_TRUE_HD && coreOnly);
}

Repair::Repair(Type type, std::vector<Clip> clips, std::string ffmpeg, bool coreOnly)
    : m_type(type), m_clips(std::move(clips)), m_ffmpeg(std::move(ffmpeg)), m_coreOnly(coreOnly)
{
}

int64_t Repair::time(const Unit& u) const
{
    const auto& clip = m_clips[u.clip];
    return clip.position + u.pts - clip.start;
}

bool Repair::quiet(Unit& candidate, Unit& model)
{
    const auto& f = model.frame;
    if (!f.compatible(candidate.frame) || check(candidate, m_type, m_coreOnly) != Check::VALID)
        return false;
    const char* format = f.kind == Kind::DTS ? "dts" : f.kind == Kind::AC3 ? "ac3" : "eac3";
    int channels = f.channels;
    int samples = f.samples;
    if (hd(m_type) && !m_coreOnly)
    {
        const auto describe = [](Unit& u)
        {
            return DTSStreamReader::inspectExtension(u.data.data() + u.frame.length, u.data.size() - u.frame.length);
        };
        const auto a = describe(model);
        const auto b = describe(candidate);
        using Profile = DTSStreamReader::DTSHD_SUBTYPE;
        const auto profile = m_type == Type::AUDIO_DTS_HD_MA ? Profile::DTS_SUBTYPE_MASTER_AUDIO
                                                             : Profile::DTS_SUBTYPE_HIGH_RES;
        // In a smoothed stream the previous XLL data can precede the next sync word.
        if ((a.type != profile && a.type != Profile::DTS_SUBTYPE_OTHER) || b.type != profile ||
            !a.rate || a.rate != b.rate || a.channels != b.channels || a.mask != b.mask ||
            a.depth != b.depth || a.rate % f.rate)
            return false;
        samples *= a.rate / f.rate;
        channels = a.channels;
    }
    else if (candidate.data.size() != candidate.frame.length || model.data.size() != f.length)
    {
        const int mapping = dependentMap(model);
        if (!mapping || mapping != dependentMap(candidate) || candidate.data.size() != model.data.size() ||
            model.data[f.length + 4] != candidate.data[candidate.frame.length + 4])
            return false;
        // Only accept a complete 7.1 decode, never the six-channel core alone.
        format = "eac3";
        channels = 8;
    }
    if (!audioConvert::quietFrame(m_ffmpeg, format, candidate.data, samples, channels))
        return false;
    m_silence = candidate;
    return true;
}

bool Repair::prepareSilence(Unit& model)
{
    if (m_tried)
        return !m_silence.data.empty();
    m_tried = true;
    const auto& f = model.frame;
    if (f.kind == Kind::PCM)
    {
        m_silence = model;
        std::fill(m_silence.data.begin() + 4, m_silence.data.end(), 0);
        return true;
    }
    m_ffmpeg = dvLayer::ffmpegToUse(m_ffmpeg);
    if (m_ffmpeg.empty())
        return false;
    // Never replace an HD presentation with just its lossy core. Dependent substreams
    // also require their own presentation and cannot use a standalone encoded frame.
    if ((!hd(m_type) || m_coreOnly) && model.data.size() == f.length)
    {
        const char* format = f.kind == Kind::DTS ? "dts" : f.kind == Kind::AC3 ? "ac3" : "eac3";
        const int bitrate = static_cast<int>(f.length * 8LL * f.rate / f.samples);
        Unit generated;
        generated.pts = 0;
        generated.data = audioConvert::encodeSilence(m_ffmpeg, format, f.rate, f.channels, bitrate);
        if (!generated.data.empty())
        {
            generated.frame = inspect(m_type, generated.data.data(), generated.data.size());
            if (generated.frame.length && generated.frame.length <= generated.data.size())
            {
                generated.data.resize(generated.frame.length);
                if (quiet(generated, model))
                    return true;
            }
        }
    }
    if (quiet(m_first, model))
        return true;
    const Clip& clip = m_clips[model.clip];
    int tried = 0;
    for (const auto& other : m_copies.find(clip, m_type))
    {
        if (other.file == m_clips[m_first.clip].file)
            continue;
        if (++tried > 8)
            break;
        scan(other, m_type, m_coreOnly, true, [&](Unit& u)
        {
            quiet(u, model);
            return false;
        });
        if (!m_silence.data.empty())
            return true;
    }
    return false;
}

// Require both preceding frames to match at their exact source timestamps, plus the
// retained fragment, and (for an interior hole) the following frame. Never rely on PID alone.
int Repair::recover(int count, const Unit* next, const Sink& sink)
{
    const auto& clip = m_clips[m_last.clip];
    const int step = m_last.frame.step();
    if (m_prev.clip != m_last.clip || m_prev.pts < 0 || m_last.pts != m_prev.pts + step)
        return 0;
    const bool interior = next && next->clip == m_last.clip;
    const auto& copies = m_copies.find(clip, m_type);
    // A range can start or end partway through a physical clip. Compare both full
    // CLPI clocks and restrict recovered samples to the requested portion below.
    const auto original = std::find_if(copies.begin(), copies.end(), [&](const Clip& c)
    {
        return extractFileName(c.file) == extractFileName(clip.file);
    });
    const auto& physical = original == copies.end() ? clip : *original;
    for (const auto& other : copies)
    {
        if (other.start != physical.start || std::abs(other.end - physical.end) > 2 ||
            extractFileName(other.file) == extractFileName(clip.file))
            continue;
        int anchors = 0;
        bool endMatch = !interior;
        std::vector<Unit> restored;
        scan(other, m_type, m_coreOnly, false, [&](const Unit& u)
        {
            if (u.pts < m_prev.pts)
                return true;
            if (u.pts != m_prev.pts + step * (anchors + static_cast<int>(restored.size())))
                return false;
            if (anchors < 2)
                return u.data == (anchors++ == 0 ? m_prev.data : m_last.data);
            if (interior && u.pts == next->pts)
            {
                endMatch = u.data == next->data;
                return false;
            }
            if (static_cast<int>(restored.size()) >= count || u.pts >= clip.end || !u.frame.compatible(m_last.frame) ||
                (u.data.size() == u.frame.length) != (m_last.data.size() == m_last.frame.length))
                return false;
            if (u.pts == m_fragment.pts && m_fragment.clip == m_last.clip &&
                (u.data.size() < m_fragment.data.size() ||
                 !std::equal(m_fragment.data.begin(), m_fragment.data.end(), u.data.begin())))
                return false;
            restored.push_back(u);
            return true;
        }, (interior || physical.end - clip.end > 2) ? m_prev.pts : -1);
        if (!endMatch || restored.empty())
            continue;
        flushLast(sink, false);
        for (auto& u : restored)
        {
            u.clip = m_last.clip;
            sink(u, m_next, Action::RECOVER);
            m_next += step;
        }
        recovered += static_cast<int64_t>(restored.size());
        LTRACE(LT_INFO, 2, "Audio PID " << clip.pid << ": recovered " << restored.size() << " frames of "
                                      << extractFileName2(clip.file) << " from " << extractFileName2(other.file) << ".");
        return static_cast<int>(restored.size());
    }
    return 0;
}

void Repair::fill(int64_t target, const Unit* next, const Sink& sink)
{
    const int step = m_last.frame.step();
    const auto delta = target - time(m_last) - step;
    // Rounding an independent frame count for each PlayItem would accumulate drift.
    // Only correct a real gap, rounding against the entire output clock.
    if (delta < step / 2 && m_fragment.pts < 0)
        return;
    const int64_t count = (target - m_next + step / 2) / step;
    if (count <= 0)
        return;
    const bool discontinuity = count * step > MAX_GAP || delta > MAX_GAP ||
                               (next && next->clip > m_last.clip + 1);
    const auto missing = count - (discontinuity ? 0 : recover(static_cast<int>(count), next, sink));
    // OUT_time alone is not evidence of lost audio. At EOF recover matching
    // original frames, but only synthesize sound for an observed fragment.
    if (!missing || (!next && m_fragment.pts < 0))
        return;
    flushLast(sink, true);
    pad(m_last, m_last.pts + step, missing, target, discontinuity, sink);
}

void Repair::pad(Unit& model, int64_t firstPts, int64_t missing, int64_t target, bool discontinuity, const Sink& sink)
{
    const auto& clip = m_clips[model.clip];
    const int step = model.frame.step();
    if (discontinuity || !prepareSilence(model))
    {
        unfilled += missing;
        m_next = target;
        LTRACE(LT_WARN, 2, "Warning: audio PID " << clip.pid << " could not fill " << missing << " frames at "
                            << extractFileName2(clip.file)
                            << (discontinuity ? " (timestamp discontinuity)." : " (no verified silence)."));
        return;
    }
    for (int64_t i = 0; i < missing; ++i)
    {
        m_silence.clip = model.clip;
        if (!i && model.frame.kind == Kind::PCM && m_fragment.pts == firstPts &&
            m_fragment.clip == model.clip && m_fragment.frame.compatible(model.frame) &&
            m_fragment.data.size() < m_silence.data.size())
        {
            Unit partial = m_silence;
            const size_t stride = (partial.data.size() - 4) / partial.frame.samples;
            const size_t end = 4 + (m_fragment.data.size() - 4) / stride * stride;
            std::copy_n(m_fragment.data.begin(), end, partial.data.begin());
            sink(partial, m_next, Action::PAD);
        }
        else
            sink(m_silence, m_next, Action::PAD);
        m_next += step;
    }
    padded += missing;
    LTRACE(LT_INFO, 2, "Audio PID " << clip.pid << ": padded " << missing << " frames ("
                                   << missing * step / 90.0 << " ms) at " << extractFileName2(clip.file) << ".");
}

void Repair::flushLast(const Sink& sink, bool splice)
{
    if (!m_deferred)
        return;
    m_deferred = false;
    bool changed = false;
    if (splice && m_prev.pts >= 0 && m_prev.clip == m_last.clip &&
        m_prev.pts + m_last.frame.step() == m_last.pts)
    {
        const auto a = m_prev.frame.length, b = m_last.frame.length;
        const int n = DTSStreamReader::closeXll(m_prev.data.data() + a, static_cast<int>(m_prev.data.size() - a),
                                               m_last.data.data() + b, static_cast<int>(m_last.data.size() - b));
        if (n > 0)
        {
            m_last.data.resize(b + n);
            changed = true;
            LTRACE(LT_INFO, 2, "Closed trailing DTS-HD MA frame at " << extractFileName2(m_clips[m_last.clip].file)
                                                                     << ", PTS " << m_last.pts << ".");
        }
    }
    sink(m_last, m_next - m_last.frame.step(), changed ? Action::REPAIR : Action::COPY);
}

void Repair::consume(const Sink& sink)
{
    if (m_pending.data.empty())
        return;
    Unit& u = m_pending;
    bool fixed = false;
    if (!m_disabled && !u.broken && u.frame.length != u.data.size() && m_last.clip == u.clip &&
        m_last.pts >= 0 && m_last.pts + m_last.frame.step() == u.pts &&
        (m_last.frame.kind == Kind::AC3 || m_last.frame.kind == Kind::EAC3) &&
        m_last.frame.length == u.data.size() && m_last.data.size() == u.data.size() &&
        AC3Codec::restoreFrameHeader(u.data.data(), static_cast<int>(u.data.size()), m_last.data.data()))
    {
        u.frame = inspect(m_type, u.data.data(), u.data.size());
        fixed = true;
        LTRACE(LT_INFO, 2, "Restored Dolby Digital frame header at PTS " << u.pts << ".");
    }
    const bool lostDependent = (m_type == Type::AUDIO_EAC3 || m_type == Type::AUDIO_EAC3_SECONDARY) &&
                               m_last.pts >= 0 && m_last.data.size() > m_last.frame.length &&
                               u.data.size() == u.frame.length && m_last.frame.compatible(u.frame) && !m_coreOnly;
    const auto status = lostDependent ? Check::SHORT : check(u, m_type, m_coreOnly);
    if (m_disabled || status == Check::UNSUPPORTED || u.clip >= m_clips.size())
    {
        if (!m_disabled)
            LTRACE(LT_WARN, 2, "Warning: audio repair stopped at PTS " << u.pts
                                << " (unsupported frame grouping or clock). Keeping the original stream.");
        flushLast(sink, false);
        m_disabled = true;
        sink(u, 0, Action::UNPARSED);
        return;
    }
    const auto at = time(u);
    if (status == Check::SHORT)
    {
        sink(u, at, Action::DAMAGED);
        if (m_fragment.pts < 0)
            std::swap(m_fragment, u);
        return;
    }
    const int step = u.frame.step();
    if (m_last.pts < 0)
    {
        m_first = u;
        m_next = at;
        // A normal initial delay is intentional. Only a timed fragment can prove
        // that the selected stream actually started before its first good frame.
        if (m_fragment.pts >= 0 && m_fragment.clip == u.clip && m_fragment.frame.compatible(u.frame) &&
            u.pts > m_fragment.pts && (u.pts - m_fragment.pts) % step == 0)
        {
            m_next = time(m_fragment);
            pad(u, m_fragment.pts, (at - m_next) / step, at, at - m_next > MAX_GAP, sink);
        }
    }
    else
    {
        const auto prev = time(m_last);
        // The author can put the same boundary frame on two independently rounded
        // clip clocks. Require actual overlap, a byte match, and enough accumulated
        // excess to justify removing it. Consecutive identical silence is otherwise valid.
        const bool repeated = at >= prev - step / 2 && at < prev + step / 2;
        const bool overlap = u.clip != m_last.clip && at >= prev && at < prev + step && m_next - at > step / 2;
        if ((repeated || overlap) && u.data == m_last.data)
        {
            flushLast(sink, false);
            sink(u, at, Action::OVERLAP);
            m_last.clip = u.clip;
            m_last.pts = u.pts;
            return;
        }
        if (!u.frame.compatible(m_last.frame) ||
            (u.data.size() == u.frame.length) != (m_last.data.size() == m_last.frame.length))
        {
            flushLast(sink, false);
            // Do not carry a silence template across a format change.
            m_silence = {};
            m_tried = false;
            m_first = u;
            m_next = at;
        }
        else
            fill(at, &u, sink);
    }
    flushLast(sink, m_fragment.pts >= 0);
    m_deferred = m_type == Type::AUDIO_DTS_HD_MA && !m_coreOnly;
    if (!m_deferred)
        sink(u, m_next, fixed ? Action::REPAIR : Action::COPY);
    m_next += step;
    m_fragment.pts = -1;
    std::swap(m_prev, m_last);
    std::swap(m_last, u);
}

void Repair::push(size_t clip, int64_t pts, const uint8_t* data, size_t size, const Sink& sink,
                  int64_t byte, bool broken)
{
    if (!size)
        return;
    if (hd(m_type) && extension(data, size) && m_coreOnly)
        return;
    if (attach(m_pending, clip, pts, data, size))
    {
        m_pending.broken |= broken;
        return;
    }
    consume(sink);
    m_pending.clip = clip;
    m_pending.pts = pts;
    m_pending.byte = byte;
    m_pending.frame = inspect(m_type, data, size);
    // An orphaned dependent packet or DTS extension cannot start a new frame.
    m_pending.broken = broken ||
                       ((m_type == Type::AUDIO_EAC3 || m_type == Type::AUDIO_EAC3_SECONDARY) &&
                        dependent(data, size)) ||
                       (hd(m_type) && m_last.frame.kind == Kind::DTS && extension(data, size));
    if (m_coreOnly && hd(m_type) && m_pending.frame.length && m_pending.frame.length < size)
        size = m_pending.frame.length;
    m_pending.data.assign(data, data + size);
}

void Repair::finish(const Sink& sink)
{
    consume(sink);
    m_pending = {};
    if (!m_disabled && m_last.pts >= 0 && m_last.clip + 1 == m_clips.size())
    {
        const auto& clip = m_clips.back();
        if (m_fragment.pts >= 0 && m_fragment.clip == m_last.clip)
            fill(time(m_fragment) + m_last.frame.step(), nullptr, sink);
        else if (clip.end > 0)
            fill(clip.position + clip.end - clip.start, nullptr, sink);
    }
    flushLast(sink, m_fragment.pts >= 0);
    if ((recovered || padded || unfilled) && !m_clips.empty())
        LTRACE(LT_INFO, 2, "Audio PID " << m_clips.front().pid << " (frames): " << recovered << " recovered, "
                                       << padded << " padded, " << unfilled << " unfilled.");
}
}  // namespace discAudio
