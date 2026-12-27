gw_connector(modbus
    API 1
    KIND gw_kind_modbus
    BRIDGE gw_bridge_mb_in
    SOURCES
        src/gw_modbus.c
        src/gw_mbclient.c
        src/gw_mbclient_pdu.c
        src/gw_mbclient_serial.c
        src/gw_kind_modbus.c
        src/gw_kind_modbus_holes.c
        src/gw_kind_modbus_call.c
        src/gw_bridge_mb_in.c
    TESTS tests/test_modbus.c tests/test_mbclient.c
    FUZZ modbus modbus_addr)
