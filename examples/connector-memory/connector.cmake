# A connector module outside the server's source tree. Build the server with it:
#   cmake -S server -B build -DOPCUA_EXTRA_CONNECTORS=$PWD/examples/connector-memory ...
gw_connector(memory
    API 1
    KIND gw_kind_memory
    SOURCES src/gw_kind_memory.c
    TESTS tests/test_memory.c)
