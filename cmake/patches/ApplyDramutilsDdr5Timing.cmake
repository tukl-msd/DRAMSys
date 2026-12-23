# Adds the DDR5 self-refresh, mode-register/MPC, RCD, DIMM, PHY timing, signal integrity,
# and analog training fields to the fetched DRAMUtils header.

if(NOT DEFINED DRAMUTILS_SOURCE_DIR)
    message(FATAL_ERROR "DRAMUTILS_SOURCE_DIR is not set")
endif()

set(header "${DRAMUTILS_SOURCE_DIR}/include/DRAMUtils/memspec/standards/MemSpecDDR5.h")
file(READ "${header}" content)

string(FIND "${content}" "uint64_t CSL;" has_self_refresh_fields)
if(has_self_refresh_fields EQUAL -1)
    string(REPLACE
        "    uint64_t REFPDEN;\n};"
        "    uint64_t REFPDEN;\n    uint64_t CSL;\n    uint64_t DLLK;\n};"
        content "${content}")
    string(REPLACE
        "                            REFPDEN)"
        "                            REFPDEN,\n                            CSL,\n                            DLLK)"
        content "${content}")
endif()

string(FIND "${content}" "uint64_t ZQLAT;" has_mode_fields)
if(has_mode_fields EQUAL -1)
    string(REPLACE
        "    uint64_t DLLK;\n};"
        "    uint64_t DLLK;\n    uint64_t MRR;\n    uint64_t MRR_p;\n    uint64_t MRW;\n    uint64_t MRD;\n    uint64_t DFE;\n    uint64_t MPC_Delay;\n    uint64_t MPC_CS;\n    uint64_t VrefCA_Delay;\n    uint64_t VrefCS_Delay;\n    uint64_t ZQCAL;\n    uint64_t ZQLAT;\n};"
        content "${content}")
    string(REPLACE
        "                            DLLK)"
        "                            DLLK,\n                            MRR,\n                            MRR_p,\n                            MRW,\n                            MRD,\n                            DFE,\n                            MPC_Delay,\n                            MPC_CS,\n                            VrefCA_Delay,\n                            VrefCS_Delay,\n                            ZQCAL,\n                            ZQLAT)"
        content "${content}")
endif()

string(FIND "${content}" "uint64_t ZQLAT;" field_pos)
if(field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to patch ${header}")
endif()

string(FIND "${content}" "inline void to_json(json_t& nlohmann_json_j, const MemTimingSpecTypeDDR5& nlohmann_json_t)" has_split_json)
if(has_split_json EQUAL -1)
    string(REGEX MATCH "NLOHMANN_JSONIFY_ALL_THINGS\\(MemTimingSpecTypeDDR5,[^)]*\\)" macro_block "${content}")
    if(macro_block STREQUAL "")
        message(FATAL_ERROR "Failed to find the MemTimingSpecTypeDDR5 JSON macro in ${header}")
    endif()
    set(json_functions [=[// Split the field list so the preprocessor argument limit is not exceeded.
inline void to_json(json_t& nlohmann_json_j, const MemTimingSpecTypeDDR5& nlohmann_json_t)
{
    NLOHMANN_JSON_EXPAND(NLOHMANN_JSON_PASTE(EXTEND_JSON_TO,
                            tCK,
                            RAS,
                            RCD,
                            RTP,
                            WL,
                            WR,
                            RP,
                            PPD,
                            RL,
                            RPRE,
                            RPST,
                            RDDQS,
                            WPRE,
                            WPST,
                            CCD_L_slr,
                            CCD_L_WR_slr,
                            CCD_L_WR2_slr,
                            CCD_M_slr,
                            CCD_M_WR_slr,
                            CCD_S_slr,
                            CCD_S_WR_slr,
                            CCD_dlr,
                            CCD_WR_dlr,
                            CCD_WR_dpr,
                            RRD_L_slr,
                            RRD_S_slr,
                            RRD_dlr,
                            FAW_slr,
                            FAW_dlr,
                            WTR_L,
                            WTR_M,
                            WTR_S,
                            RFC1_slr,
                            RFC2_slr,
                            RFC1_dlr,
                            RFC2_dlr,
                            RFC1_dpr,
                            RFC2_dpr,
                            RFCsb_slr,
                            RFCsb_dlr,
                            REFI1,
                            REFI2,
                            REFISB,
                            REFSBRD_slr,
                            REFSBRD_dlr,
                            RTRS,
                            CPDED,
                            PD,
                            XP,
                            ACTPDEN,
                            PRPDEN,
                            REFPDEN))
    NLOHMANN_JSON_EXPAND(NLOHMANN_JSON_PASTE(EXTEND_JSON_TO,
                            CSL,
                            DLLK,
                            MRR,
                            MRR_p,
                            MRW,
                            MRD,
                            DFE,
                            MPC_Delay,
                            MPC_CS,
                            VrefCA_Delay,
                            VrefCS_Delay,
                            ZQCAL,
                            ZQLAT))
}
inline void from_json(const json_t& nlohmann_json_j, MemTimingSpecTypeDDR5& nlohmann_json_t)
{
    NLOHMANN_JSON_EXPAND(NLOHMANN_JSON_PASTE(EXTEND_JSON_FROM,
                            tCK,
                            RAS,
                            RCD,
                            RTP,
                            WL,
                            WR,
                            RP,
                            PPD,
                            RL,
                            RPRE,
                            RPST,
                            RDDQS,
                            WPRE,
                            WPST,
                            CCD_L_slr,
                            CCD_L_WR_slr,
                            CCD_L_WR2_slr,
                            CCD_M_slr,
                            CCD_M_WR_slr,
                            CCD_S_slr,
                            CCD_S_WR_slr,
                            CCD_dlr,
                            CCD_WR_dlr,
                            CCD_WR_dpr,
                            RRD_L_slr,
                            RRD_S_slr,
                            RRD_dlr,
                            FAW_slr,
                            FAW_dlr,
                            WTR_L,
                            WTR_M,
                            WTR_S,
                            RFC1_slr,
                            RFC2_slr,
                            RFC1_dlr,
                            RFC2_dlr,
                            RFC1_dpr,
                            RFC2_dpr,
                            RFCsb_slr,
                            RFCsb_dlr,
                            REFI1,
                            REFI2,
                            REFISB,
                            REFSBRD_slr,
                            REFSBRD_dlr,
                            RTRS,
                            CPDED,
                            PD,
                            XP,
                            ACTPDEN,
                            PRPDEN,
                            REFPDEN))
    NLOHMANN_JSON_EXPAND(NLOHMANN_JSON_PASTE(EXTEND_JSON_FROM,
                            CSL,
                            DLLK,
                            MRR,
                            MRR_p,
                            MRW,
                            MRD,
                            DFE,
                            MPC_Delay,
                            MPC_CS,
                            VrefCA_Delay,
                            VrefCS_Delay,
                            ZQCAL,
                            ZQLAT))
}]=])
    string(REPLACE "${macro_block}" "${json_functions}" content "${content}")
endif()

string(FIND "${content}" "inline void to_json(json_t& nlohmann_json_j, const MemTimingSpecTypeDDR5& nlohmann_json_t)" json_pos)
if(json_pos EQUAL -1)
    message(FATAL_ERROR "Failed to split the MemTimingSpecTypeDDR5 JSON fields in ${header}")
endif()

string(FIND "${content}" "uint64_t DB_ReadLatency;" has_rcd_dimm_fields)
if(has_rcd_dimm_fields EQUAL -1)
    string(FIND "${content}" "#include <vector>" has_vector_include)
    if(has_vector_include EQUAL -1)
        string(REPLACE
            "#include <string_view>"
            "#include <string_view>\n#include <vector>"
            content "${content}")
    endif()
    string(REPLACE
        "    uint64_t RAADEC;\n};"
        "    uint64_t RAADEC;\n    std::string dimmType;\n    uint64_t nbrOfDIMMsPerChannel;\n    std::string RCD_CAMode;\n    uint64_t maxWriteDiesPerChannel;\n    uint64_t maxRefreshDiesPerChannel;\n    uint64_t maxWriteDiesPerDIMM;\n    uint64_t maxRefreshDiesPerDIMM;\n};"
        content "${content}")
    string(REPLACE
        "                            RAADEC)"
        "                            RAADEC,\n                            dimmType,\n                            nbrOfDIMMsPerChannel,\n                            RCD_CAMode,\n                            maxWriteDiesPerChannel,\n                            maxRefreshDiesPerChannel,\n                            maxWriteDiesPerDIMM,\n                            maxRefreshDiesPerDIMM)"
        content "${content}")
    string(REPLACE
        "    uint64_t ZQLAT;\n};"
        "    uint64_t ZQLAT;\n    std::vector<uint64_t> RCD_LatencyAdder;\n    uint64_t DB_ReadLatency;\n    uint64_t DB_WriteLatency;\n};"
        content "${content}")
    string(REPLACE
        "                            ZQLAT))"
        "                            ZQLAT,\n                            RCD_LatencyAdder,\n                            DB_ReadLatency,\n                            DB_WriteLatency))"
        content "${content}")
endif()

string(FIND "${content}" "uint64_t DB_ReadLatency;" rcd_dimm_field_pos)
if(rcd_dimm_field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to add RCD/DIMM fields to ${header}")
endif()

string(FIND "${content}" "uint64_t ECSint;" has_ecc_fields)
if(has_ecc_fields EQUAL -1)
    string(REPLACE
        "    uint64_t DB_WriteLatency;\n};"
        "    uint64_t DB_WriteLatency;\n    uint64_t ECSc;\n    uint64_t ECSint;\n};"
        content "${content}")
    string(REPLACE
        "                            DB_WriteLatency))"
        "                            DB_WriteLatency,\n                            ECSc,\n                            ECSint))"
        content "${content}")
endif()

string(FIND "${content}" "uint64_t ECSint;" ecc_field_pos)
if(ecc_field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to add on-die ECC fields to ${header}")
endif()

string(FIND "${content}" "uint64_t PHY_CA_Latency;" has_phy_fields)
if(has_phy_fields EQUAL -1)
    string(REPLACE
        "    uint64_t ECSint;\n};"
        "    uint64_t ECSint;\n    uint64_t PHY_CA_Latency;\n    uint64_t PHY_Read_Latency;\n    uint64_t PHY_Write_Latency;\n};"
        content "${content}")
    string(REPLACE
        "                            ECSint))"
        "                            ECSint,\n                            PHY_CA_Latency,\n                            PHY_Read_Latency,\n                            PHY_Write_Latency))"
        content "${content}")
endif()

string(FIND "${content}" "uint64_t PHY_CA_Latency;" phy_field_pos)
if(phy_field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to add PHY timing fields to ${header}")
endif()

string(FIND "${content}" "PHY_CA_Latency_PerDIMM;" has_per_dimm_phy_fields)
if(has_per_dimm_phy_fields EQUAL -1)
    string(REPLACE
        "    uint64_t PHY_Write_Latency;\n};"
        "    uint64_t PHY_Write_Latency;\n    std::optional<std::vector<uint64_t>> PHY_CA_Latency_PerDIMM;\n    std::optional<std::vector<uint64_t>> PHY_Read_Latency_PerDIMM;\n    std::optional<std::vector<uint64_t>> PHY_Write_Latency_PerDIMM;\n};"
        content "${content}")
    string(REPLACE
        "                            PHY_Write_Latency))"
        "                            PHY_Write_Latency,\n                            PHY_CA_Latency_PerDIMM,\n                            PHY_Read_Latency_PerDIMM,\n                            PHY_Write_Latency_PerDIMM))"
        content "${content}")
endif()

string(FIND "${content}" "PHY_CA_Latency_PerDIMM;" per_dimm_phy_field_pos)
if(per_dimm_phy_field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to add per-DIMM PHY timing fields to ${header}")
endif()

string(FIND "${content}" "double PHY_DriveImpedance;" has_phy_si_fields)
if(has_phy_si_fields EQUAL -1)
    string(REPLACE
        "    std::optional<std::vector<uint64_t>> PHY_Write_Latency_PerDIMM;\n};"
        "    std::optional<std::vector<uint64_t>> PHY_Write_Latency_PerDIMM;\n    double PHY_DriveImpedance;\n    double PHY_Crosstalk;\n    double PHY_Jitter;\n    double PHY_MinEyeHeight;\n    double PHY_MinEyeWidth;\n    uint64_t PHY_AnalogTraining;\n};"
        content "${content}")
    string(REPLACE
        "                            PHY_Write_Latency_PerDIMM))"
        "                            PHY_Write_Latency_PerDIMM,\n                            PHY_DriveImpedance,\n                            PHY_Crosstalk,\n                            PHY_Jitter,\n                            PHY_MinEyeHeight,\n                            PHY_MinEyeWidth,\n                            PHY_AnalogTraining))"
        content "${content}")
endif()

string(FIND "${content}" "double PHY_DriveImpedance;" phy_si_field_pos)
if(phy_si_field_pos EQUAL -1)
    message(FATAL_ERROR "Failed to add PHY signal integrity and training fields to ${header}")
endif()

file(WRITE "${header}" "${content}")
