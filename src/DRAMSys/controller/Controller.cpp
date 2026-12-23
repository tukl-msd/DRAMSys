/*
 * Copyright (c) 2019, RPTU Kaiserslautern-Landau
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
 * OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Authors:
 *    Lukas Steiner
 *    Derek Christ
 *    Marco Mörz
 *    Thomas Zimmermann
 */

#include "Controller.h"

#include "DRAMSys/common/dramExtensions.h"
#include "DRAMSys/controller/McConfig.h"
#include "DRAMSys/controller/checker/CheckerIF.h"
#include "DRAMSys/controller/cmdmux/CmdMuxOldest.h"
#include "DRAMSys/controller/cmdmux/CmdMuxStrict.h"
#include "DRAMSys/controller/powerdown/PowerDownManagerDummy.h"
#include "DRAMSys/controller/powerdown/PowerDownManagerStaggered.h"
#include "DRAMSys/controller/refresh/RefreshManagerAllBank.h"
#include "DRAMSys/controller/refresh/RefreshManagerDualBank.h"
#include "DRAMSys/controller/refresh/RefreshManagerDummy.h"
#include "DRAMSys/controller/refresh/RefreshManagerPer2Bank.h"
#include "DRAMSys/controller/refresh/RefreshManagerPerBank.h"
#include "DRAMSys/controller/refresh/RefreshManagerSameBank.h"
#include "DRAMSys/controller/respqueue/RespQueueFifo.h"
#include "DRAMSys/controller/respqueue/RespQueueReorder.h"
#include "DRAMSys/controller/scheduler/SchedulerFifo.h"
#include "DRAMSys/controller/scheduler/SchedulerFrFcfs.h"
#include "DRAMSys/controller/scheduler/SchedulerFrFcfsGrp.h"
#include "DRAMSys/controller/scheduler/SchedulerGrpFrFcfs.h"
#include "DRAMSys/controller/scheduler/SchedulerGrpFrFcfsWm.h"
#include "DRAMSys/ecc/InlineEcc.h"
#include "DRAMSys/simulation/Phy.h"
#include "DRAMSys/statistics/Stat.h"

#include "DRAMSys/controller/checker/CheckerDDR3.h"    // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerDDR4.h"    // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerGDDR5.h"   // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerGDDR5X.h"  // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerGDDR6.h"   // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerHBM2.h"    // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerLPDDR4.h"  // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerSTTMRAM.h" // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerWideIO.h"  // IWYU pragma: keep
#include "DRAMSys/controller/checker/CheckerWideIO2.h" // IWYU pragma: keep
#include <fmt/format.h>
#ifdef DDR5_SIM
#include "DRAMSys/controller/checker/CheckerDDR5.h" // IWYU pragma: keep
#endif
#ifdef LPDDR5_SIM
#include "DRAMSys/controller/checker/CheckerLPDDR5.h" // IWYU pragma: keep
#endif
#ifdef LPDDR6_SIM
#include "DRAMSys/controller/checker/CheckerLPDDR6.h" // IWYU pragma: keep
#endif
#ifdef HBM3_4_SIM
#include "DRAMSys/controller/checker/CheckerHBM3_4.h" // IWYU pragma: keep
#endif

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

using namespace sc_core;
using namespace tlm;

namespace DRAMSys
{

Controller::Controller(const sc_module_name& name,
                       int controllerID,
                       const McConfig& config,
                       const MemSpec& memSpec,
                       const SimConfig& simConfig,
                       const AddressDecoder& addressDecoder,
                       CheckerIF& checker,
                       const Phy& phy) :
    sc_module(name),
    config(config),
    memSpec(memSpec),
    simConfig(simConfig),
    addressDecoder(addressDecoder),
    checker(checker),
    phy(phy),
    controllerID(controllerID),
    gearing(config.gearing),
    windowSizeTime(simConfig.windowSize * memSpec.tCK),
    numberOfBeatsServed(memSpec.ranksPerChannel, 0),
    memoryManager(false),
    stats(*this)
{
    if (simConfig.databaseRecording)
    {
        SC_THREAD(recordBufferDepth);
    }

    SC_METHOD(controllerMethod);
    sensitive << beginReqEvent << endRespEvent << controllerEvent << dataResponseEvent;

    tSocket.register_nb_transport_fw(this, &Controller::nb_transport_fw);
    tSocket.register_transport_dbg(this, &Controller::transport_dbg);
    tSocket.register_b_transport(this, &Controller::b_transport);

    idleTimeCollector.start();

    ranksNumberOfPayloads = ControllerVector<Rank, unsigned>(memSpec.ranksPerChannel);
    pendingModeRegisterReads =
        ControllerVector<Rank, std::deque<PendingModeRegisterRead>>(memSpec.ranksPerChannel);
    analogTrainingStates =
        ControllerVector<Rank, AnalogTrainingState>(memSpec.ranksPerChannel);
#ifdef DDR5_SIM
    if (const auto* ddr5Spec = dynamic_cast<const MemSpecDDR5*>(&memSpec);
        ddr5Spec != nullptr && ddr5Spec->usesAnalogTraining())
    {
        analogTrainingEnabled = true;
        analogTrainingCommands = ddr5Spec->getAnalogTrainingCommands();
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            auto payload = std::make_unique<tlm_generic_payload>();
            setUpDummy(*payload, UINT64_MAX - rankID - 1024, Rank(rankID));
            analogTrainingStates[Rank(rankID)].payload = std::move(payload);
        }
    }
#endif
    prechargeAllPayloads.reserve(memSpec.ranksPerChannel);
    for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
    {
        auto payload = std::make_unique<tlm_generic_payload>();
        setUpDummy(*payload, UINT64_MAX - rankID, Rank(rankID));
        prechargeAllPayloads.push_back(std::move(payload));
    }

    // instantiate scheduler and command mux
    if (config.scheduler == McConfig::Scheduler::Fifo)
        scheduler = std::make_unique<SchedulerFifo>(config, memSpec);
    else if (config.scheduler == McConfig::Scheduler::FrFcfs)
        scheduler = std::make_unique<SchedulerFrFcfs>(config, memSpec);
    else if (config.scheduler == McConfig::Scheduler::FrFcfsGrp)
        scheduler = std::make_unique<SchedulerFrFcfsGrp>(config, memSpec);
    else if (config.scheduler == McConfig::Scheduler::GrpFrFcfs)
        scheduler = std::make_unique<SchedulerGrpFrFcfs>(config, memSpec);
    else if (config.scheduler == McConfig::Scheduler::GrpFrFcfsWm)
        scheduler = std::make_unique<SchedulerGrpFrFcfsWm>(config, memSpec);

    if (config.cmdMux == McConfig::CmdMux::Oldest)
    {
        if (memSpec.hasRasAndCasBus())
            cmdMux = std::make_unique<CmdMuxOldestRasCas>(memSpec);
        else
            cmdMux = std::make_unique<CmdMuxOldest>(memSpec);
    }
    else if (config.cmdMux == McConfig::CmdMux::Strict)
    {
        if (memSpec.hasRasAndCasBus())
            cmdMux = std::make_unique<CmdMuxStrictRasCas>(memSpec);
        else
            cmdMux = std::make_unique<CmdMuxStrict>(memSpec);
    }

    if (config.respQueue == McConfig::RespQueue::Fifo)
        respQueue = std::make_unique<RespQueueFifo>();
    else if (config.respQueue == McConfig::RespQueue::Reorder)
        respQueue = std::make_unique<RespQueueReorder>();

    // instantiate bank machines (one per bank)
    if (config.pagePolicy == McConfig::PagePolicy::Open)
    {
        for (unsigned bankID = 0; bankID < memSpec.banksPerChannel; bankID++)
            bankMachines.push_back(
                std::make_unique<BankMachineOpen>(config, memSpec, *scheduler, Bank(bankID)));
    }
    else if (config.pagePolicy == McConfig::PagePolicy::OpenAdaptive)
    {
        for (unsigned bankID = 0; bankID < memSpec.banksPerChannel; bankID++)
            bankMachines.push_back(std::make_unique<BankMachineOpenAdaptive>(
                config, memSpec, *scheduler, Bank(bankID)));
    }
    else if (config.pagePolicy == McConfig::PagePolicy::Closed)
    {
        for (unsigned bankID = 0; bankID < memSpec.banksPerChannel; bankID++)
            bankMachines.push_back(
                std::make_unique<BankMachineClosed>(config, memSpec, *scheduler, Bank(bankID)));
    }
    else if (config.pagePolicy == McConfig::PagePolicy::ClosedAdaptive)
    {
        for (unsigned bankID = 0; bankID < memSpec.banksPerChannel; bankID++)
            bankMachines.push_back(std::make_unique<BankMachineClosedAdaptive>(
                config, memSpec, *scheduler, Bank(bankID)));
    }

    bankMachinesOnRank = ControllerVector<Rank, ControllerVector<Bank, BankMachine*>>(
        memSpec.ranksPerChannel, ControllerVector<Bank, BankMachine*>(memSpec.banksPerRank));
    for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
    {
        for (unsigned bankID = 0; bankID < memSpec.banksPerRank; bankID++)
            bankMachinesOnRank[Rank(rankID)][Bank(bankID)] =
                bankMachines[Bank(rankID * memSpec.banksPerRank + bankID)].get();
    }

    // instantiate power-down managers (one per rank)
    if (config.powerDownPolicy == McConfig::PowerDownPolicy::NoPowerDown)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
            powerDownManagers.push_back(std::make_unique<PowerDownManagerDummy>());
    }
    else if (config.powerDownPolicy == McConfig::PowerDownPolicy::Staggered)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            powerDownManagers.push_back(std::make_unique<PowerDownManagerStaggered>(
                bankMachinesOnRank[Rank(rankID)], Rank(rankID)));
        }
    }

    // instantiate refresh managers (one per rank)
    if (config.refreshPolicy == McConfig::RefreshPolicy::NoRefresh)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
            refreshManagers.push_back(std::make_unique<RefreshManagerDummy>());
    }
    else if (config.refreshPolicy == McConfig::RefreshPolicy::AllBank)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            refreshManagers.push_back(
                std::make_unique<RefreshManagerAllBank>(config,
                                                        memSpec,
                                                        bankMachinesOnRank[Rank(rankID)],
                                                        *powerDownManagers[Rank(rankID)],
                                                        Rank(rankID)));
        }
    }
    else if (config.refreshPolicy == McConfig::RefreshPolicy::SameBank)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            refreshManagers.push_back(
                std::make_unique<RefreshManagerSameBank>(config,
                                                         memSpec,
                                                         bankMachinesOnRank[Rank(rankID)],
                                                         *powerDownManagers[Rank(rankID)],
                                                         Rank(rankID)));
        }
    }
    else if (config.refreshPolicy == McConfig::RefreshPolicy::PerBank)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            // TODO: remove bankMachines in constructor
            refreshManagers.push_back(
                std::make_unique<RefreshManagerPerBank>(config,
                                                        memSpec,
                                                        bankMachinesOnRank[Rank(rankID)],
                                                        *powerDownManagers[Rank(rankID)],
                                                        Rank(rankID)));
        }
    }
    else if (config.refreshPolicy == McConfig::RefreshPolicy::Per2Bank)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            // TODO: remove bankMachines in constructor
            refreshManagers.push_back(
                std::make_unique<RefreshManagerPer2Bank>(config,
                                                         memSpec,
                                                         bankMachinesOnRank[Rank(rankID)],
                                                         *powerDownManagers[Rank(rankID)],
                                                         Rank(rankID)));
        }
    }
    else if (config.refreshPolicy == McConfig::RefreshPolicy::DualBank)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            // TODO: remove bankMachines in constructor
            refreshManagers.push_back(
                std::make_unique<RefreshManagerDualBank>(config,
                                                         memSpec,
                                                         bankMachinesOnRank[Rank(rankID)],
                                                         *powerDownManagers[Rank(rankID)],
                                                         Rank(rankID)));
        }
    }
    else
        SC_REPORT_FATAL("Controller", "Selected refresh mode not supported!");

    slidingAverageBufferDepth = std::vector<sc_time>(scheduler->getBufferDepth().size());
    windowAverageBufferDepth = std::vector<double>(scheduler->getBufferDepth().size());
}

void Controller::registerIdleCallback(std::function<void()> idleCallback)
{
    this->idleCallback = std::move(idleCallback);
}

void Controller::recordBufferDepth()
{
    while (true)
    {
        wait(windowSizeTime);

        for (std::size_t index = 0; index < slidingAverageBufferDepth.size(); index++)
        {
            windowAverageBufferDepth[index] = slidingAverageBufferDepth[index] / windowSizeTime;
            slidingAverageBufferDepth[index] = SC_ZERO_TIME;
        }
    }
}

bool Controller::rankBanksPrecharged(Rank rank) const
{
    for (const auto* it : bankMachinesOnRank[rank])
    {
        if (it->isActivated())
            return false;
    }
    return true;
}

std::optional<ReadyCommand> Controller::getPendingModeRegisterReadCommand(Rank rank)
{
    if (pendingModeRegisterReads[rank].empty() ||
        ranksNumberOfPayloads[rank] != pendingModeRegisterReads[rank].size())
        return std::nullopt;

    if (!rankBanksPrecharged(rank))
    {
        return ReadyCommand{Command::PREAB,
                            prechargeAllPayloads[static_cast<std::size_t>(rank)].get(),
                            SC_ZERO_TIME};
    }
    const auto& pending = pendingModeRegisterReads[rank].front();
    ControllerExtension::setChannelPayloadID(*pending.trans, nextChannelPayloadIDToAppend);
    return ReadyCommand{pending.command, pending.trans, SC_ZERO_TIME};
}

void Controller::startAnalogTraining(Rank rank)
{
    if (!analogTrainingEnabled)
        return;
    auto& state = analogTrainingStates[rank];
    if (state.state == AnalogTrainingState::State::Idle)
        state.state = AnalogTrainingState::State::Active;
}

std::optional<ReadyCommand> Controller::getNextAnalogTrainingCommand(Rank rank)
{
    if (!analogTrainingEnabled)
        return std::nullopt;
    const auto& state = analogTrainingStates[rank];
    if (state.state != AnalogTrainingState::State::Active ||
        state.nextCommand >= analogTrainingCommands.size())
        return std::nullopt;
    return ReadyCommand{analogTrainingCommands[state.nextCommand],
                        state.payload.get(),
                        SC_ZERO_TIME};
}

bool Controller::isAnalogTrainingPayload(const tlm::tlm_generic_payload& trans) const
{
    if (!analogTrainingEnabled)
        return false;
    for (const auto& state : analogTrainingStates)
    {
        if (state.payload.get() == &trans)
            return true;
    }
    return false;
}

sc_time Controller::getResponseDelay(Command command, const tlm_generic_payload& trans) const
{
    const bool readCommand = command == Command::MRR || trans.is_read();
    sc_time responseDelay = config.phyDelayFw +
                            memSpec.getIntervalOnDataStrobe(command, trans).end +
                            (readCommand ? config.phyDelayBw : SC_ZERO_TIME) +
                            config.thinkDelayBw;
#ifdef DDR5_SIM
    if (dynamic_cast<const MemSpecDDR5*>(&memSpec) != nullptr)
    {
        responseDelay = phy.getHostDataStrobeInterval(command, trans).end + config.thinkDelayBw;
        if (!readCommand)
            responseDelay += phy.getPhyWriteDelay(trans);
    }
#endif
    return responseDelay;
}

void Controller::controllerMethod()
{
    // Compute and report BufferDepth
    if (simConfig.databaseRecording && simConfig.enableWindowing)
    {
        sc_time timeDiff = sc_time_stamp() - lastTimeCalled;
        lastTimeCalled = sc_time_stamp();
        const std::vector<unsigned>& bufferDepth = scheduler->getBufferDepth();

        for (std::size_t index = 0; index < slidingAverageBufferDepth.size(); index++)
            slidingAverageBufferDepth[index] += bufferDepth[index] * timeDiff;
    }

    if (isFullCycle(sc_time_stamp(), memSpec.tCK * gearing))
    {
        // (1) Finish last response (END_RESP) and start new response (BEGIN_RESP)
        manageResponses();

        // (2) Insert new request into scheduler and send END_REQ or use backpressure
        manageRequests(SC_ZERO_TIME);
    }

    // (3) Start refresh and power-down managers to issue requests for the current time
    for (auto& it : refreshManagers)
        it->evaluate();
    for (auto& it : powerDownManagers)
        it->evaluate();

    // clear command buffer
    std::vector<ReadyCommand> readyCommands;

    // (4) Collect all ready commands from BMs, RMs and PDMs
    for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
    {
        Rank rank = Rank(rankID);
        if (analogTrainingEnabled &&
            analogTrainingStates[rank].state == AnalogTrainingState::State::Active)
        {
            auto exitCommand = powerDownManagers[rank]->getNextCommand();
            if (exitCommand.command != Command::NOP)
            {
                readyCommands.emplace_back(exitCommand);
            }
            else
            {
                auto trainingCommand = getNextAnalogTrainingCommand(rank);
                if (trainingCommand.has_value())
                    readyCommands.emplace_back(*trainingCommand);
            }
            continue;
        }

        // (4.1) Check for power-down commands (PDEA/PDEP/SREFEN or PDXA/PDXP/SREFEX)
        auto nextCommand = powerDownManagers[rank]->getNextCommand();
        if (nextCommand.command != Command::NOP)
            readyCommands.emplace_back(nextCommand);
        else
        {
            // (4.2) Check for refresh commands (PREXX or REFXX)
            nextCommand = refreshManagers[rank]->getNextCommand();
            if (nextCommand.command != Command::NOP)
                readyCommands.emplace_back(nextCommand);

            // (4.3) Check for bank commands (PREPB, ACT, RD/RDA or WR/WRA)
            for (auto* it : bankMachinesOnRank[rank])
            {
                nextCommand = it->getNextCommand();
                if (nextCommand.command != Command::NOP)
                    readyCommands.emplace_back(nextCommand);
            }

            // (4.4) Check for a pending mode-register read once rank traffic has drained
            auto mrrCommand = getPendingModeRegisterReadCommand(rank);
            if (mrrCommand.has_value())
                readyCommands.emplace_back(*mrrCommand);
        }
    }

    for (auto& it : readyCommands)
    {
        it.readyTime = checker.timeToSatisfyConstraints(it.command, *it.trans, controllerID);
    }

    // (5) Select some of the ready commands and issue it to the DRAM
    bool readyCmdBlocked = false;
    if (!readyCommands.empty())
    {
        auto selectedCommand = cmdMux->selectCommand(readyCommands);

        if (!selectedCommand.has_value() // can happen with FIFO strict
            || selectedCommand->readyTime != sc_time_stamp())
        {
            readyCmdBlocked = true;
        }
        else
        {
            Command command = selectedCommand->command;
            tlm_generic_payload* trans = selectedCommand->trans;

            Rank rank = ControllerExtension::getRank(*trans);
            Bank bank = ControllerExtension::getBank(*trans);
            const bool analogTrainingCommand = isAnalogTrainingPayload(*trans);

            // update
            if (command.isRankCommand())
            {
                for (auto* it : bankMachinesOnRank[rank])
                    it->update(command);
            }
            else if (command.isGroupCommand())
            {
                for (std::size_t bankID = (static_cast<std::size_t>(bank) % memSpec.banksPerGroup);
                     bankID < memSpec.banksPerRank;
                     bankID += memSpec.banksPerGroup)
                    bankMachinesOnRank[rank][Bank(bankID)]->update(command);
            }
            else if (command.is2BankCommand())
            {
                bankMachines[bank]->update(command);
                bankMachines[Bank(static_cast<std::size_t>(bank) + memSpec.getPer2BankOffset())]
                    ->update(command);
            }
            else if (command.isDualBankCommand())
            {
                Bank dualBank = ControllerExtension::getDualBank(*trans);
                bankMachines[bank]->update(command);
                bankMachines[dualBank]->update(command);
            }
            else // if (isBankCommand(command))
                bankMachines[bank]->update(command);

            cmdMux->update(command);

            refreshManagers[rank]->update(command);
            powerDownManagers[rank]->update(command);
            checker.insert(command, *trans, controllerID);

            if (command == Command::ACT)
            {
                numberOfActivates++;
            }

            sc_time commandDelay = config.phyDelayFw;
#ifdef DDR5_SIM
            const auto* ddr5Spec = dynamic_cast<const MemSpecDDR5*>(&memSpec);
            if (ddr5Spec != nullptr)
            {
                const std::size_t dimmRelative =
                    static_cast<std::size_t>(rank) / ddr5Spec->ranksPerDIMM;
                // The Phy block adds the per-DIMM PHY command delay on the transport path.
                commandDelay = ddr5Spec->tRCDLatency[dimmRelative];
            }
#endif
            if (command.isCasCommand())
            {
                numberOfCasCommands++;

                AccessType newAccessType = trans->is_read() ? AccessType::Read : AccessType::Write;
                if (lastAccessType != newAccessType)
                {
                    lastAccessType = newAccessType;
                    numberOfReadWriteSwitches++;
                }

                scheduler->removeRequest(*trans);
                manageRequests(config.thinkDelayFw);

                respQueue->insertPayload(trans,
                                         sc_time_stamp() + getResponseDelay(command, *trans));

                sc_time triggerTime = respQueue->getTriggerTime();
                if (triggerTime != sc_max_time())
                    dataResponseEvent.notify(triggerTime - sc_time_stamp());

                ranksNumberOfPayloads[rank]--; // TODO: move to a different place?
            }
            else if (command == Command::MRR)
            {
                auto& pending = pendingModeRegisterReads[rank];
                assert(!pending.empty() && pending.front().trans == trans);
                pending.pop_front();
                nextChannelPayloadIDToAppend++;

                respQueue->insertPayload(trans,
                                         sc_time_stamp() + getResponseDelay(command, *trans));
                sc_time triggerTime = respQueue->getTriggerTime();
                if (triggerTime != sc_max_time())
                    dataResponseEvent.notify(triggerTime - sc_time_stamp());

                ranksNumberOfPayloads[rank]--;
            }
            else if (analogTrainingCommand)
            {
                auto& state = analogTrainingStates[rank];
                state.nextCommand++;
                if (state.nextCommand >= analogTrainingCommands.size())
                    state.state = AnalogTrainingState::State::Done;
            }
            if (ranksNumberOfPayloads[rank] == 0)
                powerDownManagers[rank]->triggerEntry();

            auto delay = commandDelay;
            CommandExtension ext{command, static_cast<Channel>(controllerID)};
            trans->set_extension<CommandExtension>(&ext);
            iSocket->b_transport(*trans, delay);
            trans->clear_extension<CommandExtension>();
        }
    }

    // (6) Restart bank machines, refresh managers and power-down managers to issue new requests for
    // the future
    sc_time timeForNextTrigger = sc_max_time();
    sc_time localTime;
    for (auto& it : bankMachines)
    {
        it->evaluate();
        auto nextCommand = it->getNextCommand();
        if (nextCommand.command != Command::NOP)
        {
            localTime = checker.timeToSatisfyConstraints(
                nextCommand.command, *nextCommand.trans, controllerID);
            if (!(localTime == sc_time_stamp() && readyCmdBlocked))
                timeForNextTrigger = std::min(timeForNextTrigger, localTime);
        }
    }
    for (auto& it : refreshManagers)
    {
        it->evaluate();
        auto nextCommand = it->getNextCommand();
        if (nextCommand.command != Command::NOP)
        {
            localTime = checker.timeToSatisfyConstraints(
                nextCommand.command, *nextCommand.trans, controllerID);
            if (!(localTime == sc_time_stamp() && readyCmdBlocked))
                timeForNextTrigger = std::min(timeForNextTrigger, localTime);
        }
        else
        {
            localTime = it->getTimeForNextTrigger();
            if (localTime > sc_time_stamp())
                timeForNextTrigger = std::min(timeForNextTrigger, localTime);
        }
    }
    for (auto& it : powerDownManagers)
    {
        it->evaluate();
        auto nextCommand = it->getNextCommand();
        if (nextCommand.command != Command::NOP)
        {
            localTime = checker.timeToSatisfyConstraints(
                nextCommand.command, *nextCommand.trans, controllerID);
            if (!(localTime == sc_time_stamp() && readyCmdBlocked))
                timeForNextTrigger = std::min(timeForNextTrigger, localTime);
        }
    }
    for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
    {
        auto nextCommand = getPendingModeRegisterReadCommand(Rank(rankID));
        if (nextCommand.has_value())
        {
            localTime = checker.timeToSatisfyConstraints(
                nextCommand->command, *nextCommand->trans, controllerID);
            if (!(localTime == sc_time_stamp() && readyCmdBlocked))
                timeForNextTrigger = std::min(timeForNextTrigger, localTime);
        }
    }
    if (analogTrainingEnabled)
    {
        for (unsigned rankID = 0; rankID < memSpec.ranksPerChannel; rankID++)
        {
            auto nextCommand = getNextAnalogTrainingCommand(Rank(rankID));
            if (nextCommand.has_value())
            {
                localTime = checker.timeToSatisfyConstraints(
                    nextCommand->command, *nextCommand->trans, controllerID);
                if (!(localTime == sc_time_stamp() && readyCmdBlocked))
                    timeForNextTrigger = std::min(timeForNextTrigger, localTime);
            }
        }
    }

    if (timeForNextTrigger != sc_max_time())
        controllerEvent.notify(timeForNextTrigger - sc_time_stamp());
}

tlm_sync_enum
Controller::nb_transport_fw(tlm_generic_payload& trans, tlm_phase& phase, sc_time& delay)
{
    if (phase == BEGIN_REQ)
    {
        transToAcquire.payload = &trans;
        transToAcquire.arrival = sc_time_stamp() + delay + config.thinkDelayFw;

        numberOfRequests++;
        if (trans.is_read())
            numberOfReadRequests++;
        else if (trans.is_write())
            numberOfWriteRequests++;

        beginReqEvent.notify(delay + config.thinkDelayFw);
    }
    else if (phase == END_RESP)
    {
        transToRelease.arrival = sc_time_stamp() + delay;
        endRespEvent.notify(delay);
    }
    else
        SC_REPORT_FATAL("Controller",
                        "nb_transport_fw in controller was triggered with unknown phase");

    PRINTDEBUGMESSAGE(name(),
                      "[fw] " + getPhaseName(phase) + " notification in " + delay.to_string());

    return TLM_ACCEPTED;
}

void Controller::b_transport(tlm_generic_payload& trans, sc_time& delay)
{
    static bool printedWarning = false;

    if (!printedWarning)
    {
        SC_REPORT_WARNING("DRAMSys",
                          "Use the blocking mode of DRAMSys with caution. The simulated timings do "
                          "not reflect the real system!");
        printedWarning = true;
    }

    const auto* requestCommand = trans.get_extension<CommandExtension>();
    const bool modeRegisterRead =
        requestCommand != nullptr && requestCommand->command == Command::MRR;
    const Command command =
        modeRegisterRead ? requestCommand->command
                         : Command(trans.is_write() ? Command::WR : Command::RD);

    delay += trans.is_write() ? config.blockingWriteDelay : config.blockingReadDelay;

    DecodedAddress decodedAddress = addressDecoder.decodeAddress(trans.get_address());
    const unsigned burstLength = trans.get_data_length() == memSpec.maxDataBytesPerBurst
                                     ? memSpec.maxBurstLength
                                     : memSpec.defaultBurstLength;
    ControllerExtension controllerExt{nextChannelPayloadIDToAppend++,
                                      Rank(decodedAddress.rank),
                                      Stack(decodedAddress.stack),
                                      BankGroup(decodedAddress.bankgroup),
                                      Bank(decodedAddress.bank),
                                      Row(decodedAddress.row),
                                      Column(decodedAddress.column),
                                      burstLength,
                                      Bank(0)};
    trans.set_extension<ControllerExtension>(&controllerExt);

    // Create dummy command for b_transport
    CommandExtension ext{command, static_cast<Channel>(controllerID)};
    trans.set_extension<CommandExtension>(&ext);
    iSocket->b_transport(trans, delay);
    trans.clear_extension<CommandExtension>();
    trans.clear_extension<ControllerExtension>();
}

unsigned int Controller::transport_dbg(tlm_generic_payload& trans)
{
    return iSocket->transport_dbg(trans);
}

void Controller::manageRequests(const sc_time& delay)
{
    if (transToAcquire.payload != nullptr && transToAcquire.arrival <= sc_time_stamp())
    {
        const auto* requestCommand = transToAcquire.payload->get_extension<CommandExtension>();
        const bool modeRegisterRead =
            requestCommand != nullptr && requestCommand->command == Command::MRR;
        const Command mrrCommand =
            modeRegisterRead ? requestCommand->command : Command(Command::NOP);
        unsigned requiredBufferEntries =
            modeRegisterRead
                ? 0
                : transToAcquire.payload->get_data_length() / memSpec.maxBytesPerBurst;
        if (modeRegisterRead || scheduler->hasBufferSpace(requiredBufferEntries))
        {
            if (totalNumberOfPayloads == 0)
                idleTimeCollector.end();
            totalNumberOfPayloads++; // seems to be ok

            transToAcquire.payload->acquire();

            if (modeRegisterRead)
            {
                transToAcquire.payload->clear_extension<CommandExtension>();
                DecodedAddress decodedAddress =
                    addressDecoder.decodeAddress(transToAcquire.payload->get_address());
                if (!addressDecoder.isAddressValid(memSpec, decodedAddress))
                {
                    SC_REPORT_WARNING("Controller",
                                      ("Address " +
                                       std::to_string(transToAcquire.payload->get_address()) +
                                       " invalid)")
                                          .c_str());
                }
                // MRR waits for rank traffic, so it takes a payload ID only when it is ready to issue.
                ControllerExtension::setAutoExtension(*transToAcquire.payload,
                                                      0,
                                                      Rank(decodedAddress.rank),
                                                      Stack(decodedAddress.stack),
                                                      BankGroup(decodedAddress.bankgroup),
                                                      Bank(decodedAddress.bank),
                                                      Row(decodedAddress.row),
                                                      Column(decodedAddress.column),
                                                      memSpec.maxBurstLength,
                                                      Bank(0));
                Rank rank = Rank(decodedAddress.rank);
                startAnalogTraining(rank);
                if (ranksNumberOfPayloads[rank] == 0)
                    powerDownManagers[rank]->triggerExit();
                ranksNumberOfPayloads[rank]++;
                pendingModeRegisterReads[rank].push_back({transToAcquire.payload, mrrCommand});

                transToAcquire.payload->set_response_status(TLM_OK_RESPONSE);
                tlm_phase bwPhase = END_REQ;
                sc_time bwDelay = delay;
                sendToFrontend(*transToAcquire.payload, bwPhase, bwDelay);
                transToAcquire.payload = nullptr;
                return;
            }

            // The following logic assumes that transactions are naturally aligned
            const uint64_t address = transToAcquire.payload->get_address();
            const uint64_t dataLength = transToAcquire.payload->get_data_length();
            assert((dataLength & (dataLength - 1)) == 0); // Data length must be a power of 2
            assert(address % dataLength == 0);            // Check if naturally aligned

            // When to use which burstlength:
            // - If the default BL is enough to serve the request, use the default BL
            // - If the maximum BL is enough to serve the request, but not the default BL, use the
            // maximum BL
            // - If the maximum BL is not enough to to serve the request, split the transaction up
            // and use the maximum BL

            bool splitTransactions = dataLength > memSpec.maxBytesPerBurst;
            if (!splitTransactions)
            {
                const unsigned burstLength = dataLength == memSpec.maxDataBytesPerBurst
                                                 ? memSpec.maxBurstLength
                                                 : memSpec.defaultBurstLength;

                // continuous block of data that can be fetched with a single burst
                DecodedAddress decodedAddress =
                    addressDecoder.decodeAddress(transToAcquire.payload->get_address());

                if (!addressDecoder.isAddressValid(memSpec, decodedAddress))
                {
                    SC_REPORT_WARNING("Controller",
                                      ("Address " +
                                       std::to_string(transToAcquire.payload->get_address()) +
                                       " invalid")
                                          .c_str());
                }

                ControllerExtension::setAutoExtension(*transToAcquire.payload,
                                                      nextChannelPayloadIDToAppend++,
                                                      Rank(decodedAddress.rank),
                                                      Stack(decodedAddress.stack),
                                                      BankGroup(decodedAddress.bankgroup),
                                                      Bank(decodedAddress.bank),
                                                      Row(decodedAddress.row),
                                                      Column(decodedAddress.column),
                                                      burstLength,
                                                      Bank(0));

                Rank rank = Rank(decodedAddress.rank);
                startAnalogTraining(rank);
                if (ranksNumberOfPayloads[rank] == 0)
                    powerDownManagers[rank]->triggerExit();
                ranksNumberOfPayloads[rank]++;

                scheduler->storeRequest(*transToAcquire.payload);
                Bank bank = Bank(decodedAddress.bank);
                bankMachines[bank]->evaluate();
            }
            else
            {
                createChildTranses(*transToAcquire.payload);
                const std::vector<tlm_generic_payload*>& childTranses =
                    transToAcquire.payload->get_extension<ParentExtension>()->getChildTranses();
                for (auto* childTrans : childTranses)
                {
                    Rank rank = ControllerExtension::getRank(*childTrans);
                    startAnalogTraining(rank);
                    if (ranksNumberOfPayloads[rank] == 0)
                        powerDownManagers[rank]->triggerExit();
                    ranksNumberOfPayloads[rank]++;

                    scheduler->storeRequest(*childTrans);
                    Bank bank = ControllerExtension::getBank(*childTrans);
                    bankMachines[bank]->evaluate();
                }
            }

            transToAcquire.payload->set_response_status(TLM_OK_RESPONSE);
            tlm_phase bwPhase = END_REQ;
            sc_time bwDelay = delay;
            sendToFrontend(*transToAcquire.payload, bwPhase, bwDelay);
            transToAcquire.payload = nullptr;
        }
        else
        {
            PRINTDEBUGMESSAGE(name(), "Total number of payloads exceeded, backpressure!");
        }
    }
}

void Controller::manageResponses()
{
    if (transToRelease.payload != nullptr)
    {
        assert(transToRelease.arrival >= sc_time_stamp());
        if (transToRelease.arrival == sc_time_stamp()) // END_RESP completed
        {
            releaseTransaction();
        }
        else
            return; // END_RESP not completed
    }

    tlm_generic_payload* nextTransInRespQueue = respQueue->nextPayload();
    if (nextTransInRespQueue != nullptr)
    {
        processNextTransInRespQueue(nextTransInRespQueue);
    }
    else
    {
        sc_time triggerTime = respQueue->getTriggerTime();
        if (triggerTime != sc_max_time())
            dataResponseEvent.notify(triggerTime - sc_time_stamp());
    }
}

void Controller::processNextTransInRespQueue(tlm::tlm_generic_payload* nextTransInRespQueue)
{
    // Ignore ECC requests
    // TODO in future, use a tagging mechanism to distinguish between normal, ECC and maybe
    // masked requests
    if (nextTransInRespQueue->get_extension<EccExtension>() == nullptr)
    {
        auto rank = ControllerExtension::getRank(*nextTransInRespQueue);
        numberOfBeatsServed[static_cast<std::size_t>(rank)] +=
            ControllerExtension::getBurstLength(*nextTransInRespQueue);
    }

    if (ChildExtension::isChildTrans(*nextTransInRespQueue))
    {
        processNextChildRespTrans(nextTransInRespQueue);
    }
    else
    {
        transToRelease.payload = nextTransInRespQueue;
        tlm_phase bwPhase = BEGIN_RESP;
        sc_time bwDelay = SC_ZERO_TIME;

        sendToFrontend(*transToRelease.payload, bwPhase, bwDelay);
        transToRelease.arrival = sc_max_time();
    }
}

void Controller::processNextChildRespTrans(tlm::tlm_generic_payload* nextTransInRespQueue)
{
    tlm_generic_payload& parentTrans = ChildExtension::getParentTrans(*nextTransInRespQueue);
    if (ParentExtension::notifyChildTransCompletion(parentTrans))
    {
        transToRelease.payload = &parentTrans;
        tlm_phase bwPhase = BEGIN_RESP;
        sc_time bwDelay = SC_ZERO_TIME;

        sendToFrontend(*transToRelease.payload, bwPhase, bwDelay);
        transToRelease.arrival = sc_max_time();
    }
    else
    {
        sc_time triggerTime = respQueue->getTriggerTime();
        if (triggerTime != sc_max_time())
            dataResponseEvent.notify(triggerTime - sc_time_stamp());
    }
}

void Controller::releaseTransaction()
{
    transToRelease.payload->release();
    transToRelease.payload = nullptr;
    totalNumberOfPayloads--;

    if (totalNumberOfPayloads == 0)
    {
        idleTimeCollector.start();

        if (idleCallback)
        {
            idleCallback();
        }
    }
}

void Controller::sendToFrontend(tlm_generic_payload& trans, tlm_phase& phase, sc_time& delay)
{
    tSocket->nb_transport_bw(trans, phase, delay);
}

void Controller::createChildTranses(tlm::tlm_generic_payload& parentTrans)
{
    std::vector<tlm_generic_payload*> childTranses;

    const uint64_t startAddress = parentTrans.get_address();
    unsigned char* const startDataPtr = parentTrans.get_data_ptr();

    const unsigned numChildTranses = parentTrans.get_data_length() / memSpec.maxDataBytesPerBurst;

    for (unsigned childId = 0; childId < numChildTranses; childId++)
    {
        tlm_generic_payload* childTrans = memoryManager.allocate(memSpec.maxDataBytesPerBurst);
        childTrans->acquire();

        // TODO:
        // The generated child transcations here are not naturally aligned.
        // Actually you would need to take into account the gaps introduced by the in-line metadata.
        // But this is not trivial.
        // This problem solves itself when the transaction splitting is moved out of the controller.
        childTrans->set_command(parentTrans.get_command());
        childTrans->set_address(startAddress + childId * memSpec.maxBytesPerBurst);
        childTrans->set_data_ptr(startDataPtr + childId * memSpec.maxBytesPerBurst);

        if (!parentTrans.get_extension<NoDataExtension>())
            childTrans->clear_extension<NoDataExtension>();

        ChildExtension::setExtension(*childTrans, parentTrans);
        auto* arbiterExt = parentTrans.get_extension<ArbiterExtension>();
        childTrans->set_auto_extension(static_cast<ArbiterExtension*>(arbiterExt->clone()));
        childTranses.push_back(childTrans);
    }

    for (auto* childTrans : childTranses)
    {
        DecodedAddress decodedAddress = addressDecoder.decodeAddress(childTrans->get_address());
        if (!addressDecoder.isAddressValid(memSpec, decodedAddress))
        {
            SC_REPORT_WARNING(
                "Controller",
                ("Address " + std::to_string(transToAcquire.payload->get_address()) + " invalid)")
                    .c_str());
        }
        ControllerExtension::setAutoExtension(*childTrans,
                                              nextChannelPayloadIDToAppend,
                                              Rank(decodedAddress.rank),
                                              Stack(decodedAddress.stack),
                                              BankGroup(decodedAddress.bankgroup),
                                              Bank(decodedAddress.bank),
                                              Row(decodedAddress.row),
                                              Column(decodedAddress.column),
                                              memSpec.maxBurstLength,
                                              Bank(0));
    }

    nextChannelPayloadIDToAppend++;
    ParentExtension::setExtension(parentTrans, std::move(childTranses));
}

void Controller::end_of_simulation()
{
    idleTimeCollector.end();
}

[[nodiscard]] double Controller::getAverageBandwidthPerRank(std::size_t rank) const
{
    sc_core::sc_time activeTime = static_cast<double>(numberOfBeatsServed[rank]) * memSpec.tCK /
                                  static_cast<double>(memSpec.dataRate);
    return (activeTime / (sc_core::sc_time_stamp() - activeStatsWindow)) *
           memSpec.getMaxBandwidth();
}

[[nodiscard]] double Controller::getAverageBandwidth() const
{
    double totalBandwidth = 0;
    for (std::size_t i = 0; i < memSpec.ranksPerChannel; i++)
    {
        totalBandwidth += getAverageBandwidthPerRank(i);
    }

    return totalBandwidth;
}

void Controller::serialize(std::ostream& stream) const
{
    for (auto const& refreshManager : refreshManagers)
    {
        refreshManager->serialize(stream);
    }
}

void Controller::deserialize(std::istream& stream)
{
    for (auto& refreshManager : refreshManagers)
    {
        refreshManager->deserialize(stream);
    }
}

Controller::ControllerStats::ControllerStats(Controller const& controller) :
    Group(controller.basename()),
    numberOfRequests(addStat<Stats::ScalarStat>(
        "NumberOfRequests", "Total number of requests", Stats::Quantity::Count)),
    numberOfReadRequests(addStat<Stats::ScalarStat>(
        "NumberOfReadRequests", "Total number of read requests", Stats::Quantity::Count)),
    numberOfWriteRequests(addStat<Stats::ScalarStat>(
        "NumberOfWriteRequests", "Total number of write requests", Stats::Quantity::Count)),
    averageAccessesPerActivate(
        addStat<Stats::ScalarStat>("AverageAccessesPerActivate",
                                   "Average ratio of CAS commands per ACT command over all banks",
                                   Stats::Quantity::Ratio)),
    averageAccessesPerReadWriteSwitch(addStat<Stats::ScalarStat>(
        "AverageAccessesPerReadWriteSwitch",
        "Average ratio of CAS commands per read/write switch over all banks",
        Stats::Quantity::Ratio)),
    averageBandwidth(addStat<Stats::ScalarStat>("AverageBandwidth",
                                                "Average bandwidth over simulation duration",
                                                Stats::Quantity::Bandwidth)),
    averageBandwidthWithoutIdle(addStat<Stats::ScalarStat>(
        "AverageBandwidthWithoutIdle",
        "Average bandwidth over simulation duration with idle times being ignored",
        Stats::Quantity::Bandwidth)),
    maximumTheoreticalBandwidth(
        addStat<Stats::ScalarStat>("MaximumTheoreticalBandwidth",
                                   "Theoretical maximum achievable bandwidth",
                                   Stats::Quantity::Bandwidth)),
    averageUtilization(addStat<Stats::ScalarStat>("AverageUtilization",
                                                  "Average utilization over simulation duration",
                                                  Stats::Quantity::Percentage)),
    averageUtilizationWithoutIdle(addStat<Stats::ScalarStat>(
        "AverageUtilizationWithoutIdle",
        "Average utilization over simulation duration with idle times being ignored",
        Stats::Quantity::Percentage))
{
    for (std::size_t i = 0; i < controller.memSpec.ranksPerChannel; i++)
    {
        std::string rankDescriptor = controller.memSpec.pseudoChannelMode() ? "pc" : "ra";
        rankStats.emplace_back(
            std::make_unique<RankStats>(fmt::format("{}{}", rankDescriptor, i), this));
    }
}

Controller::ControllerStats::RankStats::RankStats(std::string name, Group* parent) :
    Group(std::move(name), parent),
    averageBandwidth(
        addStat<Stats::ScalarStat>("AverageBandwidth",
                                   "Average bandwidth per rank over simulation duration",
                                   Stats::Quantity::Bandwidth)),
    averageUtilization(
        addStat<Stats::ScalarStat>("AverageUtilization",
                                   "Average utilization per rank over simulation duration",
                                   Stats::Quantity::Percentage))
{
}

void Controller::updateStats()
{
    stats.numberOfRequests = static_cast<double>(numberOfRequests);
    stats.numberOfReadRequests = static_cast<double>(numberOfReadRequests);
    stats.numberOfWriteRequests = static_cast<double>(numberOfWriteRequests);

    stats.averageAccessesPerActivate =
        static_cast<double>(numberOfCasCommands) / static_cast<double>(numberOfActivates);
    stats.averageAccessesPerReadWriteSwitch =
        static_cast<double>(numberOfCasCommands) / static_cast<double>(numberOfReadWriteSwitches);

    double bandwidth = getAverageBandwidth();
    double maxBandwidth = memSpec.getMaxBandwidth();
    double maxRankBandwidth = maxBandwidth;

    // HBM specific, one or two pseudo channels per channel
    if (memSpec.pseudoChannelMode())
        maxBandwidth *= static_cast<double>(memSpec.ranksPerChannel);

    double idleFactor = sc_time_stamp() / (sc_time_stamp() - idleTimeCollector.getIdleTime());

    stats.averageBandwidth = bandwidth;
    stats.averageBandwidthWithoutIdle = bandwidth * idleFactor;
    stats.maximumTheoreticalBandwidth = maxBandwidth;
    stats.averageUtilization = bandwidth / maxBandwidth;
    stats.averageUtilizationWithoutIdle = bandwidth / maxBandwidth * idleFactor;

    for (std::size_t i = 0; i < stats.rankStats.size(); i++)
    {
        double rankBandwidth = getAverageBandwidthPerRank(i);
        double rankUtilization = getAverageBandwidthPerRank(i) / maxRankBandwidth;
        stats.rankStats[i]->averageBandwidth = rankBandwidth;
        stats.rankStats[i]->averageUtilization = rankUtilization;
    }
}

void Controller::resetStats()
{
    activeStatsWindow = sc_time_stamp();
    numberOfRequests = 0;
    numberOfReadRequests = 0;
    numberOfWriteRequests = 0;
    numberOfActivates = 0;
    numberOfCasCommands = 0;
    numberOfReadWriteSwitches = 0;

    for (std::size_t i = 0; i < stats.rankStats.size(); i++)
        numberOfBeatsServed[i] = 0;
}

} // namespace DRAMSys
