/*
 * Copyright (c) 2015, RPTU Kaiserslautern-Landau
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
 *    Janik Schlemminger
 *    Matthias Jung
 *    Lukas Steiner
 *    Marco Mörz
 */
#ifndef COMMAND_H
#define COMMAND_H

#include <string>
#include <systemc>
#include <tlm>

#ifdef USE_DRAMPOWER
#include <DRAMPower/command/CmdType.h>
#endif

namespace DRAMSys
{

class Command
{
public:
    enum Type : uint8_t
    {
        NOP = 0, // 0
        RD,      // 1
        WR,      // 2
        MWR,     // 3
        RDA,     // 4
        WRA,     // 5
        MWRA,    // 6
        ACT,     // 7
        PREPB,   // 8
        REFPB,   // 9
        RFMPB,   // 10
        REFP2B,  // 11
        RFMP2B,  // 12
        REFDB,   // 13
        RFMDB,   // 14
        PRESB,   // 15
        REFSB,   // 16
        RFMSB,   // 17
        PREAB,   // 18
        REFAB,   // 19
        RFMAB,   // 20
        PDEA,    // 21
        PDEP,    // 22
        SREFEN,  // 23
        PDXA,    // 24
        PDXP,    // 25
        SREFEX,  // 26
        MRR,     // 27
        MRW,     // 28
        MPC,     // 29
        VREFCA,  // 30
        VREFCS,  // 31
        END_ENUM // 32, To mark the end of this enumeration
    };

    // MPC opcode field values from the DDR5 command truth table.
    enum MpcOpcode : uint8_t
    {
        MPC_CSTMX = 0x00,
        MPC_CSTMN = 0x01,
        MPC_DLL_RESET = 0x02,
        MPC_CATM = 0x03,
        MPC_ZQCLH = 0x04,
        MPC_ZQCST = 0x05,
        MPC_DQSOSCSP = 0x06,
        MPC_DQSOSCST = 0x07,
        MPC_SET2N = 0x08,
        MPC_SET1N = 0x09,
        MPC_PDAENPX = 0x0A,
        MPC_PDAENPE = 0x0B,
        MPC_ECS = 0x0C,
        MPC_REFRTTAP = 0x1F,
        MPC_RTTCKA_FIRST = 0x20,
        MPC_RTTCKA_LAST = 0x27,
        MPC_RTTCKB_FIRST = 0x28,
        MPC_RTTCKB_LAST = 0x2F,
        MPC_RTTCSA_FIRST = 0x30,
        MPC_RTTCSA_LAST = 0x37,
        MPC_RTTCSB_FIRST = 0x38,
        MPC_RTTCSB_LAST = 0x3F,
        MPC_RTTCAA_FIRST = 0x40,
        MPC_RTTCAA_LAST = 0x47,
        MPC_RTTCAB_FIRST = 0x48,
        MPC_RTTCAB_LAST = 0x4F,
        MPC_DQSRTTPARK_FIRST = 0x50,
        MPC_DQSRTTPARK_LAST = 0x57,
        MPC_RTTPARK_FIRST = 0x58,
        MPC_RTTPARK_LAST = 0x5F,
        MPC_PDAENID_FIRST = 0x60,
        MPC_PDAENID_LAST = 0x6F,
        MPC_PDASLID_FIRST = 0x70,
        MPC_PDASLID_LAST = 0x7F,
        MPC_CONFIGTDLLK_FIRST = 0x80,
        MPC_CONFIGTDLLK_LAST = 0x8F,
        MPC_CSGEARDOWN = 0x91
    };

    static constexpr uint8_t kTrainingPatternModeRegister = 31;
    static constexpr uint8_t kDfeModeRegisterFirst = 0x70;
    static constexpr uint8_t kDfeModeRegisterLast = 0xF8;

private:
    Type type;
    uint8_t opcode;

public:
    Command(Type type, uint8_t opcode = 0) : type(type), opcode(opcode) {}

    [[nodiscard]] std::string toString() const;
    [[nodiscard]] uint8_t getOpcode() const { return opcode; }
    static unsigned numberOfCommands();
    [[nodiscard]] bool isBankCommand() const;
    [[nodiscard]] bool is2BankCommand() const;
    [[nodiscard]] bool isDualBankCommand() const;
    [[nodiscard]] bool isGroupCommand() const;
    [[nodiscard]] bool isRankCommand() const;
    [[nodiscard]] bool isCasCommand() const;
    [[nodiscard]] bool isRasCommand() const;
    [[nodiscard]] bool isPowerDownOrSelfRefreshCommand() const;
    [[nodiscard]] bool isModeRegisterOrMpcCommand() const;

    [[nodiscard]] static bool isSupportedMpcOpcode(uint8_t opcode);
    [[nodiscard]] static bool mpcRequiresAllBanksIdle(uint8_t opcode);
    [[nodiscard]] static bool isDfeModeRegister(uint8_t address);

#ifdef USE_DRAMPOWER
    [[nodiscard]] DRAMPower::CmdType toDRAMPowerCommand() const;
#endif

    constexpr operator uint8_t() const { return type; }
};

struct ReadyCommand
{
    Command command;
    tlm::tlm_generic_payload *trans;
    sc_core::sc_time readyTime;
};

} // namespace DRAMSys

#endif // COMMAND_H
