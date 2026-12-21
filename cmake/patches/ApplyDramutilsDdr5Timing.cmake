# Adds the DDR5 self-refresh timing fields to the fetched DRAMUtils header.

if(NOT DEFINED DRAMUTILS_SOURCE_DIR)
    message(FATAL_ERROR "DRAMUTILS_SOURCE_DIR is not set")
endif()

set(header "${DRAMUTILS_SOURCE_DIR}/include/DRAMUtils/memspec/standards/MemSpecDDR5.h")
file(READ "${header}" content)

string(FIND "${content}" "uint64_t DLLK;" already_patched)
if(NOT already_patched EQUAL -1)
    return()
endif()

string(REPLACE
    "    uint64_t REFPDEN;\n};"
    "    uint64_t REFPDEN;\n    uint64_t CSL;\n    uint64_t DLLK;\n};"
    content "${content}")
string(REPLACE
    "                            REFPDEN)"
    "                            REFPDEN,\n                            CSL,\n                            DLLK)"
    content "${content}")

string(FIND "${content}" "    uint64_t CSL;\n    uint64_t DLLK;\n};" field_pos)
string(FIND "${content}" "                            CSL,\n                            DLLK)" macro_pos)
if(field_pos EQUAL -1 OR macro_pos EQUAL -1)
    message(FATAL_ERROR "Failed to patch ${header}")
endif()

file(WRITE "${header}" "${content}")
