/*
 * Copyright (c) 2026, RPTU Kaiserslautern-Landau
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
 * OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Authors:
 *    Thomas Zimmermann
 *    Nico Schubert
 */

#ifndef PHY_H
#define PHY_H

#include <DRAMSys/configuration/memspec/MemSpec.h>
#include <DRAMSys/controller/Command.h>
#include <DRAMSys/simulation/SimConfig.h>

#include <cstddef>
#include <functional>

#include <systemc>
#include <tlm>
#include <tlm_utils/multi_passthrough_initiator_socket.h>
#include <tlm_utils/multi_passthrough_target_socket.h>

namespace DRAMSys
{

class MemSpecDDR5;

namespace ChannelMapping
{
    using IdMappingFunc = std::function<int(int)>;

    // Maps a logical channel ID to a physical channel ID.
    // In LPDDR6 efficiency mode, the primary sub-channel (SC0) is used for both sub-channels.
    inline IdMappingFunc LPDDR6EfficiencyModeMapping = [](int id) { return id - id % 2; };
}

// Routes the commands of each logical channel (controller) to a physical channel (DRAM) and
// applies DDR5 PHY timing on the transport path.
//
// With the channel mapping active (efficiency mode), the commands are routed according to
// idMappingFunc. Which physical channels are unused can be queried with
// isPhysicalChannelUsed() (e.g. to switch off their DRAMPower interfaces).
class Phy : sc_core::sc_module
{
public:
    tlm_utils::multi_passthrough_target_socket<Phy> tSocket{"tSocket"};
    tlm_utils::multi_passthrough_initiator_socket<Phy> iSocket{"iSocket"};

    // The channel mapping is initialized with the efficiency mode of the SimConfig. The caller
    // has to ensure that the standard supports it (MemSpec::hasEfficiencyMode()).
    Phy(sc_core::sc_module_name const& name,
        bool channelMappingActive,
        int numberOfChannels,
        ChannelMapping::IdMappingFunc idMappingFunc = ChannelMapping::LPDDR6EfficiencyModeMapping);

    // The MemSpec supplies the per-DIMM DDR5 PHY delays used on the transport path.
    Phy(sc_core::sc_module_name const& name,
        bool channelMappingActive,
        int numberOfChannels,
        const MemSpec& memSpec,
        ChannelMapping::IdMappingFunc idMappingFunc = ChannelMapping::LPDDR6EfficiencyModeMapping);

    // Only changes the routing. Use DRAMSys::setChannelMapping() to keep the DRAMPower
    // interfaces consistent.
    void setChannelMappingActive(bool active) { channelMappingActive = active; }
    [[nodiscard]] bool isChannelMappingActive() const { return channelMappingActive; }

    // Physical channel the commands of the given logical channel are transmitted on.
    [[nodiscard]] int getPhysicalChannel(int logicalChannel) const;
    // A physical channel is in use if at least one logical channel is routed to it.
    [[nodiscard]] bool isPhysicalChannelUsed(int physicalChannel) const;

    // DDR5 PHY timing for the DIMM addressed by the transaction. Without a DDR5 MemSpec
    // these delays are zero. The write delay is a launch offset and does not extend the
    // command path delay applied by b_transport.
    [[nodiscard]] sc_core::sc_time
    getPhyCommandDelay(const tlm::tlm_generic_payload& trans) const;
    [[nodiscard]] sc_core::sc_time
    getPhyReadDelay(const tlm::tlm_generic_payload& trans) const;
    [[nodiscard]] sc_core::sc_time
    getPhyWriteDelay(const tlm::tlm_generic_payload& trans) const;
    [[nodiscard]] TimeInterval
    getHostDataStrobeInterval(Command command,
                              const tlm::tlm_generic_payload& trans) const;

private:
    void b_transport(int id, tlm::tlm_generic_payload& trans, sc_core::sc_time& delay);
    unsigned int transport_dbg(int id, tlm::tlm_generic_payload& trans);

    void sanityCheckChannelMapping();

    bool channelMappingActive;
    int numberOfChannels;
    ChannelMapping::IdMappingFunc idMappingFunc;
    const MemSpec* memSpec = nullptr;
    const MemSpecDDR5* ddr5Spec = nullptr;
};

} // namespace DRAMSys

#endif // PHY_H
