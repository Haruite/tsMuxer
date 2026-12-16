// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef TRUEHD_REPAIR_H_
#define TRUEHD_REPAIR_H_

#include <string>
#include <vector>

#include "mlpCodec.h"
#include "tsPacket.h"

class MemoryBlock;

// Raw TrueHD has no PES timestamps. Count its access units on the playlist clock
// and close a verified hole before handing the next independent unit to the reader.
class TrueHDRepair
{
   public:
    TrueHDRepair(int pid, const std::vector<std::string>& files, const std::vector<MPLSPlayItem>& items,
                 const std::string& ffmpeg);
    void write(MemoryBlock& out, size_t clip, int64_t pts, uint8_t* data, size_t size);
    void finish(MemoryBlock& out);

   private:
    using Bytes = std::vector<uint8_t>;
    struct Clip
    {
        std::string file;
        int64_t start, end, position;
    };
    struct Unit
    {
        int64_t pts = -1;
        Bytes data;
    };
    bool fixLength(uint8_t* data, size_t size) const;
    bool recover(MemoryBlock& out, int missing);
    void indexCopies();
    bool findQuietOpening(const std::string& ffmpeg);
    bool prepareSilence();
    void pad(MemoryBlock& out, int missing);
    void fill(MemoryBlock& out, int64_t missing);
    int64_t due(int64_t at) const;

    int m_pid;
    std::vector<Clip> m_clips;
    std::string m_ffmpeg;
    std::string m_indexDir;
    std::vector<Clip> m_copies;
    MLPCodec m_codec;
    size_t m_clip = 0;
    int64_t m_first = INT64_MIN;
    int64_t m_count = 0;
    Unit m_prev, m_last;
    Bytes m_seed, m_group;
    std::vector<bool> m_quietEnds;
    std::vector<size_t> m_offsets{0};
    bool m_seedReady = false;
    bool m_disabled = false;
    bool m_waitForSync = false;
    int64_t m_fixed = 0, m_recovered = 0, m_filled = 0, m_unfilled = 0;
};
#endif
