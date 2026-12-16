// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef BDMV_CLIP_H_
#define BDMV_CLIP_H_

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "jsonListing.h"

namespace bdmv
{
using std::string;
using std::vector;
using Bytes = vector<uint8_t>;
using Packet = std::array<uint8_t, 192>;
using jsonListing::Value;

struct Track
{
    string codec, file, language;
    int source = 0, pid = 0;
    int64_t shift = 0;
};

struct Job
{
    string source, info, profile, buffers;
    vector<Track> tracks;
    bool all = false, exportIg = false;
};

bool parse(const string& meta, Job& job);
void write(const Job& job, const string& directory);
int check(const string& file, bool deep, const string& profile, const string& buffers);

// Keep the opaque coding information, clip marks and compatible extensions.
// Only rebuild the indexed sections when something they describe changed.
struct Point
{
    uint32_t spn, flags;
    int64_t pts;
};
struct Index
{
    uint16_t type;
    vector<Point> points;
};
using Streams = std::map<int, Bytes>;
struct Info
{
    explicit Info(const string& name);
    Bytes encode(const std::map<int, int>& pids, const Streams& streams, uint32_t packets, int rate) const;
    int rateLimit(const string& profile) const;
    Bytes raw;
    uint32_t seq, program, cpi, mark, ext, count, rate;
    int pcr, pmt;
    bool uhd;
    int64_t start, end;
    Streams streams;
    std::map<int, Index> indexes;
};

string infoPath(const string& source);
inline uint32_t get(const uint8_t* p, int len = 4)
{
    uint32_t result = 0;
    for (int i = 0; i < len; ++i)
        result = (result << 8) | p[i];
    return result;
}
inline void put(uint8_t* p, uint32_t value, int len = 4)
{
    while (len)
    {
        p[--len] = static_cast<uint8_t>(value);
        value >>= 8;
    }
}
}  // namespace bdmv
#endif
