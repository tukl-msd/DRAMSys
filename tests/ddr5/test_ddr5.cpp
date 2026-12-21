#include "util/SystemCTest.h"

#include <DRAMSys/common/dramExtensions.h>
#include <DRAMSys/configuration/json/McConfig.h>
#include <DRAMSys/configuration/memspec/MemSpecDDR5.h>
#include <DRAMSys/controller/McConfig.h>
#include <DRAMSys/controller/checker/CheckerDDR5.h>

#include <DRAMUtils/memspec/MemSpec.h>

#include <gtest/gtest.h>

#include <array>
#include <iostream>
#include <optional>
#include <string>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using namespace sc_core;

namespace
{

constexpr std::string_view kMemSpecPath = "ddr5/ddr5-16Gbx8-4800.json";

std::optional<DRAMUtils::MemSpec::MemSpecVariant> parseDDR5MemSpec()
{
    return DRAMUtils::parse_memspec_from_file(kMemSpecPath);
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
        checker.timeToSatisfyConstraints(DRAMSys::Command::RFMAB, payload, 0));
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
    EXPECT_EQ(memSpec.tREFI, memSpec.tCK * 9360.0);
    EXPECT_EQ(memSpec.getRefreshIntervalAB(), memSpec.tREFI);

    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::PREPB, payload), memSpec.tRP);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::ACT, payload), memSpec.tRCD);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::RD, payload), memSpec.tRL + tBurst);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::WR, payload), memSpec.tWL + tBurst);
    EXPECT_EQ(memSpec.getExecutionTime(DRAMSys::Command::REFAB, payload), memSpec.tRFC);

    const auto readStrobe = memSpec.getIntervalOnDataStrobe(DRAMSys::Command::RD, payload);
    EXPECT_EQ(readStrobe.start, memSpec.tRL);
    EXPECT_EQ(readStrobe.end, memSpec.tRL + tBurst);
    const auto writeStrobe = memSpec.getIntervalOnDataStrobe(DRAMSys::Command::WR, payload);
    EXPECT_EQ(writeStrobe.start, memSpec.tWL);
    EXPECT_EQ(writeStrobe.end, memSpec.tWL + tBurst);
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

    const sc_time tRDWR =
        ((memSpec.tRL + tBurst + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE;
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0), tRDWR);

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
                 "Command not supported by the minimal DDR5 model: RFMAB");
}

TEST_F(DDR5DeathTest, UnsupportedConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    auto sameBank = defaultMcConfig();
    sameBank.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::SameBank;
    EXPECT_DEATH(constructChecker(memSpec, sameBank), "supports only all-bank refresh");

    auto refreshManagement = defaultMcConfig();
    refreshManagement.RefreshManagement = true;
    EXPECT_DEATH(constructChecker(memSpec, refreshManagement),
                 "does not support refresh management");

    auto powerDown = defaultMcConfig();
    powerDown.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::Staggered;
    EXPECT_DEATH(constructChecker(memSpec, powerDown), "does not support power-down");
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
