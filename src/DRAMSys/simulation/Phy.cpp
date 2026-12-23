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

#include "Phy.h"

#include <DRAMSys/common/MemoryManager.h>
#include <DRAMSys/common/dramExtensions.h>

#include <string>
#include <utility>

#ifdef DDR5_SIM
#include <DRAMSys/configuration/memspec/MemSpecDDR5.h>
#endif

namespace DRAMSys
{

#ifdef DDR5_SIM
namespace
{
std::size_t getDimmRelative(const MemSpecDDR5& ddr5Spec,
                            const tlm::tlm_generic_payload& trans)
{
    const auto* controllerExt = trans.get_extension<ControllerExtension>();
    const std::size_t rank =
        controllerExt != nullptr ? static_cast<std::size_t>(controllerExt->getRank()) : 0U;
    return rank / ddr5Spec.ranksPerDIMM;
}
} // namespace
#endif

void Phy::sanityCheckChannelMapping() {
    // logical channels must not be mapped to non-existing physical channels
    for (int logicalChannel = 0; logicalChannel < numberOfChannels; ++logicalChannel)
    {
        int physicalChannel = idMappingFunc(logicalChannel);
        if (physicalChannel < 0 || physicalChannel >= numberOfChannels)
        {
            SC_REPORT_FATAL(name(),
                            ("Channel " + std::to_string(logicalChannel) +
                                " is mapped to the non-existing channel " +
                                std::to_string(physicalChannel))
                                .c_str());
        }
    }
}

Phy::Phy(sc_core::sc_module_name const& name,
         bool channelMappingActive,
         int numberOfChannels,
         ChannelMapping::IdMappingFunc idMappingFunc) :
    sc_core::sc_module(name),
    channelMappingActive(channelMappingActive),
    numberOfChannels(numberOfChannels),
    idMappingFunc(std::move(idMappingFunc))
{
    tSocket.register_b_transport(this, &Phy::b_transport);
    tSocket.register_transport_dbg(this, &Phy::transport_dbg);

    sanityCheckChannelMapping();
};

Phy::Phy(sc_core::sc_module_name const& name,
         bool channelMappingActive,
         int numberOfChannels,
         const MemSpec& memSpec,
         ChannelMapping::IdMappingFunc idMappingFunc) :
    Phy(name, channelMappingActive, numberOfChannels, std::move(idMappingFunc))
{
    this->memSpec = &memSpec;
#ifdef DDR5_SIM
    ddr5Spec = dynamic_cast<const MemSpecDDR5*>(&memSpec);
#endif
}

int Phy::getPhysicalChannel(int logicalChannel) const
{
    return channelMappingActive ? idMappingFunc(logicalChannel) : logicalChannel;
}

bool Phy::isPhysicalChannelUsed(int physicalChannel) const
{
    for (int logicalChannel = 0; logicalChannel < numberOfChannels; ++logicalChannel)
    {
        if (getPhysicalChannel(logicalChannel) == physicalChannel)
            return true;
    }
    return false;
}

sc_core::sc_time Phy::getPhyCommandDelay(const tlm::tlm_generic_payload& trans) const
{
#ifdef DDR5_SIM
    if (ddr5Spec != nullptr)
        return ddr5Spec->getPhyCommandDelay(getDimmRelative(*ddr5Spec, trans));
#else
    static_cast<void>(trans);
#endif
    return sc_core::SC_ZERO_TIME;
}

sc_core::sc_time Phy::getPhyReadDelay(const tlm::tlm_generic_payload& trans) const
{
#ifdef DDR5_SIM
    if (ddr5Spec != nullptr)
        return ddr5Spec->getPhyReadDelay(getDimmRelative(*ddr5Spec, trans));
#else
    static_cast<void>(trans);
#endif
    return sc_core::SC_ZERO_TIME;
}

sc_core::sc_time Phy::getPhyWriteDelay(const tlm::tlm_generic_payload& trans) const
{
#ifdef DDR5_SIM
    if (ddr5Spec != nullptr)
        return ddr5Spec->getPhyWriteDelay(getDimmRelative(*ddr5Spec, trans));
#else
    static_cast<void>(trans);
#endif
    return sc_core::SC_ZERO_TIME;
}

TimeInterval
Phy::getHostDataStrobeInterval(Command command,
                               const tlm::tlm_generic_payload& trans) const
{
#ifdef DDR5_SIM
    if (ddr5Spec != nullptr)
        return ddr5Spec->getHostDataStrobeInterval(command, getDimmRelative(*ddr5Spec, trans));
#endif
    if (memSpec != nullptr)
        return memSpec->getIntervalOnDataStrobe(command, trans);
    return {};
}

void Phy::b_transport(int id, tlm::tlm_generic_payload& trans, sc_core::sc_time& delay)
{
    const auto* commandExt = trans.get_extension<CommandExtension>();
    const bool readCommand =
        commandExt != nullptr
            ? (commandExt->command == Command::RD || commandExt->command == Command::RDA ||
               commandExt->command == Command::MRR)
            : trans.is_read();

    // The command delay applies to every transaction; read data also crosses the return path.
    delay += getPhyCommandDelay(trans);
    iSocket[getPhysicalChannel(id)]->b_transport(trans, delay);
    if (readCommand)
        delay += getPhyReadDelay(trans);

    trans.set_response_status(tlm::TLM_OK_RESPONSE);
}

unsigned int Phy::transport_dbg(int id, tlm::tlm_generic_payload& trans)
{
    return iSocket[getPhysicalChannel(id)]->transport_dbg(trans);
}

} // namespace DRAMSys
