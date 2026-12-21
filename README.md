# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Task 5.6: PID light controller

An LED shines on a photoresistor. The program reads the light level with the ADC and sets the LED brightness with PWM. A PID controller keeps the light level at a setpoint of 3000 ADC counts. The program has two methods to get the PID coefficients:

1. Manual tuning (experimental).
2. The Ziegler–Nichols method.

The project uses ESP-IDF v6.1, the `ledc` driver, the `adc_oneshot` driver, the UART driver, and an ESP32-S3 board. The circuit is the [Lesson_5.6 project in Cirkit Designer](https://app.cirkitdesigner.com/project/e8d233f1-9160-437b-b2fe-915a205fbf97).

### Teleplot

The screenshot shows the setpoint (`sp`), the light level (`light`) and the PWM duty (`duty`) in Teleplot. Three presses of the BOOT button change the setpoint from 3500 to 2500, then to 3000, then back to 3500. The light level follows each step in less than 1 s.

At 9:10:57 the room light went down while the setpoint stayed at 3500. The light level fell by about 60 counts for a short time. The controller increased the duty from 71 to 106, and the light level went back to 3500.

<img src="home-task-5-6.png" alt="Setpoint, light level and PWM duty in Teleplot" width="800">

### Parts

- ESP32-S3 board (ESP32-S3-DevKitC-1, N16R8)
- LED
- 100 Ω resistor
- Photoresistor
- 10 kΩ resistor

### Wiring

| Part pin | ESP32-S3 |
|---|---|
| LED anode | GPIO6 (PWM) |
| LED cathode | 100 Ω resistor to GND |
| Photoresistor pin 1 | 3V3 |
| Photoresistor pin 2 | GPIO5 (ADC1_CH4), and 10 kΩ resistor to GND |
| BOOT button | GPIO0 (on the board) |

Point the LED at the photoresistor. More light gives a lower resistance of the photoresistor and a higher ADC value.

### Control loop

- The loop runs each 20 ms (50 Hz). `vTaskDelayUntil()` keeps the period constant.
- The light level is the average of 16 ADC readings (12 bit, 12 dB attenuation).
- The output is the PWM duty from 0 to 1023 (10 bit, 5 kHz).
- `error = setpoint - light`, and `out = Kp * error + Ki * integral + Kd * derivative`.
- The D term uses the measurement (`-(light - previous) / dt`), not the error. Thus, a setpoint step does not cause a kick of the output.
- Anti-windup: the integral does not change when the output is at a limit and the error pushes it further.
- At start, the program turns the LED off for 1 s and reads the minimum light level. Then it turns the LED fully on for 1 s and reads the maximum. If the setpoint is outside this range, the program prints a warning.
- The BOOT button changes the setpoint: 3000, 3500, 2500, then 3000 again.
- Each step, the program prints `>sp`, `>light` and `>duty` in the Teleplot format. During the Ziegler–Nichols test, it also prints `>zn_kp`.

The program prints each step. If it prints only each 5th step (10 Hz), Teleplot cannot show an oscillation at 25 Hz.

### Serial commands

Send the commands at 115200 baud. The line can end with CR, LF or both. The Teleplot input field works.

| Command | Action |
|---|---|
| `kp 0.02` | Set Kp |
| `ki 1.5` | Set Ki |
| `kd 0` | Set Kd |
| `sp 3000` | Set the setpoint |
| `zn` | Start the Ziegler–Nichols test (about 30 s) |
| `manual` | Go back to the coefficients from manual tuning |

A change of Ki does not cause a jump of the output. The program changes the stored integral so that the I term keeps its value.

### Object of control

The table shows the light level for fixed duty values without the controller (dark level about 1660):

| Duty | 0 | 10 | 25 | 50 | 100 | 200 | 400 | 1023 |
|---|---|---|---|---|---|---|---|---|
| Light | 1660 | 2435 | 2864 | 3204 | 3512 | 3767 | 3962 | 4095 |

- The photoresistor gets about 70% of a new value in one step (20 ms). The object has almost no inertia.
- The object is not linear. Near 2500, one duty unit changes the light level by about 29 counts. Near 3000, it is about 14 counts, and near 3500, about 6 counts.
- At full brightness, the ADC value is 4095. The real maximum is higher.
- After full brightness, the photoresistor needs about 1.5 s to go back to the dark level.

### Method 1: manual tuning

1. Set Ki = 0 and Kd = 0. Increase Kp until the loop starts to oscillate. Here, Kp = 0.1 causes an oscillation with a period of 40 ms (2 steps). Then use a Kp that is 3 to 5 times smaller.
2. Increase Ki until the error goes to zero fast and without overshoot.
3. Try Kd. Here, the D term makes the ADC noise larger and causes oscillation. Thus, Kd = 0.

I tested each set of coefficients with the steps 2500 → 3000 → 3500 → 3000, two times. The 2500 step is a stability test, because the gain of the object near 2500 is 2 times higher than near 3000.

| Kp / Ki / Kd | Result |
|---|---|
| 0.1 / 0 / 0 | Oscillation with a period of 40 ms |
| 0.005 / 0.5 / 0 | Stable, slow: up to 1.5 s to settle |
| 0 / 1.5 / 0 | Stable |
| **0.02 / 1.5 / 0** | **Stable at 2500 and 3000. About 120 ms to the setpoint, no overshoot** |
| 0.02 / 2.5 / 0 | Oscillation at 2500 |
| 0.03 / 2.0 / 0 | Oscillation at 2500 |
| 0.05 / 1.5 / 0 | Oscillation at 2500 |
| 0.01 / 1.5 / 0.0002 | Oscillation at 2500 |
| 0.02 / 1.5 / 0.0005 | Oscillation at 2500 |

The program starts with Kp = 0.02, Ki = 1.5 and Kd = 0.

### Method 2: Ziegler–Nichols

The `zn` command starts the test. A state machine in the main loop does these steps:

1. It uses a P controller with a bias: `duty = bias + Kp * error`. The bias is the average duty that held the setpoint before the test. Thus, the test runs at the setpoint, not below it.
2. It starts with Kp = 0.01 and multiplies Kp by 1.15 each 1.5 s.
3. For each Kp, it skips the first 0.5 s and examines the next 1 s. The oscillation is sustained when the range is 120 counts or more, and the second half has at least 80% of the range of the first half.
4. Ku is the first Kp with a sustained oscillation. Tu is the period, from the crossings of the mean value.
5. It prints the coefficients for all the rules and applies the PI rule.

| Rule | Kp | Ki = Kp / Ti | Kd = Kp * Td |
|---|---|---|---|
| P | 0.5 Ku | 0 | 0 |
| PI (applied) | 0.45 Ku | 0.54 Ku / Tu | 0 |
| PID, classic | 0.6 Ku | 1.2 Ku / Tu | 0.075 Ku Tu |
| PID, no overshoot | 0.2 Ku | 0.4 Ku / Tu | 0.0667 Ku Tu |

The program uses the PI rule, because the classic PID rule did not work on this board. Tu is 40 ms, only 2 steps of the loop. The classic rule then gives Ti = Tu / 2 = 1 step and Td = Tu / 8, which is less than 1 step. With these coefficients (0.065 / 3.23 / 0.00032), the light level oscillated near 3000 with an RMS error of 313 counts.

The threshold of 120 counts is important. The output cannot go below duty 0, and the bias is only about 7. Thus, the range of the oscillation near Ku is only about 170 counts. With a threshold of 200, the test gave a Ku that was 1.7 times too high, and the PI coefficients from it oscillated. The noise range is less than 85 counts.

### Results

The test used the setpoint 3000 and steps to 3500 (dark level about 2885):

| Method | Kp / Ki / Kd | Time to settle | Overshoot | RMS error at 3000 |
|---|---|---|---|---|
| Ziegler–Nichols PI (Ku = 0.124, Tu = 0.04 s) | 0.056 / 1.67 / 0 | 240–340 ms | 13 counts or less | 5.2 |
| Manual tuning | 0.02 / 1.5 / 0 | 200–320 ms | 9–13 counts | 4.7 |

Both methods give a stable controller with almost the same quality. In three tests, Ku was between 0.094 and 0.124, because the room light changed. Do the `zn` test again after the room light changes.

The RMS error of about 5 counts is the limit of the PWM resolution. Near 3000, one duty unit changes the light level by about 14 counts.

### Build and run

1. Build the project and write it to the board: `idf.py -p COM3 flash`.
2. Open Teleplot on the COM port at 115200 baud.
3. Do not cover the photoresistor during the first 2 s (calibration).
4. Push BOOT to change the setpoint, or send `sp <value>`.
5. Send `zn` for the Ziegler–Nichols test, or `kp`, `ki`, `kd` for manual tuning.
