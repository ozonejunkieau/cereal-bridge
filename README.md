# cereal-bridge

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.4-blue)](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32/)
[![Platform](https://img.shields.io/badge/platform-ESP32-red)](https://www.espressif.com/en/products/socs/esp32)

A PoE-powered serial-to-network bridge using RFC2217.

## Overview

cereal-bridge is ESP-IDF firmware that bridges a hardware UART serial port to a TCP server
implementing the [RFC2217](https://datatracker.ietf.org/doc/html/rfc2217) (Telnet Com Port
Control) protocol, built on top of [RFC854 Telnet](https://datatracker.ietf.org/doc/html/rfc854).

Designed for PoE-powered ESP32 boards: plug in an Ethernet cable and it just works. The device
obtains an IP address via DHCP, advertises itself over mDNS, and starts accepting RFC2217
connections on port 2217. Any RFC2217-capable client (pyserial, gpsd, etc.) can connect and
interact with the serial port as if it were local, including negotiating baud rate changes
on the fly.

Only one client may be connected at a time. Idle connections are automatically closed after
a configurable inactivity timeout.

## Supported Hardware

| Board | `just` target | PHY | UART Pins | Notes |
|-------|--------------|-----|-----------|-------|
| [M5Stack PoESP32](https://docs.m5stack.com/en/unit/poesp32) | `m5stack` | IP101G | TX=GPIO17, RX=GPIO16 | Up to 2 streams |
| [Olimex ESP32-PoE](https://www.olimex.com/Products/IoT/ESP32/ESP32-POE/) | `olimex` | LAN8710A | TX=GPIO4, RX=GPIO36 | Up to 2 streams |
| ESP32-P4 | `esp32p4` | GMAC | configurable | Up to 4 streams; GMAC eth_init pending hardware bring-up |

Adding other ESP32 boards with Ethernet is straightforward -- the PHY type, pin assignments,
and UART mapping are all configurable via Kconfig.

## Features

- UART-to-TCP bridge using the RFC2217 protocol (single client)
- Baud rate negotiation with validation (300--921600 baud)
- Ethernet with DHCP
- mDNS service discovery (`_rfc2217._tcp`) with firmware version TXT records
- Inactivity timeout with automatic UART reset between sessions
- Ethernet link-loss handling (server stop/restart)
- HTTP status endpoint (`GET /status`) with uptime, baud rate, client state, and UART error counters
- OTA firmware updates via HTTP POST with automatic rollback
- Optional signed OTA images
- Custom dual-OTA partition table (ota_0 + ota_1, 1.92 MB each)
- NVS initialised for OTA and future persistent configuration
- Task watchdog (30 s, panic-reboot)
- Stack canaries and heap poisoning enabled
- UART error tracking (frame errors, parity errors, buffer overflows)

## Requirements

- [eim](https://github.com/espressif/idf-im-cli) (`brew install eim`) or ESP-IDF v5.4+
- [just](https://github.com/casey/just) (`brew install just`) -- optional, for convenience recipes
- USB-serial adapter connected to the board's programming header for initial flash

## Quick Start

```bash
just build m5stack      # or: just build olimex | just build esp32p4
just flash m5stack      # uses $SERIAL_PORT or /dev/tty.usbserial-0001
just monitor            # serial monitor (Ctrl+] to exit)
just run m5stack        # build + flash + monitor in one step
```

### Without just

```bash
source ~/.espressif/tools/activate_idf_v5.4.sh
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack" build
idf.py -p /dev/ttyUSB0 flash monitor
```

Set the `SERIAL_PORT` environment variable to match your USB-serial adapter
(default: `/dev/tty.usbserial-0001`).

> Flash via the programming header on the PCB. Requires an ESP32 Downloader or USB-serial
> adapter with DTR/RTS for auto-reset.

## Connecting

The device registers via DHCP and mDNS with a unique hostname derived from the last two
bytes of its MAC address: `cereal-bridge-XXYY` (e.g. `cereal-bridge-a3f2`). Check your
DHCP server or run `dns-sd -B _rfc2217._tcp` to discover it.

### pyserial miniterm (recommended)

```bash
python -m serial.tools.miniterm rfc2217://cereal-bridge-XXYY.local:2217 9600
```

This gives you full RFC2217 support including runtime baud rate negotiation.

### gpsd

```bash
gpsd rfc2217://cereal-bridge-XXYY.local:2217
```

### Raw TCP (no RFC2217 negotiation)

```bash
socat - TCP:cereal-bridge-XXYY.local:2217
```

Note: raw TCP clients cannot negotiate baud rate changes and will occupy the single
connection slot. See Known Limitations for details on non-RFC2217 client behavior.

## Monitoring

The device runs an HTTP server on port 80 with a status endpoint:

```bash
curl http://cereal-bridge-XXYY.local/status
```

Example response:

```json
{
  "project": "cereal-bridge",
  "version": "1",
  "idf": "v5.4",
  "uptime_s": 3600,
  "baud": 9600,
  "client_connected": false,
  "uart_frame_errors": 0,
  "uart_parity_errors": 0,
  "uart_overflows": 0,
  "ota_state": "valid"
}
```

## OTA Updates

Push a new firmware binary via HTTP POST:

```bash
curl -X POST --data-binary @build/cereal-bridge.bin http://cereal-bridge-XXYY.local/ota
```

The device validates the image, writes it to the standby OTA partition, and reboots. If the
new firmware fails to start successfully, the bootloader automatically rolls back to the
previous version.

### Signed OTA Images

For production deployments, enable image signing so the device rejects unauthorized firmware:

1. Generate a signing key:
   ```bash
   espsecure.py generate_signing_key --version 2 secure_boot_signing_key.pem
   ```

2. Uncomment the following two lines in `sdkconfig.defaults`:
   ```
   CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y
   CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=y
   ```

3. Rebuild the firmware. The build system will sign the binary automatically.

4. Once enabled, the device will reject any unsigned OTA image.

5. **Important:** The initial flash must also use a signed image once signing is enabled.
   Flash the signed binary the first time, and all subsequent OTA updates must be signed
   with the same key.

## Network Security

The RFC2217 server accepts TCP connections without any authentication. Anyone who can reach
port 2217 has full read/write access to the attached serial port.

**Deploy this device on a dedicated VLAN** with firewall rules restricting access to
authorized hosts only.

Exposed ports:

| Port | Protocol | Purpose |
|------|----------|---------|
| 2217 | TCP | RFC2217 serial bridge |
| 80 | TCP | HTTP status endpoint and OTA updates |

## Configuration

Key constants in `main/main.c`:

| Constant | Default | Description |
|----------|---------|-------------|
| `RFC2217_PORT` | 2217 | TCP listen port |
| `UART_DEFAULT_BAUD` | 9600 | Initial baud rate (client can negotiate) |
| `INACTIVITY_TIMEOUT_SEC` | 60 | Seconds before idle client is disconnected |
| `BAUD_MIN` | 300 | Minimum negotiable baud rate |
| `BAUD_MAX` | 921600 | Maximum negotiable baud rate |
| `IP_WAIT_TIMEOUT_SEC` | 30 | Seconds to wait for DHCP before retrying |

Logging is disabled by default (`CONFIG_LOG_DEFAULT_LEVEL_NONE`). For development, override
in `sdkconfig.defaults.debug` or run `idf.py menuconfig`.

## Known Limitations

- **No hardware flow control.** RTS/CTS are not wired on supported boards. DTR, RTS, and
  BREAK signals are acknowledged in the RFC2217 protocol but have no physical effect. Baud
  rate negotiation works fully.

- **Single client only.** A second client can TCP-connect but will hang without receiving
  RFC2217 negotiation until the first client disconnects. This is a limitation of the
  [`igrr/rfc2217-server`](https://github.com/igrr/rfc2217-server) component.

- **No TLS or authentication.** TCP connections are unauthenticated and unencrypted. Deploy
  on an isolated network segment.

- **Plain telnet clients block the port.** Non-RFC2217 clients (e.g., `nc`, `telnet`) occupy
  the connection slot without completing option negotiation. The slot remains blocked until
  the client disconnects. This cannot be fixed without modifying the upstream component to
  add a negotiation timeout.

- **`rfc2217_server_stop()` may block.** If a TCP peer does not close the connection cleanly,
  the server stop call can block indefinitely until the task watchdog reboots the device
  (~30 s). The upstream component does not set `SO_RCVTIMEO` on the client socket.
  See [upstream component issues](https://github.com/igrr/rfc2217-server/issues).

## Roadmap

- Wireless (WiFi) support for non-PoE deployments
- TLS encryption for RFC2217 connections
- IP allow-listing
- Static IP / NVS-configurable network settings
- Remote syslog
- Plain telnet client timeout handling (requires upstream component changes)

## License

See [LICENSE](LICENSE).

## Credits

- Built with [ESP-IDF](https://github.com/espressif/esp-idf) v5.4
- Uses [`igrr/rfc2217-server`](https://github.com/igrr/rfc2217-server) component
- Uses [`espressif/mdns`](https://github.com/espressif/esp-protocols/tree/master/components/mdns) component
