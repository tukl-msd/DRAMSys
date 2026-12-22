#include "CheckerDDR5.h"
#include "DRAMSys/common/DebugManager.h"

#include <algorithm>
#include <array>
#include <string>

using namespace sc_core;
using namespace tlm;

namespace DRAMSys
{

namespace
{

const std::array<Command, 4> kWriteCommands = {
    Command::WR, Command::MWR, Command::WRA, Command::MWRA};
const std::array<Command, 6> kReadWriteCommands = {
    Command::RD, Command::RDA, Command::WR, Command::MWR, Command::WRA, Command::MWRA};

bool isWriteCommand(Command command)
{
    return std::any_of(kWriteCommands.begin(), kWriteCommands.end(),
                       [&](Command write) { return write == command; });
}

bool isReadCommand(Command command)
{
    return command == Command::RD || command == Command::RDA;
}

bool requiresRmwWrite(Command command, uint64_t bitWidth)
{
    if (bitWidth == 4)
        return isWriteCommand(command);
    return command == Command::MWR || command == Command::MWRA;
}

bool isEcsTrigger(Command command)
{
    return command == Command::REFAB || command == Command::SREFEN ||
           (command == Command::MPC && command.getOpcode() == Command::MPC_ECS);
}

enum class MpcTarget : std::size_t
{
    AllBanksIdle = 0,
    ZqStart = 1,
    ZqLatch = 2
};

bool isSupportedCommand(Command command)
{
    switch (command)
    {
    case Command::RD:
    case Command::RDA:
    case Command::WR:
    case Command::MWR:
    case Command::WRA:
    case Command::MWRA:
    case Command::ACT:
    case Command::PREPB:
    case Command::PRESB:
    case Command::PREAB:
    case Command::REFSB:
    case Command::REFAB:
    case Command::RFMSB:
    case Command::RFMAB:
    case Command::PDEA:
    case Command::PDEP:
    case Command::PDXA:
    case Command::PDXP:
    case Command::SREFEN:
    case Command::SREFEX:
    case Command::MRR:
    case Command::MRW:
    case Command::MPC:
    case Command::VREFCA:
    case Command::VREFCS:
        return true;
    default:
        return false;
    }
}

void reportUnsupportedCommand(Command command)
{
    SC_REPORT_FATAL("CheckerDDR5",
                    ("Command not supported by the minimal DDR5 model: " +
                     command.toString())
                        .c_str());
}

bool validateCommand(Command command)
{
    if (!isSupportedCommand(command))
    {
        reportUnsupportedCommand(command);
        return false;
    }
    if (command == Command::MPC && !Command::isSupportedMpcOpcode(command.getOpcode()))
    {
        SC_REPORT_FATAL("CheckerDDR5",
                        ("Unsupported MPC opcode for the minimal DDR5 model: " +
                         std::to_string(command.getOpcode()))
                            .c_str());
        return false;
    }
    return true;
}

} // namespace

CheckerDDR5::CheckerDDR5(const MemSpecDDR5& memSpec, const McConfig& config) :
    memSpec(memSpec)
{
    if (config.phyDelayFw != SC_ZERO_TIME || config.phyDelayBw != SC_ZERO_TIME)
        SC_REPORT_FATAL(
            "CheckerDDR5",
            "McConfig PhyDelayFw and PhyDelayBw must be zero for DDR5; use memspec "
            "PHY_CA_Latency, PHY_Read_Latency, and PHY_Write_Latency.");
    for (std::size_t dimm = 0; dimm < memSpec.dimmsPerChannel; ++dimm)
    {
        const sc_time latestWriteDelay = memSpec.tPHYCA + memSpec.tRCDLatency[dimm] +
                                         memSpec.tWL + memSpec.tDBWriteLatency;
        if (memSpec.tPHYWrite > latestWriteDelay)
            SC_REPORT_FATAL(
                "CheckerDDR5",
                "PHY_Write_Latency requires write data to launch before the write command.");
    }
    if (config.refreshPolicy != McConfig::RefreshPolicy::NoRefresh &&
        config.refreshPolicy != McConfig::RefreshPolicy::AllBank &&
        config.refreshPolicy != McConfig::RefreshPolicy::SameBank)
        SC_REPORT_FATAL(
            "CheckerDDR5",
            "The minimal DDR5 model supports only all-bank, same-bank, and no refresh.");
    if (config.refreshManagement &&
        (memSpec.getRAAIMT() == 0 || memSpec.getRAAMMT() == 0 || memSpec.getRAADEC() == 0))
        SC_REPORT_FATAL(
            "CheckerDDR5",
            "Refresh management requires nonzero RAAIMT, RAAMMT, and RAADEC.");

    nextCommandByBank.fill(
        {BankVector<sc_time>(memSpec.numberOfChannels * memSpec.banksPerChannel, SC_ZERO_TIME)});
    nextCommandByBankGroup.fill({BankGroupVector<sc_time>(
        memSpec.numberOfChannels * memSpec.bankGroupsPerChannel, SC_ZERO_TIME)});
    nextCommandByRank.fill(
        {RankVector<sc_time>(memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME)});
    for (auto& target : nextMpcByTarget)
        target = RankVector<sc_time>(
            memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME);
    nextTrainingMrr = RankVector<sc_time>(
        memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME);
    nextNonTrainingMrr = RankVector<sc_time>(
        memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME);
    ecsDeadlines = RankVector<sc_time>(
        memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME);
    for (std::size_t channel = 0; channel < memSpec.numberOfChannels; ++channel)
    {
        for (std::size_t rankRelative = 0; rankRelative < memSpec.ranksPerChannel;
             ++rankRelative)
        {
            const std::size_t dimmRelative = rankRelative / memSpec.ranksPerDIMM;
            ecsDeadlines[Rank(channel * memSpec.ranksPerChannel + rankRelative)] =
                memSpec.tPHYCA + memSpec.tRCDLatency[dimmRelative] + memSpec.tECSint;
        }
    }
    bankActive.assign(memSpec.numberOfChannels * memSpec.banksPerChannel, false);
    last4ActivatesOnRank =
        RankVector<std::queue<sc_time>>(memSpec.numberOfChannels * memSpec.ranksPerChannel);

    tBURST = (static_cast<double>(memSpec.defaultBurstLength) /
              static_cast<double>(memSpec.dataRate)) *
             memSpec.tCK;
    tRDWR = ((((memSpec.tRL + tBURST) + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE);
    tRDWR_R = ((((memSpec.tRL + tBURST) + memSpec.tRTRS) - memSpec.tWL) + memSpec.tWPRE);
    tWRRD_S = ((memSpec.tWL + tBURST) + memSpec.tWTR_S);
    tWRRD_L = ((memSpec.tWL + tBURST) + memSpec.tWTR_L);
    tWRRD_M = ((memSpec.tWL + tBURST) + memSpec.tWTR_M);
    tWRRD_R = ((((memSpec.tWL + tBURST) + memSpec.tRTRS) - memSpec.tRL) + memSpec.tRPRE);
    tRDAACT = (memSpec.tRTP + memSpec.tRP);
    tWRPRE = ((memSpec.tWL + tBURST) + memSpec.tWR);
    tWRAACT = (tWRPRE + memSpec.tRP);
    tRDPDEN = ((memSpec.tRL + tBURST) + memSpec.tCK);
    tWRPDEN = ((memSpec.tWL + tBURST) + memSpec.tWR);
    tWRAPDEN = (((memSpec.tWL + tBURST) + memSpec.tWR) + memSpec.tCK);

    nextCommandOnBus = std::vector<sc_time>(memSpec.numberOfChannels, SC_ZERO_TIME);
    nextQcaCommandOnBus = std::vector<sc_time>(
        memSpec.numberOfChannels * memSpec.dimmsPerChannel, SC_ZERO_TIME);
    hostReadWindows = std::vector<std::vector<HostDataWindow>>(memSpec.numberOfChannels);
    hostWriteWindows = std::vector<std::vector<HostDataWindow>>(memSpec.numberOfChannels);
}

sc_time CheckerDDR5::getDataBufferDelay(Command command) const
{
    return memSpec.getDataBufferDelay(command);
}

sc_time CheckerDDR5::getPhyCommandDelay() const
{
    return memSpec.getPhyCommandDelay();
}

sc_time CheckerDDR5::getPhyReadDelay() const
{
    return memSpec.getPhyReadDelay();
}

sc_time CheckerDDR5::getPhyWriteDelay() const
{
    return memSpec.getPhyWriteDelay();
}

sc_time CheckerDDR5::getHostCommandLength(Command command) const
{
    return memSpec.getHostCommandLength(command);
}

sc_time CheckerDDR5::getQcaCommandLength(Command command) const
{
    return memSpec.getQcaCommandLength(command);
}

sc_time CheckerDDR5::getQcaCommandSetupTime() const
{
    return memSpec.getQcaCommandSetupTime();
}

sc_time CheckerDDR5::getQcaCommandHoldTime() const
{
    return memSpec.getQcaCommandHoldTime();
}

TimeInterval CheckerDDR5::getQcaCommandInterval(Command command,
                                                sc_time rcdLatency) const
{
    return memSpec.getQcaCommandInterval(command, rcdLatency);
}

void CheckerDDR5::validateEcsInterval(Command command,
                                      Rank rank,
                                      const sc_time& currentTime) const
{
    if (currentTime > ecsDeadlines[rank])
    {
        SC_REPORT_FATAL(
            "CheckerDDR5",
            ("ECS interval tECSint exceeded before command " + command.toString() +
             "; issue REFAB, SREFEN, or MPC_ECS in time.")
                .c_str());
    }
}

sc_time CheckerDDR5::applyModuleDieLimits(Command command,
                                          std::size_t dimmRelative,
                                          int controllerID,
                                          sc_time earliestHost,
                                          sc_time rcdDelay) const
{
    const bool refresh = command == Command::REFAB;
    const bool write = isWriteCommand(command);
    if (!refresh && !write)
        return earliestHost;

    const uint64_t channelLimit = refresh ? memSpec.maxRefreshDiesPerChannel
                                          : memSpec.maxWriteDiesPerChannel;
    const uint64_t dimmLimit = refresh ? memSpec.maxRefreshDiesPerDIMM
                                       : memSpec.maxWriteDiesPerDIMM;
    if (channelLimit == 0 && dimmLimit == 0)
        return earliestHost;

    const uint64_t dies = memSpec.devicesPerRank;
    const sc_time activityStart = write ? memSpec.tWL : SC_ZERO_TIME;
    const sc_time activityDuration = write ? tBURST : memSpec.tRFC;
    const std::size_t channel = static_cast<std::size_t>(controllerID);

    auto isRelevant = [&](const ModuleActivity& activity, bool byChannel, bool byDimm)
    {
        if (activity.refresh != refresh)
            return false;
        if (byChannel)
            return activity.channel == channel;
        if (byDimm)
            return activity.dimm == dimmRelative;
        return false;
    };
    auto hasConflict = [&](uint64_t limit,
                           bool byChannel,
                           bool byDimm,
                           const sc_time& start,
                           const sc_time& end)
    {
        if (limit == 0)
            return false;
        if (dies > limit)
            return true;
        std::vector<sc_time> times{start, end};
        for (const ModuleActivity& activity : moduleActivities)
        {
            if (!isRelevant(activity, byChannel, byDimm))
                continue;
            if (activity.end <= start || activity.start >= end)
                continue;
            times.push_back(std::max(activity.start, start));
            times.push_back(std::min(activity.end, end));
        }
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end()), times.end());
        for (std::size_t i = 0; i + 1 < times.size(); ++i)
        {
            const sc_time& sample = times[i];
            if (sample < start || sample >= end)
                continue;
            uint64_t activeDies = dies;
            for (const ModuleActivity& activity : moduleActivities)
            {
                if (!isRelevant(activity, byChannel, byDimm))
                    continue;
                if (activity.start <= sample && sample < activity.end)
                    activeDies += activity.dies;
            }
            if (activeDies > limit)
                return true;
        }
        return false;
    };
    auto earliestConflictEnd = [&](bool byChannel,
                                    bool byDimm,
                                    const sc_time& start,
                                    const sc_time& end)
    {
        bool found = false;
        sc_time result = end;
        for (const ModuleActivity& activity : moduleActivities)
        {
            if (!isRelevant(activity, byChannel, byDimm))
                continue;
            if (activity.end <= start || activity.start >= end)
                continue;
            if (!found || activity.end < result)
            {
                found = true;
                result = activity.end;
            }
        }
        return result;
    };

    sc_time candidateHost = earliestHost;
    const std::size_t maxIterations = moduleActivities.size() + 2;
    for (std::size_t iteration = 0; iteration < maxIterations; ++iteration)
    {
        const sc_time start = candidateHost + memSpec.tPHYCA + rcdDelay + activityStart;
        const sc_time end = start + activityDuration;
        const bool channelConflict = hasConflict(channelLimit, true, false, start, end);
        const bool dimmConflict = hasConflict(dimmLimit, false, true, start, end);
        if (!channelConflict && !dimmConflict)
            break;
        sc_time nextStart = start;
        if (channelConflict)
            nextStart = std::max(nextStart, earliestConflictEnd(true, false, start, end));
        if (dimmConflict)
            nextStart = std::max(nextStart, earliestConflictEnd(false, true, start, end));
        if (nextStart <= start)
            nextStart = start + memSpec.tCK;
        candidateHost += nextStart - start;
    }
    return candidateHost;
}

sc_time CheckerDDR5::applyHostDataBusConstraints(Command command,
                                                  std::size_t dimmRelative,
                                                  int controllerID,
                                                  sc_time candidateHost) const
{
    const bool read = isReadCommand(command);
    if (!read && !isWriteCommand(command))
        return candidateHost;
    // Keep the existing timing when no PHY data delay is configured.
    if (memSpec.tPHYRead == SC_ZERO_TIME && memSpec.tPHYWrite == SC_ZERO_TIME)
        return candidateHost;

    const sc_time rcdDelay = memSpec.tRCDLatency[dimmRelative];
    const TimeInterval relative = memSpec.getHostDataStrobeInterval(command, rcdDelay);
    const std::size_t channel = static_cast<std::size_t>(controllerID);
    const auto& oppositeWindows = read ? hostWriteWindows[channel] : hostReadWindows[channel];

    sc_time earliestHost = candidateHost;
    const std::size_t maxIterations = oppositeWindows.size() + 1;
    for (std::size_t iteration = 0; iteration < maxIterations; ++iteration)
    {
        const sc_time windowStart = earliestHost + relative.start;
        const sc_time windowEnd = earliestHost + relative.end;
        sc_time nextHost = earliestHost;
        for (const HostDataWindow& window : oppositeWindows)
        {
            if (window.end <= windowStart || window.start >= windowEnd)
                continue;
            if (window.end > windowStart)
                nextHost = std::max(nextHost, earliestHost + (window.end - windowStart));
        }
        if (nextHost == earliestHost)
            break;
        earliestHost = nextHost;
    }
    return earliestHost;
}

void CheckerDDR5::pruneHostDataWindows(const sc_time& currentTime)
{
    auto prune = [&](std::vector<std::vector<HostDataWindow>>& windows)
    {
        for (auto& channelWindows : windows)
        {
            channelWindows.erase(
                std::remove_if(channelWindows.begin(),
                               channelWindows.end(),
                               [&](const HostDataWindow& window)
                               { return window.end <= currentTime; }),
                channelWindows.end());
        }
    };
    prune(hostReadWindows);
    prune(hostWriteWindows);
}

sc_time CheckerDDR5::timeToSatisfyConstraints(Command command,
                                              const tlm_generic_payload& payload,
                                              int controllerID) const
{
    if (!validateCommand(command))
        return SC_ZERO_TIME;

    const std::size_t bankOffset = controllerID * memSpec.banksPerChannel;
    const std::size_t bankRelative =
        static_cast<std::size_t>(ControllerExtension::getBank(payload));
    const auto bank = static_cast<Bank>(bankOffset + bankRelative);
    const auto bankGroup =
        static_cast<BankGroup>(controllerID * memSpec.bankGroupsPerChannel +
                               static_cast<std::size_t>(ControllerExtension::getBankGroup(payload)));
    const std::size_t rankRelative =
        static_cast<std::size_t>(ControllerExtension::getRank(payload));
    const auto rank = static_cast<Rank>(controllerID * memSpec.ranksPerChannel + rankRelative);
    const std::size_t rankBase = rankRelative * memSpec.banksPerRank;
    const std::size_t dimmRelative = rankRelative / memSpec.ranksPerDIMM;
    const std::size_t dimmBusIndex =
        static_cast<std::size_t>(controllerID) * memSpec.dimmsPerChannel + dimmRelative;
    const sc_time rcdDelay = memSpec.tRCDLatency[dimmRelative];
    const sc_time commandDelay = memSpec.tPHYCA + rcdDelay;
    validateEcsInterval(command, rank, sc_time_stamp() + commandDelay);

    sc_time earliestDramConstraint = SC_ZERO_TIME;
    if (command.isGroupCommand())
    {
        // Group commands target the same bank index in every bank group of their rank.
        for (std::size_t bankID = bankRelative % memSpec.banksPerGroup;
             bankID < memSpec.banksPerRank;
             bankID += memSpec.banksPerGroup)
            earliestDramConstraint = std::max(
                earliestDramConstraint,
                nextCommandByBank[command][static_cast<Bank>(bankOffset + rankBase + bankID)]);
    }
    else
        earliestDramConstraint =
            std::max(earliestDramConstraint, nextCommandByBank[command][bank]);
    earliestDramConstraint =
        std::max(earliestDramConstraint, nextCommandByBankGroup[command][bankGroup]);
    earliestDramConstraint = std::max(earliestDramConstraint, nextCommandByRank[command][rank]);

    if (command == Command::MRR)
    {
        const auto& mrrTargets =
            (command.getOpcode() == Command::kTrainingPatternModeRegister) ? nextTrainingMrr
                                                                           : nextNonTrainingMrr;
        earliestDramConstraint = std::max(earliestDramConstraint, mrrTargets[rank]);
    }
    if (command == Command::MPC)
    {
        auto constrainFromTarget = [&](MpcTarget target)
        {
            earliestDramConstraint = std::max(
                earliestDramConstraint,
                nextMpcByTarget[static_cast<std::size_t>(target)][rank]);
        };
        if (command.getOpcode() == Command::MPC_ZQCST)
            constrainFromTarget(MpcTarget::ZqStart);
        else if (command.getOpcode() == Command::MPC_ZQCLH)
            constrainFromTarget(MpcTarget::ZqLatch);
        else if (Command::mpcRequiresAllBanksIdle(command.getOpcode()))
            constrainFromTarget(MpcTarget::AllBanksIdle);
    }

    earliestDramConstraint =
        std::max(earliestDramConstraint, nextQcaCommandOnBus[dimmBusIndex]);
    sc_time earliestTimeToStart =
        std::max(sc_time_stamp(), nextCommandOnBus[static_cast<std::size_t>(controllerID)]);
    if (earliestDramConstraint > commandDelay)
        earliestTimeToStart =
            std::max(earliestTimeToStart, earliestDramConstraint - commandDelay);

    const std::size_t channel = static_cast<std::size_t>(controllerID);
    const std::size_t maxIterations = moduleActivities.size() +
                                      hostReadWindows[channel].size() +
                                      hostWriteWindows[channel].size() + 4;
    sc_time earliestHost = earliestTimeToStart;
    for (std::size_t iteration = 0; iteration < maxIterations; ++iteration)
    {
        const sc_time withHostBus =
            applyHostDataBusConstraints(command, dimmRelative, controllerID, earliestHost);
        const sc_time withModuleLimits =
            applyModuleDieLimits(command, dimmRelative, controllerID, withHostBus, rcdDelay);
        if (withModuleLimits == earliestHost)
            break;
        earliestHost = withModuleLimits;
    }
    return earliestHost;
}

void CheckerDDR5::insert(Command command, const tlm_generic_payload& payload, int controllerID)
{
    if (!validateCommand(command))
        return;

    const std::size_t bankOffset = controllerID * memSpec.banksPerChannel;
    const std::size_t bankRelative = static_cast<std::size_t>(ControllerExtension::getBank(payload));
    const auto bankAbsolute = static_cast<Bank>(bankOffset + bankRelative);
    const std::size_t bankGroupOffset = controllerID * memSpec.bankGroupsPerChannel;
    const std::size_t bankGroupRelative =
        static_cast<std::size_t>(ControllerExtension::getBankGroup(payload));
    const auto bankGroupAbsolute = static_cast<BankGroup>(bankGroupOffset + bankGroupRelative);
    const std::size_t rankOffset = controllerID * memSpec.ranksPerChannel;
    const std::size_t rankRelative = static_cast<std::size_t>(ControllerExtension::getRank(payload));
    const auto rankAbsolute = static_cast<Rank>(rankOffset + rankRelative);
    const std::size_t rankBase = rankRelative * memSpec.banksPerRank;
    const std::size_t dimmRelative = rankRelative / memSpec.ranksPerDIMM;
    const std::size_t dimmBusIndex =
        static_cast<std::size_t>(controllerID) * memSpec.dimmsPerChannel + dimmRelative;

    auto allBanksIdle = [&]()
    {
        for (std::size_t bankID = 0; bankID < memSpec.banksPerRank; ++bankID)
        {
            if (bankActive[static_cast<std::size_t>(Bank(bankOffset + rankBase + bankID))])
                return false;
        }
        return true;
    };
    const bool requiresAllBanksIdle =
        command == Command::MRR || command == Command::MRW || command == Command::VREFCA ||
        command == Command::VREFCS ||
        (command == Command::MPC && Command::mpcRequiresAllBanksIdle(command.getOpcode()));
    if (requiresAllBanksIdle && !allBanksIdle())
    {
        SC_REPORT_FATAL("CheckerDDR5",
                        ("Command requires all banks idle: " + command.toString()).c_str());
        return;
    }

    PRINTDEBUGMESSAGE("CheckerDDR5",
                      "Changing state on bank " + std::to_string(bankRelative) +
                          " (relative bank number: " + std::to_string(bankRelative) + ")" +
                          " command is " + command.toString());

    const sc_time hostTime = sc_time_stamp();
    const sc_time currentTime = hostTime + memSpec.tPHYCA + memSpec.tRCDLatency[dimmRelative];
    validateEcsInterval(command, rankAbsolute, currentTime);
    if (isEcsTrigger(command))
        ecsDeadlines[rankAbsolute] = currentTime + memSpec.tECSint;

    auto constrainBank = [&](Command next, const sc_time& delay)
    {
        sc_time& earliest = nextCommandByBank[next][bankAbsolute];
        earliest = std::max(earliest, currentTime + delay);
    };
    auto constrainBankGroup = [&](Command next, const sc_time& delay)
    {
        sc_time& earliest = nextCommandByBankGroup[next][bankGroupAbsolute];
        earliest = std::max(earliest, currentTime + delay);
    };
    auto constrainOtherBanksInBankGroup = [&](Command next, const sc_time& delay)
    {
        const std::size_t bankInRank = bankRelative % memSpec.banksPerRank;
        for (std::size_t bankID = 0; bankID < memSpec.banksPerRank; ++bankID)
        {
            if (bankID == bankInRank ||
                bankID / memSpec.banksPerGroup != bankInRank / memSpec.banksPerGroup)
                continue;
            sc_time& earliest = nextCommandByBank[next][Bank(bankOffset + rankBase + bankID)];
            earliest = std::max(earliest, currentTime + delay);
        }
    };
    auto constrainRank = [&](Command next, const sc_time& delay)
    {
        sc_time& earliest = nextCommandByRank[next][rankAbsolute];
        earliest = std::max(earliest, currentTime + delay);
    };
    auto constrainSameBankGroup = [&](Command next, const sc_time& delay)
    {
        for (std::size_t bankID = bankRelative % memSpec.banksPerGroup;
             bankID < memSpec.banksPerRank;
             bankID += memSpec.banksPerGroup)
        {
            sc_time& earliest = nextCommandByBank[next][Bank(bankOffset + rankBase + bankID)];
            earliest = std::max(earliest, currentTime + delay);
        }
    };
    auto constrainOtherSameBankGroups = [&](Command next, const sc_time& delay)
    {
        for (std::size_t bankID = 0; bankID < memSpec.banksPerRank; ++bankID)
        {
            if (bankID % memSpec.banksPerGroup == bankRelative % memSpec.banksPerGroup)
                continue;
            sc_time& earliest = nextCommandByBank[next][Bank(bankOffset + rankBase + bankID)];
            earliest = std::max(earliest, currentTime + delay);
        }
    };
    auto constrainOtherRanks = [&](Command next, const sc_time& delay)
    {
        for (std::size_t otherRank = 0; otherRank < memSpec.ranksPerChannel; ++otherRank)
        {
            if (otherRank == rankRelative)
                continue;
            sc_time& earliest = nextCommandByRank[next][Rank(rankOffset + otherRank)];
            earliest = std::max(earliest, currentTime + delay);
        }
    };
    auto constrainAllBanks = [&](Command next, const sc_time& delay)
    {
        for (std::size_t bankID = 0; bankID < memSpec.banksPerRank; ++bankID)
        {
            sc_time& earliest = nextCommandByBank[next][Bank(bankOffset + rankBase + bankID)];
            earliest = std::max(earliest, currentTime + delay);
        }
    };
    auto constrainMpcTarget = [&](MpcTarget target, const sc_time& delay)
    {
        sc_time& earliest =
            nextMpcByTarget[static_cast<std::size_t>(target)][rankAbsolute];
        earliest = std::max(earliest, currentTime + delay);
    };
    auto constrainAllSupportedCommands = [&](const sc_time& delay,
                                             Command skip = Command::NOP)
    {
        for (std::size_t i = 0; i < Command::END_ENUM; ++i)
        {
            const Command next(static_cast<Command::Type>(i));
            if (isSupportedCommand(next) && next != skip)
                constrainRank(next, delay);
        }
    };
    auto constrainAfterPowerDown = [&](const sc_time& delay)
    {
        for (std::size_t i = 0; i < Command::END_ENUM; ++i)
        {
            const Command next(static_cast<Command::Type>(i));
            if (isSupportedCommand(next))
                constrainRank(next, delay);
        }
    };

    switch (command)
    {
    case Command::RD:
        constrainBank(Command::PREPB, memSpec.tRTP);
        constrainBank(Command::RD, memSpec.tCCD_L);
        constrainBank(Command::RDA, memSpec.tCCD_L);
        constrainOtherBanksInBankGroup(Command::RD, memSpec.tCCD_M);
        constrainOtherBanksInBankGroup(Command::RDA, memSpec.tCCD_M);
        constrainRank(Command::PREAB, memSpec.tRTP);
        constrainRank(Command::RD, memSpec.tCCD_S);
        constrainRank(Command::RDA, memSpec.tCCD_S);
        constrainOtherRanks(Command::RD, tBURST + memSpec.tRTRS);
        constrainOtherRanks(Command::RDA, tBURST + memSpec.tRTRS);
        constrainRank(Command::PDEA, tRDPDEN);
        constrainRank(Command::PDEP, tRDPDEN);
        constrainRank(Command::SREFEN, tRDPDEN);
        constrainRank(Command::MRR, tRDAACT);
        constrainRank(Command::MRW, tRDAACT);
        constrainMpcTarget(MpcTarget::AllBanksIdle, tRDAACT);
        constrainRank(Command::VREFCA, tRDAACT);
        constrainRank(Command::VREFCS, tRDAACT);
        for (const Command next : kWriteCommands)
        {
            constrainBank(next, tRDWR);
            constrainBankGroup(next, tRDWR);
            constrainRank(next, tRDWR);
            constrainOtherRanks(next, tRDWR_R);
        }
        break;

    case Command::RDA:
        constrainBank(Command::ACT, tRDAACT);
        constrainBank(Command::RD, memSpec.tCCD_L);
        constrainBank(Command::RDA, memSpec.tCCD_L);
        constrainOtherBanksInBankGroup(Command::RD, memSpec.tCCD_M);
        constrainOtherBanksInBankGroup(Command::RDA, memSpec.tCCD_M);
        constrainSameBankGroup(Command::REFSB, tRDAACT);
        constrainSameBankGroup(Command::RFMSB, tRDAACT);
        constrainRank(Command::RD, memSpec.tCCD_S);
        constrainRank(Command::RDA, memSpec.tCCD_S);
        constrainOtherRanks(Command::RD, tBURST + memSpec.tRTRS);
        constrainOtherRanks(Command::RDA, tBURST + memSpec.tRTRS);
        constrainRank(Command::PREAB, memSpec.tRTP);
        constrainRank(Command::REFAB, tRDAACT);
        constrainRank(Command::RFMAB, tRDAACT);
        constrainRank(Command::PDEA, tRDPDEN);
        constrainRank(Command::PDEP, tRDPDEN);
        constrainRank(Command::SREFEN, std::max(tRDPDEN, tRDAACT));
        constrainRank(Command::MRR, tRDAACT);
        constrainRank(Command::MRW, tRDAACT);
        constrainMpcTarget(MpcTarget::AllBanksIdle, tRDAACT);
        constrainRank(Command::VREFCA, tRDAACT);
        constrainRank(Command::VREFCS, tRDAACT);
        for (const Command next : kWriteCommands)
        {
            constrainBankGroup(next, tRDWR);
            constrainRank(next, tRDWR);
            constrainOtherRanks(next, tRDWR_R);
        }
        bankActive[static_cast<std::size_t>(bankAbsolute)] = false;
        break;

    case Command::WR:
    case Command::MWR:
    {
        constrainBank(Command::PREPB, tWRPRE);
        for (const Command next : kWriteCommands)
            constrainBank(next,
                          requiresRmwWrite(next, memSpec.bitWidth) ? memSpec.tCCD_L_WR
                                                                   : memSpec.tCCD_L_WR2);
        constrainBank(Command::RD, tWRRD_L);
        constrainBank(Command::RDA, std::max(tWRRD_L, tWRPRE - memSpec.tRTP));
        constrainOtherBanksInBankGroup(Command::WR, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::WRA, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::MWR, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::MWRA, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::RD, tWRRD_M);
        constrainOtherBanksInBankGroup(Command::RDA, tWRRD_M);
        constrainRank(Command::PREAB, tWRPRE);
        constrainRank(Command::RD, tWRRD_S);
        constrainRank(Command::RDA, tWRRD_S);
        constrainOtherRanks(Command::RD, tWRRD_R);
        constrainOtherRanks(Command::RDA, tWRRD_R);
        constrainRank(Command::PDEA, tWRPDEN);
        constrainRank(Command::PDEP, tWRPDEN);
        constrainRank(Command::SREFEN, tWRPDEN);
        constrainRank(Command::MRR, tWRAACT);
        constrainRank(Command::MRW, tWRAACT);
        constrainMpcTarget(MpcTarget::AllBanksIdle, tWRAACT);
        constrainRank(Command::VREFCA, tWRAACT);
        constrainRank(Command::VREFCS, tWRAACT);
        for (const Command next : kWriteCommands)
        {
            constrainRank(next, memSpec.tCCD_S_WR);
            constrainOtherRanks(next, tBURST + memSpec.tRTRS);
        }
        break;
    }

    case Command::WRA:
    case Command::MWRA:
    {
        constrainBank(Command::ACT, tWRAACT);
        constrainSameBankGroup(Command::REFSB, tWRAACT);
        constrainSameBankGroup(Command::RFMSB, tWRAACT);
        for (const Command next : kWriteCommands)
            constrainBank(next,
                          requiresRmwWrite(next, memSpec.bitWidth) ? memSpec.tCCD_L_WR
                                                                   : memSpec.tCCD_L_WR2);
        constrainOtherBanksInBankGroup(Command::WR, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::WRA, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::MWR, memSpec.tCCD_M_WR);
        constrainOtherBanksInBankGroup(Command::MWRA, memSpec.tCCD_M_WR);
        constrainBank(Command::RD, tWRRD_L);
        constrainBank(Command::RDA, std::max(tWRRD_L, tWRPRE - memSpec.tRTP));
        constrainOtherBanksInBankGroup(Command::RD, tWRRD_M);
        constrainOtherBanksInBankGroup(Command::RDA, tWRRD_M);
        constrainRank(Command::PREAB, tWRPRE);
        constrainRank(Command::REFAB, tWRAACT);
        constrainRank(Command::RFMAB, tWRAACT);
        constrainRank(Command::RD, tWRRD_S);
        constrainRank(Command::RDA, tWRRD_S);
        constrainOtherRanks(Command::RD, tWRRD_R);
        constrainOtherRanks(Command::RDA, tWRRD_R);
        constrainRank(Command::PDEA, tWRAPDEN);
        constrainRank(Command::PDEP, tWRAPDEN);
        constrainRank(Command::SREFEN, std::max(tWRAPDEN, tWRAACT));
        constrainRank(Command::MRR, tWRAACT);
        constrainRank(Command::MRW, tWRAACT);
        constrainMpcTarget(MpcTarget::AllBanksIdle, tWRAACT);
        constrainRank(Command::VREFCA, tWRAACT);
        constrainRank(Command::VREFCS, tWRAACT);
        for (const Command next : kWriteCommands)
        {
            constrainRank(next, memSpec.tCCD_S_WR);
            constrainOtherRanks(next, tBURST + memSpec.tRTRS);
        }
        bankActive[static_cast<std::size_t>(bankAbsolute)] = false;
        break;
    }

    case Command::ACT:
        constrainBank(Command::PREPB, memSpec.tRAS);
        constrainBank(Command::ACT, memSpec.tRC);
        for (const Command next : kReadWriteCommands)
            constrainBank(next, memSpec.tRCD);
        constrainBankGroup(Command::ACT, memSpec.tRRD_L);
        constrainSameBankGroup(Command::PRESB, memSpec.tRAS);
        constrainSameBankGroup(Command::REFSB, memSpec.tRC);
        constrainSameBankGroup(Command::RFMSB, memSpec.tRC);
        constrainOtherSameBankGroups(Command::REFSB, memSpec.tRRD_L);
        constrainOtherSameBankGroups(Command::RFMSB, memSpec.tRRD_L);
        constrainRank(Command::PREAB, memSpec.tRAS);
        constrainRank(Command::ACT, memSpec.tRRD_S);
        constrainRank(Command::REFAB, memSpec.tRC);
        constrainRank(Command::RFMAB, memSpec.tRC);
        constrainRank(Command::PDEA, memSpec.tACTPDEN);
        constrainRank(Command::PDEP, memSpec.tACTPDEN);
        constrainRank(Command::SREFEN, memSpec.tRC);

        last4ActivatesOnRank[rankAbsolute].push(currentTime +
                                                memSpec.getCommandLength(command));
        if (last4ActivatesOnRank[rankAbsolute].size() >= 4)
        {
            const sc_time constraint = last4ActivatesOnRank[rankAbsolute].front() -
                                       memSpec.getCommandLength(command) + memSpec.tFAW;
            sc_time& earliest = nextCommandByRank[Command::ACT][rankAbsolute];
            earliest = std::max(earliest, constraint);
            last4ActivatesOnRank[rankAbsolute].pop();
        }
        bankActive[static_cast<std::size_t>(bankAbsolute)] = true;
        break;

    case Command::PREPB:
        constrainBank(Command::ACT, memSpec.tRP);
        constrainSameBankGroup(Command::REFSB, memSpec.tRP);
        constrainSameBankGroup(Command::RFMSB, memSpec.tRP);
        constrainRank(Command::REFAB, memSpec.tRP);
        constrainRank(Command::RFMAB, memSpec.tRP);
        constrainRank(Command::PREPB, memSpec.tPPD);
        constrainRank(Command::PRESB, memSpec.tPPD);
        constrainRank(Command::PREAB, memSpec.tPPD);
        constrainRank(Command::PDEA, memSpec.tPRPDEN);
        constrainRank(Command::PDEP, memSpec.tPRPDEN);
        constrainRank(Command::SREFEN, memSpec.tRP);
        constrainRank(Command::MRR, memSpec.tRP);
        constrainRank(Command::MRW, memSpec.tRP);
        constrainMpcTarget(MpcTarget::AllBanksIdle, memSpec.tRP);
        constrainMpcTarget(MpcTarget::ZqStart, memSpec.tCK);
        constrainRank(Command::VREFCA, memSpec.tRP);
        constrainRank(Command::VREFCS, memSpec.tRP);
        bankActive[static_cast<std::size_t>(bankAbsolute)] = false;
        break;

    case Command::PRESB:
        constrainSameBankGroup(Command::ACT, memSpec.tRP);
        constrainSameBankGroup(Command::REFSB, memSpec.tRP);
        constrainSameBankGroup(Command::RFMSB, memSpec.tRP);
        constrainRank(Command::REFAB, memSpec.tRP);
        constrainRank(Command::RFMAB, memSpec.tRP);
        constrainRank(Command::PREPB, memSpec.tPPD);
        constrainRank(Command::PRESB, memSpec.tPPD);
        constrainRank(Command::PREAB, memSpec.tPPD);
        constrainRank(Command::PDEA, memSpec.tPRPDEN);
        constrainRank(Command::PDEP, memSpec.tPRPDEN);
        constrainRank(Command::SREFEN, memSpec.tRP);
        constrainRank(Command::MRR, memSpec.tRP);
        constrainRank(Command::MRW, memSpec.tRP);
        constrainMpcTarget(MpcTarget::AllBanksIdle, memSpec.tRP);
        constrainMpcTarget(MpcTarget::ZqStart, memSpec.tCK);
        constrainRank(Command::VREFCA, memSpec.tRP);
        constrainRank(Command::VREFCS, memSpec.tRP);
        for (std::size_t bankID = bankRelative % memSpec.banksPerGroup;
             bankID < memSpec.banksPerRank;
             bankID += memSpec.banksPerGroup)
            bankActive[static_cast<std::size_t>(Bank(bankOffset + rankBase + bankID))] = false;
        break;

    case Command::PREAB:
        constrainRank(Command::ACT, memSpec.tRP);
        constrainAllBanks(Command::REFSB, memSpec.tRP);
        constrainAllBanks(Command::RFMSB, memSpec.tRP);
        constrainRank(Command::REFAB, memSpec.tRP);
        constrainRank(Command::RFMAB, memSpec.tRP);
        constrainRank(Command::PREPB, memSpec.tPPD);
        constrainRank(Command::PRESB, memSpec.tPPD);
        constrainRank(Command::PREAB, memSpec.tPPD);
        constrainRank(Command::PDEA, memSpec.tPRPDEN);
        constrainRank(Command::PDEP, memSpec.tPRPDEN);
        constrainRank(Command::SREFEN, memSpec.tRP);
        constrainRank(Command::MRR, memSpec.tRP);
        constrainRank(Command::MRW, memSpec.tRP);
        constrainMpcTarget(MpcTarget::AllBanksIdle, memSpec.tRP);
        constrainMpcTarget(MpcTarget::ZqStart, memSpec.tCK);
        constrainRank(Command::VREFCA, memSpec.tRP);
        constrainRank(Command::VREFCS, memSpec.tRP);
        for (std::size_t bankID = 0; bankID < memSpec.banksPerRank; ++bankID)
            bankActive[static_cast<std::size_t>(Bank(bankOffset + rankBase + bankID))] = false;
        break;

    case Command::REFSB:
    case Command::RFMSB:
        constrainSameBankGroup(Command::ACT, memSpec.tRFCsb);
        constrainOtherSameBankGroups(Command::ACT, memSpec.tREFSBRD);
        constrainRank(Command::REFSB, memSpec.tRFCsb);
        constrainRank(Command::RFMSB, memSpec.tRFCsb);
        constrainRank(Command::REFAB, memSpec.tRFCsb);
        constrainRank(Command::RFMAB, memSpec.tRFCsb);
        constrainRank(Command::PDEA, memSpec.tREFPDEN);
        constrainRank(Command::PDEP, memSpec.tREFPDEN);
        constrainRank(Command::SREFEN, memSpec.tRFCsb);
        constrainRank(Command::MRR, memSpec.tRFCsb);
        constrainRank(Command::MRW, memSpec.tRFCsb);
        constrainMpcTarget(MpcTarget::AllBanksIdle, memSpec.tRFCsb);
        constrainRank(Command::VREFCA, memSpec.tRFCsb);
        constrainRank(Command::VREFCS, memSpec.tRFCsb);
        break;

    case Command::REFAB:
    case Command::RFMAB:
        constrainRank(Command::ACT, memSpec.tRFC);
        constrainRank(Command::PREPB, memSpec.tRFC);
        constrainRank(Command::PRESB, memSpec.tRFC);
        constrainRank(Command::PREAB, memSpec.tRFC);
        constrainRank(Command::REFSB, memSpec.tRFC);
        constrainRank(Command::RFMSB, memSpec.tRFC);
        constrainRank(Command::REFAB, memSpec.tRFC);
        constrainRank(Command::RFMAB, memSpec.tRFC);
        constrainRank(Command::PDEA, memSpec.tREFPDEN);
        constrainRank(Command::PDEP, memSpec.tREFPDEN);
        constrainRank(Command::SREFEN, memSpec.tRFC);
        constrainRank(Command::MRR, memSpec.tRFC);
        constrainRank(Command::MRW, memSpec.tRFC);
        constrainMpcTarget(MpcTarget::AllBanksIdle, memSpec.tRFC);
        constrainRank(Command::VREFCA, memSpec.tRFC);
        constrainRank(Command::VREFCS, memSpec.tRFC);
        break;

    case Command::PDEA:
        constrainRank(Command::PDXA, std::max(memSpec.tPD, memSpec.tCPDED));
        break;

    case Command::PDEP:
        constrainRank(Command::PDXP, std::max(memSpec.tPD, memSpec.tCPDED));
        break;

    case Command::PDXA:
    case Command::PDXP:
        constrainAfterPowerDown(memSpec.tXP);
        break;

    case Command::SREFEN:
        constrainRank(Command::SREFEX, memSpec.tCSL);
        break;

    case Command::SREFEX:
        constrainRank(Command::ACT, memSpec.tXS);
        constrainRank(Command::PREPB, memSpec.tXS);
        constrainRank(Command::PRESB, memSpec.tXS);
        constrainRank(Command::PREAB, memSpec.tXS);
        constrainRank(Command::REFSB, memSpec.tXS);
        constrainRank(Command::RFMSB, memSpec.tXS);
        constrainRank(Command::REFAB, memSpec.tXS);
        constrainRank(Command::RFMAB, memSpec.tXS);
        constrainRank(Command::PDEA, memSpec.tXS);
        constrainRank(Command::PDEP, memSpec.tXS);
        constrainRank(Command::SREFEN, memSpec.tXS);
        constrainRank(Command::MRW, memSpec.tXS);
        constrainRank(Command::MPC, memSpec.tXS);
        constrainRank(Command::VREFCA, memSpec.tXS);
        constrainRank(Command::VREFCS, memSpec.tXS);
        constrainRank(Command::MRR, memSpec.tXS_DLL);
        for (const Command next : kReadWriteCommands)
            constrainRank(next, memSpec.tXS_DLL);
        break;

    case Command::MRR:
    {
        constrainAllSupportedCommands(memSpec.tMRD, Command::MRR);
        constrainRank(Command::MRW, tRDPDEN);
        constrainRank(Command::MPC, tRDPDEN);
        constrainRank(Command::VREFCA, tRDPDEN);
        constrainRank(Command::VREFCS, tRDPDEN);
        constrainRank(Command::PDEA, tRDPDEN);
        constrainRank(Command::PDEP, tRDPDEN);
        constrainRank(Command::SREFEN, tRDPDEN);
        const bool training = command.getOpcode() == Command::kTrainingPatternModeRegister;
        sc_time& trainingTarget = nextTrainingMrr[rankAbsolute];
        trainingTarget =
            std::max(trainingTarget, currentTime + (training ? memSpec.tMRR_p : memSpec.tMRR));
        sc_time& nonTrainingTarget = nextNonTrainingMrr[rankAbsolute];
        nonTrainingTarget = std::max(nonTrainingTarget, currentTime + memSpec.tMRR);
        break;
    }

    case Command::MRW:
        constrainAllSupportedCommands(memSpec.tMRD, Command::MRW);
        constrainRank(Command::MRW, memSpec.tMRW);
        if (Command::isDfeModeRegister(command.getOpcode()))
        {
            for (const Command next : kReadWriteCommands)
                constrainRank(next, memSpec.tDFE);
        }
        break;

    case Command::MPC:
    {
        if (command.getOpcode() == Command::MPC_ECS)
        {
            constrainAllSupportedCommands(memSpec.getEcsOperationTime());
            break;
        }
        constrainAllSupportedCommands(memSpec.tMPC_Delay);
        if (command.getOpcode() == Command::MPC_ZQCST)
        {
            // A new calibration start or latch waits until the running calibration ends.
            constrainMpcTarget(MpcTarget::ZqStart, memSpec.tZQCAL);
            constrainMpcTarget(MpcTarget::ZqLatch, memSpec.tZQCAL);
        }
        else if (command.getOpcode() == Command::MPC_ZQCLH)
            constrainAllSupportedCommands(memSpec.tZQLAT);
        break;
    }

    case Command::VREFCA:
        constrainAllSupportedCommands(memSpec.tVrefCA_Delay);
        break;

    case Command::VREFCS:
        constrainAllSupportedCommands(memSpec.tVrefCS_Delay);
        break;

    default:
        reportUnsupportedCommand(command);
        return;
    }

    moduleActivities.erase(
        std::remove_if(moduleActivities.begin(),
                       moduleActivities.end(),
                       [&](const ModuleActivity& activity)
                       { return activity.end <= currentTime; }),
        moduleActivities.end());
    const sc_time hostCommandLength = memSpec.getHostCommandLength(command);
    const sc_time qcaCommandLength = memSpec.getQcaCommandLength(command);
    if (isWriteCommand(command))
    {
        moduleActivities.push_back({currentTime + memSpec.tWL,
                                    currentTime + memSpec.tWL + tBURST,
                                    memSpec.devicesPerRank,
                                    static_cast<std::size_t>(controllerID),
                                    dimmRelative,
                                    false});
    }
    else if (command == Command::REFAB)
    {
        moduleActivities.push_back({currentTime,
                                    currentTime + memSpec.tRFC,
                                    memSpec.devicesPerRank,
                                    static_cast<std::size_t>(controllerID),
                                    dimmRelative,
                                    true});
    }
    nextCommandOnBus[static_cast<std::size_t>(controllerID)] =
        std::max(nextCommandOnBus[static_cast<std::size_t>(controllerID)],
                 hostTime + hostCommandLength);
    nextQcaCommandOnBus[dimmBusIndex] =
        std::max(nextQcaCommandOnBus[dimmBusIndex], currentTime + qcaCommandLength);

    pruneHostDataWindows(hostTime);
    if (isReadCommand(command) || isWriteCommand(command))
    {
        const TimeInterval relative =
            memSpec.getHostDataStrobeInterval(command, memSpec.tRCDLatency[dimmRelative]);
        auto& windows = isReadCommand(command)
                            ? hostReadWindows[static_cast<std::size_t>(controllerID)]
                            : hostWriteWindows[static_cast<std::size_t>(controllerID)];
        windows.push_back({hostTime + relative.start, hostTime + relative.end});
    }
}

} // namespace DRAMSys
