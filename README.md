# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Task 4.4: BME280 Sensor

This task adds a BME280 sensor to the clock from task 4.3. The screen shows the temperature (°C), the relative humidity (%RH) and the pressure (hPa) below the time and the date. The project uses ESP-IDF v6.1, the `i2c_master` driver, the `esp_lcd` SSD1306 driver, LVGL 8.4 with `esp_lvgl_port`, `esp_timer`, and an ESP32-S3 board.

### Photo

The photo shows the ESP32-S3 board, the SSD1306 display, the DS1307 module and the BME280 sensor on one I²C bus.

<img src="home-task-4-4.jpg" alt="ESP32-S3 with SSD1306 display, DS1307 clock and BME280 sensor" width="480">

### Wiring

The three modules use the same I²C bus.

| Module pin | ESP32-S3 |
|---|---|
| SSD1306 GND, DS1307 GND, BME280 GND | GND |
| SSD1306 VCC, DS1307 VCC, BME280 VCC | 3V3 |
| SSD1306 SDA, DS1307 SDA, BME280 SDA | GPIO8 |
| SSD1306 SCL, DS1307 SCL, BME280 SCL | GPIO9 |

| Device | Address |
|---|---|
| SSD1306 | `0x3C` |
| DS1307 | `0x68` |
| BME280 | `0x76` (SDO = GND) or `0x77` (SDO = VDD) |

The bus speed is 100 kHz, because the DS1307 accepts a maximum of 100 kHz. The program also turns on the internal pull-up resistors on SDA and SCL.

The program tries address `0x76` first. If no device answers, the program uses address `0x77`.

### Display

The screen has two parts with a horizontal line between them.

The top part is the clock from task 4.3:

- The time in the `HH:MM:SS` format (`21:38:19`) in the Montserrat 20 font.
- The date in the `EEE DD.MM.YYYY` format (`Mon 30.11.2026`) in the Montserrat 10 font, below the time.
- A ring of 6 segments to the right of the text. Each segment is 10 seconds.

The bottom part shows the three BME280 values in the Montserrat 10 font:

```
T: 23.4°C        RH: 45%
       P: 1013 hPa
```

The example line `T: 23.4°C RH: 45% P: 1013 hPa` is approximately 165 px wide in this font. The screen is 128 px wide, so the values use two lines.

If the sensor does not answer, the labels show dashes (`T: --.-°C`). If the chip is a BMP280 (no humidity sensor), the humidity label shows `RH: n/a`.

The image is turned 180°. The `rotation` field of the `esp_lvgl_port` display configuration sets `mirror_x` and `mirror_y`. The SSD1306 controller turns the image, so the CPU does no extra work.

### Screen update without delay()

Two periodic `esp_timer` timers control the main loop:

| Timer | Period | Work |
|---|---|---|
| `rtc` | 200 ms | Reads the DS1307. When the seconds value changes, the program updates the time, the date and the ring. |
| `bme` | 1000 ms | Reads the BME280 and updates the three sensor labels. |

The timer callback only sets a notification bit for the main task. The main task waits in `xTaskNotifyWait()` and does the I²C work for each bit that it gets. The main loop does not use `vTaskDelay()`.

The program reads the BME280 one time immediately after the start. After that, the `bme` timer reads it one time each second. The console log shows each reading and the time since the last reading. The program measures this time with `esp_timer_get_time()`.

### BME280 settings

The sensor operates in normal mode. It measures continuously, and the program reads the last result.

| Register | Value | Setting |
|---|---|---|
| `ctrl_hum` (`0xF2`) | `0x01` | Humidity oversampling ×1 |
| `config` (`0xF5`) | `0x48` | Standby time 125 ms, IIR filter coefficient 4 |
| `ctrl_meas` (`0xF4`) | `0x57` | Temperature oversampling ×2, pressure oversampling ×16, normal mode |

The `config` register accepts a write only in sleep mode. Thus, the program first writes sleep mode to `ctrl_meas`. A change to `ctrl_hum` starts to operate only after a write to `ctrl_meas`. Thus, the program writes `ctrl_meas` last.

The program reads all the data registers (`0xF7`–`0xFE`) in one transfer. Thus, the temperature, the pressure and the humidity come from the same measurement. The program calculates the values with the integer formulas from the Bosch datasheet (section 4.2.3).

If the sensor loses power, it goes into sleep mode and the data registers contain `0x80000`. Then the program sets the registers again on the next timer tick.

### Program structure

| Function | Description |
|---|---|
| `i2c_bus_init()` | Starts the I²C master bus on GPIO8 and GPIO9. |
| `i2c_scan()` | Writes the address of each device on the bus to the console. |
| `rtc_init()` | Adds the DS1307 to the bus. If the clock is stopped, the function sets the time of the build. |
| `rtc_read_time()` | Reads registers `0x00`–`0x06` and changes the BCD values to a `struct tm`. |
| `bme_init()` | Finds the BME280 address and adds the sensor to the bus. |
| `bme_configure()` | Checks the chip ID, reads the calibration data and starts normal mode. |
| `bme_read_data()` | Reads the data registers and calculates the temperature, the humidity and the pressure. |
| `display_init()` | Starts the SSD1306 panel and LVGL, turns the image 180°, and makes the labels, the ring and the line. |
| `display_update_time()` | Writes the time and the date to the labels and turns on the ring segments. |
| `display_update_sensor()` | Writes the BME280 values to the three sensor labels. |
| `start_periodic_timer()` | Makes a periodic `esp_timer` that sets a notification bit for the main task. |
