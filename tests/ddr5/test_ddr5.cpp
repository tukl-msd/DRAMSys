#include "storage/ListInitiator.h"
#include "util/SystemCTest.h"

#include <DRAMSys/DRAMSys.h>
#include <DRAMSys/common/MemoryManager.h>
#include <DRAMSys/common/PhysicalStorage.h>
#include <DRAMSys/common/dramExtensions.h>
#include <DRAMSys/configuration/json/McConfig.h>
#include <DRAMSys/configuration/memspec/MemSpecDDR5.h>
#include <DRAMSys/controller/McConfig.h>
#include <DRAMSys/controller/checker/CheckerDDR5.h>
#include <DRAMSys/statistics/Stat.h>
#include <DRAMSys/statistics/StatsProvider.h>

#include <DRAMUtils/memspec/MemSpec.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using namespace sc_core;

namespace
{

constexpr std::string_view kMemSpecPath = "ddr5/ddr5-16Gbx8-4800.json";
constexpr std::string_view kTwoRankMemSpecPath = "ddr5/ddr5-16Gbx8-4800-2rank.json";

std::optional<DRAMUtils::MemSpec::MemSpecVariant> parseDDR5MemSpec(
    std::string_view path = kMemSpecPath)
{
    return DRAMUtils::parse_memspec_from_file(std::string(path));
}

DRAMSys::Config::McConfig defaultMcConfig()
{
    return {};
}

void setPayloadBank(tlm::tlm_generic_payload& payload, std::size_t bank)
{
    DRAMSys::ControllerExtension::setExtension(payload,
                                               0,
                                               DRAMSys::Rank(0),
                                               DRAMSys::Stack(0),
                                               DRAMSys::BankGroup(0),
                                               DRAMSys::Bank(bank),
                                               DRAMSys::Row(0),
                                               DRAMSys::Column(0),
                                               16,
                                               DRAMSys::Bank(0));
}

void setPayloadRankBank(tlm::tlm_generic_payload& payload,
                        std::size_t rank,
                        std::size_t bank)
{
    constexpr std::size_t banksPerGroup = 4;
    constexpr std::size_t groupsPerRank = 8;
    constexpr std::size_t banksPerRank = 32;
    DRAMSys::ControllerExtension::setExtension(payload,
                                               0,
                                               DRAMSys::Rank(rank),
                                               DRAMSys::Stack(0),
                                               DRAMSys::BankGroup(rank * groupsPerRank +
                                                                  bank / banksPerGroup),
                                               DRAMSys::Bank(rank * banksPerRank + bank),
                                               DRAMSys::Row(0),
                                               DRAMSys::Column(0),
                                               16,
                                               DRAMSys::Bank(0));
}

// SystemC reports to stdout, but GoogleTest captures stderr in death tests.
void redirectStdoutToStderr()
{
    std::cout.flush();
    std::cout.rdbuf(std::cerr.rdbuf());
}

void constructChecker(const DRAMSys::MemSpecDDR5& memSpec,
                      const DRAMSys::Config::McConfig& configJson)
{
    redirectStdoutToStderr();
    const DRAMSys::McConfig mcConfig(configJson, memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
}

void sendUnsupportedInsert(DRAMSys::CheckerDDR5& checker,
                           const tlm::tlm_generic_payload& payload)
{
    redirectStdoutToStderr();
    checker.insert(DRAMSys::Command::REFPB, payload, 0);
}

void sendUnsupportedCheck(const DRAMSys::CheckerDDR5& checker,
                          const tlm::tlm_generic_payload& payload)
{
    redirectStdoutToStderr();
    static_cast<void>(
        checker.timeToSatisfyConstraints(DRAMSys::Command::REFDB, payload, 0));
}

void constructMemSpec(const DRAMUtils::MemSpec::MemSpecDDR5& raw)
{
    redirectStdoutToStderr();
    DRAMSys::MemSpecDDR5 memSpec(raw);
    static_cast<void>(memSpec);
}

void sendAllBanksIdleViolation(const DRAMSys::MemSpecDDR5& memSpec,
                               const DRAMSys::McConfig& mcConfig,
                               const tlm::tlm_generic_payload& payload,
                               DRAMSys::Command command)
{
    redirectStdoutToStderr();
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::ACT, payload, 0);
    checker.insert(command, payload, 0);
}

void sendPartialPrechargeViolation(const DRAMSys::MemSpecDDR5& memSpec,
                                   const DRAMSys::McConfig& mcConfig,
                                   const tlm::tlm_generic_payload& bank0,
                                   const tlm::tlm_generic_payload& bank1)
{
    redirectStdoutToStderr();
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::ACT, bank0, 0);
    checker.insert(DRAMSys::Command::ACT, bank1, 0);
    checker.insert(DRAMSys::Command::PREPB, bank0, 0);
    checker.insert(DRAMSys::Command::MRW, bank1, 0);
}

void sendUnsupportedMpcInsert(const DRAMSys::MemSpecDDR5& memSpec,
                              const DRAMSys::McConfig& mcConfig,
                              const tlm::tlm_generic_payload& payload)
{
    redirectStdoutToStderr();
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command(DRAMSys::Command::MPC, 0x0D), payload, 0);
}

void sendUnsupportedMpcCheck(const DRAMSys::MemSpecDDR5& memSpec,
                             const DRAMSys::McConfig& mcConfig,
                             const tlm::tlm_generic_payload& payload)
{
    redirectStdoutToStderr();
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    static_cast<void>(checker.timeToSatisfyConstraints(
        DRAMSys::Command(DRAMSys::Command::MPC, 0x90), payload, 0));
}

struct PowerStats
{
    double totalEnergy = 0.0;
    double selfRefreshEnergy = 0.0;
    bool foundTotalEnergy = false;
    bool foundSelfRefreshEnergy = false;
};

PowerStats readPowerStats(DRAMSys::DRAMSys& dramsys)
{
    PowerStats values;
    sc_core::sc_object* powerObj = nullptr;
    for (auto* child : dramsys.get_child_objects())
    {
        if (std::string_view(child->basename()) == "drampoweradapter0")
            powerObj = child;
    }
    EXPECT_NE(powerObj, nullptr);
    if (powerObj == nullptr)
        return values;
    auto* provider = dynamic_cast<DRAMSys::Stats::StatsProvider*>(powerObj);
    EXPECT_NE(provider, nullptr);
    if (provider == nullptr)
        return values;
    provider->updateStats();
    for (const auto& stat : provider->getStatGroup().stats)
    {
        if (stat->name != "TotalEnergy" && stat->name != "SelfRefreshEnergy")
            continue;
        const auto* scalar = dynamic_cast<const DRAMSys::Stats::ScalarStat*>(stat.get());
        EXPECT_NE(scalar, nullptr);
        if (scalar == nullptr)
            continue;
        if (stat->name == "TotalEnergy")
        {
            values.totalEnergy = scalar->value;
            values.foundTotalEnergy = true;
        }
        else
        {
            values.selfRefreshEnergy = scalar->value;
            values.foundSelfRefreshEnergy = true;
        }
    }
    return values;
}

void expectNonzeroTotalEnergy(DRAMSys::DRAMSys& dramsys)
{
    const PowerStats stats = readPowerStats(dramsys);
    EXPECT_TRUE(stats.foundTotalEnergy);
    EXPECT_GT(stats.totalEnergy, 0.0);
}

} // namespace

class DDR5DeathTest : public testing::Test
{
protected:
    void SetUp() override
    {
        savedStyle = ::testing::FLAGS_gtest_death_test_style;
        // Forked death tests hang after SystemC simulation tests.
        ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    }

    void TearDown() override { ::testing::FLAGS_gtest_death_test_style = savedStyle; }

    std::string savedStyle;
};

TEST(DDR5MemSpec, Architecture)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    EXPECT_EQ(memSpec.memoryType, "DDR5");
    EXPECT_EQ(memSpec.numberOfChannels, 1);
    EXPECT_EQ(memSpec.ranksPerChannel, 1);
    EXPECT_EQ(memSpec.banksPerRank, 32);
    EXPECT_EQ(memSpec.groupsPerRank, 8);
    EXPECT_EQ(memSpec.banksPerGroup, 4);
    EXPECT_EQ(memSpec.devicesPerRank, 4);
    EXPECT_EQ(memSpec.bitWidth, 8);
    EXPECT_EQ(memSpec.dataBusWidth, 32);
    EXPECT_EQ(memSpec.defaultBurstLength, 16);
    EXPECT_EQ(memSpec.defaultBytesPerBurst, 64);
    EXPECT_EQ(memSpec.getSimMemSizeInBytes(), 8589934592ULL);
    EXPECT_DOUBLE_EQ(memSpec.getCommandLengthInCycles(DRAMSys::Command::RD), 2.0);
    EXPECT_EQ(memSpec.getCommandLength(DRAMSys::Command::RD), memSpec.tCK * 2.0);
}

TEST(DDR5MemSpec, TwoRanksPerChannel)
{
    auto variant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    EXPECT_EQ(memSpec.numberOfChannels, 1);
    EXPECT_EQ(memSpec.ranksPerChannel, 2);
    EXPECT_EQ(memSpec.banksPerChannel, 64);
    EXPECT_EQ(memSpec.bankGroupsPerChannel, 16);
    EXPECT_EQ(memSpec.getSimMemSizeInBytes(), 17179869184ULL);
}

TEST(DDR5MemSpec, Timing)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const sc_time tBurst = memSpec.tCK * 8.0; // BL16 at data rate 2
    tlm::tlm_generic_payload payload;

    EXPECT_EQ(memSpec.tRAS, memSpec.tCK * 77.0);
    EXPECT_EQ(memSpec.tRP, memSpec.tCK * 39.0);
    EXPECT_EQ(memSpec.tRCD, memSpec.tCK * 39.0);
    EXPECT_EQ(memSpec.tRC, memSpec.tCK * 116.0);
    EXPECT_EQ(memSpec.tRFC, memSpec.tCK * 708.0);
    EXPECT_EQ(memSpec.tRFCsb, memSpec.tCK * 312.0);
    EXPECT_EQ(memSpec.tPPD, memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.tCSL, memSpec.tCK * 24.0);
    EXPECT_EQ(memSpec.tMRR, memSpec.tCK * 34.0);
    EXPECT_EQ(memSpec.tMRR_p, memSpec.tCK * 8.0);
    EXPECT_EQ(memSpec.tMRW, memSpec.tCK * 12.0);
    EXPECT_EQ(memSpec.tMRD, memSpec.tCK * 34.0);
    EXPECT_EQ(memSpec.tDFE, memSpec.tCK * 192.0);
    EXPECT_EQ(memSpec.tMPC_Delay, memSpec.tCK * 34.0);
    EXPECT_EQ(memSpec.tMPC_CS, memSpec.tCK * 4.0);
    EXPECT_EQ(memSpec.tVrefCA_Delay, memSpec.tCK * 34.0);
    EXPECT_EQ(memSpec.tVrefCS_Delay, memSpec.tCK * 34.0);
    EXPECT_EQ(memSpec.tZQCAL, memSpec.tCK * 2400.0);
    EXPECT_EQ(memSpec.tZQLAT, memSpec.tCK * 72.0);
    EXPECT_EQ(memSpec.tXS, memSpec.tCK * 708.0);
    EXPECT_EQ(memSpec.tXS_DLL, memSpec.tCK * 1536.0);
    EXPECT_EQ(memSpec.tREFI, memSpec.tCK * 9360.0);
    EXPECT_EQ(memSpec.tREFISB, memSpec.tCK * 2340.0);
    EXPECT_EQ(memSpec.tREFSBRD, memSpec.tCK * 72.0);
    EXPECT_EQ(memSpec.tCPDED, memSpec.tCK * 12.0);
    EXPECT_EQ(memSpec.tPD, memSpec.tCK * 18.0);
    EXPECT_EQ(memSpec.tXP, memSpec.tCK * 18.0);
    EXPECT_EQ(memSpec.tACTPDEN, memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.tPRPDEN, memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.tREFPDEN, memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.getRefreshIntervalAB(), memSpec.tREFI);
    EXPECT_EQ(memSpec.getRefreshIntervalSB(), memSpec.tREFISB);
    EXPECT_EQ(memSpec.getRAAIMT(), 40U);
    EXPECT_EQ(memSpec.getRAAMMT(), 120U);
    EXPECT_EQ(memSpec.getRAADEC(), 40U);

    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::PREPB, payload), memSpec.tRP);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::PRESB, payload), memSpec.tRP);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::ACT, payload), memSpec.tRCD);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::RD, payload), memSpec.tRL + tBurst);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::WR, payload), memSpec.tWL + tBurst);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::REFAB, payload), memSpec.tRFC);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::REFSB, payload), memSpec.tRFCsb);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::RFMAB, payload), memSpec.tRFC);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::RFMSB, payload), memSpec.tRFCsb);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::MRR, payload), memSpec.tRL + tBurst);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::MRW, payload), memSpec.tMRD);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::MPC, payload), memSpec.tMPC_Delay);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::VREFCA, payload), memSpec.tVrefCA_Delay);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::VREFCS, payload), memSpec.tVrefCS_Delay);

    const auto readStrobe = memSpec.getIntervalOnDataStrobe(DRAMSys::Command::RD, payload);
    EXPECT_EQ(readStrobe.start, memSpec.tRL);
    EXPECT_EQ(readStrobe.end, memSpec.tRL + tBurst);
    const auto writeStrobe = memSpec.getIntervalOnDataStrobe(DRAMSys::Command::WR, payload);
    EXPECT_EQ(writeStrobe.start, memSpec.tWL);
    EXPECT_EQ(writeStrobe.end, memSpec.tWL + tBurst);
}

TEST(DDR5MemSpec, ModeCommandClassification)
{
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CSTMN));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_ZQCST));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_ZQCLH));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_SET1N));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CONFIGTDLLK_FIRST));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CSGEARDOWN));
    EXPECT_FALSE(DRAMSys::Command::isSupportedMpcOpcode(0x0D));
    EXPECT_FALSE(DRAMSys::Command::isSupportedMpcOpcode(0x90));

    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CSTMN));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CSTMX));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CATM));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_DLL_RESET));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_REFRTTAP));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_PDAENPE));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(
        DRAMSys::Command::MPC_DQSRTTPARK_FIRST));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CSGEARDOWN));

    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_ZQCST));
    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_ZQCLH));
    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_DQSOSCSP));
    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_SET1N));
    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_SET2N));
    EXPECT_FALSE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_RTTCKA_FIRST));
    EXPECT_FALSE(
        DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CONFIGTDLLK_FIRST));

    EXPECT_TRUE(DRAMSys::Command::isDfeModeRegister(0x70));
    EXPECT_TRUE(DRAMSys::Command::isDfeModeRegister(0xF8));
    EXPECT_FALSE(DRAMSys::Command::isDfeModeRegister(0x6F));
    EXPECT_FALSE(DRAMSys::Command::isDfeModeRegister(0xF9));

    const DRAMSys::Command mrr(DRAMSys::Command::MRR, 31);
    EXPECT_EQ(mrr.toString(), "MRR");
    EXPECT_TRUE(mrr.isModeRegisterOrMpcCommand());
    EXPECT_TRUE(mrr.isRankCommand());
    EXPECT_FALSE(mrr.isRasCommand());
    EXPECT_FALSE(DRAMSys::Command(DRAMSys::Command::ACT).isModeRegisterOrMpcCommand());
}

TEST(DDR5MemSpec, MaskedWrite)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    tlm::tlm_generic_payload payload;
    std::array<unsigned char, 64> byteEnables{};
    byteEnables.fill(TLM_BYTE_ENABLED);
    payload.set_byte_enable_ptr(byteEnables.data());
    payload.set_byte_enable_length(byteEnables.size());
    EXPECT_FALSE(memSpec.requiresMaskedWrite(payload));

    byteEnables[0] = TLM_BYTE_DISABLED;
    EXPECT_TRUE(memSpec.requiresMaskedWrite(payload));
}

TEST(DDR5Checker, ConstraintsAfterActivate)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);

    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0), SC_ZERO_TIME);
    checker.insert(DRAMSys::Command::ACT, payload, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PREPB, payload, 0), memSpec.tRAS);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0), memSpec.tRCD);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0), memSpec.tRC);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, payload, 0), memSpec.tRC);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0), memSpec.tRC);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0), memSpec.tACTPDEN);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0), memSpec.tACTPDEN);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0), memSpec.tRC);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PRESB, payload, 0), memSpec.tRAS);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, payload, 0), memSpec.tRC);
    tlm::tlm_generic_payload otherBankPayload;
    setPayloadBank(otherBankPayload, 1);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, otherBankPayload, 0),
              memSpec.tRRD_L);
}

TEST(DDR5Checker, ConstraintsAfterRead)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    const sc_time tBurst = memSpec.tCK * 8.0; // BL16 at data rate 2

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    checker.insert(DRAMSys::Command::RD, payload, 0);

    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PREPB, payload, 0), memSpec.tRTP);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0), memSpec.tCCD_L);

    const sc_time tRDPDEN = memSpec.tRL + tBurst + memSpec.tCK;
    const sc_time tRDWR = ((tRDPDEN - memSpec.tWL) + memSpec.tWPRE);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0), tRDWR);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0), tRDPDEN);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0), tRDPDEN);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0), tRDPDEN);

    tlm::tlm_generic_payload otherBankPayload;
    setPayloadBank(otherBankPayload, 1);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, otherBankPayload, 0),
              memSpec.getCommandLength(DRAMSys::Command::RD));
}

TEST_F(DDR5DeathTest, UnsupportedCommandsStop)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    tlm::tlm_generic_payload payload;

    EXPECT_DEATH(sendUnsupportedInsert(checker, payload),
                 "Command not supported by the minimal DDR5 model: REFPB");
    EXPECT_DEATH(sendUnsupportedCheck(checker, payload),
                 "Command not supported by the minimal DDR5 model: REFDB");
}

TEST_F(DDR5DeathTest, UnsupportedConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    auto perBank = defaultMcConfig();
    perBank.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::PerBank;
    EXPECT_DEATH(constructChecker(memSpec, perBank),
                 "supports only all-bank, same-bank, and no refresh");

    auto per2Bank = defaultMcConfig();
    per2Bank.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::Per2Bank;
    EXPECT_DEATH(constructChecker(memSpec, per2Bank),
                 "supports only all-bank, same-bank, and no refresh");

    auto dualBank = defaultMcConfig();
    dualBank.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::DualBank;
    EXPECT_DEATH(constructChecker(memSpec, dualBank),
                 "supports only all-bank, same-bank, and no refresh");

    auto zeroRaa = raw;
    zeroRaa.memarchitecturespec.RAAIMT = 0;
    zeroRaa.memarchitecturespec.RAAMMT = 0;
    zeroRaa.memarchitecturespec.RAADEC = 0;
    DRAMSys::MemSpecDDR5 zeroRaaMemSpec(zeroRaa);
    auto refreshManagement = defaultMcConfig();
    refreshManagement.RefreshManagement = true;
    EXPECT_DEATH(constructChecker(zeroRaaMemSpec, refreshManagement),
                 "requires nonzero RAAIMT, RAAMMT, and RAADEC");

    auto badMpcCs = raw;
    badMpcCs.memtimingspec.MPC_CS = 9;
    EXPECT_DEATH(constructMemSpec(badMpcCs), "MPC_CS must be between 3.5 and 8 nCK");
}

TEST_F(DDR5DeathTest, ModeCommandsRequireAllBanksIdle)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload bank0;
    setPayloadBank(bank0, 0);

    for (const auto command : {DRAMSys::Command::MRR,
                               DRAMSys::Command::MRW,
                               DRAMSys::Command::VREFCA,
                               DRAMSys::Command::VREFCS})
        EXPECT_DEATH(sendAllBanksIdleViolation(memSpec, mcConfig, bank0, command),
                     "Command requires all banks idle");

    for (const auto opcode : {DRAMSys::Command::MPC_CSTMN,
                              DRAMSys::Command::MPC_CSTMX,
                              DRAMSys::Command::MPC_CATM,
                              DRAMSys::Command::MPC_DLL_RESET,
                              DRAMSys::Command::MPC_PDAENPE,
                              DRAMSys::Command::MPC_REFRTTAP})
    {
        const DRAMSys::Command mpc(DRAMSys::Command::MPC, opcode);
        EXPECT_DEATH(sendAllBanksIdleViolation(memSpec, mcConfig, bank0, mpc),
                     "Command requires all banks idle");
    }

    tlm::tlm_generic_payload bank1;
    setPayloadBank(bank1, 1);
    EXPECT_DEATH(sendPartialPrechargeViolation(memSpec, mcConfig, bank0, bank1),
                 "Command requires all banks idle");
}

TEST_F(DDR5DeathTest, UnsupportedMpcOpcodeStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload payload;

    EXPECT_DEATH(sendUnsupportedMpcInsert(memSpec, mcConfig, payload),
                 "Unsupported MPC opcode");
    EXPECT_DEATH(sendUnsupportedMpcCheck(memSpec, mcConfig, payload),
                 "Unsupported MPC opcode");
}

TEST(DDR5Checker, SupportedRefreshAndPowerDownConfigs)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    auto makeChecker = [&](auto configure)
    {
        auto configJson = defaultMcConfig();
        configure(configJson);
        const DRAMSys::McConfig mcConfig(configJson, memSpec.tCK);
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        static_cast<void>(checker);
    };

    makeChecker([](auto& c) { c.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::SameBank; });
    makeChecker([](auto& c) { c.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh; });
    makeChecker([](auto& c) { c.RefreshManagement = true; });
    makeChecker([](auto& c) {
        c.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::Staggered;
    });
}

TEST(DDR5Checker, SameBankRefreshConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload bank0;
    setPayloadBank(bank0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadBank(bank1, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadBank(bank4, 4);
    tlm::tlm_generic_payload bank5;
    setPayloadBank(bank5, 5);

    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::REFSB, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank0, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank4, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank1, 0),
                  memSpec.tREFSBRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank5, 0),
                  memSpec.tREFSBRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, bank0, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, bank1, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, bank0, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, bank0, 0),
                  memSpec.tREFPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, bank0, 0),
                  memSpec.tRFCsb);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::RFMSB, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank0, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank1, 0),
                  memSpec.tREFSBRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, bank0, 0),
                  memSpec.tRFCsb);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PRESB, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank0, 0), memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank4, 0), memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, bank0, 0),
                  memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, bank0, 0),
                  memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, bank0, 0),
                  memSpec.tRP);
    }
}

TEST(DDR5Checker, PowerDownConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tPDmin = std::max(memSpec.tPD, memSpec.tCPDED);
    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);

    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0),
                  memSpec.tACTPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0),
                  memSpec.tACTPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  memSpec.tRC);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::RD, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0),
                  memSpec.tRL + memSpec.tCK * 8.0 + memSpec.tCK);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PREPB, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0),
                  memSpec.tPRPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0),
                  memSpec.tPRPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  memSpec.tRP);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::REFAB, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0),
                  memSpec.tREFPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  memSpec.tRFC);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PDEA, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDXA, payload, 0), tPDmin);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PDXA, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(
                      DRAMSys::Command(DRAMSys::Command::MPC, DRAMSys::Command::MPC_CSTMN),
                      payload,
                      0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
                  memSpec.tXP);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PDEP, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDXP, payload, 0), tPDmin);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PDXP, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0), memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(
                      DRAMSys::Command(DRAMSys::Command::MPC, DRAMSys::Command::MPC_CSTMN),
                      payload,
                      0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
                  memSpec.tXP);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::SREFEN, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEX, payload, 0),
                  memSpec.tCSL);
    }
}

TEST(DDR5Checker, SelfRefreshExitConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);

    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::SREFEX, payload, 0);
    for (const auto next : {DRAMSys::Command::ACT,
                            DRAMSys::Command::PREPB,
                            DRAMSys::Command::PRESB,
                            DRAMSys::Command::PREAB,
                            DRAMSys::Command::REFSB,
                            DRAMSys::Command::RFMSB,
                            DRAMSys::Command::REFAB,
                            DRAMSys::Command::RFMAB,
                            DRAMSys::Command::PDEA,
                            DRAMSys::Command::PDEP,
                            DRAMSys::Command::SREFEN,
                            DRAMSys::Command::MRW,
                            DRAMSys::Command::VREFCA,
                            DRAMSys::Command::VREFCS})
        EXPECT_EQ(checker.timeToSatisfyConstraints(next, payload, 0), memSpec.tXS);
    for (const auto next : {DRAMSys::Command::RD,
                            DRAMSys::Command::RDA,
                            DRAMSys::Command::WR,
                            DRAMSys::Command::MWR,
                            DRAMSys::Command::WRA,
                            DRAMSys::Command::MWRA,
                            DRAMSys::Command::MRR})
        EXPECT_EQ(checker.timeToSatisfyConstraints(next, payload, 0), memSpec.tXS_DLL);
    EXPECT_EQ(checker.timeToSatisfyConstraints(
                  DRAMSys::Command(DRAMSys::Command::MPC, DRAMSys::Command::MPC_CSTMN),
                  payload,
                  0),
              memSpec.tXS);
    EXPECT_EQ(checker.timeToSatisfyConstraints(
                  DRAMSys::Command(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCST),
                  payload,
                  0),
              memSpec.tXS);
}

TEST(DDR5Checker, MultiRankConstraintsStayInTheirRank)
{
    auto variant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload rank0Bank0;
    setPayloadRankBank(rank0Bank0, 0, 0);
    tlm::tlm_generic_payload rank0Bank1;
    setPayloadRankBank(rank0Bank1, 0, 1);
    tlm::tlm_generic_payload rank0Bank4;
    setPayloadRankBank(rank0Bank4, 0, 4);
    tlm::tlm_generic_payload rank1Bank0;
    setPayloadRankBank(rank1Bank0, 1, 0);
    tlm::tlm_generic_payload rank1Bank1;
    setPayloadRankBank(rank1Bank1, 1, 1);
    tlm::tlm_generic_payload rank1Bank4;
    setPayloadRankBank(rank1Bank4, 1, 4);

    {
        // Same-bank refresh in rank 1 must constrain every bank group of rank 1
        // and must not delay rank 0.
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::REFSB, rank1Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank1Bank0, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank1Bank4, 0),
                  memSpec.tRFCsb);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank1Bank1, 0),
                  memSpec.tREFSBRD);
        const sc_time busTime = memSpec.getCommandLength(DRAMSys::Command::REFSB);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank0Bank0, 0),
                  busTime);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank0Bank4, 0),
                  busTime);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank0Bank1, 0),
                  busTime);
    }
    {
        // Precharging all banks in rank 1 must not constrain rank 0 group commands.
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PREAB, rank1Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, rank1Bank4, 0),
                  memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFSB, rank0Bank4, 0),
                  memSpec.getCommandLength(DRAMSys::Command::PREAB));
    }
    {
        // Power-down exit on rank 1 must not delay rank 0.
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::PDXP, rank1Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank1Bank0, 0),
                  memSpec.tXP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, rank0Bank0, 0),
                  memSpec.getCommandLength(DRAMSys::Command::PDXP));
    }
}

TEST(DDR5Checker, ReadColumnConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& original =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = original;
    tuned.memtimingspec.CCD_M_slr = 20;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);

    for (const auto command : {DRAMSys::Command::RD, DRAMSys::Command::RDA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank0, 0),
                  memSpec.tCCD_L);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank1, 0),
                  memSpec.tCCD_M);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank4, 0),
                  memSpec.tCCD_S);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RDA, bank1, 0),
                  memSpec.tCCD_M);
    }
}

TEST(DDR5Checker, WriteColumnConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);

    for (const auto command : {DRAMSys::Command::WR, DRAMSys::Command::MWR})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank0, 0),
                  memSpec.tCCD_L_WR2);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank1, 0),
                  memSpec.tCCD_M_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank4, 0),
                  memSpec.tCCD_S_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank0, 0),
                  memSpec.tCCD_L_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank1, 0),
                  memSpec.tCCD_M_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank4, 0),
                  memSpec.tCCD_S_WR);
    }
    for (const auto command : {DRAMSys::Command::WRA, DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank0, 0),
                  memSpec.tCCD_L_WR2);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank1, 0),
                  memSpec.tCCD_M_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank4, 0),
                  memSpec.tCCD_S_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank0, 0),
                  memSpec.tCCD_L_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank1, 0),
                  memSpec.tCCD_M_WR);
    }
}

TEST(DDR5Checker, WriteColumnMiddleBankGroupDelay)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& original =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = original;
    tuned.memtimingspec.CCD_M_WR_slr = 30;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    EXPECT_NE(memSpec.tCCD_M_WR, memSpec.tCCD_L_WR2);
    EXPECT_NE(memSpec.tCCD_M_WR, memSpec.tCCD_L_WR);

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);

    for (const auto command : {DRAMSys::Command::WR,
                               DRAMSys::Command::MWR,
                               DRAMSys::Command::WRA,
                               DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank0, 0),
                  memSpec.tCCD_L_WR2);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank1, 0),
                  memSpec.tCCD_M_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank1, 0),
                  memSpec.tCCD_M_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank0, 0),
                  memSpec.tCCD_L_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank4, 0),
                  memSpec.tCCD_S_WR);
    }
}

TEST(DDR5Checker, ActivateWindowConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);
    tlm::tlm_generic_payload bank8;
    setPayloadRankBank(bank8, 0, 8);
    tlm::tlm_generic_payload bank12;
    setPayloadRankBank(bank12, 0, 12);
    tlm::tlm_generic_payload bank16;
    setPayloadRankBank(bank16, 0, 16);

    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank0, 0),
                  memSpec.tRC);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank1, 0),
                  memSpec.tRRD_L);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank4, 0),
                  memSpec.tRRD_S);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, bank0, 0);
        checker.insert(DRAMSys::Command::ACT, bank4, 0);
        checker.insert(DRAMSys::Command::ACT, bank8, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank12, 0),
                  memSpec.tRRD_S);
        checker.insert(DRAMSys::Command::ACT, bank12, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, bank16, 0),
                  memSpec.tFAW);
    }
}

TEST(DDR5Checker, WriteToReadTimingConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& original =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = original;
    tuned.memtimingspec.WTR_M = 16;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time tWRRD_S = ((memSpec.tWL + tBurst) + memSpec.tWTR_S);
    const sc_time tWRRD_M = ((memSpec.tWL + tBurst) + memSpec.tWTR_M);
    const sc_time tWRRD_L = ((memSpec.tWL + tBurst) + memSpec.tWTR_L);
    EXPECT_NE(tWRRD_S, tWRRD_M);
    EXPECT_NE(tWRRD_M, tWRRD_L);

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);

    for (const auto command : {DRAMSys::Command::WR, DRAMSys::Command::WRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank0, 0),
                  tWRRD_L);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank1, 0),
                  tWRRD_M);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, bank4, 0),
                  tWRRD_S);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RDA, bank1, 0),
                  tWRRD_M);
    }
}

TEST(DDR5Checker, MultiRankDataBusConstraints)
{
    auto variant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time tRDWR =
        (((memSpec.tRL + tBurst) + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE;
    const sc_time tRDWR_R =
        (((memSpec.tRL + tBurst) + memSpec.tRTRS) - memSpec.tWL) + memSpec.tWPRE;
    const sc_time tWRRD_R =
        (((memSpec.tWL + tBurst) + memSpec.tRTRS) - memSpec.tRL) + memSpec.tRPRE;
    const sc_time tWRRD_S = (memSpec.tWL + tBurst) + memSpec.tWTR_S;
    EXPECT_NE(tRDWR_R, tRDWR);
    EXPECT_NE(tBurst + memSpec.tRTRS, memSpec.tCCD_S);
    EXPECT_NE(tWRRD_R, tWRRD_S);

    tlm::tlm_generic_payload rank0Bank0;
    setPayloadRankBank(rank0Bank0, 0, 0);
    tlm::tlm_generic_payload rank0Bank4;
    setPayloadRankBank(rank0Bank4, 0, 4);
    tlm::tlm_generic_payload rank1Bank0;
    setPayloadRankBank(rank1Bank0, 1, 0);
    tlm::tlm_generic_payload rank1Bank4;
    setPayloadRankBank(rank1Bank4, 1, 4);

    for (const auto command : {DRAMSys::Command::RD, DRAMSys::Command::RDA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, rank0Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, rank0Bank0, 0),
                  memSpec.tCCD_L);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, rank0Bank4, 0),
                  memSpec.tCCD_S);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, rank1Bank0, 0),
                  tBurst + memSpec.tRTRS);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RDA, rank1Bank4, 0),
                  tBurst + memSpec.tRTRS);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, rank0Bank0, 0),
                  tRDWR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, rank1Bank0, 0),
                  tRDWR_R);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWRA, rank1Bank4, 0),
                  tRDWR_R);
    }
    for (const auto command : {DRAMSys::Command::WR,
                               DRAMSys::Command::MWR,
                               DRAMSys::Command::WRA,
                               DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, rank0Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, rank0Bank4, 0),
                  memSpec.tCCD_S_WR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, rank1Bank0, 0),
                  tBurst + memSpec.tRTRS);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWRA, rank1Bank4, 0),
                  tBurst + memSpec.tRTRS);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, rank0Bank4, 0),
                  tWRRD_S);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, rank1Bank0, 0),
                  tWRRD_R);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RDA, rank1Bank4, 0),
                  tWRRD_R);
    }
}

TEST(DDR5Checker, RdaAndWraAuditConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time tWRPRE = (memSpec.tWL + tBurst) + memSpec.tWR;
    const sc_time tWRRD_L = (memSpec.tWL + tBurst) + memSpec.tWTR_L;
    const sc_time tRDAACT = memSpec.tRTP + memSpec.tRP;
    const sc_time tWRAACT = tWRPRE + memSpec.tRP;
    EXPECT_GT(tWRPRE - memSpec.tRTP, tWRRD_L);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);

    for (const auto command : {DRAMSys::Command::WR,
                               DRAMSys::Command::MWR,
                               DRAMSys::Command::WRA,
                               DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RDA, payload, 0),
                  std::max(tWRRD_L, tWRPRE - memSpec.tRTP));
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::RDA, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, payload, 0),
                  tRDAACT);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0),
                  tRDAACT);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::WRA, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, payload, 0),
                  tWRAACT);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0),
                  tWRAACT);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0),
                  memSpec.tRC);
    }
    for (const auto command : {DRAMSys::Command::PREPB,
                               DRAMSys::Command::PRESB,
                               DRAMSys::Command::PREAB})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0),
                  memSpec.tRP);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::REFAB, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PRESB, payload, 0),
                  memSpec.tRFC);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0),
                  memSpec.tRFC);
    }
}

TEST(DDR5Checker, PrechargeToPrechargeConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& original =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = original;
    tuned.memtimingspec.PPD = 7;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    EXPECT_GT(memSpec.tPPD, memSpec.getCommandLength(DRAMSys::Command::PREPB));

    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload otherBankGroup;
    setPayloadRankBank(otherBankGroup, 0, 4);

    for (const auto command : {DRAMSys::Command::PREPB,
                               DRAMSys::Command::PRESB,
                               DRAMSys::Command::PREAB})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PREPB, otherBankGroup, 0),
                  memSpec.tPPD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PRESB, otherBankGroup, 0),
                  memSpec.tPPD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PREAB, otherBankGroup, 0),
                  memSpec.tPPD);
    }
}

TEST(DDR5Checker, ModeRegisterReadWriteAndMpcDelays)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& original =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = original;
    tuned.memtimingspec.MRR = 21;
    tuned.memtimingspec.MRR_p = 7;
    tuned.memtimingspec.MRW = 11;
    tuned.memtimingspec.MRD = 29;
    tuned.memtimingspec.MPC_Delay = 23;
    tuned.memtimingspec.VrefCA_Delay = 17;
    tuned.memtimingspec.VrefCS_Delay = 19;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time tRDPDEN = memSpec.tRL + tBurst + memSpec.tCK;
    EXPECT_NE(memSpec.tMRR, memSpec.tMRR_p);
    EXPECT_NE(memSpec.tMRW, memSpec.tMRD);
    EXPECT_NE(memSpec.tMPC_Delay, memSpec.tMRD);
    EXPECT_NE(memSpec.tVrefCA_Delay, memSpec.tVrefCS_Delay);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    const DRAMSys::Command normalMrr(DRAMSys::Command::MRR);
    const DRAMSys::Command trainingMrr(DRAMSys::Command::MRR,
                                       DRAMSys::Command::kTrainingPatternModeRegister);
    const DRAMSys::Command mpc(DRAMSys::Command::MPC, DRAMSys::Command::MPC_SET1N);
    const DRAMSys::Command mpcOther(DRAMSys::Command::MPC, DRAMSys::Command::MPC_SET2N);

    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(normalMrr, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0), memSpec.tMRR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(trainingMrr, payload, 0), memSpec.tMRR);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0), tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(mpc, payload, 0), tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
                  tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0),
                  tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEP, payload, 0),
                  tRDPDEN);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::SREFEN, payload, 0),
                  tRDPDEN);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(trainingMrr, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(trainingMrr, payload, 0), memSpec.tMRR_p);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0), memSpec.tMRR);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::MRW, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMRW);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0), memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(mpc, payload, 0), memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PDEA, payload, 0),
                  memSpec.tMRD);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(mpc, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0), memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(mpcOther, payload, 0), memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tMPC_Delay);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::VREFCA, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tVrefCA_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0),
                  memSpec.tVrefCA_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tVrefCA_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(mpc, payload, 0), memSpec.tVrefCA_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
                  memSpec.tVrefCA_Delay);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::VREFCS, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tVrefCS_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tVrefCS_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(normalMrr, payload, 0),
                  memSpec.tVrefCS_Delay);
    }
}

TEST(DDR5Checker, DfeModeRegisterWriteConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    EXPECT_GT(memSpec.tDFE, memSpec.tMRD);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    for (const uint8_t address : {DRAMSys::Command::kDfeModeRegisterFirst,
                                  DRAMSys::Command::kDfeModeRegisterLast})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command(DRAMSys::Command::MRW, address), payload, 0);
        for (const auto next : {DRAMSys::Command::RD,
                                DRAMSys::Command::RDA,
                                DRAMSys::Command::WR,
                                DRAMSys::Command::MWR,
                                DRAMSys::Command::WRA,
                                DRAMSys::Command::MWRA})
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, payload, 0), memSpec.tDFE);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMRW);
    }
    for (const uint8_t address : {uint8_t{0x00}, uint8_t{0x6F}, uint8_t{0xF9}})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command(DRAMSys::Command::MRW, address), payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
                  memSpec.tMRD);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0),
                  memSpec.tMRD);
    }
}

TEST(DDR5Checker, ReadWriteAndRefreshToModeCommandConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time tRDAACT = memSpec.tRTP + memSpec.tRP;
    const sc_time tWRAACT = (memSpec.tWL + tBurst + memSpec.tWR) + memSpec.tRP;
    const DRAMSys::Command idleMpc(DRAMSys::Command::MPC, DRAMSys::Command::MPC_CSTMN);
    const DRAMSys::Command zqStart(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCST);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    auto expectModeTargets = [&](DRAMSys::CheckerDDR5& checker, const sc_time& expected)
    {
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0), expected);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0), expected);
        EXPECT_EQ(checker.timeToSatisfyConstraints(idleMpc, payload, 0), expected);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  expected);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
                  expected);
    };

    for (const auto command : {DRAMSys::Command::RD, DRAMSys::Command::RDA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        expectModeTargets(checker, tRDAACT);
    }
    for (const auto command : {DRAMSys::Command::WR,
                               DRAMSys::Command::MWR,
                               DRAMSys::Command::WRA,
                               DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        expectModeTargets(checker, tWRAACT);
    }
    for (const auto command : {DRAMSys::Command::PREPB,
                               DRAMSys::Command::PRESB,
                               DRAMSys::Command::PREAB})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        expectModeTargets(checker, memSpec.tRP);
        // Two-cycle command bus dominates the 1 tCK precharge-to-ZQCST delay.
        EXPECT_EQ(checker.timeToSatisfyConstraints(zqStart, payload, 0),
                  memSpec.getCommandLength(command));
        EXPECT_LT(memSpec.tCK, memSpec.tRP);
    }
    for (const auto command : {DRAMSys::Command::REFAB, DRAMSys::Command::RFMAB})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        expectModeTargets(checker, memSpec.tRFC);
    }
    for (const auto command : {DRAMSys::Command::REFSB, DRAMSys::Command::RFMSB})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(command, payload, 0);
        expectModeTargets(checker, memSpec.tRFCsb);
    }
}

TEST(DDR5Checker, ZqCalibrationConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const DRAMSys::Command zqStart(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCST);
    const DRAMSys::Command zqLatch(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCLH);
    EXPECT_GT(memSpec.tZQCAL, memSpec.tZQLAT);
    EXPECT_GT(memSpec.tZQLAT, memSpec.tMPC_Delay);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, payload, 0);
        // Calibration start is allowed while banks are active.
        checker.insert(zqStart, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(zqStart, payload, 0), memSpec.tZQCAL);
        EXPECT_EQ(checker.timeToSatisfyConstraints(zqLatch, payload, 0), memSpec.tZQCAL);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tMPC_Delay);
    }
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, payload, 0);
        // Calibration latch is allowed while banks are active.
        checker.insert(zqLatch, payload, 0);
        for (const auto next : {DRAMSys::Command::RD,
                                DRAMSys::Command::MRR,
                                DRAMSys::Command::MRW,
                                DRAMSys::Command::VREFCA,
                                DRAMSys::Command::VREFCS})
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, payload, 0), memSpec.tZQLAT);
        EXPECT_EQ(checker.timeToSatisfyConstraints(zqStart, payload, 0), memSpec.tZQLAT);
        EXPECT_EQ(checker.timeToSatisfyConstraints(zqLatch, payload, 0), memSpec.tZQLAT);
    }
}

TEST(DDR5Checker, TrainingModeAndMpcOpcodeConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    const std::array<DRAMSys::Command::MpcOpcode, 6> independentOpcodes = {
        DRAMSys::Command::MPC_DQSOSCSP,
        DRAMSys::Command::MPC_DQSOSCST,
        DRAMSys::Command::MPC_SET1N,
        DRAMSys::Command::MPC_SET2N,
        DRAMSys::Command::MPC_RTTCKA_FIRST,
        DRAMSys::Command::MPC_CONFIGTDLLK_FIRST};
    for (const auto opcode : independentOpcodes)
    {
        const DRAMSys::Command mpc(DRAMSys::Command::MPC, opcode);
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, payload, 0);
        // 1N/2N, DQS oscillator, RTT, and tDLLK MPC opcodes do not need idle banks.
        checker.insert(mpc, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
                  memSpec.tMPC_Delay);
    }

    const std::array<DRAMSys::Command::MpcOpcode, 13> idleOpcodes = {
        DRAMSys::Command::MPC_CSTMN,
        DRAMSys::Command::MPC_CSTMX,
        DRAMSys::Command::MPC_CATM,
        DRAMSys::Command::MPC_DLL_RESET,
        DRAMSys::Command::MPC_PDAENPX,
        DRAMSys::Command::MPC_PDAENPE,
        DRAMSys::Command::MPC_ECS,
        DRAMSys::Command::MPC_REFRTTAP,
        DRAMSys::Command::MPC_DQSRTTPARK_FIRST,
        DRAMSys::Command::MPC_RTTPARK_FIRST,
        DRAMSys::Command::MPC_PDAENID_FIRST,
        DRAMSys::Command::MPC_PDASLID_FIRST,
        DRAMSys::Command::MPC_CSGEARDOWN};
    for (const auto opcode : idleOpcodes)
    {
        const DRAMSys::Command mpc(DRAMSys::Command::MPC, opcode);
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(mpc, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, payload, 0),
                  memSpec.tMPC_Delay);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRW, payload, 0),
                  memSpec.tMPC_Delay);
    }
}

TEST(DDR5Checker, AllBanksIdleTrackingAndRankIsolation)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);

    auto twoRankVariant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(twoRankVariant.has_value());
    const auto& twoRankRaw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(twoRankVariant->getVariant());
    DRAMSys::MemSpecDDR5 twoRankSpec(twoRankRaw);
    const DRAMSys::McConfig twoRankConfig(defaultMcConfig(), twoRankSpec.tCK);

    tlm::tlm_generic_payload rank0Bank0;
    setPayloadRankBank(rank0Bank0, 0, 0);
    tlm::tlm_generic_payload rank1Bank0;
    setPayloadRankBank(rank1Bank0, 1, 0);
    {
        DRAMSys::CheckerDDR5 checker(twoRankSpec, twoRankConfig);
        checker.insert(DRAMSys::Command::ACT, rank0Bank0, 0);
        // An active bank in rank 0 must not block mode commands in rank 1.
        checker.insert(DRAMSys::Command::MRW, rank1Bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, rank1Bank0, 0),
                  twoRankSpec.tMRD);
    }

    tlm::tlm_generic_payload bank0;
    setPayloadBank(bank0, 0);
    for (const auto closeCommand : {DRAMSys::Command::PREPB,
                                    DRAMSys::Command::PRESB,
                                    DRAMSys::Command::PREAB,
                                    DRAMSys::Command::RDA,
                                    DRAMSys::Command::WRA,
                                    DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(DRAMSys::Command::ACT, bank0, 0);
        checker.insert(closeCommand, bank0, 0);
        checker.insert(DRAMSys::Command::MRW, bank0, 0);
        const sc_time tBurst = memSpec.tCK * 8.0;
        sc_time expectedMrrDelay = memSpec.tMRD;
        if (closeCommand == DRAMSys::Command::RDA)
            expectedMrrDelay = std::max(expectedMrrDelay, memSpec.tRTP + memSpec.tRP);
        else if (closeCommand == DRAMSys::Command::WRA ||
                 closeCommand == DRAMSys::Command::MWRA)
            expectedMrrDelay = std::max(
                expectedMrrDelay, memSpec.tWL + tBurst + memSpec.tWR + memSpec.tRP);
        else
            expectedMrrDelay = std::max(expectedMrrDelay, memSpec.tRP);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, bank0, 0),
                  expectedMrrDelay);
    }
}

class DDR5StartupTest : public SystemCTest
{
};

TEST_F(DDR5StartupTest, StartupSequenceBeforeTraffic)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    const DRAMSys::Command zqStart(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCST);
    const DRAMSys::Command zqLatch(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ZQCLH);
    const sc_time tBurst = memSpec.tCK * 8.0;

    auto advanceAndInsert = [&](DRAMSys::Command command)
    {
        const sc_time ready = checker.timeToSatisfyConstraints(command, payload, 0);
        EXPECT_GE(ready, sc_core::sc_time_stamp());
        if (ready > sc_core::sc_time_stamp())
            sc_core::sc_start(ready - sc_core::sc_time_stamp());
        EXPECT_EQ(sc_core::sc_time_stamp(), ready);
        checker.insert(command, payload, 0);
        return ready;
    };

    EXPECT_EQ(sc_core::sc_time_stamp(), SC_ZERO_TIME);
    const sc_time mrwTime = advanceAndInsert(DRAMSys::Command::MRW);
    EXPECT_EQ(checker.timeToSatisfyConstraints(zqStart, payload, 0),
              mrwTime + memSpec.tMRD);

    const sc_time zqStartTime = advanceAndInsert(zqStart);
    EXPECT_EQ(checker.timeToSatisfyConstraints(zqLatch, payload, 0),
              zqStartTime + memSpec.tZQCAL);

    const sc_time zqLatchTime = advanceAndInsert(zqLatch);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCA, payload, 0),
              zqLatchTime + memSpec.tZQLAT);

    const sc_time vrefCaTime = advanceAndInsert(DRAMSys::Command::VREFCA);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::VREFCS, payload, 0),
              vrefCaTime + memSpec.tVrefCA_Delay);

    const sc_time vrefCsTime = advanceAndInsert(DRAMSys::Command::VREFCS);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
              vrefCsTime + memSpec.tVrefCS_Delay);

    const sc_time actTime = advanceAndInsert(DRAMSys::Command::ACT);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0),
              actTime + memSpec.tRCD);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
              actTime + memSpec.tRCD);

    const sc_time wrTime = advanceAndInsert(DRAMSys::Command::WR);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
              wrTime + memSpec.tWL + tBurst + memSpec.tWTR_L);

    const sc_time rdTime = advanceAndInsert(DRAMSys::Command::RD);
    EXPECT_GT(rdTime, wrTime);
}

class DDR5SimulationTest : public SystemCTest
{
};

TEST_F(DDR5SimulationTest, SameBankRefreshPowerDownAndPowerAnalysis)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    DRAMSys::DRAMSys dramsys("DDR5Simulation", config);
    DRAMSys::PhysicalStorage storage(dramsys.memorySize());
    dramsys.setBackingStore(storage.data());
    DRAMSys::MemoryManager memoryManager(true);
    ListInitiator initiator("initiator", memoryManager);
    initiator.iSocket.bind(dramsys.tSocket);

    const std::vector<uint8_t> data(64, 0x5A);
    // Row misses in one bank raise the refresh management counter above RAAIMT.
    for (unsigned i = 0; i < 45; ++i)
    {
        initiator.appendTestTransaction(
            {sc_time(i * 200, SC_NS), Command::Write, static_cast<uint64_t>(i) << 12, data});
    }
    // The idle gap lets the controller enter power-down.
    initiator.appendTestTransaction({sc_time(45 * 200 + 2000, SC_NS), Command::Read, 0, data});

    const sc_time limit(100, SC_US);
    sc_core::sc_start(limit);
    EXPECT_LT(sc_core::sc_time_stamp(), limit);

    expectNonzeroTotalEnergy(dramsys);
}

TEST_F(DDR5SimulationTest, RefreshManagementWithSameBankRefresh)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::SameBank;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = true;
    config.simulationid = "ddr5-rfm";
    DRAMSys::DRAMSys dramsys("DDR5RfmSimulation", config);
    DRAMSys::PhysicalStorage storage(dramsys.memorySize());
    dramsys.setBackingStore(storage.data());
    DRAMSys::MemoryManager memoryManager(true);
    ListInitiator initiator("initiator", memoryManager);
    initiator.iSocket.bind(dramsys.tSocket);

    const std::vector<uint8_t> data(64, 0x5A);
    // Back-to-back row misses in one bank raise the refresh management counter above RAAIMT.
    for (unsigned i = 0; i < 42; ++i)
    {
        initiator.appendTestTransaction(
            {sc_time(i * 50, SC_NS), Command::Write, static_cast<uint64_t>(i) << 12, data});
    }
    initiator.appendTestTransaction({sc_time(6, SC_US), Command::Read, 0, data});

    const sc_time limit(15, SC_US);
    sc_core::sc_start(limit);
    EXPECT_LT(sc_core::sc_time_stamp(), limit);
}

TEST_F(DDR5SimulationTest, SelfRefreshInStaggeredPowerDown)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    constexpr const char* databasePath = "ddr5-self-refresh.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    // Closed pages let the rank reach precharge power-down, where a refresh tick starts
    // self-refresh.
    config.mcconfig.PagePolicy = DRAMSys::Config::PagePolicyType::Closed;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::Staggered;
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::SameBank;
    config.simconfig.DatabaseRecording = true;
    config.simulationid = "ddr5-self-refresh";
    {
        DRAMSys::DRAMSys dramsys("DDR5SelfRefresh", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        ListInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        const std::vector<uint8_t> data(64, 0x5A);
        initiator.appendTestTransaction({sc_time(0, SC_NS), Command::Write, 0, data});
        // The idle gap crosses a refresh tick; the read then leaves self-refresh.
        initiator.appendTestTransaction({sc_time(2, SC_US), Command::Read, 0, data});

        const sc_time limit(10, SC_US);
        sc_core::sc_start(limit);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
        const PowerStats stats = readPowerStats(dramsys);
        EXPECT_TRUE(stats.foundTotalEnergy);
        EXPECT_GT(stats.totalEnergy, 0.0);
        EXPECT_TRUE(stats.foundSelfRefreshEnergy);
        EXPECT_GT(stats.selfRefreshEnergy, 0.0);
        // Total energy must include the self-refresh energy, not only the access energy.
        EXPECT_GE(stats.totalEnergy, stats.selfRefreshEnergy);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db,
                                 "SELECT DISTINCT c.name FROM commands c "
                                 "JOIN command_strobes s ON s.command_id = c.id "
                                 "WHERE c.name IN ('SREFEN', 'SREFEX')",
                                 -1,
                                 &statement,
                                 nullptr),
              SQLITE_OK);
    std::vector<std::string> commands;
    while (sqlite3_step(statement) == SQLITE_ROW)
        commands.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
    sqlite3_finalize(statement);
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    EXPECT_NE(std::find(commands.begin(), commands.end(), "SREFEN"), commands.end());
    EXPECT_NE(std::find(commands.begin(), commands.end(), "SREFEX"), commands.end());
}

TEST_F(DDR5SimulationTest, TwoRankAccessRefreshAndPowerAnalysis)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    constexpr const char* databasePath = "ddr5-2rank.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    config.simconfig.DatabaseRecording = true;
    config.simulationid = "ddr5-2rank";
    {
        DRAMSys::DRAMSys dramsys("DDR5TwoRankSimulation", config);
        EXPECT_EQ(dramsys.memorySize(), 17179869184ULL);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        ListInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        const std::vector<uint8_t> data(64, 0x5A);
        constexpr uint64_t rank1Offset = 1ULL << 33;
        initiator.appendTestTransaction({sc_time(0, SC_NS), Command::Write, 0, data});
        initiator.appendTestTransaction(
            {sc_time(200, SC_NS), Command::Write, rank1Offset, data});
        // The idle gap crosses several same-bank refresh ticks on both ranks.
        initiator.appendTestTransaction(
            {sc_time(8, SC_US), Command::Read, rank1Offset, data});
        initiator.appendTestTransaction({sc_time(10, SC_US), Command::Read, 0, data});

        const sc_time limit(20, SC_US);
        sc_core::sc_start(limit);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
        expectNonzeroTotalEnergy(dramsys);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    auto readRanks = [&](const char* query)
    {
        std::vector<int> ranks;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, query, -1, &statement, nullptr), SQLITE_OK);
        while (sqlite3_step(statement) == SQLITE_ROW)
            ranks.push_back(sqlite3_column_int(statement, 0));
        sqlite3_finalize(statement);
        std::sort(ranks.begin(), ranks.end());
        return ranks;
    };
    const std::vector<int> activatedRanks = readRanks(
        "SELECT DISTINCT s.rank FROM commands c "
        "JOIN command_strobes s ON s.command_id = c.id WHERE c.name = 'ACT'");
    const std::vector<int> refreshedRanks = readRanks(
        "SELECT DISTINCT s.rank FROM commands c "
        "JOIN command_strobes s ON s.command_id = c.id "
        "WHERE c.name IN ('REFSB', 'REFAB', 'RFMSB', 'RFMAB')");
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    EXPECT_EQ(activatedRanks, (std::vector<int>{0, 1}));
    EXPECT_EQ(refreshedRanks, (std::vector<int>{0, 1}));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
