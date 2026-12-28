// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#include "trueHDRepair.h"

#include <algorithm>
#include <cstring>

#include <fs/systemlog.h>

#include "abstractDemuxer.h"
#include "audioConvert.h"
#include "dvLayerPicture.h"
#include "vod_common.h"

namespace
{
// 40 samples at 48 kHz, 80 at 96 kHz or 160 at 192 kHz.
constexpr int STEP = 75;  // 90 kHz ticks
constexpr int MAX_GAP = 12000;  // a ten second discontinuity is more likely to be a different clock
constexpr size_t SEED_UNITS = 32;

bool isTrueHDMajorSync(const uint8_t* data, const size_t size)
{
    return size >= TRUEHD_FULL_HEADER_SIZE && memcmp(data + 4, "\xf8\x72\x6f\xba", 4) == 0;
}

template <class Take>
bool readUnits(const std::string& name, const int pid, const bool opening, Take take)
{
    return discAudio::readPes(name, pid, opening, [&](int64_t pts, int id, discAudio::Bytes& unit)
    {
        return id != 0x72 || unit.size() < 8 || TrueHdHeader::unitLength(unit.data()) != static_cast<int>(unit.size()) ||
               take(pts, unit);
    });
}

// A TrueHD restart carries a check of the preceding decoded samples. At a splice
// it is the new, generated restart that must describe the preceding real samples.
// Never alter an intact source AU to hide a failed check.
struct Restart
{
    size_t offset, length;
    int channels;
    int crcPos;
    int order[8]{};
};

unsigned bits(const uint8_t* p, int at, int n)
{
    unsigned v = 0;
    while (n-- > 0)
    {
        v = (v << 1) | ((p[at / 8] >> (7 - at % 8)) & 1);
        ++at;
    }
    return v;
}

void putByte(uint8_t* p, int at, const uint8_t value)
{
    for (int i = 7; i >= 0; --i, ++at)
    {
        const int shift = 7 - at % 8;
        p[at / 8] = static_cast<uint8_t>((p[at / 8] & ~(1 << shift)) | (((value >> i) & 1) << shift));
    }
}

uint8_t crc(const uint8_t* p, const int first, const int end, const uint8_t poly, uint8_t r)
{
    for (int i = first; i < end; ++i)
        r = static_cast<uint8_t>((r << 1) ^ (r & 128 ? poly : 0) ^ ((p[i / 8] >> (7 - i % 8)) & 1));
    return r;
}

// Only standard channel-based presentations with verifiable headers. Object
// metadata and unrecognised extension data are opaque and kept byte for byte.
std::vector<Restart> restarts(const std::vector<uint8_t>& group)
{
    if (group.size() < 32 || !isTrueHDMajorSync(group.data(), group.size()))
        return {};
    const size_t size = TrueHdHeader::unitLength(group.data());
    if (size > group.size())
        return {};
    const int n = group[20] >> 4;
    size_t pos = 32 + ((group[29] & 1) ? 2 + (group[30] >> 4) * 2 : 0);
    std::vector<size_t> ends{0};
    for (int i = 0; i < n; ++i)
    {
        if (pos + 2 > size || !(group[pos] & 0x20))
            return {};
        ends.push_back(TrueHdHeader::unitLength(group.data() + pos));
        pos += group[pos] & 0x80 ? 4 : 2;
    }
    std::vector<Restart> result;
    for (int i = 0; i < n; ++i)
    {
        if (pos + ends[i + 1] > size || ends[i + 1] < ends[i] + 19)
            break;
        Restart r{pos + ends[i], ends[i + 1] - ends[i], 0, 0};
        const auto* data = group.data() + r.offset;
        if (bits(data, 0, 15) != 0x78f5)
            continue;
        r.channels = 1 + static_cast<int>(bits(data, 40, 4));
        if (r.channels != 2 && r.channels != 6 && r.channels != 8)
            continue;
        r.crcPos = 115 + 6 * r.channels;
        if (r.crcPos + 8 > static_cast<int>(r.length - 2) * 8 ||
            crc(data, 2, r.crcPos, 0x1d, 0) != bits(data, r.crcPos, 8) ||
            crc(data, 0, static_cast<int>(r.length - 2) * 8, 0x63, 0xa2) != data[r.length - 1])
            continue;
        int used = 0;
        for (int ch = 0; ch < r.channels; ++ch)
        {
            const int id = static_cast<int>(bits(data, 115 + 6 * ch, 6));
            if (id >= r.channels || (used & (1 << id)))
                return {};
            used |= 1 << id;
            // TrueHD orders sides before backs. FFmpeg returns native channel order.
            static constexpr int ORDER_71[] = {0, 1, 2, 3, 6, 7, 4, 5};
            r.order[ch] = r.channels == 8 ? ORDER_71[id] : id;
        }
        result.push_back(r);
    }
    return result;
}

std::vector<uint8_t> sampleChecks(const std::string& ffmpeg, const std::vector<uint8_t>& group,
                                  const Restart& r, const TrueHdHeader& codec)
{
    const auto pcm = audioConvert::decodeTrueHD(ffmpeg, group, r.channels == codec.channels ? 0 : r.channels);
    const size_t step = codec.samplesPerUnit * r.channels * 4;
    if (!step || pcm.size() % step)
        return {};
    std::vector<uint8_t> checks;
    uint32_t check = 0;
    for (size_t i = 0; i < pcm.size(); i += r.channels * 4)
    {
        for (int ch = 0; ch < r.channels; ++ch)
        {
            const uint8_t* p = pcm.data() + i + r.order[ch] * 4;
            check ^= static_cast<uint32_t>(p[1] | (p[2] << 8) | (p[3] << 16)) << ch;
        }
        if ((i + r.channels * 4) % step == 0)
            checks.push_back(static_cast<uint8_t>(check ^ (check >> 8) ^ (check >> 16) ^ (check >> 24)));
    }
    return checks;
}

void setCheck(std::vector<uint8_t>& block, const Restart& r, uint8_t check)
{
    auto* data = block.data() + r.offset;
    putByte(data, 91, check);
    putByte(data, r.crcPos, crc(data, 2, r.crcPos, 0x1d, 0));
    uint8_t parity = 0xa9;
    for (size_t i = 0; i < r.length - 2; ++i) parity ^= data[i];
    data[r.length - 2] = parity;
    data[r.length - 1] = crc(data, 0, static_cast<int>(r.length - 2) * 8, 0x63, 0xa2);
}
}  // namespace

TrueHDRepair::TrueHDRepair(const int pid, const std::vector<std::string>& files,
                           const std::vector<MPLSPlayItem>& items, const std::string& ffmpeg)
    : m_pid(pid), m_clips(discAudio::clips(pid, files, items, StreamType::AUDIO_TRUE_HD)), m_ffmpeg(ffmpeg)
{
}

// Repair a damaged size word only when the PES length, last substream end and
// original parity all agree. A short payload with missing samples cannot pass this test.
bool TrueHDRepair::fixLength(uint8_t* data, const size_t size) const
{
    if (size < TRUEHD_FULL_HEADER_SIZE || size > 8190 || (size & 1) || isTrueHDMajorSync(data, size) ||
        !m_codec.substreamCount)
        return false;
    size_t pos = 4, end = 0;
    for (int i = 0; i < m_codec.substreamCount; ++i)
    {
        if (pos + 2 > size || !(data[pos] & 0x40))
            return false;
        const int next = TrueHdHeader::unitLength(data + pos);
        if (static_cast<size_t>(next) < end)
            return false;
        end = next;
        pos += data[pos] & 0x80 ? 4 : 2;
    }
    if (pos + end != size)
        return false;
    const uint8_t hi = data[0], lo = data[1];
    data[0] = static_cast<uint8_t>((hi & 0xf0) | (size >> 9));
    data[1] = static_cast<uint8_t>(size >> 1);
    if (m_codec.checkMinorSyncParity(data, data + size))
        return true;
    data[0] = hi;
    data[1] = lo;
    return false;
}

// Equal PID and duration alone prove nothing. Require matching clip clocks
// (CLPI and MPLS can round OUT by one 45 kHz tick), two consecutive byte-identical
// AUs at their original PTS and uninterrupted times after the match.
bool TrueHDRepair::recover(MemoryBlock& out, const int missing)
{
    const auto& clip = m_clips[m_clip];
    if (m_prev.pts < 0 || m_last.pts - m_prev.pts != STEP || clip.end - m_last.pts > MAX_GAP * STEP)
        return false;
    for (const auto& copy : m_copies.find(m_clips[m_clip], StreamType::AUDIO_TRUE_HD))
    {
        const auto& other = copy.file;
        if (copy.start != clip.start || std::abs(copy.end - clip.end) > 2 ||
            extractFileName(other) == extractFileName(clip.file))
            continue;
        int matches = 0, count = 0;
        Bytes restored;
        TrueHdHeader codec = m_codec;
        const bool ok = readUnits(other, m_pid, false, [&](const int64_t pts, Bytes& data)
        {
            if (pts < m_prev.pts)
                return true;
            if (pts != m_prev.pts + (matches + count) * STEP)
                return false;
            if (matches < 2)
            {
                const auto& anchor = matches == 0 ? m_prev : m_last;
                ++matches;
                return data == anchor.data;
            }
            // MPLS can round OUT one 45 kHz tick below the donor CLPI. Keep
            // the final dependent unit in that sliver only with its end-of-stream
            // marker and zero discard padding. The next gap absorbs the one AU.
            if (pts == clip.end && (pts >= copy.end || isTrueHDMajorSync(data.data(), data.size()) ||
                                    memcmp(data.data() + data.size() - 6, "\xd2\x34\xe0\x00", 4)))
                return true;
            if (count >= missing + 2 || pts > clip.end || data.size() < TRUEHD_FULL_HEADER_SIZE ||
                !codec.checkUnit(data.data(), data.data() + data.size()) ||
                codec.sampleRate != m_codec.sampleRate || codec.channels != m_codec.channels)
                return false;
            restored.insert(restored.end(), data.begin(), data.end());
            ++count;
            return true;
        });
        if (!ok || !count || count < missing - 1)
            continue;
        out.append(restored.data(), restored.size());
        m_recovered += count;
        m_count += count;
        LTRACE(LT_INFO, 2, "TrueHD PID " << m_pid << ": recovered " << count << " units of "
                                        << extractFileName2(clip.file) << " from " << extractFileName2(other) << ".");
        return true;
    }
    return false;
}

// A selection may start well into a film. A quiet opening on the same disc is
// usable only after verifying the channel assignments, substreams and decoded peak.
bool TrueHDRepair::findQuietOpening(const std::string& ffmpeg)
{
    if (ffmpeg.empty() || m_seed.size() < TRUEHD_FULL_HEADER_SIZE)
        return false;
    int tried = 0;
    for (const auto& copy : m_copies.find(m_clips[m_clip], StreamType::AUDIO_TRUE_HD))
    {
        if (copy.file == m_clips.front().file)
            continue;
        if (++tried > 8)
            break;
        Bytes candidate;
        std::vector<size_t> offsets{0};
        int64_t previous = -1;
        readUnits(copy.file, m_pid, true, [&](const int64_t pts, const Bytes& data)
        {
            if (candidate.empty())
            {
                if (!isTrueHDMajorSync(data.data(), data.size()) || memcmp(data.data() + 8, m_seed.data() + 8, 4) ||
                    (data[20] >> 4) != m_codec.substreamCount)
                    return false;
            }
            else if (pts != previous + STEP)
                return false;
            previous = pts;
            candidate.insert(candidate.end(), data.begin(), data.end());
            offsets.push_back(candidate.size());
            return offsets.size() <= SEED_UNITS;
        });
        if (offsets.size() == SEED_UNITS + 1 &&
            audioConvert::quietTrueHD(ffmpeg, candidate, m_codec.sampleRate, m_codec.channels, SEED_UNITS))
        {
            m_seed.swap(candidate);
            m_offsets.swap(offsets);
            return true;
        }
    }
    return false;
}

bool TrueHDRepair::prepareSilence()
{
    if (m_seedReady)
        return !m_seed.empty();
    m_seedReady = true;
    m_ffmpeg = dvLayer::ffmpegToUse(m_ffmpeg);
    const auto& ffmpeg = m_ffmpeg;
    const int rate = m_codec.sampleRate;
    const int channels = m_codec.channels;
    if ((!m_seed.empty() &&
         audioConvert::quietTrueHD(ffmpeg, m_seed, rate, channels, static_cast<int>(m_offsets.size() - 1))) ||
        (channels > 6 && findQuietOpening(ffmpeg)))
        return true;

    // Do not repeat arbitrary speech or insert a downmix into a multichannel track.
    m_seed.clear();
    m_offsets.resize(1);
    Bytes encoded;
    if (!audioConvert::quietTrueHD(ffmpeg, encoded, rate, channels, 16) ||
        !isTrueHDMajorSync(encoded.data(), encoded.size()))
        return false;
    TrueHdHeader check;
    if (!check.checkUnit(encoded.data(), encoded.data() + encoded.size()) || check.channels != channels ||
        check.sampleRate != rate)
        return false;
    size_t p = 0;
    while (p + 4 <= encoded.size() && m_offsets.size() <= SEED_UNITS)
    {
        if (p && isTrueHDMajorSync(encoded.data() + p, encoded.size() - p))
            break;
        const int size = TrueHdHeader::unitLength(encoded.data() + p);
        if (size < 8 || p + size > encoded.size())
            return false;
        p += size;
        m_offsets.push_back(p);
    }
    m_seed.assign(encoded.begin(), encoded.begin() + p);
    return !m_seed.empty();
}

int64_t TrueHDRepair::due(const int64_t at) const
{
    // Round the absolute position, never each separate gap.
    return (at - m_first + STEP / 2) / STEP - m_count;
}

void TrueHDRepair::pad(MemoryBlock& out, int missing)
{
    const auto seed = restarts(m_seed);
    if (m_quietEnds.empty())
    {
        // A prefix whose sample checks end at zero can precede any fresh restart.
        // Locate those boundaries once and reuse them for all gaps on this track.
        m_quietEnds.resize(m_offsets.size(), true);
        for (const auto& r : seed)
        {
            const auto checks = sampleChecks(m_ffmpeg, m_seed, r, m_codec);
            if (checks.size() + 1 != m_offsets.size())
                continue;
            setCheck(m_seed, r, 0);
            for (size_t j = 0; j < checks.size(); ++j)
                if (checks[j])
                    m_quietEnds[j + 1] = false;
        }
    }
    Bytes first = m_seed;
    for (const auto& r : restarts(m_group))
    {
        for (const auto& target : seed)
            if (target.channels == r.channels)
            {
                const auto checks = sampleChecks(m_ffmpeg, m_group, r, m_codec);
                if (!checks.empty())
                    setCheck(first, target, checks.back());
            }
    }

    // Prefer whole groups, using shorter independent prefixes to reach the exact AU.
    const int units = static_cast<int>(m_offsets.size()) - 1;
    std::vector<int> take(missing + 1);
    for (int n = 1; n <= missing; ++n)
        for (int len = (std::min)(units, n); len > 0; --len)
            if (m_quietEnds[len] && (len == n || take[n - len]))
            {
                take[n] = len;
                break;
            }
    bool initial = true;
    while (missing > 0)
    {
        const int count = take[missing] ? take[missing] : (std::min)(units, missing);
        out.append(initial ? first.data() : m_seed.data(), m_offsets[count]);
        initial = false;
        missing -= count;
    }
}

void TrueHDRepair::fill(MemoryBlock& out, const int64_t missing)
{
    if (missing <= 0)
        return;
    if (missing > MAX_GAP || !prepareSilence())
    {
        LTRACE(LT_WARN, 2, "Warning: TrueHD PID " << m_pid << " could not fill " << missing
                               << " units after " << extractFileName2(m_clips[m_clip].file)
                               << (missing > MAX_GAP ? " (timestamp discontinuity)." :
                                   " (no verified quiet sequence or compatible ffmpeg encoder)."));
        m_unfilled += missing;
    }
    else
    {
        pad(out, static_cast<int>(missing));
        m_filled += missing;
        LTRACE(LT_INFO, 2, "TrueHD PID " << m_pid << ": padded " << missing << " units (" << missing / 1.2
                                        << " ms) at " << extractFileName2(m_clips[m_clip].file) << ".");
    }
    m_count += missing;
}

void TrueHDRepair::write(MemoryBlock& out, const size_t clip, const int64_t pts, uint8_t* data, const size_t size)
{
    if (m_disabled || clip >= m_clips.size() || pts < 0 || size < 8)
    {
        m_disabled = true;
        out.append(data, size);
        return;
    }
    const auto& item = m_clips[clip];
    const int64_t at = item.position + pts - item.start;
    m_inputEnd = at + STEP;
    const bool sync = isTrueHDMajorSync(data, size);
    if (m_first == INT64_MIN)
        m_first = at;
    if (TrueHdHeader::unitLength(data) != static_cast<int>(size))
    {
        if (fixLength(data, size))
            ++m_fixed;
        else if (TrueHdHeader::unitLength(data) > static_cast<int>(size))
        {
            m_waitForSync = true;
            return;
        }
        else
        {
            // Multiple units per PES do not give an individual time for every unit.
            m_disabled = true;
            out.append(data, size);
            return;
        }
    }

    const int64_t missing = due(at);
    if (missing > 1 || m_waitForSync ||
        (missing == 1 && m_clip == clip && m_last.pts >= 0 && pts - m_last.pts == 2 * STEP))
    {
        // A minor sync depends on the preceding units. Once its reference is
        // missing, restart only at a major sync, accounting for all skipped time.
        if (!sync && missing > 0 && missing <= MAX_GAP)
        {
            m_waitForSync = true;
            return;
        }
        if (missing > 0 && !(clip != m_clip && missing <= MAX_GAP && recover(out, static_cast<int>(missing))))
            fill(out, missing);
        m_waitForSync = false;
    }
    if (sync)
    {
        if (!m_codec.checkUnit(data, data + size) || m_codec.sampleRate % 48000 != 0)
            m_disabled = true;
    }
    // Keep only the latest independently decodable group for a possible splice.
    if (sync)
        m_group.clear();
    if (m_group.size() + size > 1024 * 1024)
        m_group.clear();
    else if (sync || !m_group.empty())
        m_group.insert(m_group.end(), data, data + size);
    if (!m_seedReady && m_offsets.size() <= SEED_UNITS && (sync || !m_seed.empty()))
    {
        m_seed.insert(m_seed.end(), data, data + size);
        m_offsets.push_back(m_seed.size());
    }
    if (m_clip != clip)
        m_last.pts = -1;
    m_clip = clip;
    std::swap(m_prev, m_last);
    m_last.pts = pts;
    m_last.data.assign(data, data + size);
    ++m_count;
    out.append(data, size);
}

void TrueHDRepair::finish(MemoryBlock& out)
{
    if (!m_disabled && m_first != INT64_MIN && m_clip + 1 == m_clips.size() && m_clips.back().end > 0)
    {
        const auto& item = m_clips.back();
        // A clean early ending has no following sync to establish a gap.
        // Only a damaged final group justifies silence through its last AU.
        const auto end = item.position + item.end - item.start;
        const auto missing = due(m_waitForSync ? (std::min)(end, m_inputEnd) : end);
        if (missing > 1 || (missing > 0 && m_waitForSync))
        {
            const bool restored = missing <= MAX_GAP && recover(out, static_cast<int>(missing));
            if (!restored && m_waitForSync)
                fill(out, missing);
        }
    }
    if (m_fixed || m_recovered || m_filled || m_unfilled)
        LTRACE(LT_INFO, 2, "TrueHD PID " << m_pid << " (access units): " << m_fixed << " repaired, "
                                        << m_recovered << " recovered, " << m_filled << " padded, "
                                        << m_unfilled << " unfilled.");
    m_disabled = true;
}
