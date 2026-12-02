# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Module 4 Mini Project: Weather Station Logger

![Weather station on a breadboard with ESP32-S3, SSD1306 display, DS1307 RTC module, BME280 sensor and rotary encoder](images/module-4-mini-project.png)

This project is a weather station with a data logger. The device measures temperature, humidity and pressure. It shows the data on an OLED display and keeps a history of records with a time stamp. You control the device with one rotary encoder and with text commands through UART. The project uses ESP-IDF v6.1 and an ESP32-S3 board.

Wiring diagram: [Cirkit Designer project](https://app.cirkitdesigner.com/project/d22d6df1-4703-4f85-a993-028056359fe6).

### Connections

All I²C devices use one bus: SDA on GPIO8, SCL on GPIO9.

| Part | Address or pin | GPIO | Function |
|---|---|---|---|
| SSD1306 | 0x3C | I²C | OLED display 128x64 |
| DS1307 | 0x68 | I²C | Real-time clock (RTC) |
| BME280 | 0x76 | I²C | Temperature, humidity and pressure sensor |
| Rotary encoder | A (CLK) | GPIO4 | Signal A |
| Rotary encoder | B (DT) | GPIO5 | Signal B |
| Rotary encoder | SW | GPIO6 | Button |

The SSD1306 and the BME280 use 400 kHz. The DS1307 supports only 100 kHz (Standard mode), so the driver uses 100 kHz for the RTC. The `i2c_master` driver sets the clock for each device. The program enables the internal pull-up resistors on the I²C lines and the encoder pins.

### Project structure

The project has one ESP-IDF component for each driver. The `main` folder has the application logic.

| Folder | Content |
|---|---|
| `components/i2c_bus` | A wrapper for the I²C bus: register read and write, bus scan |
| `components/ssd1306` | The display driver: frame buffer, 5x7 font, text at scale 1 or 2 |
| `components/ds1307` | Read and write the time, conversion to Unix time and back |
| `components/bme280` | Start, read and compensation. T in 0.01 °C, H in 0.01 %, P in Pa |
| `components/encoder` | Quadrature signal and button. `encoder_poll()` returns the events `ENC_CW`, `ENC_CCW`, `ENC_PRESS` |
| `components/history` | Ring buffer of records in RAM |
| `components/uart_cmd` | UART line input without a wait (`uart_cmd_poll()`) and the command parser |
| `main/main.c` | Main loop, application state, screens and menu |

### Record format

The `record_t` structure is packed and has 10 bytes:

| Field | Type | Example | Meaning |
|---|---|---|---|
| `timestamp` | `u32` | 1796047200 | Unix time. 0 means that the time is not known |
| `temp_x100` | `i16` | 2315 | 23.15 °C |
| `hum_x100` | `u16` | 4560 | 45.60 % |
| `press_x10` | `u16` | 10132 | 1013.2 hPa |

The program keeps the values as fixed-point integers and does not use `float`. Integers use less memory, and you can compare them exactly. The buffer is a ring. When the buffer is full, a new record replaces the oldest record. The default capacity is 1000 records (10 KB). To change it, set `HISTORY_CAPACITY` in `idf.py menuconfig` → *History (ring buffer)*.

The DS1307 has no time zone. The program uses the clock time as UTC to calculate the Unix time.

### Time source

The program keeps its own app time. The screen, the records and the `GET` command use the app time.

- By default, the app time is the time from the DS1307.
- At start, if the DS1307 is stopped (CH bit = 1) or has incorrect data, the program writes the firmware build time to the DS1307. This starts the clock. The log shows the old register values and the build time.
- A time that you enter (the SET TIME menu or the `SET` command) changes only the app time. The program does not write this time to the DS1307.
- After you enter a time, the program adds the time since your entry to your value. The system clock (`esp_timer_get_time()`) gives this time. Thus the app time continues when the RTC is stopped or does not respond.
- After a restart, the app time comes from the DS1307 again.

### Program flow

At start, the program initializes the I²C bus, the display, the RTC, the BME280, the history, the encoder and the UART, in this sequence.

The program has one main loop in `app_main` and no other tasks, mutexes, queues or timer callbacks. Each step of the loop examines a condition and does not wait. After the last step, the loop waits 10 ms with `vTaskDelay()`. This pause gives time to the ESP-IDF system tasks, and the watchdog does not reset the chip. The loop does these steps:

1. It reads the RTC and the sensor every 250 ms.
2. When the record interval is over, it adds a record to the history. It writes each record to the log with `ESP_LOGI`.
3. It polls the encoder with `encoder_poll()`. The PCNT hardware counter counts the turns between two polls, so the loop does not lose clicks.
4. It polls the UART with `uart_cmd_poll()`. The function reads only the bytes that are in the driver buffer and returns a command when you push Enter.
5. It goes back to the main screen after the idle timeout.
6. It draws the screen again if the data changed.

`DUMP` is a state machine with 2 states: `DUMP_IDLE` and `DUMP_RUN`. 1000 records are approximately 54 KB, and at 115200 baud the output takes approximately 5 s. In the `DUMP_RUN` state, each pass of the loop prints only the lines that fit in the UART transmit buffer. Thus the encoder, the display and the records continue to operate during `DUMP`.

The interface is a state machine (`ui_mode_t`) with 5 states: `UI_BROWSE`, `UI_HIST`, `UI_INTERVAL`, `UI_TIME`, `UI_CLEAR`. If you do not touch the encoder for 30 s, the device goes back to the main screen. To change the timeout, set `APP_IDLE_TIMEOUT_S` in `idf.py menuconfig` → *Weather logger*.

### Menu

The bottom line of the screen shows the menu item as `< NAME >`. Turn the encoder to select an item. Push the button to open the item.

| Item | Function |
|---|---|
| MAIN | Shows the current time, T, H, P, the number of records and the interval |
| HISTORY | Shows the records from the newest to the oldest. Turn clockwise to see older records. Push to go back |
| INTERVAL | Select the record interval: 1 s, 2 s, 5 s, 10 s, 30 s, 1 min, 5 min, 10 min, 30 min, 1 h. Push to save. The default is 10 s |
| SET TIME | Edit the year, month, day, hours, minutes and seconds in this sequence. Push to go to the next field. After the seconds, the program sets the app time. The DS1307 does not change |
| CLEAR LOG | Select NO or YES. Push to confirm. YES deletes the history |

### Errors

| Message | Cause | Result |
|---|---|---|
| RTC ERROR | The DS1307 does not respond on I²C | If you did not enter a time, new records get `timestamp` = 0 |
| RTC STOPPED | The clock is stopped (CH bit = 1) or has incorrect data | If you did not enter a time, new records get `timestamp` = 0. At the next start, the program writes the build time to the DS1307 |
| SENSOR ERROR | The BME280 does not respond | The program does not add records. It tries to start the sensor again every 5 s |

If you entered a time and the RTC does not work, the top line shows the app time and the RTC error in turns, every 2 s.

If the display does not respond, the logger continues to work. The program tries to start the display again every 5 s.

### UART commands

The commands use UART0 at 115200 baud. Connect the USB cable to the board port with the USB-UART bridge (the "COM" port) and open `idf.py monitor`. Push Enter (CR, LF or CR+LF) to send a command. The letter case of a command is not important.

| Command | Function |
|---|---|
| `HELP` | Shows the list of commands |
| `GET` | Shows the current time and values |
| `SET 2026-11-30 14:00:00` | Sets the app time. The DS1307 does not change |
| `DUMP` | Prints the history as CSV: `idx,timestamp,datetime,temp_C,hum_pct,press_hPa` |
| `CLEAR` | Deletes the history |

`DUMP` prints the records from the oldest to the newest. A record with `timestamp` = 0 has an empty `datetime` column. During `DUMP`, the program does not write information messages from the `app` log, and it keeps new commands in the buffer until the output ends.

Example:

```
GET
time: 2026-11-30 14:00:05 (RTC)
rtc: 2026-11-30 14:00:05
T: 23.15 C
H: 45.60 %
P: 1013.2 hPa
log: 12 of 1000 records, interval 10 s
DUMP
idx,timestamp,datetime,temp_C,hum_pct,press_hPa
0,1796047200,2026-11-30 14:00:00,23.15,45.60,1013.2
```

### Build

```
idf.py build flash monitor
```
