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

    const std::size_t bankOffset = controllerID * memSpec.banksPerChannel;
    const std::size_t bankRelative =
        static_cast<std::size_t>(ControllerExtension::getBank(payload));
    const auto bank = static_cast<Bank>(bankOffset + bankRelative);
    const auto bankGroup =
        static_cast<BankGroup>(controllerID * memSpec.bankGroupsPerChannel +
                               static_cast<std::size_t>(ControllerExtension::getBankGroup(payload)));
    const auto rank = static_cast<Rank>(controllerID * memSpec.ranksPerChannel +
                                        static_cast<std::size_t>(ControllerExtension::getRank(payload)));

    const std::size_t rankBase =
        static_cast<std::size_t>(ControllerExtension::getRank(payload)) * memSpec.banksPerRank;

    sc_time earliestTimeToStart = sc_time_stamp();
    if (command.isGroupCommand())
    {
        // Group commands target the same bank index in every bank group of their rank.
        for (std::size_t bankID = bankRelative % memSpec.banksPerGroup;
             bankID < memSpec.banksPerRank;
             bankID += memSpec.banksPerGroup)
            earliestTimeToStart = std::max(
                earliestTimeToStart,
                nextCommandByBank[command][static_cast<Bank>(bankOffset + rankBase + bankID)]);
    }
    else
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
    const std::size_t rankBase = rankRelative * memSpec.banksPerRank;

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
        for (const Command next : kWriteCommands)
        {
            constrainBankGroup(next, tRDWR);
            constrainRank(next, tRDWR);
            constrainOtherRanks(next, tRDWR_R);
        }
        break;

    case Command::WR:
    case Command::MWR:
    {
        constrainBank(Command::PREPB, tWRPRE);
        constrainBank(Command::WR, memSpec.tCCD_L_WR2);
        constrainBank(Command::WRA, memSpec.tCCD_L_WR2);
        constrainBank(Command::MWR, memSpec.tCCD_L_WR);
        constrainBank(Command::MWRA, memSpec.tCCD_L_WR);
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
        constrainBank(Command::WR, memSpec.tCCD_L_WR2);
        constrainBank(Command::WRA, memSpec.tCCD_L_WR2);
        constrainBank(Command::MWR, memSpec.tCCD_L_WR);
        constrainBank(Command::MWRA, memSpec.tCCD_L_WR);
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
        for (const Command next : kWriteCommands)
        {
            constrainRank(next, memSpec.tCCD_S_WR);
            constrainOtherRanks(next, tBURST + memSpec.tRTRS);
        }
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
        for (const Command next : kReadWriteCommands)
            constrainRank(next, memSpec.tXS_DLL);
        break;

    default:
        reportUnsupportedCommand(command);
        return;
    }

    nextCommandOnBus[controllerID] =
        std::max(nextCommandOnBus[controllerID], currentTime + memSpec.getCommandLength(command));
}

} // namespace DRAMSys
