cmake_minimum_required(VERSION 3.16)
project(opcua_server C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

find_package(open62541 1.4 REQUIRED CONFIG)

set(CJSON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson)

add_library(cjson_local STATIC ${CJSON_DIR}/cJSON.c)
target_include_directories(cjson_local PUBLIC ${CJSON_DIR})
set_property(TARGET cjson_local PROPERTY POSITION_INDEPENDENT_CODE ON)

set(SRV_SRC
    src/main.c
    src/srv_config.c
    src/srv_log.c
    src/srv_security.c
    src/srv_hub_access.c
    src/srv_hub_methods.c
    src/srv_demo_nodes.c
    src/srv_demo_methods.c
    src/srv_demo_events.c
    src/srv_simulators.c
    src/srv_nodeset_loader.c
    src/srv_pubsub.c
    src/srv_historizing.c
)

add_executable(opcua-server ${SRV_SRC})
target_include_directories(opcua-server PRIVATE include ${CJSON_DIR})
target_link_libraries(opcua-server PRIVATE open62541::open62541 cjson_local m)

add_executable(opcua-healthprobe src/healthprobe.c)
target_link_libraries(opcua-healthprobe PRIVATE open62541::open62541)

install(TARGETS opcua-server opcua-healthprobe
        RUNTIME DESTINATION bin)
