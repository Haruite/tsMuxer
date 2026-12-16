// Apache License 2.0, see LICENSE and NOTICE.
// Modified in this fork for Blu-ray track extraction.
#ifndef OUTPUT_PID_H_
#define OUTPUT_PID_H_

#include <charconv>
#include <map>
#include <set>
#include <string>

#include "tsPacket.h"
#include "vodCoreException.h"

// Reserve explicit assignments before the first automatic choice. A retained
// source track can follow a replacement in the meta file.
class OutputPids
{
   public:
    static int parse(const std::string& value)
    {
        const bool hex = value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
        int n = 0;
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data() + (hex ? 2 : 0), end, n, hex ? 16 : 10);
        if (result.ec != std::errc() || result.ptr != end || !available(n))
            THROW(ERR_USAGE, "Invalid or reserved output PID '" << value << "'")
        return n;
    }

    void reserve(int index, int pid)
    {
        if (!available(pid))
            THROW(ERR_USAGE, "Invalid or reserved output PID " << pid)
        if (!m_used.insert(pid).second)
            THROW(ERR_USAGE, "Duplicate output PID " << pid)
        m_selected[index] = pid;
    }

    int assign(int index, int base, bool disc, bool uhd)
    {
        int pid = base;
        if (const auto it = m_selected.find(index); it != m_selected.end())
            pid = it->second;
        else
        {
            while (pid < 8191 && (!available(pid) || m_used.count(pid)))
                ++pid;
            reserve(index, pid);
        }
        if (disc && pid != base && !validGroup(base, pid, uhd))
            THROW(ERR_USAGE, "Output PID " << pid << " does not belong to the Blu-ray PID group for " << base)
        return pid;
    }

    static bool validGroup(int base, int pid, bool uhd)
    {
        if (base == 0x1011 || base == 0x1012 || base == 0x1015 || base == 0x1016)
            return pid == base;
        for (int first : {0x1100, 0x1200, 0x1400, 0x1a00, 0x1b00})
        {
            const bool graphics = first == 0x1200 || first == 0x1400;
            const auto inGroup = [=](int n)
            {
                return (n >= first && n < first + 32) ||
                       (graphics && uhd && n >= first + 0xa0 && n < first + 0xc0);
            };
            if (inGroup(base))
                return inGroup(pid);
        }
        return false;
    }

   private:
    static bool available(int pid) { return pid >= 32 && pid < 8191 && pid != DEFAULT_PMT_PID && pid != DEFAULT_PCR_PID; }
    std::map<int, int> m_selected;
    std::set<int> m_used;
};
#endif
