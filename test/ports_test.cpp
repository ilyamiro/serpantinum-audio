#include <cassert>
#include <cstdio>
#include <map>

#include "../src/ports.h"

int main() {
    {
        // Standard stereo sink with monitor ports mixed in
        std::map<uint32_t, sa::PortInfo> ports;
        ports[10] = {10, 1, 1, "FR", true, false};
        ports[11] = {11, 1, 0, "FL", true, false};
        ports[12] = {12, 1, 0, "FL", false, true};
        ports[13] = {13, 1, 1, "FR", false, true};

        const sa::StereoPorts in = sa::matchInputPorts(ports, 1);
        assert(in.valid() && in.left == 11 && in.right == 10);

        const sa::StereoPorts mon = sa::matchMonitorPorts(ports, 1);
        assert(mon.valid() && mon.left == 12 && mon.right == 13);

        // Non-monitor output ports should not match monitor ports
        assert(!sa::matchOutputPorts(ports, 1).valid());
    }
    {
        // 5.1 surround sink: still picks FL and FR without remixing
        std::map<uint32_t, sa::PortInfo> ports;
        ports[20] = {20, 2, 0, "FC", true, false};
        ports[21] = {21, 2, 1, "LFE", true, false};
        ports[22] = {22, 2, 2, "FL", true, false};
        ports[23] = {23, 2, 3, "FR", true, false};
        ports[24] = {24, 2, 4, "RL", true, false};
        ports[25] = {25, 2, 5, "RR", true, false};

        const sa::StereoPorts in = sa::matchInputPorts(ports, 2);
        assert(in.valid() && in.left == 22 && in.right == 23);
    }
    {
        // Mono sink (e.g. Bluetooth HFP): fans both stereo outputs to MONO
        std::map<uint32_t, sa::PortInfo> ports;
        ports[30] = {30, 3, 0, "MONO", true, false};

        const sa::StereoPorts in = sa::matchInputPorts(ports, 3);
        assert(in.valid() && in.left == 30 && in.right == 30);

        // Internal filter input requires two distinct channels when mono fallback is disabled
        assert(!sa::matchInputPorts(ports, 3, false).valid());
    }
    {
        // AUX / unlabeled multi-channel sink falls back to portId order
        std::map<uint32_t, sa::PortInfo> ports;
        ports[40] = {40, 4, 1, "AUX1", true, false};
        ports[41] = {41, 4, 0, "AUX0", true, false};
        ports[42] = {42, 4, 2, "AUX2", true, false};

        const sa::StereoPorts in = sa::matchInputPorts(ports, 4);
        assert(in.valid() && in.left == 41 && in.right == 40);
    }
    {
        // Single unnamed port falls back to mono when allowed
        std::map<uint32_t, sa::PortInfo> ports;
        ports[50] = {50, 5, 0, "AUX0", true, false};

        const sa::StereoPorts in = sa::matchInputPorts(ports, 5);
        assert(in.valid() && in.left == 50 && in.right == 50);
    }
    {
        // Filter output ports ignore other nodes and input ports
        std::map<uint32_t, sa::PortInfo> ports;
        ports[60] = {60, 6, 0, "FL", true, false};
        ports[61] = {61, 6, 1, "FR", true, false};
        ports[62] = {62, 6, 0, "FL", false, false};
        ports[63] = {63, 6, 1, "FR", false, false};
        ports[70] = {70, 7, 0, "FL", false, false};

        const sa::StereoPorts out = sa::matchOutputPorts(ports, 6);
        assert(out.valid() && out.left == 62 && out.right == 63);
        assert(!sa::matchInputPorts(ports, 99).valid());
    }

    std::printf("ports ok\n");
    return 0;
}
