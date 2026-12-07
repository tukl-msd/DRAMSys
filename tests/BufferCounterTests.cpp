#include <gtest/gtest.h>

#include <DRAMSys/common/dramExtensions.h>
#include <DRAMSys/controller/scheduler/BufferCounterBankwise.h>

#include <limits>
#include <tlm>

namespace
{

void initTransaction(tlm::tlm_generic_payload& trans, unsigned bank, tlm::tlm_command command)
{
    trans.set_command(command);
    DRAMSys::ControllerExtension::setExtension(trans,
                                               0,
                                               DRAMSys::Rank(0),
                                               DRAMSys::Stack(0),
                                               DRAMSys::BankGroup(0),
                                               DRAMSys::Bank(bank),
                                               DRAMSys::Row(0),
                                               DRAMSys::Column(0),
                                               8,
                                               DRAMSys::Bank(0));
}

} // namespace

TEST(BufferCounterBankwise, MultiEntryChecksAllBanks)
{
    DRAMSys::BufferCounterBankwise counter(4, 2);
    tlm::tlm_generic_payload bank0;
    tlm::tlm_generic_payload bank1;
    initTransaction(bank0, 0, tlm::TLM_READ_COMMAND);
    initTransaction(bank1, 1, tlm::TLM_READ_COMMAND);

    for (unsigned i = 0; i < 3; ++i)
        counter.storeRequest(bank1);
    counter.storeRequest(bank0);

    EXPECT_TRUE(counter.hasBufferSpace(1));
    EXPECT_FALSE(counter.hasBufferSpace(2));

    counter.removeRequest(bank1);
    EXPECT_TRUE(counter.hasBufferSpace(2));
}

TEST(BufferCounterBankwise, FullBankNotMaskedByAnotherBank)
{
    DRAMSys::BufferCounterBankwise counter(4, 2);
    tlm::tlm_generic_payload bank0;
    tlm::tlm_generic_payload bank1;
    initTransaction(bank0, 0, tlm::TLM_READ_COMMAND);
    initTransaction(bank1, 1, tlm::TLM_WRITE_COMMAND);

    for (unsigned i = 0; i < 4; ++i)
        counter.storeRequest(bank1);
    counter.storeRequest(bank0);

    EXPECT_FALSE(counter.hasBufferSpace(1));

    counter.removeRequest(bank1);
    EXPECT_TRUE(counter.hasBufferSpace(1));
}

TEST(BufferCounterBankwise, RejectsEntriesExceedingBufferSize)
{
    DRAMSys::BufferCounterBankwise counter(4, 2);
    tlm::tlm_generic_payload bank0;
    initTransaction(bank0, 0, tlm::TLM_READ_COMMAND);

    EXPECT_TRUE(counter.hasBufferSpace(4));
    EXPECT_FALSE(counter.hasBufferSpace(5));
    EXPECT_FALSE(counter.hasBufferSpace(std::numeric_limits<unsigned>::max()));

    counter.storeRequest(bank0);
    EXPECT_TRUE(counter.hasBufferSpace(3));
    EXPECT_FALSE(counter.hasBufferSpace(4));
    EXPECT_FALSE(counter.hasBufferSpace(std::numeric_limits<unsigned>::max()));
}
