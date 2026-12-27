# Connector modules. Every directory with a connector.cmake is one module: a connector kind, its
# protocol codec, its bridge into OPC UA, their schemas, unit tests, fuzz targets and emulator. See
# "Connector modules" in docs/development.md.
#
#   -DOPCUA_CONNECTORS="s7;ads"             the modules of connectors/ to build: all (default), none, or a list
#   -DOPCUA_EXTRA_CONNECTORS="/a/one;/b/two"  module directories outside this source tree
#
# A module is compiled on its own (an object library) and sees the headers in api/, its own src/ and
# the libraries it names; the core only sees the generated list of gw_module descriptors.

set(OPCUA_CONNECTORS "all" CACHE STRING "Connector modules to build: all, none, or a list such as s7;ads")
set(OPCUA_EXTRA_CONNECTORS "" CACHE STRING "Directories of connector modules outside this source tree")

file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/api/gw_module.h GW_API_LINE REGEX "^#define GW_CONNECTOR_API [0-9]+")
string(REGEX MATCH "[0-9]+" GW_CONNECTOR_API "${GW_API_LINE}")

# gw_embed(<symbol> <file> <output variable>): a file as a C string gw_res_<symbol>.
function(gw_embed sym input outvar)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/res_${sym}.c)
    add_custom_command(OUTPUT ${out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${input} -DOUTPUT=${out} -DSYMBOL=gw_res_${sym}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS ${input} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        COMMENT "Embedding ${sym}")
    set(${outvar} ${out} PARENT_SCOPE)
endfunction()

# Called by a module's connector.cmake:
#   gw_connector(<name>            the connector kind: [a-z][a-z0-9_]*
#       API <n>                    the GW_CONNECTOR_API it was written for
#       KIND <symbol>              its gw_conn_kind; the schema document is kind.json
#       [BRIDGE <symbol>]          its gw_bridge_type; the schema is bridge.json
#       SOURCES <file>...
#       [LIBRARIES <target>...]    beyond cJSON, libm and threads, e.g. OpenSSL::Crypto
#       [TESTS <file>...]          unit tests, one program each
#       [FUZZ <name>...])          tests/fuzz_<name>.c, seeds in tests/corpus/<name>
function(gw_connector name)
    cmake_parse_arguments(C "" "API;KIND;BRIDGE" "SOURCES;LIBRARIES;TESTS;FUZZ" ${ARGN})
    if(NOT name MATCHES "^[a-z][a-z0-9_]*$" OR NOT C_KIND OR NOT C_SOURCES OR C_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "${GW_CONNECTOR_DIR}/connector.cmake: gw_connector(<name> API <n> KIND <symbol> SOURCES <file>... ...)")
    endif()
    if(NOT "${C_API}" STREQUAL "${GW_CONNECTOR_API}")
        message(FATAL_ERROR "${GW_CONNECTOR_DIR}: connector '${name}' was written for connector API '${C_API}', this server has ${GW_CONNECTOR_API} (api/gw_module.h)")
    endif()
    get_property(known GLOBAL PROPERTY GW_CONNECTOR_NAMES)
    if(name IN_LIST known OR name MATCHES "^(opcua|mqtt|sparkplug|websocket)$")
        message(FATAL_ERROR "${GW_CONNECTOR_DIR}: there already is a connector kind '${name}'")
    endif()

    gw_embed(kind_${name} ${GW_CONNECTOR_DIR}/kind.json res_kind)
    set(resources ${res_kind})
    set(GW_MODULE_BRIDGE_DECL "")
    set(GW_MODULE_BRIDGE_INIT "")
    if(C_BRIDGE)
        gw_embed(bridge_${name} ${GW_CONNECTOR_DIR}/bridge.json res_bridge)
        list(APPEND resources ${res_bridge})
        set(GW_MODULE_BRIDGE_DECL "extern const gw_bridge_type ${C_BRIDGE};\nextern const char gw_res_bridge_${name}[];\n")
        set(GW_MODULE_BRIDGE_INIT "    .bridge = &${C_BRIDGE},\n    .bridge_doc = gw_res_bridge_${name},\n")
    endif()
    set(module ${CMAKE_CURRENT_BINARY_DIR}/connector_${name}.c)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/connector_module.c.in ${module} @ONLY)

    list(TRANSFORM C_SOURCES PREPEND ${GW_CONNECTOR_DIR}/)
    set(lib connector_${name})
    add_library(${lib} OBJECT ${C_SOURCES} ${resources} ${module})
    target_include_directories(${lib} PRIVATE ${GW_CONNECTOR_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/api ${CJSON_DIR})
    # what is not declared in api/ does not exist for a connector
    target_compile_options(${lib} PRIVATE -Werror=implicit-function-declaration)
    target_link_libraries(${lib} PRIVATE Threads::Threads ${C_LIBRARIES})

    set_property(GLOBAL APPEND PROPERTY GW_CONNECTOR_NAMES ${name})
    set_property(GLOBAL APPEND PROPERTY GW_CONNECTOR_LIBRARIES ${C_LIBRARIES})
    set_property(GLOBAL PROPERTY GW_CONNECTOR_${name}_DIR ${GW_CONNECTOR_DIR})
    set_property(GLOBAL PROPERTY GW_CONNECTOR_${name}_TESTS "${C_TESTS}")
    set_property(GLOBAL PROPERTY GW_CONNECTOR_${name}_FUZZ "${C_FUZZ}")
endfunction()

# Reads the manifests of the chosen modules; sets GW_CONNECTOR_SRC (for gw_core) and GW_CONNECTORS.
function(gw_load_connectors)
    file(GLOB manifests CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/connectors/*/connector.cmake)
    set(available "")
    foreach(m ${manifests})
        get_filename_component(d ${m} DIRECTORY)
        get_filename_component(n ${d} NAME)
        list(APPEND available ${n})
    endforeach()
    string(REPLACE "," ";" chosen "${OPCUA_CONNECTORS}")
    if("${chosen}" STREQUAL "all")
        set(chosen ${available})
    elseif("${chosen}" STREQUAL "none")
        set(chosen "")
    endif()
    list(REMOVE_DUPLICATES chosen)
    foreach(n ${chosen})
        if(NOT n IN_LIST available)
            string(REPLACE ";" ", " have "${available}")
            message(FATAL_ERROR "OPCUA_CONNECTORS: there is no connector module '${n}' (all, none, or a list of: ${have})")
        endif()
        set(GW_CONNECTOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/connectors/${n})
        include(${GW_CONNECTOR_DIR}/connector.cmake)
    endforeach()
    string(REPLACE "," ";" extra "${OPCUA_EXTRA_CONNECTORS}")
    foreach(d ${extra})
        get_filename_component(GW_CONNECTOR_DIR ${d} ABSOLUTE BASE_DIR ${CMAKE_BINARY_DIR})
        if(NOT EXISTS ${GW_CONNECTOR_DIR}/connector.cmake)
            message(FATAL_ERROR "OPCUA_EXTRA_CONNECTORS: ${d} has no connector.cmake")
        endif()
        include(${GW_CONNECTOR_DIR}/connector.cmake)
    endforeach()

    get_property(names GLOBAL PROPERTY GW_CONNECTOR_NAMES)
    list(SORT names)
    set(GW_LIST_DECL "")
    set(GW_LIST_ITEMS "")
    set(GW_LIST_LEFT_OUT "")
    set(objects "")
    foreach(n ${names})
        string(APPEND GW_LIST_DECL "extern const gw_module gw_module_${n};\n")
        string(APPEND GW_LIST_ITEMS "&gw_module_${n}, ")
        list(APPEND objects $<TARGET_OBJECTS:connector_${n}>)
    endforeach()
    foreach(n ${available})
        if(NOT n IN_LIST names)
            string(APPEND GW_LIST_LEFT_OUT "\"${n}\", ")
        endif()
    endforeach()
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/connector_list.c.in ${CMAKE_CURRENT_BINARY_DIR}/connector_list.c @ONLY)
    string(REPLACE ";" ", " text "${names}")
    message(STATUS "Connector modules: ${text}")
    set(GW_CONNECTORS ${names} PARENT_SCOPE)
    set(GW_CONNECTOR_SRC ${CMAKE_CURRENT_BINARY_DIR}/connector_list.c ${objects} PARENT_SCOPE)
endfunction()

# A program of a module (unit test or fuzz target): sees the module's own headers and the whole server library.
function(gw_connector_program target name file)
    get_property(dir GLOBAL PROPERTY GW_CONNECTOR_${name}_DIR)
    add_executable(${target} ${dir}/${file})
    target_include_directories(${target} PRIVATE ${dir}/src ${CMAKE_CURRENT_SOURCE_DIR}/api/testing)
    target_link_libraries(${target} PRIVATE gw_core)
endfunction()
