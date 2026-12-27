gw_connector(keyence
    API 1
    KIND gw_kind_keyence
    BRIDGE gw_bridge_keyence_in
    SOURCES
        src/gw_keyence.c
        src/gw_keyence_reply.c
        src/gw_kind_keyence.c
        src/gw_kind_keyence_io.c
        src/gw_bridge_keyence_in.c
    TESTS tests/test_keyence.c
    FUZZ keyence)
