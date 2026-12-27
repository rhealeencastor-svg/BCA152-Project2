# ESP32 firmware

Start with `main.c` for the FreeRTOS tasks and gate state transitions. The control task coordinates occupancy readings, button presses and checkout results.

Build from the repository root with `pio run`. See the [wiring guide](../README.md#wiring) before attaching the servo.
