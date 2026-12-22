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
#include <DRAMSys/simulation/Phy.h>
#include <DRAMSys/statistics/Stat.h>
#include <DRAMSys/statistics/StatsProvider.h>

#include <DRAMUtils/memspec/MemSpec.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <memory>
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

struct PhyProbeInitiator : sc_core::sc_module
{
    tlm_utils::simple_initiator_socket<PhyProbeInitiator> iSocket;

    explicit PhyProbeInitiator(sc_core::sc_module_name const& name) :
        sc_core::sc_module(name)
    {
    }
};

struct PhyCaptureTarget : sc_core::sc_module
{
    tlm_utils::simple_target_socket<PhyCaptureTarget> tSocket{"tSocket"};
    sc_core::sc_time delayAtEntry = sc_core::SC_ZERO_TIME;
    unsigned int transportCalls = 0;

    explicit PhyCaptureTarget(sc_core::sc_module_name const& name) :
        sc_core::sc_module(name)
    {
        tSocket.register_b_transport(this, &PhyCaptureTarget::b_transport);
    }

private:
    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay)
    {
        delayAtEntry = delay;
        ++transportCalls;
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }
};

void runPhyTransaction(PhyProbeInitiator& initiator,
                       PhyCaptureTarget& target,
                       tlm::tlm_command tlmCommand,
                       DRAMSys::Command command,
                       std::size_t rank,
                       sc_core::sc_time& delay,
                       std::size_t logicalChannel = 0)
{
    tlm::tlm_generic_payload payload;
    payload.set_command(tlmCommand);
    setPayloadRankBank(payload, rank, 0);
    DRAMSys::CommandExtension commandExt{command, DRAMSys::Channel(logicalChannel)};
    payload.set_extension<DRAMSys::CommandExtension>(&commandExt);
    target.delayAtEntry = sc_core::SC_ZERO_TIME;
    initiator.iSocket->b_transport(payload, delay);
    payload.clear_extension<DRAMSys::CommandExtension>();
}

struct BlockingDDR5Initiator : sc_core::sc_module
{
    tlm_utils::simple_initiator_socket<BlockingDDR5Initiator> iSocket;
    std::array<sc_core::sc_time, 2> writeDelays{};
    std::array<sc_core::sc_time, 2> readDelays{};
    std::array<sc_core::sc_time, 2> mrrDelays{};

    explicit BlockingDDR5Initiator(sc_core::sc_module_name const& name) :
        sc_core::sc_module(name)
    {
        SC_THREAD(run);
    }

private:
    void run()
    {
        constexpr std::array<uint64_t, 2> addresses{0, 1ULL << 33};
        std::array<uint64_t, 8> data{};
        for (std::size_t rank = 0; rank < addresses.size(); ++rank)
        {
            tlm::tlm_generic_payload write;
            write.set_command(tlm::TLM_WRITE_COMMAND);
            write.set_address(addresses[rank]);
            write.set_data_length(sizeof(data));
            write.set_data_ptr(reinterpret_cast<unsigned char*>(data.data()));
            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            iSocket->b_transport(write, delay);
            writeDelays[rank] = delay;

            tlm::tlm_generic_payload read;
            read.set_command(tlm::TLM_READ_COMMAND);
            read.set_address(addresses[rank]);
            read.set_data_length(sizeof(data));
            read.set_data_ptr(reinterpret_cast<unsigned char*>(data.data()));
            delay = sc_core::SC_ZERO_TIME;
            iSocket->b_transport(read, delay);
            readDelays[rank] = delay;

            tlm::tlm_generic_payload mrr;
            mrr.set_command(tlm::TLM_READ_COMMAND);
            mrr.set_address(addresses[rank]);
            mrr.set_data_length(sizeof(data));
            mrr.set_data_ptr(reinterpret_cast<unsigned char*>(data.data()));
            DRAMSys::CommandExtension mrrExt{DRAMSys::Command(DRAMSys::Command::MRR, 0),
                                              DRAMSys::Channel(0)};
            mrr.set_extension<DRAMSys::CommandExtension>(&mrrExt);
            delay = sc_core::SC_ZERO_TIME;
            iSocket->b_transport(mrr, delay);
            mrr.clear_extension<DRAMSys::CommandExtension>();
            mrrDelays[rank] = delay;
        }
        sc_core::sc_stop();
    }
};

struct Ddr5InitiatorRequest
{
    sc_core::sc_time startTime = sc_core::SC_ZERO_TIME;
    bool modeRegisterRead = false;
    bool write = false;
    uint64_t address = 0;
    uint8_t modeRegister = 0;
    std::array<unsigned char, 64> data{};
};

class Ddr5SequenceInitiator : public sc_core::sc_module
{
public:
    tlm_utils::simple_initiator_socket<Ddr5SequenceInitiator> iSocket;
    std::vector<sc_core::sc_time> responseTimes;
    bool completed = false;
    bool allOk = true;

    Ddr5SequenceInitiator(sc_core::sc_module_name const& name,
                          DRAMSys::MemoryManager& memoryManager,
                          bool pipelined = false) :
        sc_core::sc_module(name),
        peq("peq", this, &Ddr5SequenceInitiator::peqCallback),
        memoryManager(memoryManager),
        pipelined(pipelined)
    {
        iSocket.register_nb_transport_bw(this,
                                         &Ddr5SequenceInitiator::nb_transport_bw);
        SC_THREAD(run);
    }

    void append(Ddr5InitiatorRequest request)
    {
        requests.emplace_back(std::move(request));
    }

private:
    struct ActivePayload
    {
        tlm::tlm_generic_payload* payload = nullptr;
        std::unique_ptr<DRAMSys::CommandExtension> commandExt;
    };

    tlm_utils::peq_with_cb_and_phase<Ddr5SequenceInitiator> peq;
    DRAMSys::MemoryManager& memoryManager;
    bool pipelined;
    std::vector<Ddr5InitiatorRequest> requests;
    std::vector<ActivePayload> activePayloads;
    sc_core::sc_event responseEvent;

    void run()
    {
        for (const auto& request : requests)
        {
            while (sc_core::sc_time_stamp() < request.startTime)
                sc_core::wait(request.startTime - sc_core::sc_time_stamp(), responseEvent);

            tlm::tlm_generic_payload* newPayload = memoryManager.allocate(request.data.size());
            newPayload->acquire();
            newPayload->set_command(request.write ? tlm::TLM_WRITE_COMMAND : tlm::TLM_READ_COMMAND);
            newPayload->set_address(request.address);
            newPayload->set_data_length(request.data.size());
            newPayload->set_streaming_width(request.data.size());
            newPayload->set_byte_enable_ptr(nullptr);
            newPayload->set_dmi_allowed(false);
            newPayload->set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
            if (request.write)
                std::copy(request.data.begin(), request.data.end(), newPayload->get_data_ptr());

            ActivePayload active{newPayload, nullptr};
            if (request.modeRegisterRead)
            {
                active.commandExt = std::make_unique<DRAMSys::CommandExtension>(
                    DRAMSys::Command(DRAMSys::Command::MRR, request.modeRegister),
                    DRAMSys::Channel(0));
                newPayload->set_extension<DRAMSys::CommandExtension>(active.commandExt.get());
            }
            activePayloads.push_back(std::move(active));

            tlm::tlm_phase phase = tlm::BEGIN_REQ;
            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            const tlm::tlm_sync_enum sync = iSocket->nb_transport_fw(*newPayload, phase, delay);
            if (sync == tlm::TLM_UPDATED)
                peq.notify(*newPayload, phase, delay);
            else if (sync == tlm::TLM_COMPLETED)
                finishRequest(*newPayload);

            if (!pipelined)
                while (!activePayloads.empty())
                    sc_core::wait(responseEvent);
        }
        while (!activePayloads.empty())
            sc_core::wait(responseEvent);
        completed = true;
        sc_core::sc_stop();
    }

    void finishRequest(tlm::tlm_generic_payload& trans)
    {
        auto it = std::find_if(activePayloads.begin(), activePayloads.end(),
                               [&](const ActivePayload& active) {
                                   return active.payload == &trans;
                               });
        if (it == activePayloads.end())
        {
            allOk = false;
            return;
        }
        if (trans.is_response_error())
            allOk = false;
        trans.clear_extension<DRAMSys::CommandExtension>();
        it->commandExt.reset();
        trans.release();
        activePayloads.erase(it);
        responseTimes.push_back(sc_core::sc_time_stamp());
        responseEvent.notify();
    }

    tlm::tlm_sync_enum nb_transport_bw(tlm::tlm_generic_payload& trans,
                                       tlm::tlm_phase& phase,
                                       sc_core::sc_time& delay)
    {
        peq.notify(trans, phase, delay);
        return tlm::TLM_ACCEPTED;
    }

    void peqCallback(tlm::tlm_generic_payload& trans, const tlm::tlm_phase& phase)
    {
        if (phase == tlm::BEGIN_RESP)
        {
            tlm::tlm_phase fwPhase = tlm::END_RESP;
            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            iSocket->nb_transport_fw(trans, fwPhase, delay);
            finishRequest(trans);
        }
    }
};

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

void sendOverdueEcsCommand(const DRAMSys::MemSpecDDR5& memSpec,
                           const DRAMSys::McConfig& mcConfig,
                           const tlm::tlm_generic_payload& payload,
                           DRAMSys::Command command)
{
    redirectStdoutToStderr();
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    sc_core::sc_start(memSpec.tECSint + memSpec.tCK);
    checker.insert(command, payload, 0);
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

TEST(DDR5MemSpec, RcdDimmFieldsAndDefaults)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    EXPECT_EQ(static_cast<int>(memSpec.dimmType),
              static_cast<int>(DRAMSys::MemSpecDDR5::DimmType::UDIMM));
    EXPECT_EQ(static_cast<int>(memSpec.rcdCaMode),
              static_cast<int>(DRAMSys::MemSpecDDR5::RcdCaMode::DDR));
    EXPECT_EQ(memSpec.dimmsPerChannel, 1U);
    EXPECT_EQ(memSpec.ranksPerDIMM, 1U);
    ASSERT_EQ(memSpec.tRCDLatency.size(), 1U);
    EXPECT_EQ(memSpec.tRCDLatency[0], SC_ZERO_TIME);
    EXPECT_EQ(memSpec.tDBReadLatency, SC_ZERO_TIME);
    EXPECT_EQ(memSpec.tDBWriteLatency, SC_ZERO_TIME);
    EXPECT_EQ(memSpec.maxWriteDiesPerChannel, 0U);
    EXPECT_EQ(memSpec.maxRefreshDiesPerChannel, 0U);
    EXPECT_EQ(memSpec.maxWriteDiesPerDIMM, 0U);
    EXPECT_EQ(memSpec.maxRefreshDiesPerDIMM, 0U);
    EXPECT_EQ(memSpec.getDataBufferDelay(DRAMSys::Command::RD), SC_ZERO_TIME);
    EXPECT_EQ(memSpec.getDataBufferDelay(DRAMSys::Command::WR), SC_ZERO_TIME);

    auto twoRankVariant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(twoRankVariant.has_value());
    const auto& twoRankRaw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(twoRankVariant->getVariant());
    DRAMSys::MemSpecDDR5 twoRankSpec(twoRankRaw);
    EXPECT_EQ(twoRankSpec.ranksPerDIMM, 2U);
    EXPECT_EQ(twoRankSpec.maxWriteDiesPerChannel, 5U);
    EXPECT_EQ(twoRankSpec.maxRefreshDiesPerChannel, 5U);
    EXPECT_EQ(twoRankSpec.maxWriteDiesPerDIMM, 10U);
    EXPECT_EQ(twoRankSpec.maxRefreshDiesPerDIMM, 10U);
}

TEST(DDR5MemSpec, RcdDimmOverridesAndLrdimmDataBuffer)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());

    auto rdimm = raw;
    rdimm.memarchitecturespec.nbrOfRanks = 4;
    rdimm.memarchitecturespec.nbrOfDIMMRanks = 2;
    rdimm.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    rdimm.memarchitecturespec.nbrOfPhysicalRanks = 4;
    rdimm.memarchitecturespec.nbrOfLogicalRanks = 4;
    rdimm.memarchitecturespec.dimmType = "RDIMM";
    rdimm.memarchitecturespec.RCD_CAMode = "SDR1";
    rdimm.memarchitecturespec.maxWriteDiesPerChannel = 6;
    rdimm.memarchitecturespec.maxRefreshDiesPerChannel = 7;
    rdimm.memarchitecturespec.maxWriteDiesPerDIMM = 9;
    rdimm.memarchitecturespec.maxRefreshDiesPerDIMM = 12;
    rdimm.memtimingspec.RCD_LatencyAdder = {1, 3};
    DRAMSys::MemSpecDDR5 rdimmSpec(rdimm);

    EXPECT_EQ(static_cast<int>(rdimmSpec.dimmType),
              static_cast<int>(DRAMSys::MemSpecDDR5::DimmType::RDIMM));
    EXPECT_EQ(static_cast<int>(rdimmSpec.rcdCaMode),
              static_cast<int>(DRAMSys::MemSpecDDR5::RcdCaMode::SDR1));
    EXPECT_EQ(rdimmSpec.dimmsPerChannel, 2U);
    EXPECT_EQ(rdimmSpec.ranksPerDIMM, 2U);
    ASSERT_EQ(rdimmSpec.tRCDLatency.size(), 2U);
    EXPECT_EQ(rdimmSpec.tRCDLatency[0], rdimmSpec.tCK * 1.0);
    EXPECT_EQ(rdimmSpec.tRCDLatency[1], rdimmSpec.tCK * 3.0);
    EXPECT_EQ(rdimmSpec.tDBReadLatency, SC_ZERO_TIME);
    EXPECT_EQ(rdimmSpec.tDBWriteLatency, SC_ZERO_TIME);
    EXPECT_EQ(rdimmSpec.maxWriteDiesPerChannel, 6U);
    EXPECT_EQ(rdimmSpec.maxRefreshDiesPerChannel, 7U);
    EXPECT_EQ(rdimmSpec.maxWriteDiesPerDIMM, 9U);
    EXPECT_EQ(rdimmSpec.maxRefreshDiesPerDIMM, 12U);

    auto lrdimm = raw;
    lrdimm.memarchitecturespec.nbrOfRanks = 2;
    lrdimm.memarchitecturespec.nbrOfDIMMRanks = 2;
    lrdimm.memarchitecturespec.nbrOfDIMMsPerChannel = 1;
    lrdimm.memarchitecturespec.nbrOfPhysicalRanks = 2;
    lrdimm.memarchitecturespec.nbrOfLogicalRanks = 2;
    lrdimm.memarchitecturespec.dimmType = "LRDIMM";
    lrdimm.memarchitecturespec.RCD_CAMode = "SDR2";
    lrdimm.memtimingspec.RCD_LatencyAdder = {2};
    lrdimm.memtimingspec.DB_ReadLatency = 4;
    lrdimm.memtimingspec.DB_WriteLatency = 1;
    DRAMSys::MemSpecDDR5 lrdimmSpec(lrdimm);

    EXPECT_EQ(static_cast<int>(lrdimmSpec.dimmType),
              static_cast<int>(DRAMSys::MemSpecDDR5::DimmType::LRDIMM));
    EXPECT_EQ(static_cast<int>(lrdimmSpec.rcdCaMode),
              static_cast<int>(DRAMSys::MemSpecDDR5::RcdCaMode::SDR2));
    ASSERT_EQ(lrdimmSpec.tRCDLatency.size(), 1U);
    EXPECT_EQ(lrdimmSpec.tRCDLatency[0], lrdimmSpec.tCK * 2.0);
    EXPECT_EQ(lrdimmSpec.tDBReadLatency, lrdimmSpec.tCK * 4.0);
    EXPECT_EQ(lrdimmSpec.tDBWriteLatency, lrdimmSpec.tCK * 1.0);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::RD),
              lrdimmSpec.tDBReadLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::RDA),
              lrdimmSpec.tDBReadLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::MRR),
              lrdimmSpec.tDBReadLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::WR),
              lrdimmSpec.tDBWriteLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::MWR),
              lrdimmSpec.tDBWriteLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::WRA),
              lrdimmSpec.tDBWriteLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::MWRA),
              lrdimmSpec.tDBWriteLatency);
    EXPECT_EQ(lrdimmSpec.getDataBufferDelay(DRAMSys::Command::ACT), SC_ZERO_TIME);

    tlm::tlm_generic_payload payload;
    const auto readStrobe =
        lrdimmSpec.getIntervalOnDataStrobe(DRAMSys::Command::RD, payload);
    EXPECT_EQ(readStrobe.start, lrdimmSpec.tRL + lrdimmSpec.tDBReadLatency);
    EXPECT_EQ(readStrobe.end,
              lrdimmSpec.tRL + lrdimmSpec.tCK * 8.0 + lrdimmSpec.tDBReadLatency);
    const auto writeStrobe =
        lrdimmSpec.getIntervalOnDataStrobe(DRAMSys::Command::WR, payload);
    EXPECT_EQ(writeStrobe.start, lrdimmSpec.tWL + lrdimmSpec.tDBWriteLatency);
    EXPECT_EQ(writeStrobe.end,
              lrdimmSpec.tWL + lrdimmSpec.tCK * 8.0 + lrdimmSpec.tDBWriteLatency);
}

TEST(DDR5MemSpec, RcdCaModeCommandBusLengths)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    struct CaModeCase
    {
        const char* mode;
        double hostCycles;
        double qcaCycles;
        double setupCycles;
        double holdCycles;
        double intervalStartCycles;
        double intervalEndCycles;
    };
    const std::array<CaModeCase, 3> cases = {{
        {"DDR", 2.0, 2.0, 0.0, 0.0, 2.0, 4.0},
        {"SDR1", 4.0, 5.0, 1.0, 0.0, 1.0, 6.0},
        {"SDR2", 4.0, 5.0, 0.0, 1.0, 2.0, 7.0},
    }};
    for (const auto& caCase : cases)
    {
        auto tuned = raw;
        tuned.memarchitecturespec.dimmType = "RDIMM";
        tuned.memarchitecturespec.RCD_CAMode = caCase.mode;
        tuned.memtimingspec.RCD_LatencyAdder = {2};
        DRAMSys::MemSpecDDR5 memSpec(tuned);
        const sc_time hostLength = memSpec.tCK * caCase.hostCycles;
        const sc_time qcaLength = memSpec.tCK * caCase.qcaCycles;
        const sc_time setupTime = memSpec.tCK * caCase.setupCycles;
        const sc_time holdTime = memSpec.tCK * caCase.holdCycles;
        EXPECT_DOUBLE_EQ(memSpec.getCommandLengthInCycles(DRAMSys::Command::RD),
                         caCase.qcaCycles)
            << caCase.mode;
        EXPECT_EQ(memSpec.getCommandLength(DRAMSys::Command::RD), qcaLength)
            << caCase.mode;
        EXPECT_DOUBLE_EQ(memSpec.getHostCommandLengthInCycles(DRAMSys::Command::RD),
                         caCase.hostCycles)
            << caCase.mode;
        EXPECT_EQ(memSpec.getHostCommandLength(DRAMSys::Command::RD), hostLength)
            << caCase.mode;
        EXPECT_DOUBLE_EQ(memSpec.getQcaCommandLengthInCycles(DRAMSys::Command::RD),
                         caCase.qcaCycles)
            << caCase.mode;
        EXPECT_EQ(memSpec.getQcaCommandLength(DRAMSys::Command::RD), qcaLength)
            << caCase.mode;
        EXPECT_DOUBLE_EQ(memSpec.getQcaCommandSetupInCycles(), caCase.setupCycles)
            << caCase.mode;
        EXPECT_EQ(memSpec.getQcaCommandSetupTime(), setupTime) << caCase.mode;
        EXPECT_DOUBLE_EQ(memSpec.getQcaCommandHoldInCycles(), caCase.holdCycles)
            << caCase.mode;
        EXPECT_EQ(memSpec.getQcaCommandHoldTime(), holdTime) << caCase.mode;
        const auto interval =
            memSpec.getQcaCommandInterval(DRAMSys::Command::RD, 0);
        EXPECT_EQ(interval.start, memSpec.tCK * caCase.intervalStartCycles)
            << caCase.mode;
        EXPECT_EQ(interval.end, memSpec.tCK * caCase.intervalEndCycles)
            << caCase.mode;
        EXPECT_EQ(interval.end - interval.start, qcaLength) << caCase.mode;
    }
}

TEST(DDR5MemSpec, Sdr1SetupAndSdr2HoldDistinguishQcaTiming)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto makeSpec = [&](const char* mode)
    {
        auto tuned = raw;
        tuned.memarchitecturespec.dimmType = "RDIMM";
        tuned.memarchitecturespec.RCD_CAMode = mode;
        tuned.memtimingspec.RCD_LatencyAdder = {2};
        return DRAMSys::MemSpecDDR5(tuned);
    };
    const DRAMSys::MemSpecDDR5 sdr1 = makeSpec("SDR1");
    const DRAMSys::MemSpecDDR5 sdr2 = makeSpec("SDR2");

    EXPECT_EQ(sdr1.getHostCommandLength(DRAMSys::Command::RD),
              sdr2.getHostCommandLength(DRAMSys::Command::RD));
    EXPECT_EQ(sdr1.getQcaCommandLength(DRAMSys::Command::RD), sdr1.tCK * 5.0);
    EXPECT_EQ(sdr2.getQcaCommandLength(DRAMSys::Command::RD), sdr2.tCK * 5.0);
    EXPECT_NE(sdr1.getHostCommandLength(DRAMSys::Command::RD),
              sdr1.getQcaCommandLength(DRAMSys::Command::RD));
    EXPECT_NE(sdr2.getHostCommandLength(DRAMSys::Command::RD),
              sdr2.getQcaCommandLength(DRAMSys::Command::RD));

    EXPECT_EQ(sdr1.getQcaCommandSetupTime(), sdr1.tCK);
    EXPECT_EQ(sdr1.getQcaCommandHoldTime(), SC_ZERO_TIME);
    EXPECT_EQ(sdr2.getQcaCommandSetupTime(), SC_ZERO_TIME);
    EXPECT_EQ(sdr2.getQcaCommandHoldTime(), sdr2.tCK);

    const auto sdr1Interval =
        sdr1.getQcaCommandInterval(DRAMSys::Command::RD, 0);
    const auto sdr2Interval =
        sdr2.getQcaCommandInterval(DRAMSys::Command::RD, 0);
    EXPECT_EQ(sdr1Interval.start + sdr1.tCK, sdr2Interval.start);
    EXPECT_EQ(sdr1Interval.end + sdr1.tCK, sdr2Interval.end);
    EXPECT_EQ(sdr1Interval.end - sdr1Interval.start, sdr1.getQcaCommandLength(
                                                       DRAMSys::Command::RD));
    EXPECT_EQ(sdr2Interval.end - sdr2Interval.start, sdr2.getQcaCommandLength(
                                                       DRAMSys::Command::RD));
}

TEST(DDR5MemSpec, SdrQcaIntervalKeepsFullLengthAtZeroDelay)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    for (const char* mode : {"SDR1", "SDR2"})
    {
        auto tuned = raw;
        tuned.memarchitecturespec.dimmType = "RDIMM";
        tuned.memarchitecturespec.RCD_CAMode = mode;
        tuned.memtimingspec.RCD_LatencyAdder = {0};
        tuned.memtimingspec.PHY_CA_Latency = 0;
        DRAMSys::MemSpecDDR5 memSpec(tuned);
        const sc_time qcaLength = memSpec.getQcaCommandLength(DRAMSys::Command::RD);
        const auto interval =
            memSpec.getQcaCommandInterval(DRAMSys::Command::RD, 0);
        EXPECT_EQ(interval.start, SC_ZERO_TIME) << mode;
        EXPECT_EQ(interval.end, qcaLength) << mode;
        EXPECT_EQ(interval.end - interval.start, qcaLength) << mode;
        EXPECT_EQ(qcaLength, memSpec.tCK * 5.0) << mode;
    }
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
    const auto mrrStrobe = memSpec.getIntervalOnDataStrobe(DRAMSys::Command::MRR, payload);
    EXPECT_EQ(mrrStrobe.start, readStrobe.start);
    EXPECT_EQ(mrrStrobe.end, readStrobe.end);
}

TEST(DDR5MemSpec, PhyTimingFields)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    ASSERT_EQ(memSpec.tPHYCA.size(), 1U);
    ASSERT_EQ(memSpec.tPHYRead.size(), 1U);
    ASSERT_EQ(memSpec.tPHYWrite.size(), 1U);
    EXPECT_EQ(memSpec.tPHYCA[0], SC_ZERO_TIME);
    EXPECT_EQ(memSpec.tPHYRead[0], SC_ZERO_TIME);
    EXPECT_EQ(memSpec.tPHYWrite[0], SC_ZERO_TIME);
    EXPECT_EQ(memSpec.getPhyCommandDelay(0), SC_ZERO_TIME);
    EXPECT_EQ(memSpec.getPhyReadDelay(0), SC_ZERO_TIME);
    EXPECT_EQ(memSpec.getPhyWriteDelay(0), SC_ZERO_TIME);
    EXPECT_EQ(memSpec.tRPST, memSpec.tCK * 1.0);
    EXPECT_EQ(memSpec.tWPST, memSpec.tCK * 1.0);
    EXPECT_EQ(memSpec.tRDDQS, SC_ZERO_TIME);

    auto tuned = raw;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {2};
    tuned.memtimingspec.PHY_CA_Latency = 4;
    tuned.memtimingspec.PHY_Read_Latency = 10;
    tuned.memtimingspec.PHY_Write_Latency = 6;
    tuned.memtimingspec.RPST = 3;
    tuned.memtimingspec.WPST = 2;
    tuned.memtimingspec.RDDQS = 1;
    DRAMSys::MemSpecDDR5 tunedSpec(tuned);

    ASSERT_EQ(tunedSpec.tPHYCA.size(), 1U);
    ASSERT_EQ(tunedSpec.tPHYRead.size(), 1U);
    ASSERT_EQ(tunedSpec.tPHYWrite.size(), 1U);
    EXPECT_EQ(tunedSpec.tPHYCA[0], tunedSpec.tCK * 4.0);
    EXPECT_EQ(tunedSpec.tPHYRead[0], tunedSpec.tCK * 10.0);
    EXPECT_EQ(tunedSpec.tPHYWrite[0], tunedSpec.tCK * 6.0);
    EXPECT_EQ(tunedSpec.getPhyCommandDelay(0), tunedSpec.tCK * 4.0);
    EXPECT_EQ(tunedSpec.getPhyReadDelay(0), tunedSpec.tCK * 10.0);
    EXPECT_EQ(tunedSpec.getPhyWriteDelay(0), tunedSpec.tCK * 6.0);
    EXPECT_EQ(tunedSpec.tRPST, tunedSpec.tCK * 3.0);
    EXPECT_EQ(tunedSpec.tWPST, tunedSpec.tCK * 2.0);
    EXPECT_EQ(tunedSpec.tRDDQS, tunedSpec.tCK * 1.0);

    const sc_time tBurst = tunedSpec.tCK * 8.0;
    const sc_time rcdLatency = tunedSpec.tRCDLatency[0];
    const auto readInterval =
        tunedSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, 0);
    EXPECT_EQ(readInterval.start,
              tunedSpec.tPHYCA[0] + rcdLatency + tunedSpec.tRL + tunedSpec.tRDDQS +
                  tunedSpec.tDBReadLatency + tunedSpec.tPHYRead[0] - tunedSpec.tRPRE);
    EXPECT_EQ(readInterval.end,
              tunedSpec.tPHYCA[0] + rcdLatency + tunedSpec.tRL + tunedSpec.tRDDQS +
                  tunedSpec.tDBReadLatency + tunedSpec.tPHYRead[0] + tBurst + tunedSpec.tRPST);

    const auto writeInterval =
        tunedSpec.getHostDataStrobeInterval(DRAMSys::Command::WR, 0);
    EXPECT_EQ(writeInterval.start,
              tunedSpec.tPHYCA[0] + rcdLatency + tunedSpec.tWL +
                  tunedSpec.tDBWriteLatency - tunedSpec.tPHYWrite[0] - tunedSpec.tWPRE);
    EXPECT_EQ(writeInterval.end,
              tunedSpec.tPHYCA[0] + rcdLatency + tunedSpec.tWL +
                  tunedSpec.tDBWriteLatency - tunedSpec.tPHYWrite[0] + tBurst + tunedSpec.tWPST);
    const auto mrrInterval =
        tunedSpec.getHostDataStrobeInterval(DRAMSys::Command::MRR, 0);
    EXPECT_EQ(mrrInterval.start, readInterval.start);
    EXPECT_EQ(mrrInterval.end, readInterval.end);

    tlm::tlm_generic_payload payload;
    const auto readStrobe =
        tunedSpec.getIntervalOnDataStrobe(DRAMSys::Command::RD, payload);
    EXPECT_EQ(readStrobe.start, tunedSpec.tRL + tunedSpec.tDBReadLatency);
    EXPECT_EQ(readStrobe.end, tunedSpec.tRL + tunedSpec.tDBReadLatency + tBurst);
}

TEST(DDR5MemSpec, SignalIntegrityAndAnalogTrainingFields)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 defaults(raw);
    EXPECT_FALSE(defaults.signalIntegrityEnabled());
    EXPECT_FALSE(defaults.usesAnalogTraining());
    EXPECT_FALSE(
        defaults.evaluateSignalIntegrity(DRAMSys::MemSpecDDR5::PhyLinkType::CA).valid);

    auto tuned = raw;
    tuned.memtimingspec.PHY_DriveImpedance = 50.0;
    tuned.memtimingspec.PHY_Crosstalk = 0.1;
    tuned.memtimingspec.PHY_Jitter = 0.2;
    tuned.memtimingspec.PHY_MinEyeHeight = 0.4;
    tuned.memtimingspec.PHY_MinEyeWidth = 0.1;
    tuned.memtimingspec.PHY_AnalogTraining = 1;
    tuned.memimpedancespec.ca_termination = true;
    tuned.memimpedancespec.ca_R_eq = 50.0;
    tuned.memimpedancespec.ca_dyn_E = 1.2e-12;
    tuned.memimpedancespec.rdq_termination = true;
    tuned.memimpedancespec.rdq_R_eq = 50.0;
    tuned.memimpedancespec.rdq_dyn_E = 1.0e-12;
    tuned.memimpedancespec.rdqs_termination = true;
    tuned.memimpedancespec.rdqs_R_eq = 50.0;
    tuned.memimpedancespec.rdqs_dyn_E = 2.0e-12;
    tuned.memimpedancespec.wdq_termination = true;
    tuned.memimpedancespec.wdq_R_eq = 50.0;
    tuned.memimpedancespec.wdq_dyn_E = 3.0e-12;
    tuned.memimpedancespec.wdqs_termination = true;
    tuned.memimpedancespec.wdqs_R_eq = 50.0;
    tuned.memimpedancespec.wdqs_dyn_E = 4.0e-12;
    DRAMSys::MemSpecDDR5 memSpec(tuned);

    EXPECT_TRUE(memSpec.signalIntegrityEnabled());
    EXPECT_TRUE(memSpec.usesAnalogTraining());
    const double vddq = tuned.mempowerspec.vddq;
    const double tCKSeconds = memSpec.tCK.to_seconds();
    const double bitTime =
        tCKSeconds / static_cast<double>(tuned.memarchitecturespec.dataRate);
    const double expectedEyeHeight = vddq * 0.5 * (1.0 - 0.1);
    const double expectedEyeWidth = bitTime - tCKSeconds * 0.2;

    const auto ca = memSpec.evaluateSignalIntegrity(DRAMSys::MemSpecDDR5::PhyLinkType::CA);
    EXPECT_TRUE(ca.valid);
    EXPECT_NEAR(ca.eyeHeightVolts, expectedEyeHeight, 1e-12);
    EXPECT_NEAR(ca.eyeHeightMarginVolts, expectedEyeHeight - 0.4, 1e-12);
    EXPECT_NEAR(ca.eyeWidthSeconds, expectedEyeWidth, 1e-15);
    EXPECT_NEAR(ca.eyeWidthMarginSeconds, expectedEyeWidth - tCKSeconds * 0.1, 1e-15);
    EXPECT_NEAR(ca.dynamicCurrentAmps, 1.2e-12 / (vddq * bitTime), 1e-12);

    const auto read = memSpec.evaluateSignalIntegrity(DRAMSys::MemSpecDDR5::PhyLinkType::Read);
    EXPECT_TRUE(read.valid);
    EXPECT_NEAR(read.eyeHeightVolts, expectedEyeHeight, 1e-12);
    EXPECT_NEAR(read.dynamicCurrentAmps, (1.0e-12 + 2.0e-12) / (vddq * bitTime), 1e-12);

    const auto write = memSpec.evaluateSignalIntegrity(DRAMSys::MemSpecDDR5::PhyLinkType::Write);
    EXPECT_TRUE(write.valid);
    EXPECT_NEAR(write.eyeHeightVolts, expectedEyeHeight, 1e-12);
    EXPECT_NEAR(write.dynamicCurrentAmps, (3.0e-12 + 4.0e-12) / (vddq * bitTime), 1e-12);

    auto unterminated = tuned;
    unterminated.memimpedancespec.ca_termination = false;
    DRAMSys::MemSpecDDR5 unterminatedSpec(unterminated);
    const auto unterminatedCa =
        unterminatedSpec.evaluateSignalIntegrity(DRAMSys::MemSpecDDR5::PhyLinkType::CA);
    EXPECT_NEAR(unterminatedCa.eyeHeightVolts, vddq * (1.0 - 0.1), 1e-12);

    const auto& training = memSpec.getAnalogTrainingCommands();
    ASSERT_EQ(training.size(), 10U);
    EXPECT_EQ(static_cast<uint8_t>(training[0]), static_cast<uint8_t>(DRAMSys::Command::MPC));
    EXPECT_EQ(training[0].getOpcode(), DRAMSys::Command::MPC_CSTMX);
    EXPECT_EQ(training[1].getOpcode(), DRAMSys::Command::MPC_CSTMN);
    EXPECT_EQ(training[2].getOpcode(), DRAMSys::Command::MPC_CATM);
    EXPECT_EQ(training[3].getOpcode(), DRAMSys::Command::MPC_DQSOSCSP);
    EXPECT_EQ(training[4].getOpcode(), DRAMSys::Command::MPC_DQSOSCST);
    EXPECT_EQ(static_cast<uint8_t>(training[5]),
              static_cast<uint8_t>(DRAMSys::Command::VREFCA));
    EXPECT_EQ(static_cast<uint8_t>(training[6]),
              static_cast<uint8_t>(DRAMSys::Command::VREFCS));
    EXPECT_EQ(static_cast<uint8_t>(training[7]), static_cast<uint8_t>(DRAMSys::Command::MRW));
    EXPECT_EQ(training[7].getOpcode(), 0x70);
    EXPECT_EQ(training[8].getOpcode(), DRAMSys::Command::MPC_ZQCST);
    EXPECT_EQ(training[9].getOpcode(), DRAMSys::Command::MPC_ZQCLH);
}

TEST(DDR5MemSpec, PhyHostIntervalIncludesRcdAndDataBufferDelay)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());

    auto lrdimm = raw;
    lrdimm.memarchitecturespec.nbrOfRanks = 2;
    lrdimm.memarchitecturespec.nbrOfDIMMRanks = 2;
    lrdimm.memarchitecturespec.nbrOfDIMMsPerChannel = 1;
    lrdimm.memarchitecturespec.nbrOfPhysicalRanks = 2;
    lrdimm.memarchitecturespec.nbrOfLogicalRanks = 2;
    lrdimm.memarchitecturespec.dimmType = "LRDIMM";
    lrdimm.memarchitecturespec.RCD_CAMode = "SDR2";
    lrdimm.memtimingspec.RCD_LatencyAdder = {2};
    lrdimm.memtimingspec.DB_ReadLatency = 4;
    lrdimm.memtimingspec.DB_WriteLatency = 1;
    lrdimm.memtimingspec.PHY_CA_Latency = 3;
    lrdimm.memtimingspec.PHY_Read_Latency = 7;
    lrdimm.memtimingspec.PHY_Write_Latency = 5;
    DRAMSys::MemSpecDDR5 memSpec(lrdimm);

    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time rcdLatency = memSpec.tRCDLatency[0];
    const auto readInterval =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::RDA, 0);
    EXPECT_EQ(readInterval.start,
              memSpec.tPHYCA[0] + rcdLatency + memSpec.tRL + memSpec.tRDDQS +
                  memSpec.tDBReadLatency + memSpec.tPHYRead[0] - memSpec.tRPRE);
    EXPECT_EQ(readInterval.end,
              memSpec.tPHYCA[0] + rcdLatency + memSpec.tRL + memSpec.tRDDQS +
                  memSpec.tDBReadLatency + memSpec.tPHYRead[0] + tBurst + memSpec.tRPST);
    const auto mrrInterval =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::MRR, 0);
    EXPECT_EQ(mrrInterval.start, readInterval.start);
    EXPECT_EQ(mrrInterval.end, readInterval.end);
    const auto writeInterval =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::MWRA, 0);
    EXPECT_EQ(writeInterval.start,
              memSpec.tPHYCA[0] + rcdLatency + memSpec.tWL + memSpec.tDBWriteLatency -
                  memSpec.tPHYWrite[0] - memSpec.tWPRE);
    EXPECT_EQ(writeInterval.end,
              memSpec.tPHYCA[0] + rcdLatency + memSpec.tWL + memSpec.tDBWriteLatency -
                  memSpec.tPHYWrite[0] + tBurst + memSpec.tWPST);
}

TEST(DDR5MemSpec, PhyPerDimmTimingFields)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());

    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 1;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memarchitecturespec.RCD_CAMode = "SDR1";
    tuned.memtimingspec.RCD_LatencyAdder = {2, 0};
    tuned.memtimingspec.PHY_CA_Latency = 9;
    tuned.memtimingspec.PHY_Read_Latency = 11;
    tuned.memtimingspec.PHY_Write_Latency = 7;
    tuned.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{4, 2};
    tuned.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 3};
    tuned.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{6, 2};
    DRAMSys::MemSpecDDR5 memSpec(tuned);

    ASSERT_EQ(memSpec.tPHYCA.size(), 2U);
    ASSERT_EQ(memSpec.tPHYRead.size(), 2U);
    ASSERT_EQ(memSpec.tPHYWrite.size(), 2U);
    EXPECT_EQ(memSpec.tPHYCA[0], memSpec.tCK * 4.0);
    EXPECT_EQ(memSpec.tPHYCA[1], memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.tPHYRead[0], memSpec.tCK * 10.0);
    EXPECT_EQ(memSpec.tPHYRead[1], memSpec.tCK * 3.0);
    EXPECT_EQ(memSpec.tPHYWrite[0], memSpec.tCK * 6.0);
    EXPECT_EQ(memSpec.tPHYWrite[1], memSpec.tCK * 2.0);
    EXPECT_EQ(memSpec.getPhyCommandDelay(0), memSpec.tPHYCA[0]);
    EXPECT_EQ(memSpec.getPhyCommandDelay(1), memSpec.tPHYCA[1]);
    EXPECT_EQ(memSpec.getPhyReadDelay(0), memSpec.tPHYRead[0]);
    EXPECT_EQ(memSpec.getPhyReadDelay(1), memSpec.tPHYRead[1]);
    EXPECT_EQ(memSpec.getPhyWriteDelay(0), memSpec.tPHYWrite[0]);
    EXPECT_EQ(memSpec.getPhyWriteDelay(1), memSpec.tPHYWrite[1]);

    const sc_time tBurst = memSpec.tCK * 8.0;
    for (const std::size_t dimm : {0U, 1U})
    {
        const auto readInterval =
            memSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, dimm);
        const sc_time readStart = memSpec.tPHYCA[dimm] + memSpec.tRCDLatency[dimm] +
                                  memSpec.tRL + memSpec.tRDDQS + memSpec.tDBReadLatency +
                                  memSpec.tPHYRead[dimm];
        EXPECT_EQ(readInterval.start, readStart - memSpec.tRPRE) << dimm;
        EXPECT_EQ(readInterval.end,
                  readStart + tBurst + memSpec.tRPST) << dimm;
        const auto mrrInterval =
            memSpec.getHostDataStrobeInterval(DRAMSys::Command::MRR, dimm);
        EXPECT_EQ(mrrInterval.start, readInterval.start) << dimm;
        EXPECT_EQ(mrrInterval.end, readInterval.end) << dimm;
        const auto writeInterval =
            memSpec.getHostDataStrobeInterval(DRAMSys::Command::WR, dimm);
        const sc_time writeLaunch = memSpec.tPHYCA[dimm] + memSpec.tRCDLatency[dimm] +
                                    memSpec.tWL + memSpec.tDBWriteLatency -
                                    memSpec.tPHYWrite[dimm];
        EXPECT_EQ(writeInterval.start, writeLaunch - memSpec.tWPRE) << dimm;
        EXPECT_EQ(writeInterval.end,
                  writeLaunch + tBurst + memSpec.tWPST) << dimm;
        const auto qcaInterval =
            memSpec.getQcaCommandInterval(DRAMSys::Command::RD, dimm);
        const sc_time commandTime = memSpec.tPHYCA[dimm] + memSpec.tRCDLatency[dimm];
        EXPECT_EQ(qcaInterval.start, commandTime - memSpec.getQcaCommandSetupTime())
            << dimm;
        EXPECT_EQ(qcaInterval.end - qcaInterval.start,
                  memSpec.getQcaCommandLength(DRAMSys::Command::RD))
            << dimm;
    }

    auto fallback = raw;
    fallback.memarchitecturespec.nbrOfRanks = 2;
    fallback.memarchitecturespec.nbrOfDIMMRanks = 1;
    fallback.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    fallback.memarchitecturespec.nbrOfPhysicalRanks = 2;
    fallback.memarchitecturespec.nbrOfLogicalRanks = 2;
    fallback.memarchitecturespec.dimmType = "RDIMM";
    fallback.memtimingspec.RCD_LatencyAdder = {0, 0};
    fallback.memtimingspec.PHY_CA_Latency = 9;
    fallback.memtimingspec.PHY_Read_Latency = 11;
    fallback.memtimingspec.PHY_Write_Latency = 7;
    DRAMSys::MemSpecDDR5 fallbackSpec(fallback);
    ASSERT_EQ(fallbackSpec.tPHYCA.size(), 2U);
    for (const std::size_t dimm : {0U, 1U})
    {
        EXPECT_EQ(fallbackSpec.tPHYCA[dimm], fallbackSpec.tCK * 9.0);
        EXPECT_EQ(fallbackSpec.tPHYRead[dimm], fallbackSpec.tCK * 11.0);
        EXPECT_EQ(fallbackSpec.tPHYWrite[dimm], fallbackSpec.tCK * 7.0);
    }

    json_t timingJson = raw.memtimingspec;
    timingJson["PHY_CA_Latency_PerDIMM"] = std::vector<uint64_t>{4, 2};
    timingJson["PHY_Read_Latency_PerDIMM"] = std::vector<uint64_t>{10, 3};
    timingJson["PHY_Write_Latency_PerDIMM"] = std::vector<uint64_t>{6, 2};
    const auto parsedTiming =
        timingJson.get<DRAMUtils::MemSpec::MemTimingSpecTypeDDR5>();
    ASSERT_TRUE(parsedTiming.PHY_CA_Latency_PerDIMM.has_value());
    ASSERT_TRUE(parsedTiming.PHY_Read_Latency_PerDIMM.has_value());
    ASSERT_TRUE(parsedTiming.PHY_Write_Latency_PerDIMM.has_value());
    EXPECT_EQ(parsedTiming.PHY_CA_Latency_PerDIMM,
              (std::vector<uint64_t>{4, 2}));
    EXPECT_EQ(parsedTiming.PHY_Read_Latency_PerDIMM,
              (std::vector<uint64_t>{10, 3}));
    EXPECT_EQ(parsedTiming.PHY_Write_Latency_PerDIMM,
              (std::vector<uint64_t>{6, 2}));

    json_t missingJson = timingJson;
    missingJson.erase("PHY_Read_Latency_PerDIMM");
    const auto parsedMissing =
        missingJson.get<DRAMUtils::MemSpec::MemTimingSpecTypeDDR5>();
    EXPECT_FALSE(parsedMissing.PHY_Read_Latency_PerDIMM.has_value());
}

TEST(DDR5MemSpec, OnDieEccTimingFields)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    EXPECT_EQ(memSpec.tECSc, memSpec.tCK * 264.0);
    EXPECT_EQ(memSpec.tECSint, memSpec.tCK * 1545600.0);
    const sc_time internalSequence =
        memSpec.tMPC_Delay + memSpec.tRCD + memSpec.tWL + memSpec.tWR + memSpec.tRP;
    EXPECT_LT(internalSequence, memSpec.tECSc);
    EXPECT_EQ(memSpec.getEcsOperationTime(), memSpec.tECSc);

    tlm::tlm_generic_payload payload;
    const DRAMSys::Command mpcEcs(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ECS);
    EXPECT_EQ(memSpec.getExecutionTime(mpcEcs, payload), memSpec.tECSc);

    auto tuned = raw;
    tuned.memtimingspec.ECSc = 100;
    DRAMSys::MemSpecDDR5 tunedSpec(tuned);
    const sc_time tunedSequence = tunedSpec.tMPC_Delay + tunedSpec.tRCD +
                                  tunedSpec.tWL + tunedSpec.tWR + tunedSpec.tRP;
    EXPECT_EQ(tunedSpec.tECSc, tunedSpec.tCK * 100.0);
    EXPECT_EQ(tunedSpec.getEcsOperationTime(), tunedSequence);
    EXPECT_EQ(tunedSpec.getExecutionTime(mpcEcs, payload), tunedSequence);
}

TEST(DDR5MemSpec, ModeCommandClassification)
{
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CSTMN));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_ZQCST));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_ZQCLH));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_SET1N));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CONFIGTDLLK_FIRST));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_CSGEARDOWN));
    EXPECT_TRUE(DRAMSys::Command::isSupportedMpcOpcode(DRAMSys::Command::MPC_ECS));
    EXPECT_FALSE(DRAMSys::Command::isSupportedMpcOpcode(0x0D));
    EXPECT_FALSE(DRAMSys::Command::isSupportedMpcOpcode(0x90));

    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CSTMN));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CSTMX));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_CATM));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_DLL_RESET));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_REFRTTAP));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_PDAENPE));
    EXPECT_TRUE(DRAMSys::Command::mpcRequiresAllBanksIdle(DRAMSys::Command::MPC_ECS));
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

TEST(DDR5Checker, RcdLatencyAppliesToHostAndDramTiming)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 4;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 4;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 4;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {2, 0};
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time rcdDimm0 = memSpec.tCK * 2.0;
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time crossRankDelay = tBurst + memSpec.tRTRS;

    tlm::tlm_generic_payload dimm0Rank0;
    setPayloadRankBank(dimm0Rank0, 0, 0);
    tlm::tlm_generic_payload dimm0Rank1;
    setPayloadRankBank(dimm0Rank1, 1, 0);
    tlm::tlm_generic_payload dimm1Rank0;
    setPayloadRankBank(dimm1Rank0, 2, 0);

    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::RD, dimm0Rank0, 0);
    // A command takes 2 nCK to reach DIMM 0. Constraints stay in DRAM time,
    // and the host time for each DIMM removes that DIMM's RCD latency.
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm0Rank0, 0),
              memSpec.tCCD_L);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm0Rank1, 0),
              crossRankDelay);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm1Rank0, 0),
              rcdDimm0 + crossRankDelay);
}

TEST(DDR5Checker, LrdimmDataBufferDelayLeavesDramTimingUnchanged)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
    tuned.memarchitecturespec.dimmType = "LRDIMM";
    tuned.memarchitecturespec.RCD_CAMode = "SDR2";
    tuned.memtimingspec.RCD_LatencyAdder = {1};
    tuned.memtimingspec.DB_ReadLatency = 4;
    tuned.memtimingspec.DB_WriteLatency = 2;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tRDWR =
        (((memSpec.tRL + memSpec.tCK * 8.0) + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE;

    tlm::tlm_generic_payload payload;
    setPayloadRankBank(payload, 0, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    EXPECT_EQ(checker.getDataBufferDelay(DRAMSys::Command::RD), memSpec.tDBReadLatency);
    EXPECT_EQ(checker.getDataBufferDelay(DRAMSys::Command::MRR), memSpec.tDBReadLatency);
    EXPECT_EQ(checker.getDataBufferDelay(DRAMSys::Command::WR), memSpec.tDBWriteLatency);
    EXPECT_EQ(checker.getDataBufferDelay(DRAMSys::Command::MWRA), memSpec.tDBWriteLatency);
    EXPECT_EQ(checker.getDataBufferDelay(DRAMSys::Command::ACT), SC_ZERO_TIME);

    checker.insert(DRAMSys::Command::RD, payload, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
              memSpec.tCCD_L);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0), tRDWR);
}

TEST(DDR5Checker, RcdCaModeTimesHostAndQcaCommandBuses)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    struct CaModeCase
    {
        const char* mode;
        double hostCycles;
        double qcaCycles;
        double setupCycles;
        double holdCycles;
    };
    const std::array<CaModeCase, 3> cases = {{
        {"DDR", 2.0, 2.0, 0.0, 0.0},
        {"SDR1", 4.0, 5.0, 1.0, 0.0},
        {"SDR2", 4.0, 5.0, 0.0, 1.0},
    }};
    for (const auto& caCase : cases)
    {
        auto tuned = raw;
        tuned.memarchitecturespec.nbrOfRanks = 4;
        tuned.memarchitecturespec.nbrOfDIMMRanks = 2;
        tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
        tuned.memarchitecturespec.nbrOfPhysicalRanks = 4;
        tuned.memarchitecturespec.nbrOfLogicalRanks = 4;
        tuned.memarchitecturespec.dimmType = "RDIMM";
        tuned.memarchitecturespec.RCD_CAMode = caCase.mode;
        tuned.memtimingspec.RCD_LatencyAdder = {2, 0};
        DRAMSys::MemSpecDDR5 memSpec(tuned);
        const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
        const sc_time hostLength = memSpec.tCK * caCase.hostCycles;
        const sc_time qcaLength = memSpec.tCK * caCase.qcaCycles;

        tlm::tlm_generic_payload dimm0Rank0;
        setPayloadRankBank(dimm0Rank0, 0, 0);
        tlm::tlm_generic_payload dimm0Rank1;
        setPayloadRankBank(dimm0Rank1, 1, 0);
        tlm::tlm_generic_payload dimm1Rank0;
        setPayloadRankBank(dimm1Rank0, 2, 0);
        tlm::tlm_generic_payload dimm1Rank1;
        setPayloadRankBank(dimm1Rank1, 3, 0);

        {
            DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
            EXPECT_EQ(checker.getHostCommandLength(DRAMSys::Command::RD), hostLength)
                << caCase.mode;
            EXPECT_EQ(checker.getQcaCommandLength(DRAMSys::Command::RD), qcaLength)
                << caCase.mode;
            EXPECT_EQ(checker.getQcaCommandSetupTime(),
                      memSpec.tCK * caCase.setupCycles)
                << caCase.mode;
            EXPECT_EQ(checker.getQcaCommandHoldTime(),
                      memSpec.tCK * caCase.holdCycles)
                << caCase.mode;
            checker.insert(DRAMSys::Command::REFSB, dimm0Rank0, 0);
            EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT,
                                                       dimm0Rank1,
                                                       0),
                      qcaLength)
                << caCase.mode;
        }
        {
            DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
            checker.insert(DRAMSys::Command::REFSB, dimm0Rank0, 0);
            // Each DIMM has its own QCA bus, so another DIMM waits only for
            // the shared host command bus.
            EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT,
                                                       dimm1Rank0,
                                                       0),
                      hostLength)
                << caCase.mode;
        }
        {
            DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
            checker.insert(DRAMSys::Command::REFSB, dimm1Rank0, 0);
            // The shared host command bus still holds DIMM 0 for one full
            // host command length after a DIMM 1 command.
            EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT,
                                                       dimm0Rank0,
                                                       0),
                      hostLength)
                << caCase.mode;
            EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT,
                                                       dimm1Rank1,
                                                       0),
                      qcaLength)
                << caCase.mode;
        }
    }
}

TEST(DDR5Checker, PhyCommandDelayPreservesSpacing)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.PHY_CA_Latency = 5;
    tuned.memtimingspec.PHY_Read_Latency = 8;
    tuned.memtimingspec.PHY_Write_Latency = 4;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);

    EXPECT_EQ(checker.getPhyCommandDelay(0), memSpec.tCK * 5.0);
    EXPECT_EQ(checker.getPhyReadDelay(0), memSpec.tCK * 8.0);
    EXPECT_EQ(checker.getPhyWriteDelay(0), memSpec.tCK * 4.0);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    checker.insert(DRAMSys::Command::ACT, payload, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, payload, 0),
              memSpec.tRCD);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::PREPB, payload, 0),
              memSpec.tRAS);
}

TEST(DDR5Checker, PhyCommandDelayWithRcdKeepsCommandSpacing)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 4;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 4;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 4;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {2, 0};
    tuned.memtimingspec.PHY_CA_Latency = 5;
    tuned.memtimingspec.PHY_Read_Latency = 8;
    tuned.memtimingspec.PHY_Write_Latency = 4;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time rcdDimm0 = memSpec.tCK * 2.0;
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time crossRankDelay = tBurst + memSpec.tRTRS;

    tlm::tlm_generic_payload dimm0Rank0;
    setPayloadRankBank(dimm0Rank0, 0, 0);
    tlm::tlm_generic_payload dimm0Rank1;
    setPayloadRankBank(dimm0Rank1, 1, 0);
    tlm::tlm_generic_payload dimm1Rank0;
    setPayloadRankBank(dimm1Rank0, 2, 0);

    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::RD, dimm0Rank0, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm0Rank0, 0),
              memSpec.tCCD_L);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm0Rank1, 0),
              crossRankDelay);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm1Rank0, 0),
              rcdDimm0 + crossRankDelay);
}

TEST(DDR5Checker, PhyReadToWriteHostBusConstraint)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.PHY_CA_Latency = 4;
    tuned.memtimingspec.PHY_Read_Latency = 10;
    tuned.memtimingspec.PHY_Write_Latency = 4;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time dramConstraint =
        (((memSpec.tRL + tBurst) + memSpec.tCK) - memSpec.tWL) + memSpec.tWPRE;
    const sc_time hostConstraint =
        memSpec.tRL + memSpec.tPHYRead[0] + tBurst + memSpec.tRPST - memSpec.tWL +
        memSpec.tPHYWrite[0] + memSpec.tWPRE;
    ASSERT_GT(hostConstraint, dramConstraint);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::RD, payload, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 0),
              hostConstraint);
}

TEST(DDR5Checker, PerDimmPhyReadSkewChecksSameDirectionWindows)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 1;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {0, 0};
    tuned.memtimingspec.PHY_CA_Latency = 0;
    tuned.memtimingspec.PHY_Read_Latency = 0;
    tuned.memtimingspec.PHY_Write_Latency = 0;
    tuned.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 0};
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time crossRankDelay = memSpec.tCK * 8.0 + memSpec.tRTRS;
    const auto firstWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, 0);
    const auto secondWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, 1);
    const sc_time expectedHost = firstWindow.end - secondWindow.start;
    ASSERT_GT(expectedHost, crossRankDelay);

    tlm::tlm_generic_payload dimm0Rank0;
    setPayloadRankBank(dimm0Rank0, 0, 0);
    tlm::tlm_generic_payload dimm1Rank0;
    setPayloadRankBank(dimm1Rank0, 1, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::RD, dimm0Rank0, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm1Rank0, 0),
              expectedHost);

    tuned.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 10};
    DRAMSys::MemSpecDDR5 equalSpec(tuned);
    const DRAMSys::McConfig equalMcConfig(defaultMcConfig(), equalSpec.tCK);
    DRAMSys::CheckerDDR5 equalChecker(equalSpec, equalMcConfig);
    equalChecker.insert(DRAMSys::Command::RD, dimm0Rank0, 0);
    EXPECT_EQ(equalChecker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm1Rank0, 0),
              crossRankDelay);
}

TEST(DDR5Checker, MrrUsesHostReadWindow)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 1;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {0, 0};
    tuned.memtimingspec.PHY_CA_Latency = 0;
    tuned.memtimingspec.PHY_Read_Latency = 0;
    tuned.memtimingspec.PHY_Write_Latency = 0;
    tuned.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 0};
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const auto firstWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::MRR, 0);
    const auto secondWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, 1);
    const sc_time expectedHost = firstWindow.end - secondWindow.start;
    ASSERT_GT(expectedHost, SC_ZERO_TIME);

    tlm::tlm_generic_payload dimm0Rank0;
    setPayloadRankBank(dimm0Rank0, 0, 0);
    tlm::tlm_generic_payload dimm1Rank0;
    setPayloadRankBank(dimm1Rank0, 1, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::MRR, dimm0Rank0, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MRR, dimm1Rank0, 0),
              expectedHost);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::RD, dimm1Rank0, 0),
              expectedHost);

    DRAMSys::CheckerDDR5 rdChecker(memSpec, mcConfig);
    rdChecker.insert(DRAMSys::Command::RD, dimm0Rank0, 0);
    EXPECT_EQ(rdChecker.timeToSatisfyConstraints(DRAMSys::Command::MRR, dimm1Rank0, 0),
              expectedHost);
}

TEST(DDR5Checker, PerDimmPhyWriteSkewChecksSameDirectionWindows)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfRanks = 2;
    tuned.memarchitecturespec.nbrOfDIMMRanks = 1;
    tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
    tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memtimingspec.RCD_LatencyAdder = {0, 0};
    tuned.memtimingspec.PHY_CA_Latency = 0;
    tuned.memtimingspec.PHY_Read_Latency = 0;
    tuned.memtimingspec.PHY_Write_Latency = 0;
    tuned.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{0, 10};
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const sc_time crossRankDelay = memSpec.tCK * 8.0 + memSpec.tRTRS;
    const auto firstWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::WR, 0);
    const auto secondWindow =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::WR, 1);
    const sc_time expectedHost = firstWindow.end - secondWindow.start;
    ASSERT_GT(expectedHost, crossRankDelay);

    tlm::tlm_generic_payload dimm0Rank0;
    setPayloadRankBank(dimm0Rank0, 0, 0);
    tlm::tlm_generic_payload dimm1Rank0;
    setPayloadRankBank(dimm1Rank0, 1, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::WR, dimm0Rank0, 0);
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, dimm1Rank0, 0),
              expectedHost);
}

TEST(DDR5Checker, ModuleWriteDieLimitAcrossSubchannels)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memarchitecturespec.nbrOfChannels = 2;
    tuned.memarchitecturespec.dimmType = "RDIMM";
    tuned.memarchitecturespec.maxWriteDiesPerDIMM = 7;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    EXPECT_EQ(memSpec.maxWriteDiesPerChannel, 0U);
    EXPECT_EQ(memSpec.maxWriteDiesPerDIMM, 7U);

    tlm::tlm_generic_payload payload;
    setPayloadRankBank(payload, 0, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::WR, payload, 0);
    // Two 4-die write bursts on the two subchannels exceed the 7-die DIMM limit.
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 1),
              memSpec.tCK * 8.0);

    auto allowed = tuned;
    allowed.memarchitecturespec.maxWriteDiesPerDIMM = 8;
    DRAMSys::MemSpecDDR5 allowedSpec(allowed);
    const DRAMSys::McConfig allowedConfig(defaultMcConfig(), allowedSpec.tCK);
    DRAMSys::CheckerDDR5 allowedChecker(allowedSpec, allowedConfig);
    allowedChecker.insert(DRAMSys::Command::WR, payload, 0);
    EXPECT_EQ(allowedChecker.timeToSatisfyConstraints(DRAMSys::Command::WR, payload, 1),
              SC_ZERO_TIME);
}

TEST(DDR5Checker, ModuleRefreshDieLimits)
{
    auto variant = parseDDR5MemSpec(kTwoRankMemSpecPath);
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    EXPECT_EQ(memSpec.maxRefreshDiesPerChannel, 5U);
    EXPECT_EQ(memSpec.maxRefreshDiesPerDIMM, 10U);

    tlm::tlm_generic_payload rank0Bank0;
    setPayloadRankBank(rank0Bank0, 0, 0);
    tlm::tlm_generic_payload rank1Bank0;
    setPayloadRankBank(rank1Bank0, 1, 0);
    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::REFAB, rank0Bank0, 0);
    // Same-rank timing does not constrain rank 1; the channel die limit does.
    EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::REFAB, rank1Bank0, 0),
              memSpec.tRFC);

    auto crossChannel = raw;
    crossChannel.memarchitecturespec.nbrOfChannels = 2;
    crossChannel.memarchitecturespec.nbrOfRanks = 1;
    crossChannel.memarchitecturespec.nbrOfDIMMRanks = 1;
    crossChannel.memarchitecturespec.nbrOfDIMMsPerChannel = 1;
    crossChannel.memarchitecturespec.nbrOfPhysicalRanks = 1;
    crossChannel.memarchitecturespec.nbrOfLogicalRanks = 1;
    crossChannel.memarchitecturespec.dimmType = "RDIMM";
    crossChannel.memtimingspec.RCD_LatencyAdder = {0};
    crossChannel.memarchitecturespec.maxRefreshDiesPerChannel = 0;
    crossChannel.memarchitecturespec.maxRefreshDiesPerDIMM = 5;
    DRAMSys::MemSpecDDR5 crossSpec(crossChannel);
    const DRAMSys::McConfig crossConfig(defaultMcConfig(), crossSpec.tCK);
    DRAMSys::CheckerDDR5 crossChecker(crossSpec, crossConfig);
    crossChecker.insert(DRAMSys::Command::REFAB, rank0Bank0, 0);
    // The two channels share one DIMM, so the DIMM limit blocks the second refresh.
    EXPECT_EQ(crossChecker.timeToSatisfyConstraints(DRAMSys::Command::REFAB,
                                                    rank0Bank0,
                                                    1),
              crossSpec.tRFC);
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

    auto zeroEcsc = raw;
    zeroEcsc.memtimingspec.ECSc = 0;
    EXPECT_DEATH(constructMemSpec(zeroEcsc), "ECSc and ECSint must be nonzero");

    auto zeroEcsint = raw;
    zeroEcsint.memtimingspec.ECSint = 0;
    EXPECT_DEATH(constructMemSpec(zeroEcsint), "ECSc and ECSint must be nonzero");
}

TEST_F(DDR5DeathTest, InvalidRcdAndDimmConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());

    auto badDimmType = raw;
    badDimmType.memarchitecturespec.dimmType = "SODIMM";
    EXPECT_DEATH(constructMemSpec(badDimmType), "Unknown dimmType");

    auto badCaMode = raw;
    badCaMode.memarchitecturespec.RCD_CAMode = "QDR";
    EXPECT_DEATH(constructMemSpec(badCaMode), "Unknown RCD_CAMode");

    auto badRcdCount = raw;
    badRcdCount.memtimingspec.RCD_LatencyAdder = {0, 0};
    EXPECT_DEATH(constructMemSpec(badRcdCount),
                 "RCD_LatencyAdder must have one entry per DIMM");

    auto badRcdRange = raw;
    badRcdRange.memtimingspec.RCD_LatencyAdder = {5};
    EXPECT_DEATH(constructMemSpec(badRcdRange),
                 "RCD_LatencyAdder must be between 0 and 4 nCK");

    auto badUddimmRcd = raw;
    badUddimmRcd.memtimingspec.RCD_LatencyAdder = {1};
    EXPECT_DEATH(constructMemSpec(badUddimmRcd),
                 "RCD_LatencyAdder must be zero for UDIMM");

    auto badUddimmCa = raw;
    badUddimmCa.memarchitecturespec.RCD_CAMode = "SDR1";
    EXPECT_DEATH(constructMemSpec(badUddimmCa), "UDIMM requires RCD_CAMode DDR");

    auto badUddimmDb = raw;
    badUddimmDb.memtimingspec.DB_ReadLatency = 1;
    EXPECT_DEATH(constructMemSpec(badUddimmDb), "Data buffer latency requires an LRDIMM");

    auto badRdimmDb = raw;
    badRdimmDb.memarchitecturespec.dimmType = "RDIMM";
    badRdimmDb.memtimingspec.DB_WriteLatency = 2;
    EXPECT_DEATH(constructMemSpec(badRdimmDb), "Data buffer latency requires an LRDIMM");

    auto badRankCount = raw;
    badRankCount.memarchitecturespec.nbrOfRanks = 2;
    EXPECT_DEATH(constructMemSpec(badRankCount),
                 "nbrOfRanks must equal nbrOfDIMMRanks");

    auto badLimit = raw;
    badLimit.memarchitecturespec.nbrOfRanks = 2;
    badLimit.memarchitecturespec.nbrOfDIMMRanks = 2;
    badLimit.memarchitecturespec.nbrOfPhysicalRanks = 2;
    badLimit.memarchitecturespec.nbrOfLogicalRanks = 2;
    badLimit.memarchitecturespec.maxRefreshDiesPerChannel = 3;
    EXPECT_DEATH(constructMemSpec(badLimit),
                 "maxRefreshDiesPerChannel must be at least devices per rank");

    auto badDimmLimitOrder = raw;
    badDimmLimitOrder.memarchitecturespec.nbrOfRanks = 2;
    badDimmLimitOrder.memarchitecturespec.nbrOfDIMMRanks = 2;
    badDimmLimitOrder.memarchitecturespec.nbrOfPhysicalRanks = 2;
    badDimmLimitOrder.memarchitecturespec.nbrOfLogicalRanks = 2;
    badDimmLimitOrder.memarchitecturespec.maxWriteDiesPerChannel = 7;
    badDimmLimitOrder.memarchitecturespec.maxWriteDiesPerDIMM = 6;
    EXPECT_DEATH(constructMemSpec(badDimmLimitOrder),
                 "maxWriteDiesPerDIMM must be at least maxWriteDiesPerChannel");
}

TEST_F(DDR5DeathTest, GenericPhyDelayConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);

    auto config = defaultMcConfig();
    config.PhyDelayFw = 1U;
    EXPECT_DEATH(constructChecker(memSpec, config), "PhyDelayFw");

    config = defaultMcConfig();
    config.PhyDelayBw = 2U;
    EXPECT_DEATH(constructChecker(memSpec, config), "PhyDelayFw and PhyDelayBw");
}

TEST_F(DDR5DeathTest, ImpossiblePhyWriteLaunchStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.PHY_CA_Latency = 4;
    tuned.memtimingspec.PHY_Write_Latency = 43;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    EXPECT_DEATH(constructChecker(memSpec, defaultMcConfig()),
                 "PHY_Write_Latency requires write data to launch before the write command");
}

TEST_F(DDR5DeathTest, InvalidPerDimmPhyConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto makeTwoDimm = [&]()
    {
        auto tuned = raw;
        tuned.memarchitecturespec.nbrOfRanks = 2;
        tuned.memarchitecturespec.nbrOfDIMMRanks = 1;
        tuned.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
        tuned.memarchitecturespec.nbrOfPhysicalRanks = 2;
        tuned.memarchitecturespec.nbrOfLogicalRanks = 2;
        tuned.memarchitecturespec.dimmType = "RDIMM";
        tuned.memtimingspec.RCD_LatencyAdder = {0, 0};
        return tuned;
    };

    auto ca = makeTwoDimm();
    ca.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{1};
    EXPECT_DEATH(constructMemSpec(ca),
                 "PHY_CA_Latency_PerDIMM must have one entry per DIMM");

    auto read = makeTwoDimm();
    read.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{1, 2, 3};
    EXPECT_DEATH(constructMemSpec(read),
                 "PHY_Read_Latency_PerDIMM must have one entry per DIMM");

    auto write = makeTwoDimm();
    write.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{};
    EXPECT_DEATH(constructMemSpec(write),
                 "PHY_Write_Latency_PerDIMM must have one entry per DIMM");

    auto launch = makeTwoDimm();
    launch.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{4, 0};
    launch.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{0, 43};
    DRAMSys::MemSpecDDR5 launchSpec(launch);
    EXPECT_DEATH(
        constructChecker(launchSpec, defaultMcConfig()),
        "PHY_Write_Latency requires write data to launch before the write command");
}

TEST_F(DDR5DeathTest, SignalIntegrityAndTrainingConfigStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());

    auto valid = raw;
    valid.memtimingspec.PHY_DriveImpedance = 50.0;
    valid.memtimingspec.PHY_Crosstalk = 0.1;
    valid.memtimingspec.PHY_Jitter = 0.1;
    valid.memtimingspec.PHY_MinEyeHeight = 0.4;
    valid.memtimingspec.PHY_MinEyeWidth = 0.1;
    valid.memtimingspec.PHY_AnalogTraining = 1;
    valid.memimpedancespec.ca_termination = true;
    valid.memimpedancespec.ca_R_eq = 50.0;
    valid.memimpedancespec.ca_dyn_E = 1e-12;
    valid.memimpedancespec.rdq_termination = true;
    valid.memimpedancespec.rdq_R_eq = 50.0;
    valid.memimpedancespec.rdq_dyn_E = 1e-12;
    valid.memimpedancespec.rdqs_termination = true;
    valid.memimpedancespec.rdqs_R_eq = 50.0;
    valid.memimpedancespec.rdqs_dyn_E = 1e-12;
    valid.memimpedancespec.wdq_termination = true;
    valid.memimpedancespec.wdq_R_eq = 50.0;
    valid.memimpedancespec.wdq_dyn_E = 1e-12;
    valid.memimpedancespec.wdqs_termination = true;
    valid.memimpedancespec.wdqs_R_eq = 50.0;
    valid.memimpedancespec.wdqs_dyn_E = 1e-12;

    auto badDrive = raw;
    badDrive.memtimingspec.PHY_DriveImpedance = -1.0;
    EXPECT_DEATH(constructMemSpec(badDrive), "PHY_DriveImpedance must be nonnegative");

    auto badCrosstalk = raw;
    badCrosstalk.memtimingspec.PHY_Crosstalk = 1.0;
    EXPECT_DEATH(constructMemSpec(badCrosstalk), "PHY_Crosstalk must be between 0 and 1");

    auto badJitter = raw;
    badJitter.memtimingspec.PHY_Jitter = -0.1;
    EXPECT_DEATH(constructMemSpec(badJitter), "PHY_Jitter must be nonnegative");

    auto badTraining = raw;
    badTraining.memtimingspec.PHY_AnalogTraining = 2;
    EXPECT_DEATH(constructMemSpec(badTraining), "PHY_AnalogTraining must be 0 or 1");

    auto badTermination = valid;
    badTermination.memimpedancespec.ca_R_eq = 0.0;
    EXPECT_DEATH(constructMemSpec(badTermination),
                 "ca_R_eq must be positive for terminated signals");

    auto badEyeHeight = valid;
    badEyeHeight.memtimingspec.PHY_MinEyeHeight = 2.0;
    EXPECT_DEATH(constructMemSpec(badEyeHeight),
                 "PHY signal integrity check failed for CA link");

    auto badEyeWidth = valid;
    badEyeWidth.memtimingspec.PHY_Jitter = 0.45;
    EXPECT_DEATH(constructMemSpec(badEyeWidth),
                 "PHY signal integrity check failed for CA link");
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
                              DRAMSys::Command::MPC_ECS,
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

TEST_F(DDR5DeathTest, EcsIntervalExceededStops)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.ECSint = 1000;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);

    EXPECT_DEATH(sendOverdueEcsCommand(memSpec, mcConfig, payload, DRAMSys::Command::ACT),
                 "ECS interval tECSint exceeded");
    EXPECT_DEATH(sendOverdueEcsCommand(
                     memSpec,
                     mcConfig,
                     payload,
                     DRAMSys::Command(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ECS)),
                 "ECS interval tECSint exceeded");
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

    const std::array<DRAMSys::Command::MpcOpcode, 12> idleOpcodes = {
        DRAMSys::Command::MPC_CSTMN,
        DRAMSys::Command::MPC_CSTMX,
        DRAMSys::Command::MPC_CATM,
        DRAMSys::Command::MPC_DLL_RESET,
        DRAMSys::Command::MPC_PDAENPX,
        DRAMSys::Command::MPC_PDAENPE,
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

TEST(DDR5Checker, OnDieEccCommandConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    const DRAMSys::Command mpcEcs(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ECS);
    const DRAMSys::Command otherMpc(DRAMSys::Command::MPC, DRAMSys::Command::MPC_CSTMN);
    const sc_time ecsDelay = memSpec.getEcsOperationTime();
    EXPECT_GT(ecsDelay, memSpec.tMPC_Delay);

    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    {
        DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
        checker.insert(mpcEcs, payload, 0);
        const std::array<DRAMSys::Command, 9> nextCommands = {
            DRAMSys::Command(DRAMSys::Command::ACT),
            DRAMSys::Command(DRAMSys::Command::RD),
            DRAMSys::Command(DRAMSys::Command::WR),
            DRAMSys::Command(DRAMSys::Command::MRR),
            DRAMSys::Command(DRAMSys::Command::MRW),
            DRAMSys::Command(DRAMSys::Command::VREFCA),
            DRAMSys::Command(DRAMSys::Command::VREFCS),
            otherMpc,
            mpcEcs};
        for (const auto& next : nextCommands)
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, payload, 0), ecsDelay);
    }

    auto tuned = raw;
    tuned.memtimingspec.ECSc = 100;
    DRAMSys::MemSpecDDR5 shortSpec(tuned);
    const DRAMSys::McConfig shortConfig(defaultMcConfig(), shortSpec.tCK);
    const sc_time internalSequence = shortSpec.tMPC_Delay + shortSpec.tRCD +
                                     shortSpec.tWL + shortSpec.tWR + shortSpec.tRP;
    EXPECT_EQ(shortSpec.getEcsOperationTime(), internalSequence);
    {
        DRAMSys::CheckerDDR5 checker(shortSpec, shortConfig);
        checker.insert(mpcEcs, payload, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::ACT, payload, 0),
                  internalSequence);
    }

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
    DRAMSys::CheckerDDR5 twoRankChecker(twoRankSpec, twoRankConfig);
    twoRankChecker.insert(mpcEcs, rank0Bank0, 0);
    EXPECT_EQ(twoRankChecker.timeToSatisfyConstraints(
                  DRAMSys::Command::ACT, rank0Bank0, 0),
              twoRankSpec.getEcsOperationTime());
    EXPECT_EQ(twoRankChecker.timeToSatisfyConstraints(
                  DRAMSys::Command::ACT, rank1Bank0, 0),
              twoRankSpec.getCommandLength(mpcEcs));
}

TEST(DDR5Checker, OnDieEccRmwWriteConstraints)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    tlm::tlm_generic_payload bank0;
    setPayloadRankBank(bank0, 0, 0);
    tlm::tlm_generic_payload bank1;
    setPayloadRankBank(bank1, 0, 1);
    tlm::tlm_generic_payload bank4;
    setPayloadRankBank(bank4, 0, 4);

    {
        DRAMSys::MemSpecDDR5 x8Spec(raw);
        const DRAMSys::McConfig x8Config(defaultMcConfig(), x8Spec.tCK);
        DRAMSys::CheckerDDR5 checker(x8Spec, x8Config);
        checker.insert(DRAMSys::Command::WR, bank0, 0);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::WR, bank0, 0),
                  x8Spec.tCCD_L_WR2);
        EXPECT_EQ(checker.timeToSatisfyConstraints(DRAMSys::Command::MWR, bank0, 0),
                  x8Spec.tCCD_L_WR);
    }

    auto x4 = raw;
    x4.memarchitecturespec.width = 4;
    x4.memarchitecturespec.nbrOfDevices = 8;
    DRAMSys::MemSpecDDR5 x4Spec(x4);
    const DRAMSys::McConfig x4Config(defaultMcConfig(), x4Spec.tCK);
    EXPECT_EQ(x4Spec.bitWidth, 4U);
    for (const auto command : {DRAMSys::Command::WR,
                               DRAMSys::Command::MWR,
                               DRAMSys::Command::WRA,
                               DRAMSys::Command::MWRA})
    {
        DRAMSys::CheckerDDR5 checker(x4Spec, x4Config);
        checker.insert(command, bank0, 0);
        for (const auto next : {DRAMSys::Command::WR,
                                DRAMSys::Command::MWR,
                                DRAMSys::Command::WRA,
                                DRAMSys::Command::MWRA})
        {
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, bank0, 0),
                      x4Spec.tCCD_L_WR);
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, bank1, 0),
                      x4Spec.tCCD_M_WR);
            EXPECT_EQ(checker.timeToSatisfyConstraints(next, bank4, 0),
                      x4Spec.tCCD_S_WR);
        }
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

class DDR5EcsIntervalTest : public SystemCTest
{
};

TEST_F(DDR5EcsIntervalTest, RefreshAndEcsCommandsResetInterval)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.ECSint = 1000;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    const DRAMSys::Command mpcEcs(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ECS);

    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(DRAMSys::Command::REFAB, payload, 0);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(DRAMSys::Command::SREFEN, payload, 0);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(mpcEcs, payload, 0);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(DRAMSys::Command::MRW, payload, 0);
}

TEST_F(DDR5EcsIntervalTest, PhyDelayPreservesEcsDeadline)
{
    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    const auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    auto tuned = raw;
    tuned.memtimingspec.ECSint = 1000;
    tuned.memtimingspec.PHY_CA_Latency = 5;
    tuned.memtimingspec.PHY_Read_Latency = 8;
    tuned.memtimingspec.PHY_Write_Latency = 4;
    DRAMSys::MemSpecDDR5 memSpec(tuned);
    const DRAMSys::McConfig mcConfig(defaultMcConfig(), memSpec.tCK);
    tlm::tlm_generic_payload payload;
    setPayloadBank(payload, 0);
    const DRAMSys::Command mpcEcs(DRAMSys::Command::MPC, DRAMSys::Command::MPC_ECS);

    DRAMSys::CheckerDDR5 checker(memSpec, mcConfig);
    checker.insert(DRAMSys::Command::REFAB, payload, 0);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(mpcEcs, payload, 0);
    sc_core::sc_start(memSpec.tECSint);
    checker.insert(DRAMSys::Command::MRW, payload, 0);
}

class DDR5PhyTest : public SystemCTest
{
};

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

TEST_F(DDR5SimulationTest, PhyDelaysMixedTrafficAndPowerAnalysis)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    constexpr const char* databasePath = "ddr5-phy.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memtimingspec.PHY_CA_Latency = 4;
    raw.memtimingspec.PHY_Read_Latency = 10;
    raw.memtimingspec.PHY_Write_Latency = 6;
    config.simconfig.DatabaseRecording = true;
    config.simulationid = "ddr5-phy";
    DRAMSys::MemSpecDDR5 memSpec(raw);
    {
        DRAMSys::DRAMSys dramsys("DDR5PhySimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        ListInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        const std::vector<uint8_t> data(64, 0xA5);
        initiator.appendTestTransaction({sc_time(0, SC_NS), Command::Write, 0, data});
        initiator.appendTestTransaction({sc_time(200, SC_NS), Command::Read, 0, data});
        initiator.appendTestTransaction({sc_time(400, SC_NS), Command::Write, 64, data});
        initiator.appendTestTransaction({sc_time(600, SC_NS), Command::Read, 64, data});
        initiator.appendTestTransaction({sc_time(6, SC_US), Command::Read, 0, data});

        const sc_time limit(10, SC_US);
        sc_core::sc_start(limit);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
        expectNonzeroTotalEnergy(dramsys);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    auto responseDelay = [&](const char* commandName)
    {
        const std::string query =
            "SELECT nt.timestamp - cs.begin FROM command_strobes cs "
            "JOIN commands c ON c.id = cs.command_id "
            "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
            "JOIN phases p ON p.id = nt.phase_id "
            "WHERE c.name = '" +
            std::string(commandName) +
            "' AND p.name = 'BEGIN_RESP' ORDER BY cs.begin LIMIT 1";
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, query.c_str(), -1, &statement, nullptr), SQLITE_OK);
        long long result = -1;
        if (statement != nullptr)
        {
            if (sqlite3_step(statement) == SQLITE_ROW)
                result = sqlite3_column_int64(statement, 0);
            sqlite3_finalize(statement);
        }
        return result;
    };
    const auto readResponseDelay = responseDelay("RD");
    const auto writeResponseDelay = responseDelay("WR");
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    const sc_time expectedReadDelay =
        memSpec.tRL + memSpec.tRDDQS + memSpec.tDBReadLatency + memSpec.tPHYRead[0] +
        memSpec.tCK * 8.0 + memSpec.tRPST;
    const sc_time expectedWriteDelay =
        memSpec.tWL + memSpec.tDBWriteLatency + memSpec.tCK * 8.0 + memSpec.tWPST;
    EXPECT_EQ(readResponseDelay, static_cast<long long>(expectedReadDelay.value()));
    EXPECT_EQ(writeResponseDelay, static_cast<long long>(expectedWriteDelay.value()));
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

TEST_F(DDR5SimulationTest, PhyWithLrdimmRcdAndTwoDimms)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    constexpr const char* databasePath = "ddr5-phy-lrdimm-rcd.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memarchitecturespec.dimmType = "LRDIMM";
    raw.memarchitecturespec.RCD_CAMode = "SDR2";
    raw.memarchitecturespec.nbrOfRanks = 2;
    raw.memarchitecturespec.nbrOfDIMMRanks = 1;
    raw.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    raw.memarchitecturespec.nbrOfPhysicalRanks = 2;
    raw.memarchitecturespec.nbrOfLogicalRanks = 2;
    raw.memtimingspec.RCD_LatencyAdder = {2, 0};
    raw.memtimingspec.DB_ReadLatency = 4;
    raw.memtimingspec.DB_WriteLatency = 2;
    raw.memtimingspec.PHY_CA_Latency = 0;
    raw.memtimingspec.PHY_Read_Latency = 0;
    raw.memtimingspec.PHY_Write_Latency = 0;
    raw.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{4, 1};
    raw.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 3};
    raw.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{6, 2};
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simulationid = "ddr5-phy-lrdimm-rcd";
    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(config.mcconfig, memSpec.tCK);
    ASSERT_EQ(memSpec.dimmsPerChannel, 2U);
    ASSERT_EQ(memSpec.ranksPerDIMM, 1U);
    {
        DRAMSys::DRAMSys dramsys("DDR5PhyLrdimmRcdSimulation", config);
        EXPECT_EQ(dramsys.memorySize(), 17179869184ULL);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        ListInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        const std::vector<uint8_t> rank0Data(64, 0x5A);
        const std::vector<uint8_t> rank1Data(64, 0xA5);
        constexpr uint64_t rank1Offset = 1ULL << 33;
        initiator.appendTestTransaction({sc_time(0, SC_NS), Command::Write, 0, rank0Data});
        initiator.appendTestTransaction(
            {sc_time(500, SC_NS), Command::Write, rank1Offset, rank1Data});
        initiator.appendTestTransaction({sc_time(1000, SC_NS), Command::Read, 0, rank0Data});
        initiator.appendTestTransaction(
            {sc_time(1500, SC_NS), Command::Read, rank1Offset, rank1Data});

        const sc_time limit(3, SC_US);
        sc_core::sc_start(limit);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
        expectNonzeroTotalEnergy(dramsys);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    struct CommandTiming
    {
        int rank;
        long long delta;
    };
    auto query = [&](const char* sql)
    {
        std::vector<CommandTiming> rows;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &statement, nullptr), SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.push_back({sqlite3_column_int(statement, 0),
                            sqlite3_column_int64(statement, 1)});
        }
        sqlite3_finalize(statement);
        return rows;
    };
    const auto readResponses = query(
        "SELECT cs.rank, nt.timestamp - cs.begin FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id "
        "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
        "JOIN phases p ON p.id = nt.phase_id "
        "WHERE c.name = 'RD' AND p.name = 'BEGIN_RESP' ORDER BY cs.rank");
    const auto writeResponses = query(
        "SELECT cs.rank, nt.timestamp - cs.begin FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id "
        "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
        "JOIN phases p ON p.id = nt.phase_id "
        "WHERE c.name = 'WR' AND p.name = 'BEGIN_RESP' ORDER BY cs.rank");
    const auto actArrivals = query(
        "SELECT cs.rank, cs.begin - nt.timestamp FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id "
        "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
        "JOIN phases p ON p.id = nt.phase_id "
        "WHERE c.name = 'ACT' AND p.name = 'BEGIN_REQ' ORDER BY cs.rank");
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    const sc_time tBurst = memSpec.tCK * 8.0;
    const sc_time expectedReadBase = memSpec.tRL + memSpec.tRDDQS +
                                     memSpec.tDBReadLatency + tBurst + memSpec.tRPST;
    const sc_time expectedWriteResponse =
        memSpec.tWL + memSpec.tDBWriteLatency + tBurst + memSpec.tWPST;
    auto checkResponses = [&](const std::vector<CommandTiming>& rows,
                              const sc_time& base,
                              bool addReadPhyDelay)
    {
        std::vector<int> ranks;
        for (const auto& row : rows)
        {
            ranks.push_back(row.rank);
            sc_time expected = base;
            if (addReadPhyDelay)
            {
                const std::size_t dimm =
                    static_cast<std::size_t>(row.rank) / memSpec.ranksPerDIMM;
                expected += memSpec.tPHYRead[dimm];
            }
            EXPECT_EQ(row.delta, static_cast<long long>(expected.value()))
                << "rank " << row.rank;
        }
        std::sort(ranks.begin(), ranks.end());
        ranks.erase(std::unique(ranks.begin(), ranks.end()), ranks.end());
        EXPECT_EQ(ranks, (std::vector<int>{0, 1}));
    };
    checkResponses(readResponses, expectedReadBase, true);
    checkResponses(writeResponses, expectedWriteResponse, false);

    ASSERT_EQ(actArrivals.size(), 2U);
    for (const auto& row : actArrivals)
    {
        ASSERT_GE(row.rank, 0);
        ASSERT_LT(row.rank, 2);
        const std::size_t dimm =
            static_cast<std::size_t>(row.rank) / memSpec.ranksPerDIMM;
        const sc_time expectedArrival =
            mcConfig.thinkDelayFw + memSpec.tPHYCA[dimm] + memSpec.tRCDLatency[dimm];
        EXPECT_EQ(row.delta, static_cast<long long>(expectedArrival.value()))
            << "rank " << row.rank;
    }
}

namespace
{

void checkSdrCrossDimmHostRate(const char* mode)
{
    using sc_core::SC_ZERO_TIME;
    using sc_core::SC_US;
    using sc_core::sc_time;
    using Command = ListInitiator::TestTransactionData::Command;

    const std::string simulationId =
        std::string("ddr5-") + mode + "-host-rate";
    const std::string databasePath = simulationId + ".tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    auto& raw =
        std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memarchitecturespec.dimmType = "RDIMM";
    raw.memarchitecturespec.RCD_CAMode = mode;
    raw.memarchitecturespec.nbrOfRanks = 2;
    raw.memarchitecturespec.nbrOfDIMMRanks = 1;
    raw.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    raw.memarchitecturespec.nbrOfPhysicalRanks = 2;
    raw.memarchitecturespec.nbrOfLogicalRanks = 2;
    raw.memtimingspec.RCD_LatencyAdder = {0, 0};
    raw.memtimingspec.PHY_CA_Latency = 0;
    raw.memtimingspec.PHY_Read_Latency = 0;
    raw.memtimingspec.PHY_Write_Latency = 0;
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simulationid = simulationId;
    DRAMSys::MemSpecDDR5 memSpec(raw);
    EXPECT_EQ(memSpec.getHostCommandLength(DRAMSys::Command::RD),
              memSpec.tCK * 4.0)
        << mode;
    EXPECT_EQ(memSpec.getQcaCommandLength(DRAMSys::Command::RD),
              memSpec.tCK * 5.0)
        << mode;
    {
        const std::string moduleName = std::string("DDR5SdrHostRate") + mode;
        DRAMSys::DRAMSys dramsys(moduleName.c_str(), config);
        EXPECT_EQ(dramsys.memorySize(), 17179869184ULL);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        ListInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        const std::vector<uint8_t> data(64, 0x5A);
        constexpr uint64_t rank1Offset = 1ULL << 33;
        initiator.appendTestTransaction(
            {SC_ZERO_TIME, Command::Write, 0, data});
        initiator.appendTestTransaction(
            {SC_ZERO_TIME, Command::Write, rank1Offset, data});

        const sc_time limit(1, SC_US);
        sc_core::sc_start(limit);
        EXPECT_LT(sc_core::sc_time_stamp(), limit) << mode;
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath.c_str(),
                              &db,
                              SQLITE_OPEN_READONLY,
                              nullptr),
              SQLITE_OK);
    struct CommandTiming
    {
        int rank;
        long long begin;
    };
    auto readCommands = [&](const char* name)
    {
        const std::string query =
            "SELECT cs.rank, cs.begin FROM command_strobes cs "
            "JOIN commands c ON c.id = cs.command_id WHERE c.name = '" +
            std::string(name) + "' ORDER BY cs.begin";
        std::vector<CommandTiming> rows;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, query.c_str(), -1, &statement, nullptr),
                  SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.push_back({sqlite3_column_int(statement, 0),
                            sqlite3_column_int64(statement, 1)});
        }
        sqlite3_finalize(statement);
        return rows;
    };
    const auto acts = readCommands("ACT");
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    ASSERT_EQ(acts.size(), 2U) << mode;
    std::vector<int> ranks{acts[0].rank, acts[1].rank};
    std::sort(ranks.begin(), ranks.end());
    EXPECT_EQ(ranks, (std::vector<int>{0, 1})) << mode;
    const long long hostRate =
        static_cast<long long>((memSpec.tCK * 4.0).value());
    EXPECT_EQ(acts[1].begin - acts[0].begin, hostRate)
        << mode << " rank0=" << acts[0].rank << "@" << acts[0].begin
        << " rank1=" << acts[1].rank << "@" << acts[1].begin;
}

} // namespace

TEST_F(DDR5SimulationTest, Sdr1CrossDimmCommandsUseHostBusRate)
{
    checkSdrCrossDimmHostRate("SDR1");
}

TEST_F(DDR5SimulationTest, Sdr2CrossDimmCommandsUseHostBusRate)
{
    checkSdrCrossDimmHostRate("SDR2");
}

TEST_F(DDR5PhyTest, AppliesPerDimmTimingOnDirectPath)
{
    using sc_core::SC_ZERO_TIME;
    using sc_core::sc_time;

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memarchitecturespec.dimmType = "LRDIMM";
    raw.memarchitecturespec.RCD_CAMode = "SDR2";
    raw.memarchitecturespec.nbrOfRanks = 2;
    raw.memarchitecturespec.nbrOfDIMMRanks = 1;
    raw.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    raw.memarchitecturespec.nbrOfPhysicalRanks = 2;
    raw.memarchitecturespec.nbrOfLogicalRanks = 2;
    raw.memtimingspec.RCD_LatencyAdder = {0, 0};
    raw.memtimingspec.DB_ReadLatency = 4;
    raw.memtimingspec.DB_WriteLatency = 2;
    raw.memtimingspec.PHY_CA_Latency = 0;
    raw.memtimingspec.PHY_Read_Latency = 0;
    raw.memtimingspec.PHY_Write_Latency = 0;
    raw.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{4, 1};
    raw.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 3};
    raw.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{6, 2};
    DRAMSys::MemSpecDDR5 memSpec(raw);
    ASSERT_EQ(memSpec.dimmsPerChannel, 2U);
    ASSERT_EQ(memSpec.ranksPerDIMM, 1U);

    PhyProbeInitiator initiator("initiator");
    PhyCaptureTarget target("target");
    DRAMSys::Phy phy("Phy", false, 1, memSpec);
    initiator.iSocket.bind(phy.tSocket);
    phy.iSocket.bind(target.tSocket);
    sc_core::sc_start(SC_ZERO_TIME);

    sc_time delay = SC_ZERO_TIME;
    runPhyTransaction(
        initiator, target, tlm::TLM_WRITE_COMMAND, DRAMSys::Command::ACT, 0, delay);
    EXPECT_EQ(target.delayAtEntry, memSpec.tPHYCA[0]);
    EXPECT_EQ(delay, memSpec.tPHYCA[0]);

    delay = SC_ZERO_TIME;
    runPhyTransaction(initiator, target, tlm::TLM_WRITE_COMMAND, DRAMSys::Command::ACT, 1, delay);
    EXPECT_EQ(target.delayAtEntry, memSpec.tPHYCA[1]);
    EXPECT_EQ(delay, memSpec.tPHYCA[1]);

    delay = memSpec.tCK * 2.0;
    runPhyTransaction(
        initiator, target, tlm::TLM_READ_COMMAND, DRAMSys::Command::RD, 1, delay);
    EXPECT_EQ(target.delayAtEntry, memSpec.tCK * 2.0 + memSpec.tPHYCA[1]);
    EXPECT_EQ(delay,
              memSpec.tCK * 2.0 + memSpec.tPHYCA[1] + memSpec.tPHYRead[1]);

    delay = SC_ZERO_TIME;
    runPhyTransaction(
        initiator, target, tlm::TLM_WRITE_COMMAND, DRAMSys::Command::WR, 0, delay);
    EXPECT_EQ(target.delayAtEntry, memSpec.tPHYCA[0]);
    EXPECT_EQ(delay, memSpec.tPHYCA[0]);

    delay = SC_ZERO_TIME;
    runPhyTransaction(
        initiator, target, tlm::TLM_READ_COMMAND, DRAMSys::Command::MRR, 0, delay);
    EXPECT_EQ(target.delayAtEntry, memSpec.tPHYCA[0]);
    EXPECT_EQ(delay, memSpec.tPHYCA[0] + memSpec.tPHYRead[0]);

    tlm::tlm_generic_payload payload;
    setPayloadRankBank(payload, 1, 0);
    EXPECT_EQ(phy.getPhyCommandDelay(payload), memSpec.tPHYCA[1]);
    EXPECT_EQ(phy.getPhyReadDelay(payload), memSpec.tPHYRead[1]);
    EXPECT_EQ(phy.getPhyWriteDelay(payload), memSpec.tPHYWrite[1]);
    EXPECT_EQ(phy.getHostDataStrobeInterval(DRAMSys::Command::RD, payload).end,
              memSpec.getHostDataStrobeInterval(DRAMSys::Command::RD, 1).end);
    const auto mrrHostInterval =
        phy.getHostDataStrobeInterval(DRAMSys::Command::MRR, payload);
    const auto expectedMrrHostInterval =
        memSpec.getHostDataStrobeInterval(DRAMSys::Command::MRR, 1);
    EXPECT_EQ(mrrHostInterval.start, expectedMrrHostInterval.start);
    EXPECT_EQ(mrrHostInterval.end, expectedMrrHostInterval.end);

    tlm::tlm_generic_payload barePayload;
    barePayload.set_command(tlm::TLM_READ_COMMAND);
    DRAMSys::CommandExtension readExt{DRAMSys::Command::RD, DRAMSys::Channel(0)};
    barePayload.set_extension<DRAMSys::CommandExtension>(&readExt);
    delay = SC_ZERO_TIME;
    target.delayAtEntry = SC_ZERO_TIME;
    initiator.iSocket->b_transport(barePayload, delay);
    barePayload.clear_extension<DRAMSys::CommandExtension>();
    EXPECT_EQ(target.delayAtEntry, memSpec.tPHYCA[0]);
    EXPECT_EQ(delay, memSpec.tPHYCA[0] + memSpec.tPHYRead[0]);
}

TEST_F(DDR5PhyTest, RoutesMappedChannelWithPhyTiming)
{
    using sc_core::SC_ZERO_TIME;
    using sc_core::sc_time;

    auto variant = parseDDR5MemSpec();
    ASSERT_TRUE(variant.has_value());
    auto raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(variant->getVariant());
    raw.memtimingspec.PHY_CA_Latency = 3;
    DRAMSys::MemSpecDDR5 memSpec(raw);

    PhyProbeInitiator initiator0("initiator0");
    PhyProbeInitiator initiator1("initiator1");
    PhyCaptureTarget target0("target0");
    PhyCaptureTarget target1("target1");
    DRAMSys::Phy phy("Phy", true, 2, memSpec);
    initiator0.iSocket.bind(phy.tSocket);
    initiator1.iSocket.bind(phy.tSocket);
    phy.iSocket.bind(target0.tSocket);
    phy.iSocket.bind(target1.tSocket);
    sc_core::sc_start(SC_ZERO_TIME);

    EXPECT_EQ(phy.getPhysicalChannel(0), 0);
    EXPECT_EQ(phy.getPhysicalChannel(1), 0);
    EXPECT_FALSE(phy.isPhysicalChannelUsed(1));
    sc_time delay = SC_ZERO_TIME;
    runPhyTransaction(initiator1,
                      target0,
                      tlm::TLM_WRITE_COMMAND,
                      DRAMSys::Command::ACT,
                      0,
                      delay,
                      1);
    EXPECT_EQ(target0.transportCalls, 1U);
    EXPECT_EQ(target1.transportCalls, 0U);
    EXPECT_EQ(target0.delayAtEntry, memSpec.tPHYCA[0]);

    phy.setChannelMappingActive(false);
    EXPECT_EQ(phy.getPhysicalChannel(1), 1);
    EXPECT_TRUE(phy.isPhysicalChannelUsed(1));
    delay = SC_ZERO_TIME;
    runPhyTransaction(initiator1,
                      target1,
                      tlm::TLM_WRITE_COMMAND,
                      DRAMSys::Command::WR,
                      0,
                      delay,
                      1);
    EXPECT_EQ(target0.transportCalls, 1U);
    EXPECT_EQ(target1.transportCalls, 1U);
    EXPECT_EQ(target1.delayAtEntry, memSpec.tPHYCA[0]);
}

TEST_F(DDR5SimulationTest, BlockingTransportAppliesPhyTiming)
{
    using sc_core::sc_time;

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memarchitecturespec.dimmType = "LRDIMM";
    raw.memarchitecturespec.RCD_CAMode = "SDR2";
    raw.memarchitecturespec.nbrOfRanks = 2;
    raw.memarchitecturespec.nbrOfDIMMRanks = 1;
    raw.memarchitecturespec.nbrOfDIMMsPerChannel = 2;
    raw.memarchitecturespec.nbrOfPhysicalRanks = 2;
    raw.memarchitecturespec.nbrOfLogicalRanks = 2;
    raw.memtimingspec.RCD_LatencyAdder = {0, 0};
    raw.memtimingspec.DB_ReadLatency = 4;
    raw.memtimingspec.DB_WriteLatency = 2;
    raw.memtimingspec.PHY_CA_Latency = 0;
    raw.memtimingspec.PHY_Read_Latency = 0;
    raw.memtimingspec.PHY_Write_Latency = 0;
    raw.memtimingspec.PHY_CA_Latency_PerDIMM = std::vector<uint64_t>{4, 1};
    raw.memtimingspec.PHY_Read_Latency_PerDIMM = std::vector<uint64_t>{10, 3};
    raw.memtimingspec.PHY_Write_Latency_PerDIMM = std::vector<uint64_t>{6, 2};
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = false;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-blocking-phy";

    DRAMSys::MemSpecDDR5 memSpec(raw);
    const DRAMSys::McConfig mcConfig(config.mcconfig, memSpec.tCK);
    DRAMSys::DRAMSys dramsys("DDR5BlockingPhySimulation", config);
    DRAMSys::PhysicalStorage storage(dramsys.memorySize());
    dramsys.setBackingStore(storage.data());
    BlockingDDR5Initiator initiator("initiator");
    initiator.iSocket.bind(dramsys.tSocket);

    const sc_time limit(2, sc_core::SC_US);
    sc_core::sc_start(limit);
    EXPECT_LT(sc_core::sc_time_stamp(), limit);

    for (std::size_t rank = 0; rank < 2; ++rank)
    {
        const std::size_t dimm = rank / memSpec.ranksPerDIMM;
        EXPECT_EQ(initiator.writeDelays[rank],
                  mcConfig.blockingWriteDelay + memSpec.tPHYCA[dimm]);
        EXPECT_EQ(initiator.readDelays[rank],
                  mcConfig.blockingReadDelay + memSpec.tPHYCA[dimm] + memSpec.tPHYRead[dimm]);
        EXPECT_EQ(initiator.mrrDelays[rank],
                  mcConfig.blockingReadDelay + memSpec.tPHYCA[dimm] + memSpec.tPHYRead[dimm]);
    }
}

TEST_F(DDR5SimulationTest, ControllerModeRegisterReadTimingAndResponse)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-mrr-controller.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memarchitecturespec.dimmType = "LRDIMM";
    raw.memarchitecturespec.RCD_CAMode = "DDR";
    raw.memtimingspec.RCD_LatencyAdder = {2};
    raw.memtimingspec.DB_ReadLatency = 4;
    raw.memtimingspec.DB_WriteLatency = 1;
    raw.memtimingspec.PHY_CA_Latency = 4;
    raw.memtimingspec.PHY_Read_Latency = 10;
    raw.memtimingspec.PHY_Write_Latency = 6;
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-mrr-controller";
    DRAMSys::MemSpecDDR5 memSpec(raw);

    const sc_time limit(2, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5MrrControllerSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest read;
        read.startTime = sc_time(0, SC_NS);
        initiator.append(read);

        Ddr5InitiatorRequest mrr;
        mrr.startTime = sc_time(500, SC_NS);
        mrr.modeRegisterRead = true;
        mrr.modeRegister = 0;
        initiator.append(mrr);

        Ddr5InitiatorRequest idleMrr;
        idleMrr.startTime = sc_time(1, SC_US);
        idleMrr.modeRegisterRead = true;
        idleMrr.modeRegister = DRAMSys::Command::kTrainingPatternModeRegister;
        initiator.append(idleMrr);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        EXPECT_EQ(initiator.responseTimes.size(), 3U);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    auto query = [&](const std::string& sql)
    {
        std::vector<std::pair<int, long long>> rows;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr), SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.emplace_back(sqlite3_column_int(statement, 0),
                              sqlite3_column_int64(statement, 1));
        }
        sqlite3_finalize(statement);
        return rows;
    };

    const auto mrrCommands = query(
        "SELECT cs.rank, cs.begin FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'MRR' ORDER BY cs.begin");
    ASSERT_EQ(mrrCommands.size(), 2U);
    EXPECT_EQ(mrrCommands[0].first, 0);
    EXPECT_EQ(mrrCommands[1].first, 0);

    const auto prechargeBeforeMrr = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id "
        "WHERE c.name = 'PREAB' AND cs.begin < ("
        "SELECT MIN(cs2.begin) FROM command_strobes cs2 "
        "JOIN commands c2 ON c2.id = cs2.command_id WHERE c2.name = 'MRR')");
    ASSERT_EQ(prechargeBeforeMrr.size(), 1U);
    EXPECT_GE(prechargeBeforeMrr[0].first, 1);

    const auto totalPrecharge = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'PREAB'");
    ASSERT_EQ(totalPrecharge.size(), 1U);
    EXPECT_EQ(totalPrecharge[0].first, 1);

    const auto mrrDataStrobes = query(
        "SELECT COUNT(*), MAX(ds.end - ds.begin) FROM data_strobes ds "
        "JOIN command_strobes cs ON cs.id = ds.command_strobe_id "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'MRR'");
    ASSERT_EQ(mrrDataStrobes.size(), 1U);
    EXPECT_EQ(mrrDataStrobes[0].first, 2);
    EXPECT_EQ(mrrDataStrobes[0].second, static_cast<long long>((memSpec.tCK * 8.0).value()));

    const auto mrrResponses = query(
        "SELECT cs.rank, nt.timestamp - cs.begin FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id "
        "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
        "JOIN phases p ON p.id = nt.phase_id "
        "WHERE c.name = 'MRR' AND p.name = 'BEGIN_RESP' ORDER BY cs.begin");
    ASSERT_EQ(mrrResponses.size(), 2U);
    const sc_time expectedDelay = memSpec.tRL + memSpec.tRDDQS + memSpec.tDBReadLatency +
                                  memSpec.tPHYRead[0] + memSpec.tCK * 8.0 + memSpec.tRPST;
    for (const auto& response : mrrResponses)
    {
        EXPECT_EQ(response.first, 0);
        EXPECT_EQ(response.second, static_cast<long long>(expectedDelay.value()));
    }

    sqlite3_close(db);
    std::filesystem::remove(databasePath);
}

TEST_F(DDR5SimulationTest, ControllerModeRegisterReadStrictCmdMux)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-mrr-strict.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    config.mcconfig.CmdMux = DRAMSys::Config::CmdMuxType::Strict;
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-mrr-strict";

    const sc_time limit(2, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5MrrStrictSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest mrr;
        mrr.startTime = sc_time(0, SC_NS);
        mrr.modeRegisterRead = true;
        mrr.modeRegister = 0;
        initiator.append(mrr);

        Ddr5InitiatorRequest read;
        read.startTime = sc_time(500, SC_NS);
        initiator.append(read);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        EXPECT_EQ(initiator.responseTimes.size(), 2U);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    auto query = [&](const std::string& sql)
    {
        std::vector<std::pair<int, long long>> rows;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr), SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.emplace_back(sqlite3_column_int(statement, 0),
                              sqlite3_column_int64(statement, 1));
        }
        sqlite3_finalize(statement);
        return rows;
    };

    const auto mrrCount = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'MRR'");
    ASSERT_EQ(mrrCount.size(), 1U);
    EXPECT_EQ(mrrCount[0].first, 1);

    const auto readCount = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'RD'");
    ASSERT_EQ(readCount.size(), 1U);
    EXPECT_EQ(readCount[0].first, 1);

    const auto ordered = query(
        "SELECT COUNT(*), 0 FROM command_strobes mrr_cs "
        "JOIN commands mrr_cmd ON mrr_cmd.id = mrr_cs.command_id "
        "JOIN command_strobes rd_cs ON rd_cs.id != mrr_cs.id "
        "JOIN commands rd_cmd ON rd_cmd.id = rd_cs.command_id "
        "WHERE mrr_cmd.name = 'MRR' AND rd_cmd.name = 'RD' "
        "AND mrr_cs.begin < rd_cs.begin");
    ASSERT_EQ(ordered.size(), 1U);
    EXPECT_EQ(ordered[0].first, 1);

    sqlite3_close(db);
    std::filesystem::remove(databasePath);
}

TEST_F(DDR5SimulationTest, ControllerModeRegisterReadStrictCmdMuxPendingRead)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-mrr-strict-pending.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    config.mcconfig.CmdMux = DRAMSys::Config::CmdMuxType::Strict;
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-mrr-strict-pending";

    const sc_time limit(2, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5MrrStrictPendingSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager, true);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest firstRead;
        firstRead.startTime = sc_time(0, SC_NS);
        initiator.append(firstRead);

        Ddr5InitiatorRequest pendingMrr;
        pendingMrr.startTime = sc_time(5, SC_NS);
        pendingMrr.modeRegisterRead = true;
        pendingMrr.modeRegister = 0;
        initiator.append(pendingMrr);

        Ddr5InitiatorRequest secondRead;
        secondRead.startTime = sc_time(10, SC_NS);
        initiator.append(secondRead);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        EXPECT_EQ(initiator.responseTimes.size(), 3U);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    auto query = [&](const std::string& sql)
    {
        std::vector<std::pair<int, long long>> rows;
        sqlite3_stmt* statement = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr), SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.emplace_back(sqlite3_column_int(statement, 0),
                              sqlite3_column_int64(statement, 1));
        }
        sqlite3_finalize(statement);
        return rows;
    };

    const auto mrrCount = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'MRR'");
    ASSERT_EQ(mrrCount.size(), 1U);
    EXPECT_EQ(mrrCount[0].first, 1);

    const auto readCount = query(
        "SELECT COUNT(*), 0 FROM command_strobes cs "
        "JOIN commands c ON c.id = cs.command_id WHERE c.name = 'RD'");
    ASSERT_EQ(readCount.size(), 1U);
    EXPECT_EQ(readCount[0].first, 2);

    const auto readsBeforeMrr = query(
        "SELECT COUNT(*), 0 FROM command_strobes rd_cs "
        "JOIN commands rd_cmd ON rd_cmd.id = rd_cs.command_id "
        "JOIN command_strobes mrr_cs ON mrr_cs.id != rd_cs.id "
        "JOIN commands mrr_cmd ON mrr_cmd.id = mrr_cs.command_id "
        "WHERE rd_cmd.name = 'RD' AND mrr_cmd.name = 'MRR' "
        "AND rd_cs.begin < mrr_cs.begin");
    ASSERT_EQ(readsBeforeMrr.size(), 1U);
    EXPECT_EQ(readsBeforeMrr[0].first, 2);

    sqlite3_close(db);
    std::filesystem::remove(databasePath);
}

TEST_F(DDR5SimulationTest, AnalogTrainingRunsBeforeFirstRankAccess)
{
    using sc_core::SC_NS;
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-analog-training.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::NoRefresh;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-analog-training";
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memtimingspec.PHY_DriveImpedance = 50.0;
    raw.memtimingspec.PHY_Crosstalk = 0.1;
    raw.memtimingspec.PHY_Jitter = 0.1;
    raw.memtimingspec.PHY_MinEyeHeight = 0.3;
    raw.memtimingspec.PHY_MinEyeWidth = 0.1;
    raw.memtimingspec.PHY_AnalogTraining = 1;
    raw.memimpedancespec.ca_termination = true;
    raw.memimpedancespec.ca_R_eq = 50.0;
    raw.memimpedancespec.rdq_termination = true;
    raw.memimpedancespec.rdq_R_eq = 50.0;
    raw.memimpedancespec.rdqs_termination = true;
    raw.memimpedancespec.rdqs_R_eq = 50.0;
    raw.memimpedancespec.wdq_termination = true;
    raw.memimpedancespec.wdq_R_eq = 50.0;
    raw.memimpedancespec.wdqs_termination = true;
    raw.memimpedancespec.wdqs_R_eq = 50.0;
    DRAMSys::MemSpecDDR5 memSpec(raw);
    EXPECT_TRUE(memSpec.usesAnalogTraining());

    const sc_time limit(5, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5AnalogTrainingSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest read;
        read.startTime = sc_time(0, SC_NS);
        read.address = 1ULL << 33;
        initiator.append(read);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        EXPECT_EQ(initiator.responseTimes.size(), 1U);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    struct StrobeRow
    {
        std::string name;
        long long begin;
        int rank;
    };
    std::vector<StrobeRow> rows;
    {
        sqlite3_stmt* statement = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db,
                      "SELECT c.name, cs.begin, cs.rank FROM command_strobes cs "
                      "JOIN commands c ON c.id = cs.command_id "
                      "ORDER BY cs.begin, cs.id",
                      -1,
                      &statement,
                      nullptr),
                  SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            const auto* name = sqlite3_column_text(statement, 0);
            rows.push_back({name != nullptr ? reinterpret_cast<const char*>(name) : "",
                            sqlite3_column_int64(statement, 1),
                            sqlite3_column_int(statement, 2)});
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    auto isTraining = [](const std::string& name)
    {
        return name == "MPC" || name == "MRW" || name == "VREFCA" || name == "VREFCS";
    };
    std::vector<std::string> trainingNames;
    bool foundRank1Act = false;
    long long firstActBegin = 0;
    for (const StrobeRow& row : rows)
    {
        if (isTraining(row.name))
        {
            EXPECT_EQ(row.rank, 1) << "training command " << row.name;
            trainingNames.push_back(row.name);
        }
        if (row.name == "ACT" && row.rank == 1 && !foundRank1Act)
        {
            foundRank1Act = true;
            firstActBegin = row.begin;
        }
    }
    EXPECT_TRUE(foundRank1Act);
    const std::vector<std::string> expectedTraining = {
        "MPC", "MPC", "MPC", "MPC", "MPC",
        "VREFCA", "VREFCS", "MRW", "MPC", "MPC"};
    EXPECT_EQ(trainingNames, expectedTraining);
    for (const StrobeRow& row : rows)
    {
        if (isTraining(row.name))
            EXPECT_LT(row.begin, firstActBegin)
                << "training command " << row.name << " after ACT";
    }
}

TEST_F(DDR5SimulationTest, AnalogTrainingWaitsForPendingSelfRefreshExit)
{
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-analog-training-pending.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config =
        DRAMSys::Config::from_path("ddr5/config-2rank.json");
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::SameBank;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::Staggered;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-analog-training-pending";
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memtimingspec.PHY_AnalogTraining = 1;
    DRAMSys::MemSpecDDR5 memSpec(raw);
    EXPECT_TRUE(memSpec.usesAnalogTraining());

    const sc_time requestTime(2, SC_US);
    const sc_time limit(10, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5AnalogTrainingPendingSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest read;
        read.startTime = requestTime;
        read.address = 1ULL << 33;
        initiator.append(read);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        ASSERT_EQ(initiator.responseTimes.size(), 1U);
        EXPECT_GT(initiator.responseTimes[0], requestTime);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    struct StrobeRow
    {
        std::string name;
        long long begin;
        int rank;
    };
    std::vector<StrobeRow> rows;
    {
        sqlite3_stmt* statement = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db,
                      "SELECT c.name, cs.begin, cs.rank FROM command_strobes cs "
                      "JOIN commands c ON c.id = cs.command_id "
                      "ORDER BY cs.begin, cs.id",
                      -1,
                      &statement,
                      nullptr),
                  SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            const auto* name = sqlite3_column_text(statement, 0);
            rows.push_back({name != nullptr ? reinterpret_cast<const char*>(name) : "",
                            sqlite3_column_int64(statement, 1),
                            sqlite3_column_int(statement, 2)});
        }
        sqlite3_finalize(statement);
    }
    long long readResponseBegin = -1;
    {
        sqlite3_stmt* statement = nullptr;
        const char* query =
            "SELECT nt.timestamp FROM command_strobes cs "
            "JOIN commands c ON c.id = cs.command_id "
            "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
            "JOIN phases p ON p.id = nt.phase_id "
            "WHERE c.name = 'RD' AND p.name = 'BEGIN_RESP' "
            "ORDER BY cs.begin LIMIT 1";
        ASSERT_EQ(sqlite3_prepare_v2(db, query, -1, &statement, nullptr), SQLITE_OK);
        if (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
            readResponseBegin = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    auto isTraining = [](const std::string& name)
    {
        return name == "MPC" || name == "MRW" || name == "VREFCA" || name == "VREFCS";
    };
    std::vector<std::string> trainingNames;
    long long firstTrainingBegin = -1;
    long long lastTrainingBegin = -1;
    for (const StrobeRow& row : rows)
    {
        if (!isTraining(row.name))
            continue;
        EXPECT_EQ(row.rank, 1) << "training command " << row.name;
        trainingNames.push_back(row.name);
        if (firstTrainingBegin < 0)
            firstTrainingBegin = row.begin;
        lastTrainingBegin = row.begin;
    }
    const std::vector<std::string> expectedTraining = {
        "MPC", "MPC", "MPC", "MPC", "MPC",
        "VREFCA", "VREFCS", "MRW", "MPC", "MPC"};
    EXPECT_EQ(trainingNames, expectedTraining);
    ASSERT_GE(firstTrainingBegin, 0);

    long long srefexBegin = -1;
    long long refabBegin = -1;
    long long firstActBegin = -1;
    long long firstReadBegin = -1;
    bool sawPdep = false;
    bool sawPdxp = false;
    bool sawSrefen = false;
    for (const StrobeRow& row : rows)
    {
        if (row.rank != 1)
            continue;
        if (row.name == "PDEP" && srefexBegin < 0)
            sawPdep = true;
        else if (row.name == "PDXP" && srefexBegin < 0)
            sawPdxp = true;
        else if (row.name == "SREFEN" && srefexBegin < 0)
            sawSrefen = true;
        else if (row.name == "SREFEX" && srefexBegin < 0)
            srefexBegin = row.begin;
        else if (row.name == "REFAB" && srefexBegin >= 0 && refabBegin < 0 &&
                 row.begin > srefexBegin)
            refabBegin = row.begin;
        else if (row.name == "ACT" && firstActBegin < 0)
            firstActBegin = row.begin;
        else if (row.name == "RD" && firstReadBegin < 0)
            firstReadBegin = row.begin;
    }

    EXPECT_TRUE(sawPdep);
    EXPECT_TRUE(sawPdxp);
    EXPECT_TRUE(sawSrefen);
    ASSERT_GE(srefexBegin, 0) << "rank 1 did not leave self-refresh";
    EXPECT_GE(srefexBegin, static_cast<long long>(requestTime.value()));
    ASSERT_GE(refabBegin, 0) << "missing REFAB after SREFEX";
    EXPECT_LT(srefexBegin, firstTrainingBegin);
    EXPECT_LT(refabBegin, firstTrainingBegin);
    ASSERT_GE(firstActBegin, 0);
    EXPECT_GT(firstActBegin, lastTrainingBegin);
    ASSERT_GE(firstReadBegin, 0);
    EXPECT_GT(firstReadBegin, lastTrainingBegin);
    ASSERT_GE(readResponseBegin, 0);
    EXPECT_GT(readResponseBegin, lastTrainingBegin);
}

TEST_F(DDR5SimulationTest, AnalogTrainingDefersPeriodicRefresh)
{
    using sc_core::SC_US;
    using sc_core::sc_time;

    constexpr const char* databasePath = "ddr5-analog-training-refresh.tdb";
    std::filesystem::remove(databasePath);

    DRAMSys::Config::Configuration config = DRAMSys::Config::from_path("ddr5/config.json");
    config.mcconfig.RefreshPolicy = DRAMSys::Config::RefreshPolicyType::AllBank;
    config.mcconfig.PowerDownPolicy = DRAMSys::Config::PowerDownPolicyType::NoPowerDown;
    config.mcconfig.RefreshManagement = false;
    config.simconfig.DatabaseRecording = true;
    config.simconfig.PowerAnalysis = false;
    config.simulationid = "ddr5-analog-training-refresh";
    auto& raw = std::get<DRAMUtils::MemSpec::MemSpecDDR5>(config.memspec.getVariant());
    raw.memtimingspec.PHY_AnalogTraining = 1;
    DRAMSys::MemSpecDDR5 memSpec(raw);
    EXPECT_TRUE(memSpec.usesAnalogTraining());

    const sc_time requestTime(3, SC_US);
    const sc_time limit(10, SC_US);
    {
        DRAMSys::DRAMSys dramsys("DDR5AnalogTrainingRefreshSimulation", config);
        DRAMSys::PhysicalStorage storage(dramsys.memorySize());
        dramsys.setBackingStore(storage.data());
        DRAMSys::MemoryManager memoryManager(true);
        Ddr5SequenceInitiator initiator("initiator", memoryManager);
        initiator.iSocket.bind(dramsys.tSocket);

        Ddr5InitiatorRequest read;
        read.startTime = requestTime;
        initiator.append(read);

        sc_core::sc_start(limit);
        EXPECT_TRUE(initiator.completed);
        EXPECT_TRUE(initiator.allOk);
        ASSERT_EQ(initiator.responseTimes.size(), 1U);
        EXPECT_GT(initiator.responseTimes[0], requestTime);
        EXPECT_LT(sc_core::sc_time_stamp(), limit);
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    struct StrobeRow
    {
        std::string name;
        long long begin;
        int rank;
    };
    std::vector<StrobeRow> rows;
    {
        sqlite3_stmt* statement = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db,
                      "SELECT c.name, cs.begin, cs.rank FROM command_strobes cs "
                      "JOIN commands c ON c.id = cs.command_id "
                      "ORDER BY cs.begin, cs.id",
                      -1,
                      &statement,
                      nullptr),
                  SQLITE_OK);
        while (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
        {
            const auto* name = sqlite3_column_text(statement, 0);
            rows.push_back({name != nullptr ? reinterpret_cast<const char*>(name) : "",
                            sqlite3_column_int64(statement, 1),
                            sqlite3_column_int(statement, 2)});
        }
        sqlite3_finalize(statement);
    }
    long long readResponseBegin = -1;
    {
        sqlite3_stmt* statement = nullptr;
        const char* query =
            "SELECT nt.timestamp FROM command_strobes cs "
            "JOIN commands c ON c.id = cs.command_id "
            "JOIN nb_transports nt ON nt.transaction_id = cs.transaction_id "
            "JOIN phases p ON p.id = nt.phase_id "
            "WHERE c.name = 'RD' AND p.name = 'BEGIN_RESP' "
            "ORDER BY cs.begin LIMIT 1";
        ASSERT_EQ(sqlite3_prepare_v2(db, query, -1, &statement, nullptr), SQLITE_OK);
        if (statement != nullptr && sqlite3_step(statement) == SQLITE_ROW)
            readResponseBegin = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    std::filesystem::remove(databasePath);

    auto isTraining = [](const std::string& name)
    {
        return name == "MPC" || name == "MRW" || name == "VREFCA" || name == "VREFCS";
    };
    std::vector<std::string> trainingNames;
    long long firstTrainingBegin = -1;
    long long lastTrainingBegin = -1;
    long long firstRefreshBegin = -1;
    long long firstActBegin = -1;
    long long firstReadBegin = -1;
    for (const StrobeRow& row : rows)
    {
        if (isTraining(row.name))
        {
            EXPECT_EQ(row.rank, 0) << "training command " << row.name;
            trainingNames.push_back(row.name);
            if (firstTrainingBegin < 0)
                firstTrainingBegin = row.begin;
            lastTrainingBegin = row.begin;
        }
        else if (row.name == "REFAB" && firstRefreshBegin < 0)
            firstRefreshBegin = row.begin;
        else if (row.name == "ACT" && firstActBegin < 0)
            firstActBegin = row.begin;
        else if (row.name == "RD" && firstReadBegin < 0)
            firstReadBegin = row.begin;
    }
    const std::vector<std::string> expectedTraining = {
        "MPC", "MPC", "MPC", "MPC", "MPC",
        "VREFCA", "VREFCS", "MRW", "MPC", "MPC"};
    EXPECT_EQ(trainingNames, expectedTraining);
    ASSERT_GE(firstTrainingBegin, 0);

    const long long refreshDue =
        static_cast<long long>(memSpec.getRefreshIntervalAB().value());
    EXPECT_LT(static_cast<long long>(requestTime.value()), refreshDue);
    EXPECT_LT(firstTrainingBegin, refreshDue);
    ASSERT_LT(refreshDue, lastTrainingBegin) << "refresh did not become due during training";
    ASSERT_GE(firstRefreshBegin, 0) << "missing REFAB";
    EXPECT_GT(firstRefreshBegin, lastTrainingBegin);
    ASSERT_GE(firstActBegin, 0);
    EXPECT_GT(firstActBegin, lastTrainingBegin);
    ASSERT_GE(firstReadBegin, 0);
    EXPECT_GT(firstReadBegin, lastTrainingBegin);
    ASSERT_GE(readResponseBegin, 0);
    EXPECT_GT(readResponseBegin, lastTrainingBegin);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
