// Minimal DDR5 memory spec: all-bank and same-bank refresh, refresh management, and power-down.

#ifndef MEMSPECDDR5_H
#define MEMSPECDDR5_H

#include "DRAMSys/configuration/memspec/MemSpec.h"

#include <DRAMUtils/memspec/standards/MemSpecDDR5.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <systemc>
#include <vector>

namespace DRAMSys
{

class MemSpecDDR5 final : public MemSpec
{
public:
    explicit MemSpecDDR5(const DRAMUtils::MemSpec::MemSpecDDR5& memSpec);

    enum class DimmType : uint8_t
    {
        UDIMM,
        RDIMM,
        LRDIMM
    };
    enum class RcdCaMode : uint8_t
    {
        DDR,
        SDR1,
        SDR2
    };
    enum class PhyLinkType : uint8_t
    {
        CA,
        Read,
        Write
    };

    struct PhySignalIntegrityMetrics
    {
        double eyeHeightVolts = 0.0;
        double eyeHeightMarginVolts = 0.0;
        double eyeWidthSeconds = 0.0;
        double eyeWidthMarginSeconds = 0.0;
        double dynamicCurrentAmps = 0.0;
        bool valid = false;
    };

    const sc_core::sc_time tRAS;
    const sc_core::sc_time tRC;
    const sc_core::sc_time tRCD;
    const sc_core::sc_time tRP;
    const sc_core::sc_time tRTP;
    const sc_core::sc_time tRL;
    const sc_core::sc_time tRPRE;
    const sc_core::sc_time tRPST;
    const sc_core::sc_time tRDDQS;
    const sc_core::sc_time tWL;
    const sc_core::sc_time tWPRE;
    const sc_core::sc_time tWPST;
    const sc_core::sc_time tWR;
    const sc_core::sc_time tPPD;
    const sc_core::sc_time tRFC;
    const sc_core::sc_time tRFCsb;
    const sc_core::sc_time tCSL;
    const sc_core::sc_time tXS;
    const sc_core::sc_time tXS_DLL;
    const sc_core::sc_time tREFI;
    const sc_core::sc_time tREFISB;
    const sc_core::sc_time tREFSBRD;
    const sc_core::sc_time tCCD_S;
    const sc_core::sc_time tCCD_L;
    const sc_core::sc_time tCCD_M;
    const sc_core::sc_time tCCD_S_WR;
    const sc_core::sc_time tCCD_L_WR;
    const sc_core::sc_time tCCD_L_WR2;
    const sc_core::sc_time tCCD_M_WR;
    const sc_core::sc_time tRRD_S;
    const sc_core::sc_time tRRD_L;
    const sc_core::sc_time tFAW;
    const sc_core::sc_time tWTR_S;
    const sc_core::sc_time tWTR_L;
    const sc_core::sc_time tWTR_M;
    const sc_core::sc_time tRTRS;
    const sc_core::sc_time tCPDED;
    const sc_core::sc_time tPD;
    const sc_core::sc_time tXP;
    const sc_core::sc_time tACTPDEN;
    const sc_core::sc_time tPRPDEN;
    const sc_core::sc_time tREFPDEN;
    const sc_core::sc_time tMRR;
    const sc_core::sc_time tMRR_p;
    const sc_core::sc_time tMRW;
    const sc_core::sc_time tMRD;
    const sc_core::sc_time tDFE;
    const sc_core::sc_time tMPC_Delay;
    const sc_core::sc_time tMPC_CS;
    const sc_core::sc_time tVrefCA_Delay;
    const sc_core::sc_time tVrefCS_Delay;
    const sc_core::sc_time tZQCAL;
    const sc_core::sc_time tZQLAT;
    const sc_core::sc_time tECSc;
    const sc_core::sc_time tECSint;
    const std::vector<sc_core::sc_time> tPHYCA;
    const std::vector<sc_core::sc_time> tPHYRead;
    const std::vector<sc_core::sc_time> tPHYWrite;
    const double phyDriveImpedance;
    const double phyCrosstalk;
    const double phyJitter;
    const double phyMinEyeHeight;
    const double phyMinEyeWidth;
    const bool phyAnalogTraining;

    const uint64_t dimmsPerChannel;
    const uint64_t ranksPerDIMM;
    const DimmType dimmType;
    const RcdCaMode rcdCaMode;
    const std::vector<sc_core::sc_time> tRCDLatency;
    const sc_core::sc_time tDBReadLatency;
    const sc_core::sc_time tDBWriteLatency;
    const uint64_t maxWriteDiesPerChannel;
    const uint64_t maxRefreshDiesPerChannel;
    const uint64_t maxWriteDiesPerDIMM;
    const uint64_t maxRefreshDiesPerDIMM;

    void print() const override;

    [[nodiscard]] sc_core::sc_time getRefreshIntervalAB() const override;
    [[nodiscard]] sc_core::sc_time getRefreshIntervalSB() const override;
    [[nodiscard]] unsigned getRAAIMT() const override;
    [[nodiscard]] unsigned getRAAMMT() const override;
    [[nodiscard]] unsigned getRAADEC() const override;

    [[nodiscard]] sc_core::sc_time
    getExecutionTime(Command command, const tlm::tlm_generic_payload& payload) const override;
    [[nodiscard]] TimeInterval
    getIntervalOnDataStrobe(Command command,
                            const tlm::tlm_generic_payload& payload) const override;

    [[nodiscard]] bool requiresMaskedWrite(const tlm::tlm_generic_payload& payload) const override;
    [[nodiscard]] sc_core::sc_time getDataBufferDelay(Command command) const;
    [[nodiscard]] sc_core::sc_time getPhyCommandDelay(std::size_t dimmRelative) const
    {
        return tPHYCA[dimmRelative];
    }
    [[nodiscard]] sc_core::sc_time getPhyReadDelay(std::size_t dimmRelative) const
    {
        return tPHYRead[dimmRelative];
    }
    [[nodiscard]] sc_core::sc_time getPhyWriteDelay(std::size_t dimmRelative) const
    {
        return tPHYWrite[dimmRelative];
    }
    [[nodiscard]] sc_core::sc_time getHostCommandLength(Command command) const override;
    [[nodiscard]] double getHostCommandLengthInCycles(Command command) const override;
    [[nodiscard]] sc_core::sc_time getQcaCommandLength(Command command) const;
    [[nodiscard]] double getQcaCommandLengthInCycles(Command command) const;
    [[nodiscard]] sc_core::sc_time getQcaCommandSetupTime() const;
    [[nodiscard]] double getQcaCommandSetupInCycles() const;
    [[nodiscard]] sc_core::sc_time getQcaCommandHoldTime() const;
    [[nodiscard]] double getQcaCommandHoldInCycles() const;
    [[nodiscard]] TimeInterval getQcaCommandInterval(Command command,
                                                    std::size_t dimmRelative) const;
    [[nodiscard]] TimeInterval
    getHostDataStrobeInterval(Command command, std::size_t dimmRelative) const;
    [[nodiscard]] sc_core::sc_time getEcsOperationTime() const;
    [[nodiscard]] bool signalIntegrityEnabled() const
    {
        return phyDriveImpedance > 0.0;
    }
    [[nodiscard]] bool usesAnalogTraining() const { return phyAnalogTraining; }
    [[nodiscard]] PhySignalIntegrityMetrics evaluateSignalIntegrity(PhyLinkType link) const;
    [[nodiscard]] const std::vector<Command>& getAnalogTrainingCommands() const;

private:
    std::array<PhySignalIntegrityMetrics, 3> signalIntegrityMetrics{};
    unsigned raaimt;
    unsigned raammt;
    unsigned raadec;
};

} // namespace DRAMSys

#endif // MEMSPECDDR5_H
