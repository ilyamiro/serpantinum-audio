#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace sa {

constexpr uint32_t kInvalidPort = std::numeric_limits<uint32_t>::max();

struct PortInfo {
    uint32_t id = kInvalidPort;
    uint32_t nodeId = kInvalidPort;
    uint32_t portId = 0;
    std::string channel;
    bool input = false;
    bool monitor = false;
};

struct StereoPorts {
    uint32_t left = kInvalidPort;
    uint32_t right = kInvalidPort;

    bool valid() const { return left != kInvalidPort && right != kInvalidPort; }
    bool operator==(const StereoPorts& o) const { return left == o.left && right == o.right; }
    bool operator!=(const StereoPorts& o) const { return !(*this == o); }
};

inline std::vector<const PortInfo*> collectPorts(const std::map<uint32_t, PortInfo>& ports, uint32_t nodeId,
                                                 bool input, bool monitor) {
    std::vector<const PortInfo*> result;
    for (const auto& entry : ports) {
        const PortInfo& p = entry.second;
        if (p.nodeId == nodeId && p.input == input && p.monitor == monitor) result.push_back(&p);
    }
    std::sort(result.begin(), result.end(), [](const PortInfo* a, const PortInfo* b) {
        return a->portId != b->portId ? a->portId < b->portId : a->id < b->id;
    });
    return result;
}

inline StereoPorts matchStereo(const std::vector<const PortInfo*>& list, bool allowMonoFallback) {
    uint32_t fl = kInvalidPort, fr = kInvalidPort, mono = kInvalidPort;
    for (const PortInfo* p : list) {
        if (p->channel == "FL" && fl == kInvalidPort) fl = p->id;
        else if (p->channel == "FR" && fr == kInvalidPort) fr = p->id;
        else if (p->channel == "MONO" && mono == kInvalidPort) mono = p->id;
    }
    if (fl != kInvalidPort && fr != kInvalidPort) return {fl, fr};
    if (allowMonoFallback && mono != kInvalidPort) return {mono, mono};
    if (list.size() >= 2) return {list[0]->id, list[1]->id};
    if (allowMonoFallback && list.size() == 1) return {list[0]->id, list[0]->id};
    return {};
}

inline StereoPorts matchMonitorPorts(const std::map<uint32_t, PortInfo>& ports, uint32_t nodeId) {
    return matchStereo(collectPorts(ports, nodeId, false, true), false);
}

inline StereoPorts matchOutputPorts(const std::map<uint32_t, PortInfo>& ports, uint32_t nodeId) {
    return matchStereo(collectPorts(ports, nodeId, false, false), false);
}

inline StereoPorts matchInputPorts(const std::map<uint32_t, PortInfo>& ports, uint32_t nodeId,
                                   bool allowMonoFallback = true) {
    return matchStereo(collectPorts(ports, nodeId, true, false), allowMonoFallback);
}

}
