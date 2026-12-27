gw_connector(panasonic
    API 1
    KIND gw_kind_panasonic
    BRIDGE gw_bridge_panasonic_in
    SOURCES
        src/gw_panasonic.c
        src/gw_panasonic_frame.c
        src/gw_kind_panasonic.c
        src/gw_kind_panasonic_io.c
        src/gw_bridge_panasonic_in.c
    TESTS tests/test_panasonic.c
    FUZZ panasonic)
