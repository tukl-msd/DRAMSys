// Minimal DDR5 timing checker: all-bank and same-bank refresh, refresh management, power-down.

#ifndef CHECKERDDR5_H
#define CHECKERDDR5_H

#include "DRAMSys/controller/checker/CheckerIF.h"
#include "DRAMSys/configuration/memspec/MemSpecDDR5.h"
#include "DRAMSys/controller/McConfig.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <queue>
#include <vector>

namespace DRAMSys
{

class CheckerDDR5 final : public CheckerIF
{
public:
    CheckerDDR5(const MemSpecDDR5& memSpec, const McConfig& config);
    [[nodiscard]] sc_core::sc_time timeToSatisfyConstraints(Command command, const tlm::tlm_generic_payload& payload, int controllerID) const override;
    void insert(Command command, const tlm::tlm_generic_payload& payload, int controllerID) override;
    [[nodiscard]] sc_core::sc_time getDataBufferDelay(Command command) const;
    [[nodiscard]] sc_core::sc_time getPhyCommandDelay(std::size_t dimmRelative) const;
    [[nodiscard]] sc_core::sc_time getPhyReadDelay(std::size_t dimmRelative) const;
    [[nodiscard]] sc_core::sc_time getPhyWriteDelay(std::size_t dimmRelative) const;
    [[nodiscard]] sc_core::sc_time getHostCommandLength(Command command) const;
    [[nodiscard]] sc_core::sc_time getQcaCommandLength(Command command) const;
    [[nodiscard]] sc_core::sc_time getQcaCommandSetupTime() const;
    [[nodiscard]] sc_core::sc_time getQcaCommandHoldTime() const;
    [[nodiscard]] TimeInterval getQcaCommandInterval(Command command,
                                                    std::size_t dimmRelative) const;

private:
    static constexpr std::size_t kMpcTargetCount = 3;

    const MemSpecDDR5& memSpec;

    sc_core::sc_time tBURST;
    sc_core::sc_time tRDWR;
    sc_core::sc_time tRDWR_R;
    sc_core::sc_time tWRRD_S;
    sc_core::sc_time tWRRD_L;
    sc_core::sc_time tWRRD_M;
    sc_core::sc_time tWRRD_R;
    sc_core::sc_time tRDAACT;
    sc_core::sc_time tWRPRE;
    sc_core::sc_time tWRAACT;
    sc_core::sc_time tRDPDEN;
    sc_core::sc_time tWRPDEN;
    sc_core::sc_time tWRAPDEN;

    template<typename T>
    using CommandArray = std::array<T, Command::END_ENUM>;
    template<typename T>
    using BankVector = ControllerVector<Bank, T>;
    template<typename T>
    using BankGroupVector = ControllerVector<BankGroup, T>;
    template<typename T>
    using RankVector = ControllerVector<Rank, T>;

    CommandArray<BankVector<sc_core::sc_time>> nextCommandByBank;
    CommandArray<BankGroupVector<sc_core::sc_time>> nextCommandByBankGroup;
    CommandArray<RankVector<sc_core::sc_time>> nextCommandByRank;
    std::array<RankVector<sc_core::sc_time>, kMpcTargetCount> nextMpcByTarget;
    RankVector<sc_core::sc_time> nextTrainingMrr;
    RankVector<sc_core::sc_time> nextNonTrainingMrr;
    RankVector<sc_core::sc_time> ecsDeadlines;
    std::vector<bool> bankActive;

    RankVector<std::queue<sc_core::sc_time>> last4ActivatesOnRank;
    std::vector<sc_core::sc_time> nextCommandOnBus;
    std::vector<sc_core::sc_time> nextQcaCommandOnBus;

    struct ModuleActivity
    {
        sc_core::sc_time start;
        sc_core::sc_time end;
        uint64_t dies;
        std::size_t channel;
        std::size_t dimm;
        bool refresh;
    };
    std::vector<ModuleActivity> moduleActivities;

    struct HostDataWindow
    {
        sc_core::sc_time start;
        sc_core::sc_time end;
    };
    std::vector<std::vector<HostDataWindow>> hostDataWindows;

    void validateEcsInterval(Command command,
                             Rank rank,
                             const sc_core::sc_time& currentTime) const;
    [[nodiscard]] sc_core::sc_time applyHostDataBusConstraints(
        Command command,
        std::size_t dimmRelative,
        int controllerID,
        sc_core::sc_time candidateHost) const;
    void pruneHostDataWindows(const sc_core::sc_time& currentTime);

    [[nodiscard]] sc_core::sc_time
    applyModuleDieLimits(Command command,
                         std::size_t dimmRelative,
                         int controllerID,
                         sc_core::sc_time earliestHost,
                         sc_core::sc_time commandDelay) const;
};

} // namespace DRAMSys

#endif // CHECKERDDR5_H
