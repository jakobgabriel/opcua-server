cmake_minimum_required(VERSION 3.16)
project(opcua_ramp_server C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

find_package(open62541 1.4 REQUIRED CONFIG)
find_package(LibXml2 REQUIRED)

set(CJSON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson)

add_library(cjson_local STATIC ${CJSON_DIR}/cJSON.c)
target_include_directories(cjson_local PUBLIC ${CJSON_DIR})
set_property(TARGET cjson_local PROPERTY POSITION_INDEPENDENT_CODE ON)

set(SRV_SRC
    src/main.c
    src/ramp_config.c
    src/ramp_log.c
    src/ramp_security.c
    src/ramp_demo_nodes.c
    src/ramp_demo_methods.c
    src/ramp_demo_events.c
    src/ramp_simulators.c
    src/ramp_nodeset_loader.c
    src/ramp_nodeset_deps.c
    src/ramp_methods.c
    src/ramp_pubsub.c
    src/ramp_historizing.c
)

add_executable(opcua-ramp-server ${SRV_SRC})
target_include_directories(opcua-ramp-server PRIVATE include ${CJSON_DIR})
target_link_libraries(opcua-ramp-server PRIVATE open62541::open62541 cjson_local m LibXml2::LibXml2)

add_executable(opcua-healthprobe src/healthprobe.c)
target_link_libraries(opcua-healthprobe PRIVATE open62541::open62541)

install(TARGETS opcua-ramp-server opcua-healthprobe
        RUNTIME DESTINATION bin)
