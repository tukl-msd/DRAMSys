find_package(GTest REQUIRED)
find_package(nlohmann_json REQUIRED)

add_executable(tests_dramsys
    AddressDecoderTests.cpp
    b_transport/b_transport.cpp
    cache/tests_cache.cpp
    cache/TargetMemory.cpp
    cache/CacheInitiator.cpp
    ddr5/test_ddr5.cpp
    storage/test_storage.cpp
    storage/ListInitiator.cpp
    main.cpp
    test_utils.cpp
)

target_include_directories(tests_dramsys PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(tests_dramsys
    DRAMSys::DRAMSys
    nlohmann_json::nlohmann_json
    GTest::gtest
    GTest::gtest_main
    SQLite3::SQLite3
)

gtest_discover_tests(tests_dramsys
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DISCOVERY_TIMEOUT 60
)

if (DRAMSYS_BUILD_REGRESSION_TESTS)
    add_subdirectory(tests_regression)
endif ()
