# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Module 5 Mini Project: Mini Thermostat

![Teleplot graphs: setpoint, temperature, error and heater power](images/module-5-mini-project.png)

An ESP32-S3 holds a thermistor at 27 °C with a PID-controlled heater. The [circuit is in Cirkit Designer](https://app.cirkitdesigner.com/project/320d40bb-07c8-451a-8875-b3ad429c275f).

| Part | Connection |
|---|---|
| NTC 10 kΩ (B = 3950) to GND, 10 kΩ to 3V3 | GPIO4 |
| 2N2222A base through 1 kΩ. Heater: 3 × 10 Ω in series from 5 V to the collector | GPIO5 |
| LED through 220 Ω, on when the heater gets power | GPIO6 |

- The program reads the thermistor each 100 ms and uses a moving average of 20 readings.
- The PID controller runs each second with Kp = 1.35, Ki = 0.048 and Kd = 2.7.
- The heater stops if the thermistor fails or if the temperature is above 60 °C.

Commands (UART, 115200 baud): `p`, `pi`, `pid`, `off`, `sp <°C>`, `kp <x>`, `ki <x>`, `kd <x>`. Push BOOT to change the mode.

Build and flash: `idf.py -p COM3 flash`
