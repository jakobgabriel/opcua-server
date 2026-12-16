# Design

## Frames

Every EtherNet/IP packet starts with a 24-byte encapsulation header: command, length of the
data, session handle, status, an 8-byte sender context and options. The connector uses:

| Command | Number | Use |
|---|---|---|
| RegisterSession | 0x65 | at connect, protocol version 1 |
| UnRegisterSession | 0x66 | at close, best effort |
| SendRRData | 0x6F | unconnected messages: Forward Open/Close, identity, unconnected PCCC |
| SendUnitData | 0x70 | connected PCCC |

The data is the common packet format: interface handle, timeout and a list of items. An
unconnected message has a null address item and an unconnected data item (0xB2); a connected
one a connected address item (0xA1, the O→T connection id) and a connected data item (0xB1,
a 2-byte sequence count and the message). Every item length is checked against the packet
before it is used, and the encapsulation length is at most 4096 bytes.

Forward Open (0x54) goes to the Connection Manager (`20 06 24 01`) with a class 3 transport
(0xA3), an RPI of 2 s, connection size 504, vendor 0xFFFE and a per-connector serial; the path
is the Message Router (`20 02 24 01`). Its reply gives the O→T connection id and must echo the
serial. Forward Close (0x4E) at close.

## PCCC

Execute PCCC (0x4B to `20 67 24 01`) carries a requestor ID (length 7, vendor, serial), then the
PCCC command: CMD 0x0F, STS 0, a 2-byte transaction number (TNS), the function and its data.
The reply echoes the requestor ID and carries 0x4F, STS, TNS, EXT STS when STS is 0xF0, and the
data.

| Function | Number | Data |
|---|---|---|
| protected typed logical read, 3 address fields | 0xA2 | byte size, file, file type, element, sub-element |
| protected typed logical write | 0xAA | the same, then the bytes |
| masked write | 0xAB | the same, then a mask and the bytes, each of the byte size |

File and element numbers above 254 take three bytes (0xFF and a 16-bit number).

| File | Type code | Element size |
|---|---|---|
| O, I, S, B, N, A | 0x82, 0x83, 0x84, 0x85, 0x89, 0x8E | 2 |
| F, L | 0x8A, 0x91 | 4 |
| T, C, R | 0x86, 0x87, 0x88 | 6 (control word, PRE/LEN, ACC/POS) |
| ST | 0x8D | 84 (length word, 82 characters with each word's bytes swapped) |

## Reads

Addresses are grouped by file and sorted by element. Neighbours up to `max_gap` elements apart
join a batch as long as it stays within `max_bytes`. The whole elements are read and each
address decoded from its offset: a member from its word, a bit from its word. I/O addresses with
a word number (`I:1.2`) are read alone with the sub-element field set. When the processor
refuses a batch (an STS), its addresses are read one by one so only the bad one is `bad`.

## State

S:1 (file 2, element 1) is read every `status_interval_ms`. Its low 5 bits are the mode (0x1E
run, 0x06 remote run, 0x11 program, 0x01 remote program, 0x07–0x09 test, …) and bit 13 the
major fault. A processor that refuses S:1 is taken as running and S:1 is not read again on that
connection.

## Late replies and lost connections

A reply to SendRRData must carry the request's sender context, and one to SendUnitData the
request's connection id and sequence count; others are late answers to timed-out requests and
are skipped. The PCCC reply must carry the request's TNS, or the connection ends. A closed
socket is reopened (session and Forward Open) and the request sent once more, at most every
5 s; otherwise the runtime reconnects with its back-off.
