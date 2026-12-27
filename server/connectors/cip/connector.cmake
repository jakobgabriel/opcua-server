gw_connector(cip
    API 1
    KIND gw_kind_cip
    BRIDGE gw_bridge_cip_in
    SOURCES
        src/gw_cip.c
        src/gw_kind_cip.c
        src/gw_bridge_cip_in.c
    TESTS tests/test_cip.c
    FUZZ cip)
