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
    src/srv_script.c
    src/srv_script_opc.c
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
    src/gw/gw_modules.c
    src/gw/gw_mqtt.c
    src/gw/gw_mqtt_io.c
    src/gw/gw_mqtt_out.c
    src/gw/gw_mqtt_pkt.c
    src/gw/gw_mqtt_props.c
    src/gw/gw_mqtt_topic.c
    src/gw/gw_kind_mqtt.c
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
    src/gw/gw_cfgsrc.c
    src/gw/gw_nodesets.c
    src/gw/gw_bindings.c
)

# Schemas and the OpenAPI document are compiled into the binary.
include(cmake/connectors.cmake)
gw_embed(main_schema ${CMAKE_CURRENT_SOURCE_DIR}/../config/schema/opcua-server.schema.json res)
list(APPEND GW_SRC ${res})
gw_embed(openapi ${CMAKE_CURRENT_SOURCE_DIR}/schema/openapi.json res)
list(APPEND GW_SRC ${res})
foreach(kind mqtt opcua sparkplug websocket) # the core's own transports
    gw_embed(kind_${kind} ${CMAKE_CURRENT_SOURCE_DIR}/schema/connectors/${kind}.json res)
    list(APPEND GW_SRC ${res})
endforeach()

# The other connector kinds are modules of their own (connectors/).
gw_load_connectors()
get_property(GW_CONNECTOR_LIBS GLOBAL PROPERTY GW_CONNECTOR_LIBRARIES)
if(GW_CONNECTOR_LIBS)
    list(REMOVE_DUPLICATES GW_CONNECTOR_LIBS)
endif()

# The JavaScript of the method ExecuteScript: knows nothing of the server
set(JS_SRC
    src/js/js_mem.c
    src/js/js_str.c
    src/js/js_obj.c
    src/js/js_ops.c
    src/js/js_lex.c
    src/js/js_parse.c
    src/js/js_parse_expr.c
    src/js/js_bind.c
    src/js/js_eval.c
    src/js/js_exec.c
    src/js/js_lib_core.c
    src/js/js_lib_math.c
    src/js/js_lib_json.c
    src/js/js_lib_string.c
    src/js/js_lib_array.c
    src/js/js_lib_array_fn.c
)
add_library(js_core STATIC ${JS_SRC})
target_include_directories(js_core PUBLIC src/js)
target_compile_options(js_core PRIVATE -std=gnu11)
target_link_libraries(js_core PUBLIC m)

add_library(gw_core STATIC ${GW_SRC} ${GW_CONNECTOR_SRC})
target_include_directories(gw_core PUBLIC src/gw api ${CJSON_DIR})
target_link_libraries(gw_core PUBLIC open62541::open62541 cjson_local
    PkgConfig::LWS PkgConfig::CURL OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${GW_CONNECTOR_LIBS} ${CMAKE_DL_LIBS} m)

# Certificate generation (srv_cert.c) uses mbedTLS directly; open62541 is built on it.
find_path(MBEDTLS_INCLUDE_DIR mbedtls/x509_crt.h)
find_library(MBEDX509_LIB mbedx509)
find_library(MBEDCRYPTO_LIB mbedcrypto)
if(NOT MBEDTLS_INCLUDE_DIR OR NOT MBEDX509_LIB OR NOT MBEDCRYPTO_LIB)
    message(FATAL_ERROR "mbedTLS (headers, mbedx509, mbedcrypto) is required")
endif()

add_executable(opcua-server ${SRV_SRC})
target_include_directories(opcua-server PRIVATE include ${CJSON_DIR} ${MBEDTLS_INCLUDE_DIR})
target_link_libraries(opcua-server PRIVATE open62541::open62541 gw_core js_core cjson_local ${MBEDX509_LIB} ${MBEDCRYPTO_LIB} m)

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
    target_include_directories(test_gw_core PRIVATE tests api/testing)
    target_link_libraries(test_gw_core PRIVATE gw_core)
    target_compile_definitions(test_gw_core PRIVATE SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
    add_test(NAME gw_core COMMAND test_gw_core)
    add_executable(test_js tests/test_js.c)
    target_include_directories(test_js PRIVATE tests api/testing)
    target_link_libraries(test_js PRIVATE js_core cjson_local)
    target_compile_definitions(test_js PRIVATE SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
    add_test(NAME js COMMAND test_js)
    add_executable(test_writes tests/test_writes.c src/srv_write_rights.c)
    target_include_directories(test_writes PRIVATE tests api/testing include src)
    target_link_libraries(test_writes PRIVATE gw_core)
    add_test(NAME writes COMMAND test_writes)
    add_executable(test_quarantine tests/test_quarantine.c)
    target_include_directories(test_quarantine PRIVATE tests api/testing)
    target_link_libraries(test_quarantine PRIVATE gw_core)
    add_test(NAME quarantine COMMAND test_quarantine)
    add_executable(test_wqueue tests/test_wqueue.c)
    target_include_directories(test_wqueue PRIVATE tests api/testing)
    target_link_libraries(test_wqueue PRIVATE gw_core)
    add_test(NAME wqueue COMMAND test_wqueue)

    # unit tests of the connector modules
    foreach(c ${GW_CONNECTORS})
        get_property(tests GLOBAL PROPERTY GW_CONNECTOR_${c}_TESTS)
        foreach(f ${tests})
            get_filename_component(t ${f} NAME_WE)
            gw_connector_program(${t} ${c} ${f})
            add_test(NAME connector_${t} COMMAND ${t})
        endforeach()
    endforeach()

    # libmosquitto is a test peer only too: an independent MQTT client that checks ours interoperates.
    pkg_check_modules(MOSQ REQUIRED IMPORTED_TARGET libmosquitto)
    # End-to-end: the binary against Mosquitto and scripted peers (needs mosquitto).
    add_executable(test_e2e tests/test_e2e.c tests/snap7_peer.c)
    target_include_directories(test_e2e PRIVATE tests api/testing)
    target_link_libraries(test_e2e PRIVATE gw_core PkgConfig::MODBUS PkgConfig::MOSQ)
    target_compile_definitions(test_e2e PRIVATE OPCUA_SERVER_BIN="$<TARGET_FILE:opcua-server>"
        FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        CONNECTORS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/connectors")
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
    target_compile_options(js_core PRIVATE ${FUZZ_FLAGS})
    # gw_core is instrumented for the fuzzer here: the server binaries are not built in this tree
    set_target_properties(opcua-server PROPERTIES EXCLUDE_FROM_ALL ON)
    foreach(c ${GW_CONNECTORS})
        target_compile_options(connector_${c} PRIVATE ${FUZZ_FLAGS})
    endforeach()
    function(gw_fuzz_target target)
        target_include_directories(${target} PRIVATE api/testing)
        target_compile_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined)
        target_link_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
        target_link_libraries(${target} PRIVATE gw_core)
    endfunction()
    foreach(t sp_decode sp_topic mqtt nodeset_scan value parsers config edge kube write_policy js)
        add_executable(fuzz_${t} tests/fuzz/fuzz_${t}.c)
        gw_fuzz_target(fuzz_${t})
    endforeach()
    target_link_libraries(fuzz_js PRIVATE js_core)
    foreach(c ${GW_CONNECTORS})
        get_property(targets GLOBAL PROPERTY GW_CONNECTOR_${c}_FUZZ)
        foreach(t ${targets})
            gw_connector_program(fuzz_${t} ${c} tests/fuzz_${t}.c)
            gw_fuzz_target(fuzz_${t})
        endforeach()
    endforeach()
endif()
