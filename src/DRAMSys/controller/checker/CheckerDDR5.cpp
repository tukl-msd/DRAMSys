#include "CheckerDDR5.h"
#include "DRAMSys/common/DebugManager.h"

#include <algorithm>
#include <array>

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
    case Command::PREAB:
    case Command::REFAB:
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

} // namespace

CheckerDDR5::CheckerDDR5(const MemSpecDDR5& memSpec, const McConfig& config) :
    memSpec(memSpec)
{
    if (config.refreshPolicy != McConfig::RefreshPolicy::AllBank)
        SC_REPORT_FATAL("CheckerDDR5",
                        "The minimal DDR5 model supports only all-bank refresh.");
    if (config.refreshManagement)
        SC_REPORT_FATAL("CheckerDDR5",
                        "The minimal DDR5 model does not support refresh management.");
    if (config.powerDownPolicy != McConfig::PowerDownPolicy::NoPowerDown)
        SC_REPORT_FATAL("CheckerDDR5",
                        "The minimal DDR5 model does not support power-down.");

    nextCommandByBank.fill(
        {BankVector<sc_time>(memSpec.numberOfChannels * memSpec.banksPerChannel, SC_ZERO_TIME)});
    nextCommandByBankGroup.fill({BankGroupVector<sc_time>(
        memSpec.numberOfChannels * memSpec.bankGroupsPerChannel, SC_ZERO_TIME)});
    nextCommandByRank.fill(
        {RankVector<sc_time>(memSpec.numberOfChannels * memSpec.ranksPerChannel, SC_ZERO_TIME)});
    last4ActivatesOnRank =
        RankVector<std::queue<sc_time>>(memSpec.numberOfChannels * memSpec.ranksPerChannel);

    tBURST = (static_cast<double>(memSpec.defaultBurstLength) /
              static_cast<double>(memSpec.dataRate)) *
             memSpec.tCK;
    tRDWR = ((((memSpec.tRL + tBURST) + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE);
    tWRRD_S = ((memSpec.tWL + tBURST) + memSpec.tWTR_S);
    tWRRD_L = ((memSpec.tWL + tBURST) + memSpec.tWTR_L);
    tRDAACT = (memSpec.tRTP + memSpec.tRP);
    tWRPRE = ((memSpec.tWL + tBURST) + memSpec.tWR);
    tWRAACT = (tWRPRE + memSpec.tRP);

    nextCommandOnBus = std::vector<sc_time>(memSpec.numberOfChannels, SC_ZERO_TIME);
}

sc_time CheckerDDR5::timeToSatisfyConstraints(Command command,
                                              const tlm_generic_payload& payload,
                                              int controllerID) const
{
    if (!isSupportedCommand(command))
    {
        reportUnsupportedCommand(command);
        return SC_ZERO_TIME;
    }

    const auto bank = static_cast<Bank>(controllerID * memSpec.banksPerChannel +
                                        static_cast<std::size_t>(ControllerExtension::getBank(payload)));
    const auto bankGroup =
        static_cast<BankGroup>(controllerID * memSpec.bankGroupsPerChannel +
                               static_cast<std::size_t>(ControllerExtension::getBankGroup(payload)));
    const auto rank = static_cast<Rank>(controllerID * memSpec.ranksPerChannel +
                                        static_cast<std::size_t>(ControllerExtension::getRank(payload)));

    sc_time earliestTimeToStart = sc_time_stamp();
    earliestTimeToStart = std::max(earliestTimeToStart, nextCommandByBank[command][bank]);
    earliestTimeToStart = std::max(earliestTimeToStart, nextCommandByBankGroup[command][bankGroup]);
    earliestTimeToStart = std::max(earliestTimeToStart, nextCommandByRank[command][rank]);
    earliestTimeToStart = std::max(earliestTimeToStart, nextCommandOnBus[controllerID]);

    return earliestTimeToStart;
}

void CheckerDDR5::insert(Command command, const tlm_generic_payload& payload, int controllerID)
{
    if (!isSupportedCommand(command))
    {
        reportUnsupportedCommand(command);
        return;
    }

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

    PRINTDEBUGMESSAGE("CheckerDDR5",
                      "Changing state on bank " + std::to_string(bankRelative) +
                          " (relative bank number: " + std::to_string(bankRelative) + ")" +
                          " command is " + command.toString());

    const sc_time& currentTime = sc_time_stamp();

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
    auto constrainRank = [&](Command next, const sc_time& delay)
    {
        sc_time& earliest = nextCommandByRank[next][rankAbsolute];
        earliest = std::max(earliest, currentTime + delay);
    };

    switch (command)
    {
    case Command::RD:
        constrainBank(Command::PREPB, memSpec.tRTP);
        constrainBank(Command::RD, memSpec.tCCD_L);
        constrainBank(Command::RDA, memSpec.tCCD_L);
        constrainBankGroup(Command::RD, memSpec.tCCD_L);
        constrainBankGroup(Command::RDA, memSpec.tCCD_L);
        constrainRank(Command::PREAB, memSpec.tRTP);
        constrainRank(Command::RD, memSpec.tCCD_S);
        constrainRank(Command::RDA, memSpec.tCCD_S);
        for (const Command next : kWriteCommands)
        {
            constrainBank(next, tRDWR);
            constrainBankGroup(next, tRDWR);
            constrainRank(next, tRDWR);
        }
        break;

    case Command::RDA:
        constrainBank(Command::ACT, tRDAACT);
        constrainBankGroup(Command::RD, memSpec.tCCD_L);
        constrainBankGroup(Command::RDA, memSpec.tCCD_L);
        constrainRank(Command::RD, memSpec.tCCD_S);
        constrainRank(Command::RDA, memSpec.tCCD_S);
        constrainRank(Command::PREAB, memSpec.tRTP);
        constrainRank(Command::REFAB, tRDAACT);
        for (const Command next : kWriteCommands)
        {
            constrainBankGroup(next, tRDWR);
            constrainRank(next, tRDWR);
        }
        break;

    case Command::WR:
    case Command::MWR:
    {
        const bool masked = (command == Command::MWR);
        const sc_time& longWriteDelay = masked ? memSpec.tCCD_L_WR : memSpec.tCCD_L_WR2;

        constrainBank(Command::PREPB, tWRPRE);
        constrainBank(Command::WR, longWriteDelay);
        constrainBank(Command::WRA, longWriteDelay);
        constrainBank(Command::MWR, memSpec.tCCD_L_WR);
        constrainBank(Command::MWRA, memSpec.tCCD_L_WR);
        constrainBank(Command::RD, tWRRD_L);
        constrainBank(Command::RDA, std::max(tWRRD_L, tWRPRE - memSpec.tRTP));
        constrainBankGroup(Command::WR, longWriteDelay);
        constrainBankGroup(Command::WRA, longWriteDelay);
        constrainBankGroup(Command::MWR, memSpec.tCCD_L_WR);
        constrainBankGroup(Command::MWRA, memSpec.tCCD_L_WR);
        constrainBankGroup(Command::RD, tWRRD_L);
        constrainBankGroup(Command::RDA, tWRRD_L);
        constrainRank(Command::PREAB, tWRPRE);
        constrainRank(Command::RD, tWRRD_S);
        constrainRank(Command::RDA, tWRRD_S);
        for (const Command next : kWriteCommands)
            constrainRank(next, memSpec.tCCD_S_WR);
        break;
    }

    case Command::WRA:
    case Command::MWRA:
    {
        const bool masked = (command == Command::MWRA);
        const sc_time& longWriteDelay = masked ? memSpec.tCCD_L_WR : memSpec.tCCD_L_WR2;

        constrainBank(Command::ACT, tWRAACT);
        constrainBankGroup(Command::WR, longWriteDelay);
        constrainBankGroup(Command::WRA, longWriteDelay);
        constrainBankGroup(Command::MWR, memSpec.tCCD_L_WR);
        constrainBankGroup(Command::MWRA, memSpec.tCCD_L_WR);
        constrainBankGroup(Command::RD, tWRRD_L);
        constrainBankGroup(Command::RDA, tWRRD_L);
        constrainRank(Command::PREAB, tWRPRE);
        constrainRank(Command::REFAB, tWRPRE + memSpec.tRP);
        constrainRank(Command::RD, tWRRD_S);
        constrainRank(Command::RDA, tWRRD_S);
        for (const Command next : kWriteCommands)
            constrainRank(next, memSpec.tCCD_S_WR);
        break;
    }

    case Command::ACT:
        constrainBank(Command::PREPB, memSpec.tRAS);
        constrainBank(Command::ACT, memSpec.tRC);
        for (const Command next : kReadWriteCommands)
            constrainBank(next, memSpec.tRCD);
        constrainBankGroup(Command::ACT, memSpec.tRRD_L);
        constrainRank(Command::PREAB, memSpec.tRAS);
        constrainRank(Command::ACT, memSpec.tRRD_S);
        constrainRank(Command::REFAB, memSpec.tRC);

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
        break;

    case Command::PREPB:
        constrainBank(Command::ACT, memSpec.tRP);
        constrainRank(Command::REFAB, memSpec.tRP);
        break;

    case Command::PREAB:
        constrainRank(Command::ACT, memSpec.tRP);
        constrainRank(Command::REFAB, memSpec.tRP);
        break;

    case Command::REFAB:
        constrainRank(Command::ACT, memSpec.tRFC);
        constrainRank(Command::PREPB, memSpec.tRFC);
        constrainRank(Command::PREAB, memSpec.tRFC);
        constrainRank(Command::REFAB, memSpec.tRFC);
        break;

    default:
        reportUnsupportedCommand(command);
        return;
    }

    nextCommandOnBus[controllerID] =
        std::max(nextCommandOnBus[controllerID], currentTime + memSpec.getCommandLength(command));
}

} // namespace DRAMSys
