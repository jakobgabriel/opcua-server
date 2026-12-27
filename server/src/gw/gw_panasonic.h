/* Panasonic FP MEWTOCOL-COM: addressing, commands, values and frames, used by the "panasonic"
 * connector kind, the panasonic-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<device><number>[.<bit>][:<type>[:<order>]]"
 *   device  relays:   X Y R L (word and one hex digit: R10A is relay A of word 10; bool)
 *           words:    WX WY WR WL (16 relays), DT LD FL (data, link and file registers)
 *           timers:   T C (contacts, bool, read-only), SV EV (preset and elapsed value, 16 bits)
 *   bit     .0 .. .F (hex), a bit of a DT, LD or FL word; read-only (there is no command for one)
 *   type    bool (relays, contacts, bits) | int16 uint16 int32 uint32 int64 uint64 float32 float64
 *           | bcd16 bcd32 | string<n> (n bytes). Default uint16; SV and EV are int16 or uint16.
 *   order   abcd | cdab | badc | dcba, how the bytes abcd (a most significant) lie in the words;
 *           defaults to the connector's byte_order ("cdab": the low word first). A string has its
 *           first character in the low byte of a word, with badc and dcba in the high byte. */
#ifndef GW_PANASONIC_H
#define GW_PANASONIC_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { MW_BOOL, MW_I16, MW_U16, MW_I32, MW_U32, MW_I64, MW_U64, MW_F32, MW_F64, MW_BCD16, MW_BCD32, MW_STRING } mw_type;

/* How a device is read and written: RCC/WCC and WCS (relays), RD/WD, RS/WS, RK/WK, RCS/RCP. */
typedef enum { MW_RELAYS, MW_DATA, MW_PRESET, MW_ELAPSED, MW_CONTACT } mw_group;

typedef struct {
    const char *name;
    mw_group group;
    char area; /* the letter in the command; relays and their words share it */
    bool bit;  /* numbered by relay or contact, a bool */
    bool readonly;
    uint32_t max_number;
} mw_device;

typedef struct {
    const mw_device *dev;
    uint32_t number; /* of a relay: word * 16 + relay */
    int bit;         /* a bit of a word: 0..15, or -1 */
    mw_type type;
    int strlen; /* MW_STRING: bytes */
    bool byte_swap, word_swap;
} mw_addr;

/* Parse; on failure returns false and sets *why (malloc'd). order: the default word order. */
bool mw_parse_address(const char *address, const char *order, mw_addr *out, char **why);
const char *mw_why_readonly(const mw_addr *a); /* NULL: writable */

uint32_t mw_start(const mw_addr *a); /* the first word (of a contact: its number) */
int mw_count(const mw_addr *a);      /* words */
bool mw_same_words(const mw_addr *a, const mw_addr *b); /* one read can hold both */

/* The longest command (without header, station and checksum) and the most words of a reply in a
 * standard frame ('%', 118 characters) and in an expansion frame ('<', 2048). */
#define MW_STD_COMMAND 111
#define MW_EXT_COMMAND 2041
#define MW_STD_WORDS 27
#define MW_EXT_WORDS 509
#define MW_MAX_CONTACTS 8 /* in one RCP */
#define MW_MAX_LINE 2048

/* ---- commands: the text after '#', 0-terminated. All return its length, 0 when it does not fit. */

size_t mw_read_command(char *buf, size_t cap, const mw_addr *a, uint32_t start, int count);
/* Reads 1 to MW_MAX_CONTACTS timer and counter contacts. */
size_t mw_contacts_command(char *buf, size_t cap, const mw_addr *const *a, size_t n);
/* The command that writes value to a, at most cap - 1 characters; 0 with invalid_request/422. */
size_t mw_write_command(char *buf, size_t cap, const mw_addr *a, const cJSON *value, gw_err *err);
/* The words of a read that began at word run_start -> the value of a. NULL with *why (malloc'd)
 * for an invalid BCD digit. */
cJSON *mw_decode(const mw_addr *a, const uint16_t *run, uint32_t run_start, char **why);

/* ---- frames (gw_panasonic_frame.c) */

/* "%01#<cmd><BCC>\r" or "<01#...". station 1..99, or 0 for "EE", whoever is connected. */
size_t mw_frame(char *buf, size_t cap, bool ext, int station, const char *cmd);

typedef enum { MW_OK, MW_ERROR, MW_INVALID } mw_result;
typedef struct {
    const char *data; /* what follows the response code, not terminated */
    size_t len;
    int error; /* MW_ERROR: the code, 0..99 */
} mw_reply;
/* A reply line without its CR to a command that begins with cmd's two letters. MW_INVALID: no
 * MEWTOCOL frame, a wrong checksum, another station or command, or one of several frames. */
mw_result mw_parse_reply(const char *line, size_t n, int station, const char *cmd, mw_reply *r);
const char *mw_error_text(int code); /* never NULL */
/* Exactly want words, four hexadecimal digits each, the low byte first. */
bool mw_words(const char *data, size_t n, uint16_t *out, size_t want);
bool mw_bits(const char *data, size_t n, bool *out, size_t want); /* '0' or '1' each */
/* The reply to RT: RUN or not, and the self-diagnostic error code (0: none). */
bool mw_status(const char *data, size_t n, bool *run, uint32_t *error);

#endif
