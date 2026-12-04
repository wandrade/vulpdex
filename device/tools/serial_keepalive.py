"""Hold /dev/ttyACM0 open, write a newline once a second, and drain output.

On this host the USB CDC interface is autosuspended during a long OTA and the
ESP32-C3 resets mid-transfer. Keeping the port open and active prevents that.
Opening the port may reset the C3, so callers wait for it to rejoin the LAN.

The device's USB CDC TX ring must also be drained. If a chatty firmware fills
the ring with no reader attached, the device can block inside Serial.write and
become unreachable for OTA and HTTP. Reading and discarding output keeps the
firmware's loop moving.
"""

import sys
import time

import serial

port = sys.argv[1]
seconds = float(sys.argv[2])

s = serial.Serial()
s.port = port
s.baudrate = 115200
s.timeout = 0
s.write_timeout = 1
s.dtr = False
s.rts = False
s.open()

deadline = time.time() + seconds
last_ping = 0.0
while time.time() < deadline:
    try:
        now = time.time()
        if now - last_ping >= 1.0:
            s.write(b"\n")
            last_ping = now
        while s.in_waiting:
            s.read(s.in_waiting)
    except Exception:
        pass
    time.sleep(0.05)

s.close()
