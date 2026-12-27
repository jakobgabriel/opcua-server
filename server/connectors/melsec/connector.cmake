gw_connector(melsec
    API 1
    KIND gw_kind_melsec
    BRIDGE gw_bridge_melsec_in
    SOURCES
        src/gw_melsec.c
        src/gw_melsec_frame.c
        src/gw_kind_melsec.c
        src/gw_kind_melsec_io.c
        src/gw_bridge_melsec_in.c
    TESTS tests/test_melsec.c
    FUZZ melsec)
