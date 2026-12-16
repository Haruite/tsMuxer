// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef DISC_AUDIO_H_
#define DISC_AUDIO_H_

#include <functional>
#include <string>
#include <vector>

#include "tsPacket.h"

namespace discAudio
{
using Bytes = std::vector<uint8_t>;
struct Clip
{
    std::string file;
    int64_t start, end, position;
    int pid;
};

std::vector<Clip> clips(int pid, const std::vector<std::string>& files, const std::vector<MPLSPlayItem>& items,
                        StreamType type);
class Copies
{
   public:
    const std::vector<Clip>& find(const Clip& clip, StreamType type);

   private:
    std::string m_dir;
    int m_pid = -1;
    StreamType m_type = StreamType::RESERVED;
    std::vector<Clip> m_entries;
};

// The callback receives a complete bounded PES, including its HDMV substream id when present.
using Take = std::function<bool(int64_t, int, Bytes&)>;
bool readPes(const std::string& file, int pid, bool opening, const Take& take, int64_t nearPts = -1);
}  // namespace discAudio
#endif
