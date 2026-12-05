"""Hold /dev/ttyACM0 open, write a newline once a second, and drain output.

On this host the USB CDC interface is autosuspended during a long OTA and the
ESP32-C3 resets mid-transfer. Keeping the port open and active prevents that.
Opening the port may reset the C3, so callers wait for it to rejoin the LAN.

The device's USB CDC TX ring must also be drained. If a chatty firmware fills
the ring with no reader attached, the device can block inside Serial.write and
become unreachable for OTA and HTTP. Reading and discarding output keeps the
firmware's loop moving.
"""

# standard library and serial port modules
import sys
import time

import serial

# port name and run duration from the caller
port = sys.argv[1]
seconds = float(sys.argv[2])

# open the port without asserting the control lines
s = serial.Serial()
s.port = port
s.baudrate = 115200
s.timeout = 0
s.write_timeout = 1
s.dtr = False
s.rts = False
s.open()

# ping and drain until the deadline
deadline = time.time() + seconds
last_ping = 0.0
while time.time() < deadline:
    try:
        now = time.time()
        if now - last_ping >= 1.0:
            # send a newline about once a second
            s.write(b"\n")
            last_ping = now
        # discard any pending device output
        while s.in_waiting:
            s.read(s.in_waiting)
    except Exception:
        pass
    time.sleep(0.05)

# release the port
s.close()
