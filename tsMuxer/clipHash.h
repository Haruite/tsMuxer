// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef CLIP_HASH_H_
#define CLIP_HASH_H_

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>

namespace bdmv
{
// Streaming SHA-256 for the bytes after PES headers. Keep the implementation
// independent of OS crypto providers and of the optional FFmpeg executable.
class Sha256
{
   public:
    void add(const uint8_t* p, size_t n)
    {
        const auto used = static_cast<size_t>(length & 63);
        length += n;
        if (used)
        {
            const auto part = (std::min)(64 - used, n);
            std::memcpy(block + used, p, part);
            if (used + part < 64)
                return;
            transform(block);
            p += part;
            n -= part;
        }
        for (; n >= 64; p += 64, n -= 64)
            transform(p);
        if (n)
            std::memcpy(block, p, n);
    }

    std::string digest() const
    {
        Sha256 copy = *this;
        uint8_t last[128] = {0x80};
        const auto n = 64 + ((length & 63) >= 56 ? 64 : 0) - (length & 63);
        for (int i = 0; i < 8; ++i)
            last[n - 1 - i] = static_cast<uint8_t>((length * 8) >> (8 * i));
        copy.add(last, n);
        std::string s;
        for (auto word : copy.state)
            for (int i = 28; i >= 0; i -= 4)
                s += "0123456789abcdef"[(word >> i) & 15];
        return s;
    }

   private:
    uint64_t length = 0;
    uint8_t block[64]{};
    std::array<uint32_t, 8> state{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                  0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    void transform(const uint8_t* p)
    {
        using std::rotr;
        static constexpr uint32_t k[] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i, p += 4)
            w[i] = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
        for (int i = 16; i < 64; ++i)
        {
            const auto x = w[i - 15], y = w[i - 2];
            w[i] = w[i - 16] + (rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3)) +
                   w[i - 7] + (rotr(y, 17) ^ rotr(y, 19) ^ (y >> 10));
        }
        auto [a,b,c,d,e,f,g,h] = state;
        for (int i = 0; i < 64; ++i)
        {
            const auto t = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const auto u = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g; g = f; f = e; e = d + t;
            d = c; c = b; b = a; a = t + u;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
};
}  // namespace bdmv
#endif
