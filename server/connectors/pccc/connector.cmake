gw_connector(pccc
    API 1
    KIND gw_kind_pccc
    BRIDGE gw_bridge_pccc_in
    SOURCES
        src/gw_pccc.c
        src/gw_pccc_frame.c
        src/gw_kind_pccc.c
        src/gw_kind_pccc_io.c
        src/gw_bridge_pccc_in.c
    TESTS tests/test_pccc.c
    FUZZ pccc)
