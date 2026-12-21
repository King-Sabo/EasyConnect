# EasyConnect Suite

Two tools for talking to a machine over a StarTech USB3LINK (Prolific PL27A1)
host-to-host USB3 cable — useful when the target system has no usable network
address, e.g. a box whose always-on VPN captures all routing.

- **EasyShell** (`EasyServer` / `EasyClient`) — interactive `cmd`/`powershell`
  console over the cable.
- **EasyTun** — multi-stream TCP forwarder over the cable; run the real client
  (RDP/VNC/SSH) against `localhost`. Loopback isn't routed through the VPN, so it
  sidesteps the full-tunnel problem.

All three share one static lib, **EasyCommon** (WinUSB device layer + framing).

## Build
VS2022, open `EasyConnect.sln`, build `Debug|x64` or `Release|x64`.
Toolset v143, static runtime (/MT, /MTd). Outputs in `x64\<cfg>\`:
`EasyServer.exe`, `EasyClient.exe`, `EasyTun.exe`.

## Driver (applies to all)
The cable's **data interface** must be bound to **WinUSB** on both ends. These
cables are **composite**: the StarTech/Prolific PL27A1 exposes `MI_00` ("USB-To-USB
Cable Bridge", the data link) plus `MI_01` ("USB Mass Storage Device", a virtual CD
for drivers). WinUSB must go on `MI_00` — not the CD and not the composite parent.
Binding the parent is what yields `WinUsb_Initialize … ERROR_NOT_ENOUGH_MEMORY (0x8)`.

Use the built-in **Self-install** below; it targets `MI_00` automatically. The tools
then discover the WinUSB interface by walking the device tree and reading the
interface's `DeviceInterfaceGUIDs` from its **hardware key** (Device Parameters), so
`EasyServer --list` / `EasyTun list` will show it once bound.

Common device options (all exes): `--vid HHHH --pid HHHH --path <devicepath>`.
Default match: VID 067B, PID 27A7 then 27A1.

> Only one process may hold the interface at a time. A file manager or transfer app
> with an open data connection to the cable (e.g. Total Commander's USB link,
> PCLinq/WET) will cause `CreateFile: Access is denied (0x5)` — close it first.

### Self-install (bind WinUSB from EasyConnect)
Any exe accepts `install` / `uninstall` (EasyTun as a sub-command; EasyServer and
EasyClient as `--install` / `--uninstall`), with optional `--mi N` to force a
composite interface:
```
EasyTun install              # auto-pick (skips the mass-storage interface)
EasyTun install --mi 0       # force MI_00 explicitly
EasyTun uninstall
```
Run it on **both ends**. It self-elevates (UAC), then, with no external deps:
1. finds the cable's data interface and its hardware ID (prefers vendor-class, then
   any non-storage interface; mass-storage only as a last resort),
2. writes a WinUSB INF for that hardware ID with a fresh `DeviceInterfaceGUID` and a
   permissive device security descriptor (see Security),
3. builds a SHA-256 catalog over the INF with the in-box `New-FileCatalog` cmdlet,
4. generates a self-signed code-signing cert, trusts it machine-wide (LocalMachine
   `Root` + `TrustedPublisher`) and places it in `LocalMachine\My` to sign with,
5. signs the catalog with `Set-AuthenticodeSignature` (SHA-256),
6. binds the package with `pnputil /add-driver … /install`.

pnputil may report a reboot is recommended (`3010`) because it replaces the driver
on a live device — **replug the cable** (or reboot) so the new `DeviceInterfaceGUID`
and security descriptor take effect, then `--list` will show the interface.

`uninstall` removes the driver package (matches `oemN.inf` by our INF name,
locale-proof) **and** deletes the self-signed cert from the three stores and its key
container. Needs Windows 10 1809+. Implementation: `common/driver.cpp`.

### Security considerations
This is a personal-lab mechanism; the trade-offs are deliberate but worth knowing,
especially on a managed/hardened machine:

- **A self-signed cert is added to LocalMachine `Root` and `TrustedPublisher`.**
  While present, anything signed by it is trusted machine-wide (code and drivers),
  so it widens the machine's trust surface. The signing key is created **2048-bit,
  non-exportable** in a machine key container, which limits key theft, but the trust
  anchor itself is the risk. `uninstall` removes both the cert and the key container
  — run it when you're done, or manage the cert via `certlm.msc`.
- **The device gets a permissive security descriptor** (`D:P(A;;GA;;;SY)(A;;GA;;;BA)
  (A;;GA;;;WD)`) so any user — not just admins — can open the cable without
  elevation. That means any local user can use the link; tighten the DACL in the INF
  (drop `WD`, keep `BA`/`SY`, or use `IU` for interactive users) if that matters.
- **The link itself has no authentication or encryption** (shell and tunnel alike).
  It's a physical point-to-point cable; treat anything on it as plaintext, and add a
  shared-secret check in the `Hello` exchange if either endpoint isn't trusted.
- **`install` requires admin**; it modifies the driver store and machine cert stores.
  On a box with WDAC / Smart App Control / an enterprise driver-signing policy, a
  self-signed package may be refused outright — there you'd need a properly issued
  code-signing cert instead.

---

## EasyShell — remote console
Target machine (runs the shell):
```
EasyServer --shell powershell        # or: --shell cmd   [--cols N --rows N]
```
Terminal machine:
```
EasyClient                           # Ctrl-] to quit
```
The server runs the shell under a **pseudoconsole (ConPTY)**, so cmd/PowerShell
emit full VT — colours, cursor control and the OSC window-title ("caption"). The
client switches its console into a VT terminal (`ENABLE_VIRTUAL_TERMINAL_PROCESSING`
for output, `ENABLE_VIRTUAL_TERMINAL_INPUT` + raw input) and renders them; arrow/
function keys and Ctrl-C pass through to the remote shell, so **Ctrl-]** is the
local quit. ConPTY requires **Windows 10 1809+**. Server extra flags:
`--shell cmd|powershell|<exe>`, `--cols`, `--rows`.

## EasyTun — TCP forwarder
One binary, two roles. For RDP, the cable's data interface must reach the target
system directly (if the target is itself behind a passthrough, expose the cable
to it there), so both ends are Windows:

```
workstation (Windows)  ──USB3 cable──  target system (Windows)
  EasyTun client                         EasyTun server
  mstsc -> 127.0.0.1:3389                 -> 127.0.0.1:3389 (target's own RDP)
```

Target system:
```
EasyTun server --allow 127.0.0.1:3389
```
Workstation:
```
EasyTun client -L 3389:127.0.0.1:3389
mstsc /v:127.0.0.1:3389
```
Multiple services at once (RDP + SSH):
```
EasyTun client -L 3389:127.0.0.1:3389 -L 2222:127.0.0.1:22
```
CLI:
```
EasyTun list
EasyTun server [--allow host:port]... [--allow-any] [devopts]
EasyTun client [--bind ADDR] -L lport:rhost:rport [-L ...]  [devopts]
```
- Client listeners bind to `127.0.0.1` by default; use `--bind 127.0.0.2` for RDP,
  since `mstsc /v:127.0.0.1` refuses to connect to the local machine ("you already
  have a console session", `0x708`).
- Server is default-deny: without `--allow`/`--allow-any` it permits only
  `127.0.0.1:3389`. `rhost` resolves on the server side, so it can also reach
  anything the server box can (`-L 8080:10.0.0.5:80` with `--allow 10.0.0.5:80`).

### Server as a service (survive sign-out)
A normal `EasyTun server` runs in your interactive session and dies when you sign
out — a problem for RDP into a single-session client Windows, where you must sign
the console user out first to avoid `0x708`. Run the server as a **LocalSystem
service** instead: it lives in session 0 and keeps bridging across sign-out.
```
EasyTun service install [--allow host:port]... [devopts]   # creates EasyTunServer (demand-start)
EasyTun service start                                       # then sign out
EasyTun service stop
EasyTun service uninstall
```
Notes:
- `install`/`start`/`stop`/`uninstall` need admin; EasyTun self-elevates (UAC).
- Runs as LocalSystem, which the self-install's WinUSB security descriptor grants
  access (`…;;;SY`). If `MI_00` is on `transfercable.inf` and LocalSystem is denied,
  reconfigure the account: `sc config EasyTunServer obj= .\You password= ***`.
- Demand-start on purpose: the service holds the single cable interface while
  running, so `stop` it to hand the cable back to EasyShell / Total Commander.
- Typical RDP-after-sign-out flow: `service install --allow 127.0.0.1:3389` →
  `service start` → sign out → from the workstation
  `EasyTun client --bind 127.0.0.2 -L 3389:127.0.0.1:3389` → `mstsc /v:127.0.0.2:3389`.

### Full tunnel (layer 3) — all traffic to an IP
The `-L` forwarder only carries the TCP ports you map. When you need *everything* for a destination — any port, any protocol (ICMP, UDP, …), no per-service `--allow` — use `l3` mode, a point-to-point layer-3 tunnel over the cable. Each end brings up a [Wintun](https://www.wintun.net/) adapter (WireGuard's signed userland TUN) and raw IP packets ride the same CRC-framed transport. A dropped/corrupt packet is simply discarded; TCP above it retransmits, so there is no stream corruption.

Requires `wintun.dll` next to `EasyTun.exe` (download the official signed build from wintun.net) and admin rights (creating the adapter installs its driver).

```
EasyTun l3 server                        # target system; tunnel IP 10.77.0.2
EasyTun l3 client --route 192.168.1.50/32  # workstation; tunnel IP 10.77.0.1
```

Default link: client `10.77.0.1` ↔ server `10.77.0.2` (a `/24`). Two ways to reach the target:
- **Directly at its tunnel IP.** The target's own services already listen on the adapter, so from the workstation just use `10.77.0.2` — e.g. `mstsc /v:10.77.0.2`. No route, no `--allow`, no port map.
- **At its real address(es)** via `--route <CIDR>` on the client. Every packet for that destination is pulled into the cable. When the destination is one of the target's own IPs this works out of the box (weak-host receive); routing it on to *other* LAN hosts needs IP-forwarding (and usually NAT) enabled on the target.

CLI:
```
EasyTun l3 client|server [--route CIDR]... [--tun-ip A] [--peer-ip B] [--prefix N] [--mtu M] [devopts]
```
- `--tun-ip`/`--peer-ip`/`--prefix` override the default addressing; `--mtu` defaults to 1400 (lower it if you forward onto a network with a smaller MTU).
- Run the l3 server in session 0 so it survives sign-out: `EasyTun service install --l3 [--route …]` then `service start`.

---

## Protocol
The PL27A1 is a pass-through FIFO, so both tools treat the link as a raw byte
stream and the receiver resynchronizes on magic + CRC32 (survives partial
transfers, stale buffers, reconnects).

- **EasyShell:** 20-byte header `{magic, type, flags, version, seq, len, crc}` +
  payload. Types: Hello, Data, Bye, Ping/Pong, Exit, Resize. The `Hello` payload
  carries a 4-byte `{abi, platform, role, flags}` so each end knows the peer's
  platform (Windows/Linux) and role; an empty Hello is treated as a legacy/unknown
  peer. `Resize` (client->server, `u16 cols + u16 rows`) is sent at startup and
  whenever the client window changes; the server applies it via
  `ResizePseudoConsole`, so full-screen apps reflow.
- **EasyTun:** 24-byte header adds a `stream` field. Types: Hello, Open(u16 port +
  host), OpenAck(status), Data, Close, Ping/Pong. Each accepted socket is one
  stream; the client allocates stream ids and waits for OpenAck before pumping, so
  the first client bytes (e.g. the RDP X.224 request) aren't dropped before the
  server has connected. `l3` mode adds one more type, `IpPacket`: each frame is a
  whole IP packet (stream unused) handed to/from the Wintun adapter.

## Limits / notes
- No auth or crypto — physical point-to-point debug links. If either box is
  untrusted, add a shared-secret check in the Hello exchange.
- EasyTun serializes writes onto the single OUT pipe; a stalled stream applies
  backpressure to all (one cable, ~20–30 MB/s real). Fine for RDP/SSH debugging.
  Per-stream cable->socket backlog capped at 4 MiB (end-to-end flow control).
