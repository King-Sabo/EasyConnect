![EasyConnect: remote shells and tunneling over USB, for Windows and Linux](EasyConnect_Wide.png)

# EasyConnect Suite

[![build](https://github.com/King-Sabo/EasyConnect/actions/workflows/build.yml/badge.svg)](https://github.com/King-Sabo/EasyConnect/actions/workflows/build.yml)

Two tools for talking to a machine over a StarTech USB3LINK (Prolific PL27A1) host-to-host USB3 cable — useful when the target system has no usable network address, e.g. a box whose always-on VPN captures all routing. Either end can be **Windows or Linux**, in any combination.

- **EasyShell** (`EasyServer` / `EasyClient`) — interactive console over the cable: `cmd`/`powershell` on Windows, your login shell on Linux.
- **EasyTun** — multi-stream TCP forwarder and layer-3 tunnel over the cable; run the real client (RDP/VNC/SSH) against `localhost`. Loopback isn't routed through the VPN, so it sidesteps the full-tunnel problem.

On Linux the programs are called `easyserver`, `easyclient` and `easytun`. The wire format is documented in [protocol.md](protocol.md).

## Build
### Windows
VS2022, open `EasyConnect.sln`, build `Debug` or `Release` for `x64`, `Win32` (32-bit) or `ARM64`. ARM64 needs the Visual Studio component "MSVC v143 - VS 2022 C++ ARM64/ARM64EC build tools". Toolset v143, static runtime (/MT, /MTd). Outputs land in `<platform>\<cfg>\` (e.g. `x64\Release\`, `ARM64\Release\`): `EasyServer.exe`, `EasyClient.exe`, `EasyTun.exe`.

Or build with CMake (same toolset and static runtime), outputs under `build\<arch>\<cfg>\`:
```
cmake --preset vs2022-x64          # or vs2022-x86, vs2022-arm64
cmake --build --preset x64-release # or x86-release, arm64-release; x64-debug, ...
```

### Linux
Needs CMake 3.21+, a C++17 compiler, pkg-config and libusb 1.0 (Debian/Ubuntu: `libusb-1.0-0-dev`, Gentoo: `dev-libs/libusb`). Outputs land in `build/linux-x64/`:
```
cmake --preset linux-x64
cmake --build --preset linux-x64 --parallel
ctest --preset linux-x64           # needs Python 3, no cable; as root it also tests l3
sudo cmake --install build/linux-x64
```
On a 64-bit ARM machine such as a Raspberry Pi 4 or 5 with 64-bit Raspberry Pi OS, use the preset `linux-arm64` instead. For a 32-bit x86 build use the preset `linux-x86`. It needs a multilib compiler and 32-bit libusb; `cmake/linux-x86.cmake` lists the packages. At run time the programs need only glibc and libusb, since libstdc++ is linked statically (`-DEASYCONNECT_STATIC_RUNTIME=OFF` turns that off).

### CI
`.github/workflows/build.yml` runs on each push / PR: the solution for every platform × configuration, CMake for Windows x64/x86/ARM64, and CMake plus tests for Linux x64/x86/ARM64. GitHub gives every job its own machine, so Windows and Linux builds run side by side in one workflow.

To publish a release, set the version in `common/version.h`, commit, and push a matching tag. CI then builds everything and attaches the binaries to a GitHub release:
```
git tag v1.0.0
git push origin v1.0.0
```

The version is defined once in `common/version.h` and stamped into each exe's `VERSIONINFO` resource (via `common/versioninfo.rc.inc`), so Explorer's Properties → Details shows a consistent version across all three binaries.

## Linux
### Setup
There is no driver to install; the tools talk to the cable through libusb. The kernel's own `plusb` driver normally claims the cable as a network interface. The tools detach it while they run and give it back on exit.

**Permissions.** Opening the cable needs root or the udev rule `linux/70-easyconnect.rules`, which `cmake --install` puts in place. It gives access to the user logged in at the machine; for headless use add a `GROUP`/`MODE` as described in the file. Then run `sudo udevadm control --reload` and replug the cable.

**Choosing a cable.** `easytun list` shows the cables with their bus position, e.g. `3-1.2`. Pass that as `--path` if there is more than one.

### Shell server
`easyserver` gives each client your login shell (`$SHELL`, otherwise the one from `/etc/passwd`); `--shell <command>` runs something else. The shell has the rights of whoever started `easyserver`, and the cable asks for no password: if you start it as root, whoever sits at the other end is root. Use `sudo easyserver --shell /bin/login` to require a login.

### Layer-3 tunnel
`l3` mode (see [Full tunnel](#full-tunnel-layer-3--all-traffic-to-an-ip)) needs no extra software on Linux. It uses the kernel's own `/dev/net/tun`; Wintun is only needed on a Windows end. Requirements are root (or `CAP_NET_ADMIN` plus access to the cable) and the `tun` driver (`CONFIG_TUN`). If `/dev/net/tun` is missing, try `sudo modprobe tun`.

```
sudo easytun l3 server      # target, gets 10.77.0.2
sudo easytun l3 client      # workstation, gets 10.77.0.1
```

`easytun` creates the interface (`easytun0`) and sets its address, MTU and routes. All of that disappears when it exits. The target is then reachable at `10.77.0.2`, e.g. `ssh user@10.77.0.2`. You do not need `--route` for that; see [When to use `--route`](#when-to-use---route).

**Reaching other machines behind a Linux target.** Turn on forwarding and NAT on the target, and route the network into the tunnel on the workstation:
```
# target
sudo sysctl -w net.ipv4.ip_forward=1
sudo iptables -t nat -A POSTROUTING -s 10.77.0.0/24 ! -o easytun0 -j MASQUERADE
# workstation
sudo easytun l3 client --route 192.168.1.0/24
```
Both target settings are lost on reboot unless you make them permanent.

**Firewall.** The target must accept traffic arriving on `easytun0`; a strict ruleset or a VPN kill switch may drop it. `l3` has no allow list like `easytun server --allow`: the other end can reach every service that listens on `10.77.0.2` or on all interfaces. Use the firewall to limit that.

### Running the tunnel permanently
`cmake --install` also installs a systemd unit that runs `easytun server --allow 127.0.0.1:22`. Adjust it with `sudo systemctl edit --full easytun`, e.g. to `easytun l3 server`, then run `sudo systemctl enable --now easytun`.

## Windows driver
On Windows, the cable's **data interface** must be bound to **WinUSB**. These cables are **composite**: the StarTech/Prolific PL27A1 exposes `MI_00` ("USB-To-USB Cable Bridge", the data link) plus `MI_01` ("USB Mass Storage Device", a virtual CD for drivers). WinUSB must go on `MI_00` — not the CD and not the composite parent. Binding the parent is what yields `WinUsb_Initialize … ERROR_NOT_ENOUGH_MEMORY (0x8)`.

The tools discover the WinUSB interface by walking the device tree and reading its `DeviceInterfaceGUIDs` from the **hardware key** (Device Parameters), so they open **whatever** driver is bound to `MI_00` — Microsoft's `transfercable.inf` (what Total Commander uses; supplied inbox on recent Windows 11 or via Windows Update) just as happily as EasyConnect's own.

So in most cases you do **not** need to install anything: if `MI_00` is already WinUSB-bound, `EasyServer --list` / `EasyTun list` will show the interface and the tools just work. Use the **Self-install** below only when `MI_00` has no WinUSB driver at all (see *Total Commander coexistence* for why that's the normal, TC-friendly choice).

Common device options (all exes): `--vid HHHH --pid HHHH --path <devicepath>`. Default match: VID 067B, PID 27A7 then 27A1.

> Only one process may hold the interface at a time. A file manager or transfer app with an open data connection to the cable (e.g. Total Commander's USB link, PCLinq/WET) will cause `CreateFile: Access is denied (0x5)` — close it first.

### Total Commander coexistence (the recommended setup)
EasyConnect and Total Commander drive the **same** `MI_00` WinUSB interface — not simultaneously (close the other first, per the note above), but they share it with no conflict and no special configuration. Whether they coexist depends only on which driver is bound to `MI_00`, never on the order you install the two apps.

**Recommended — and the path that needs no driver install at all:**
1. Install Total Commander and open its USB-cable connection once. Windows binds Microsoft's `transfercable.inf` (WinUSB) to `MI_00` for it.
2. That's it. EasyConnect now rides on that same interface — `EasyTun list` / `EasyServer --list` shows the cable and every tool just works. **Do not run `install`.**

Order is not actually load-bearing (installing the EasyConnect exes binds no driver of its own), but doing Total Commander first guarantees `transfercable.inf` is already in place, so you never have a reason to install anything.

**If Total Commander's USB connection stops working** after you have used EasyConnect, the likely cause is that `install` was run at some point and pinned EasyConnect's own driver — a *different* interface GUID — onto `MI_00`, where it sticks. Undo it and replug:
```
EasyTun uninstall          (or:  EasyServer --uninstall)
```
That removes the EasyConnect driver package and its self-signed cert; after a replug Windows restores `transfercable.inf`, which Total Commander needs.

**When would you ever run `install`?** Only on a machine where `transfercable.inf` is genuinely unavailable — an offline box with no inbox transfer-cable driver and no Windows Update — so `MI_00` has no WinUSB driver at all and `list` shows nothing. That single case is what the Self-install below exists for.

Check what is bound (either end); `Service = WINUSB` with an `oemNN.inf` resolving to `transfercable.inf` is the ready-to-go state:
```powershell
Get-PnpDevice -PresentOnly | ? InstanceId -match 'VID_067B&PID_27A1&MI_00' |
  Get-PnpDeviceProperty DEVPKEY_Device_Service, DEVPKEY_Device_DriverInfPath | ft -Auto
```

### Self-install (fallback — rarely needed)
Needed only in the offline-machine case above, where `MI_00` has no WinUSB driver; if Total Commander or Windows Update has supplied `transfercable.inf`, skip this entirely (see the recommended setup above). Any exe accepts `install` / `uninstall` (EasyTun as a sub-command; EasyServer and EasyClient as `--install` / `--uninstall`), with optional `--mi N` to force a composite interface:
```
EasyTun install              # auto-pick (skips the mass-storage interface)
EasyTun install --mi 0       # force MI_00 explicitly
EasyTun uninstall
```
Run it on every Windows end that needs it. It self-elevates (UAC), then, with no external deps:
1. finds the cable's data interface and its hardware ID (prefers vendor-class, then any non-storage interface; mass-storage only as a last resort),
2. writes a WinUSB INF for that hardware ID with a fresh `DeviceInterfaceGUID` and a permissive device security descriptor (see Security),
3. builds a SHA-256 catalog over the INF with the in-box `New-FileCatalog` cmdlet,
4. generates a self-signed code-signing cert, trusts it machine-wide (LocalMachine `Root` + `TrustedPublisher`) and places it in `LocalMachine\My` to sign with,
5. signs the catalog with `Set-AuthenticodeSignature` (SHA-256),
6. binds the package with `pnputil /add-driver … /install`.

pnputil may report a reboot is recommended (`3010`) because it replaces the driver on a live device — **replug the cable** (or reboot) so the new `DeviceInterfaceGUID` and security descriptor take effect, then `--list` will show the interface.

`uninstall` removes the driver package (matches `oemN.inf` by our INF name, locale-proof) **and** deletes the self-signed cert from the three stores and its key container. Needs Windows 10 1809+. Implementation: `common/driver.cpp`.

### Security considerations
This is a personal-lab mechanism; the trade-offs are deliberate but worth knowing, especially on a managed/hardened machine:

- **A self-signed cert is added to LocalMachine `Root` and `TrustedPublisher`.** While present, anything signed by it is trusted machine-wide (code and drivers), so it widens the machine's trust surface. The signing key is created **2048-bit, non-exportable** in a machine key container, which limits key theft, but the trust anchor itself is the risk. `uninstall` removes both the cert and the key container — run it when you're done, or manage the cert via `certlm.msc`.
- **The device gets a permissive security descriptor** (`D:P(A;;GA;;;SY)(A;;GA;;;BA) (A;;GA;;;WD)`) so any user — not just admins — can open the cable without elevation. That means any local user can use the link; tighten the DACL in the INF (drop `WD`, keep `BA`/`SY`, or use `IU` for interactive users) if that matters.
- **The link itself has no authentication or encryption** (shell and tunnel alike). It's a physical point-to-point cable; treat anything on it as plaintext, and add a shared-secret check in the `Hello` exchange if either endpoint isn't trusted.
- **`install` requires admin**; it modifies the driver store and machine cert stores. On a box with WDAC / Smart App Control / an enterprise driver-signing policy, a self-signed package may be refused outright — there you'd need a properly issued code-signing cert instead.

---

## EasyShell — remote console
Target machine (runs the shell):
```
EasyServer --shell powershell        # Windows; or: --shell cmd   [--cols N --rows N]
easyserver                           # Linux: your login shell; or: --shell <command>
```
Terminal machine:
```
EasyClient                           # Ctrl-] or Ctrl+F12 to quit
```
On Windows the server runs the shell under a **pseudoconsole (ConPTY)**, so cmd/PowerShell emit full VT — colours, cursor control and the OSC window-title ("caption"). The client switches its console into a VT terminal (`ENABLE_VIRTUAL_TERMINAL_PROCESSING` for output, `ENABLE_VIRTUAL_TERMINAL_INPUT` + raw input) and renders them; arrow/ function keys and Ctrl-C pass through to the remote shell, so **Ctrl-]** and **Ctrl+F12** are the local quit keys. Use Ctrl+F12 where Ctrl-] cannot be typed, such as on a German keyboard. ConPTY requires **Windows 10 1809+**. Server extra flags: `--shell cmd|powershell|<exe>`, `--cols`, `--rows`.

On Linux the server uses a pseudo terminal with `TERM=xterm-256color`, and the client puts the local terminal into raw mode. See [Shell server](#shell-server) for which shell runs and with whose rights.

The server runs until you stop it with Ctrl-C. Each client gets a fresh shell, which ends when the client disconnects; then the server waits for the next one. It handles one client at a time: if a client vanished without saying goodbye (killed, machine rebooted), the next one simply takes over. If the cable is unplugged, the server waits until it is back.

The start order does not matter: the client keeps announcing itself until a server answers.

### No connection?
- **Use the same release on both machines** (`--version` shows it). A tool that hears another protocol version says so.
- **Add `--verbose` on both sides** (also works with EasyTun). It logs every USB transfer to stderr, without its content: `EasyClient --verbose 2>client.txt`. If one side logs `out` and the other never logs `in`, the data gets lost in the cable or in a driver.
- **On Linux, keep the kernel's network driver away from the cable**, then unplug it at both ends and plug it in again:
```
echo 'blacklist plusb' | sudo tee /etc/modprobe.d/easyconnect.conf
sudo modprobe -r plusb
```

## EasyTun — TCP forwarder
One binary, two roles. For RDP, the cable's data interface must reach the target system directly (if the target is itself behind a passthrough, expose the cable to it there), so both ends are Windows in this example:

```
workstation (Windows)  ──USB3 cable──  target system (Windows)
  EasyTun client                         EasyTun server
  mstsc -> 127.0.0.2:3389                 -> 127.0.0.1:3389 (target's own RDP)
```

Target system:
```
EasyTun server --allow 127.0.0.1:3389
```
Workstation:
```
EasyTun client --bind 127.0.0.2 -L 3389:127.0.0.1:3389
mstsc /v:127.0.0.2:3389
```
SSH into a Linux target, from Windows or Linux:
```
easytun server --allow 127.0.0.1:22      # target
easytun client -L 2222:127.0.0.1:22      # workstation, then: ssh -p 2222 user@127.0.0.1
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
- Client listeners bind to `127.0.0.1` by default; use `--bind 127.0.0.2` for RDP, since `mstsc /v:127.0.0.1` refuses to connect to the local machine ("you already have a console session", `0x708`).
- The server runs until you stop it. When a client goes away its connections are closed, and the next client can connect. If the cable is unplugged, the server waits until it is back.
- Server is default-deny: without `--allow`/`--allow-any` it permits only `127.0.0.1:3389` (on Linux `127.0.0.1:22`). `rhost` resolves on the server side, so it can also reach anything the server box can (`-L 8080:10.0.0.5:80` with `--allow 10.0.0.5:80`).

### Server as a Windows service (survive sign-out)
A normal `EasyTun server` runs in your interactive session and dies when you sign out — a problem for RDP into a single-session client Windows, where you must sign the console user out first to avoid `0x708`. Run the server as a **LocalSystem service** instead: it lives in session 0 and keeps bridging across sign-out.
```
EasyTun service install [--allow host:port]... [devopts]   # creates EasyTunServer (demand-start)
EasyTun service start                                       # then sign out
EasyTun service stop
EasyTun service uninstall
```
Notes:
- `install`/`start`/`stop`/`uninstall` need admin; EasyTun self-elevates (UAC).
- Runs as LocalSystem, which the self-install's WinUSB security descriptor grants access (`…;;;SY`). If `MI_00` is on `transfercable.inf` and LocalSystem is denied, reconfigure the account: `sc config EasyTunServer obj= .\You password= ***`.
- Demand-start on purpose: the service holds the single cable interface while running, so `stop` it to hand the cable back to EasyShell / Total Commander.
- Typical RDP-after-sign-out flow: `service install --allow 127.0.0.1:3389` → `service start` → sign out → from the workstation `EasyTun client --bind 127.0.0.2 -L 3389:127.0.0.1:3389` → `mstsc /v:127.0.0.2:3389`.

### Full tunnel (layer 3) — all traffic to an IP
The `-L` forwarder only carries the TCP ports you map. When you need *everything* for a destination — any port, any protocol (ICMP, UDP, …), no per-service `--allow` — use `l3` mode, a point-to-point layer-3 tunnel over the cable. Each end brings up a virtual adapter ([Wintun](https://www.wintun.net/), WireGuard's signed userland TUN, on Windows; `/dev/net/tun` on Linux) and raw IP packets ride the same CRC-framed transport. A dropped/corrupt packet is simply discarded; TCP above it retransmits, so there is no stream corruption.

For Linux see [Layer-3 tunnel](#layer-3-tunnel). On Windows it requires `wintun.dll` next to `EasyTun.exe` (download the official signed build from wintun.net; use the DLL matching the build — `bin\amd64` for x64, `bin\x86` for the 32-bit build, `bin\arm64` for ARM64) and admin rights (creating the adapter installs its driver).

```
EasyTun l3 server        # target system, gets 10.77.0.2
EasyTun l3 client        # workstation,   gets 10.77.0.1
```

That is all you need. From the workstation, use **`10.77.0.2`** as the target's address, for any port and protocol:
```
ping 10.77.0.2
mstsc /v:10.77.0.2       # or: ssh user@10.77.0.2
```
These addresses exist only inside the tunnel, so this traffic always uses the cable. Everything else stays on your normal network. If only `ping` gets no answer from a Windows target, its firewall is probably blocking ping.

#### When to use `--route`
`--route <CIDR>` on the client sends additional destinations through the cable. The address is always one on the **target's** side, never the workstation's own. There are two uses:
- **The target's normal LAN address.** If the target is `192.168.1.50` in your network, `EasyTun l3 client --route 192.168.1.50/32` makes that address go over the cable, too (`/32` means this one address). Without it, `192.168.1.50` still goes over the LAN.
- **Other machines behind the target**, e.g. `--route 192.168.1.0/24`. The target then has to forward packets, which needs IP forwarding and usually NAT; the commands for a Linux target are under [Layer-3 tunnel](#layer-3-tunnel). Do not route a network that the workstation itself is in.

CLI:
```
EasyTun l3 client|server [--route CIDR]... [--tun-ip A] [--peer-ip B] [--prefix N] [--mtu M] [devopts]
```
- `--tun-ip`/`--peer-ip`/`--prefix` override the default addressing; `--mtu` defaults to 1400 (lower it if you forward onto a network with a smaller MTU).
- On Windows, run the l3 server in session 0 so it survives sign-out: `EasyTun service install --l3 [--route …]` then `service start`.

---

## Protocol
The PL27A1 is a pass-through FIFO, so both tools treat the link as a raw byte stream of framed messages, and the receiver resynchronizes on magic + CRC (survives partial transfers, stale buffers, reconnects). The format is the same on Windows and Linux. See [protocol.md](protocol.md) for headers, frame types, session flow and known limitations.

## Limits / notes
- No auth or crypto — physical point-to-point debug links. If either box is untrusted, add a shared-secret check in the Hello exchange.
- EasyTun serializes writes onto the single OUT pipe; a stalled stream applies backpressure to all (one cable, ~20–30 MB/s real). Fine for RDP/SSH debugging. Per-stream cable->socket backlog capped at 4 MiB (end-to-end flow control).

---

## License
EasyConnect is released under the [MIT License](LICENSE).

It uses two separate components, which are not part of this repository and keep their own licenses: libusb (LGPL-2.1 or later, from your distribution, on Linux) and `wintun.dll` (from wintun.net, only for `l3` on Windows).

## Trademarks
EasyConnect is an independent, unofficial project. It is not affiliated with, endorsed by, or sponsored by any of the parties named below. Their product and company names appear only to identify the hardware and software EasyConnect interoperates with (nominative use).

- **Total Commander** is a trademark of Christian Ghisler (C. Ghisler & Co.).
- **StarTech.com** and **USB3LINK** are trademarks of StarTech.com Ltd.
- **Prolific** and **PL27A1** are trademarks of Prolific Technology Inc.
- **Microsoft**, **Windows** and **WinUSB** are trademarks of Microsoft Corporation.
- **Linux** is the registered trademark of Linus Torvalds.
- **WireGuard** and **Wintun** are trademarks of Jason A. Donenfeld.

All other trademarks are the property of their respective owners.
