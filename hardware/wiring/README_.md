# Wiring

Pinouts, schematics, and wiring photos live here.

The current pin map is in the top-level `README_.md`, in `firmware/README_.md` and in section 1.5 of `docs/device-plan_.md`. Add per-board diagrams and photos here as the build is assembled. Keep a photo of each finished harness so the wiring can be reproduced.

## PN532 reader

The reader is a PN532 NFC RFID V3 module on SPI. It returns up to two tags at rest. The OLED alone stays on I2C GPIO4 and GPIO5, so the reader can no longer affect the display.

| PN532 pin | Connects to | Notes |
|---|---|---|
| SCK | GPIO6 | SPI clock. |
| MOSI | GPIO7 | SPI data to the reader. |
| MISO | GPIO20 | SPI data from the reader. |
| SS/CS | GPIO10 | Chip select. |
| VCC | ESP32-C3 5 V | |
| GND | ESP32-C3 GND | Common with the OLED and the strip supply ground. |

Switch 1 and switch 2 are DIP positions on the module, not header pins.

### Diagram

```
ESP32-C3 5V ────── PN532 VCC
ESP32-C3 GND ───── PN532 GND ──── SSD1306 GND
ESP32-C3 GPIO6 ─── PN532 SCK
ESP32-C3 GPIO7 ─── PN532 MOSI
ESP32-C3 GPIO20 ── PN532 MISO
ESP32-C3 GPIO10 ── PN532 SS/CS
PN532 switch 1 = off, switch 2 = on (SPI)
SSD1306: SDA GPIO4, SCL GPIO5, address 0x3C
```

### DIP switch

| Switch 1 | Switch 2 | Interface |
|---|---|---|
| Off (0) | On (1) | SPI. Used. |
| Any other position | Any other position | Not used by this build. |

Set both switches before power-up. This build uses SPI only.

### Assembly order

1. Mount the PN532 and the OLED.
2. Wire SCK to GPIO6, MOSI to GPIO7, MISO to GPIO20, SS/CS to GPIO10, VCC to 5 V, and GND to common ground.
3. Set the DIP switch to SPI: switch 1 off, switch 2 on. If the silkscreen numbering differs, check the module's printed table.
4. Power the board.

The module reads the selector only at power-up, so a DIP change needs a power cycle.

### SPI and OLED I2C

The PN532 uses SPI on GPIO6, GPIO7, GPIO20, and GPIO10. The OLED alone uses I2C on GPIO4 and GPIO5 at address 0x3C, so the reader can no longer affect the display. The OLED bus runs at 400 kHz. Keep the SPI leads short.

### Used and unused pins

GPIO9 is the BOOT pin and is unused by this build. GPIO4 and GPIO5 are the OLED I2C bus. GPIO6, GPIO7, GPIO10, and GPIO20 are the PN532 SPI bus. GPIO21 carries the status strip data line. The buttons use GPIO0, GPIO1, GPIO2, GPIO3, and GPIO8.

## Buttons

Five direct buttons use GPIO0, GPIO1, GPIO2, GPIO3, and GPIO8. Every input uses the internal pull-up and is active low. Wire each button to GND only.

| Button | GPIO |
|---|---:|
| Play/Stop | 0 |
| Backward | 1 |
| Forward | 2 |
| Random | 3 |
| Repeat | 8 |

GPIO2 is Forward and GPIO8 is Repeat. Both are strapping pins. Do not hold Forward or Repeat at power-up. GPIO9 is BOOT and is unused by this build.

## Status strip

The status light is a 5 V WS2812B RGB 5050 strip cut to fifteen individually addressable pixels. Every LED has its own controller IC.

The data line is GPIO21. The pixel count is fixed at 15 in `firmware/src/led.h` (`kPixelCount`). A shorter strip needs only that constant changed and a rebuild. The extra pixel bytes are simply not consumed by a shorter strip. A longer strip leaves pixels beyond the constant dark.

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

### Strip pins

The strip uses GPIO21 only. It is safe for the strip because it is not a strapping pin, not a USB pin, and not an ADC channel. It is the C3 default U0TXD, but the logger runs on USB Serial/JTAG.
