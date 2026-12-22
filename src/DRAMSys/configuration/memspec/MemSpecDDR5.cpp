#include "MemSpecDDR5.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <optional>
#include <utility>

using namespace sc_core;
using namespace tlm;

namespace DRAMSys
{

using DRAMUtils::MemSpec::RefModeTypeDDR5;

namespace
{

MemSpecDDR5::DimmType parseDimmType(const std::string& value)
{
    if (value == "UDIMM")
        return MemSpecDDR5::DimmType::UDIMM;
    if (value == "RDIMM")
        return MemSpecDDR5::DimmType::RDIMM;
    if (value == "LRDIMM")
        return MemSpecDDR5::DimmType::LRDIMM;
    SC_REPORT_FATAL("MemSpecDDR5", ("Unknown dimmType: " + value).c_str());
    return MemSpecDDR5::DimmType::UDIMM;
}

MemSpecDDR5::RcdCaMode parseRcdCaMode(const std::string& value)
{
    if (value == "DDR")
        return MemSpecDDR5::RcdCaMode::DDR;
    if (value == "SDR1")
        return MemSpecDDR5::RcdCaMode::SDR1;
    if (value == "SDR2")
        return MemSpecDDR5::RcdCaMode::SDR2;
    SC_REPORT_FATAL("MemSpecDDR5", ("Unknown RCD_CAMode: " + value).c_str());
    return MemSpecDDR5::RcdCaMode::DDR;
}

std::vector<sc_time> parseRcdLatencies(const std::vector<uint64_t>& adders,
                                       uint64_t dimmsPerChannel,
                                       sc_time tCK)
{
    std::vector<sc_time> result;
    if (dimmsPerChannel == 0)
        return result;
    result.reserve(static_cast<std::size_t>(dimmsPerChannel));
    for (std::size_t i = 0; i < dimmsPerChannel; ++i)
    {
        const uint64_t adder = (i < adders.size()) ? adders[i] : 0;
        result.push_back(tCK * static_cast<double>(adder));
    }
    return result;
}

std::vector<sc_time> parsePhyDelays(
    const std::optional<std::vector<uint64_t>>& perDimmDelays,
    uint64_t channelDelay,
    uint64_t dimmsPerChannel,
    sc_time tCK,
    const char* fieldName)
{
    std::vector<sc_time> result;
    result.reserve(static_cast<std::size_t>(dimmsPerChannel));
    if (perDimmDelays.has_value())
    {
        if (perDimmDelays->size() != dimmsPerChannel)
            SC_REPORT_FATAL(
                "MemSpecDDR5",
                (std::string(fieldName) + " must have one entry per DIMM.").c_str());
        for (const uint64_t delay : *perDimmDelays)
            result.push_back(tCK * static_cast<double>(delay));
    }
    else
    {
        const sc_time delay = tCK * static_cast<double>(channelDelay);
        result.assign(static_cast<std::size_t>(dimmsPerChannel), delay);
    }
    return result;
}

uint64_t effectiveModuleDieLimit(uint64_t configured,
                                 uint64_t ranksPerDIMM,
                                 uint64_t bitWidth,
                                 bool perDimm)
{
    if (configured != 0)
        return configured;
    if (ranksPerDIMM <= 1)
        return 0;
    if (bitWidth == 16)
        return perDimm ? 4 : 2;
    if (bitWidth == 8)
        return perDimm ? 10 : 5;
    if (bitWidth == 4)
        return perDimm ? 20 : 10;
    return 0;
}

} // namespace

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
    tRPST(tCK * memSpec.memtimingspec.RPST),
    tRDDQS(tCK * memSpec.memtimingspec.RDDQS),
    tWL(tCK * memSpec.memtimingspec.WL),
    tWPRE(tCK * memSpec.memtimingspec.WPRE),
    tWPST(tCK * memSpec.memtimingspec.WPST),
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
    tECSc(tCK * static_cast<double>(memSpec.memtimingspec.ECSc)),
    tECSint(tCK * static_cast<double>(memSpec.memtimingspec.ECSint)),
    tPHYCA(parsePhyDelays(memSpec.memtimingspec.PHY_CA_Latency_PerDIMM,
                          memSpec.memtimingspec.PHY_CA_Latency,
                          memSpec.memarchitecturespec.nbrOfDIMMsPerChannel,
                          tCK,
                          "PHY_CA_Latency_PerDIMM")),
    tPHYRead(parsePhyDelays(memSpec.memtimingspec.PHY_Read_Latency_PerDIMM,
                            memSpec.memtimingspec.PHY_Read_Latency,
                            memSpec.memarchitecturespec.nbrOfDIMMsPerChannel,
                            tCK,
                            "PHY_Read_Latency_PerDIMM")),
    tPHYWrite(parsePhyDelays(memSpec.memtimingspec.PHY_Write_Latency_PerDIMM,
                             memSpec.memtimingspec.PHY_Write_Latency,
                             memSpec.memarchitecturespec.nbrOfDIMMsPerChannel,
                             tCK,
                             "PHY_Write_Latency_PerDIMM")),
    phyDriveImpedance(memSpec.memtimingspec.PHY_DriveImpedance),
    phyCrosstalk(memSpec.memtimingspec.PHY_Crosstalk),
    phyJitter(memSpec.memtimingspec.PHY_Jitter),
    phyMinEyeHeight(memSpec.memtimingspec.PHY_MinEyeHeight),
    phyMinEyeWidth(memSpec.memtimingspec.PHY_MinEyeWidth),
    phyAnalogTraining(memSpec.memtimingspec.PHY_AnalogTraining != 0),
    dimmsPerChannel(memSpec.memarchitecturespec.nbrOfDIMMsPerChannel),
    ranksPerDIMM(memSpec.memarchitecturespec.nbrOfDIMMRanks),
    dimmType(parseDimmType(memSpec.memarchitecturespec.dimmType)),
    rcdCaMode(parseRcdCaMode(memSpec.memarchitecturespec.RCD_CAMode)),
    tRCDLatency(parseRcdLatencies(memSpec.memtimingspec.RCD_LatencyAdder,
                                  memSpec.memarchitecturespec.nbrOfDIMMsPerChannel,
                                  tCK)),
    tDBReadLatency(tCK * static_cast<double>(memSpec.memtimingspec.DB_ReadLatency)),
    tDBWriteLatency(tCK * static_cast<double>(memSpec.memtimingspec.DB_WriteLatency)),
    maxWriteDiesPerChannel(effectiveModuleDieLimit(
        memSpec.memarchitecturespec.maxWriteDiesPerChannel,
        memSpec.memarchitecturespec.nbrOfDIMMRanks,
        memSpec.memarchitecturespec.width,
        false)),
    maxRefreshDiesPerChannel(effectiveModuleDieLimit(
        memSpec.memarchitecturespec.maxRefreshDiesPerChannel,
        memSpec.memarchitecturespec.nbrOfDIMMRanks,
        memSpec.memarchitecturespec.width,
        false)),
    maxWriteDiesPerDIMM(effectiveModuleDieLimit(
        memSpec.memarchitecturespec.maxWriteDiesPerDIMM,
        memSpec.memarchitecturespec.nbrOfDIMMRanks,
        memSpec.memarchitecturespec.width,
        true)),
    maxRefreshDiesPerDIMM(effectiveModuleDieLimit(
        memSpec.memarchitecturespec.maxRefreshDiesPerDIMM,
        memSpec.memarchitecturespec.nbrOfDIMMRanks,
        memSpec.memarchitecturespec.width,
        true)),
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
    if (memSpec.memtimingspec.ECSc == 0 || memSpec.memtimingspec.ECSint == 0)
        SC_REPORT_FATAL("MemSpecDDR5", "ECSc and ECSint must be nonzero.");
    if (ranksPerDIMM == 0 || dimmsPerChannel == 0)
        SC_REPORT_FATAL("MemSpecDDR5",
                        "nbrOfDIMMRanks and nbrOfDIMMsPerChannel must be nonzero.");
    if (memSpec.memarchitecturespec.nbrOfRanks != ranksPerDIMM * dimmsPerChannel)
        SC_REPORT_FATAL(
            "MemSpecDDR5",
            "nbrOfRanks must equal nbrOfDIMMRanks * nbrOfDIMMsPerChannel.");
    if (memSpec.memtimingspec.RCD_LatencyAdder.size() != dimmsPerChannel)
        SC_REPORT_FATAL("MemSpecDDR5", "RCD_LatencyAdder must have one entry per DIMM.");
    for (const uint64_t adder : memSpec.memtimingspec.RCD_LatencyAdder)
    {
        if (adder > 4)
            SC_REPORT_FATAL("MemSpecDDR5",
                            "RCD_LatencyAdder must be between 0 and 4 nCK.");
    }
    if (dimmType == DimmType::UDIMM && rcdCaMode != RcdCaMode::DDR)
        SC_REPORT_FATAL("MemSpecDDR5", "UDIMM requires RCD_CAMode DDR.");
    if (dimmType == DimmType::UDIMM)
    {
        for (const sc_time latency : tRCDLatency)
        {
            if (latency != SC_ZERO_TIME)
                SC_REPORT_FATAL("MemSpecDDR5", "RCD_LatencyAdder must be zero for UDIMM.");
        }
    }
    auto requireNonNegative = [](double value, const char* name)
    {
        if (!std::isfinite(value) || value < 0.0)
            SC_REPORT_FATAL("MemSpecDDR5",
                            (std::string(name) + " must be nonnegative.").c_str());
    };
    requireNonNegative(phyDriveImpedance, "PHY_DriveImpedance");
    requireNonNegative(phyJitter, "PHY_Jitter");
    requireNonNegative(phyMinEyeHeight, "PHY_MinEyeHeight");
    requireNonNegative(phyMinEyeWidth, "PHY_MinEyeWidth");
    if (!std::isfinite(phyCrosstalk) || phyCrosstalk < 0.0 || phyCrosstalk >= 1.0)
        SC_REPORT_FATAL("MemSpecDDR5", "PHY_Crosstalk must be between 0 and 1.");
    if (memSpec.memtimingspec.PHY_AnalogTraining > 1)
        SC_REPORT_FATAL("MemSpecDDR5", "PHY_AnalogTraining must be 0 or 1.");

    if (phyDriveImpedance > 0.0)
    {
        const double vddq = memSpec.mempowerspec.vddq;
        const uint64_t dataRate = memSpec.memarchitecturespec.dataRate;
        if (!std::isfinite(vddq) || vddq <= 0.0)
            SC_REPORT_FATAL(
                "MemSpecDDR5",
                "PHY signal integrity check requires positive VDDQ.");
        if (dataRate == 0)
            SC_REPORT_FATAL(
                "MemSpecDDR5",
                "PHY signal integrity check requires positive dataRate.");
        const auto& impedance = memSpec.memimpedancespec;
        const auto requireTermination = [&](bool terminated, double resistance,
                                            const char* name)
        {
            if (terminated && (!std::isfinite(resistance) || resistance <= 0.0))
                SC_REPORT_FATAL("MemSpecDDR5",
                                (std::string(name) +
                                 " must be positive for terminated signals.")
                                    .c_str());
        };
        requireTermination(impedance.ca_termination, impedance.ca_R_eq, "ca_R_eq");
        requireTermination(impedance.rdq_termination, impedance.rdq_R_eq, "rdq_R_eq");
        requireTermination(impedance.rdqs_termination, impedance.rdqs_R_eq, "rdqs_R_eq");
        requireTermination(impedance.wdq_termination, impedance.wdq_R_eq, "wdq_R_eq");
        requireTermination(impedance.wdqs_termination, impedance.wdqs_R_eq, "wdqs_R_eq");

        const double bitTime = tCK.to_seconds() / static_cast<double>(dataRate);
        const double jitterSeconds = tCK.to_seconds() * phyJitter;
        const double minEyeWidthSeconds = tCK.to_seconds() * phyMinEyeWidth;
        const auto factorFor = [&](bool terminated, double resistance)
        { return terminated ? resistance / (phyDriveImpedance + resistance) : 1.0; };
        auto evaluate = [&](PhyLinkType link,
                            bool firstTerminated,
                            double firstResistance,
                            double firstEnergy,
                            std::optional<std::pair<bool, double>> secondTermination,
                            double secondEnergy)
        {
            double factor = factorFor(firstTerminated, firstResistance);
            double energy = firstEnergy;
            if (secondTermination.has_value())
            {
                factor = std::min(factor,
                                  factorFor(secondTermination->first,
                                            secondTermination->second));
                energy += secondEnergy;
            }
            PhySignalIntegrityMetrics metrics;
            metrics.eyeHeightVolts = vddq * factor * (1.0 - phyCrosstalk);
            metrics.eyeHeightMarginVolts = metrics.eyeHeightVolts - phyMinEyeHeight;
            metrics.eyeWidthSeconds = bitTime - jitterSeconds;
            metrics.eyeWidthMarginSeconds = metrics.eyeWidthSeconds - minEyeWidthSeconds;
            metrics.dynamicCurrentAmps = energy / (vddq * bitTime);
            metrics.valid =
                metrics.eyeHeightMarginVolts >= 0.0 && metrics.eyeWidthMarginSeconds >= 0.0;
            signalIntegrityMetrics[static_cast<std::size_t>(link)] = metrics;
            if (!metrics.valid)
            {
                const char* name = link == PhyLinkType::CA
                                       ? "CA"
                                       : (link == PhyLinkType::Read ? "read" : "write");
                SC_REPORT_FATAL("MemSpecDDR5",
                                (std::string("PHY signal integrity check failed for ") +
                                 name + " link.")
                                    .c_str());
            }
        };
        evaluate(PhyLinkType::CA,
                 impedance.ca_termination,
                 impedance.ca_R_eq,
                 impedance.ca_dyn_E,
                 std::nullopt,
                 0.0);
        evaluate(PhyLinkType::Read,
                 impedance.rdq_termination,
                 impedance.rdq_R_eq,
                 impedance.rdq_dyn_E,
                 std::pair<bool, double>{impedance.rdqs_termination,
                                         impedance.rdqs_R_eq},
                 impedance.rdqs_dyn_E);
        evaluate(PhyLinkType::Write,
                 impedance.wdq_termination,
                 impedance.wdq_R_eq,
                 impedance.wdq_dyn_E,
                 std::pair<bool, double>{impedance.wdqs_termination,
                                         impedance.wdqs_R_eq},
                 impedance.wdqs_dyn_E);
    }
    if (dimmType != DimmType::LRDIMM &&
        (memSpec.memtimingspec.DB_ReadLatency != 0 ||
         memSpec.memtimingspec.DB_WriteLatency != 0))
        SC_REPORT_FATAL("MemSpecDDR5", "Data buffer latency requires an LRDIMM.");

    auto validateLimit = [&](uint64_t limit, const char* name)
    {
        if (limit != 0 && limit < devicesPerRank)
        {
            SC_REPORT_FATAL("MemSpecDDR5",
                            (std::string(name) + " must be at least devices per rank.").c_str());
        }
    };
    validateLimit(maxWriteDiesPerChannel, "maxWriteDiesPerChannel");
    validateLimit(maxRefreshDiesPerChannel, "maxRefreshDiesPerChannel");
    validateLimit(maxWriteDiesPerDIMM, "maxWriteDiesPerDIMM");
    validateLimit(maxRefreshDiesPerDIMM, "maxRefreshDiesPerDIMM");
    if (maxWriteDiesPerDIMM != 0 && maxWriteDiesPerChannel != 0 &&
        maxWriteDiesPerDIMM < maxWriteDiesPerChannel)
        SC_REPORT_FATAL("MemSpecDDR5",
                        "maxWriteDiesPerDIMM must be at least maxWriteDiesPerChannel.");
    if (maxRefreshDiesPerDIMM != 0 && maxRefreshDiesPerChannel != 0 &&
        maxRefreshDiesPerDIMM < maxRefreshDiesPerChannel)
        SC_REPORT_FATAL("MemSpecDDR5",
                        "maxRefreshDiesPerDIMM must be at least maxRefreshDiesPerChannel.");

    // SDR host modes use an SDR DCA bus and 2N QCA timing. SDR1 extends the
    // QCA command window by one setup cycle before the command; SDR2 extends
    // it by one hold cycle after the command.
    const double caCommandFactor = (rcdCaMode == RcdCaMode::DDR) ? 1.0 : 2.0;
    const double qcaSetupCycles =
        (rcdCaMode == RcdCaMode::SDR1) ? 1.0 : 0.0;
    const double qcaHoldCycles =
        (rcdCaMode == RcdCaMode::SDR2) ? 1.0 : 0.0;
    std::fill(commandLengthInCycles.begin(),
              commandLengthInCycles.end(),
              2.0 * caCommandFactor + qcaSetupCycles + qcaHoldCycles);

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
        return (command.getOpcode() == Command::MPC_ECS) ? getEcsOperationTime() : tMPC_Delay;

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
    if (command == Command::RD || command == Command::RDA || command == Command::MRR)
        return {tRL + tDBReadLatency, tRL + burstDuration + tDBReadLatency};

    if (command == Command::WR || command == Command::WRA || command == Command::MWR ||
        command == Command::MWRA)
        return {tWL + tDBWriteLatency, tWL + burstDuration + tDBWriteLatency};

    SC_REPORT_FATAL("MemSpec", "Method was called with invalid argument");
    throw;
}

TimeInterval MemSpecDDR5::getHostDataStrobeInterval(Command command,
                                                   std::size_t dimmRelative) const
{
    const sc_time commandToDram = tPHYCA[dimmRelative] + tRCDLatency[dimmRelative];
    if (command == Command::RD || command == Command::RDA || command == Command::MRR)
    {
        const sc_time dataStart = commandToDram + tRL + tRDDQS + tDBReadLatency +
                                  tPHYRead[dimmRelative];
        const sc_time windowStart =
            (dataStart > tRPRE) ? dataStart - tRPRE : SC_ZERO_TIME;
        return {windowStart, dataStart + burstDuration + tRPST};
    }
    if (command == Command::WR || command == Command::WRA || command == Command::MWR ||
        command == Command::MWRA)
    {
        const sc_time dataArrival = commandToDram + tWL + tDBWriteLatency;
        if (tPHYWrite[dimmRelative] > dataArrival)
        {
            SC_REPORT_FATAL(
                "MemSpecDDR5",
                "PHY_Write_Latency requires write data to launch before the write command.");
            return {};
        }
        const sc_time dataLaunch = dataArrival - tPHYWrite[dimmRelative];
        const sc_time windowStart =
            (dataLaunch > tWPRE) ? dataLaunch - tWPRE : SC_ZERO_TIME;
        return {windowStart, dataLaunch + burstDuration + tWPST};
    }
    SC_REPORT_FATAL("MemSpecDDR5", "Method was called with invalid argument");
    return {};
}

double MemSpecDDR5::getHostCommandLengthInCycles(Command command) const
{
    // Host DCA and nominal QCA 2N timing both double in SDR modes; the setup
    // and hold cycles extend only the QCA command window.
    return getCommandLengthInCycles(command) - getQcaCommandSetupInCycles() -
           getQcaCommandHoldInCycles();
}

sc_time MemSpecDDR5::getHostCommandLength(Command command) const
{
    return tCK * getHostCommandLengthInCycles(command);
}

double MemSpecDDR5::getQcaCommandLengthInCycles(Command command) const
{
    return getCommandLengthInCycles(command);
}

sc_time MemSpecDDR5::getQcaCommandLength(Command command) const
{
    return tCK * getQcaCommandLengthInCycles(command);
}

double MemSpecDDR5::getQcaCommandSetupInCycles() const
{
    return (rcdCaMode == RcdCaMode::SDR1) ? 1.0 : 0.0;
}

sc_time MemSpecDDR5::getQcaCommandSetupTime() const
{
    return tCK * getQcaCommandSetupInCycles();
}

double MemSpecDDR5::getQcaCommandHoldInCycles() const
{
    return (rcdCaMode == RcdCaMode::SDR2) ? 1.0 : 0.0;
}

sc_time MemSpecDDR5::getQcaCommandHoldTime() const
{
    return tCK * getQcaCommandHoldInCycles();
}

TimeInterval MemSpecDDR5::getQcaCommandInterval(Command command,
                                                std::size_t dimmRelative) const
{
    const sc_time commandTime = tPHYCA[dimmRelative] + tRCDLatency[dimmRelative];
    const sc_time setup = getQcaCommandSetupTime();
    // Clamp the setup lead at zero delay without shrinking the QCA window.
    const sc_time start =
        (commandTime > setup) ? commandTime - setup : SC_ZERO_TIME;
    return {start, start + getQcaCommandLength(command)};
}

sc_time MemSpecDDR5::getDataBufferDelay(Command command) const
{
    if (dimmType != DimmType::LRDIMM)
        return SC_ZERO_TIME;
    if (command == Command::RD || command == Command::RDA || command == Command::MRR)
        return tDBReadLatency;
    if (command == Command::WR || command == Command::MWR || command == Command::WRA ||
        command == Command::MWRA)
        return tDBWriteLatency;
    return SC_ZERO_TIME;
}

sc_time MemSpecDDR5::getEcsOperationTime() const
{
    const sc_time internalSequence = tMPC_Delay + tRCD + tWL + tWR + tRP;
    return std::max(tECSc, internalSequence);
}

bool MemSpecDDR5::requiresMaskedWrite(const tlm::tlm_generic_payload& payload) const
{
    return !allBytesEnabled(payload);
}

MemSpecDDR5::PhySignalIntegrityMetrics
MemSpecDDR5::evaluateSignalIntegrity(PhyLinkType link) const
{
    return signalIntegrityMetrics[static_cast<std::size_t>(link)];
}

const std::vector<Command>& MemSpecDDR5::getAnalogTrainingCommands() const
{
    static const std::vector<Command> commands = {
        Command(Command::MPC, Command::MPC_CSTMX),
        Command(Command::MPC, Command::MPC_CSTMN),
        Command(Command::MPC, Command::MPC_CATM),
        Command(Command::MPC, Command::MPC_DQSOSCSP),
        Command(Command::MPC, Command::MPC_DQSOSCST),
        Command(Command::VREFCA),
        Command(Command::VREFCS),
        Command(Command::MRW, 0x70),
        Command(Command::MPC, Command::MPC_ZQCST),
        Command(Command::MPC, Command::MPC_ZQCLH),
    };
    return commands;
}

} // namespace DRAMSys
