# Wi-Fi CSI Monitor (ESP32-S3)

This project connects an ESP32-S3 to a Wi-Fi access point, sends periodic ICMP echo requests to the AP, captures incoming Channel State Information (CSI) frames, and streams CSI metadata to a host machine. Two transports are supported:

- **UART** (default): CSI frames are serialized as CSV records with Base64 payloads on the console UART.
- **UDP**: legacy mode kept in `main/app_main.c` history for reference (branch `master`).

Companion Python tools decode the data into human-readable summaries, and one script provides a real-time magnitude/phase plot.

## Prerequisites

- ESP-IDF 5.x (or newer) with the ESP32-S3 toolchain and `idf.py` installed.
- An ESP32-S3 development kit with USB connectivity.
- Wi-Fi AP credentials for the network that the ESP32-S3 will join.
- Python 3.10+ on the host machine with [`uv`](https://github.com/astral-sh/uv) installed for dependency and execution management.

## Configuration

1. Open the project in this directory:

   ```bash
   cd wifi_csi_monitor
   idf.py set-target esp32s3
   ```

2. Configure Wi-Fi credentials, CSI sampling, and ping cadence:

   ```bash
   idf.py menuconfig
   ```

   Under **Wi-Fi CSI Monitor Configuration**:
   - Set `Wi-Fi SSID` and `Wi-Fi Password`.
   - Adjust `CSI sample divider` (default `4`) to reduce UART bandwidth by sending every Nth frame.
   - Set `CSI UART baud rate` if you want a different streaming speed (default `921600`).
   - Adjust the ping interval if desired.

3. Optional defaults are pre-populated in `sdkconfig.defaults`, including enabling CSI capture (`CONFIG_ESP_WIFI_CSI_ENABLED=y`).

## Build, Flash, and Monitor

```bash
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

Replace `/dev/ttyUSB0` with the serial port assigned to your board. The firmware logs CSI metadata (truncated preview) and continuous ping results.

## CSI Receiver over UART (Python via uv)

1. In a separate terminal on the host machine:

   ```bash
   cd wifi_csi_monitor
   uv run -- python -m tools.csi_serial_receiver --port /dev/ttyUSB0 --baud 921600 --preview-count 16 --iq-stats
   ```

   - `--port` points to the ESP32-S3 serial device.
   - `--baud` must match the menuconfig UART rate.
   - `--iq-stats` adds per-sample magnitude statistics.

2. The tool prints summaries such as:

   ```
   t=12.345678s | src=aa:bb:cc:dd:ee:ff | dst=ff:ee:dd:cc:bb:aa | rssi=-48dBm | noise=-95dBm | len=384 | ch=6 | sec=0 | invalid_first=False | data[0:16]=-72, -34, ...
   ```

3. Stop the receiver with `Ctrl+C`.

## Real-Time Plot (UDP legacy)

The `tools/csi_plot.py` script still expects UDP frames (the behavior of branch `master`). If you need plotting from UART, adapt `csi_plot.py` to consume serial data or port the UDP framing back in.

## Notes

- If CSI callback throughput is high, ensure the serial monitor baud rate is sufficient to avoid backpressure.
- The firmware drops packets when the CSI queue fills; a warning appears every 100 drops.
- When the ESP32-S3 disconnects from Wi-Fi, the firmware stops the ping session and closes the UDP socket. Both are re-established after reconnection.

## Next Steps

- Persist CSI to disk and post-process in Python (FFT, phase unwrapping, etc.).
- Extend the JSON payload with calibrated timestamps, antenna selection, or user annotations.
- Integrate TLS or custom framing if you route CSI over routed networks.
