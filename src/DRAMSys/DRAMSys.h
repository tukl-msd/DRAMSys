/*
 * Copyright (c) 2015, RPTU Kaiserslautern-Landau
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
 *    Janik Schlemminger
 *    Matthias Jung
 *    Eder F. Zulian
 *    Felipe S. Prado
 *    Lukas Steiner
 *    Derek Christ
 *    Marco Mörz
 *    Nico Schubert
 */

#ifndef DRAMSYS_H
#define DRAMSYS_H

#include "DRAMSys/configuration/json/DRAMSysConfiguration.h"
#include "DRAMSys/recording/DramMonitor.h"
#include "DRAMSys/recording/TlmMonitor.h"
#include "DRAMSys/recording/database/Database.h"
#include "DRAMSys/simulation/Dram.h"
#include "DRAMSys/statistics/Group.h"
#include "DRAMSys/statistics/StatsProvider.h"

#include <memory>
#include <string>
#include <systemc>
#include <tlm>
#include <tlm_utils/multi_passthrough_initiator_socket.h>
#include <tlm_utils/multi_passthrough_target_socket.h>

namespace DRAMSys
{

namespace Recording
{
class DatabaseRecorder;
}

class AddressDecoder;
class AddressMapping;
class Arbiter;
class Controller;
class CheckerIF;
class Dram;
class Phy;
class DRAMPowerAdapter;
class DramATRecorder;
class McConfig;
class MemSpec;
class SimConfig;
class TlmATRecorder;
class TlmRecorder;

class DRAMSys : public sc_core::sc_module, public Stats::StatsProvider
{
public:
    tlm_utils::multi_passthrough_target_socket<DRAMSys> tSocket{"DRAMSys_tSocket"};

    DRAMSys(const sc_core::sc_module_name& name,
            std::string simid,
            SimConfig const& simconfig,
            McConfig const& mcconfig,
            DRAMUtils::MemSpec::MemSpecVariant const& memspec,
            AddressMapping const& addressmapping);

    DRAMSys(const sc_core::sc_module_name& name, const Config::Configuration& config);

    ~DRAMSys() override;
    DRAMSys(const DRAMSys&) = delete;
    DRAMSys(DRAMSys&&) = delete;
    DRAMSys& operator=(const DRAMSys&) = delete;
    DRAMSys& operator=(DRAMSys&&) = delete;

    const auto& getSimConfig() const { return *simConfig; }
    const auto& getMcConfig() const { return *mcConfig; }
    const auto& getMemSpec() const { return *memSpec; }
    const auto& getAddressDecoder() const { return *addressDecoder; }

    /**
     * Sets the physical storage when simulation with data is enabled.
     */
    void setBackingStore(unsigned char* backingStore);

    /**
     * Returns true if all memory controllers are in idle state.
     */
    [[nodiscard]] bool idle() const;

    /**
     * Returns the total size of the memory in bytes.
     */
    [[nodiscard]] std::uint64_t memorySize() const;

    /**
     * Registers a callback that is called whenever a memory controller switches to the idle state.
     * Check afterwards with idle() if all memory controllers are now idle.
     */
    void registerIdleCallback(const std::function<void()>& idleCallback);

    /**
     * Activates/deactivates the channel mapping of the Phy (e.g. LPDDR6 efficiency mode) and
     * switches the DRAMPower interfaces of the physical channels on/off accordingly at
     * sc_time_stamp() + delay. Only allowed for standards with MemSpec::hasEfficiencyMode().
     * The caller has to ensure that no commands are in flight on the affected channels.
     */
    void setChannelMapping(bool enable, const sc_core::sc_time& delay = sc_core::SC_ZERO_TIME);

    /**
     * Serializes the current state of DRAMSys and all submodules for saving it into a checkpoint.
     */
    void serialize(std::filesystem::path const& checkpointPath) const;

    /**
     * Deserialize and restore the current state of DRAMSys and all submodules from a checkpoint.
     */
    void deserialize(std::filesystem::path const& checkpointPath);

    [[nodiscard]] Stats::Group const& getStatGroup() const override { return stats; }

private:
    static std::unique_ptr<const MemSpec>
    createMemSpec(const DRAMUtils::MemSpec::MemSpecVariant& memSpec);
    static std::unique_ptr<Arbiter> createArbiter(const SimConfig& simConfig,
                                                  const McConfig& mcConfig,
                                                  const MemSpec& memSpec,
                                                  const AddressDecoder& addressDecoder);
    void createDRAMPowers(const DRAMUtils::MemSpec::MemSpecVariant& memSpecVar);
    void updateDRAMPowerInterfaces(const sc_core::sc_time& delay);
    static std::unique_ptr<CheckerIF>
    createChecker(MemSpec const& memSpec, McConfig const& mcConfig);

    std::unique_ptr<Arbiter> createArbiter();

    void setupDebugManager(const std::string& traceName) const;

    std::unique_ptr<const MemSpec> memSpec;
    std::unique_ptr<SimConfig> simConfig;
    std::unique_ptr<McConfig> mcConfig;

    std::unique_ptr<AddressDecoder> addressDecoder;

    std::unique_ptr<Recording::Database> database;
    std::unique_ptr<Recording::DatabaseRecorder> databaseRecorder;

    // All transactions pass through the same arbiter
    std::unique_ptr<Arbiter> arbiter;

    // Each DRAM unit has a controller
    std::vector<std::unique_ptr<Controller>> controllers;

    std::unique_ptr<Dram> dram;
    std::unique_ptr<CheckerIF> checker;
    std::unique_ptr<Phy> phy;
    unsigned char* backingStore = nullptr;

    std::vector<std::unique_ptr<DRAMPowerAdapter>> DRAMPowers;
    std::vector<DRAMPowerAdapter*> DRAMPowerMappings;

    std::vector<std::unique_ptr<Recording::TlmMonitor<Recording::DatabaseRecorder>>> monitors;
    std::vector<std::unique_ptr<Recording::DramMonitor>> dramMonitors;

    class DRAMSysStats : public Stats::Group
    {
    public:
        DRAMSysStats(DRAMSys& dramsys) : Stats::Group(dramsys.basename()) {}
    } stats;
};

} // namespace DRAMSys

#endif // DRAMSYS_H
