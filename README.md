# Smart Parking Space Rental System

BCA152 Project 2 | ESP32-WROOM · ESP-IDF · FreeRTOS · Python

This tabletop prototype manages one parking space. A button opens the entry gate when the bay is empty. An ultrasonic sensor detects the model car, and the OLED shows a QR code for a test checkout. The controller opens the exit gate after the checkout service confirms the current session.

The demo supports simulated payments and PayPal Sandbox. Use a model barrier only. The distance sensor measures occupancy and does not detect obstacles in the gate’s path.

## Quick start

Install PlatformIO Core and Python 3.10 or newer. Run these commands from the repository root.

```sh
python3 -m unittest discover -s tests -v
pio run -e az-delivery-devkit-v4
```

The six offline tests cover session retries, expiration, the payment window, late payments, consecutive vehicles, and the demo price. The firmware builds without Wi-Fi credentials. Follow [Test checkout](#test-checkout) before uploading a network-enabled build.

## Repository guide

| Path | Purpose |
| --- | --- |
| [src/main.c](src/main.c) | FreeRTOS tasks, occupancy decisions and gate states |
| [src/parking_hardware.c](src/parking_hardware.c) | Sensor, servo, button and RGB LED |
| [src/parking_display.c](src/parking_display.c) | OLED status and QR display |
| [src/parking_checkout.c](src/parking_checkout.c) | Device registration and checkout polling |
| [checkout/](checkout/) | Local setup, Python verification service and optional USB relay |
| [tests/](tests/) | Offline checkout tests |

## Wiring

These pins are for the classic ESP32-WROOM development board used in Lab 2 (`az-delivery-devkit-v4`).

| Part | Signal | Connect to |
| --- | --- | --- |
| HC-SR04 ultrasonic sensor | VCC / GND | Regulated 5 V / common GND |
| HC-SR04 | TRIG | GPIO18 |
| HC-SR04 | ECHO | GPIO23 through the voltage divider below |
| SG90 servo | PWM signal, typically orange | GPIO22 |
| SG90 servo | VCC / GND | External regulated 5 V / common GND |
| Momentary button | Two contacts | GPIO15 and GND. Firmware enables the pull-up. |
| SSD1306 128×64 I²C OLED | SDA / SCL | GPIO21 / GPIO19 |
| SSD1306 OLED | VCC / GND | 3V3 / GND |
| Common-cathode RGB LED | Red anode | GPIO25 through 220 Ω |
| Common-cathode RGB LED | Green anode | GPIO26 through 220 Ω |
| Common-cathode RGB LED | Blue anode | GPIO27 through 220 Ω |
| Common-cathode RGB LED | Common cathode | GND |

```text
HC-SR04 ECHO ── 2.2 kΩ ──●── GPIO23
                         │
                       3.3 kΩ
                         │
                        GND
```

Power the ESP32 over USB. Power the servo and HC-SR04 from the separate 5 V rail and connect that supply's ground to ESP32 GND. Keep the external 5 V positive rail on the peripherals. The divider reduces the 5 V ECHO signal to approximately 3 V.

Leave the button released while powering on or resetting the ESP32. Holding GPIO15 low at reset silences the ROM boot messages. [ESP32 boot pin guide](https://docs.espressif.com/projects/esptool/en/latest/esp32/advanced-topics/boot-mode-selection.html#other-pins)

## Build and check the hardware

1. Open **Project 2 - Smart Parking.code-workspace** in VS Code. Use the `az-delivery-devkit-v4` PlatformIO environment.
2. Connect the WROOM board via USB and select **PlatformIO: Upload**. Leave the tabletop servo arm detached for the first power-on. The initial pulse widths are 1100 µs closed and 1500 µs open at 50 Hz. Check both positions and adjust the constants in `src/parking_hardware.h` before fitting the arm.
3. Open **PlatformIO: Serial Monitor** at **115200 baud**. Confirm the OLED shows `STARTUP`, the RGB channels light in sequence, and the serial monitor reports distance in centimeters. The firmware checks I²C addresses `0x3C` and `0x3D`.
4. Aim the sensor into the tabletop bay so the parked model car sits beyond the arm's swing. The firmware uses 12 cm or closer for occupied and 16 cm or farther for vacant. Take measurements in both conditions and adjust `OCCUPIED_DISTANCE_CM` and `VACANT_DISTANCE_CM` in `src/main.c` to your actual layout.
5. With the display showing `AVAILABLE`, press the button. The gate opens for entry. After a stable occupied reading, it closes. The red LED stays on while the car awaits verified checkout. The button only grants entry while the bay is available.

## Test checkout

Use the same Wi-Fi network for the Mac, phone, and ESP32. On the Mac, open the Project 2 terminal and run the following, substituting the Mac's Wi-Fi IPv4 address.

```sh
python3 checkout/setup.py --host 192.168.1.105
python3 checkout/server.py --mock --bind 192.168.1.105
```

Enter the current Wi-Fi name and password at the setup prompt. The generated local configuration and device key are ignored by Git. Upload after setup and keep the checkout server open while testing. The `--mock` mode simulates payment and requires instructor approval for submission. The test amount is PHP 10.00.

1. Start with an empty bay. Press the button while the OLED says `AVAILABLE`, then move the car in and wait for the QR code and red LED.
2. Scan the QR with your phone camera. The serial monitor also prints the checkout URL if you need to open it manually. Opening the page must leave the gate closed.
3. Tap **Simulate declined payment**. The gate should stay closed. Choose **Try again**, then tap **Simulate successful payment**. The OLED and serial monitor should say `EXIT OPEN` and the servo should open the gate.
4. Move the car out. After stable vacant readings and at least two seconds open, the barrier closes and the green LED returns. Reopening the old checkout cannot release a new session.

For PayPal Sandbox, set `PAYPAL_CLIENT_ID`, `PAYPAL_CLIENT_SECRET`, `PAYPAL_MERCHANT_ID`, and `PAYPAL_PUBLIC_BASE_URL` on the verifier host. Use a trusted HTTPS reverse proxy that forwards to the local service and place its HTTPS origin in `PAYPAL_PUBLIC_BASE_URL`. Rerun setup with `--device-origin` set to that HTTPS origin, upload, and start `checkout/server.py` without `--mock`. Use a Sandbox buyer account to complete the test checkout. See the [PayPal Sandbox setup](https://developer.paypal.com/checkout/integrate/).

If the Mac's checkout page opens but the ESP32 cannot reach it on the LAN, the mock setup also supports a wired bench test. Run setup with `--usb-mock` and upload the firmware. Close the PlatformIO serial monitor and run `checkout/usb_relay.py` with PlatformIO's Python and the board's USB serial port. Pass the already-running mock server's URL with `--origin`. The relay displays the board's logs and forwards signed requests over USB. The phone still opens the same checkout URL. The ordinary setup enables Wi-Fi transport again for network tests.

The QR code identifies one test session. The verifier binds the amount, currency, session, and verified outcome before releasing a signed authorization. The ESP32 checks its HMAC and a fresh poll nonce for the current session. A session expires after ten minutes. A verified result is available to the device for up to 45 seconds and the control task consumes it once. Failed or expired payments and loss of Wi-Fi leave an unpaid bay locked. A restart discards the ESP32's current session and requires a new checkout for an occupied bay.

## Task design

| FreeRTOS task | Priority | Responsibility |
| --- | --- | --- |
| Sensor | 3 | Measure distance, queue the result, then wait 100 ms before the next reading. |
| Button | 3 | Poll every 10 ms and queue a press after debouncing. |
| Control | 4 | Confirm occupancy and issue all gate commands after initialization. |
| Display | 2 | Refresh the OLED and RGB LED from the latest state. |
| Checkout | 2 | Register the active session, poll the verifier, and queue authenticated results without blocking the control task. |

The OLED QR encoder is Project Nayuki's MIT-licensed C library. Its license is included with the source.
