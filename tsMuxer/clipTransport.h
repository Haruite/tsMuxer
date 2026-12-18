// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef CLIP_TRANSPORT_H_
#define CLIP_TRANSPORT_H_

#include <fs/file.h>
#include "bdmvClip.h"
#include "clipHash.h"

namespace bdmv
{
constexpr uint32_t ATS_MASK = 0x3fffffff;
constexpr int64_t CLOCK = 27000000;
constexpr int64_t LINK = CLOCK * 188 * 8;
constexpr int NUL_PID = 8191;

struct Header
{
    explicit Header(const Packet& packet);
    int pid, cc;
    bool start;
    int64_t pcr = -1;
    const uint8_t* payload;
    size_t length;
};
struct Pes
{
    explicit Pes(const Header& h);
    int64_t pts = -1, dts = -1;
    int size, header, id = -1;
};
struct Psi
{
    Bytes data;
    size_t need = 0;
    bool feed(const Header& h);
    void checkPmtEnd(const Bytes& complete, Value& report) const;
};
struct Probe
{
    Probe(const string& file, const Info& info);
    Bytes pat, pmt;
    Streams entries;
    int64_t origin;  // ATS of SPN 0 on the unwrapped PCR clock, in 27 MHz ticks
};
class Input
{
   public:
    Input(const string& file, uint32_t count);
    const Packet& read();

   private:
    File file;
    vector<Packet> buffer;
    size_t pos = 0, valid = 0;
};
struct Digest
{
    Sha256 es, headers;
    int64_t bytes = 0, units = 0, first = -1, last = -1;
    int remaining = 0;
    bool core = false, lossless = false;
    void add(const Header& h);
};
using Digests = std::map<int, Digest>;
void verify(const string& file, const Info& info, const string& profile, bool deep, Value& report,
            const string& buffers, const Digests* expected = nullptr);
}  // namespace bdmv
#endif
