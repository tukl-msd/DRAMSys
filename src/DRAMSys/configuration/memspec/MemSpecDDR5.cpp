#include "MemSpecDDR5.h"

#include <algorithm>
#include <iostream>

using namespace sc_core;
using namespace tlm;

namespace DRAMSys
{

using DRAMUtils::MemSpec::RefModeTypeDDR5;

MemSpecDDR5::MemSpecDDR5(const DRAMUtils::MemSpec::MemSpecDDR5& memSpec) :
    MemSpec(memSpec,
            memSpec.memarchitecturespec.nbrOfChannels,
            memSpec.memarchitecturespec.nbrOfRanks,
            memSpec.memarchitecturespec.nbrOfBanks,
            memSpec.memarchitecturespec.nbrOfBankGroups,
            memSpec.memarchitecturespec.nbrOfBanks /
                memSpec.memarchitecturespec.nbrOfBankGroups,
            memSpec.memarchitecturespec.nbrOfBanks *
                memSpec.memarchitecturespec.nbrOfRanks,
            memSpec.memarchitecturespec.nbrOfBankGroups *
                memSpec.memarchitecturespec.nbrOfRanks,
            memSpec.memarchitecturespec.nbrOfDevices),
    tRAS(tCK * memSpec.memtimingspec.RAS),
    tRC(tCK * (memSpec.memtimingspec.RAS + memSpec.memtimingspec.RP)),
    tRCD(tCK * memSpec.memtimingspec.RCD),
    tRP(tCK * memSpec.memtimingspec.RP),
    tRTP(tCK * memSpec.memtimingspec.RTP),
    tRL(tCK * memSpec.memtimingspec.RL),
    tRPRE(tCK * memSpec.memtimingspec.RPRE),
    tWL(tCK * memSpec.memtimingspec.WL),
    tWPRE(tCK * memSpec.memtimingspec.WPRE),
    tWR(tCK * memSpec.memtimingspec.WR),
    tPPD(tCK * memSpec.memtimingspec.PPD),
    tRFC((memSpec.memarchitecturespec.RefMode == RefModeTypeDDR5::REF_MODE_2) ?
        (tCK * memSpec.memtimingspec.RFC2_slr)
             : (tCK * memSpec.memtimingspec.RFC1_slr)),
    tRFCsb(tCK * memSpec.memtimingspec.RFCsb_slr),
    tCSL(tCK * memSpec.memtimingspec.CSL),
    tXS(tCK * memSpec.memtimingspec.RFC1_slr),
    tXS_DLL(tCK * memSpec.memtimingspec.DLLK),
    tREFI((memSpec.memarchitecturespec.RefMode == RefModeTypeDDR5::REF_MODE_2) ?
        (tCK * memSpec.memtimingspec.REFI2)
              : (tCK * memSpec.memtimingspec.REFI1)),
    tREFISB(tCK * memSpec.memtimingspec.REFISB),
    tREFSBRD(tCK * memSpec.memtimingspec.REFSBRD_slr),
    tCCD_S(tCK * memSpec.memtimingspec.CCD_S_slr),
    tCCD_L(tCK * memSpec.memtimingspec.CCD_L_slr),
    tCCD_M(tCK * memSpec.memtimingspec.CCD_M_slr),
    tCCD_S_WR(tCK * memSpec.memtimingspec.CCD_S_WR_slr),
    tCCD_L_WR(tCK * memSpec.memtimingspec.CCD_L_WR_slr),
    tCCD_L_WR2(tCK * memSpec.memtimingspec.CCD_L_WR2_slr),
    tCCD_M_WR(tCK * memSpec.memtimingspec.CCD_M_WR_slr),
    tRRD_S(tCK * memSpec.memtimingspec.RRD_S_slr),
    tRRD_L(tCK * memSpec.memtimingspec.RRD_L_slr),
    tFAW(tCK * memSpec.memtimingspec.FAW_slr),
    tWTR_S(tCK * memSpec.memtimingspec.WTR_S),
    tWTR_L(tCK * memSpec.memtimingspec.WTR_L),
    tWTR_M(tCK * memSpec.memtimingspec.WTR_M),
    tRTRS(tCK * memSpec.memtimingspec.RTRS),
    tCPDED(tCK * memSpec.memtimingspec.CPDED),
    tPD(tCK * memSpec.memtimingspec.PD),
    tXP(tCK * memSpec.memtimingspec.XP),
    tACTPDEN(tCK * memSpec.memtimingspec.ACTPDEN),
    tPRPDEN(tCK * memSpec.memtimingspec.PRPDEN),
    tREFPDEN(tCK * memSpec.memtimingspec.REFPDEN),
    tMRR(tCK * memSpec.memtimingspec.MRR),
    tMRR_p(tCK * memSpec.memtimingspec.MRR_p),
    tMRW(tCK * memSpec.memtimingspec.MRW),
    tMRD(tCK * memSpec.memtimingspec.MRD),
    tDFE(tCK * memSpec.memtimingspec.DFE),
    tMPC_Delay(tCK * memSpec.memtimingspec.MPC_Delay),
    tMPC_CS(tCK * memSpec.memtimingspec.MPC_CS),
    tVrefCA_Delay(tCK * memSpec.memtimingspec.VrefCA_Delay),
    tVrefCS_Delay(tCK * memSpec.memtimingspec.VrefCS_Delay),
    tZQCAL(tCK * memSpec.memtimingspec.ZQCAL),
    tZQLAT(tCK * memSpec.memtimingspec.ZQLAT),
    raaimt(static_cast<unsigned>(memSpec.memarchitecturespec.RAAIMT)),
    raammt(static_cast<unsigned>(memSpec.memarchitecturespec.RAAMMT)),
    raadec(static_cast<unsigned>(memSpec.memarchitecturespec.RAADEC))
{
    if (RefModeTypeDDR5::INVALID == memSpec.memarchitecturespec.RefMode)
        SC_REPORT_FATAL("MemSpecDDR5",
                        "Invalid refresh mode! "
                        "Set 1 for normal or 2 for fine granularity refresh mode.");
    if (memSpec.memarchitecturespec.nbrOfBankGroups == 0 ||
        memSpec.memarchitecturespec.nbrOfBanks % memSpec.memarchitecturespec.nbrOfBankGroups != 0)
        SC_REPORT_FATAL("MemSpecDDR5",
                        "Number of banks must be a nonzero multiple of the number of bank groups.");
    if (memSpec.memtimingspec.MPC_CS < 4 || memSpec.memtimingspec.MPC_CS > 8)
        SC_REPORT_FATAL("MemSpecDDR5", "MPC_CS must be between 3.5 and 8 nCK.");

    // DDR5 uses a two-cycle command/address bus.
    std::fill(commandLengthInCycles.begin(), commandLengthInCycles.end(), 2.0);

    deviceSizeBits =
        static_cast<uint64_t>(banksPerRank) * rowsPerBank * columnsPerRow * bitWidth;
    deviceSizeBytes = deviceSizeBits / 8;
    memorySizeBytes = deviceSizeBytes * devicesPerRank * ranksPerChannel * numberOfChannels;
}

void MemSpecDDR5::print() const
{
    std::cout << "Memory Configuration:" << std::endl << std::endl;
    std::cout << " Memory type:           " << "DDR5 (minimal model)" << std::endl;
    std::cout << " Memory size in bytes:  " << memorySizeBytes << std::endl;
    std::cout << " Channels:              " << numberOfChannels << std::endl;
    std::cout << " Ranks per channel:     " << ranksPerChannel << std::endl;
    std::cout << " Bank groups per rank:  " << groupsPerRank << std::endl;
    std::cout << " Banks per rank:        " << banksPerRank << std::endl;
    std::cout << " Rows per bank:         " << rowsPerBank << std::endl;
    std::cout << " Columns per row:       " << columnsPerRow << std::endl;
    std::cout << " Device width in bits:  " << bitWidth << std::endl;
    std::cout << " Device size in bits:   " << deviceSizeBits << std::endl;
    std::cout << " Device size in bytes:  " << deviceSizeBytes << std::endl;
    std::cout << " Devices per rank:      " << devicesPerRank << std::endl;
    std::cout << std::endl;
}

sc_time MemSpecDDR5::getRefreshIntervalAB() const
{
    return tREFI;
}

sc_time MemSpecDDR5::getRefreshIntervalSB() const
{
    return tREFISB;
}

unsigned MemSpecDDR5::getRAAIMT() const
{
    return raaimt;
}

unsigned MemSpecDDR5::getRAAMMT() const
{
    return raammt;
}

unsigned MemSpecDDR5::getRAADEC() const
{
    return raadec;
}

sc_time MemSpecDDR5::getExecutionTime(Command command,
                                      [[maybe_unused]] const tlm_generic_payload& payload) const
{
    if (command == Command::PREPB || command == Command::PRESB || command == Command::PREAB)
        return tRP;

    if (command == Command::ACT)
        return tRCD;

    if (command == Command::RD)
        return tRL + burstDuration;

    if (command == Command::RDA)
        return tRTP + tRP;

    if (command == Command::WR || command == Command::MWR)
        return tWL + burstDuration;

    if (command == Command::WRA || command == Command::MWRA)
        return tWL + burstDuration + tWR + tRP;

    if (command == Command::REFAB || command == Command::RFMAB)
        return tRFC;

    if (command == Command::REFSB || command == Command::RFMSB)
        return tRFCsb;

    if (command == Command::MRR)
        return tRL + burstDuration;

    if (command == Command::MRW)
        return tMRD;

    if (command == Command::MPC)
        return tMPC_Delay;

    if (command == Command::VREFCA)
        return tVrefCA_Delay;

    if (command == Command::VREFCS)
        return tVrefCS_Delay;

    SC_REPORT_FATAL("getExecutionTime",
                    "command not known or command doesn't have a fixed execution time");
    throw;
}

TimeInterval
MemSpecDDR5::getIntervalOnDataStrobe(Command command,
                                     [[maybe_unused]] const tlm::tlm_generic_payload& payload) const
{
    if (command == Command::RD || command == Command::RDA)
        return {tRL, tRL + burstDuration};

    if (command == Command::WR || command == Command::WRA || command == Command::MWR ||
        command == Command::MWRA)
        return {tWL, tWL + burstDuration};

    SC_REPORT_FATAL("MemSpec", "Method was called with invalid argument");
    throw;
}

bool MemSpecDDR5::requiresMaskedWrite(const tlm::tlm_generic_payload& payload) const
{
    return !allBytesEnabled(payload);
}

} // namespace DRAMSys
