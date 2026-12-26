// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef PLAYLIST_DEMUX_H_
#define PLAYLIST_DEMUX_H_

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jsonListing.h"
#include "tsPacket.h"

class MuxerManager;

namespace playlist
{
using jsonListing::Value;
using std::string;
using std::vector;
using Params = std::map<string, string>;

struct Selection
{
    string codec;
    string category;
    int number = 0;  // one-based within the STN category
    int pid = 0;     // nonzero only for a physical selection
    Params params;
    string label() const;
};

struct Interval
{
    int64_t start = 0, end = 0;  // half-open, on the original playlist clock
};

struct Request
{
    string source, report, ffmpeg;
    vector<Interval> ranges;
    vector<Selection> tracks;
    bool standalone = false, checkPmt = false;
    enum class Cut { TRIM, COVER, INSIDE } cut = Cut::TRIM;
    bool chapters = true;
    int angle = 1;
    int subPathClock = -1;
};

struct Span
{
    size_t item = 0;
    int subPath = -1, subItem = -1;
    string file;
    int pid = 0;
    StreamType type = StreamType::RESERVED;
    string language;
    int format = 0, rate = 0, charset = 0;
    int64_t start = 0, end = 0;        // requested times on the playlist
    int64_t in = 0, out = 0;           // corresponding PTS in the source
    int64_t readFirst = 0, readEnd = -1;  // M2TS byte offsets
    int64_t videoStart = -1, videoEnd = -1;
    int64_t firstPts = -1, lastPts = -1;
    int64_t packets = 0;
    bool firstInClip = false, lastInClip = false, estimatedEnd = false;
    bool pmtMissing = false;
    bool trimEnd = false;
    bool alignedChapterStart = false;
    int64_t clipStart = -1;
    bool continuesPrevious = false, continuedByNext = false;
    int64_t offset() const { return start - in; }
};

struct Packet
{
    vector<uint8_t> bytes;
    int64_t pts = -1, dts = -1, byte = 0;
    int substream = -1;
    int expected = -1;
    string error;
};

struct Damage
{
    size_t item;
    int pid;
    int64_t byte;
    size_t size;
    string reason;
};

struct AudioEvent
{
    string action;
    size_t span;
    int64_t start, duration, units;
};

struct FileResult
{
    string name, codec, error;
    int64_t start = -1, end = -1;
    size_t failedItem = 0;
    int failedPid = 0;
    int64_t first = -1, last = -1, frames = 0, samples = 0, bytes = 0;
    int64_t dropped = 0, resyncs = 0, recovered = 0, repaired = 0, padded = 0, unfilled = 0;
    vector<Damage> damage;
    vector<AudioEvent> audioEvents;
    bool eventsTruncated = false;
    int64_t earlyEndTicks = 0;
    int sampleRate = 0, channels = 0, bits = 0;
    string profile, styleHash;
    int64_t cueStart = -1, cueEnd = -1;
    bool success = false, empty = false;
};

struct Piece : FileResult
{
    vector<Span> spans;
    vector<FileResult> completed;  // separate raw files across gaps in the PES timeline
    vector<Interval> gaps;
    void fail(const Span& span, const string& reason);
};

// Each contiguous piece has independent codec and output state, even when several
// selections consume the same PES. Only currently active pieces own open files.
class Output
{
   public:
    Output(Piece& piece, const Selection& choice, const string& file, const string& ffmpeg, MuxerManager& owner);
    ~Output();
    void packet(size_t span, const Packet& packet);
    void close();

   private:
    struct State;
    std::unique_ptr<State> state;
};

void describe(Value& doc, const MPLSParser& parser, const string& path);
bool parseRequest(const string& meta, Request& req);
int run(Request& req, MuxerManager& owner, const string& work, const string& destination, string& json);
}  // namespace playlist

#endif
