// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef AUDIO_REPAIR_H_
#define AUDIO_REPAIR_H_

#include "discAudio.h"

namespace discAudio
{
// One access unit includes its DTS extension or dependent Dolby Digital Plus substreams.
struct Frame
{
    enum class Kind { UNKNOWN, AC3, EAC3, DTS, PCM };
    Kind kind = Kind::UNKNOWN;
    size_t length = 0;  // first sync frame, including the LPCM header
    int rate = 0, samples = 0, layout = 0, channels = 0;
    int step() const { return rate ? static_cast<int>(samples * 90000LL / rate) : 0; }
    bool compatible(const Frame& other) const;
};
struct Unit
{
    size_t clip = 0;
    int64_t pts = -1, byte = 0;
    Bytes data;
    Frame frame;
    bool broken = false;
};

class Repair
{
   public:
    enum class Action { COPY, REPAIR, RECOVER, PAD, DAMAGED, OVERLAP, UNPARSED };
    using Sink = std::function<void(const Unit&, int64_t, Action)>;
    Repair(StreamType type, std::vector<Clip> clips, std::string ffmpeg, bool coreOnly);
    static bool supports(StreamType type, bool coreOnly);
    void push(size_t clip, int64_t pts, const uint8_t* data, size_t size, const Sink& sink,
              int64_t byte = 0, bool broken = false);
    void finish(const Sink& sink);

    int64_t recovered = 0, padded = 0, unfilled = 0;

   private:
    void flushLast(const Sink& sink, bool splice);
    void consume(const Sink& sink);
    void fill(int64_t target, const Unit* next, const Sink& sink);
    int recover(int count, const Unit* next, const Sink& sink);
    void pad(Unit& model, int64_t firstPts, int64_t count, int64_t target, bool discontinuity, const Sink& sink);
    bool prepareSilence(Unit& model);
    bool quiet(Unit& candidate, Unit& model);
    int64_t time(const Unit& u) const;
    StreamType m_type;
    std::vector<Clip> m_clips;
    std::string m_ffmpeg;
    bool m_coreOnly;
    Copies m_copies;
    Unit m_pending, m_first, m_prev, m_last, m_fragment, m_silence;
    int64_t m_next = INT64_MIN;
    bool m_disabled = false, m_tried = false, m_deferred = false;
};
}  // namespace discAudio
#endif
