gw_connector(ads
    API 1
    KIND gw_kind_ads
    BRIDGE gw_bridge_ads_in
    SOURCES
        src/gw_ads.c
        src/gw_kind_ads.c
        src/gw_bridge_ads_in.c
    TESTS tests/test_ads.c
    FUZZ ads)
