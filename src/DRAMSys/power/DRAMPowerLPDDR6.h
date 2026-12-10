#ifndef DRAMPowerLPDDR6_H
#define DRAMPowerLPDDR6_H

#include "DRAMSys/common/Deserialize.h"
#include "DRAMSys/common/Serialize.h"
#include "DRAMSys/common/dramExtensions.h"

#include <DRAMPower/Types.h>
#include <DRAMPower/command/Command.h>
#include <DRAMPower/data/energy.h>
#include <DRAMPower/data/stats.h>
#include <DRAMPower/simconfig/simconfig.h>

#include <DRAMPower/standards/lpddr6/types.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <systemc>
#include <tlm>


namespace DRAMSys
{

// One object models one LPDDR6 channel consisting of two sub-channels (SC0/SC1), i.e. two
// DRAMSys channels. Each sub-channel has its own core and its own interface.
//
// The object is agnostic of the efficiency mode: the Phy decides on which physical sub-channel
// a command is transmitted. The core is selected by the logical channel (the sub-channel the
// command belongs to), the interface by the physical channel. DRAMSys switches the interfaces of
// unused physical channels off via setInterfaceEnabled().
class DRAMPowerLPDDR6 : public Deserialize, public Serialize {
// Public type definitions
public:
    static constexpr std::size_t NUMINTERFACES = 2;
    using Standard_t = DRAMPower::LPDDR6Types;
    using DRAMUtilsMemSpec_t = typename Standard_t::DRAMUtilsMemSpec_t;
    using MemSpec_t = typename Standard_t::MemSpec_t;
    using Core_t = typename Standard_t::Core_t;
    using Interface_t = typename Standard_t::Interface_t;
    using CalcCore_t = typename Standard_t::CalcCore_t;
    using CalcInterface_t = typename Standard_t::CalcInterface_t;

// Public constructors / assignment operators
    DRAMPowerLPDDR6(const DRAMUtilsMemSpec_t& memSpec, const DRAMPower::config::SimConfig& config)
        : memSpec(memSpec)
        , config(config)
        , tCK(sc_core::sc_time(memSpec.memtimingspec.tCK, sc_core::SC_SEC))
        , groupsPerRank(memSpec.memarchitecturespec.nbrOfBankGroups)
        , banksPerRank(memSpec.memarchitecturespec.nbrOfBanks)
        , numSubChannels(static_cast<std::ptrdiff_t>(std::min<uint64_t>(NUMINTERFACES, memSpec.memarchitecturespec.nbrOfChannels)))
        , cores{Core_t(memSpec), Core_t(memSpec)}
        , interfaces{Interface_t(memSpec, config), Interface_t(memSpec, config)}
    {}

// Public member functions:
    // Starts/stops CK (and WCK in WCK-always-on mode) of the interface of the given physical
    // sub-channel. Calls that do not change the state are ignored.
    // A call at timestamp 0 sets the initial state and must happen before the first command.
    // NOTE: DRAMPower requires a state change to happen strictly after the previous one.
    void setInterfaceEnabled(std::size_t physicalChannel, DRAMPower::timestamp_t timestamp, bool enabled) {
        Interface_t& interface = interfaces[physicalChannel % NUMINTERFACES];
        if (enabled == interface.isEnabled())
            return;
        
        if (0 == timestamp) {
            // The clocks are started at 0 and cannot be stopped at the same timestamp, so the
            // interface is recreated in the requested state instead.
            // not really elegant but works
            assert(0 == interface.getLastCommandTime() && "Initial state set after the first command");
            interface = Interface_t(memSpec, config, enabled);
            return;
        }
        
        if (enabled)
            interface.enable(timestamp);
        else
            interface.disable(timestamp);
    }

    static constexpr std::size_t getInterfaceCount()  {
        return NUMINTERFACES;
    }

    void doCommand(std::size_t logicalChannel, std::size_t physicalChannel, const DRAMPower::LPDDR6Command& command) {
        cores[logicalChannel % NUMINTERFACES].doCommand(command);
        interfaces[physicalChannel % NUMINTERFACES].doCommand(command);
    }

    void doCommand(std::size_t logicalChannel,
                     std::size_t physicalChannel,
                     const tlm::tlm_generic_payload& trans,
                     Command dramCommand,
                     const sc_core::sc_time& delay) {
        auto rank =
            static_cast<std::size_t>(ControllerExtension::getRank(trans)); // relative to the channel
        auto bank_group = static_cast<std::size_t>(
            ControllerExtension::getBankGroup(trans)) % groupsPerRank; // relative to the rank
        auto bank = static_cast<std::size_t>(
            ControllerExtension::getBank(trans)) % banksPerRank; // relative to the rank
        auto dbank = static_cast<std::size_t>(
            ControllerExtension::getDualBank(trans)) % banksPerRank; // relative to the rank
        auto row = static_cast<std::size_t>(ControllerExtension::getRow(trans));
        auto column = static_cast<std::size_t>(ControllerExtension::getColumn(trans));
        uint64_t cycle = std::lround((sc_core::sc_time_stamp() + delay) / tCK);

        // NOTE:
        // banks are relative to the rank
        // bankgroups are relative to the rank

        DRAMPower::LPDDR6TargetCoordinate target;
        target.bank = bank;
        target.dbank = dbank;
        target.bankGroup = bank_group;
        target.rank = rank;
        target.row = row;
        target.column = column;
        // SC operand (CA3 at F1): sub-channel the command belongs to. Only evaluated by the
        // device in efficiency mode, a valid level ("V") in normal mode.
        target.subChannel = logicalChannel % NUMINTERFACES;

        // TODO read, write data for interface calculation
        uint8_t* data = trans.get_data_ptr();                  // Can be nullptr if no data
        auto datasize = trans.get_data_length() * 8; // Is always set

        DRAMPower::LPDDR6Command command(cycle, dramCommand.toDRAMPowerCommand(), target, data, datasize);
        doCommand(logicalChannel, physicalChannel, command);
    }

    void getWindowStats(DRAMPower::timestamp_t timestamp, DRAMPower::SimulationStats& stats) {
        std::for_each(cores.begin(), cores.begin() + numSubChannels, [timestamp, &stats](Core_t& core) {
            DRAMPower::SimulationStats localstats{};
            core.getWindowStats(timestamp, localstats);
            stats += localstats;
        });
        std::for_each(interfaces.begin(), interfaces.begin() + numSubChannels, [timestamp, &stats](Interface_t& interface) {
            DRAMPower::SimulationStats localstats{};
            interface.getWindowStats(timestamp, localstats);
            stats += localstats;
        });
    }

    [[nodiscard]] DRAMPower::SimulationStats getWindowStats(DRAMPower::timestamp_t timestamp) {
        DRAMPower::SimulationStats stats;
        getWindowStats(timestamp, stats);
        return stats;
    }

    [[nodiscard]] DRAMPower::timestamp_t getLastCommandTime() {
        DRAMPower::timestamp_t max = 0;
        std::for_each(cores.begin(), cores.begin() + numSubChannels, [&max](Core_t& core) {
            max = std::max(max, core.getLastCommandTime());
        });
        std::for_each(interfaces.begin(), interfaces.begin() + numSubChannels, [&max](Interface_t& interface) {
            max = std::max(max, interface.getLastCommandTime());
        });
        return max;
    }

    [[nodiscard]] DRAMPower::interface_energy_info_t calcInterfaceEnergy(const DRAMPower::SimulationStats& stats) const {
        CalcInterface_t calculation(memSpec);
        return calculation.calculateEnergy(stats);
    }

    [[nodiscard]] DRAMPower::interface_energy_info_t calcInterfaceEnergy(DRAMPower::timestamp_t timestamp) {
        return calcInterfaceEnergy(getWindowStats(timestamp));
    }

    [[nodiscard]] DRAMPower::energy_t calcCoreEnergy(const DRAMPower::SimulationStats& stats) const {
        CalcCore_t calculation(memSpec);
        return calculation.calcEnergy(stats);
    }

    [[nodiscard]] DRAMPower::energy_t calcCoreEnergy(DRAMPower::timestamp_t timestamp) {
        return calcCoreEnergy(getWindowStats(timestamp));
    }

    [[nodiscard]] double getTotalEnergy(DRAMPower::SimulationStats& stats) const {
        return calcCoreEnergy(stats).total() + calcInterfaceEnergy(stats).total();
    }

    [[nodiscard]] double getTotalEnergy(DRAMPower::timestamp_t timestamp) {
        return calcCoreEnergy(timestamp).total() + calcInterfaceEnergy(timestamp).total();
    }

    [[nodiscard]] Interface_t& getInterface(std::size_t channel) {
        return interfaces.at(channel);
    }

    [[nodiscard]] const Interface_t& getInterface(std::size_t channel) const {
        return interfaces.at(channel);
    }

    [[nodiscard]] Core_t& getCore(std::size_t channel) {
        return cores.at(channel);
    }

    [[nodiscard]] const Core_t& getCore(std::size_t channel) const {
        return cores.at(channel);
    }

    [[nodiscard]] bool isSerializable() const {
        return std::all_of(cores.begin(), cores.end(), [](const Core_t& core){
            return core.isSerializable();
        });
    }

    void deserialize(std::istream& stream) override {
        for (auto& core : cores)
        {
            core.deserialize(stream);
        }
        for (auto& interface : interfaces)
        {
            interface.deserialize(stream);
        }
    }
    
    void serialize(std::ostream& stream) const override {
        for (const auto& core : cores)
        {
            core.serialize(stream);
        }
        for (const auto& interface : interfaces)
        {
            interface.serialize(stream);
        }
    }

// Private member variables
private:
    MemSpec_t memSpec;
    DRAMPower::config::SimConfig config;
    sc_core::sc_time tCK;
    uint64_t groupsPerRank{};
    uint64_t banksPerRank{};
    // Number of simulated sub-channels (1 if the memspec only models a single sub-channel).
    // Cores and interfaces of non-simulated sub-channels are excluded from the statistics.
    std::ptrdiff_t numSubChannels;
    std::array<Core_t, NUMINTERFACES> cores;
    std::array<Interface_t, NUMINTERFACES> interfaces;
};

} // namespace DRAMSys

#endif /* DRAMPowerLPDDR6_H */
