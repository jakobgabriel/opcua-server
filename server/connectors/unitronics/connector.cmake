gw_connector(unitronics
    API 1
    KIND gw_kind_unitronics
    BRIDGE gw_bridge_unitronics_in
    SOURCES
        src/gw_unitronics.c
        src/gw_unitronics_frame.c
        src/gw_kind_unitronics.c
        src/gw_kind_unitronics_io.c
        src/gw_bridge_unitronics_in.c
    TESTS tests/test_unitronics.c
    FUZZ unitronics)
