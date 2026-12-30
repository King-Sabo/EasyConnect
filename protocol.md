# EasyConnect wire protocol

This document describes the bytes the EasyConnect tools put on the cable, precisely enough to write a compatible peer. There are two independent protocols on the same transport: **EasyShell** (`EasyServer` / `EasyClient`, magic `CLBU`, version 2) and **EasyTun** (magic `CTUN`, version 3). They do not interoperate: both ends must run the same tool, and with EasyTun the same mode (`server`/`client` or `l3`).

Source of truth: `common/frame.h` and `common/frame.cpp` for EasyShell, `common/mux.h`, `common/mux.cpp` and `tun/main.cpp` for EasyTun, `common/crc32.h` for the checksum. `tests/test_framing.cpp` pins the constants.

## 1. Transport

The Prolific PL27A1 is a USB 3.0 device with two upstream ports. What one host writes to its bulk OUT endpoint, the other host reads from its bulk IN endpoint, in order. There is no addressing and no connection: the cable is two FIFOs, one per direction.

| Property | Value |
|---|---|
| USB ID | VID `067B`, PID `27A1` (stock) or `27A7` |
| Interface | the one with a bulk IN/OUT pair that is not mass storage (`MI_00`; `MI_01` is a virtual driver CD) |
| Endpoints | first bulk IN and first bulk OUT endpoint of that interface |
| Access | Windows: WinUSB. Linux: libusb/usbfs, with the kernel's `plusb` network driver detached |

Rules for an implementation:

- **Treat the link as a byte stream.** USB transfer boundaries carry no meaning. One read may return part of a frame or several frames.
- **Write one frame per transfer and end it with a short packet.** If the frame length is a multiple of the endpoint's packet size, follow it with a zero-length packet. This is not needed for correctness, but without it the peer's pending read does not complete until its buffer fills or its timeout expires.
- **Never discard data from a read that timed out.** A cancelled transfer can still have delivered bytes.
- **Keep reading.** When the FIFO is full the peer's writes block. The tools give up on a write after 15 seconds.
- **Expect stale data.** The FIFO is not flushed when a program exits, so the first bytes after opening may belong to an earlier session. Section 3.4 and 4.3 say how each protocol tells old from new.

## 2. Common framing rules

All integers are **little-endian**. Headers are packed, without padding.

A receiver appends incoming bytes to a buffer and then repeats:

1. Wait until a full header is available.
2. If the magic or the version does not match, or `len` exceeds 1 MiB (1048576), drop **one byte** and start over.
3. Wait until `len` payload bytes are available.
4. If the CRC does not match, drop **one byte** and start over.
5. Deliver the frame. Ignore unknown types.

If nothing arrives for a while (the tools use 500 ms) and step 3 is still waiting, look for a complete valid frame further on in the buffer. If there is one, drop everything before it: the sender of the incomplete frame died while writing it. Otherwise keep waiting.

This resynchronizes after garbage, stale data or a damaged frame. It also means that a frame with a different version is skipped silently: there is no version negotiation.

### CRC

`crc` covers the **payload only**. It is `0` for an empty payload, and an empty payload is not checked.

| Parameter | Value |
|---|---|
| Width | 32, reflected input and output |
| Polynomial (reflected) | `0xEDB88320` |
| Initial value / final XOR | `0xFFFFFFFF` / `0xFFFFFFFF` |
| Check value, CRC of ASCII `123456789` | `0xCBF43926` |

This is the standard CRC-32 (IEEE 802.3), the same as zlib's `crc32()`.

## 3. EasyShell (magic `CLBU`, version 2)

An interactive shell. The server runs until it is stopped and serves one client after the other; each client gets a fresh shell on a pseudo console (Windows) or pseudo terminal (Linux). The client is the terminal.

### 3.1 Header, 20 bytes

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `magic` | bytes `43 4C 42 55` (`CLBU`), `0x55424C43` as an integer |
| 4 | 1 | `type` | see 3.2 |
| 5 | 1 | `flags` | 0, reserved |
| 6 | 2 | `version` | 2 |
| 8 | 4 | `seq` | per-sender counter, starts at 0; informational, not checked |
| 12 | 4 | `len` | payload length |
| 16 | 4 | `crc` | payload CRC |

### 3.2 Frame types

| Type | Name | Direction | Payload |
|---:|---|---|---|
| 1 | `Hello` | both | `HelloInfo`, 8 bytes (3.3); opens a session |
| 2 | `Data` | both | server to client: terminal output; client to server: keyboard input |
| 3 | `Bye` | client to server | empty; the client is leaving, the server ends the shell |
| 4 | `Ping` | both | empty; answered with `Pong` (the Windows client ignores it) |
| 5 | `Pong` | both | empty |
| 6 | `Exit` | server to client | `u32` exit code; the shell has ended |
| 7 | `Resize` | client to server | `u16` columns, `u16` rows |

`Data` is a raw VT/ANSI byte stream in UTF-8 and is not interpreted by the tools. A multi-byte character or escape sequence may be split across frames. Keys are sent as a terminal in raw mode would send them, so Ctrl-C is the byte `03`.

On a Linux server a shell killed by a signal reports the exit code 128 + signal number.

### 3.3 `HelloInfo`

| Offset | Size | Field | Values |
|---:|---:|---|---|
| 0 | 1 | `abi` | 1; with any other value the payload is ignored |
| 1 | 1 | `platform` | 0 unknown, 1 Windows, 2 Linux |
| 2 | 1 | `role` | 0 unknown, 1 server, 2 client |
| 3 | 1 | `flags` | bit 0: VT stream, bit 1: UTF-8 |
| 4 | 4 | `session` | random non-zero number chosen by the client; the server repeats it |

`session` was added later. A 4-byte payload without it is valid and counts as 0, meaning that the peer does not know session numbers.

### 3.4 Session

```mermaid
sequenceDiagram
    participant C as EasyClient
    participant S as EasyServer
    Note over S: waits, sends nothing
    loop every second until answered
        C->>S: Hello (role=client, session=n)
    end
    S->>C: Hello (role=server, session=n)
    Note over S: starts a shell
    C->>S: Resize (cols, rows)
    loop interactive
        C->>S: Data (keys)
        S->>C: Data (output)
        C->>S: Resize (on window change)
    end
    alt shell ends or server is stopped
        S->>C: Data (remaining output)
        S->>C: Exit (code)
    else user quits
        C->>S: Bye
        Note over S: ends the shell
    end
    Note over S: waits for the next client
```

- **The client opens the session.** The server sends nothing before it has received a `Hello`, and ignores everything else while it waits.
- **The client ignores everything until the matching `Hello`**, that is one with its own session number (or 0, from a server without session numbers). Whatever comes earlier is left over from a previous session. The client may send keys and sizes right away, without waiting; EasyClient holds them back until the server has answered.
- **The client repeats its `Hello`**, with the same session number, until it is answered: the cable may lose what is sent while nobody reads at the other end. The server ignores copies, during the session and after it. (Session number 0 marks an old client that sends one `Hello` only.)
- **A `Hello` with another session number during a session means that the old client is gone** and a new one has started. The server ends the old shell and starts a new session.
- **No `Bye` after `Exit`, and no `Exit` after `Bye`.** The peer is no longer reading, so the frame would only stay in the FIFO.

## 4. EasyTun (magic `CTUN`, version 3)

Carries many TCP connections at once (section 4.3) or raw IP packets (section 4.4).

### 4.1 Header, 24 bytes

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `magic` | bytes `43 54 55 4E` (`CTUN`), `0x4E555443` as an integer |
| 4 | 1 | `type` | see 4.2 |
| 5 | 1 | `flags` | 0, reserved |
| 6 | 2 | `version` | 3 |
| 8 | 4 | `stream` | connection the frame belongs to; 0 where unused |
| 12 | 4 | `seq` | per-sender counter over all streams, starts at 0; informational, not checked |
| 16 | 4 | `len` | payload length |
| 20 | 4 | `crc` | payload CRC |

### 4.2 Frame types

| Type | Name | Direction | Payload |
|---:|---|---|---|
| 1 | `Hello` | both | empty; sent once after opening: "I have just started" |
| 2 | `Open` | client to server | `u16` port, then the host name or address (rest of the payload, no terminator) |
| 3 | `OpenAck` | server to client | `u8` status: 1 connected, 0 refused or failed |
| 4 | `Data` | both | TCP payload; the tools send at most 16384 bytes per frame |
| 5 | `Close` | both | empty; the connection is finished in both directions |
| 6 | `Ping` | both | empty; answered with `Pong` |
| 7 | `Pong` | both | empty |
| 8 | `IpPacket` | both, `l3` mode only | exactly one raw IP packet; `stream` is 0 |

### 4.3 TCP forwarding

```mermaid
sequenceDiagram
    participant A as Application
    participant C as EasyTun client
    participant S as EasyTun server
    participant T as Target service
    A->>C: TCP connect
    C->>S: Open (stream n, port, host)
    S->>T: TCP connect
    S->>C: OpenAck (stream n, 1)
    A->>C: bytes
    C->>S: Data (stream n)
    S->>T: bytes
    T->>S: bytes
    S->>C: Data (stream n)
    C->>A: bytes
    T->>S: end of stream
    S->>C: Close (stream n)
    C->>A: remaining bytes, then end of stream
```

- **Stream ids** are chosen by the client: consecutive numbers from a random start, so that frames left over from an earlier client match no current stream.
- **`Hello` resets the peer.** The server then closes all connections, since they belong to a client that no longer exists. The client closes those that were already established, since a restarted server does not know them.
- **The server outlives its clients.** If a write times out because nobody is reading, the server closes the connections and keeps waiting. In `l3` mode it drops the packet.
- **Host names** are resolved on the server. The server checks host (case-insensitive text comparison) and port against its allow list before connecting. The default allows only `127.0.0.1:3389` on Windows and `127.0.0.1:22` on Linux.
- **The client sends no `Data` before `OpenAck` = 1.** It gives up after 10 seconds and sends `Close`. When it exits, it sends `Close` for every open stream.
- **`Close`** ends both directions. The receiver delivers what it has already received and then closes. Frames for unknown streams are ignored, which covers the case where both sides close at once.
- **Flow control** is the FIFO itself. A receiver stops reading the cable while a stream has more than 4 MiB waiting for its socket. One stalled connection can therefore hold up all the others.

### 4.4 Layer-3 mode

Each end has a virtual network adapter (Wintun on Windows, `/dev/net/tun` on Linux). Every packet the system routes into the adapter becomes one `IpPacket` frame, and every received `IpPacket` is handed to the system unchanged. There is no Ethernet header and no fragmentation; the adapter MTU (default 1400) limits the size. IPv6 packets are carried like any other, but the tools configure only IPv4 addresses.

Addresses are not negotiated. The defaults are `10.77.0.1/24` for the client and `10.77.0.2/24` for the server.

## 5. Known limitations

- **No recovery of lost data.** A damaged frame is dropped without notice. In `l3` mode that is harmless, because the protocols above retransmit. For `Data` frames it leaves a gap in a TCP connection or in the terminal output. A receiver could detect this through `seq`, but the tools do not.
- **The header is not protected** by the CRC. A bit error in `stream` or `type` goes unnoticed.
- **No half-close.** Protocols that shut down one direction and keep reading the other lose the rest of the answer.
- **No authentication and no encryption.** Whoever holds the other end of the cable is trusted.

Anything that changes the meaning of existing bytes needs a new `version`. New frame types do not: receivers ignore types they do not know.

## 6. Version history

| EasyShell | EasyTun | Change |
|---:|---:|---|
| 1 | 2 | first builds; the CRC used the non-standard polynomial `0xEDB88820` |
| 2 | 3 | standard CRC-32 |
| 2 | 3 | compatible addition: session number in the EasyShell `Hello`, server waits for the client's `Hello`; `Hello` resets EasyTun connections |
| 2 | 3 | compatible addition (release 1.0.1): EasyClient repeats its `Hello` until it is answered, EasyServer ignores the copies |

Builds with different versions ignore each other's frames, so both ends must be updated together.
