# Wiring

Pinouts, schematics, and wiring photos live here.

The current pin map and pin budget are in the top-level `README_.md` and in section 12 of `docs/guide_.md`. Add per-board diagrams and photos here as the build is assembled. Keep a photo of each finished harness so the wiring can be reproduced.

## Status strip

The status light is a 5 V WS2812B RGB 5050 strip cut to fifteen individually addressable pixels. Every LED has its own controller IC.

The data line is GPIO21. The pixel count is the `led_count` substitution in `firmware/jukeslot.yaml`, set to 15. A shorter strip needs only that number changed. The extra pixel bytes are simply not consumed by a shorter strip. A longer strip leaves pixels beyond `led_count` dark.

A 3.3 V data signal into a 5 V WS2812B strip is marginal, so use a 74AHCT125 or equivalent level shifter powered from the same 5 V supply as the strip.

| Strip or part | Connects to | Notes |
|---|---|---|
| Strip `5V` | Dedicated 5 V supply positive | Do not power the strip from the ESP or its 5 V pin. |
| Strip `GND` | Supply ground and board `GND` | The grounds must be common, including the level shifter ground. |
| Strip `DIN` | 74AHCT125 output through a 330 Ω series resistor | The resistor sits close to the first pixel and damps ringing on the data line. |
| 74AHCT125 VCC | 5 V supply | Same rail as the strip. |
| 74AHCT125 GND | Common ground | Tie the unused inputs to a defined level and leave the matching outputs unconnected. |
| Capacitor | Across strip `5V` and `GND` | Fit it close to the first pixel. Use a 10 V or higher rating. |
| 100 nF capacitor | Across the 74AHCT125 supply pins | Close to the shifter. |

### Level-shifted connection

```
ESP32-C3 GPIO21 ── 74AHCT125 input (3.3 V logic)
5 V supply + ───── 74AHCT125 VCC, 100 nF to GND
74AHCT125 output ── 330 Ω ── strip DIN
5 V supply + ────────────── strip 5V
5 V supply - ────────────── strip GND
ESP32-C3 GND ────────────── strip GND
Capacitor across strip 5V and GND, close to the first pixel
```

### Direct connection

A direct connection is not recommended. It only works when the strip tolerates a 3.3 V data signal, and failures show up as wrong colours and flicker, especially on a longer harness.

```
ESP32-C3 GPIO21 ── 330 Ω ── strip DIN
ESP32-C3 GND ───────────── strip GND
5 V supply + ───────────── strip 5V
5 V supply - ───────────── strip GND
```

### Power budget

Fifteen WS2812B pixels at full white draw about 900 mA worst case. Size the 5 V supply at 1 A or more. The strip is not powered from the ESP32-C3 regulator.

### Colour order

The firmware currently uses `rgb_order: GRB`. If white still reads wrong after the level shifter is fitted, the strip's order is not GRB. Do not try orders at random. Report the current order and the colour that appears for pure red, green, and blue, and the correct order will be chosen once.

### Free pins

GPIO0 and GPIO1 are not used by the status light. Both are ADC1 channels and 32 kHz crystal pins, so they are kept free for analog use. GPIO21 is safe for the strip because it is not a strapping pin, not a USB pin, and not an ADC channel. It is the C3 default U0TXD, but the logger runs on USB Serial/JTAG and UART0 is already unusable because GPIO20 is SPI MISO.
