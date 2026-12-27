gw_connector(bacnet
    API 1
    KIND gw_kind_bacnet
    BRIDGE gw_bridge_bacnet_in
    SOURCES
        src/gw_bacnet.c
        src/gw_bacnet_value.c
        src/gw_bacnet_frame.c
        src/gw_kind_bacnet.c
        src/gw_kind_bacnet_io.c
        src/gw_kind_bacnet_browse.c
        src/gw_bridge_bacnet_in.c
    TESTS tests/test_bacnet.c
    FUZZ bacnet)
