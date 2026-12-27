gw_connector(saia
    API 1
    KIND gw_kind_saia
    BRIDGE gw_bridge_saia_in
    SOURCES
        src/gw_saia.c
        src/gw_saia_frame.c
        src/gw_kind_saia.c
        src/gw_kind_saia_io.c
        src/gw_bridge_saia_in.c
    TESTS tests/test_saia.c
    FUZZ saia)
