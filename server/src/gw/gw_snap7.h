/* snap7 (the S7 protocol library, LGPL-3.0) loaded at run time.
 *
 * The gateway does not link snap7: the "s7" connector kind loads libsnap7.so.1
 * with dlopen when it first starts a connection, so the binary runs without it
 * and the kind reports a clear error until it is installed. OPCUA_SNAP7_LIB
 * names the library file to load instead.
 *
 * snap7.h cannot be included from C next to <stdbool.h> (it typedefs bool and
 * defines non-static constants), so the few declarations used here are
 * repeated; they match snap7 1.4. */
#ifndef GW_SNAP7_H
#define GW_SNAP7_H

#include <stdint.h>

typedef uintptr_t s7obj;

#pragma pack(push, 1)
typedef struct {
    int Area, WordLen, Result, DBNumber, Start, Amount;
    void *pdata;
} s7_data_item;
#pragma pack(pop)

typedef struct {
    char ModuleTypeName[33], SerialNumber[25], ASName[25], Copyright[27], ModuleName[25];
} s7_cpu_info;

typedef struct {
    char Code[21];
    uint8_t V1, V2, V3;
} s7_order_code;

typedef struct {
    int BlkType, BlkNumber, BlkLang, BlkFlags, MC7Size, LoadSize, LocalData, SBBLength, CheckSum, Version;
    char CodeDate[11], IntfDate[11], Author[9], Family[9], Header[9];
} s7_block_info;

/* client areas and word lengths */
enum { S7A_PE = 0x81, S7A_PA = 0x82, S7A_MK = 0x83, S7A_DB = 0x84, S7A_CT = 0x1C, S7A_TM = 0x1D };
enum { S7WL_BIT = 1, S7WL_BYTE = 2, S7WL_COUNTER = 0x1C, S7WL_TIMER = 0x1D };
/* server areas */
enum { S7SRV_PE = 0, S7SRV_PA = 1, S7SRV_MK = 2, S7SRV_CT = 3, S7SRV_TM = 4, S7SRV_DB = 5 };
/* parameters */
enum { S7P_LOCAL_PORT = 1, S7P_REMOTE_PORT = 2, S7P_PING_TIMEOUT = 3, S7P_SEND_TIMEOUT = 4, S7P_RECV_TIMEOUT = 5,
       S7P_PDU_REQUEST = 10 };
enum { S7_CONN_PG = 1, S7_CONN_OP = 2, S7_CONN_BASIC = 3 };
enum { S7_CPU_UNKNOWN = 0x00, S7_CPU_STOP = 0x04, S7_CPU_RUN = 0x08 };
enum { S7_BLOCK_DB = 0x41 };
#define S7_MAX_VARS 20

/* error classes (snap7 errors are <client|iso|tcp> bit fields) */
#define S7E_CLI_MASK 0xFFF00000
#define S7E_ISO_MASK 0x000F0000
#define S7E_TCP_MASK 0x0000FFFF
#define S7E_JOB_TIMEOUT 0x02000000
#define S7E_INVALID_PLC_ANSWER 0x00800000
#define S7E_ADDRESS_OUT_OF_RANGE 0x00900000
#define S7E_INVALID_TRANSPORT_SIZE 0x00A00000
#define S7E_WRITE_DATA_SIZE_MISMATCH 0x00B00000
#define S7E_ITEM_NOT_AVAILABLE 0x00C00000
#define S7E_INVALID_VALUE 0x00D00000
#define S7E_FUNCTION_REFUSED 0x02300000
#define S7E_NEED_PASSWORD 0x01D00000
#define S7E_INVALID_PASSWORD 0x01E00000

typedef struct {
    s7obj (*Cli_Create)(void);
    void (*Cli_Destroy)(s7obj *c);
    int (*Cli_SetConnectionParams)(s7obj c, const char *address, uint16_t local_tsap, uint16_t remote_tsap);
    int (*Cli_SetConnectionType)(s7obj c, uint16_t type);
    int (*Cli_ConnectTo)(s7obj c, const char *address, int rack, int slot);
    int (*Cli_Connect)(s7obj c);
    int (*Cli_Disconnect)(s7obj c);
    int (*Cli_SetParam)(s7obj c, int param, void *value);
    int (*Cli_ReadArea)(s7obj c, int area, int db, int start, int amount, int wordlen, void *data);
    int (*Cli_WriteArea)(s7obj c, int area, int db, int start, int amount, int wordlen, void *data);
    int (*Cli_ReadMultiVars)(s7obj c, s7_data_item *items, int n);
    int (*Cli_GetPduLength)(s7obj c, int *requested, int *negotiated);
    int (*Cli_GetPlcStatus)(s7obj c, int *status);
    int (*Cli_GetCpuInfo)(s7obj c, s7_cpu_info *info);
    int (*Cli_GetOrderCode)(s7obj c, s7_order_code *info);
    int (*Cli_ListBlocksOfType)(s7obj c, int type, uint16_t *list /* capacity in *count */, int *count);
    int (*Cli_GetAgBlockInfo)(s7obj c, int type, int number, s7_block_info *info);
    int (*Cli_SetSessionPassword)(s7obj c, char *password);
    int (*Cli_ErrorText)(int error, char *text, int len);
    s7obj (*Srv_Create)(void);
    void (*Srv_Destroy)(s7obj *s);
    int (*Srv_SetParam)(s7obj s, int param, void *value);
    int (*Srv_StartTo)(s7obj s, const char *address);
    int (*Srv_Stop)(s7obj s);
    int (*Srv_RegisterArea)(s7obj s, int area, uint16_t index, void *data, int size);
    int (*Srv_SetCpuStatus)(s7obj s, int status);
    int (*Srv_LockArea)(s7obj s, int area, uint16_t index);
    int (*Srv_UnlockArea)(s7obj s, int area, uint16_t index);
} gw_snap7_api;

/* The loaded library, or NULL with *why set (static text). Thread-safe; loads once. */
const gw_snap7_api *gw_snap7(const char **why);
/* snap7's text for an error code, into buf. */
const char *gw_snap7_error(int code, char *buf, int len);

#endif
