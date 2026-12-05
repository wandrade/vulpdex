# Bill of Materials

Sourcing notes and exact part numbers live here.

The minimum-versus-optional hardware table is in the top-level `README_.md`. Record the exact module revisions, resistor values, connector types, and power supply rating once the prototype is finalized.

## Reader

| Part | Quantity | Specification | Notes |
|---|---:|---|---|
| PN532 NFC RFID V3 module | 1 | Red board, SPI interface, PCB antenna | SPI. DIP switch 1 off, switch 2 on. VCC 5 V. |
| MIFARE Classic S50 cards | one per cartridge | 13.56 MHz | The reader resolves up to two tags at rest. |
| Six-way connector and leads | 1 set | VCC, GND, SCK, MOSI, MISO, SS/CS | Keep the SPI leads short. |

## Status strip

| Part | Quantity | Specification | Notes |
|---|---:|---|---|
| WS2812B addressable strip | 1 | 5 V RGB 5050, 144 pixels per metre, cut to 15 pixels | Fifteen individually addressable pixels, one IC per LED. The firmware count is fixed at 15 in `firmware/src/led.h` (`kPixelCount`). |
| Dedicated 5 V supply | 1 | 5 V, at least 1 A | Fifteen pixels at full white draw about 900 mA worst case. Do not power the strip from the board. |
| Level shifter | 1 | 74AHCT125 or equivalent | Converts the 3.3 V data signal to 5 V. Powered from the same 5 V supply as the strip. |
| Series resistor | 1 | 330 Ω, 1/4 W | On the data line between the shifter output and strip `DIN`. |
| Electrolytic capacitor | 1 | 1000 µF, 10 V or higher | Across strip `5V` and `GND`, close to the first pixel. |
| Bypass capacitor | 1 | 100 nF | Across the 74AHCT125 supply pins. |
| Hook-up wire and connector | as needed | Data, ground, and 5 V | Keep the data lead short. |

## Buttons

| Part | Quantity | Specification | Notes |
|---|---:|---|---|
| Momentary push buttons | 5 | Normally open, active low | Play/Stop, Backward, Forward, Random, Repeat. Wired to GND with internal pull-ups. |
| Button connector and leads | 1 set | Play/Stop GPIO0, Backward GPIO1, Forward GPIO2, Random GPIO3, Repeat GPIO8 | One lead per button, wired to GND. |

## Notes

The strip replaces the earlier three-channel RGB LED. GPIO21 carries the data line. GPIO9 is the BOOT pin and is unused by this build. The buttons use GPIO0, GPIO1, GPIO2, GPIO3, and GPIO8. The PN532 uses SPI on GPIO6, GPIO7, GPIO10, and GPIO20. The OLED alone uses I2C on GPIO4 and GPIO5. The current byte order is GRB. If white still reads wrong after the level fix, report the pure red, green, and blue results before trying another order.
