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

# open62541 does not export UA_ENABLE_NODESETLOADER in its config header, so
# whether the runtime NodeSet2 loader was built in is detected by linking
# against UA_Server_loadNodeset. Without it nodeset_files and the
# /api/v1/nodesets endpoints answer "not supported".
include(CheckSymbolExists)
set(CMAKE_REQUIRED_LIBRARIES open62541::open62541)
check_symbol_exists(UA_Server_loadNodeset "open62541/server.h;open62541/plugin/nodesetloader.h"
                    OPCUA_HAVE_NODESETLOADER)
unset(CMAKE_REQUIRED_LIBRARIES)
if(OPCUA_HAVE_NODESETLOADER)
    add_compile_definitions(OPCUA_HAVE_NODESETLOADER=1)
else()
    message(WARNING "open62541 was built without UA_ENABLE_NODESETLOADER: NodeSet2 files cannot be loaded")
endif()

set(CJSON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson)

add_library(cjson_local STATIC ${CJSON_DIR}/cJSON.c)
target_include_directories(cjson_local PUBLIC ${CJSON_DIR})
set_property(TARGET cjson_local PROPERTY POSITION_INDEPENDENT_CODE ON)

set(SRV_SRC
    src/main.c
    src/srv_settings.c
    src/srv_cert.c
    src/srv_config.c
    src/srv_log.c
    src/srv_security.c
    src/srv_hub_access.c
    src/srv_write_rights.c
    src/srv_demo_nodes.c
    src/srv_demo_methods.c
    src/srv_demo_events.c
    src/srv_simulators.c
    src/srv_nodeset_loader.c
    src/srv_pubsub.c
    src/srv_historizing.c
)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL 1.1.1 REQUIRED)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)

# The gateway (tags, connectors, routes, bridges, REST/WebSocket API) runs in the
# same process as the OPC UA server; its core is a static library so the unit
# tests link it too.
set(GW_SRC
    src/gw/gw_util.c
    src/gw/gw_err.c
    src/gw/gw_value.c
    src/gw/gw_loop.c
    src/gw/gw_schema.c
    src/gw/gw_config.c
    src/gw/gw_tags.c
    src/gw/gw_uaconv.c
    src/gw/gw_ua.c
    src/gw/gw_bus.c
    src/gw/gw_http.c
    src/gw/gw_state.c
    src/gw/gw_sign.c
    src/gw/gw_kube.c
    src/gw/gw_fleet_deploy.c
    src/gw/gw_link.c
    src/gw/gw_edge.c
    src/gw/gw_edge_msg.c
    src/gw/gw_edge_specs.c
    src/gw/gw_cmd_auth.c
    src/gw/gw_sp_addr.c
    src/gw/gw_fleet.c
    src/gw/gw.c
    src/gw/gw_api.c
    src/gw/gw_api_tags.c
    src/gw/gw_conns.c
    src/gw/gw_kinds.c
    src/gw/gw_mqtt.c
    src/gw/gw_mqtt_io.c
    src/gw/gw_mqtt_out.c
    src/gw/gw_mqtt_pkt.c
    src/gw/gw_mqtt_props.c
    src/gw/gw_mqtt_topic.c
    src/gw/gw_kind_mqtt.c
    src/gw/gw_kind_rest.c
    src/gw/gw_modbus.c
    src/gw/gw_mbclient.c
    src/gw/gw_mbclient_pdu.c
    src/gw/gw_mbclient_serial.c
    src/gw/gw_kind_modbus.c
    src/gw/gw_kind_modbus_holes.c
    src/gw/gw_kind_modbus_call.c
    src/gw/gw_s7.c
    src/gw/gw_s7_value.c
    src/gw/gw_s7_udt.c
    src/gw/gw_s7_scl.c
    src/gw/gw_s7comm.c
    src/gw/gw_s7comm_rw.c
    src/gw/gw_s7comm_ud.c
    src/gw/gw_s7comm_ctl.c
    src/gw/gw_s7comm_blocks.c
    src/gw/gw_kind_s7.c
    src/gw/gw_kind_s7_info.c
    src/gw/gw_kind_s7_call.c
    src/gw/gw_kind_s7_udts.c
    src/gw/gw_s7plus.c
    src/gw/gw_s7plus_req.c
    src/gw/gw_s7plus_resp.c
    src/gw/gw_s7plus_types.c
    src/gw/gw_s7plus_names.c
    src/gw/gw_s7plus_value.c
    src/gw/gw_s7plus_conn.c
    src/gw/gw_s7plus_session.c
    src/gw/gw_kind_s7plus.c
    src/gw/gw_kind_s7plus_rw.c
    src/gw/gw_kind_s7plus_browse.c
    src/gw/gw_ads.c
    src/gw/gw_kind_ads.c
    src/gw/gw_fins.c
    src/gw/gw_kind_fins.c
    src/gw/gw_keyence.c
    src/gw/gw_keyence_reply.c
    src/gw/gw_kind_keyence.c
    src/gw/gw_kind_keyence_io.c
    src/gw/gw_melsec.c
    src/gw/gw_bacnet.c
    src/gw/gw_bacnet_value.c
    src/gw/gw_bacnet_frame.c
    src/gw/gw_kind_bacnet.c
    src/gw/gw_kind_bacnet_io.c
    src/gw/gw_kind_bacnet_browse.c
    src/gw/gw_melsec_frame.c
    src/gw/gw_kind_melsec.c
    src/gw/gw_kind_melsec_io.c
    src/gw/gw_pccc.c
    src/gw/gw_pccc_frame.c
    src/gw/gw_kind_pccc.c
    src/gw/gw_kind_pccc_io.c
    src/gw/gw_cip.c
    src/gw/gw_kind_cip.c
    src/gw/gw_kind_opcua.c
    src/gw/gw_ua_monitor.c
    src/gw/gw_kind_ws.c
    src/gw/gw_api_ws.c
    src/gw/gw_sp_codec.c
    src/gw/gw_kind_sparkplug.c
    src/gw/gw_sp_pb.c
    src/gw/gw_sp_msg.c
    src/gw/gw_sp_value.c
    src/gw/gw_sp_array.c
    src/gw/gw_api_connectors.c
    src/gw/gw_routes.c
    src/gw/gw_bridges.c
    src/gw/gw_bridge_names.c
    src/gw/gw_bridge_poll.c
    src/gw/gw_bridge_ops.c
    src/gw/gw_write_policy.c
    src/gw/gw_wqueue.c
    src/gw/gw_scopes.c
    src/gw/gw_write_guard.c
    src/gw/gw_quarantine.c
    src/gw/gw_outbox.c
    src/gw/gw_write_holds.c
    src/gw/gw_device_tags.c
    src/gw/gw_audit_events.c
    src/gw/gw_audit.c
    src/gw/gw_api_writes.c
    src/gw/gw_conn_kinds.c
    src/gw/gw_ua_writes.c
    src/gw/gw_bridge_topic_in.c
    src/gw/gw_bridge_sp_in.c
    src/gw/gw_bridge_ua_src.c
    src/gw/gw_bridge_ua_topic.c
    src/gw/gw_bridge_ua_sp.c
    src/gw/gw_bridge_mb_in.c
    src/gw/gw_bridge_s7_in.c
    src/gw/gw_bridge_s7plus_in.c
    src/gw/gw_bridge_s7plus_in_expand.c
    src/gw/gw_bridge_ads_in.c
    src/gw/gw_bridge_fins_in.c
    src/gw/gw_bridge_cip_in.c
    src/gw/gw_bridge_keyence_in.c
    src/gw/gw_panasonic.c
    src/gw/gw_panasonic_frame.c
    src/gw/gw_kind_panasonic.c
    src/gw/gw_kind_panasonic_io.c
    src/gw/gw_bridge_panasonic_in.c
    src/gw/gw_bridge_melsec_in.c
    src/gw/gw_bridge_pccc_in.c
    src/gw/gw_bridge_bacnet_in.c
    src/gw/gw_cfgsrc.c
    src/gw/gw_nodesets.c
    src/gw/gw_bindings.c
)

# Schemas and the OpenAPI document are compiled into the binary.
set(GW_RESOURCES
    "main_schema|${CMAKE_CURRENT_SOURCE_DIR}/../config/schema/opcua-server.schema.json"
    "openapi|${CMAKE_CURRENT_SOURCE_DIR}/schema/openapi.json"
    "kind_ads|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/ads.json"
    "kind_fins|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/fins.json"
    "kind_keyence|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/keyence.json"
    "kind_panasonic|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/panasonic.json"
    "kind_melsec|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/melsec.json"
    "kind_pccc|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/pccc.json"
    "kind_bacnet|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/bacnet.json"
    "kind_cip|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/cip.json"
    "kind_opcua|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/opcua.json"
    "kind_modbus|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/modbus.json"
    "kind_mqtt|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/mqtt.json"
    "kind_rest|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/rest.json"
    "kind_s7|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/s7.json"
    "kind_s7plus|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/s7plus.json"
    "kind_sparkplug|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/sparkplug.json"
    "kind_websocket|${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/websocket.json"
)
foreach(res ${GW_RESOURCES})
    string(REPLACE "|" ";" parts "${res}")
    list(GET parts 0 sym)
    list(GET parts 1 input)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/res_${sym}.c)
    add_custom_command(OUTPUT ${out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${input} -DOUTPUT=${out} -DSYMBOL=gw_res_${sym}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS ${input} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        COMMENT "Embedding ${sym}")
    list(APPEND GW_SRC ${out})
endforeach()

add_library(gw_core STATIC ${GW_SRC})
target_include_directories(gw_core PUBLIC src/gw ${CJSON_DIR})
target_link_libraries(gw_core PUBLIC open62541::open62541 cjson_local
    PkgConfig::LWS PkgConfig::CURL OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS} m)

# Certificate generation (srv_cert.c) uses mbedTLS directly; open62541 is built on it.
find_path(MBEDTLS_INCLUDE_DIR mbedtls/x509_crt.h)
find_library(MBEDX509_LIB mbedx509)
find_library(MBEDCRYPTO_LIB mbedcrypto)
if(NOT MBEDTLS_INCLUDE_DIR OR NOT MBEDX509_LIB OR NOT MBEDCRYPTO_LIB)
    message(FATAL_ERROR "mbedTLS (headers, mbedx509, mbedcrypto) is required")
endif()

add_executable(opcua-server ${SRV_SRC})
target_include_directories(opcua-server PRIVATE include ${CJSON_DIR} ${MBEDTLS_INCLUDE_DIR})
target_link_libraries(opcua-server PRIVATE open62541::open62541 gw_core cjson_local ${MBEDX509_LIB} ${MBEDCRYPTO_LIB} m)

add_executable(opcua-healthprobe src/healthprobe.c)
target_link_libraries(opcua-healthprobe PRIVATE open62541::open62541)

# C client examples (examples/client), when the source tree has them.
set(EXAMPLES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../examples/client)
option(OPCUA_SERVER_EXAMPLES "Build the C client examples" ON)
if(OPCUA_SERVER_EXAMPLES AND EXISTS ${EXAMPLES_DIR}/common.h)
    foreach(ex browse_read subscribe call_method secure_userpass)
        add_executable(example_${ex} ${EXAMPLES_DIR}/${ex}.c)
        target_link_libraries(example_${ex} PRIVATE open62541::open62541)
    endforeach()
endif()

install(TARGETS opcua-server opcua-healthprobe
        RUNTIME DESTINATION bin)

option(OPCUA_SERVER_TESTS "Build the gateway tests" ON)
if(OPCUA_SERVER_TESTS)
    enable_testing()
    # libmodbus is a test peer only (an independent Modbus server); the server has its own client.
    pkg_check_modules(MODBUS REQUIRED IMPORTED_TARGET libmodbus)
    add_executable(test_gw_core tests/test_gw_core.c)
    target_include_directories(test_gw_core PRIVATE tests)
    target_link_libraries(test_gw_core PRIVATE gw_core)
    target_compile_definitions(test_gw_core PRIVATE SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
    add_test(NAME gw_core COMMAND test_gw_core)
    add_executable(test_writes tests/test_writes.c src/srv_write_rights.c)
    target_include_directories(test_writes PRIVATE tests include src)
    target_link_libraries(test_writes PRIVATE gw_core)
    add_test(NAME writes COMMAND test_writes)
    add_executable(test_quarantine tests/test_quarantine.c)
    target_include_directories(test_quarantine PRIVATE tests)
    target_link_libraries(test_quarantine PRIVATE gw_core)
    add_test(NAME quarantine COMMAND test_quarantine)
    add_executable(test_wqueue tests/test_wqueue.c)
    target_include_directories(test_wqueue PRIVATE tests)
    target_link_libraries(test_wqueue PRIVATE gw_core)
    add_test(NAME wqueue COMMAND test_wqueue)

    # libmosquitto is a test peer only too: an independent MQTT client that checks ours interoperates.
    pkg_check_modules(MOSQ REQUIRED IMPORTED_TARGET libmosquitto)
    # End-to-end: the binary against Mosquitto and scripted peers (needs mosquitto).
    add_executable(test_e2e tests/test_e2e.c tests/snap7_peer.c)
    target_include_directories(test_e2e PRIVATE tests)
    target_link_libraries(test_e2e PRIVATE gw_core PkgConfig::MODBUS PkgConfig::MOSQ)
    target_compile_definitions(test_e2e PRIVATE OPCUA_SERVER_BIN="$<TARGET_FILE:opcua-server>"
        FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_dependencies(test_e2e opcua-server)
    add_test(NAME e2e COMMAND test_e2e $<TARGET_FILE:opcua-server>)
    set_tests_properties(e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)

    # Load generator for the central part of an edge fleet (ci/load-fleet.sh).
    add_executable(fleet_load tests/fleet_load.c)
    target_link_libraries(fleet_load PRIVATE gw_core PkgConfig::MODBUS)
endif()

# libFuzzer targets for everything that parses outside input (clang only):
#   CC=clang cmake -B build-fuzz -DOPCUA_SERVER_FUZZ=ON -DOPCUA_SERVER_TESTS=OFF -DOPCUA_SERVER_EXAMPLES=OFF
#   build-fuzz/fuzz_sp_decode tests/fuzz/corpus/sp_decode -max_total_time=60
option(OPCUA_SERVER_FUZZ "Build the libFuzzer targets (clang)" OFF)
if(OPCUA_SERVER_FUZZ)
    set(FUZZ_FLAGS -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_compile_options(gw_core PRIVATE ${FUZZ_FLAGS})
    target_compile_options(cjson_local PRIVATE ${FUZZ_FLAGS})
    # gw_core is instrumented for the fuzzer here: the server binaries are not built in this tree
    set_target_properties(opcua-server PROPERTIES EXCLUDE_FROM_ALL ON)
    foreach(t sp_decode sp_topic mqtt nodeset_scan value parsers config s7 s7comm s7plus modbus ads fins cip melsec keyence panasonic bacnet pccc edge kube write_policy)
        add_executable(fuzz_${t} tests/fuzz/fuzz_${t}.c)
        target_compile_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined)
        target_link_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined)
        target_link_libraries(fuzz_${t} PRIVATE gw_core)
    endforeach()
endif()
