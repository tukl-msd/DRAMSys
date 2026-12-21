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
 *    Marco Mörz
 *    Nico Schubert
 */

#ifndef DRAMPOWERADAPTER_H
#define DRAMPOWERADAPTER_H

#include "DRAMSys/common/Deserialize.h"
#include "DRAMSys/common/Serialize.h"
#include "DRAMSys/configuration/memspec/MemSpec.h"
#include "DRAMSys/power/DRAMPowerVariant.h"
#include "DRAMSys/simulation/SimConfig.h"
#include "DRAMSys/statistics/Group.h"
#include "DRAMSys/statistics/Stat.h"
#include "DRAMSys/statistics/StatsProvider.h"

#include <DRAMPower/command/CmdType.h>
#include <DRAMPower/dram/dram_base.h>

#include <systemc>
#include <tlm>

namespace DRAMSys::Recording
{
class DatabaseRecorder;
}

namespace DRAMSys
{

class DRAMPowerAdapter : public sc_core::sc_module,
                         public Serialize,
                         public Deserialize,
                         public Stats::StatsProvider
{
private:
    static constexpr double MINENERGYPERWINDOW = 1e-15;
    static constexpr unsigned char BITSPERBYTE = 8;

    sc_core::sc_time tCK;

    // Data Storage:
    sc_core::sc_time powerWindowSize;

    DRAMPowerVariant DRAMPower;

    Recording::DatabaseRecorder* recorder;

    // This Thread is only triggered when Power Simulation is enabled.
    // It estimates the current average power which will be stored in the trace database for
    // visualization purposes.
    void powerWindow();

    // Snapshot of the power model at a given point in time.
    struct PowerData
    {
        double coreEnergy = 0;
        double interfaceEnergy = 0;
        double totalEnergy = 0;
        double selfRefreshEnergy = 0;
        double averagePower = 0;
    };

    [[nodiscard]] PowerData computePowerData();

    class PowerStats : public Stats::Group
    {
    public:
        Stats::ScalarStat& totalEnergy;
        Stats::ScalarStat& coreEnergy;
        Stats::ScalarStat& selfRefreshEnergy;
        Stats::ScalarStat& interfaceEnergy;
        Stats::ScalarStat& averagePower;

        PowerStats(DRAMPowerAdapter const& adapter);
    } stats;

public:
    // logicalChannel: channel the command belongs to (selects the core / bank state)
    // physicalChannel: channel the command is transmitted on (selects the interface)
    void handleTransaction(std::size_t logicalChannel,
                           std::size_t physicalChannel,
                           const tlm::tlm_generic_payload& trans,
                           Command command,
                           const sc_core::sc_time& delay);

    // Starts/stops the clocks of the interface of the given physical channel at
    // sc_time_stamp() + delay. Used by DRAMSys to switch off the interfaces of physical
    // channels that the Phy does not route any channel to (e.g. LPDDR6 efficiency mode).
    // Disabling is only supported by standards with multiple interfaces per DRAMPower object.
    void setInterfaceEnabled(std::size_t physicalChannel,
                             bool enabled,
                             const sc_core::sc_time& delay = sc_core::SC_ZERO_TIME);
    SC_HAS_PROCESS(DRAMPowerAdapter);
    DRAMPowerAdapter(const sc_core::sc_module_name& name,
                     DRAMPowerVariant DRAMPower,
                     const SimConfig& simConfig,
                     const MemSpec& memSpec,
                     Recording::DatabaseRecorder* recorder);

    DRAMPowerAdapter(const DRAMPowerAdapter&) = delete;
    DRAMPowerAdapter(DRAMPowerAdapter&&) = delete;
    DRAMPowerAdapter& operator=(const DRAMPowerAdapter&) = delete;
    DRAMPowerAdapter& operator=(DRAMPowerAdapter&&) = delete;
    ~DRAMPowerAdapter() override = default;

    void updateStats() override;
    Stats::Group const& getStatGroup() const override { return stats; }

    void serialize(std::ostream& stream) const override;
    void deserialize(std::istream& stream) override;
};

} // namespace DRAMSys

#endif /* DRAMPOWERADAPTER_H */
