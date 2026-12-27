gw_connector(fins
    API 1
    KIND gw_kind_fins
    BRIDGE gw_bridge_fins_in
    SOURCES
        src/gw_fins.c
        src/gw_kind_fins.c
        src/gw_bridge_fins_in.c
    TESTS tests/test_fins.c
    FUZZ fins)
