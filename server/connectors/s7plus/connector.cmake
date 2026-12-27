gw_connector(s7plus
    API 1
    KIND gw_kind_s7plus
    BRIDGE gw_bridge_s7plus_in
    SOURCES
        src/gw_s7plus.c
        src/gw_s7plus_req.c
        src/gw_s7plus_resp.c
        src/gw_s7plus_types.c
        src/gw_s7plus_names.c
        src/gw_s7plus_plain.c
        src/gw_s7plus_value.c
        src/gw_s7plus_conn.c
        src/gw_s7plus_session.c
        src/gw_kind_s7plus.c
        src/gw_kind_s7plus_rw.c
        src/gw_kind_s7plus_browse.c
        src/gw_bridge_s7plus_in.c
        src/gw_bridge_s7plus_in_expand.c
    LIBRARIES OpenSSL::SSL OpenSSL::Crypto
    TESTS tests/test_s7plus.c
    FUZZ s7plus)
