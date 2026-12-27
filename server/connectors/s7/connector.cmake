gw_connector(s7
    API 1
    KIND gw_kind_s7
    BRIDGE gw_bridge_s7_in
    SOURCES
        src/gw_s7.c
        src/gw_s7_value.c
        src/gw_s7_udt.c
        src/gw_s7_scl.c
        src/gw_s7comm.c
        src/gw_s7comm_rw.c
        src/gw_s7comm_ud.c
        src/gw_s7comm_ctl.c
        src/gw_s7comm_blocks.c
        src/gw_kind_s7.c
        src/gw_kind_s7_info.c
        src/gw_kind_s7_call.c
        src/gw_kind_s7_udts.c
        src/gw_bridge_s7_in.c
    TESTS tests/test_s7.c tests/test_s7_udt.c tests/test_s7comm.c
    FUZZ s7 s7comm)
